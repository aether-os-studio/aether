#include <aether/format.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <limits.h>
#include <nv.h>
#include <nvidia-modeset-os-interface.h>
#include <nvlink_os.h>
#include <os-interface.h>
#include <stdatomic.h>

static struct ulock log_lock = ULOCK_INITIALIZER;
static atomic_uint debug_level;

static int write_message(enum aether_log_level level, const char *text,
                         size_t length) {
    int result = AETHER_OK;
    ulock_lock(&log_lock);
    while (length != 0) {
        size_t count = length < AETHER_LOG_LIMIT ? length : AETHER_LOG_LIMIT;
        result = aether_log_stream(level, text, count);
        if (result != AETHER_OK)
            break;
        text += count;
        length -= count;
    }
    ulock_unlock(&log_lock);
    return result;
}

static int log_failure(const char *reason) {
    (void)write_message(AETHER_LOG_ERROR, reason, strlen(reason));
    return -1;
}

static int logv(enum aether_log_level level, const char *prefix,
                const char *format, va_list arguments) {
    int length = uvsnprintf(NULL, 0, format, arguments);
    size_t head = strlen(prefix);
    if (length < 0 || head > (size_t)INT_MAX - (size_t)length)
        return log_failure("nvidia-open: invalid log format or length\n");
    size_t size = head + (size_t)length;
    char *text = umalloc(size + 1U);
    if (text == NULL)
        return log_failure("nvidia-open: log allocation failed\n");
    memcpy(text, prefix, head);
    int formatted =
        uvsnprintf(text + head, (size_t)length + 1U, format, arguments);
    int result =
        formatted == length ? write_message(level, text, size) : AETHER_INVALID;
    ufree(text);
    return result == AETHER_OK ? (int)size : -1;
}

static int print(enum aether_log_level level, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = logv(level, "", format, arguments);
    va_end(arguments);
    return result;
}

static enum aether_log_level rm_level(NvU32 level) {
    return level >= NV_DBG_ERRORS     ? AETHER_LOG_ERROR
           : level >= NV_DBG_WARNINGS ? AETHER_LOG_WARN
                                      : AETHER_LOG_INFO;
}

void NV_API_CALL out_string(const char *text) {
    if (text != NULL)
        (void)write_message(AETHER_LOG_INFO, text, strlen(text));
}

int NV_API_CALL nv_vprintf(NvU32 level, const char *format, va_list arguments) {
    if (level <
        ((atomic_load_explicit(&debug_level, memory_order_relaxed) >> 4) &
         0x3U))
        return 0;
    return logv(rm_level(level), "", format, arguments);
}

int NV_API_CALL nv_printf(NvU32 level, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = nv_vprintf(level, format, arguments);
    va_end(arguments);
    return result;
}

int NV_API_CALL nv_dev_vprintf(nv_state_t *nv, NV_LOG_LEVEL level,
                               const char *format, va_list arguments) {
    if (nv == NULL)
        return 0;
    char prefix[sizeof("nvidia ffffffff:ff:ff.f: ")];
    int head = usnprintf(prefix, sizeof(prefix), "nvidia " NV_PCI_DEV_FMT ": ",
                         NV_PCI_DEV_FMT_ARGS(nv));
    if (head < 0 || (size_t)head >= sizeof(prefix))
        return log_failure("nvidia-open: invalid PCI log address\n");
    enum aether_log_level severity =
        level >= NV_LOG_LEVEL_ERROR     ? AETHER_LOG_ERROR
        : level == NV_LOG_LEVEL_WARNING ? AETHER_LOG_WARN
        : level == NV_LOG_LEVEL_DEBUG   ? AETHER_LOG_DEBUG
                                        : AETHER_LOG_INFO;
    return logv(severity, prefix, format, arguments);
}

int NV_API_CALL nv_dev_printf(nv_state_t *nv, NV_LOG_LEVEL level,
                              const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = nv_dev_vprintf(nv, level, format, arguments);
    va_end(arguments);
    return result;
}

NvS32 NV_API_CALL os_vsnprintf(char *buffer, NvU32 size, const char *format,
                               va_list arguments) {
    return uvsnprintf(buffer, size, format, arguments);
}

NvS32 NV_API_CALL os_snprintf(char *buffer, NvU32 size, const char *format,
                              ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = os_vsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return result;
}

void NV_API_CALL os_log_error(const char *format, va_list arguments) {
    (void)logv(AETHER_LOG_ERROR, "", format, arguments);
}

NV_STATUS NV_API_CALL nv_log_error(nv_state_t *nv, NvU32 number,
                                   const char *format, va_list arguments) {
    char prefix[sizeof("NVRM: Xid (PCI:ffffffff:ff:ff.f): 4294967295, ")];
    int head =
        nv != NULL
            ? usnprintf(prefix, sizeof(prefix),
                        "NVRM: Xid (PCI:" NV_PCI_DEV_FMT "): %u, ",
                        NV_PCI_DEV_FMT_ARGS(nv), number)
            : usnprintf(prefix, sizeof(prefix), "NVRM: Xid: %u, ", number);
    if (head < 0 || (size_t)head >= sizeof(prefix))
        return NV_ERR_INVALID_ARGUMENT;
    return logv(AETHER_LOG_ERROR, prefix, format, arguments) >= 0
               ? NV_OK
               : NV_ERR_OPERATING_SYSTEM;
}

void NV_API_CALL os_dbg_set_level(NvU32 level) {
    atomic_store_explicit(&debug_level, level, memory_order_relaxed);
}

int nvkms_vsnprintf(char *buffer, size_t size, const char *format,
                    va_list arguments) {
    return uvsnprintf(buffer, size, format, arguments);
}

int nvkms_snprintf(char *buffer, size_t size, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = nvkms_vsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return result;
}

void nvkms_log(const int level, const char *gpu_prefix, const char *message) {
    enum aether_log_level severity =
        level == NVKMS_LOG_LEVEL_ERROR  ? AETHER_LOG_ERROR
        : level == NVKMS_LOG_LEVEL_WARN ? AETHER_LOG_WARN
                                        : AETHER_LOG_INFO;
    (void)print(severity, "nvidia-modeset: %s: %s\n",
                gpu_prefix != NULL ? gpu_prefix : "",
                message != NULL ? message : "");
}

void nvlink_print(const char *file, int line, const char *function, int level,
                  const char *format, ...) {
    (void)file;
    (void)line;
    (void)function;
    if ((NvU32)level <
        ((atomic_load_explicit(&debug_level, memory_order_relaxed) >> 4) &
         0x3U))
        return;
    va_list arguments;
    va_start(arguments, format);
    (void)logv(rm_level((NvU32)level), "nvlink: ", format, arguments);
    va_end(arguments);
}
