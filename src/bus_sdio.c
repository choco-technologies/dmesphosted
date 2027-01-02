#include "private.h"
#include "dmsdio_types.h"
#include <errno.h>
#include <string.h>

/*
 * The SDIO transport - its thread is the card's only user. The co-processor is an SDIO card of dmsdio (card=io): its card node is the
 * friend in the role "sdio", reached through dmsdio's io ioctls. ESP-Hosted's SDIO slave (the registers of its SLC host, function 1,
 * addresses & 0x3FF - the layout of ESP-Hosted's eh_host_port_sdio_reg.h):
 *
 *   0x044  TOKEN_RDATA   bits 27:16: its free receive buffers, a rolling count (mod 0x1000)
 *   0x050  INT_RAW       its interrupts to the host: bit 23 a new packet, 7 / 6 throttle on / off
 *   0x060  PACKET_LEN    bits 19:0: the bytes it has sent so far, a rolling count (mod 0x100000)
 *   0x08C  SCRATCH_7     the host's interrupts to it: bit 0 OPEN_DATA_PATH
 *   0x0D4  INT_CLR       write 1s: its interrupts cleared
 *
 * The data goes by CMD53 on function 1, always ending at 0x1F800: a transfer of n bytes starts at 0x1F800 - n (dmsdio cuts it into
 * 512-byte blocks and a byte transfer of the rest, at incrementing addresses). What the co-processor sends is a stream: one read may
 * hold several frames, one after another (each its 12-byte header and payload); one frame the host sends takes one of its buffers.
 *
 * A bring-up: the card node opened, function 1 enabled with 512-byte blocks and its interrupt, OPEN_DATA_PATH - then the co-processor's
 * first frame is its init event, which the host answers (bus.c), and RPC and the data path go. A restart (a stall, no init event, a
 * request) power-cycles the card through dmsdio (dmsdio_ioctl_cmd_card_reset, the card_power friend) and brings it up again.
 *
 * The thread waits for the card's interrupt (its DAT1, dmsdio_ioctl_cmd_io_wait_interrupt) in short slices: a frame queued to send
 * (bus_wake) waits at most one of them.
 */

#define SLC_TOKEN_RDATA         0x044u
#define SLC_INT_RAW             0x050u
#define SLC_PACKET_LEN          0x060u
#define SLC_HOST_TO_SLAVE       0x08Cu
#define SLC_INT_CLR             0x0D4u
#define SLC_REGS_LENGTH         (SLC_PACKET_LEN + 4u - SLC_INT_RAW)     /* INT_RAW .. PACKET_LEN in one read */

#define INT_NEW_PACKET          (1u << 23)
#define INT_START_THROTTLE      (1u << 7)
#define INT_STOP_THROTTLE       (1u << 6)
#define HOST_INT_OPEN_DATA_PATH (1u << 0)

#define CMD53_END_ADDRESS       0x1F800u
#define BLOCK_SIZE              512u
#define RX_BYTE_MAX             0x100000u
#define RX_LENGTH_MASK          0xFFFFFu
#define TX_BUFFER_MAX           0x1000u
#define TX_BUFFER_MASK          0xFFFu

#define START_TIMEOUT_MS        5000u   /* From its bring-up to its init event */
#define RETRY_MS                2000u   /* Between attempts to reach it */
#define STALL_MS                5000u   /* Something to send, no free buffer for so long: lost */
#define IRQ_SLICE_MS            10u     /* A wait for its interrupt: a frame queued to send waits at most so long */
#define IRQ_IDLE_MS             200u    /* Its registers looked at anyway after so long without an interrupt */
#define CREDIT_RETRY_MS         2u      /* No free buffer in it: looked at again after so long */

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int card_read(dmdrvi_context_t context, uint32_t address, void *buffer, uint32_t length)
{
    dmsdio_io_extended_t io = { .function = 1, .write = false, .increment = true, .address = address, .buffer = buffer,
                                .length = length };
    return Dmod_Ioctl(context->file[FRIEND_SDIO], dmsdio_ioctl_cmd_io_extended, &io);
}

