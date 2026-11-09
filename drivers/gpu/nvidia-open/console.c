#include "console.h"
#include "server.h"
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/display.h>
#include <aether/framebuffer.h>
#include <aether/info.h>
#include <aether/lock.h>
#include <aether/syscall.h>
#include <nv.h>
#include <os-interface.h>

#define CONSOLE_QUEUE 8U

static struct ulock console_lock = ULOCK_INITIALIZER;
static size_t console_users;
static struct {
    aether_handle_t endpoint, queue, session;
    const struct aether_queue_header *mapping;
    bool suspended;
} console;

static int receive(aether_handle_t peer, uint32_t operation, uint64_t cookie,
                   aether_handle_t *capability) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0)
        return (int)now;
    uint64_t deadline = (uint64_t)now > INT64_MAX - UINT64_C(5000000000)
                            ? INT64_MAX
                            : (uint64_t)now + UINT64_C(5000000000);
    for (;;) {
        struct aether_completion completion;
        aether_handle_t received = 0;
        int result = aether_queue_receive(console.queue, console.mapping,
                                          &completion, &received);
        if (result == AETHER_BUSY) {
            if (aether_channel_status(peer) != AETHER_OK)
                return AETHER_CLOSED;
            now = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (now < 0)
                return (int)now;
            if ((uint64_t)now >= deadline)
                return AETHER_TIMED_OUT;
            result =
                aether_queue_wait(console.queue, console.mapping, deadline);
            if (result == AETHER_OK || result == AETHER_BUSY ||
                result == AETHER_INTERRUPTED || result == AETHER_TIMED_OUT)
                continue;
            return result;
        }
        struct aether_display_control control;
        if (result == AETHER_OK)
            result = aether_display_decode(&completion, &control);
        if (result == AETHER_OK) {
            if (completion.cookie != cookie || control.operation != operation)
                result = AETHER_INVALID;
            else
                result = control.status;
        }
        if (result == AETHER_OK && capability != NULL) {
            *capability = received;
        } else if (received != 0) {
            (void)aether_destroy_handle(received);
            if (result == AETHER_OK)
                result = AETHER_INVALID;
        }
        return result;
    }
}

static void close_console(void) {
    if (console.session != 0) {
        if (console.suspended) {
            const uint64_t resume[AETHER_DISPLAY_SLOTS] = {1};
            (void)aether_display_request(console.session,
                                         AETHER_DISPLAY_BOOT_ACCESS, 3, resume);
        }
        const uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
        (void)aether_display_request(console.session, AETHER_DISPLAY_CLOSE, 4,
                                     arguments);
        (void)aether_destroy_handle(console.session);
    }
    if (console.mapping != NULL)
        (void)aether_unmap(0, (uintptr_t)console.mapping,
                           console.mapping->mapping_size);
    if (console.queue != 0)
        (void)aether_destroy_handle(console.queue);
    if (console.endpoint != 0)
        (void)aether_destroy_handle(console.endpoint);
    console.endpoint = console.queue = console.session = 0;
    console.mapping = NULL;
    console.suspended = false;
}

static int boot_access(bool enable) {
    const uint64_t arguments[AETHER_DISPLAY_SLOTS] = {enable};
    uint64_t cookie = enable ? 3U : 2U;
    int result = aether_display_request(
        console.session, AETHER_DISPLAY_BOOT_ACCESS, cookie, arguments);
    return result == AETHER_OK
               ? receive(console.session, AETHER_DISPLAY_BOOT_ACCESS, cookie,
                         NULL)
               : result;
}

static bool framebuffer_on(const nv_state_t *nv,
                           const struct aether_framebuffer_info *fb) {
    for (size_t i = 0; i < sizeof(nv->bars) / sizeof(*nv->bars); ++i) {
        const nv_aperture_t *bar = &nv->bars[i];
        if (fb->address >= bar->cpu_address &&
            fb->address - bar->cpu_address <= bar->size &&
            fb->size <= bar->size - (fb->address - bar->cpu_address))
            return true;
    }
    return false;
}

static bool framebuffer_on_gpu(const struct aether_framebuffer_info *fb) {
    for (size_t i = 0; i < nvidia_gpu_count; ++i)
        if (framebuffer_on(&nvidia_gpus[i]->nv, fb))
            return true;
    return false;
}

