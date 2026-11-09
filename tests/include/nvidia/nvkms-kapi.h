#ifndef TEST_NVIDIA_KMS_KAPI_H
#define TEST_NVIDIA_KMS_KAPI_H
#include <stdatomic.h>
struct NvKmsKapiDevice {
    void *open;
    atomic_uint events;
};
struct NvKmsKapiFunctionsTable {
    const char *versionString;
};
#endif