static int card_write(dmdrvi_context_t context, uint32_t address, const void *buffer, uint32_t length)
{
    dmsdio_io_extended_t io = { .function = 1, .write = true, .increment = true, .address = address, .buffer = (void *)buffer,
                                .length = length };
    return Dmod_Ioctl(context->file[FRIEND_SDIO], dmsdio_ioctl_cmd_io_extended, &io);
}

static int card_write32(dmdrvi_context_t context, uint32_t address, uint32_t value)
{
    uint8_t bytes[4] = { (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24) };
    return card_write(context, address, bytes, sizeof(bytes));
}

static void close_card(dmdrvi_context_t context)
{
    if (context->file[FRIEND_SDIO] != NULL)
        Dmod_FileClose(context->file[FRIEND_SDIO]);
    context->file[FRIEND_SDIO] = NULL;
}

static bool open_card(dmdrvi_context_t context)
{
    dmosi_mutex_lock(context->lock);
    char *path = (context->friend_path[FRIEND_SDIO] != NULL) ? Dmod_StrDup(context->friend_path[FRIEND_SDIO]) : NULL;
    dmosi_mutex_unlock(context->lock);
    if (path == NULL)
        return false;
    context->file[FRIEND_SDIO] = Dmod_FileOpen(path, "r+");
    if (context->file[FRIEND_SDIO] == NULL)
        DMOD_LOG_ERROR("%s: cannot open %s\n", context->iface_name, path);
    Dmod_Free(path);
    return context->file[FRIEND_SDIO] != NULL;
}

/* The card restarted by dmsdio (its power cycled): the handle is stale afterwards, the node is opened again */
static bool power_cycle(dmdrvi_context_t context)
{
    int ret = Dmod_Ioctl(context->file[FRIEND_SDIO], dmsdio_ioctl_cmd_card_reset, NULL);
    close_card(context);
    if (ret != 0)
    {
        DMOD_LOG_WARN("%s: the co-processor's card did not come back from its restart (%d)\n", context->iface_name, ret);
        return false;
    }
    return open_card(context);
}

/* Function 1 with 512-byte blocks and its interrupt, the counters from zero, its data path opened: it sends its init event next */
static int bring_up(dmdrvi_context_t context)
{
    if (context->sdio_power_cycle && !power_cycle(context))
        return -ENODEV;
    context->sdio_power_cycle = true;         /* every later bring-up starts from a restart */

    dmsdio_io_function_t function = { .function = 1, .enable = true, .block_size = BLOCK_SIZE };
    int ret = Dmod_Ioctl(context->file[FRIEND_SDIO], dmsdio_ioctl_cmd_io_function, &function);
    if (ret != 0)
    {
        DMOD_LOG_ERROR("%s: function 1 of the co-processor's card does not start (%d)\n", context->iface_name, ret);
        return ret;
    }
    context->sdio_rx_count = 0;
    context->sdio_rx_kept  = 0;
    context->sdio_tx_count = 0;
    context->sdio_credits  = 0;
    bus_restart_begin(context);
    bus_set_state(context, BUS_STARTING);
    ret = card_write32(context, SLC_HOST_TO_SLAVE, HOST_INT_OPEN_DATA_PATH);
    if (ret != 0)
        DMOD_LOG_ERROR("%s: the co-processor does not take OPEN_DATA_PATH (%d)\n", context->iface_name, ret);
    return ret;
}

/* The complete frames at the start of the stream's bytes, one after another: the bytes they take in *used (the start of a frame cut by
 * the end of the read stays for the next one); false when the stream cannot be decoded */
static bool take_frames(dmdrvi_context_t context, bus_state_t state, const uint8_t *data, uint32_t length, uint32_t *used,
                        uint32_t *retry_ms)
{
    uint32_t at = 0;
    frame_stream_t found = FRAME_STREAM_FRAME;
    while (found == FRAME_STREAM_FRAME && at < length && *retry_ms == 0)
    {
        size_t size = 0;
        found = frame_stream_next(data + at, length - at, SDIO_BUFFER_SIZE, &size);
        if (found == FRAME_STREAM_FRAME)
        {
            frame_t f;
            frame_result_t r = frame_decode(data + at, size, context->checksum, &f);
            (void)bus_handle_frame(context, state, r, &f, retry_ms);
            at += (uint32_t)size;
        }
    }
    if (found == FRAME_STREAM_BAD)
        bus_count(context, &context->info.bad_frames);
    *used = (found == FRAME_STREAM_PARTIAL) ? at : length;
    return found != FRAME_STREAM_BAD;
}