static int connect_console(void) {
    const struct aether_bootstrap *bootstrap = aether_entry_bootstrap();
    if (bootstrap == NULL || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    /* Without a boot framebuffer simple exits, so no one will ever answer. */
    struct aether_framebuffer_info fb;
    int64_t copied =
        aether_get_kernel_info(AETHER_INFO_FRAMEBUFFER, 0, &fb, sizeof(fb));
    if (copied != sizeof(fb))
        return copied < 0 ? (int)copied : AETHER_INVALID;
    /* Only a framebuffer in this GPU's memory is RM's to disturb. On a hybrid
     * laptop it is in the iGPU's aperture and simple can go on drawing. */
    if (!framebuffer_on_gpu(&fb))
        return AETHER_OK;
    int64_t handle = ambus_resolve(bootstrap->endpoint, "display/simple",
                                   UINT64_C(5000000000));
    if (handle < 0)
        return (int)handle;
    console.endpoint = (aether_handle_t)handle;
    handle = aether_queue_create(CONSOLE_QUEUE);
    if (handle < 0)
        return (int)handle;
    console.queue = (aether_handle_t)handle;
    handle = aether_queue_map(console.queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    console.mapping = (const void *)(uintptr_t)handle;
    handle = aether_channel_create(console.queue);
    if (handle < 0)
        return (int)handle;
    int result = aether_display_connect(
        console.endpoint, (aether_handle_t)handle, AETHER_DISPLAY_CONSOLE, 1);
    (void)aether_destroy_handle((aether_handle_t)handle);
    if (result == AETHER_OK)
        result = receive(console.endpoint, AETHER_DISPLAY_CONNECT, 1,
                         &console.session);
    if (result == AETHER_OK && console.session == 0)
        result = AETHER_INVALID;
    if (result == AETHER_OK) {
        console.suspended = true;
        result = boot_access(false);
    }
    return result;
}

int nvidia_console_hold(void) {
    int result = AETHER_OK;
    ulock_lock(&console_lock);
    if (console_users == SIZE_MAX) {
        result = AETHER_LIMIT;
    } else if (console_users != 0) {
        ++console_users;
    } else {
        result = connect_console();
        /* ambus_resolve reports a name that never appeared as BUSY. */
        bool absent = (result == AETHER_NOT_FOUND || result == AETHER_BUSY) &&
                      console.endpoint == 0;
        if (result != AETHER_OK)
            close_console();
        if (absent)
            result = AETHER_OK;
        if (result == AETHER_OK)
            console_users = 1;
        else
            (void)nv_printf(NV_DBG_ERRORS, "NVRM: console suspend failed: %d\n",
                            result);
    }
    ulock_unlock(&console_lock);
    return result;
}

void nvidia_console_release(void) {
    ulock_lock(&console_lock);
    if (console_users == 0) {
        static const char message[] = "nvidia-open: unbalanced console release";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    if (--console_users == 0) {
        if (console.suspended) {
            int result = boot_access(true);
            if (result != AETHER_OK && result != AETHER_CLOSED)
                (void)nv_printf(NV_DBG_ERRORS,
                                "NVRM: console resume failed: %d\n", result);
            console.suspended = false;
        }
        close_console();
    }
    ulock_unlock(&console_lock);
}

void NV_API_CALL os_disable_console_access(void) {
    if (nvidia_console_hold() != AETHER_OK) {
        static const char message[] =
            "nvidia-open: cannot suspend boot framebuffer";
        aether_log_panic(message, sizeof(message) - 1U);
    }
}

void NV_API_CALL os_enable_console_access(void) { nvidia_console_release(); }

void NV_API_CALL nv_get_screen_info(nv_state_t *nv, NvU64 *physical,
                                    NvU32 *width, NvU32 *height, NvU32 *depth,
                                    NvU32 *pitch, NvU64 *size) {
    if (physical == NULL || width == NULL || height == NULL || depth == NULL ||
        pitch == NULL || size == NULL)
        return;
    *physical = *size = 0;
    *width = *height = *depth = *pitch = 0;
    struct aether_framebuffer_info fb;
    if (nv == NULL ||
        aether_get_kernel_info(AETHER_INFO_FRAMEBUFFER, 0, &fb, sizeof(fb)) !=
            sizeof(fb) ||
        !aether_framebuffer_valid(&fb) || !framebuffer_on(nv, &fb))
        return;
    *physical = fb.address;
    *size = fb.size;
    *width = fb.width;
    *height = fb.height;
    *depth = fb.bits_per_pixel;
    *pitch = fb.stride;
}
