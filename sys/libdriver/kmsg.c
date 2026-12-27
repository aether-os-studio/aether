#include <aether/kmsg.h>
#include <aether/syscall.h>

static bool field(char **cursor, const char *end, uint64_t *out) {
    char *p = *cursor;
    uint64_t value = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        uint64_t digit = (uint64_t)(*p++ - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    if (p == *cursor || p == end || *p != ',')
        return false;
    *out = value;
    *cursor = p + 1;
    return true;
}

int aether_kmsg_next(uint64_t *sequence, struct aether_kmsg *message) {
    int64_t size = aether_get_kernel_info(
        AETHER_INFO_KMSG, *sequence, message->record, sizeof(message->record));
    if (size <= 0)
        return size ? (int)size : AETHER_BUSY;
    char *p = message->record;
    char *end = p + size;
    uint64_t id, timestamp;
    if (!field(&p, end, &message->priority) || !field(&p, end, &id) ||
        !field(&p, end, &timestamp) || !id || id < *sequence || end - p < 3 ||
        (p[0] != 'c' && p[0] != '-') || p[1] != ';' || end[-1] != '\n')
        return AETHER_INVALID;
    message->continuation = *p == 'c';
    message->text = p + 2;
    message->length = (size_t)(end - message->text) - message->continuation;
    *sequence = id + 1;
    return AETHER_OK;
}
