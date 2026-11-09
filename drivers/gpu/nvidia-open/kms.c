#include "kms.h"
#include "rm.h"
#include "async.h"
#include "thread.h"
#include "server.h"
#include <aether/umalloc.h>
#include <nvidia-open/version.h>
#include <nvkms.h>
#include <nvidia-modeset-os-interface.h>
#include <os-interface.h>

struct ulock nvidia_kms_lock = ULOCK_INITIALIZER;
static struct ulock kms_module_lock = ULOCK_INITIALIZER;
static size_t kms_users, kms_opens;
static struct NvKmsKapiFunctionsTable kms_functions;
static struct os_work_queue *kms_events;
static nvidia_stack_t *kms_stack;

struct nvkms_per_open {
    void *data;
    struct NvKmsKapiDevice *device;
    /* Set for a user client of /dev/nvidia-modeset. */
    struct cdev_file *file;
    bool event_pending;
};

struct kms_gpu {
    struct kms_gpu *next;
    struct nvidia_device *device;
    size_t users;
};
static struct kms_gpu *kms_gpus;

NV_STATUS nvidia_kms_get(const struct NvKmsKapiFunctionsTable **out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    ulock_lock(&kms_module_lock);
    NV_STATUS status = NV_ERR_NO_MEMORY;
    if (kms_users != 0) {
        if (kms_users != SIZE_MAX) {
            ++kms_users;
            status = NV_OK;
        }
        goto done;
    }
    status = nvidia_rm_module_get();
    if (status != NV_OK)
        goto done;
    status = nvidia_stack_create(&kms_stack);
    if (status != NV_OK)
        goto put_rm;
    status = nvidia_work_queue_create(&kms_events);
    if (status != NV_OK)
        goto free_stack;
    status = nvidia_kms_timers_init();
    if (status != NV_OK)
        goto stop_events;
    kms_functions = (struct NvKmsKapiFunctionsTable){.versionString =
                                                         AETHER_NVIDIA_VERSION};
    ulock_lock(&nvidia_kms_lock);
    bool loaded =
        nvKmsKapiGetFunctionsTableInternal(&kms_functions) && nvKmsModuleLoad();
    ulock_unlock(&nvidia_kms_lock);
    if (!loaded) {
        status = NV_ERR_OPERATING_SYSTEM;
        nvidia_kms_timers_shutdown();
        goto stop_events;
    }
    kms_users = 1;
    status = NV_OK;
    goto done;
stop_events:
    nvidia_work_queue_destroy(kms_events);
    kms_events = NULL;
free_stack:
    ufree(kms_stack);
    kms_stack = NULL;
put_rm:
    nvidia_rm_module_put();
done:
    if (status == NV_OK)
        *out = &kms_functions;
    ulock_unlock(&kms_module_lock);
    return status;
}

