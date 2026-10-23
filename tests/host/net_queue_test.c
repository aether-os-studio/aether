#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/net/virtio-net/net.c"
#include "../../drivers/net/virtio-net/device.c"

static uint8_t *dma_bytes;
static size_t dma_size;
static uint32_t device_status;
static uint64_t negotiated;
static unsigned rx_calls, tx_calls, notifications, destroyed;
static uint16_t held_slot;
static int completed_status;
static uint32_t completed_length;
static unsigned publication_syncs, sync_calls;
static bool coherent;
static bool event_idx = true;
static unsigned int pci_opens;

void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void ufree(void *pointer) { free(pointer); }
int virtio_pci_open(struct virtio_transport *transport,
                    aether_handle_t authority,
                    const struct aether_device_info *info) {
    (void)transport;
    assert(authority == 1 && info->kind == AETHER_DEVICE_PCI_BAR);
    ++pci_opens;
    return AETHER_BUSY;
}
int virtio_mmio_open(struct virtio_transport *transport,
                     aether_handle_t authority,
                     const struct aether_device_info *info) {
    (void)transport;
    (void)authority;
    (void)info;
    assert(false);
    return AETHER_INVALID;
}
void virtio_transport_release(struct virtio_transport *transport) {
    (void)transport;
    assert(false);
}

static void probe_devices(void) {
    struct net_device device = {0};
    struct aether_device_info info = {.kind = AETHER_DEVICE_PCI_BAR,
                                      .pci_vendor = 0x1af4};
    /* In particular, a transitional block device must not be opened just to
     * discover that it is not a NIC: closing its BAR can reset the domain. */
    info.pci_device = 0x1001;
    info.pci_subsystem_device = 2;
    assert(virtio_net_device_open(&device, 1, &info) == AETHER_NOT_FOUND);
    info.pci_device = 0x1042;
    info.pci_subsystem_device = 1;
    assert(virtio_net_device_open(&device, 1, &info) == AETHER_NOT_FOUND);
    info.pci_device = 0x1050;
    assert(virtio_net_device_open(&device, 1, &info) == AETHER_NOT_FOUND);
    info.pci_device = 0x1081;
    assert(virtio_net_device_open(&device, 1, &info) == AETHER_NOT_FOUND);
    assert(pci_opens == 0);
    info.pci_device = 0x1000;
    assert(virtio_net_device_open(&device, 1, &info) == AETHER_BUSY);
    info.pci_device = 0x1041;
    info.pci_subsystem_device = 2;
    assert(virtio_net_device_open(&device, 1, &info) == AETHER_BUSY);
    assert(pci_opens == 2 && device.context == NULL && device.ops == NULL);
}

