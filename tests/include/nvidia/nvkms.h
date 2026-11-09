#ifndef TEST_NVIDIA_KMS_H
#define TEST_NVIDIA_KMS_H
#include <nvkms-kapi.h>
#include <os-interface.h>
typedef struct nvkms_per_open nvkms_per_open_handle_t;
enum NvKmsClientType { NVKMS_CLIENT_USER_SPACE, NVKMS_CLIENT_KERNEL_SPACE };
NvBool nvKmsModuleLoad(void);
void nvKmsModuleUnload(void);
NvBool nvKmsKapiGetFunctionsTableInternal(struct NvKmsKapiFunctionsTable *);
void *nvKmsOpen(NvU32, enum NvKmsClientType, nvkms_per_open_handle_t *);
void nvKmsClose(void *);
NvBool nvKmsIoctl(void *, NvU32, NvU64, size_t);
void nvKmsKapiHandleEventQueueChange(struct NvKmsKapiDevice *);
#endif
