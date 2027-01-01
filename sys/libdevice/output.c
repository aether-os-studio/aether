#include <aether/boot.h>
#include <aether/output.h>
#include <aether/ring.h>
#include <aether/stream.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tree.h>

int aether_output_open(struct aether_output *out,
                       const struct aether_bootstrap *boot,
                       enum aether_output_stream stream) {
    if (stream != AETHER_OUTPUT_NORMAL && stream != AETHER_OUTPUT_ERROR)
        return AETHER_INVALID;
    *out = (struct aether_output){.boot = boot,
                                  .error = stream == AETHER_OUTPUT_ERROR};
    uint64_t version = 0;
    if (!boot->startup ||
        aether_memory_read(boot->startup, 0, &version, sizeof(version)) ||
        version != AETHER_OUTPUT_STARTUP) {
        out->kernel_log = true;
        return AETHER_OK;
    }
    int status =
        aether_memory_read(boot->startup,
                           offsetof(struct aether_output_startup, streams) +
                               (size_t)stream * sizeof(out->binding),
                           &out->binding, sizeof(out->binding));
    if (status)
        return status;
    const struct aether_output_binding *binding = &out->binding;
    size_t minimum;
    switch (binding->kind) {
    case AETHER_OUTPUT_PTY:
        minimum = sizeof(struct aether_pty) + 2 * sizeof(uint16_t) * 2;
        break;
    case AETHER_OUTPUT_PIPE:
        minimum = sizeof(struct aether_stream_state) + AETHER_RING_ATOMIC_SIZE;
        break;
    case AETHER_OUTPUT_FILE:
        minimum = sizeof(struct aether_stream_state);
        if (!binding->data)
            return AETHER_INVALID;
        break;
    case AETHER_OUTPUT_CLOSED:
    case AETHER_OUTPUT_CONSOLE:
    case AETHER_OUTPUT_DISCARD:
        return AETHER_OK;
    default:
        return AETHER_INVALID;
    }
    if (binding->length < minimum || binding->length > SIZE_MAX)
        return AETHER_INVALID;
    int64_t address =
        aether_map_any(0, binding->state, 0, (size_t)binding->length,
                       AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0)
        return (int)address;
    out->state = (void *)(uintptr_t)address;
    return AETHER_OK;
}

void aether_output_close(struct aether_output *out) {
    if (out->state)
        (void)aether_unmap(0, (uintptr_t)out->state,
                           (size_t)out->binding.length);
    if (out->view)
        (void)aether_unmap(0, (uintptr_t)out->view, out->mapped);
    if (out->session.channel)
        device_disconnect(&out->session);
    *out = (struct aether_output){0};
}

static int64_t console_write(struct aether_output *out, const uint8_t *bytes,
                             size_t length) {
    if (!out->session.channel) {
        int status = device_connect(&out->session, out->boot->endpoint, "tty/0",
                                    TTY_PROTOCOL, TTY_OUTPUT, 0);
        if (status)
            return status;
        status = device_attach(&out->session, TTY_OUTPUT, DEVICE_TO_DRIVER,
                               AETHER_PAGE_SIZE, &out->lane);
        if (status) {
            device_disconnect(&out->session);
            return status;
        }
    }
    void *span;
    size_t available;
    int status = device_span(out->lane, &span, &available);
    if (status && status != AETHER_BUSY)
        return status;
    size_t count = 0;
    if (!status) {
        count = length < available ? length : available;
        memcpy(span, bytes, count);
        status = device_advance(out->lane, count);
        if (status)
            return status;
    }
    do {
        status = device_control(&out->session,
                                &(struct device_rpc){.method = TTY_FLUSH});
        if (status == AETHER_BUSY)
            (void)aether_yield();
    } while (status == AETHER_BUSY);
    return status ? status : (int64_t)count;
}

static int64_t file_write(struct aether_output *out, const void *bytes,
                          size_t length) {
    if (!out->session.channel) {
        int status = tree_connect(&out->session, out->boot->endpoint, "fs/root",
                                  TREE_MUTATE);
        if (status)
            return status;
    }
    struct aether_stream_state *state = out->state;
    ulock_lock(&state->lock);
    int64_t count = aether_tree_transfer(
        &out->session, out->binding.inode, out->binding.data, &state->offset,
        &out->view, &out->mapped, (void *)bytes, length, true,
        (out->binding.flags & AETHER_OUTPUT_APPEND) != 0, true);
    ulock_unlock(&state->lock);
    return count;
}

static int64_t shared_write(struct aether_output *out, const void *bytes,
                            size_t length) {
    for (;;) {
        struct aether_futex_wait words[2];
        size_t mapped = (size_t)out->binding.length;
        int64_t count =
            out->binding.kind == AETHER_OUTPUT_PTY
                ? aether_pty_write(out->state, mapped, bytes, length, words)
                : aether_pipe_transfer(out->state, mapped, (void *)bytes,
                                       length, true, words);
        if (count != AETHER_BUSY ||
            (out->binding.flags & AETHER_OUTPUT_NONBLOCK))
            return count;
        int status = aether_futex_wait_many(words, 2, AETHER_WAIT_FOREVER);
        if (status && status != AETHER_BUSY)
            return status;
    }
}

int aether_output_write(struct aether_output *out, const void *buffer,
                        size_t length) {
    const uint8_t *bytes = buffer;
    while (length) {
        int64_t count;
        if (out->kernel_log) {
            size_t chunk =
                length < AETHER_LOG_LIMIT ? length : AETHER_LOG_LIMIT;
            int status = aether_log_stream(out->error ? AETHER_LOG_ERROR
                                                      : AETHER_LOG_INFO,
                                           (const char *)bytes, chunk);
            count = status ? status : (int64_t)chunk;
        } else {
            switch (out->binding.kind) {
            case AETHER_OUTPUT_DISCARD:
                return AETHER_OK;
            case AETHER_OUTPUT_CONSOLE:
                count = console_write(out, bytes, length);
                break;
            case AETHER_OUTPUT_FILE:
                count = file_write(out, bytes, length);
                break;
            case AETHER_OUTPUT_PIPE:
            case AETHER_OUTPUT_PTY:
                count = shared_write(out, bytes, length);
                break;
            default:
                return AETHER_BAD_HANDLE;
            }
        }
        if (count < 0)
            return (int)count;
        bytes += (size_t)count;
        length -= (size_t)count;
    }
    return AETHER_OK;
}
