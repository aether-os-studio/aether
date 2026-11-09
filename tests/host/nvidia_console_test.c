#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <aether/thread.h>

#include "../../drivers/gpu/nvidia-open/server.h"
#include "../../drivers/gpu/nvidia-open/console.c"

enum { ENDPOINT = 11, QUEUE, REPLY, SESSION, UNEXPECTED };
static struct aether_bootstrap bootstrap = {.endpoint = 7, .self = 8};
static struct aether_queue_header mapping = {.mapping_size = 4096};
static struct aether_completion pending;
static aether_handle_t pending_cap;
static bool handles[16], mapped, paused, has_reply, no_bootstrap;
static size_t steps, fail_step, suspends, resumes, waits;
static int resolve_error, reply_error, wait_error, info_error;
static uint32_t corrupt_operation;
static enum {
    CLEAN,
    COOKIE,
    OPERATION,
    VERSION,
    CAPABILITY,
    NO_SESSION,
    TIMEOUT,
    PEER_CLOSED
} corruption;
static int64_t now;
static struct aether_framebuffer_info fb;
static struct nvidia_device gpu;
static struct nvidia_device *gpus[] = {&gpu};
struct nvidia_device **nvidia_gpus = gpus;
size_t nvidia_gpu_count = 1;

static bool fail(void) { return ++steps == fail_step; }

static int64_t handle_new(aether_handle_t handle) {
    if (fail())
        return AETHER_NO_MEMORY;
    assert(!handles[handle]);
    handles[handle] = true;
    return (int64_t)handle;
}

const struct aether_bootstrap *aether_entry_bootstrap(void) {
    return no_bootstrap ? NULL : &bootstrap;
}

int aether_thread_info(aether_handle_t thread,
                       struct aether_thread_info *info) {
    assert(thread == bootstrap.self);
    info->identifier = 101;
    return AETHER_OK;
}

int64_t ambus_resolve(aether_handle_t endpoint, const char *name,
                      uint64_t timeout) {
    assert(endpoint == bootstrap.endpoint && !strcmp(name, "display/simple"));
    assert(timeout == UINT64_C(5000000000));
    if (resolve_error != 0)
        return resolve_error;
    return handle_new(ENDPOINT);
}

int64_t aether_queue_create(uint32_t capacity) {
    /* What the kernel accepts: a power of two of at least 2. */
    assert(capacity >= 2 && (capacity & (capacity - 1U)) == 0);
    return handle_new(QUEUE);
}

int64_t aether_queue_map(aether_handle_t queue, aether_handle_t space,
                         uint64_t hint) {
    assert(queue == QUEUE && handles[queue] && space == 0 && hint == 0);
    if (fail())
        return AETHER_NO_MEMORY;
    mapped = true;
    return (int64_t)(uintptr_t)&mapping;
}

int64_t aether_channel_create(aether_handle_t queue) {
    assert(queue == QUEUE && handles[queue]);
    return handle_new(REPLY);
}

int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message) {
    assert(handles[channel] &&
           message->control_length == sizeof(struct aether_display_control));
    struct aether_display_control control;
    memcpy(&control, message->control, sizeof(control));
    assert(control.version == AETHER_DISPLAY_VERSION);
    if (fail())
        return AETHER_FAULT;
    pending_cap = 0;
    if (control.operation == AETHER_DISPLAY_CONNECT) {
        assert(channel == ENDPOINT && message->capability == REPLY);
        assert(control.flags == AETHER_DISPLAY_CONSOLE &&
               control.arguments[0] == 101);
        pending_cap = SESSION;
    } else {
        assert(channel == SESSION);
        if (control.operation == AETHER_DISPLAY_CLOSE) {
            paused = false;
            return AETHER_OK;
        }
        assert(control.operation == AETHER_DISPLAY_BOOT_ACCESS &&
               control.arguments[0] <= 1);
        paused = control.arguments[0] == 0;
        if (paused)
            ++suspends;
        else
            ++resumes;
    }
    has_reply = true;
    control.status =
        control.operation == corrupt_operation ? reply_error : AETHER_OK;
    pending = (struct aether_completion){.cookie = message->cookie,
                                         .control_length = sizeof(control)};
    if (control.operation == corrupt_operation) {
        if (corruption == COOKIE)
            ++pending.cookie;
        if (corruption == OPERATION)
            ++control.operation;
        if (corruption == VERSION)
            ++control.version;
        if (corruption == CAPABILITY)
            pending_cap = UNEXPECTED;
        if (corruption == NO_SESSION)
            pending_cap = 0;
    }
    memcpy(pending.control, &control, sizeof(control));
    return AETHER_OK;
}

