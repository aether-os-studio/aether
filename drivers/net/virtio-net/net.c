#include <aether/ddi.h>
#include "net.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <limits.h>
#include <stdatomic.h>

/* The DMA domain publishes its cache-coherence guarantee through the
 * transport. Unknown domains retain explicit synchronization. */
static inline int net_dma_sync(const struct virtio_net *net, size_t offset,
                               size_t length, uint32_t direction) {
    if (net->transport.dma_coherent)
        return AETHER_OK;
    return aether_dma_sync(net->dma, offset, length, direction);
}

/* DMA layout: */
#define DMA_SIZE                                                               \
    (BUFFER_OFFSET +                                                           \
     (VIRTIO_NET_RX_SLOTS + VIRTIO_NET_TX_SLOTS) * VIRTIO_NET_BUFFER_SIZE)
#define RX_DESC_OFFSET 0U
#define TX_DESC_OFFSET 4096U
#define RX_AVAILABLE_OFFSET 8192U
#define TX_AVAILABLE_OFFSET 12288U
#define RX_USED_OFFSET 16384U
#define TX_USED_OFFSET 20480U
#define BUFFER_OFFSET 24576U

struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
};

struct available_ring {
    uint16_t flags;
    uint16_t index;
    uint16_t entries[VIRTIO_NET_QUEUE_SIZE];
    uint16_t used_event;
};

struct used_element {
    uint32_t id;
    uint32_t length;
};

struct used_ring {
    uint16_t flags;
    uint16_t index;
    struct used_element entries[VIRTIO_NET_QUEUE_SIZE];
    uint16_t avail_event;
};

static int notify_queue(struct virtio_net *net, uint16_t queue,
                        uint16_t current, uint16_t *previous) {
    size_t offset = queue == VIRTIO_NET_RXQ ? RX_USED_OFFSET : TX_USED_OFFSET;
    bool event_idx = (net->features & VIRTIO_F_EVENT_IDX) != 0;
    size_t field = event_idx ? offsetof(struct used_ring, avail_event)
                             : offsetof(struct used_ring, flags);
    /* Publish descriptors before checking the device's wakeup request. */
    atomic_thread_fence(memory_order_seq_cst);
    int result = net_dma_sync(net, offset + field, sizeof(uint16_t),
                              AETHER_DMA_FROM_DEVICE);
    if (result != AETHER_OK)
        return result;
    uint16_t event = *(volatile uint16_t *)(net->mapping + offset + field);
    bool needed = event_idx ? (uint16_t)(current - event - 1U) <
                                  (uint16_t)(current - *previous)
                            : (event & 1U) == 0;
    *previous = current;
    if (needed)
        net->transport.ops->notify(&net->transport, queue);
    return AETHER_OK;
}

static int suppress_completions(struct virtio_net *net, size_t offset,
                                uint16_t used) {
    if ((net->features & VIRTIO_F_EVENT_IDX) == 0)
        return AETHER_OK;
    struct available_ring *ring = (void *)(net->mapping + offset);
    ring->used_event = (uint16_t)(used - 1U);
    return net_dma_sync(net,
                        offset + offsetof(struct available_ring, used_event),
                        sizeof(ring->used_event), AETHER_DMA_TO_DEVICE);
}

static size_t rx_buffer_offset(unsigned int slot) {
    return BUFFER_OFFSET + slot * VIRTIO_NET_BUFFER_SIZE;
}

static size_t tx_buffer_offset(unsigned int slot) {
    return BUFFER_OFFSET + VIRTIO_NET_RX_SLOTS * VIRTIO_NET_BUFFER_SIZE +
           slot * VIRTIO_NET_BUFFER_SIZE;
}

static unsigned int take_free(uint64_t *words, unsigned int count) {
    for (unsigned int index = 0; index < count; ++index) {
        uint64_t word = words[index];
        if (word == 0)
            continue;
        unsigned int bit = (unsigned int)__builtin_ctzll(word);
        words[index] = word & ~(UINT64_C(1) << bit);
        return index * 64U + bit;
    }
    return UINT_MAX;
}

