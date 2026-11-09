#ifndef TEST_NVIDIA_OS_INTERFACE_H
#define TEST_NVIDIA_OS_INTERFACE_H

#include <stdint.h>

/* Production compilation checks the declarations against the pinned SDK. */
#define NV_API_CALL
#include <stddef.h>
struct NvKmsKapiDevice;
typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef uint8_t NvU8;
typedef uint16_t NvU16;
typedef uint8_t NvBool;
typedef int32_t NvS32;
typedef uint32_t NV_STATUS;
typedef enum { RS_ACCESS_PERFMON, RS_ACCESS_NICE } RsAccessRight;
typedef struct {
    NvU32 os_major_version, os_minor_version, os_build_number;
    const char *os_build_version_str, *os_build_date_plus_str;
} os_version_info;
#define OS_CURRENT_PROCESS_FLAG_NONE 0U
#define OS_CGROUP_IMPL_NONE 0U
NvU32 os_get_current_process(void);
NV_STATUS os_get_current_thread(NvU64 *);
NvBool os_is_administrator(void);
typedef struct os_wait_queue os_wait_queue;
#define NV_OK 0U
#define NV_ERR_INVALID_ARGUMENT 0x1fU
#define NV_ERR_INVALID_STATE 0x40U
#define NV_ERR_NO_MEMORY 0x51U
#define NV_ERR_TIMEOUT_RETRY 0x66U
#define NV_ERR_OPERATING_SYSTEM 0x59U
#define NV_ERR_INVALID_ADDRESS 0x1eU
#define NV_ERR_NOT_SUPPORTED 0x56U
#define NV_ERR_NOT_READY 0x55U
#define NV_ERR_ILLEGAL_ACTION 0x25U
#define NV_ERR_OBJECT_NOT_FOUND 0x57U

struct os_work_queue;
NV_STATUS os_queue_work_item(struct os_work_queue *, void *);
NV_STATUS os_flush_work_queue(struct os_work_queue *, NvBool);
NvBool os_is_queue_flush_ongoing(struct os_work_queue *);
#define NV_FALSE 0U
#define NV_TRUE 1U
#define NV_DBG_INFO 0U
#define NV_DBG_SETUP 1U
#define NV_DBG_USERERRORS 2U
#define NV_DBG_WARNINGS 3U
#define NV_DBG_ERRORS 4U
NvS32 os_string_compare(const char *, const char *);
NV_STATUS os_delay_us(NvU32);
NV_STATUS os_delay(NvU32);
NV_STATUS os_schedule(void);
void os_dbg_set_level(NvU32);
int nv_printf(NvU32, const char *, ...);
void *os_alloc_semaphore(NvU32);
void os_free_semaphore(void *);
NV_STATUS os_acquire_semaphore(void *);
NV_STATUS os_release_semaphore(void *);
#define NV_MEMORY_CACHED 0U
#define NV_MEMORY_UNCACHED 1U
#define NV_MEMORY_WRITECOMBINED 2U
#define NV_MEMORY_WRITEBACK 5U
#define NV_MEMORY_DEFAULT 6U
#define NV_MEMORY_UNCACHED_WEAK 7U

void *os_pci_init_handle(NvU32, NvU8, NvU8, NvU8, NvU16 *, NvU16 *);
NV_STATUS os_pci_read_byte(void *, NvU32, NvU8 *);
NV_STATUS os_pci_read_word(void *, NvU32, NvU16 *);
NV_STATUS os_pci_read_dword(void *, NvU32, NvU32 *);
NV_STATUS os_pci_write_byte(void *, NvU32, NvU8);
NV_STATUS os_pci_write_word(void *, NvU32, NvU16);
NV_STATUS os_pci_write_dword(void *, NvU32, NvU32);
NvBool os_pci_remove_supported(void);
void *os_map_kernel_space(NvU64, NvU64, NvU32);
void os_unmap_kernel_space(void *, NvU64);
NV_STATUS os_allocate_temporary_file(void **, NvU64);
void os_close_file(void *);
NV_STATUS os_write_file(void *, NvU8 *, NvU64, NvU64);
NV_STATUS os_read_file(void *, NvU8 *, NvU64, NvU64);
NV_STATUS os_open_readonly_file(const char *, void **);
NV_STATUS os_open_and_read_file(const char *, NvU8 *, NvU64);

#endif