int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *view,
                         struct aether_completion *completion,
                         aether_handle_t *capability) {
    assert(queue == QUEUE && handles[queue] && mapped && view == &mapping &&
           has_reply);
    if (fail())
        return AETHER_FAULT;
    struct aether_display_control control;
    memcpy(&control, pending.control, sizeof(control));
    if (control.operation == corrupt_operation &&
        (corruption == TIMEOUT || corruption == PEER_CLOSED || wait_error != 0))
        return AETHER_BUSY;
    has_reply = false;
    *completion = pending;
    *capability = pending_cap;
    if (pending_cap != 0) {
        assert(!handles[pending_cap]);
        handles[pending_cap] = true;
    }
    return AETHER_OK;
}

int aether_channel_status(aether_handle_t channel) {
    assert(handles[channel]);
    return corruption == PEER_CLOSED ? AETHER_CLOSED : AETHER_OK;
}

int64_t aether_clock(enum aether_clock clock) {
    assert(clock == AETHER_CLOCK_MONOTONIC);
    return fail() ? AETHER_FAULT : now;
}

int aether_queue_wait(aether_handle_t queue,
                      const struct aether_queue_header *view,
                      uint64_t deadline) {
    assert(queue == QUEUE && view == &mapping && (uint64_t)now < deadline);
    ++waits;
    now += INT64_C(1000000000);
    return wait_error != 0 ? wait_error : AETHER_OK;
}

int aether_destroy_handle(aether_handle_t handle) {
    assert(handles[handle]);
    handles[handle] = false;
    if (handle == SESSION)
        paused = false;
    return AETHER_OK;
}

int aether_unmap(aether_handle_t space, uint64_t address, size_t length) {
    assert(space == 0 && address == (uintptr_t)&mapping &&
           length == mapping.mapping_size && mapped);
    mapped = false;
    return AETHER_OK;
}

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *buffer,
                               size_t size) {
    assert(selector == AETHER_INFO_FRAMEBUFFER && offset == 0 &&
           size == sizeof(fb));
    memcpy(buffer, &fb, size);
    return info_error != 0 ? info_error : (int64_t)size;
}

void ulock_lock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 1) == 0);
}
void ulock_unlock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 0) == 1);
}
int nv_printf(NvU32 level, const char *format, ...) {
    assert(level == NV_DBG_ERRORS && format != NULL);
    return 0;
}
_Noreturn void aether_log_panic(const char *message, size_t length) {
    fprintf(stderr, "unexpected panic: %.*s\n", (int)length, message);
    abort();
}

static void reset(void) {
    assert(console_users == 0 && !mapped && !paused);
    for (size_t i = 0; i < sizeof(handles) / sizeof(*handles); ++i)
        assert(!handles[i]);
    assert(console.endpoint == 0 && console.queue == 0 && console.session == 0);
    steps = fail_step = suspends = resumes = waits = 0;
    now = 0;
    resolve_error = reply_error = wait_error = info_error = 0;
    corrupt_operation = 0;
    corruption = CLEAN;
    no_bootstrap = has_reply = false;
}

/* A hybrid laptop: the panel's framebuffer is in the iGPU's aperture, so this
 * GPU's driver has nothing to take it from and the console keeps drawing. */
static void foreign_framebuffer(void) {
    uint64_t address = fb.address;
    fb.address = UINT64_C(0x4000000000);
    assert(nvidia_console_hold() == AETHER_OK);
    assert(!paused && suspends == 0 && steps == 0);
    assert(nvidia_console_hold() == AETHER_OK);
    nvidia_console_release();
    assert(!paused);
    nvidia_console_release();
    assert(resumes == 0);
    fb.address = address;
    reset();
    /* Not on any GPU at all: the same, with none probed. */
    nvidia_gpu_count = 0;
    assert(nvidia_console_hold() == AETHER_OK && !paused && suspends == 0);
    nvidia_console_release();
    nvidia_gpu_count = 1;
    reset();
}

static void screen_info(void) {
    nv_state_t nv = {0};
    NvU64 physical, size;
    NvU32 width, height, depth, pitch;
    nv.bars[1].cpu_address = UINT64_C(0x10000000);
    nv.bars[1].size = 16384;
    fb = (struct aether_framebuffer_info){.address = UINT64_C(0x10001000),
                                          .size = 8192,
                                          .width = 32,
                                          .height = 64,
                                          .stride = 128,
                                          .bits_per_pixel = 32,
                                          .red_size = 8,
                                          .red_shift = 16,
                                          .green_size = 8,
                                          .green_shift = 8,
                                          .blue_size = 8};
    for (unsigned int i = 0; i < 8; ++i) {
        if (i == 1)
            fb.address += 4096;
        if (i == 2)
            ++fb.address;
        if (i == 3)
            fb.address = nv.bars[1].cpu_address - 1;
        if (i == 4)
            fb.address = UINT64_MAX - 4095;
        if (i == 5) {
            fb.address = nv.bars[1].cpu_address;
            fb.stride = 1;
        }
        if (i == 6) {
            fb.stride = 128;
            info_error = AETHER_NOT_FOUND;
        }
        if (i == 7)
            info_error = 1;
        physical = size = UINT64_MAX;
        width = height = depth = pitch = UINT32_MAX;
        nv_get_screen_info(&nv, &physical, &width, &height, &depth, &pitch,
                           &size);
        if (i <= 1) {
            assert(physical == fb.address && size == fb.size && width == 32);
            assert(height == 64 && depth == 32 && pitch == 128);
        } else {
            assert(physical == 0 && size == 0 && width == 0 && height == 0 &&
                   depth == 0 && pitch == 0);
        }
    }
}

