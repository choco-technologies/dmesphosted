#ifndef DMESPHOSTED_PRIVATE_H
#define DMESPHOSTED_PRIVATE_H

#include "dmod.h"
#include "dmosi.h"
#include "dmnetif.h"
#include "dmesphosted.h"
#include "frame.h"
#include "priv.h"
#include "rpc_msg.h"

/* Magic set to "ESPH" */
#define DMESPHOSTED_CONTEXT_MAGIC   0x45535048

/* friend_role of the nodes the driver uses (all in its friends_group) */
#define FRIEND_ROLE_SPI             "spi_bus"       /* dmspi, the bus (its CS is dmspi's friend) */
#define FRIEND_ROLE_HANDSHAKE       "handshake"     /* dmgpio input: the co-processor is ready */
#define FRIEND_ROLE_DATA_READY      "data_ready"    /* dmgpio input: ... and has something */
#define FRIEND_ROLE_RESET           "reset"         /* dmgpio output: LOW >= 2 ms restarts it */
#define FRIEND_ROLE_SDIO            "sdio"          /* dmsdio (card=io): the card node of the co-processor (bus=sdio) */

typedef enum
{
    FRIEND_SPI = 0,
    FRIEND_HANDSHAKE,
    FRIEND_DATA_READY,
    FRIEND_RESET,
    FRIEND_SDIO,
    FRIEND_COUNT
} friend_t;

/* How the co-processor is reached (bus= of the configuration) */
typedef enum
{
    TRANSPORT_SPI = 0,              /* dmspi + the Handshake / Data Ready / Reset pins (bus_spi.c) */
    TRANSPORT_SDIO,                 /* an SDIO card of dmsdio (bus_sdio.c) */
} transport_t;

/* An SDIO co-processor's frames: its buffers are 1536 bytes (ESP_RX_BUFFER_SIZE), header included */
#define SDIO_BUFFER_SIZE            1536u
#define SDIO_MAX_PAYLOAD            (SDIO_BUFFER_SIZE - FRAME_HEADER_SIZE)
/* What the host takes from it at a time: it streams its frames one after another */
#define SDIO_RX_BUFFER_SIZE         (4u * SDIO_BUFFER_SIZE)

/* Waited before trying again a co-processor that does not speak our RPC */
#define BUS_INCOMPATIBLE_MS         30000u

/* The longest RPC message (a scan's records: well under it) */
#define RPC_MAX_MESSAGE             4096u

/* ---- Frame queues (queue.c) ---- */

typedef struct
{
    uint8_t     if_type;
    uint8_t     flags;
    uint8_t     priv_pkt_type;
    uint16_t    len;
} slot_info_t;

typedef struct slot slot_t;

typedef struct
{
    slot_t             *slots;
    uint32_t            count;
    uint32_t            head;       /* Oldest */
    uint32_t            used;
    dmosi_mutex_t       lock;
    dmosi_semaphore_t   items;      /* One per slot in use */
    dmosi_semaphore_t   room;       /* One per free slot */
} slotq_t;

int  slotq_init(slotq_t *q, uint32_t count);
void slotq_deinit(slotq_t *q);
/* Copies a frame in; false when no slot was free within timeout_ms */
bool slotq_put(slotq_t *q, const slot_info_t *info, const void *data, int32_t timeout_ms);
/* The oldest frame, its data (at most size bytes) into buf (NULL: dropped) */
bool slotq_get(slotq_t *q, slot_info_t *info, void *buf, size_t size, int32_t timeout_ms);
uint32_t slotq_used(slotq_t *q);
void slotq_clear(slotq_t *q);

/* ---- The context ---- */

typedef enum
{
    BUS_DOWN = 0,                   /* Not reached: the nodes not there, or to be restarted */
    BUS_STARTING,                   /* Restarted, waiting for its init event */
    BUS_UP,                         /* The init event answered: RPC and frames go */
} bus_state_t;

struct dmdrvi_context
{
    uint32_t                magic;

