#include "WSI/WaylandSurfaceKHR.hpp"
#include "Vulkan/VkConfig.hpp"
#include "Vulkan/VkImage.hpp"
#include <errno.h>
#include <memory>
#include <cstring>
#include <poll.h>
#include <port-ipc.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace {

struct WaylandBuffer {
    wl_buffer *proxy = nullptr;
    void *pixels = MAP_FAILED;
    size_t size = 0;
    bool busy = false;

    ~WaylandBuffer() {
        if (proxy)
            wl_buffer_destroy(proxy);
        if (pixels != MAP_FAILED)
            munmap(pixels, size);
    }
};

void release(void *data, wl_buffer *) {
    static_cast<WaylandBuffer *>(data)->busy = false;
}

void done(void *data, wl_callback *callback, uint32_t) {
    wl_callback_destroy(callback);
    *static_cast<wl_callback **>(data) = nullptr;
}

void global(void *data, wl_registry *registry, uint32_t name,
            const char *interface, uint32_t version) {
    auto &shm = *static_cast<wl_shm **>(data);
    if (!shm && version && !strcmp(interface, wl_shm_interface.name))
        shm = static_cast<wl_shm *>(
            wl_registry_bind(registry, name, &wl_shm_interface, 1));
}

void removed(void *, wl_registry *, uint32_t) {}

constexpr wl_registry_listener globals{global, removed};
constexpr wl_buffer_listener releases{release};
constexpr wl_callback_listener frames{done};

uint64_t now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

// Only the private queue may run while the Vulkan application is acquiring
// a swapchain image. Keep the Wayland prepare/read pair balanced on timeout.
VkResult dispatch(wl_display *display, wl_event_queue *queue,
                  uint64_t deadline) {
    if (wl_display_prepare_read_queue(display, queue) < 0)
        return errno == EAGAIN ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR;
    pollfd fd{wl_display_get_fd(display), POLLIN, 0};
    if (wl_display_flush(display) < 0) {
        if (errno != EAGAIN) {
            wl_display_cancel_read(display);
            return VK_ERROR_SURFACE_LOST_KHR;
        }
        fd.events |= POLLOUT;
    }
    timespec delay;
    if (deadline != UINT64_MAX) {
        uint64_t start = now();
        uint64_t ns = start < deadline ? deadline - start : 0;
        delay = {time_t(ns / 1000000000), long(ns % 1000000000)};
    }
    int result =
        ppoll(&fd, 1, deadline == UINT64_MAX ? nullptr : &delay, nullptr);
    if (result > 0 && (fd.revents & POLLIN))
        return wl_display_read_events(display) < 0 ? VK_ERROR_SURFACE_LOST_KHR
                                                   : VK_SUCCESS;
    int error = errno;
    wl_display_cancel_read(display);
    if (!result)
        return VK_TIMEOUT;
    if ((result < 0 && error != EINTR) ||
        (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))
        return VK_ERROR_SURFACE_LOST_KHR;
    return VK_SUCCESS;
}

} // namespace

namespace vk {

bool WaylandSurfaceKHR::isSupported() { return true; }

WaylandSurfaceKHR::WaylandSurfaceKHR(const VkWaylandSurfaceCreateInfoKHR *info,
                                     void *)
    : display(info->display) {
    queue = wl_display_create_queue(display);
    if (!queue)
        return;
    auto wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
    if (!wrapper)
        return;
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue);
    registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    if (!registry || wl_registry_add_listener(registry, &globals, &shm) < 0 ||
        wl_display_roundtrip_queue(display, queue) < 0 || !shm)
        return;
    surface = static_cast<wl_surface *>(wl_proxy_create_wrapper(info->surface));
    if (surface)
        wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(surface), queue);
}

void WaylandSurfaceKHR::destroySurface(const VkAllocationCallbacks *) {
    if (frame)
        wl_callback_destroy(frame);
    if (surface)
        wl_proxy_wrapper_destroy(surface);
    if (shm)
        wl_shm_destroy(shm);
    if (registry)
        wl_registry_destroy(registry);
    if (queue)
        wl_event_queue_destroy(queue);
}

size_t WaylandSurfaceKHR::ComputeRequiredAllocationSize(
    const VkWaylandSurfaceCreateInfoKHR *) {
    return 0;
}