static void return_free(uint64_t *words, unsigned int slot) {
    words[slot / 64U] |= UINT64_C(1) << (slot % 64U);
}

static int refill_rx(struct virtio_net *net) {
    struct descriptor *rx_desc = (void *)(net->mapping + RX_DESC_OFFSET);
    struct available_ring *rx_avail =
        (void *)(net->mapping + RX_AVAILABLE_OFFSET);

    unsigned int filled = 0;
    for (;;) {
        unsigned int slot = take_free(net->rx_free, 2);
        if (slot == UINT_MAX)
            break;

        size_t offset = rx_buffer_offset(slot);
        uint16_t desc_idx = (uint16_t)slot;

        rx_desc[desc_idx] =
            (struct descriptor){.address = net->physical + offset,
                                .length = VIRTIO_NET_BUFFER_SIZE,
                                .flags = 2, /* WRITE */
                                .next = 0};

        net->rx_buffers[slot] = (struct virtio_net_rx_buffer){
            .active = true,
            .descriptor_index = desc_idx,
            .physical = net->physical + offset,
            .data = (void *)(net->mapping + offset),
            .length = VIRTIO_NET_BUFFER_SIZE};

        rx_avail->entries[net->rx_available % VIRTIO_NET_QUEUE_SIZE] = desc_idx;
        ++net->rx_available;
        ++filled;
    }

    if (filled > 0) {
        int result =
            net_dma_sync(net, RX_DESC_OFFSET,
                         sizeof(struct descriptor) * VIRTIO_NET_QUEUE_SIZE,
                         AETHER_DMA_TO_DEVICE);
        if (result != AETHER_OK)
            return result;

        unsigned first =
            (uint16_t)(net->rx_available - filled) % VIRTIO_NET_QUEUE_SIZE;
        unsigned count = VIRTIO_NET_QUEUE_SIZE - first;
        if (count > filled)
            count = filled;
        result = net_dma_sync(
            net,
            RX_AVAILABLE_OFFSET + offsetof(struct available_ring, entries) +
                first * sizeof(rx_avail->entries[0]),
            (size_t)count * sizeof(rx_avail->entries[0]), AETHER_DMA_TO_DEVICE);
        if (result != AETHER_OK)
            return result;
        if (count < filled) {
            result = net_dma_sync(
                net,
                RX_AVAILABLE_OFFSET + offsetof(struct available_ring, entries),
                (size_t)(filled - count) * sizeof(rx_avail->entries[0]),
                AETHER_DMA_TO_DEVICE);
            if (result != AETHER_OK)
                return result;
        }

        atomic_thread_fence(memory_order_release);
        rx_avail->index = net->rx_available;

        result = net_dma_sync(
            net, RX_AVAILABLE_OFFSET + offsetof(struct available_ring, index),
            sizeof(rx_avail->index), AETHER_DMA_TO_DEVICE);
        if (result != AETHER_OK)
            return result;

        return notify_queue(net, VIRTIO_NET_RXQ, net->rx_available,
                            &net->rx_notified);
    }

    return AETHER_OK;
}