    /* Configuration */
    transport_t             transport;
    size_t                  max_payload;        /* Of a frame on this transport (FRAME_MAX_PAYLOAD, SDIO_MAX_PAYLOAD) */
    char                   *iface_name;         /* dmnetif's name of the interface */
    char                   *handshake_irq;      /* dmhaman names of the pins' interrupts (NULL: polled) */
    char                   *data_ready_irq;
    uint32_t                poll_ms;            /* The bus looked at without an interrupt */
    int                     priority;           /* Of the threads */
    int32_t                 tx_power;           /* Quarter dBm (esp_wifi_set_max_tx_power), 0: its own */
    uint32_t                power_save;         /* RPC_WIFI_PS_*: esp_wifi_set_ps() */
    bool                    legacy_mac_rpc;     /* Its firmware has Req_GetMACAddress only (no Req_IfaceMacAddrSetGet) */

    dmosi_mutex_t           lock;               /* What follows, unless said otherwise */

    char                   *friend_path[FRIEND_COUNT];
    bool                    friends_changed;
    bool                    reset_requested;    /* The control thread asks for a restart */

    bus_state_t             bus_state;
    bool                    checksum;           /* The co-processor checks / sends frame checksums */
    dmesphosted_info_t      info;

    dmdrvi_wifi_state_t     state;
    dmdrvi_wifi_status_t    status;
    dmdrvi_wifi_connect_t   network;            /* What to connect to ("" none) */
    bool                    wifi_started;
    bool                    wifi_off;           /* Switched off (DMDRVI_IOCTL_WIFI_SET_ENABLED): its Wi-Fi is stopped and stays so, also after it restarts */
    uint32_t                connect_at;         /* Tick: (re)connect from then on */
    uint32_t                connect_backoff_ms;
    uint32_t                connecting_since;
    bool                    running;            /* DMDRVI_IOCTL_NET_START */
    dmnetif_iface_t         iface;              /* NULL until the co-processor has answered */
    char                   *node_path;          /* Its devfs node (path_ready), what dmnetif opens */
    dmosi_mutex_t           iface_lock;         /* Serializes registering the interface */

    /* Threads */
    dmosi_process_t         process;
    dmosi_thread_t          bus_thread;
    dmosi_thread_t          control_thread;
    volatile bool           stopping;
    dmosi_semaphore_t       bus_wake;           /* A pin's interrupt, a frame to send */
    dmosi_semaphore_t       control_wake;       /* A state to act on */
    volatile bool           bus_wake_pending;   /* Posted, not taken yet (see signal_once()) */
    bool                    pin_levels_by_irq;  /* Both pins have interrupts (both edges): their levels below */
    volatile bool           handshake_level;    /* As the last interrupt saw it */
    volatile bool           data_ready_level;
    volatile bool           control_wake_pending;

    /* The bus - the bus thread's alone */
    void                   *file[FRIEND_COUNT];
    uint8_t                *tx_buf;             /* FRAME_BUFFER_SIZE */
    uint8_t                *rx_buf;
    uint8_t                *serial_buf;         /* RPC message being put together (RPC_MAX_MESSAGE) */
    size_t                  serial_len;
    uint16_t                seq;
    bool                    throttled;
    uint32_t                started_at;         /* Tick of the restart */
    uint32_t                last_transfer_at;

    /* The SDIO transport (bus_sdio.c) - the bus thread's alone */
    uint32_t                sdio_rx_count;      /* Bytes taken from the co-processor (mod SDIO_RX_BYTE_MAX) */
    uint32_t                sdio_tx_count;      /* Its buffers used by the host (mod SDIO_TX_BUFFER_MAX) */
    uint32_t                sdio_credits;       /* Its free buffers, as last read and since used */
    uint8_t                *sdio_rx_buf;        /* SDIO_RX_BUFFER_SIZE: what it streams, frame after frame */
    uint32_t                sdio_rx_kept;       /* The start of a frame the last read ended in, at sdio_rx_buf's start */
    bool                    sdio_power_cycle;   /* The next bring-up restarts the card (dmsdio_ioctl_cmd_card_reset) */

    slotq_t                 tx_control;         /* PRIV and SERIAL frames */
    slotq_t                 tx_data;            /* 802.3 frames to send */
    slotq_t                 rx_data;            /* 802.3 frames received */

    /* RPC - any thread but the bus thread */
    dmosi_mutex_t           rpc_lock;           /* One call at a time */
    dmosi_mutex_t           scan_lock;          /* One scan at a time */
    dmosi_semaphore_t       rpc_done;
    dmosi_semaphore_t       scan_done;
    volatile bool           scan_done_pending;
    uint32_t                rpc_wait_id;        /* Response waited for (under lock), 0 none */
    uint32_t                rpc_uid;
    uint8_t                *rpc_buf;            /* The request out, then the response in */
    size_t                  rpc_len;
    uint8_t                *rpc_out;            /* The request wrapped */
};

