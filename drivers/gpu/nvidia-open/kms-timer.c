#include "kms.h"
#include "thread.h"
#include <aether/umalloc.h>
#include <nvidia-modeset-os-interface.h>

struct nvkms_ref_ptr {
    atomic_size_t users;
    void *pointer;
};

struct nvkms_ref_ptr *nvkms_alloc_ref_ptr(void *pointer) {
    struct nvkms_ref_ptr *reference = umalloc(sizeof(*reference));
    if (reference != NULL) {
        atomic_init(&reference->users, 1);
        reference->pointer = pointer;
    }
    return reference;
}

void nvkms_inc_ref(struct nvkms_ref_ptr *reference) {
    size_t users = atomic_load(&reference->users);
    do {
        if (users == 0 || users == SIZE_MAX) {
            static const char message[] =
                "nvidia-open: invalid modeset reference";
            aether_log_panic(message, sizeof(message) - 1U);
        }
    } while (
        !atomic_compare_exchange_weak(&reference->users, &users, users + 1));
}

void *nvkms_dec_ref(struct nvkms_ref_ptr *reference) {
    void *pointer = reference->pointer;
    size_t users =
        atomic_fetch_sub_explicit(&reference->users, 1, memory_order_acq_rel);
    if (users == 0) {
        static const char message[] =
            "nvidia-open: modeset reference underflow";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    if (users == 1)
        ufree(reference);
    return pointer;
}

void nvkms_free_ref_ptr(struct nvkms_ref_ptr *reference) {
    if (reference != NULL) {
        reference->pointer = NULL;
        (void)nvkms_dec_ref(reference);
    }
}

struct nvkms_timer_t {
    struct nvkms_timer_t *next, *all_next;
    nvkms_timer_proc_t *function;
    void *data;
    struct nvkms_ref_ptr *reference;
    NvU32 value;
    uint64_t deadline;
    bool armed;
};

static struct kms_timer_service {
    struct ulock lock;
    struct nvidia_thread thread;
    atomic_uint changed;
    struct nvkms_timer_t *pending, *all;
    bool stopping;
} *kms_timers;

static uint64_t kms_timer_now(void) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0) {
        static const char message[] = "nvidia-open: modeset timer clock failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    return (uint64_t)now;
}

static void kms_timer_remove(struct nvkms_timer_t *timer) {
    if (!timer->armed)
        return;
    struct nvkms_timer_t **link = &kms_timers->pending;
    while (*link != timer)
        link = &(*link)->next;
    *link = timer->next;
    timer->next = NULL;
    timer->armed = false;
}

static void kms_timer_free(struct nvkms_timer_t *timer) {
    kms_timer_remove(timer);
    struct nvkms_timer_t **link = &kms_timers->all;
    while (*link != timer)
        link = &(*link)->all_next;
    *link = timer->all_next;
    if (timer->reference != NULL)
        (void)nvkms_dec_ref(timer->reference);
    ufree(timer);
}

static void kms_timer_main(void *unused) {
    (void)unused;
    ulock_lock(&kms_timers->lock);
    while (!kms_timers->stopping) {
        struct nvkms_timer_t *timer = kms_timers->pending;
        uint64_t deadline = timer != NULL ? timer->deadline : UINT64_MAX;
        if (timer == NULL || kms_timer_now() < deadline) {
            unsigned int sequence = atomic_load(&kms_timers->changed);
            ulock_unlock(&kms_timers->lock);
            nvidia_wait(&kms_timers->changed, sequence, deadline);
            ulock_lock(&kms_timers->lock);
            continue;
        }
        // Take the KMS lock before choosing a timer; cancellation may free it.
        ulock_unlock(&kms_timers->lock);
        ulock_lock(&nvidia_kms_lock);
        ulock_lock(&kms_timers->lock);
        timer = kms_timers->pending;
        if (!kms_timers->stopping && timer != NULL &&
            kms_timer_now() >= timer->deadline) {
            kms_timer_remove(timer);
            nvkms_timer_proc_t *function = timer->function;
            NvU32 value = timer->value;
            void *data = timer->data;
            bool invoke = true;
            if (timer->reference != NULL) {
                data = nvkms_dec_ref(timer->reference);
                invoke = data != NULL;
                timer->reference = NULL;
                kms_timer_free(timer);
            }
            ulock_unlock(&kms_timers->lock);
            if (invoke)
                function(data, value);
            ulock_lock(&kms_timers->lock);
        }
        ulock_unlock(&kms_timers->lock);
        ulock_unlock(&nvidia_kms_lock);
        ulock_lock(&kms_timers->lock);
    }
    ulock_unlock(&kms_timers->lock);
}