/* What the co-processor has for the host: its interrupts, then the bytes it has sent since the last read */
static int receive(dmdrvi_context_t context, bus_state_t state, uint32_t *retry_ms)
{
    uint8_t regs[SLC_REGS_LENGTH];
    int ret = card_read(context, SLC_INT_RAW, regs, sizeof(regs));
    uint32_t interrupts = (ret == 0) ? le32(regs) : 0u;
    if (ret == 0 && interrupts != 0u)
        ret = card_write32(context, SLC_INT_CLR, interrupts);
    if (ret != 0)
        return ret;

    if ((interrupts & INT_START_THROTTLE) != 0u)
        context->throttled = true;
    if ((interrupts & INT_STOP_THROTTLE) != 0u)
        context->throttled = false;

    uint32_t total = le32(regs + (SLC_PACKET_LEN - SLC_INT_RAW));
    if (total == 0xFFFFFFFFu)
        return -EIO;                                    /* all ones: the bus does not answer */
    uint32_t pending = ((total & RX_LENGTH_MASK) + RX_BYTE_MAX - context->sdio_rx_count) % RX_BYTE_MAX;
    while (ret == 0 && pending != 0u)
    {
        /* After the start of a frame kept from the last read (shorter than one frame: there is always room) */
        uint32_t kept = context->sdio_rx_kept;
        uint32_t room = SDIO_RX_BUFFER_SIZE - kept;
        uint32_t n = (pending < room) ? pending : room;
        ret = card_read(context, CMD53_END_ADDRESS - pending, context->sdio_rx_buf + kept, n);
        context->sdio_rx_count = (context->sdio_rx_count + n) % RX_BYTE_MAX;
        pending -= n;
        context->sdio_rx_kept = 0;
        if (ret == 0)
        {
            context->last_transfer_at = dmosi_get_tick_count();
            uint32_t length = kept + n;
            uint32_t used = 0;
            if (!take_frames(context, state, context->sdio_rx_buf, length, &used, retry_ms))
            {
                DMOD_LOG_WARN("%s: a stream from the co-processor that does not decode - dropped\n", context->iface_name);
            }
            else if (used < length && *retry_ms == 0)
            {
                memmove(context->sdio_rx_buf, context->sdio_rx_buf + used, length - used);
                context->sdio_rx_kept = length - used;
            }
        }
    }
    return ret;
}

/* Its free buffers, read again when the last ones are used */
static int refresh_credits(dmdrvi_context_t context)
{
    uint8_t token[4];
    int ret = card_read(context, SLC_TOKEN_RDATA, token, sizeof(token));
    if (ret == 0)
    {
        uint32_t freed = (le32(token) >> 16) & TX_BUFFER_MASK;
        context->sdio_credits = (freed + TX_BUFFER_MAX - context->sdio_tx_count) % TX_BUFFER_MAX;
    }
    return ret;
}

/* One frame to it, when it has a buffer for it; *sent: it went */
static int send_one(dmdrvi_context_t context, bus_state_t state, bool *sent)
{
    *sent = false;
    int ret = (context->sdio_credits == 0u) ? refresh_credits(context) : 0;
    if (ret != 0 || context->sdio_credits == 0u)
        return ret;

    size_t used = 0;
    if (!bus_next_frame(context, state, &used) || used == 0u)
        return 0;
    ret = card_write(context, CMD53_END_ADDRESS - (uint32_t)used, context->tx_buf, (uint32_t)used);
    if (ret == 0)
    {
        context->sdio_credits--;
        context->sdio_tx_count = (context->sdio_tx_count + 1u) % TX_BUFFER_MAX;
        context->last_transfer_at = dmosi_get_tick_count();
        *sent = true;
    }
    return ret;
}

static bool have_to_send(dmdrvi_context_t context, bus_state_t state)
{
    return slotq_used(&context->tx_control) != 0 || (state == BUS_UP && !context->throttled && slotq_used(&context->tx_data) != 0);
}

