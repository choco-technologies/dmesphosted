#include "private.h"
#include "dmspi_types.h"
#include "dmgpio_types.h"
#include <errno.h>
#include <string.h>

/*
 * The SPI transport - its thread is the bus's only user. Every transaction
 * is FRAME_BUFFER_SIZE bytes both ways: what the host has to send (or an
 * empty frame) out, the co-processor's frame (or its empty one) in. The
 * co-processor raises Handshake when it has a transaction prepared and is
 * ready to be clocked - the host clocks only then (clocking without it
 * loses the frame) - and Data Ready when what it prepared is a real frame.
 * Both pins' interrupts only wake the thread; it reads their levels itself.
 *
 * The co-processor is restarted (its reset pin) whenever it is to be
 * reached: then its first frame is its init event, which the host answers -
 * from then on RPC and the data path go.
 */

#define RESET_PULSE_MS      5u      /* >= 2 ms: it restarts on the rising edge */
#define START_TIMEOUT_MS    3000u   /* From its restart to its init event */
#define RETRY_MS            2000u   /* Between attempts to reach it */
#define STALL_MS            5000u   /* Something to send, never ready for so long: lost */
#define IRQ_IDLE_MS         100u    /* With a pin's interrupt: its level looked at anyway */

static void close_nodes(dmdrvi_context_t context)
{
    for (int i = 0; i < FRIEND_COUNT; i++)
    {
        if (context->file[i] != NULL)
            Dmod_FileClose(context->file[i]);
        context->file[i] = NULL;
    }
}

/* SPI and Handshake are needed; without Data Ready the bus is polled, without
 * the reset pin the co-processor must start after the host */
static bool open_nodes(dmdrvi_context_t context)
{
    char *path[FRIEND_COUNT] = { NULL };

    dmosi_mutex_lock(context->lock);
    for (int i = 0; i < FRIEND_COUNT; i++)
        path[i] = (context->friend_path[i] != NULL) ? Dmod_StrDup(context->friend_path[i]) : NULL;
    dmosi_mutex_unlock(context->lock);

    bool ok = path[FRIEND_SPI] != NULL && path[FRIEND_HANDSHAKE] != NULL;
    for (int i = 0; ok && i < FRIEND_COUNT; i++)
    {
        if (path[i] == NULL || context->file[i] != NULL)
            continue;
        context->file[i] = Dmod_FileOpen(path[i], "r+");
        if (context->file[i] == NULL)
        {
            DMOD_LOG_ERROR("%s: cannot open %s\n", context->iface_name, path[i]);
            ok = (i == FRIEND_DATA_READY || i == FRIEND_RESET);
        }
    }
    for (int i = 0; i < FRIEND_COUNT; i++)
        Dmod_Free(path[i]);
    if (!ok)
        close_nodes(context);
    return ok;
}

/* The pin's level, through its node (a dmvfs call) */
static bool read_pin(dmdrvi_context_t context, friend_t pin)
{
    dmgpio_pins_mask_t high = 0;
    if (context->file[pin] == NULL || Dmod_Ioctl(context->file[pin], dmgpio_ioctl_cmd_get_high_pins_state, &high) != 0)
        return false;
    return high != 0;
}

/* The levels the interrupts keep: read from the nodes again (when they may
 * have missed an edge - at a start, after a quiet while) */
static void sync_pins(dmdrvi_context_t context)
{
    if (!context->pin_levels_by_irq)
        return;
    context->handshake_level  = read_pin(context, FRIEND_HANDSHAKE);
    context->data_ready_level = read_pin(context, FRIEND_DATA_READY);
}

static bool pin_high(dmdrvi_context_t context, friend_t pin)
{
    if (context->pin_levels_by_irq && pin == FRIEND_HANDSHAKE)
        return context->handshake_level;
    if (context->pin_levels_by_irq && pin == FRIEND_DATA_READY)
        return context->data_ready_level;
    return read_pin(context, pin);
}

/* Waits for a pin's interrupt or a frame to send; the levels are read again
 * when nothing came for so long */
static void wait_bus(dmdrvi_context_t context, uint32_t timeout_ms)
{
    if (!wait_signal(context->bus_wake, &context->bus_wake_pending, (int32_t)timeout_ms))
        sync_pins(context);
}