NV_STATUS nvidia_kms_timers_init(void) {
    if (kms_timers != NULL)
        return NV_ERR_INVALID_STATE;
    kms_timers = ucalloc(1, sizeof(*kms_timers));
    if (kms_timers == NULL)
        return NV_ERR_NO_MEMORY;
    ulock_init(&kms_timers->lock);
    atomic_init(&kms_timers->changed, 0);
    NV_STATUS status =
        nvidia_thread_start(&kms_timers->thread, kms_timer_main, NULL);
    if (status != NV_OK) {
        ufree(kms_timers);
        kms_timers = NULL;
    }
    return status;
}

void nvidia_kms_timers_shutdown(void) {
    if (kms_timers == NULL)
        return;
    ulock_lock(&kms_timers->lock);
    kms_timers->stopping = true;
    nvidia_wake(&kms_timers->changed);
    ulock_unlock(&kms_timers->lock);
    nvidia_thread_join(&kms_timers->thread);
    ulock_lock(&nvidia_kms_lock);
    while (kms_timers->all != NULL)
        kms_timer_free(kms_timers->all);
    ufree(kms_timers);
    kms_timers = NULL;
    ulock_unlock(&nvidia_kms_lock);
}

static nvkms_timer_handle_t *kms_timer_allocate(nvkms_timer_proc_t *function,
                                                void *data,
                                                struct nvkms_ref_ptr *reference,
                                                NvU32 value, NvU64 usec) {
    if (kms_timers == NULL || function == NULL)
        return NULL;
    struct nvkms_timer_t *timer = ucalloc(1, sizeof(*timer));
    if (timer == NULL)
        return NULL;
    uint64_t now = kms_timer_now();
    timer->deadline =
        usec > (INT64_MAX - now) / 1000U ? INT64_MAX : now + usec * 1000U;
    timer->function = function;
    timer->data = data;
    timer->reference = reference;
    timer->value = value;
    ulock_lock(&kms_timers->lock);
    if (kms_timers->stopping) {
        ulock_unlock(&kms_timers->lock);
        ufree(timer);
        return NULL;
    }
    if (reference != NULL)
        nvkms_inc_ref(reference);
    struct nvkms_timer_t **link = &kms_timers->pending;
    while (*link != NULL && (*link)->deadline <= timer->deadline)
        link = &(*link)->next;
    timer->next = *link;
    *link = timer;
    timer->armed = true;
    timer->all_next = kms_timers->all;
    kms_timers->all = timer;
    nvidia_wake(&kms_timers->changed);
    ulock_unlock(&kms_timers->lock);
    return timer;
}

nvkms_timer_handle_t *nvkms_alloc_timer(nvkms_timer_proc_t *function,
                                        void *data, NvU32 value, NvU64 usec) {
    return kms_timer_allocate(function, data, NULL, value, usec);
}

NvBool nvkms_alloc_timer_with_ref_ptr(nvkms_timer_proc_t *function,
                                      struct nvkms_ref_ptr *reference,
                                      NvU32 value, NvU64 usec) {
    return reference != NULL &&
           kms_timer_allocate(function, NULL, reference, value, usec) != NULL;
}

void nvkms_free_timer(nvkms_timer_handle_t *timer) {
    if (timer == NULL)
        return;
    ulock_lock(&kms_timers->lock);
    kms_timer_free(timer);
    nvidia_wake(&kms_timers->changed);
    ulock_unlock(&kms_timers->lock);
}