int64_t aether_dma_create(aether_handle_t device, size_t size) {
    (void)device;
    dma_bytes = calloc(1, size);
    assert(dma_bytes != NULL);
    dma_size = size;
    return 1;
}
int aether_dma_info(aether_handle_t memory, struct aether_dma_info *info) {
    assert(memory == 1);
    *info = (struct aether_dma_info){.address = (uintptr_t)dma_bytes,
                                     .size = dma_size};
    return AETHER_OK;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, uint64_t size, uint32_t protection) {
    (void)space;
    (void)protection;
    assert(memory == 1 && offset == 0 && size == dma_size);
    return (int64_t)(uintptr_t)dma_bytes;
}
int aether_unmap(aether_handle_t space, uint64_t address, uint64_t size) {
    (void)space;
    assert(address == (uintptr_t)dma_bytes && size == dma_size);
    free(dma_bytes);
    dma_bytes = NULL;
    return AETHER_OK;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle == 1);
    ++destroyed;
    return AETHER_OK;
}
int aether_dma_sync(aether_handle_t handle, size_t offset, size_t length,
                    uint32_t direction) {
    assert(handle == 1 && offset <= dma_size && length <= dma_size - offset);
    ++sync_calls;
    if (direction == AETHER_DMA_TO_DEVICE && length == sizeof(uint16_t) &&
        (offset ==
             RX_AVAILABLE_OFFSET + offsetof(struct available_ring, index) ||
         offset ==
             TX_AVAILABLE_OFFSET + offsetof(struct available_ring, index))) {
        ++publication_syncs;
    }
    return AETHER_OK;
}
int64_t aether_clock(enum aether_clock clock) {
    (void)clock;
    return 1;
}
int virtio_reset(struct virtio_transport *transport) {
    (void)transport;
    device_status = 0;
    return AETHER_OK;
}
void virtio_transport_close(struct virtio_transport *transport) {
    transport->ops = NULL;
}
static uint64_t features(struct virtio_transport *transport) {
    (void)transport;
    return event_idx ? UINT64_MAX : UINT64_MAX & ~VIRTIO_F_EVENT_IDX;
}
static void set_features(struct virtio_transport *transport, uint64_t value) {
    (void)transport;
    negotiated = value;
}
static uint32_t status(struct virtio_transport *transport) {
    (void)transport;
    return device_status;
}
static void set_status(struct virtio_transport *transport, uint32_t value) {
    (void)transport;
    device_status = value;
}
static int setup_queue(struct virtio_transport *transport, uint16_t index,
                       uint16_t size, uint64_t desc, uint64_t avail,
                       uint64_t used) {
    (void)transport;
    (void)desc;
    (void)avail;
    (void)used;
    assert(index < 2 && size == VIRTIO_NET_QUEUE_SIZE);
    return AETHER_OK;
}
static void notify(struct virtio_transport *transport, uint16_t index) {
    (void)transport;
    assert(index < 2);
    ++notifications;
}
static uint32_t config(struct virtio_transport *transport, uint32_t offset) {
    (void)transport;
    assert(offset == 0 || offset == 4 || offset == 8);
    return offset == 0 ? 0x12005452U : offset == 4 ? 0x00015634U : 1500U << 16;
}
static uint32_t generation(struct virtio_transport *transport) {
    (void)transport;
    return 0;
}
static const struct virtio_transport_ops ops = {.features = features,
                                                .set_features = set_features,
                                                .status = status,
                                                .set_status = set_status,
                                                .queue = setup_queue,
                                                .notify = notify,
                                                .config = config,
                                                .generation = generation};
