#include "private.h"
#include <errno.h>
#include <string.h>

/*
 * What both transports share: the frames' meaning (the co-processor's init
 * event and the host's answer, RPC fragments, 802.3 frames), the next frame
 * to send, the state of the bus, and the bus thread, which runs the
 * transport of the configuration (bus_spi.c, bus_sdio.c).
 */

void bus_set_state(dmdrvi_context_t context, bus_state_t state)
{
    dmosi_mutex_lock(context->lock);
    bus_state_t was = context->bus_state;
    context->bus_state = state;
    dmosi_mutex_unlock(context->lock);

    if (was == BUS_UP && state != BUS_UP)
        wifi_bus_changed(context, false);
}

/* A restart of the co-processor begins: what was queued for the old one
 * is dropped, its capabilities are forgotten until its init event */
void bus_restart_begin(dmdrvi_context_t context)
{
    slotq_clear(&context->tx_control);
    slotq_clear(&context->tx_data);
    context->serial_len = 0;
    context->throttled  = false;

    /* Until its capabilities say: the SPI co-processor checks its init event's checksum, the SDIO one sends it without one (ESP-Hosted's
     * SDIO host starts without checksums too, and mirrors the capability it advertises) */
    dmosi_mutex_lock(context->lock);
    context->checksum     = (context->transport == TRANSPORT_SPI);
    context->info.chip_id = DMESPHOSTED_CHIP_UNKNOWN;
    context->info.resets++;
    dmosi_mutex_unlock(context->lock);

    context->started_at = context->last_transfer_at = dmosi_get_tick_count();
}

/* Its init event: answered, and from then on it is up. Returns how long to
 * wait before trying again when it cannot be used (0: it can). */
static uint32_t on_init(dmdrvi_context_t context, const priv_init_t *init)
{
    uint32_t fw = init->firmware_version;
    DMOD_LOG_INFO("%s: %s (0x%02x), ESP-Hosted %u.%u.%u, capabilities 0x%02x/0x%08x\n",
                  context->iface_name, dmesphosted_chip_name(init->chip_id), init->chip_id,
                  (unsigned)((fw >> 16) & 0xFF), (unsigned)((fw >> 8) & 0xFF), (unsigned)(fw & 0xFF),
                  init->capabilities, (unsigned)init->ext_capabilities);

    if (init->has_rpc_version && init->rpc_version != PRIV_RPC_VERSION)
    {
        DMOD_LOG_ERROR("%s: the co-processor speaks RPC version %u, this driver %u - flash it with "
                       "dmesphosted's coprocessor/ firmware\n",
                       context->iface_name, init->rpc_version, PRIV_RPC_VERSION);
        return BUS_INCOMPATIBLE_MS;
    }

    uint8_t     config[PRIV_HOST_CONFIG_MAX];
    slot_info_t info = { FRAME_IF_PRIV, 0, FRAME_PRIV_EVENT, 0 };
    info.len = (uint16_t)priv_build_host_config(config, init);

    /* A start: nothing queued before it means anything to it */
    slotq_clear(&context->tx_control);
    slotq_clear(&context->tx_data);
    context->serial_len = 0;
    (void)slotq_put(&context->tx_control, &info, config, 0);

    dmosi_mutex_lock(context->lock);
    context->checksum              = (init->capabilities & PRIV_CAP_CHECKSUM) != 0;
    context->info.chip_id          = init->chip_id;
    context->info.capabilities     = init->capabilities;
    context->info.ext_capabilities = init->ext_capabilities;
    context->info.firmware_version = init->firmware_version;
    bus_state_t was = context->bus_state;
    context->bus_state = BUS_UP;
    dmosi_mutex_unlock(context->lock);

    if (was == BUS_UP)
        DMOD_LOG_WARN("%s: the co-processor restarted by itself\n", context->iface_name);
    wifi_bus_changed(context, true);
    return 0;
}

void bus_count(dmdrvi_context_t context, uint32_t *counter)
{
    dmosi_mutex_lock(context->lock);
    (*counter)++;
    dmosi_mutex_unlock(context->lock);
}