static inline bool is_valid_context(dmdrvi_context_t context)
{
    return context != NULL && context->magic == DMESPHOSTED_CONTEXT_MAGIC;
}

/*
 * A wake-up: a binary semaphore posted at most once until it is taken - an
 * interrupt may come again and again before its thread runs, and a post on
 * a posted semaphore is an error dmosi logs. ISR-safe.
 */
static inline void signal_once(dmosi_semaphore_t sem, volatile bool *pending)
{
    if (!*pending)
    {
        *pending = true;
        (void)dmosi_semaphore_post(sem, 1);
    }
}

/* Waits for the wake-up (or the timeout); true when it came */
static inline bool wait_signal(dmosi_semaphore_t sem, volatile bool *pending, int32_t timeout_ms)
{
    bool got = dmosi_semaphore_wait(sem, 1, timeout_ms) == 0;
    *pending = false;
    return got;
}

/* ---- bus.c: what the transports share, the bus thread ---- */

void bus_thread(void *arg);
void bus_set_state(dmdrvi_context_t context, bus_state_t state);
void bus_count(dmdrvi_context_t context, uint32_t *counter);
/* A restart begins: the queues dropped, the co-processor's capabilities forgotten, started_at */
void bus_restart_begin(dmdrvi_context_t context);
/* A received frame (frame_decode()'s result); true when it was one. *retry_ms: the co-processor cannot be used for so long */
bool bus_handle_frame(dmdrvi_context_t context, bus_state_t state, frame_result_t r, const frame_t *frame, uint32_t *retry_ms);
/* The next frame to send into tx_buf (its bytes into *used); false: an empty one */
bool bus_next_frame(dmdrvi_context_t context, bus_state_t state, size_t *used);

/* ---- bus_spi.c, bus_sdio.c: the transports (the bus thread) ---- */

void spi_bus_run(dmdrvi_context_t context);
void sdio_bus_run(dmdrvi_context_t context);
/* Wakes the bus thread (an interrupt, a frame queued) */
void bus_wake(dmdrvi_context_t context);
/* Queues an RPC message (wrapped) on FRAME_IF_SERIAL, in fragments */
int  bus_send_serial(dmdrvi_context_t context, const uint8_t *data, size_t len, int32_t timeout_ms);

/* ---- rpc.c ---- */

typedef void (*rpc_build_t)(pb_writer_t *w, const void *arg);
typedef int  (*rpc_read_t)(const rpc_message_t *resp, void *arg);

/**
 * One RPC call: the request (msg_id, its payload by @p build), then waits
 * for its response and hands it to @p read (both may be NULL). Returns 0,
 * -ENODEV (no co-processor), -ETIMEDOUT, -EIO (it answered an error: the
 * esp_err_t is logged), or what @p read returns.
 */
int  rpc_call(dmdrvi_context_t context, uint32_t msg_id, rpc_build_t build, const void *build_arg,
              rpc_read_t read, void *read_arg, uint32_t timeout_ms);
/* The bus thread: an RPC message put together from its frames */
void rpc_received(dmdrvi_context_t context, const uint8_t *data, size_t len);

/* ---- wifi.c: the Wi-Fi on top ---- */

void control_thread(void *arg);
/* The bus thread: an RPC event */
void wifi_event(dmdrvi_context_t context, const rpc_message_t *event);
/* The bus thread: the co-processor (re)started or was lost */
bool iface_ensure(dmdrvi_context_t context);
void wifi_bus_changed(dmdrvi_context_t context, bool up);

int  wifi_connect(dmdrvi_context_t context, const dmdrvi_wifi_connect_t *network);
int  wifi_disconnect(dmdrvi_context_t context);
/* The switch of its Wi-Fi (DMDRVI_IOCTL_WIFI_SET_ENABLED) */
int  wifi_set_enabled(dmdrvi_context_t context, bool enabled);
int  wifi_scan(dmdrvi_context_t context, dmdrvi_wifi_scan_t *scan);
void wifi_get_status(dmdrvi_context_t context, dmdrvi_wifi_status_t *status);

#endif /* DMESPHOSTED_PRIVATE_H */
