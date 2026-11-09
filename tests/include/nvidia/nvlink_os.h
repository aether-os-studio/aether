#ifndef TEST_NVIDIA_NVLINK_OS_H
#define TEST_NVIDIA_NVLINK_OS_H

#include <os-interface.h>

typedef size_t NvLength;
typedef int NvlStatus;
#define NVL_ERR_NOT_SUPPORTED 13

void *nvlink_malloc(NvLength);
void nvlink_free(void *);
void *nvlink_memset(void *, int, NvLength);
void *nvlink_memcpy(void *, const void *, NvLength);
int nvlink_memcmp(const void *, const void *, NvLength);
NvU32 nvlink_memRd32(const volatile void *);
void nvlink_memWr32(volatile void *, NvU32);
NvU64 nvlink_memRd64(const volatile void *);
void nvlink_memWr64(volatile void *, NvU64);
char *nvlink_strcpy(char *, const char *);
NvLength nvlink_strlen(const char *);
int nvlink_strcmp(const char *, const char *);
int nvlink_snprintf(char *, NvLength, const char *, ...);
void *nvlink_allocLock(void);
void nvlink_acquireLock(void *);
NvBool nvlink_isLockOwner(void *);
void nvlink_releaseLock(void *);
void nvlink_freeLock(void *);
void nvlink_assert(int);
void nvlink_sleep(unsigned int);
void nvlink_print(const char *, int, const char *, int, const char *, ...);
int nvlink_is_admin(void);
NvU64 nvlink_get_platform_time(void);
NvlStatus nvlink_acquire_fabric_mgmt_cap(void *, NvU64);
int nvlink_is_fabric_manager(void *);

#endif
