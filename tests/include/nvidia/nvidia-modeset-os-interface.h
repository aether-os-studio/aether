#ifndef TEST_NVIDIA_MODESET_OS_INTERFACE_H
#define TEST_NVIDIA_MODESET_OS_INTERFACE_H
#include <os-interface.h>
#define NVKMS_LOG_LEVEL_INFO 0
#define NVKMS_LOG_LEVEL_WARN 1
#define NVKMS_LOG_LEVEL_ERROR 2
enum NvKmsSyncPtOp {
    NVKMS_SYNCPT_OP_ALLOC,
    NVKMS_SYNCPT_OP_PUT,
    NVKMS_SYNCPT_OP_FD_TO_ID_AND_THRESH,
    NVKMS_SYNCPT_OP_ID_AND_THRESH_TO_FD,
    NVKMS_SYNCPT_OP_READ_MINVAL,
};
typedef struct {
    struct {
        const char *syncpt_name;
        NvU32 id;
    } alloc;
    struct {
        NvU32 id;
    } put;
    struct {
        NvS32 fd;
        NvU32 id, thresh;
    } fd_to_id_and_thresh;
    struct {
        NvU32 id, thresh;
        NvS32 fd;
    } id_and_thresh_to_fd;
    struct {
        NvU32 id, minval;
    } read_minval;
} NvKmsSyncPtOpParams;
enum NvKmsDebugForceColorSpace {
    NVKMS_DEBUG_FORCE_COLOR_SPACE_NONE,
    NVKMS_DEBUG_FORCE_COLOR_SPACE_RGB,
    NVKMS_DEBUG_FORCE_COLOR_SPACE_YUV444,
    NVKMS_DEBUG_FORCE_COLOR_SPACE_YUV422,
    NVKMS_DEBUG_FORCE_COLOR_SPACE_MAX,
};
enum NvKmsFailAllocCoreChannelMethod {
    NVKMS_FAIL_ALLOC_CORE_CHANNEL_RM_SETUP_CORE_CHANNEL,
    NVKMS_FAIL_ALLOC_CORE_CHANNEL_RESTORE_CONSOLE,
    NVKMS_FAIL_ALLOC_CORE_CHANNEL_NO_CLASS,
};
enum NvKmsFrlRateForce {
    NVKMS_FRL_RATE_FORCE_NONE,
    NVKMS_FRL_RATE_FORCE_MAX,
    NVKMS_FRL_RATE_FORCE_MAX_DSC,
};
struct nvkms_backlight_device;
typedef struct nvkms_sema_t nvkms_sema_handle_t;
struct nvkms_ref_ptr;
struct nvkms_ref_ptr *nvkms_alloc_ref_ptr(void *);
void nvkms_free_ref_ptr(struct nvkms_ref_ptr *);
void nvkms_inc_ref(struct nvkms_ref_ptr *);
void *nvkms_dec_ref(struct nvkms_ref_ptr *);
typedef void nvkms_timer_proc_t(void *, NvU32);
typedef struct nvkms_timer_t nvkms_timer_handle_t;
nvkms_timer_handle_t *nvkms_alloc_timer(nvkms_timer_proc_t *, void *, NvU32,
                                        NvU64);
NvBool nvkms_alloc_timer_with_ref_ptr(nvkms_timer_proc_t *,
                                      struct nvkms_ref_ptr *, NvU32, NvU64);
void nvkms_free_timer(nvkms_timer_handle_t *);
struct nvkms_per_open;
struct nvkms_per_open *nvkms_open_from_kapi(struct NvKmsKapiDevice *);
void nvkms_close_from_kapi(struct nvkms_per_open *);
NvBool nvkms_ioctl_from_kapi(struct nvkms_per_open *, NvU32, void *, size_t);
NvBool nvkms_ioctl_from_kapi_try_pmlock(struct nvkms_per_open *, NvU32, void *,
                                        size_t);
void nvkms_event_queue_changed(struct nvkms_per_open *, NvBool);
#endif
