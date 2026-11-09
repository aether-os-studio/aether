#ifndef TEST_NVLINK_EXPORT_H
#define TEST_NVLINK_EXPORT_H
typedef int NvlStatus;
#define NVL_SUCCESS 0
NvlStatus nvlink_lib_initialize(void);
NvlStatus nvlink_lib_unload(void);
#endif
