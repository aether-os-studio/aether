#include "rndis.h"
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-service.h>

#define MSG_PACKET 0x00000001U
#define MSG_INITIALIZE 0x00000002U
#define MSG_QUERY 0x00000004U
#define MSG_SET 0x00000005U
#define MSG_INDICATE 0x00000007U
#define MSG_KEEPALIVE 0x00000008U
#define MSG_COMPLETION 0x80000000U
#define OID_PERMANENT_ADDRESS 0x01010101U
#define OID_PACKET_FILTER 0x0001010eU
#define OID_MEDIA_CONNECT_STATUS 0x00010114U
#define STATUS_MEDIA_CONNECT 0x4001000bU
#define STATUS_MEDIA_DISCONNECT 0x4001000cU
/* Directed, broadcast, all multicast and promiscuous, as Linux asks for. */
#define PACKET_FILTER 0x2dU
#define RESPONSE_AVAILABLE 1U
#define PACKET_HEADER 44U
#define ETHERNET_HEADER 14U

/* Linux reads responses into 1025 bytes; some devices want no larger request.
 */
#define CONTROL_OFFSET 0U
#define CONTROL_SIZE 1025U
#define NOTIFY_OFFSET 2048U
#define NOTIFY_SIZE 16U
/* Two transmit batches: one on the wire while the other fills. */
#define TX_OFFSET 4096U
#define TX_SIZE 16384U
#define TX_PACKETS 32U
/* Offered to the device in INITIALIZE, so it may batch received frames. */
#define RX_OFFSET (TX_OFFSET + 2U * TX_SIZE)
#define RX_SIZE 16384U
#define RX_SLOTS 64U
#define RX_SLOT_SIZE 2048U
#define CONTROL_TIMEOUT_MS 5000U
#define TX_TIMEOUT_MS 5000U
#define IDLE_TIMEOUT_MS 60000U
#define FETCH_INTERVAL INT64_C(20000000)
#define FETCH_ATTEMPTS 100U
#define START_TIMEOUT INT64_C(10000000000)

_Static_assert(RX_OFFSET + RX_SIZE <= USB_MAX_TRANSFER, "RNDIS buffer layout");
_Static_assert(RX_SLOTS == 64U, "RX slots fill one bitmap");

enum step {
    STEP_INITIALIZE,
    STEP_ADDRESS,
    STEP_MEDIA,
    STEP_FILTER,
    STEP_READY
};

enum phase { CONTROL_IDLE, CONTROL_SEND, CONTROL_ANSWER, CONTROL_FETCH };

/* running covers a transfer and a halt clearing alike. */
struct pipe {
    uint8_t endpoint;
    bool running, done, clearing;
    int status;
    uint32_t actual;
};

struct tx_entry {
    void *context;
    net_device_complete complete;
    uint32_t length;
};

struct tx_batch {
    struct tx_entry entries[TX_PACKETS];
    uint32_t bytes, count, last;
};

struct rndis {
    struct usb_client client;
    struct pipe control, notify, rx, tx;
    uint8_t interface, phase, step, staging;
    uint16_t out_packet, mtu;
    uint8_t mac[6];
    /* expect is the completion type awaited for request, or 0. */
    uint32_t request, expect, attempts, keepalive;
    uint32_t tx_limit, tx_packets, alignment;
    bool answer_keepalive, response_available, ready, link_up;
    int failure;
    int64_t fetch_at, deadline;
    struct tx_batch batches[2];
    uint64_t rx_free;
    uint16_t rx_retained;
    uint8_t *rx_slots;
    net_device_rx_callback rx_callback;
    void *rx_context;
};

static uint8_t *at(struct rndis *rndis, size_t offset) {
    return (uint8_t *)rndis->client.buffer.mapping + offset;
}

