#include <aether/device.h>
#include <aether/syscall.h>

int64_t aether_device_console_claim(aether_handle_t authority,
                                    aether_handle_t uart) {
    return aether_call6(AETHER_SYS_DEVICE_CONSOLE_CLAIM, authority, uart, 0, 0,
                        0, 0);
}

int aether_device_irq(aether_handle_t authority, uint32_t index, uint32_t line,
                      aether_handle_t channel, uint64_t cookie) {
    return (int)aether_call6(AETHER_SYS_DEVICE_IRQ, authority, index, line,
                             channel, cookie, 0);
}

int64_t aether_device_open(aether_handle_t authority, uint32_t index) {
    return aether_call6(AETHER_SYS_DEVICE_OPEN, authority, index, 0, 0, 0, 0);
}
int aether_device_access(aether_handle_t device, bool enable) {
    return (int)aether_call6(AETHER_SYS_DEVICE_ACCESS, device, enable, 0, 0, 0,
                             0);
}
int64_t aether_device_config(aether_handle_t authority, uint32_t index,
                             uint32_t offset, uint32_t width) {
    return aether_call6(AETHER_SYS_DEVICE_CONFIG, authority, index, offset,
                        width, 0, 0);
}
int64_t aether_dma_create(aether_handle_t device, size_t size) {
    return aether_call6(AETHER_SYS_DMA_CREATE, device, size, 0, 0, 0, 0);
}
int aether_dma_info(aether_handle_t memory, struct aether_dma_info *info) {
    return (int)aether_call6(AETHER_SYS_DMA_INFO, memory, (uintptr_t)info, 0, 0,
                             0, 0);
}
int64_t aether_dma_create_runs(aether_handle_t device, size_t size) {
    return aether_call6(AETHER_SYS_DMA_CREATE, device, size,
                        AETHER_DMA_ANY_RUNS, 0, 0, 0);
}

int aether_dma_run(aether_handle_t memory, uint32_t index,
                   struct aether_dma_run *run) {
    return (int)aether_call6(AETHER_SYS_DMA_RUN, memory, index, (uintptr_t)run,
                             0, 0, 0);
}

int aether_dma_sync(aether_handle_t memory, size_t offset, size_t length,
                    uint32_t direction) {
    return (int)aether_call6(AETHER_SYS_DMA_SYNC, memory, offset, length,
                             direction, 0, 0);
}

int64_t aether_pci_read(aether_handle_t device, uint32_t offset,
                        uint32_t width) {
    return aether_call6(AETHER_SYS_DEVICE_PCI_CONFIG, device, offset, width, 0,
                        0, 0);
}

int aether_pci_write(aether_handle_t device, uint32_t offset, uint32_t width,
                     uint32_t value) {
    return (int)aether_call6(AETHER_SYS_DEVICE_PCI_CONFIG, device, offset,
                             width, value, 1, 0);
}

int aether_dma_physical_run(aether_handle_t memory, uint32_t index,
                            struct aether_dma_run *run) {
    return (int)aether_call6(AETHER_SYS_DMA_RUN, memory, index, (uintptr_t)run,
                             1, 0, 0);
}

int64_t aether_device_slice(aether_handle_t memory, uint64_t offset,
                            uint64_t length, uint32_t protections,
                            uint32_t cache) {
    return aether_call6(AETHER_SYS_DEVICE_SLICE, memory, offset, length,
                        protections, cache, 0);
}

int64_t aether_device_gather(aether_handle_t source,
                             const struct aether_device_range *ranges,
                             size_t count, uint32_t protections,
                             uint32_t cache) {
    return aether_call6(AETHER_SYS_DEVICE_GATHER, source, (uintptr_t)ranges,
                        count, protections, cache, 0);
}