static void received(void *context, const void *bytes, uint32_t length,
                     uint16_t slot) {
    struct virtio_net *net = context;
    assert(length == 64 && bytes == (uint8_t *)net->rx_buffers[slot].data +
                                        VIRTIO_NET_HDR_SIZE);
    held_slot = slot;
    ++rx_calls;
}
static void completed(void *context, int result, uint32_t length) {
    (void)context;
    ++tx_calls;
    completed_status = result;
    completed_length = length;
}
static struct virtio_net start(void) {
    struct virtio_net net = {.transport = {.ops = &ops,
                                           .device_id = VIRTIO_NET_DEVICE_ID,
                                           .dma_coherent = coherent}};
    assert(virtio_net_start(&net) == AETHER_OK);
    assert(negotiated ==
           (VIRTIO_F_VERSION_1 | VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS |
            VIRTIO_NET_F_MTU | (event_idx ? VIRTIO_F_EVENT_IDX : 0)));
    assert(net.mac[0] == 0x52 && net.mac[5] == 0x56 && net.mtu == 1500);
    if (!coherent)
        assert(publication_syncs != 0);
    return net;
}
int main(void) {
    struct virtio_net net = start();
    virtio_net_set_rx_callback(&net, received, &net);
    struct used_ring *rx = (void *)(net.mapping + RX_USED_OFFSET);
    rx->entries[0] =
        (struct used_element){.id = 0, .length = VIRTIO_NET_HDR_SIZE + 64};
    rx->index = 1;
    assert(virtio_net_poll(&net) == AETHER_OK && rx_calls == 1 &&
           net.rx_retained == 1);
    assert(!net.rx_buffers[held_slot].active &&
           net.rx_available == VIRTIO_NET_RX_SLOTS);
    uint8_t packet[64] = {0};
    for (unsigned i = 0; i < VIRTIO_NET_TX_SLOTS; ++i)
        assert(virtio_net_transmit(&net, packet, sizeof(packet), NULL,
                                   completed) == AETHER_OK);
    assert(virtio_net_transmit(&net, packet, sizeof(packet), NULL, completed) ==
           AETHER_BUSY);
    struct used_ring *tx = (void *)(net.mapping + TX_USED_OFFSET);
    tx->entries[0] = (struct used_element){.id = 0, .length = 0};
    tx->index = 1;
    assert(virtio_net_poll(&net) == AETHER_OK && tx_calls == 1 &&
           completed_length == 64);
    virtio_net_release_rx(&net, held_slot);
    assert(virtio_net_poll(&net) == AETHER_OK &&
           net.rx_available == VIRTIO_NET_RX_SLOTS + 1);
    /* A corrupt used-ring delta must be rejected before any descriptor read. */
    rx->index = (uint16_t)(net.rx_used + VIRTIO_NET_RX_SLOTS + 1);
    assert(virtio_net_poll(&net) == AETHER_INVALID);
    virtio_net_stop(&net);
    assert(dma_bytes == NULL && completed_status == AETHER_CLOSED);
    net = start();
    virtio_net_set_rx_callback(&net, received, &net);
    rx = (void *)(net.mapping + RX_USED_OFFSET);
    rx->entries[0] =
        (struct used_element){.id = 0, .length = VIRTIO_NET_HDR_SIZE + 64};
    rx->index = 1;
    assert(virtio_net_poll(&net) == AETHER_OK && net.rx_retained == 1);
    virtio_net_stop(&net);
    assert(dma_bytes != NULL);
    virtio_net_release_rx(&net, held_slot);
    assert(dma_bytes == NULL && destroyed == 2);
    virtio_net_stop(&net);
    net = start();
    rx = (void *)(net.mapping + RX_USED_OFFSET);
    rx->entries[0] =
        (struct used_element){.id = VIRTIO_NET_RX_SLOTS, .length = 64};
    rx->index = 1;
    assert(virtio_net_poll(&net) == AETHER_INVALID);
    virtio_net_stop(&net);
    assert(dma_bytes == NULL && notifications != 0);
    /* A coherent DMA domain bypasses cache-sync calls while retaining the
     * queue publication, RX and TX protocol. */
    coherent = true;
    unsigned previous_syncs = sync_calls;
    net = start();
    assert(virtio_net_transmit(&net, packet, sizeof(packet), NULL, completed) ==
           AETHER_OK);
    tx = (void *)(net.mapping + TX_USED_OFFSET);
    tx->entries[0] = (struct used_element){.id = 0, .length = 0};
    tx->index = 1;
    assert(virtio_net_poll(&net) == AETHER_OK);
    assert(sync_calls == previous_syncs);
    virtio_net_stop(&net);
    assert(dma_bytes == NULL);
    coherent = false;
    net = start();
    tx = (void *)(net.mapping + TX_USED_OFFSET);
    unsigned before = notifications;
    net.tx_notified = UINT16_MAX - 1U;
    tx->avail_event = UINT16_MAX;
    assert(notify_queue(&net, VIRTIO_NET_TXQ, UINT16_MAX, &net.tx_notified) ==
           AETHER_OK);
    assert(notifications == before);
    assert(notify_queue(&net, VIRTIO_NET_TXQ, 1, &net.tx_notified) ==
           AETHER_OK);
    assert(notifications == before + 1);
    /* A refill batch crossing the ring end must flush both spans. */
    net.rx_available = VIRTIO_NET_QUEUE_SIZE - 1U;
    return_free(net.rx_free, 0);
    return_free(net.rx_free, 1);
    assert(refill_rx(&net) == AETHER_OK);
    struct available_ring *available =
        (void *)(net.mapping + RX_AVAILABLE_OFFSET);
    assert(available->entries[VIRTIO_NET_QUEUE_SIZE - 1U] == 0);
    assert(available->entries[0] == 1);
    virtio_net_stop(&net);
    event_idx = false;
    net = start();
    tx = (void *)(net.mapping + TX_USED_OFFSET);
    before = notifications;
    tx->flags = 1;
    assert(virtio_net_transmit(&net, packet, sizeof(packet), NULL, completed) ==
           AETHER_OK);
    assert(notifications == before);
    tx->flags = 0;
    assert(virtio_net_transmit(&net, packet, sizeof(packet), NULL, completed) ==
           AETHER_OK);
    assert(notifications == before + 1);
    virtio_net_stop(&net);
    probe_devices();
    puts("net: safe PCI probing, descriptor bounds, DMA publication, RX "
         "lifetime and TX "
         "backpressure passed");
}