static void set_reset(dmdrvi_context_t context, bool high)
{
    dmgpio_pins_state_t state = high ? dmgpio_pins_state_all_high : dmgpio_pins_state_all_low;
    (void)Dmod_Ioctl(context->file[FRIEND_RESET], dmgpio_ioctl_cmd_set_pins_state, &state);
}

static void restart_peer(dmdrvi_context_t context)
{
    if (context->file[FRIEND_RESET] != NULL)
    {
        set_reset(context, false);
        dmosi_thread_sleep(RESET_PULSE_MS);
        set_reset(context, true);
    }
    else
    {
        DMOD_LOG_WARN("%s: no reset pin - the co-processor is reached only when it starts after this\n",
                      context->iface_name);
    }

    bus_restart_begin(context);
    sync_pins(context);
    bus_set_state(context, BUS_STARTING);
}

/* What came in the last transaction; true when it was a frame. *retry_ms is
 * set when the co-processor cannot be used. */
static bool on_received(dmdrvi_context_t context, bus_state_t state, uint32_t *retry_ms)
{
    frame_t        f;
    frame_result_t r = frame_decode(context->rx_buf, FRAME_BUFFER_SIZE, context->checksum, &f);
    return bus_handle_frame(context, state, r, &f, retry_ms);
}

void spi_bus_run(dmdrvi_context_t context)
{
    uint32_t retry_at = dmosi_get_tick_count();
    uint32_t failures = 0;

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
            close_nodes(context);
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
            if (open_nodes(context))
                restart_peer(context);
            else
                retry_at = now + RETRY_MS;
            continue;
        }

        if (state == BUS_STARTING && now - context->started_at > START_TIMEOUT_MS)
        {
            /* Said once, then quietly tried again */
            if (failures++ == 0)
                DMOD_LOG_WARN("%s: no answer from the co-processor - its wires, its firmware "
                              "(dmesphosted's coprocessor/README.md)? No interface until it answers\n",
                              context->iface_name);
            bus_set_state(context, BUS_DOWN);
            retry_at = now + RETRY_MS;
            continue;
        }

        bool to_send = slotq_used(&context->tx_control) != 0 ||
                       (state == BUS_UP && !context->throttled && slotq_used(&context->tx_data) != 0);
        if (!pin_high(context, FRIEND_HANDSHAKE))
        {
            if (to_send && state == BUS_UP && now - context->last_transfer_at > STALL_MS)
            {
                DMOD_LOG_ERROR("%s: the co-processor stopped answering - restarting it\n", context->iface_name);
                bus_set_state(context, BUS_DOWN);
                continue;
            }
            wait_bus(context, context->handshake_irq != NULL ? IRQ_IDLE_MS : context->poll_ms);
            continue;
        }

        /* Ready - clocked when there is something either way. Without a Data
         * Ready pin it may always have something: polled. */
        bool has_data = (context->file[FRIEND_DATA_READY] == NULL) || pin_high(context, FRIEND_DATA_READY);
        if (!to_send && !has_data)
        {
            wait_bus(context, context->data_ready_irq != NULL ? IRQ_IDLE_MS : context->poll_ms);
            continue;
        }
        if (!to_send && context->file[FRIEND_DATA_READY] == NULL &&
            dmosi_get_tick_count() - context->last_transfer_at < context->poll_ms)
        {
            wait_bus(context, context->poll_ms);
            continue;
        }

        (void)bus_next_frame(context, state, NULL);
        dmspi_transfer_t transfer = { context->tx_buf, context->rx_buf, FRAME_BUFFER_SIZE };
        if (Dmod_Ioctl(context->file[FRIEND_SPI], dmspi_ioctl_cmd_transfer, &transfer) != 0)
        {
            DMOD_LOG_ERROR("%s: SPI transfer failed\n", context->iface_name);
            bus_set_state(context, BUS_DOWN);
            retry_at = now + RETRY_MS;
            continue;
        }
        context->last_transfer_at = dmosi_get_tick_count();

        /* Then again: its answer, the rest of what it has */
        uint32_t retry_ms = 0;
        (void)on_received(context, state, &retry_ms);
        if (retry_ms != 0)
        {
            bus_set_state(context, BUS_DOWN);
            retry_at = context->last_transfer_at + retry_ms;
            continue;
        }
        if (state == BUS_STARTING && context->bus_state == BUS_UP)
            failures = 0;
    }

    close_nodes(context);
}