int virtio_net_start(struct virtio_net *net) {
    struct virtio_transport *transport = &net->transport;

    if (transport->device_id != VIRTIO_NET_DEVICE_ID)
        return AETHER_NOT_SUPPORTED;

    int result = virtio_reset(transport);
    if (result != AETHER_OK)
        return result;

    net->rx_free[0] = UINT64_MAX;
    net->rx_free[1] = UINT64_MAX;
    net->tx_free[0] = UINT64_MAX;
    net->tx_free[1] = UINT64_MAX;

    /* Device initialization handshake */
    transport->ops->set_status(transport, VIRTIO_STATUS_ACKNOWLEDGE);
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    transport->ops->set_status(transport, status);

    /* Negotiate features */
    uint64_t features = transport->ops->features(transport);
    if ((features & VIRTIO_F_VERSION_1) == 0)
        return AETHER_NOT_SUPPORTED;

    /* Request features we support */
    /* No checksum/GSO/merged-buffer feature is advertised without implementing
       its receive and transmit contracts. lwIP computes the wire checksums. */
    uint64_t wanted = VIRTIO_F_VERSION_1 | VIRTIO_F_EVENT_IDX |
                      VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS | VIRTIO_NET_F_MTU;

    features &= wanted;
    if ((features & VIRTIO_NET_F_MAC) == 0)
        return AETHER_NOT_SUPPORTED;
    net->features = features;
    transport->ops->set_features(transport, features);

    status |= VIRTIO_STATUS_FEATURES_OK;
    transport->ops->set_status(transport, status);

    if ((transport->ops->status(transport) & VIRTIO_STATUS_FEATURES_OK) == 0)
        return AETHER_NOT_SUPPORTED;

    /* Read device configuration */
    bool stable = false;
    for (unsigned int attempt = 0; attempt < 16; ++attempt) {
        uint32_t generation = transport->ops->generation(transport);

        uint32_t word0 = transport->ops->config(transport, 0);
        uint32_t word1 = transport->ops->config(transport, 4);
        for (unsigned i = 0; i < 4; ++i)
            net->mac[i] = (uint8_t)(word0 >> (i * 8U));
        net->mac[4] = (uint8_t)word1;
        net->mac[5] = (uint8_t)(word1 >> 8);
        net->status = (features & VIRTIO_NET_F_STATUS) != 0
                          ? (uint16_t)(word1 >> 16)
                          : VIRTIO_NET_S_LINK_UP;
        uint32_t word2 = (features & VIRTIO_NET_F_MTU) != 0
                             ? transport->ops->config(transport, 8)
                             : 0;
        net->mtu = (features & VIRTIO_NET_F_MTU) != 0 ? (uint16_t)(word2 >> 16)
                                                      : 1500U;

        if (generation == transport->ops->generation(transport)) {
            stable = true;
            break;
        }
    }

    if (!stable)
        return AETHER_INVALID;

    if (net->mtu < 1280U || net->mtu > 1500U)
        return AETHER_NOT_SUPPORTED;

    /* Allocate DMA memory */
    int64_t memory = ddi_dma_create(transport->device, DMA_SIZE);
    if (memory < 0)
        return (int)memory;
    net->dma = (uint64_t)memory;

    struct aether_dma_info info;
    result = aether_dma_info(net->dma, &info);
    if (result != AETHER_OK)
        return result;

    int64_t dma_address = aether_map_any(0, net->dma, 0, DMA_SIZE,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (dma_address < 0)
        return (int)dma_address;

    net->mapping = (uintptr_t)dma_address;
    net->physical = info.address;

    /* Zero DMA memory */
    memset((void *)net->mapping, 0, DMA_SIZE);

    /* Disable used event notifications initially */
    struct available_ring *rx_avail =
        (void *)(net->mapping + RX_AVAILABLE_OFFSET);
    struct available_ring *tx_avail =
        (void *)(net->mapping + TX_AVAILABLE_OFFSET);
    rx_avail->flags = 1;
    tx_avail->flags = 1;
    rx_avail->used_event = UINT16_MAX;
    tx_avail->used_event = UINT16_MAX;

    result = net_dma_sync(net, 0, DMA_SIZE, AETHER_DMA_BIDIRECTIONAL);
    if (result != AETHER_OK)
        return result;

    /* Setup RX queue */
    result = transport->ops->queue(
        transport, VIRTIO_NET_RXQ, VIRTIO_NET_QUEUE_SIZE,
        info.address + RX_DESC_OFFSET, info.address + RX_AVAILABLE_OFFSET,
        info.address + RX_USED_OFFSET);
    if (result != AETHER_OK)
        return result;

    /* Setup TX queue */
    result = transport->ops->queue(
        transport, VIRTIO_NET_TXQ, VIRTIO_NET_QUEUE_SIZE,
        info.address + TX_DESC_OFFSET, info.address + TX_AVAILABLE_OFFSET,
        info.address + TX_USED_OFFSET);
    if (result != AETHER_OK)
        return result;

    /* Fill RX buffers */
    result = refill_rx(net);
    if (result != AETHER_OK)
        return result;

    /* Mark driver ready */
    transport->ops->set_status(transport, status | VIRTIO_STATUS_DRIVER_OK);

    return AETHER_OK;
}

int virtio_net_transmit_fill(struct virtio_net *net, uint32_t length,
                             bool (*fill)(void *, void *, uint32_t),
                             void *source, void *context,
                             void (*complete)(void *, int, uint32_t)) {
    if (net == NULL || complete == NULL || fill == NULL || source == NULL ||
        net->mapping == 0)
        return AETHER_INVALID;

    if (net->failed)
        return AETHER_CLOSED;

    if (length == 0 || length > (VIRTIO_NET_BUFFER_SIZE - VIRTIO_NET_HDR_SIZE))
        return AETHER_INVALID;

    /* Find and reserve a free TX slot in constant time. */
    unsigned int slot = take_free(net->tx_free, 2);
    if (slot == UINT_MAX)
        return AETHER_BUSY;

    size_t offset = tx_buffer_offset(slot);
    void *buffer = (void *)(net->mapping + offset);

    /* Prepare virtio-net header */
    struct virtio_net_hdr *hdr = buffer;
    *hdr = (struct virtio_net_hdr){.flags = 0,
                                   .gso_type = VIRTIO_NET_HDR_GSO_NONE,
                                   .hdr_len = 0,
                                   .gso_size = 0,
                                   .csum_start = 0,
                                   .csum_offset = 0,
                                   .num_buffers = 0};

    /* Copy packet data */
    if (!fill(source, (uint8_t *)buffer + VIRTIO_NET_HDR_SIZE, length)) {
        return_free(net->tx_free, slot);
        return AETHER_INVALID;
    }

    uint32_t total_length = VIRTIO_NET_HDR_SIZE + length;

    /* Setup descriptor */
    struct descriptor *tx_desc = (void *)(net->mapping + TX_DESC_OFFSET);
    uint16_t desc_idx = (uint16_t)slot;

    tx_desc[desc_idx] = (struct descriptor){.address = net->physical + offset,
                                            .length = total_length,
                                            .flags = 0, /* READ */
                                            .next = 0};

    int result = net_dma_sync(net, offset, total_length, AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        return_free(net->tx_free, slot);
        return result;
    }

    result = net_dma_sync(
        net, TX_DESC_OFFSET + (size_t)desc_idx * sizeof(tx_desc[0]),
        sizeof(tx_desc[0]), AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        return_free(net->tx_free, slot);
        return result;
    }

    /* Mark slot as active */
    int64_t now = net->now;
    if (now <= 0)
        now = aether_clock(AETHER_CLOCK_MONOTONIC);
    net->tx_buffers[slot] =
        (struct virtio_net_tx_buffer){.active = true,
                                      .descriptor_index = desc_idx,
                                      .physical = net->physical + offset,
                                      .context = context,
                                      .complete = complete,
                                      .deadline = now + INT64_C(5000000000),
                                      .length = length};

    /* Add to available ring */
    struct available_ring *tx_avail =
        (void *)(net->mapping + TX_AVAILABLE_OFFSET);

    tx_avail->entries[net->tx_available % VIRTIO_NET_QUEUE_SIZE] = desc_idx;

    result = net_dma_sync(net,
                          TX_AVAILABLE_OFFSET +
                              offsetof(struct available_ring, entries) +
                              (net->tx_available % VIRTIO_NET_QUEUE_SIZE) *
                                  sizeof(tx_avail->entries[0]),
                          sizeof(tx_avail->entries[0]), AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        net->tx_buffers[slot].active = false;
        return_free(net->tx_free, slot);
        net->failed = true;
        return result;
    }

    atomic_thread_fence(memory_order_release);
    ++net->tx_available;
    tx_avail->index = net->tx_available;

    result = net_dma_sync(
        net, TX_AVAILABLE_OFFSET + offsetof(struct available_ring, index),
        sizeof(tx_avail->index), AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        net->tx_buffers[slot].active = false;
        return_free(net->tx_free, slot);
        net->failed = true;
        return result;
    }

    /* Defer the notify until the current batch has been published. */
    net->tx_pending_kick = true;

    return AETHER_OK;
}

void virtio_net_kick(struct virtio_net *net) {
    if (net == NULL || net->failed || !net->tx_pending_kick)
        return;
    if (notify_queue(net, VIRTIO_NET_TXQ, net->tx_available,
                     &net->tx_notified) != AETHER_OK)
        net->failed = true;
    net->tx_pending_kick = false;
}

static bool fill_bytes(void *source, void *destination, uint32_t length) {
    memcpy(destination, source, length);
    return true;
}

int virtio_net_transmit(struct virtio_net *net, const void *data,
                        uint32_t length, void *context,
                        void (*complete)(void *, int, uint32_t)) {
    int result = virtio_net_transmit_fill(net, length, fill_bytes, (void *)data,
                                          context, complete);
    if (result == AETHER_OK)
        virtio_net_kick(net);
    return result;
}

static int process_rx(struct virtio_net *net) {
    struct used_ring *rx_used = (void *)(net->mapping + RX_USED_OFFSET);

    int result = net_dma_sync(net, RX_USED_OFFSET, sizeof(*rx_used),
                              AETHER_DMA_FROM_DEVICE);
    if (result != AETHER_OK)
        return result;

    atomic_thread_fence(memory_order_acquire);
    uint16_t used_idx = rx_used->index;
    if ((uint16_t)(used_idx - net->rx_used) > VIRTIO_NET_RX_SLOTS)
        return AETHER_INVALID;

    while (net->rx_used != used_idx) {
        struct used_element *elem =
            &rx_used->entries[net->rx_used % VIRTIO_NET_QUEUE_SIZE];

        uint32_t desc_id = elem->id;
        uint32_t length = elem->length;

        if (desc_id >= VIRTIO_NET_RX_SLOTS || length > VIRTIO_NET_BUFFER_SIZE ||
            length < VIRTIO_NET_HDR_SIZE)
            return AETHER_INVALID;

        struct virtio_net_rx_buffer *buf = &net->rx_buffers[desc_id];
        if (!buf->active)
            return AETHER_INVALID;

        /* Sync buffer from device */
        size_t offset = rx_buffer_offset(desc_id);
        result = net_dma_sync(net, offset, length, AETHER_DMA_FROM_DEVICE);
        if (result != AETHER_OK)
            return result;

        const struct virtio_net_hdr *hdr = buf->data;
        if (hdr->flags != 0 || hdr->gso_type != VIRTIO_NET_HDR_GSO_NONE)
            return AETHER_INVALID;
        buf->active = false;
        buf->retained = true;
        ++net->rx_retained;
        /* lwIP may keep the DMA buffer through reassembly and socket receive.
         */
        if (length > VIRTIO_NET_HDR_SIZE && net->rx_callback != NULL) {
            const uint8_t *data =
                (const uint8_t *)buf->data + VIRTIO_NET_HDR_SIZE;
            uint32_t data_len = length - VIRTIO_NET_HDR_SIZE;
            net->rx_callback(net->rx_context, data, data_len,
                             (uint16_t)desc_id);
        } else {
            virtio_net_release_rx(net, (uint16_t)desc_id);
        }
        ++net->rx_used;
    }

    result = suppress_completions(net, RX_AVAILABLE_OFFSET, net->rx_used);
    if (result != AETHER_OK)
        return result;
    return refill_rx(net);
}

static int process_tx(struct virtio_net *net) {
    struct used_ring *tx_used = (void *)(net->mapping + TX_USED_OFFSET);

    int result = net_dma_sync(net, TX_USED_OFFSET, sizeof(*tx_used),
                              AETHER_DMA_FROM_DEVICE);
    if (result != AETHER_OK)
        return result;

    atomic_thread_fence(memory_order_acquire);
    uint16_t used_idx = tx_used->index;
    if ((uint16_t)(used_idx - net->tx_used) > VIRTIO_NET_TX_SLOTS)
        return AETHER_INVALID;

    while (net->tx_used != used_idx) {
        struct used_element *elem =
            &tx_used->entries[net->tx_used % VIRTIO_NET_QUEUE_SIZE];

        uint32_t desc_id = elem->id;

        if (desc_id >= VIRTIO_NET_TX_SLOTS)
            return AETHER_INVALID;

        struct virtio_net_tx_buffer *buf = &net->tx_buffers[desc_id];
        if (!buf->active)
            return AETHER_INVALID;

        /* Complete the transmission */
        void *context = buf->context;
        void (*complete)(void *, int, uint32_t) = buf->complete;

        buf->active = false;
        return_free(net->tx_free, desc_id);
        ++net->tx_used;

        if (complete != NULL)
            complete(context, AETHER_OK, buf->length);
    }

    return suppress_completions(net, TX_AVAILABLE_OFFSET, net->tx_used);
}

int virtio_net_poll(struct virtio_net *net) {
    if (net->failed)
        return AETHER_CLOSED;

    /* One clock read covers every TX completion and deadline check in this
     * pass. */
    net->now = aether_clock(AETHER_CLOCK_MONOTONIC);

    int result = process_rx(net);
    if (result != AETHER_OK && result != AETHER_BUSY)
        return result;

    result = process_tx(net);
    if (result != AETHER_OK && result != AETHER_BUSY)
        return result;

    /* Check for timeouts */
    int64_t now = net->now;
    for (unsigned int slot = 0; slot < VIRTIO_NET_TX_SLOTS; ++slot) {
        struct virtio_net_tx_buffer *buf = &net->tx_buffers[slot];
        if (buf->active && now >= buf->deadline) {
            void *context = buf->context;
            void (*complete)(void *, int, uint32_t) = buf->complete;

            buf->active = false;
            return_free(net->tx_free, slot);
            net->failed = true;

            if (complete != NULL)
                complete(context, AETHER_TIMED_OUT, 0);

            return AETHER_TIMED_OUT;
        }
    }

    return AETHER_OK;
}

void virtio_net_set_rx_callback(struct virtio_net *net,
                                virtio_net_rx_callback callback,
                                void *context) {
    net->rx_callback = callback;
    net->rx_context = context;
}

static void release_dma(struct virtio_net *net) {
    if (net->mapping != 0)
        (void)aether_unmap(0, net->mapping, DMA_SIZE);
    if (net->dma != 0)
        (void)aether_destroy_handle(net->dma);
    net->mapping = 0;
    net->dma = 0;
}

void virtio_net_release_rx(struct virtio_net *net, uint16_t slot) {
    if (slot < VIRTIO_NET_RX_SLOTS && net->rx_buffers[slot].retained) {
        net->rx_buffers[slot].retained = false;
        --net->rx_retained;
        return_free(net->rx_free, slot);
        if (net->stopped && net->rx_retained == 0)
            release_dma(net);
    }
}

bool virtio_net_busy(const struct virtio_net *net) {
    for (unsigned int slot = 0; slot < VIRTIO_NET_TX_SLOTS; ++slot) {
        if (net->tx_buffers[slot].active)
            return true;
    }
    return false;
}

void virtio_net_stop(struct virtio_net *net) {
    if (net->stopped)
        return;
    net->failed = true;
    net->stopped = true;
    if (net->transport.ops != NULL)
        (void)virtio_reset(&net->transport);

    /* Fail all pending transmissions */
    for (unsigned int slot = 0; slot < VIRTIO_NET_TX_SLOTS; ++slot) {
        if (!net->tx_buffers[slot].active)
            continue;

        void *context = net->tx_buffers[slot].context;
        void (*complete)(void *, int, uint32_t) =
            net->tx_buffers[slot].complete;

        net->tx_buffers[slot].active = false;
        return_free(net->tx_free, slot);

        if (complete != NULL)
            complete(context, AETHER_CLOSED, 0);
    }

    /* A retained RX pbuf still reads this DMA object. Reset the device now,
       release its mapping only after the last pbuf owner returns its slot. */
    if (net->rx_retained == 0)
        release_dma(net);
    virtio_transport_close(&net->transport);
}