/* The card's interrupt within timeout_ms: true when it came */
static bool wait_interrupt(dmdrvi_context_t context, uint32_t timeout_ms)
{
    uint32_t timeout = timeout_ms;
    return Dmod_Ioctl(context->file[FRIEND_SDIO], dmsdio_ioctl_cmd_io_wait_interrupt, &timeout) == 0;
}

void sdio_bus_run(dmdrvi_context_t context)
{
    uint32_t retry_at = dmosi_get_tick_count();
    uint32_t failures = 0;
    uint32_t last_irq = dmosi_get_tick_count();
    context->sdio_power_cycle = false;          /* dmsdio has just identified it: the first bring-up needs no restart */

    while (!context->stopping)
    {
        dmosi_mutex_lock(context->lock);
        bool changed = context->friends_changed;
        bool reset   = context->reset_requested;
        context->friends_changed = context->reset_requested = false;
        bus_state_t state = context->bus_state;
        dmosi_mutex_unlock(context->lock);

        uint32_t now = dmosi_get_tick_count();
        if (changed)
        {
            close_card(context);
            context->sdio_power_cycle = false;  /* a card node (re)appeared: dmsdio has just identified it */
            retry_at = now;                     /* ... and it is reached at once */
        }
        if ((changed || reset) && state != BUS_DOWN)
        {
            bus_set_state(context, BUS_DOWN);
            continue;
        }

        if (state == BUS_DOWN)
        {
            int32_t wait = (int32_t)(retry_at - now);
            if (wait > 0)
            {
                (void)wait_signal(context->bus_wake, &context->bus_wake_pending, wait);
                continue;
            }
            if ((context->file[FRIEND_SDIO] != NULL || open_card(context)) && bring_up(context) == 0)
            {
                last_irq = dmosi_get_tick_count();
                continue;
            }
            if (context->file[FRIEND_SDIO] == NULL)
                (void)wait_signal(context->bus_wake, &context->bus_wake_pending, RETRY_MS);    /* its node is not there (yet) */
            retry_at = dmosi_get_tick_count() + RETRY_MS;
            continue;
        }

        if (state == BUS_STARTING && now - context->started_at > START_TIMEOUT_MS)
        {
            if (failures++ == 0)
                DMOD_LOG_WARN("%s: no init event from the co-processor - its firmware (dmesphosted's coprocessor/README.md)? "
                              "No interface until it answers\n", context->iface_name);
            bus_set_state(context, BUS_DOWN);
            retry_at = now + RETRY_MS;
            continue;
        }

        /* Frames out while it has buffers, then what it has for the host */
        int ret = 0;
        bool sent = false;
        if (have_to_send(context, state))
        {
            ret = send_one(context, state, &sent);
            if (ret == 0 && !sent && state == BUS_UP && now - context->last_transfer_at > STALL_MS)
            {
                DMOD_LOG_ERROR("%s: the co-processor takes no frame - restarting it\n", context->iface_name);
                bus_set_state(context, BUS_DOWN);
                continue;
            }
        }

        bool irq = false;
        if (ret == 0)
        {
            uint32_t slice = have_to_send(context, state) ? (sent ? 0u : CREDIT_RETRY_MS) : IRQ_SLICE_MS;
            irq = wait_interrupt(context, slice);
        }
        uint32_t retry_ms = 0;
        if (ret == 0 && (irq || dmosi_get_tick_count() - last_irq > IRQ_IDLE_MS))
        {
            last_irq = dmosi_get_tick_count();
            ret = receive(context, state, &retry_ms);
        }
        if (ret != 0)
        {
            DMOD_LOG_ERROR("%s: SDIO transfer failed (%d) - restarting the co-processor\n", context->iface_name, ret);
            bus_set_state(context, BUS_DOWN);
            retry_at = dmosi_get_tick_count() + RETRY_MS;
            continue;
        }
        if (retry_ms != 0)
        {
            bus_set_state(context, BUS_DOWN);
            retry_at = dmosi_get_tick_count() + retry_ms;
            continue;
        }
        if (state == BUS_STARTING && context->bus_state == BUS_UP)
            failures = 0;
        if (!have_to_send(context, state) && !irq)
            (void)wait_signal(context->bus_wake, &context->bus_wake_pending, 0);      /* a wake-up already served by this loop */
    }

    close_card(context);
}
