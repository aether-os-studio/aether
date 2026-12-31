#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <aether/format.h>
#define usnprintf snprintf
#include "../../drivers/gpu/libdrmdrv/card.c"
#undef usnprintf

static atomic_uint opened, closed, active;
static atomic_bool started, release_ioctl, waiting, event_ready;
static struct aether_queue_header queue_header;

void ulock_lock(struct ulock *lock) {
    while (atomic_exchange_explicit(&lock->word, 1, memory_order_acquire))
        sched_yield();
}
void ulock_unlock(struct ulock *lock) {
    atomic_store_explicit(&lock->word, 0, memory_order_release);
}
void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void *urealloc(void *pointer, size_t size) { return realloc(pointer, size); }
void ufree(void *pointer) { free(pointer); }

const struct aether_bootstrap *aether_entry_bootstrap(void) {
    static const struct aether_bootstrap bootstrap = {.endpoint = 1};
    return &bootstrap;
}
int64_t ambus_resolve(aether_handle_t bus, const char *name, uint64_t timeout) {
    (void)bus;
    (void)name;
    (void)timeout;
    return 2;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle == 2);
    return AETHER_OK;
}
int aether_wait_queues(const struct aether_queue_wait *queues, size_t count,
                       uint64_t deadline) {
    assert(count == 1 && queues[0].queue == 1 &&
           deadline == AETHER_WAIT_FOREVER);
    atomic_store(&waiting, true);
    while (!atomic_load(&event_ready))
        sched_yield();
    return AETHER_OK;
}
int drmdrv_open(struct drmdrv *drm, aether_handle_t endpoint, uint64_t cookie) {
    (void)cookie;
    assert(endpoint == 2);
    drm->session = 1;
    drm->queue = 1;
    drm->mapping = (uintptr_t)&queue_header;
    atomic_fetch_add(&opened, 1);
    return AETHER_OK;
}
void drmdrv_close(struct drmdrv *drm) {
    assert(drm->session == 1 && atomic_load(&active) == 0);
    atomic_fetch_add(&closed, 1);
}
int drmdrv_ioctl(struct drmdrv *drm, unsigned long request, void *argument) {
    (void)argument;
    assert(atomic_fetch_add(&active, 1) == 0);
    assert(drm->session == 1);
    if (request == 2) {
        atomic_store(&started, true);
        while (!atomic_load(&release_ioctl))
            sched_yield();
    } else if (request == 3) {
        drm->event_count = 1;
        atomic_store(&event_ready, true);
    } else {
        for (unsigned int index = 0; index < 8; ++index)
            sched_yield();
    }
    assert(atomic_fetch_sub(&active, 1) == 1);
    return AETHER_OK;
}
size_t drmdrv_poll(struct drmdrv *drm) {
    assert(drm->session == 1 && atomic_load(&active) == 0);
    return 0;
}
size_t drmdrv_event_count(struct drmdrv *drm) { return drm->event_count; }
bool drmdrv_event_read(struct drmdrv *drm, struct drmdrv_event *event) {
    if (!drm->event_count)
        return false;
    --drm->event_count;
    *event = (struct drmdrv_event){.user_data = 42};
    return true;
}
int drmdrv_capset(struct drmdrv *drm, uint32_t selector,
                  struct drmdrv_renderer *info, void *blob, size_t length,
                  size_t *written) {
    (void)drm;
    (void)selector;
    (void)info;
    (void)blob;
    (void)length;
    (void)written;
    return AETHER_NOT_SUPPORTED;
}
int drmdrv_parameter(struct drmdrv *drm, uint32_t parameter, uint64_t *value) {
    (void)drm;
    (void)parameter;
    (void)value;
    return AETHER_NOT_SUPPORTED;
}
int drmdrv_buffer_import(struct drmdrv *drm, aether_handle_t memory,
                         uint64_t length, struct drmdrv_buffer *buffer) {
    (void)drm;
    (void)memory;
    (void)length;
    (void)buffer;
    return AETHER_NOT_SUPPORTED;
}
int drmdrv_buffer_memory(struct drmdrv *drm, uint32_t handle,
                         aether_handle_t *memory, uint64_t *size) {
    (void)drm;
    (void)handle;
    (void)memory;
    (void)size;
    return AETHER_NOT_SUPPORTED;
}
bool drmdrv_buffer_mapped(struct drmdrv *drm, uintptr_t address, size_t size) {
    (void)drm;
    (void)address;
    (void)size;
    return false;
}

static void *exercise(void *argument) {
    unsigned long request = (unsigned long)(uintptr_t)argument;
    for (unsigned int index = 0; index < (request == 2 ? 1U : 200U); ++index) {
        assert(drmdrv_card_ioctl(7, 0, request, NULL) == AETHER_OK);
        bool pending;
        if (request != 2)
            assert(drmdrv_card_pending(7, &pending) == AETHER_OK);
    }
    return NULL;
}
static void *read_event(void *unused) {
    (void)unused;
    struct drm_event_vblank event;
    size_t actual;
    assert(drmdrv_card_read(7, &event, sizeof(event), true, &actual) ==
           AETHER_OK);
    assert(actual == sizeof(event) && event.user_data == 42);
    return NULL;
}
int main(void) {
    pthread_t threads[4];
    for (size_t index = 0; index < 4; ++index)
        assert(pthread_create(&threads[index], NULL, exercise, (void *)1) == 0);
    for (size_t index = 0; index < 4; ++index)
        assert(pthread_join(threads[index], NULL) == 0);
    assert(atomic_load(&opened) == 1);
    assert(drmdrv_card_dup(7, 8) == AETHER_OK);
    assert(drmdrv_card_close(7) == AETHER_OK);
    assert(drmdrv_card_ioctl(8, 0, 1, NULL) == AETHER_OK);
    assert(drmdrv_card_dup(8, 7) == AETHER_OK);
    assert(drmdrv_card_close(8) == AETHER_OK);
    assert(pthread_create(&threads[0], NULL, read_event, NULL) == 0);
    while (!atomic_load(&waiting))
        sched_yield();
    assert(drmdrv_card_ioctl(7, 0, 3, NULL) == AETHER_OK);
    assert(pthread_join(threads[0], NULL) == 0);
    assert(pthread_create(&threads[0], NULL, exercise, (void *)2) == 0);
    while (!atomic_load(&started))
        sched_yield();
    assert(drmdrv_card_close(7) == AETHER_OK);
    assert(atomic_load(&closed) == 0);
    atomic_store(&release_ioctl, true);
    assert(pthread_join(threads[0], NULL) == 0);
    assert(atomic_load(&closed) == 1 && cards.count == 0 &&
           connections == NULL);
    uhashmap_destroy(&cards);
    puts("DRM CARD TEST PASS");
    return 0;
}