static void report(const char *what, int result) {
    char line[96];
    int length =
        usnprintf(line, sizeof(line), "usb-rndis: %s (%d)", what, result);
    if (length > 0)
        (void)aether_log_print(
            AETHER_LOG_ERROR, line,
            (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}

static void pipe_done(void *context, int status, uint32_t actual) {
    struct pipe *pipe = context;
    pipe->running = false;
    pipe->done = true;
    pipe->status = status;
    pipe->actual = actual;
}

static int start(struct rndis *rndis, struct pipe *pipe,
                 const struct usb_transfer *transfer) {
    int result = usb_client_submit(&rndis->client, transfer, pipe_done, pipe);
    pipe->running = result == AETHER_OK;
    return result;
}

static int stream(struct rndis *rndis, struct pipe *pipe, size_t offset,
                  uint32_t length, uint8_t type, uint32_t timeout) {
    struct usb_transfer transfer = {.buffer = &rndis->client.buffer,
                                    .offset = offset,
                                    .length = length,
                                    .timeout_ms = timeout,
                                    .flags = USB_SHORT_OK,
                                    .endpoint = pipe->endpoint,
                                    .type = type};
    return start(rndis, pipe, &transfer);
}

static int control_transfer(struct rndis *rndis, uint8_t phase,
                            uint32_t length) {
    bool input = phase == CONTROL_FETCH;
    struct usb_transfer transfer = {
        .buffer = &rndis->client.buffer,
        .offset = CONTROL_OFFSET,
        .length = length,
        .timeout_ms = CONTROL_TIMEOUT_MS,
        .flags = USB_SHORT_OK,
        .type = USB_CONTROL,
        /* GET_ENCAPSULATED_RESPONSE or SEND_ENCAPSULATED_COMMAND. */
        .setup = {.request_type = (uint8_t)(input ? 0xa1U : 0x21U),
                  .request = (uint8_t)(input ? 1U : 0U),
                  .index = rndis->interface,
                  .length = (uint16_t)length}};
    int result = start(rndis, &rndis->control, &transfer);
    if (result == AETHER_OK)
        rndis->phase = phase;
    return result;
}

/* Every host message starts with its type, its length and a request id. */
static uint8_t *message(struct rndis *rndis, uint32_t length) {
    uint8_t *bytes = at(rndis, CONTROL_OFFSET);
    memset(bytes, 0, length);
    if (++rndis->request == 0)
        ++rndis->request;
    usb_put_le32(bytes + 4, length);
    usb_put_le32(bytes + 8, rndis->request);
    return bytes;
}

static int command(struct rndis *rndis, uint32_t type, uint32_t length) {
    usb_put_le32(at(rndis, CONTROL_OFFSET), type);
    rndis->expect = type | MSG_COMPLETION;
    rndis->attempts = FETCH_ATTEMPTS;
    return control_transfer(rndis, CONTROL_SEND, length);
}

static int next_step(struct rndis *rndis) {
    uint8_t *bytes;
    switch (rndis->step) {
    case STEP_INITIALIZE:
        bytes = message(rndis, 24);
        usb_put_le32(bytes + 12, 1); /* major version */
        usb_put_le32(bytes + 20, RX_SIZE);
        return command(rndis, MSG_INITIALIZE, 24);
    case STEP_ADDRESS:
    case STEP_MEDIA: {
        /* A zeroed buffer of the expected size goes along, as from Linux. */
        uint32_t size = rndis->step == STEP_ADDRESS ? 48U : 4U;
        bytes = message(rndis, 28U + size);
        usb_put_le32(bytes + 12, rndis->step == STEP_ADDRESS
                                     ? OID_PERMANENT_ADDRESS
                                     : OID_MEDIA_CONNECT_STATUS);
        usb_put_le32(bytes + 16, size);
        usb_put_le32(bytes + 20, 20);
        return command(rndis, MSG_QUERY, 28U + size);
    }
    case STEP_FILTER:
        bytes = message(rndis, 32);
        usb_put_le32(bytes + 12, OID_PACKET_FILTER);
        usb_put_le32(bytes + 16, 4);
        usb_put_le32(bytes + 20, 20);
        usb_put_le32(bytes + 28, PACKET_FILTER);
        return command(rndis, MSG_SET, 32);
    default:
        return AETHER_OK;
    }
}

/* There is no entropy service; the clock and the device's own address stand
 * in, which is enough to keep two identical devices apart. */
static void random_address(uint8_t mac[6]) {
    uint64_t value = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    for (size_t i = 0; i < 6; ++i)
        value = (value ^ mac[i]) * UINT64_C(0x100000001b3);
    value ^= value >> 31;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 29;
    for (size_t i = 0; i < 6; ++i)
        mac[i] = (uint8_t)(value >> (i * 8U));
    mac[0] = (uint8_t)((mac[0] & 0xfeU) | 0x02U);
}

static int completed(struct rndis *rndis, const uint8_t *bytes,
                     uint32_t length) {
    uint32_t status = usb_get_le32(bytes + 12);
    const uint8_t *info = NULL;
    uint32_t size = 0;
    if (rndis->step == STEP_ADDRESS || rndis->step == STEP_MEDIA) {
        uint32_t offset = length >= 24 ? usb_get_le32(bytes + 20) : UINT32_MAX;
        size = length >= 24 ? usb_get_le32(bytes + 16) : 0;
        if (offset > length - 8U || size > length - 8U - offset)
            status = UINT32_MAX;
        else
            info = bytes + 8 + offset;
    }
    switch (rndis->step) {
    case STEP_INITIALIZE: {
        /* Medium 0 is 802.3; nothing else carries Ethernet frames. */
        if (length < 52 || status != 0 || usb_get_le32(bytes + 28) != 0)
            return AETHER_NOT_SUPPORTED;
        uint32_t packets = usb_get_le32(bytes + 32);
        uint32_t transfer = usb_get_le32(bytes + 36);
        uint32_t alignment = usb_get_le32(bytes + 40);
        rndis->tx_limit =
            transfer != 0 && transfer < TX_SIZE ? transfer : TX_SIZE;
        /* A frame, its header and the byte that keeps a transfer short. */
        if (rndis->tx_limit <= PACKET_HEADER + ETHERNET_HEADER + 1U + 68U)
            return AETHER_NOT_SUPPORTED;
        uint32_t room = rndis->tx_limit - PACKET_HEADER - ETHERNET_HEADER - 1U;
        rndis->mtu = (uint16_t)(room < 1500U ? room : 1500U);
        rndis->tx_packets = packets == 0           ? 1U
                            : packets > TX_PACKETS ? TX_PACKETS
                                                   : packets;
        rndis->alignment = alignment <= 12U ? 1U << alignment : 1U;
        break;
    }
    case STEP_ADDRESS:
        if (status != 0 || size < 6)
            return AETHER_NOT_SUPPORTED;
        memcpy(rndis->mac, info, sizeof(rndis->mac));
        /* As in Linux: some modems hand every unit the same local address. */
        if ((rndis->mac[0] & 0x02U) != 0)
            random_address(rndis->mac);
        break;
    case STEP_MEDIA:
        /* Optional: a device that cannot tell is taken to be connected. */
        if (status == 0 && size >= 4)
            rndis->link_up = usb_get_le32(info) == 0;
        break;
    case STEP_FILTER:
        if (status != 0)
            return AETHER_NOT_SUPPORTED;
        rndis->ready = true;
        break;
    default:
        break;
    }
    ++rndis->step;
    return AETHER_OK;
}

/* Handle one message from the device; *matched reports the awaited reply. */
static int response(struct rndis *rndis, bool *matched) {
    const uint8_t *bytes = at(rndis, CONTROL_OFFSET);
    uint32_t actual = rndis->control.actual;
    uint32_t type = usb_get_le32(bytes);
    uint32_t length = usb_get_le32(bytes + 4);
    *matched = false;
    if (length < 12 || length > actual)
        return AETHER_OK;
    if (type == MSG_INDICATE) {
        uint32_t status = usb_get_le32(bytes + 8);
        if (status == STATUS_MEDIA_CONNECT)
            rndis->link_up = true;
        else if (status == STATUS_MEDIA_DISCONNECT)
            rndis->link_up = false;
    } else if (type == MSG_KEEPALIVE) {
        rndis->keepalive = usb_get_le32(bytes + 8);
        rndis->answer_keepalive = true;
    } else if (rndis->expect != 0 && type == rndis->expect && length >= 16 &&
               usb_get_le32(bytes + 8) == rndis->request) {
        rndis->expect = 0;
        *matched = true;
        return completed(rndis, bytes, length);
    }
    return AETHER_OK;
}

static int control_done(struct rndis *rndis, int64_t now) {
    struct pipe *pipe = &rndis->control;
    uint8_t phase = rndis->phase;
    pipe->done = false;
    rndis->phase = CONTROL_IDLE;
    if (pipe->status == AETHER_CLOSED)
        return AETHER_CLOSED;
    if (phase == CONTROL_ANSWER)
        return AETHER_OK; /* A lost keepalive reply is the device's to retry. */
    if (phase == CONTROL_SEND) {
        rndis->fetch_at = now;
        return pipe->status;
    }
    /* An empty reply is a single zero byte; some devices stall instead. */
    if (pipe->status != AETHER_OK || pipe->actual < 8) {
        rndis->fetch_at = now + FETCH_INTERVAL;
        return AETHER_OK;
    }
    bool matched;
    int result = response(rndis, &matched);
    /* Whatever else came may have more queued behind it. */
    if (!matched) {
        rndis->response_available = rndis->expect == 0;
        rndis->fetch_at = now;
    }
    return result;
}

static int control_pump(struct rndis *rndis, int64_t now) {
    if (rndis->control.running)
        return AETHER_OK;
    if (rndis->answer_keepalive) {
        uint8_t *bytes = at(rndis, CONTROL_OFFSET);
        memset(bytes, 0, 16);
        usb_put_le32(bytes, MSG_KEEPALIVE | MSG_COMPLETION);
        usb_put_le32(bytes + 4, 16);
        usb_put_le32(bytes + 8, rndis->keepalive);
        int result = control_transfer(rndis, CONTROL_ANSWER, 16);
        if (result == AETHER_OK)
            rndis->answer_keepalive = false;
        return result;
    }
    if (rndis->expect != 0) {
        if (now < rndis->fetch_at)
            return AETHER_OK;
        if (rndis->attempts == 0)
            return AETHER_TIMED_OUT;
        --rndis->attempts;
        return control_transfer(rndis, CONTROL_FETCH, CONTROL_SIZE);
    }
    if (rndis->response_available) {
        int result = control_transfer(rndis, CONTROL_FETCH, CONTROL_SIZE);
        if (result == AETHER_OK)
            rndis->response_available = false;
        return result;
    }
    return rndis->step != STEP_READY ? next_step(rndis) : AETHER_OK;
}

/* A finished pipe reports *finished; a stalled one is cleared to restart. */
static int settle(struct rndis *rndis, struct pipe *pipe, bool *finished) {
    *finished = false;
    if (!pipe->done)
        return AETHER_OK;
    pipe->done = false;
    if (pipe->status == AETHER_CLOSED)
        return AETHER_CLOSED;
    if (pipe->clearing) {
        pipe->clearing = false;
        return pipe->status;
    }
    *finished = true;
    if (pipe->status != USB_STALL)
        return AETHER_OK;
    int result =
        usb_client_clear_halt(&rndis->client, pipe->endpoint, pipe_done, pipe);
    pipe->running = pipe->clearing = result == AETHER_OK;
    return result;
}

static void release(struct rndis *rndis, uint16_t slot) {
    if (slot >= RX_SLOTS)
        return;
    uint64_t bit = UINT64_C(1) << slot;
    if ((rndis->rx_free & bit) != 0)
        return;
    rndis->rx_free |= bit;
    --rndis->rx_retained;
}

static void deliver(struct rndis *rndis, const uint8_t *frame,
                    uint32_t length) {
    if (length < ETHERNET_HEADER || length > RX_SLOT_SIZE ||
        rndis->rx_free == 0)
        return;
    uint16_t slot = (uint16_t)__builtin_ctzll(rndis->rx_free);
    rndis->rx_free &= ~(UINT64_C(1) << slot);
    ++rndis->rx_retained;
    uint8_t *data = rndis->rx_slots + (size_t)slot * RX_SLOT_SIZE;
    memcpy(data, frame, length);
    if (rndis->rx_callback == NULL)
        release(rndis, slot);
    else
        rndis->rx_callback(rndis->rx_context, data, length, slot);
}

/* One transfer may carry several packet messages, as Linux's rndis_host
 * accepts; zero padding after the last one ends the walk. */
static void unpack(struct rndis *rndis, uint32_t actual) {
    const uint8_t *bytes = at(rndis, RX_OFFSET);
    while (actual >= PACKET_HEADER) {
        uint32_t type = usb_get_le32(bytes);
        uint32_t length = usb_get_le32(bytes + 4);
        uint32_t offset = usb_get_le32(bytes + 8);
        uint32_t size = usb_get_le32(bytes + 12);
        if (type != MSG_PACKET || length < PACKET_HEADER || length > actual ||
            offset > length - 8U || size > length - 8U - offset)
            break;
        deliver(rndis, bytes + 8 + offset, size);
        bytes += length;
        actual -= length;
    }
}

static void transmitted(struct tx_batch *batch, int status) {
    for (uint32_t i = 0; i < batch->count; ++i)
        if (batch->entries[i].complete != NULL)
            batch->entries[i].complete(batch->entries[i].context, status,
                                       batch->entries[i].length);
    batch->count = batch->bytes = batch->last = 0;
}

static int submit(struct rndis *rndis) {
    struct tx_batch *batch = &rndis->batches[rndis->staging];
    if (batch->count == 0)
        return AETHER_OK;
    if (rndis->tx.running)
        return AETHER_BUSY;
    size_t base = TX_OFFSET + (size_t)rndis->staging * TX_SIZE;
    /* A transfer filling its last USB packet would need a zero length packet
     * to end. One byte more in the last message ends it short instead; unlike
     * Linux's bare pad byte, QEMU's usb-net then has nothing left over. */
    if (batch->bytes % rndis->out_packet == 0) {
        uint8_t *last = at(rndis, base + batch->last);
        usb_put_le32(last + 4, usb_get_le32(last + 4) + 1U);
        *at(rndis, base + batch->bytes) = 0;
        ++batch->bytes;
    }
    int result =
        stream(rndis, &rndis->tx, base, batch->bytes, USB_BULK, TX_TIMEOUT_MS);
    if (result == AETHER_OK)
        rndis->staging = (uint8_t)(rndis->staging ^ 1U);
    return result;
}

static int transmit_fill(void *context, uint32_t length, net_device_fill fill,
                         void *source, void *completion_context,
                         net_device_complete complete) {
    struct rndis *rndis = context;
    if (!rndis->ready || rndis->failure != AETHER_OK)
        return AETHER_CLOSED;
    if (length < ETHERNET_HEADER || length > rndis->mtu + ETHERNET_HEADER)
        return AETHER_INVALID;
    uint32_t size = PACKET_HEADER + length;
    if (rndis->tx_packets > 1)
        size = (size + rndis->alignment - 1U) & ~(rndis->alignment - 1U);
    struct tx_batch *batch = &rndis->batches[rndis->staging];
    if (batch->count == rndis->tx_packets ||
        size + 1U > rndis->tx_limit - batch->bytes) {
        if (batch->count == 0)
            return AETHER_INVALID;
        int result = submit(rndis);
        if (result != AETHER_OK)
            return result;
        batch = &rndis->batches[rndis->staging];
        if (batch->count != 0)
            return AETHER_BUSY;
    }
    uint8_t *bytes =
        at(rndis, TX_OFFSET + (size_t)rndis->staging * TX_SIZE + batch->bytes);
    memset(bytes, 0, PACKET_HEADER);
    usb_put_le32(bytes, MSG_PACKET);
    usb_put_le32(bytes + 4, size);
    usb_put_le32(bytes + 8, PACKET_HEADER - 8U);
    usb_put_le32(bytes + 12, length);
    if (!fill(source, bytes + PACKET_HEADER, length))
        return AETHER_INVALID;
    memset(bytes + PACKET_HEADER + length, 0, size - PACKET_HEADER - length);
    batch->entries[batch->count++] =
        (struct tx_entry){completion_context, complete, length};
    batch->last = batch->bytes;
    batch->bytes += size;
    return AETHER_OK;
}

static int service(struct rndis *rndis) {
    int result = usb_client_poll(&rndis->client);
    if (result != AETHER_OK)
        return result;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    bool finished;
    result = settle(rndis, &rndis->notify, &finished);
    if (result != AETHER_OK)
        return result;
    if (finished && rndis->notify.status == AETHER_OK &&
        rndis->notify.actual >= 4 &&
        usb_get_le32(at(rndis, NOTIFY_OFFSET)) == RESPONSE_AVAILABLE)
        rndis->response_available = true;
    if (rndis->control.done) {
        result = control_done(rndis, now);
        if (result != AETHER_OK)
            return result;
    }
    result = settle(rndis, &rndis->rx, &finished);
    if (result != AETHER_OK)
        return result;
    if (finished && rndis->rx.status == AETHER_OK)
        unpack(rndis, rndis->rx.actual);
    result = settle(rndis, &rndis->tx, &finished);
    if (result != AETHER_OK)
        return result;
    if (finished)
        transmitted(&rndis->batches[rndis->staging ^ 1U], rndis->tx.status);
    if (!rndis->ready && now >= rndis->deadline)
        return AETHER_TIMED_OUT;
    result = control_pump(rndis, now);
    if (result == AETHER_OK && rndis->notify.endpoint != 0 &&
        !rndis->notify.running)
        result = stream(rndis, &rndis->notify, NOTIFY_OFFSET, NOTIFY_SIZE,
                        USB_INTERRUPT, IDLE_TIMEOUT_MS);
    if (result == AETHER_OK && rndis->ready && !rndis->rx.running)
        result = stream(rndis, &rndis->rx, RX_OFFSET, RX_SIZE, USB_BULK,
                        IDLE_TIMEOUT_MS);
    if (result == AETHER_OK && rndis->ready)
        result = submit(rndis);
    /* Each pipe has its own request slot, so BUSY is only ever transient. */
    return result == AETHER_BUSY ? AETHER_OK : result;
}

static int poll(void *context) {
    struct rndis *rndis = context;
    if (rndis->failure == AETHER_OK) {
        bool ready = rndis->ready;
        rndis->failure = service(rndis);
        if (rndis->failure != AETHER_OK && rndis->failure != AETHER_CLOSED)
            report(ready ? "device failed" : "bring-up failed", rndis->failure);
    }
    return rndis->failure;
}

static void kick(void *context) {
    struct rndis *rndis = context;
    if (rndis->ready && rndis->failure == AETHER_OK) {
        int result = submit(rndis);
        if (result != AETHER_OK && result != AETHER_BUSY)
            rndis->failure = result;
    }
}

static int ready(void *context) {
    const struct rndis *rndis = context;
    return rndis->failure != AETHER_OK ? rndis->failure
           : rndis->ready              ? AETHER_OK
                                       : AETHER_BUSY;
}

static void set_rx_callback(void *context, net_device_rx_callback callback,
                            void *callback_context) {
    struct rndis *rndis = context;
    rndis->rx_callback = callback;
    rndis->rx_context = callback_context;
}

static void release_rx(void *context, uint16_t slot) { release(context, slot); }

static void get_info(void *context, struct net_device_info *info) {
    const struct rndis *rndis = context;
    memcpy(info->mac, rndis->mac, sizeof(info->mac));
    info->mtu = rndis->mtu;
    info->max_frame = rndis->mtu + ETHERNET_HEADER;
    info->link_up =
        rndis->ready && rndis->failure == AETHER_OK && rndis->link_up;
    info->rx_capacity = RX_SLOTS;
    info->rx_retained = rndis->rx_retained;
}

/* Received frames are copies, so retained slots outlive the USB session. */
static void stop(void *context) {
    struct rndis *rndis = context;
    if (rndis->failure == AETHER_OK)
        rndis->failure = AETHER_CLOSED;
    rndis->ready = false;
    usb_client_close(&rndis->client);
    transmitted(&rndis->batches[0], AETHER_CLOSED);
    transmitted(&rndis->batches[1], AETHER_CLOSED);
}

static void destroy(void *context) {
    struct rndis *rndis = context;
    ufree(rndis->rx_slots);
    ufree(rndis);
}

static const struct net_device_ops operations = {
    .transmit_fill = transmit_fill,
    .poll = poll,
    .kick = kick,
    .set_rx_callback = set_rx_callback,
    .release_rx = release_rx,
    .get_info = get_info,
    .ready = ready,
    .stop = stop,
    .destroy = destroy,
};

/* Control interfaces Linux's rndis_host binds: CDC with a vendor protocol,
 * wireless RNDIS as phones tether with, and the miscellaneous class one. */
static bool control_interface(const struct usb_interface *interface) {
    return (interface->class == 0x02 && interface->subclass == 0x02 &&
            interface->protocol == 0xff) ||
           (interface->class == 0xe0 && interface->subclass == 0x01 &&
            interface->protocol == 0x03) ||
           (interface->class == 0xef && interface->subclass == 0x04 &&
            interface->protocol == 0x01);
}

static bool bulk_pair(struct rndis *rndis,
                      const struct usb_configuration *configuration,
                      const struct usb_interface *data) {
    uint8_t input = 0, output = 0;
    uint16_t packet = 0;
    for (size_t i = 0; i < data->endpoint_count; ++i) {
        const struct usb_endpoint *endpoint =
            &configuration->endpoints[data->first_endpoint + i];
        if (endpoint->type != USB_BULK)
            continue;
        if ((endpoint->address & USB_DIR_IN) != 0) {
            input = endpoint->address;
        } else {
            output = endpoint->address;
            packet = endpoint->max_packet;
        }
    }
    if (input == 0 || output == 0)
        return false;
    rndis->rx.endpoint = input;
    rndis->tx.endpoint = output;
    rndis->out_packet = packet;
    return true;
}

static int match(struct rndis *rndis) {
    const struct usb_configuration *configuration =
        &rndis->client.configuration;
    for (size_t i = 0; i < configuration->interface_count; ++i) {
        const struct usb_interface *control = &configuration->interfaces[i];
        if (!control_interface(control))
            continue;
        /* The data interface normally follows its control interface; failing
         * that, any other CDC data interface will do. */
        bool found = false;
        for (unsigned int pass = 0; pass < 2 && !found; ++pass)
            for (size_t j = 0; j < configuration->interface_count && !found;
                 ++j) {
                const struct usb_interface *data =
                    &configuration->interfaces[j];
                if (data == control ||
                    (pass == 0 ? data->number != (uint8_t)(control->number + 1U)
                               : data->class != 0x0a))
                    continue;
                found = bulk_pair(rndis, configuration, data);
            }
        if (!found)
            continue;
        rndis->interface = control->number;
        for (size_t j = 0; j < control->endpoint_count; ++j) {
            const struct usb_endpoint *endpoint =
                &configuration->endpoints[control->first_endpoint + j];
            if (endpoint->type == USB_INTERRUPT &&
                (endpoint->address & USB_DIR_IN) != 0)
                rndis->notify.endpoint = endpoint->address;
        }
        return AETHER_OK;
    }
    return AETHER_NOT_FOUND;
}

int usb_rndis_open(struct net_device *device, aether_handle_t endpoint) {
    struct rndis *rndis = ucalloc(1, sizeof(*rndis));
    if (rndis == NULL)
        return AETHER_NO_MEMORY;
    int result = usb_client_open(&rndis->client, endpoint);
    if (result == AETHER_OK)
        result = match(rndis);
    if (result == AETHER_OK) {
        rndis->rx_slots = umalloc((size_t)RX_SLOTS * RX_SLOT_SIZE);
        if (rndis->rx_slots == NULL)
            result = AETHER_NO_MEMORY;
    }
    if (result != AETHER_OK) {
        usb_client_close(&rndis->client);
        destroy(rndis);
        return result;
    }
    rndis->rx_free = UINT64_MAX;
    rndis->mtu = 1500;
    rndis->tx_limit = TX_SIZE;
    rndis->tx_packets = 1;
    rndis->alignment = 1;
    rndis->link_up = true;
    rndis->deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + START_TIMEOUT;
    device->ops = &operations;
    device->context = rndis;
    return AETHER_OK;
}