int main(void) {
    gpu.nv.bars[1].cpu_address = UINT64_C(0x6000000000);
    gpu.nv.bars[1].size = UINT64_C(0x200000000);
    fb = (struct aether_framebuffer_info){.address = UINT64_C(0x6000000000),
                                          .size = 8192,
                                          .width = 32,
                                          .height = 64,
                                          .stride = 128,
                                          .bits_per_pixel = 32,
                                          .red_size = 8,
                                          .red_shift = 16,
                                          .green_size = 8,
                                          .green_shift = 8,
                                          .blue_size = 8};
    reset();
    foreign_framebuffer();
    assert(nvidia_console_hold() == AETHER_OK && paused && suspends == 1);
    size_t stages = steps;
    assert(nvidia_console_hold() == AETHER_OK && steps == stages);
    nvidia_console_release();
    assert(paused && resumes == 0);
    nvidia_console_release();
    assert(resumes == 1);
    reset();
    for (size_t i = 1; i <= stages; ++i) {
        fail_step = i;
        assert(nvidia_console_hold() != AETHER_OK);
        reset();
    }
    no_bootstrap = true;
    assert(nvidia_console_hold() == AETHER_INVALID);
    reset();
    /* A boot without a framebuffer never asks, or simple would be waited on. */
    info_error = AETHER_NOT_FOUND;
    assert(nvidia_console_hold() == AETHER_OK && steps == 0);
    nvidia_console_release();
    reset();
    info_error = AETHER_DENIED;
    assert(nvidia_console_hold() == AETHER_DENIED);
    reset();
    /* ambus_resolve reports a name that never appeared as BUSY. */
    resolve_error = AETHER_BUSY;
    assert(nvidia_console_hold() == AETHER_OK);
    nvidia_console_release();
    reset();
    resolve_error = AETHER_TIMED_OUT;
    assert(nvidia_console_hold() == AETHER_TIMED_OUT);
    reset();
    const uint32_t operations[] = {AETHER_DISPLAY_CONNECT,
                                   AETHER_DISPLAY_BOOT_ACCESS};
    for (size_t i = 0; i < sizeof(operations) / sizeof(*operations); ++i) {
        for (int error = COOKIE; error <= PEER_CLOSED; ++error) {
            if (error == CAPABILITY && operations[i] == AETHER_DISPLAY_CONNECT)
                continue;
            if (error == NO_SESSION && operations[i] != AETHER_DISPLAY_CONNECT)
                continue;
            corrupt_operation = operations[i];
            corruption = error;
            assert(nvidia_console_hold() != AETHER_OK);
            if (error == TIMEOUT)
                assert(waits == 5);
            reset();
        }
        corrupt_operation = operations[i];
        reply_error = AETHER_NOT_FOUND;
        assert(nvidia_console_hold() == AETHER_NOT_FOUND);
        reset();
    }
    const int waits_status[] = {AETHER_BUSY, AETHER_INTERRUPTED,
                                AETHER_TIMED_OUT, AETHER_FAULT};
    for (size_t i = 0; i < sizeof(waits_status) / sizeof(*waits_status); ++i) {
        corrupt_operation = AETHER_DISPLAY_CONNECT;
        wait_error = waits_status[i];
        assert(nvidia_console_hold() ==
               (wait_error == AETHER_FAULT ? AETHER_FAULT : AETHER_TIMED_OUT));
        reset();
    }
    assert(nvidia_console_hold() == AETHER_OK);
    corrupt_operation = AETHER_DISPLAY_BOOT_ACCESS;
    corruption = TIMEOUT;
    nvidia_console_release();
    reset();
    console_users = SIZE_MAX;
    assert(nvidia_console_hold() == AETHER_LIMIT);
    console_users = 0;
    screen_info();
    puts("NVIDIA console: pause leases, failure cleanup, reply validation and "
         "framebuffer ownership passed");
    return 0;
}