static void on_serial(dmdrvi_context_t context, const frame_t *f)
{
    if (context->serial_len + f->len > RPC_MAX_MESSAGE)
    {
        DMOD_LOG_ERROR("%s: an RPC message over %u bytes - dropped\n", context->iface_name, RPC_MAX_MESSAGE);
        context->serial_len = 0;
        return;
    }
    memcpy(context->serial_buf + context->serial_len, f->payload, f->len);
    context->serial_len += f->len;
    if ((f->flags & FRAME_FLAG_MORE_FRAGMENT) == 0)
    {
        rpc_received(context, context->serial_buf, context->serial_len);
        context->serial_len = 0;
    }
}

/* A frame the co-processor sent; true when it was one (not empty).
 * *retry_ms is set when the co-processor cannot be used. */
bool bus_handle_frame(dmdrvi_context_t context, bus_state_t state, frame_result_t r, const frame_t *frame, uint32_t *retry_ms)
{
    const frame_t *f = frame;
    if (r != FRAME_OK && r != FRAME_EMPTY)
    {
        bus_count(context, &context->info.bad_frames);
        return false;
    }
    /* The SPI co-processor throttles in its frames' headers; the SDIO one by its interrupts (bus_sdio.c) */
    if (context->transport == TRANSPORT_SPI)
        context->throttled = (f->throttle == FRAME_THROTTLE_ON);
    if (r == FRAME_EMPTY)
        return false;

    switch (f->if_type)
    {
        case FRAME_IF_PRIV:
        {
            priv_init_t init;
            if (f->priv_pkt_type == FRAME_PRIV_EVENT && priv_parse_init(f->payload, f->len, &init))
                *retry_ms = on_init(context, &init);
            break;
        }
        case FRAME_IF_SERIAL:
            if (state == BUS_UP)
                on_serial(context, f);
            break;
        case FRAME_IF_STA:
        {
            slot_info_t info = { FRAME_IF_STA, 0, 0, f->len };
            dmosi_mutex_lock(context->lock);
            bool running = context->running;
            dmosi_mutex_unlock(context->lock);
            if (running && slotq_put(&context->rx_data, &info, f->payload, 0))
                bus_count(context, &context->info.rx_frames);
            else
                bus_count(context, &context->info.rx_dropped);
            break;
        }
        default:
            break;      /* SoftAP, HCI, ...: not used */
    }
    return true;
}

/* The next frame to send into tx_buf (its bytes, header and payload, into
 * *used); false: an empty one */
bool bus_next_frame(dmdrvi_context_t context, bus_state_t state, size_t *used)
{
    slot_info_t info;
    uint8_t    *payload = context->tx_buf + FRAME_HEADER_SIZE;
    bool        have = slotq_get(&context->tx_control, &info, payload, context->max_payload, 0);

    if (!have && state == BUS_UP && !context->throttled)
        have = slotq_get(&context->tx_data, &info, payload, context->max_payload, 0);

    frame_t f = { 0 };
    if (have)
    {
        f.if_type       = info.if_type;
        f.flags         = info.flags;
        f.priv_pkt_type = info.priv_pkt_type;
        f.seq_num       = context->seq++;
        f.payload       = payload;
        f.len           = info.len;
    }
    dmosi_mutex_lock(context->lock);
    bool checksum = context->checksum;
    dmosi_mutex_unlock(context->lock);
    size_t n = frame_encode(context->tx_buf, have ? &f : NULL, checksum);
    if (used != NULL)
        *used = n;
    return have;
}

void bus_wake(dmdrvi_context_t context)
{
    signal_once(context->bus_wake, &context->bus_wake_pending);
}

int bus_send_serial(dmdrvi_context_t context, const uint8_t *data, size_t len, int32_t timeout_ms)
{
    for (size_t at = 0; at < len; )
    {
        size_t      n = len - at;
        slot_info_t info = { FRAME_IF_SERIAL, 0, 0, 0 };
        if (n > context->max_payload)
        {
            n = context->max_payload;
            info.flags = FRAME_FLAG_MORE_FRAGMENT;
        }
        info.len = (uint16_t)n;
        if (!slotq_put(&context->tx_control, &info, data + at, timeout_ms))
            return -ETIMEDOUT;
        at += n;
        bus_wake(context);
    }
    return 0;
}

void bus_thread(void *arg)
{
    dmdrvi_context_t context = (dmdrvi_context_t)arg;
    if (context->transport == TRANSPORT_SDIO)
        sdio_bus_run(context);
    else
        spi_bus_run(context);
}