void nvidia_kms_put(void) {
    ulock_lock(&kms_module_lock);
    if (kms_users == 0) {
        static const char message[] =
            "nvidia-open: modeset module reference underflow";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    if (--kms_users == 0) {
        ulock_lock(&nvidia_kms_lock);
        if (kms_opens != 0 || kms_gpus != NULL) {
            static const char message[] =
                "nvidia-open: unloading an open modeset module";
            aether_log_panic(message, sizeof(message) - 1U);
        }
        nvKmsModuleUnload();
        ulock_unlock(&nvidia_kms_lock);
        nvidia_kms_timers_shutdown();
        nvidia_work_queue_destroy(kms_events);
        kms_events = NULL;
        ufree(kms_stack);
        kms_stack = NULL;
        nvidia_rm_module_put();
    }
    ulock_unlock(&kms_module_lock);
}

void nvkms_call_rm(void *operation) {
    rm_kernel_rmapi_op(kms_stack, operation);
}

NvU32 nvkms_enumerate_gpus(nv_gpu_info_t *info) {
    return nvidia_rm_enumerate(info);
}

NvBool nvkms_open_gpu(NvU32 gpu_id, NvBool reset_aware) {
    struct nvidia_device *device = nvidia_rm_get(gpu_id);
    if (device == NULL)
        return NV_FALSE;
    struct kms_gpu *gpu = kms_gpus;
    while (gpu != NULL && gpu->device != device)
        gpu = gpu->next;
    bool created = gpu == NULL;
    if (created) {
        gpu = ucalloc(1, sizeof(*gpu));
        if (gpu == NULL)
            goto put_device;
        gpu->device = device;
    } else if (gpu->users == SIZE_MAX) {
        goto put_device;
    }
    if (nvidia_adapter_open(device) != NV_OK)
        goto free_gpu;
    if (!reset_aware && rm_set_external_kernel_client_count(
                            kms_stack, &device->nv, NV_TRUE) != NV_OK) {
        nvidia_adapter_close(device);
        goto free_gpu;
    }
    ++gpu->users;
    if (created) {
        gpu->next = kms_gpus;
        kms_gpus = gpu;
    } else {
        nvidia_rm_put(device);
    }
    return NV_TRUE;
free_gpu:
    if (created)
        ufree(gpu);
put_device:
    nvidia_rm_put(device);
    return NV_FALSE;
}

void nvkms_close_gpu(NvU32 gpu_id, NvBool reset_aware) {
    /* A KAPI device that failed before its open still closes, with no id. */
    if (gpu_id == 0)
        return;
    struct kms_gpu **link = &kms_gpus;
    while (*link != NULL && (*link)->device->nv.gpu_id != gpu_id)
        link = &(*link)->next;
    struct kms_gpu *gpu = *link;
    if (gpu == NULL) {
        static const char message[] =
            "nvidia-open: closing an unopened modeset GPU";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    struct nvidia_device *device = gpu->device;
    nvidia_adapter_close(device);
    if (!reset_aware && rm_set_external_kernel_client_count(
                            kms_stack, &device->nv, NV_FALSE) != NV_OK) {
        static const char message[] =
            "nvidia-open: modeset client release failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    if (--gpu->users == 0) {
        *link = gpu->next;
        ufree(gpu);
        nvidia_rm_put(device);
    }
}

struct nvkms_per_open *nvkms_open_from_kapi(struct NvKmsKapiDevice *device) {
    if (device == NULL)
        return NULL;
    struct nvkms_per_open *open = ucalloc(1, sizeof(*open));
    if (open == NULL)
        return NULL;
    open->device = device;
    ulock_lock(&nvidia_kms_lock);
    if (kms_opens != SIZE_MAX)
        open->data = nvKmsOpen(os_get_current_process(),
                               NVKMS_CLIENT_KERNEL_SPACE, open);
    if (open->data != NULL)
        ++kms_opens;
    ulock_unlock(&nvidia_kms_lock);
    if (open->data == NULL) {
        ufree(open);
        return NULL;
    }
    return open;
}

void nvkms_close_from_kapi(struct nvkms_per_open *open) {
    if (open == NULL)
        return;
    ulock_lock(&nvidia_kms_lock);
    nvKmsClose(open->data);
    open->data = NULL;
    --kms_opens;
    ulock_unlock(&nvidia_kms_lock);
    if (os_flush_work_queue(kms_events, NV_FALSE) != NV_OK) {
        static const char message[] = "nvidia-open: modeset event drain failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    ufree(open);
}

NvBool nvkms_ioctl_from_kapi(struct nvkms_per_open *open, NvU32 command,
                             void *parameters, const size_t size) {
    if (open == NULL || parameters == NULL || size == 0)
        return NV_FALSE;
    ulock_lock(&nvidia_kms_lock);
    NvBool result =
        open->data != NULL &&
        nvKmsIoctl(open->data, command, (NvU64)(uintptr_t)parameters, size);
    ulock_unlock(&nvidia_kms_lock);
    return result;
}

NvBool nvkms_ioctl_from_kapi_try_pmlock(struct nvkms_per_open *open,
                                        NvU32 command, void *parameters,
                                        const size_t size) {
    return nvkms_ioctl_from_kapi(open, command, parameters, size);
}

static void handle_events(void *argument) {
    struct nvkms_per_open *open = argument;
    ulock_lock(&nvidia_kms_lock);
    open->event_pending = false;
    bool active = open->data != NULL;
    ulock_unlock(&nvidia_kms_lock);
    if (active)
        nvKmsKapiHandleEventQueueChange(open->device);
}

void nvkms_event_queue_changed(nvkms_per_open_handle_t *open,
                               NvBool available) {
    if (open != NULL && open->file != NULL) {
        nvidia_modeset_ready(open->file, available);
        return;
    }
    if (open == NULL || !available || open->event_pending)
        return;
    open->event_pending = true;
    if (nvidia_work_submit(kms_events, handle_events, open) != NV_OK) {
        static const char message[] =
            "nvidia-open: modeset event submission failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
}

struct nvkms_per_open *nvidia_kms_open_user(struct cdev_file *file) {
    struct nvkms_per_open *open = ucalloc(1, sizeof(*open));
    if (open == NULL)
        return NULL;
    open->file = file;
    ulock_lock(&nvidia_kms_lock);
    if (kms_opens != SIZE_MAX)
        open->data =
            nvKmsOpen(os_get_current_process(), NVKMS_CLIENT_USER_SPACE, open);
    if (open->data != NULL)
        ++kms_opens;
    ulock_unlock(&nvidia_kms_lock);
    if (open->data == NULL) {
        ufree(open);
        return NULL;
    }
    return open;
}

bool nvidia_kms_ioctl_user(struct nvkms_per_open *open, NvU32 command,
                           NvU64 address, size_t size) {
    ulock_lock(&nvidia_kms_lock);
    bool result =
        open->data != NULL && nvKmsIoctl(open->data, command, address, size);
    ulock_unlock(&nvidia_kms_lock);
    return result;
}

void nvidia_kms_close_user(struct nvkms_per_open *open) {
    ulock_lock(&nvidia_kms_lock);
    nvKmsClose(open->data);
    open->data = NULL;
    --kms_opens;
    ulock_unlock(&nvidia_kms_lock);
    ufree(open);
}
