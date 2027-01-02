#include <aether/ring.h>
#include <aether/stream.h>
#include <aether/string.h>
#include <aether/tree.h>

bool aether_pty_put(struct aether_pty *pty, size_t mapped, unsigned char byte) {
    size_t capacity = (mapped - sizeof(*pty)) / (2 * sizeof(*pty->data));
    struct aether_pty_queue *q = &pty->output;
    bool crlf = byte == '\n' &&
                (pty->mode.output & (AETHER_PTY_OPOST | AETHER_PTY_ONLCR)) ==
                    (AETHER_PTY_OPOST | AETHER_PTY_ONLCR);
    if (q->head >= capacity || q->length > capacity ||
        capacity - q->length < (crlf ? 2U : 1U))
        return false;
    uint16_t *data = pty->data + capacity;
    if (crlf)
        data[(q->head + q->length++) % capacity] = '\r';
    data[(q->head + q->length++) % capacity] = byte;
    q->ready = q->length;
    return true;
}

static void arm(_Atomic uint32_t *changed, _Atomic uint32_t *closed,
                struct aether_futex_wait words[2]) {
    words[0] = (struct aether_futex_wait){.address = (uintptr_t)changed,
                                          .expected = aether_ring_arm(changed)};
    words[1] = (struct aether_futex_wait){.address = (uintptr_t)closed};
}

int64_t aether_pty_write(struct aether_pty *pty, size_t mapped,
                         const void *buffer, size_t length,
                         struct aether_futex_wait words[2]) {
    const unsigned char *bytes = buffer;
    ulock_lock(&pty->lock);
    bool closed = atomic_load(&pty->master_closed);
    size_t count = 0;
    if (!closed)
        while (count < length && aether_pty_put(pty, mapped, bytes[count]))
            ++count;
    if (!count && !closed)
        arm(&pty->changed, &pty->master_closed, words);
    ulock_unlock(&pty->lock);
    if (count) {
        aether_ring_notify(&pty->changed);
        return (int64_t)count;
    }
    return closed ? AETHER_CLOSED : AETHER_BUSY;
}

int64_t aether_pipe_transfer(struct aether_stream_state *state, size_t mapped,
                             void *buffer, size_t length, bool writing,
                             struct aether_futex_wait words[2]) {
    size_t capacity = mapped - sizeof(*state);
    _Atomic uint32_t *closed =
        writing ? &state->read_closed : &state->write_closed;
    ulock_lock(&state->lock);
    if (state->head >= capacity || state->used > capacity) {
        ulock_unlock(&state->lock);
        return AETHER_INVALID;
    }
    bool ended = atomic_load(closed);
    size_t available = writing ? capacity - state->used : state->used;
    if ((writing && ended) || !available ||
        (writing && length <= AETHER_RING_ATOMIC_SIZE && length > available)) {
        if (!ended)
            arm(&state->changed, closed, words);
        ulock_unlock(&state->lock);
        return ended ? (writing ? AETHER_CLOSED : 0) : AETHER_BUSY;
    }
    size_t at = writing ? (state->head + state->used) % capacity : state->head;
    size_t count = length < available ? length : available;
    size_t part = count < capacity - at ? count : capacity - at;
    uint8_t *tail = (uint8_t *)buffer + part;
    if (writing) {
        memcpy(state->bytes + at, buffer, part);
        memcpy(state->bytes, tail, count - part);
        state->used += count;
    } else {
        memcpy(buffer, state->bytes + at, part);
        memcpy(tail, state->bytes, count - part);
        state->head = (at + count) % capacity;
        state->used -= count;
    }
    ulock_unlock(&state->lock);
    aether_ring_notify(&state->changed);
    return (int64_t)count;
}

/* The caller serializes the shared position with its open-file lock. */
int64_t aether_tree_transfer(struct device_session *tree, uint64_t inode,
                             aether_handle_t data, uint64_t *position,
                             void **view, size_t *mapped, void *buffer,
                             size_t length, bool writing, bool append,
                             bool writable) {
    if (writing && !data) {
        int status = tree_write(tree, inode, position, buffer, length, append);
        return status ? status : (int64_t)length;
    }
    struct tree_info info;
    int status = tree_describe(tree, inode, &info);
    if (status)
        return status;
    uint64_t at = writing && append ? info.size : *position;
    if (!writing && at >= info.size)
        return 0;
    if (!writing && length > info.size - at)
        length = (size_t)(info.size - at);
    if (at > SIZE_MAX - AETHER_PAGE_SIZE ||
        length > SIZE_MAX - at - AETHER_PAGE_SIZE)
        return AETHER_LIMIT;
    size_t end = (size_t)at + length;
    if (writing && end > info.size) {
        status = tree_resize(tree, inode, end);
        if (status)
            return status;
        info.size = end;
    }
    if (*mapped < end) {
        if (info.size > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
            return AETHER_LIMIT;
        size_t size = ((size_t)info.size + AETHER_PAGE_SIZE - 1) &
                      ~(size_t)(AETHER_PAGE_SIZE - 1);
        int64_t address = aether_map_any(
            0, data, 0, size,
            AETHER_PROT_READ | (writable ? AETHER_PROT_WRITE : 0));
        if (address < 0)
            return address;
        if (*view)
            (void)aether_unmap(0, (uintptr_t)*view, *mapped);
        *view = (void *)(uintptr_t)address;
        *mapped = size;
    }
    if (writing) {
        memcpy((uint8_t *)*view + (size_t)at, buffer, length);
        status = tree_commit(tree, inode, at, length);
        if (status)
            return status;
    } else {
        memcpy(buffer, (const uint8_t *)*view + (size_t)at, length);
    }
    *position = end;
    return (int64_t)length;
}
