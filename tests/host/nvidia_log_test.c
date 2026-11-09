#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/gpu/nvidia-open/log.c"

static char *captured;
static size_t captured_size, calls, fail_call, allocations;
static bool fail_allocate;
static enum aether_log_level last_level;

void *umalloc(size_t size) {
    if (fail_allocate)
        return NULL;
    void *memory = malloc(size);
    assert(memory != NULL);
    ++allocations;
    return memory;
}

void ufree(void *memory) {
    assert(memory != NULL && allocations != 0);
    --allocations;
    free(memory);
}

void ulock_lock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 1) == 0);
}

void ulock_unlock(struct ulock *lock) {
    assert(atomic_exchange(&lock->word, 0) == 1);
}

int aether_log_stream(enum aether_log_level level, const char *message,
                      size_t length) {
    assert(atomic_load(&log_lock.word) == 1);
    assert(length != 0 && length <= AETHER_LOG_LIMIT);
    if (++calls == fail_call)
        return AETHER_INVALID;
    captured = realloc(captured, captured_size + length + 1U);
    assert(captured != NULL);
    memcpy(captured + captured_size, message, length);
    captured_size += length;
    captured[captured_size] = 0;
    last_level = level;
    return AETHER_OK;
}

static void reset(void) {
    free(captured);
    captured = NULL;
    captured_size = calls = fail_call = 0;
    assert(allocations == 0);
}

static NV_STATUS xid(nv_state_t *nv, NvU32 number, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NV_STATUS result = nv_log_error(nv, number, format, arguments);
    va_end(arguments);
    return result;
}

int main(void) {
    os_dbg_set_level(0);
    assert(nv_printf(NV_DBG_INFO, "NVRM: count=%zu ", (size_t)12) == 15);
    assert(nv_printf(NV_DBG_WARNINGS, "%d\n", -7) == 3);
    assert(strcmp(captured, "NVRM: count=12 -7\n") == 0);
    assert(last_level == AETHER_LOG_WARN);
    os_dbg_set_level(0x30);
    size_t before = captured_size;
    assert(nv_printf(NV_DBG_USERERRORS, "filtered") == 0);
    assert(captured_size == before);
    os_dbg_set_level(0);
    reset();

    size_t length = 17U * AETHER_LOG_LIMIT + 29U;
    char *text = malloc(length + 1U);
    assert(text != NULL);
    memset(text, 'x', length);
    text[length] = 0;
    assert(nv_printf(NV_DBG_ERRORS, "%s", text) == (int)length);
    assert(calls == 18 && captured_size == length);
    assert(memcmp(captured, text, length) == 0);
    assert(last_level == AETHER_LOG_ERROR);
    reset();
    out_string(text);
    assert(captured_size == length && memcmp(captured, text, length) == 0);
    reset();
    fail_call = 3;
    assert(nv_printf(NV_DBG_ERRORS, "%s", text) == -1);
    assert(calls == 3 && captured_size == 2U * AETHER_LOG_LIMIT);
    assert(allocations == 0);
    free(text);
    reset();

    nv_state_t nv = {
        .pci_info = {
            .domain = 0x1234abcd, .bus = 0x12, .slot = 0x1f, .function = 7}};
    const char *expected = "nvidia 1234abcd:12:1f.7: 0x12/failed\n";
    assert(nv_dev_printf(&nv, NV_LOG_LEVEL_ALERT, "%#x/%s\n", 0x12U,
                         "failed") == (int)strlen(expected));
    assert(strcmp(captured, expected) == 0 && last_level == AETHER_LOG_ERROR);
    assert(nv_dev_printf(NULL, NV_LOG_LEVEL_ERROR, "ignored") == 0);
    reset();
    assert(xid(&nv, 79, "GPU %s\n", "lost") == NV_OK);
    assert(strcmp(captured,
                  "NVRM: Xid (PCI:1234abcd:12:1f.7): 79, GPU lost\n") == 0);
    reset();
    nvkms_log(NVKMS_LOG_LEVEL_WARN, "GPU-0", "test");
    assert(strcmp(captured, "nvidia-modeset: GPU-0: test\n") == 0);
    assert(last_level == AETHER_LOG_WARN);
    reset();
    nvlink_print("test.c", 1, "main", NV_DBG_ERRORS, "GPU %u failed\n", 3U);
    assert(!strcmp(captured, "nvlink: GPU 3 failed\n"));
    assert(last_level == AETHER_LOG_ERROR);
    os_dbg_set_level(0x30);
    before = captured_size;
    nvlink_print("test.c", 2, "main", NV_DBG_INFO, "filtered");
    assert(captured_size == before);
    os_dbg_set_level(0);
    reset();

    fail_allocate = true;
    assert(nv_printf(NV_DBG_INFO, "allocation failure") == -1);
    assert(strstr(captured, "log allocation failed") != NULL);
    fail_allocate = false;
    reset();
    assert(nv_printf(NV_DBG_ERRORS, "%n", (int *)NULL) == -1);
    assert(strstr(captured, "invalid log format") != NULL);
    reset();
    char buffer[8];
    assert(os_snprintf(buffer, sizeof(buffer), "%zu/%s", (size_t)123,
                       "abcdef") == 10);
    assert(strcmp(buffer, "123/abc") == 0);
    assert(nvkms_snprintf(NULL, 0, "%llu", 123ULL) == 3);
    puts("NVIDIA RM/KMS logging passed");
    return 0;
}