VkResult WaylandSurfaceKHR::getSurfaceCapabilities(
    const void *in, VkSurfaceCapabilitiesKHR *caps, void *out) const {
    if (!surface)
        return VK_ERROR_SURFACE_LOST_KHR;
    constexpr uint32_t maxSide = 1u << (MAX_IMAGE_LEVELS_2D - 1);
    caps->currentExtent = {UINT32_MAX, UINT32_MAX};
    caps->minImageExtent = {1, 1};
    caps->maxImageExtent = {maxSide, maxSide};
    SetCommonSurfaceCapabilities(in, caps, out);
    // A compositor may retain the last committed buffer until its replacement.
    caps->minImageCount = 2;
    return VK_SUCCESS;
}

VkResult WaylandSurfaceKHR::prepareImage(PresentImage *image,
                                         const VkMemoryAllocateInfo &info,
                                         void **memory) {
    if (!surface)
        return VK_ERROR_SURFACE_LOST_KHR;
    const auto &extent = image->getImage()->getExtent();
    size_t pitch =
        image->getImage()->rowPitchBytes(VK_IMAGE_ASPECT_COLOR_BIT, 0);
    if (info.allocationSize > INT32_MAX || pitch > INT32_MAX || !pitch ||
        extent.height > info.allocationSize / pitch)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;

    auto buf = std::unique_ptr<WaylandBuffer>(new (std::nothrow) WaylandBuffer);
    if (!buf)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    buf->size = info.allocationSize;
    int fd = port_memory_create(buf->size);
    if (fd < 0)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    buf->pixels =
        mmap(nullptr, buf->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    auto pool = buf->pixels == MAP_FAILED
                    ? nullptr
                    : wl_shm_create_pool(shm, fd, buf->size);
    close(fd);
    if (!pool)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    buf->proxy = wl_shm_pool_create_buffer(pool, 0, extent.width, extent.height,
                                           pitch, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf->proxy ||
        wl_buffer_add_listener(buf->proxy, &releases, buf.get()) < 0)
        return VK_ERROR_OUT_OF_HOST_MEMORY;

    // The host memory imported by SwiftShader is the wl_shm buffer itself.
    *memory = buf->pixels;
    image->platform = buf.release();
    return VK_SUCCESS;
}

void WaylandSurfaceKHR::releaseImageMemory(PresentImage *image) {
    delete static_cast<WaylandBuffer *>(image->platform);
    image->platform = nullptr;
}

VkResult WaylandSurfaceKHR::acquire(PresentImage *images, uint32_t count,
                                    uint64_t timeout, uint32_t *index) {
    uint64_t start = now();
    uint64_t deadline =
        timeout > UINT64_MAX - start ? UINT64_MAX : start + timeout;
    for (;;) {
        if (wl_display_dispatch_queue_pending(display, queue) < 0)
            return VK_ERROR_SURFACE_LOST_KHR;
        for (uint32_t i = 0; i < count && !frame; ++i) {
            if (images[i].isAvailable() &&
                !static_cast<WaylandBuffer *>(images[i].platform)->busy) {
                *index = i;
                return VK_SUCCESS;
            }
        }
        VkResult result = dispatch(display, queue, deadline);
        if (result != VK_SUCCESS)
            return !timeout && result == VK_TIMEOUT ? VK_NOT_READY : result;
    }
}

VkResult WaylandSurfaceKHR::present(PresentImage *image,
                                    VkPresentModeKHR mode) {
    auto buf = static_cast<WaylandBuffer *>(image->platform);
    if (mode == VK_PRESENT_MODE_FIFO_KHR && !frame) {
        frame = wl_surface_frame(surface);
        if (!frame || wl_callback_add_listener(frame, &frames, &frame) < 0)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const auto &extent = image->getImage()->getExtent();
    buf->busy = true;
    wl_surface_attach(surface, buf->proxy, 0, 0);
    wl_surface_damage(surface, 0, 0, extent.width, extent.height);
    wl_surface_commit(surface);
    if (wl_display_flush(display) < 0 && errno != EAGAIN)
        return VK_ERROR_SURFACE_LOST_KHR;
    return VK_SUCCESS;
}

} // namespace vk
