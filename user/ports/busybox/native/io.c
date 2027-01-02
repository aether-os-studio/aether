#include "command.h"
#include <aether/format.h>
#include <aether/ring.h>
#include <aether/stream.h>

const struct aether_bootstrap *boot;
struct aether_output output;
struct device_session tree;
static struct aether_output diagnostics;
static struct aether_stdio_startup startup;
static char *directory;
static const char *name;

static int vprint(struct aether_output *out, const char *format, va_list args) {
    va_list copy;
    va_copy(copy, args);
    int size = uvsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (size < 0)
        return AETHER_INVALID;
    char *text = umalloc((size_t)size + 1);
    if (!text)
        return AETHER_NO_MEMORY;
    uvsnprintf(text, (size_t)size + 1, format, args);
    int status = aether_output_write(out, text, (size_t)size);
    ufree(text);
    return status;
}

int print(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int status = vprint(&output, format, args);
    va_end(args);
    return status;
}

int notice(const char *text) {
    return aether_output_write(&diagnostics, text, strlen(text));
}

int error(const char *subject, int status) {
    char text[32];
    int n = usnprintf(text, sizeof(text), " (%d)\n", status);
    (void)aether_output_write(&diagnostics, name, strlen(name));
    (void)aether_output_write(&diagnostics, ": ", 2);
    (void)aether_output_write(&diagnostics, subject, strlen(subject));
    (void)aether_output_write(&diagnostics, text, (size_t)n);
    return status;
}

bool number(const char *text, uint64_t *value) { return udecimal(text, value); }

int append(struct bytes *out, const void *data, size_t length) {
    if (!length)
        return AETHER_OK;
    size_t need;
    if (__builtin_add_overflow(out->size, length, &need) || need == SIZE_MAX)
        return AETHER_LIMIT;
    if (need >= out->capacity) {
        size_t capacity =
            out->capacity > SIZE_MAX / 2 ? need + 1 : out->capacity * 2;
        if (capacity <= need)
            capacity = need + 1;
        char *next = urealloc(out->data, capacity);
        if (!next)
            return AETHER_NO_MEMORY;
        out->data = next;
        out->capacity = capacity;
    }
    memcpy(out->data + out->size, data, length);
    out->size = need;
    out->data[need] = 0;
    return AETHER_OK;
}

int root(void) {
    return tree.channel ? AETHER_OK
                        : tree_connect(&tree, boot->endpoint, "fs/root", 0);
}

char *absolute(const char *path) {
    if (!*path)
        return NULL;
    struct bytes result = {0};
    int status = AETHER_OK;
    if (*path != '/') {
        const char *cwd = directory ? directory : "/";
        status = append(&result, cwd, strlen(cwd));
        if (!status && result.data[result.size - 1] != '/')
            status = append(&result, "/", 1);
    }
    if (!status)
        status = append(&result, path, strlen(path));
    if (!status)
        return result.data;
    ufree(result.data);
    return NULL;
}

int input_open(struct input *in, const char *path) {
    *in = (struct input){0};
    if (!path || uequal(path, "-")) {
        in->binding = startup.input;
        switch (in->binding.kind) {
        case AETHER_OUTPUT_FILE:
        case AETHER_OUTPUT_PTY:
        case AETHER_OUTPUT_PIPE: {
            uint64_t minimum =
                in->binding.kind == AETHER_OUTPUT_PTY
                    ? sizeof(struct aether_pty) + 2 * sizeof(uint16_t)
                    : sizeof(struct aether_stream_state) +
                          (in->binding.kind == AETHER_OUTPUT_PIPE);
            if (in->binding.length < minimum || in->binding.length > SIZE_MAX)
                return AETHER_INVALID;
            int64_t address = aether_map_any(
                0, in->binding.state, 0, (size_t)in->binding.length,
                AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (address < 0)
                return (int)address;
            in->state = (void *)(uintptr_t)address;
            break;
        }
        default:
            break;
        }
        return AETHER_OK;
    }
    char *full = absolute(path);
    if (!full)
        return AETHER_NO_MEMORY;
    struct tree_info info;
    int status = root();
    if (!status)
        status = tree_lookup(&tree, full, true, &info);
    ufree(full);
    if (status)
        return status;
    if ((info.mode & TREE_KIND) != TREE_REGULAR)
        return AETHER_WRONG_TYPE;
    int64_t handle = tree_map(&tree, info.id, false);
    if (handle < 0)
        return (int)handle;
    in->binding =
        (struct aether_output_binding){.kind = AETHER_OUTPUT_FILE,
                                       .data = (aether_handle_t)handle,
                                       .inode = info.id};
    in->owned = true;
    return AETHER_OK;
}

void input_close(struct input *in) {
    if (in->view)
        (void)aether_unmap(0, (uintptr_t)in->view, in->mapped);
    if (in->state)
        (void)aether_unmap(0, (uintptr_t)in->state, (size_t)in->binding.length);
    if (in->owned)
        (void)aether_destroy_handle(in->binding.data);
    if (in->console.channel)
        device_disconnect(&in->console);
}

static int console_open(struct input *in) {
    if (!in->lane) {
        int status = device_connect(&in->console, boot->endpoint, "tty/0",
                                    TTY_PROTOCOL, TTY_INPUT, 0);
        if (!status)
            status = device_attach(&in->console, TTY_INPUT, DEVICE_FROM_DRIVER,
                                   AETHER_PAGE_SIZE, &in->lane);
        if (status)
            return status;
    }
    return AETHER_OK;
}

int input_hidden(struct input *in, uint32_t *saved) {
    if (in->binding.kind == AETHER_OUTPUT_PTY) {
        struct aether_pty *pty = in->state;
        ulock_lock(&pty->lock);
        *saved = pty->mode.local;
        pty->mode.local &= ~AETHER_PTY_ECHO;
        ulock_unlock(&pty->lock);
        return AETHER_OK;
    }
    if (in->binding.kind != AETHER_OUTPUT_CONSOLE)
        return AETHER_DENIED;
    int status = console_open(in);
    struct device_rpc rpc = {.method = TTY_FOCUS, .arg = {TTY_FOCUS_HIDDEN}};
    if (!status)
        status = device_control(&in->console, &rpc);
    if (!status)
        in->mode = (uint32_t)rpc.arg[0];
    return status;
}

void input_visible(struct input *in, uint32_t saved) {
    if (in->binding.kind == AETHER_OUTPUT_PTY) {
        struct aether_pty *pty = in->state;
        ulock_lock(&pty->lock);
        pty->mode.local =
            (pty->mode.local & ~AETHER_PTY_ECHO) | (saved & AETHER_PTY_ECHO);
        ulock_unlock(&pty->lock);
    }
}

bool input_on_console(void) {
    return startup.input.kind == AETHER_OUTPUT_CONSOLE;
}

static int64_t console_read(struct input *in, void *data, size_t size) {
    int status = console_open(in);
    if (status)
        return status;
    void *span;
    size_t count;
    status = device_span(in->lane, &span, &count);
    if (status == AETHER_BUSY) {
        struct device_rpc rpc = {.method = TTY_FOCUS};
        status = device_control(&in->console, &rpc);
        in->mode = (uint32_t)rpc.arg[0];
        while (!status &&
               (status = device_span(in->lane, &span, &count)) == AETHER_BUSY)
            status = device_wait(in->lane, AETHER_WAIT_FOREVER);
    }
    if (status)
        return status;
    if (count > size)
        count = size;
    memcpy(data, span, count);
    unsigned char last = ((unsigned char *)data)[count - 1];
    status = device_advance(in->lane, count);
    if (status)
        return status;
    if (last == 3 && (in->mode & TTY_SIGNALS))
        return AETHER_INTERRUPTED;
    return (int64_t)(count - (last == 4 && (in->mode & TTY_CANONICAL)));
}

static int transfer_handle(aether_handle_t *handle, aether_handle_t target,
                           uint32_t rights) {
    if (!*handle)
        return AETHER_OK;
    int64_t copy = aether_duplicate_handle(*handle, target, rights);
    if (copy < 0)
        return (int)copy;
    *handle = (aether_handle_t)copy;
    return AETHER_OK;
}

int64_t inherit_stdio(aether_handle_t handles, void *context) {
    const char *cwd = context ? context : (directory ? directory : "/");
    struct aether_stdio_startup io = startup;
    const uint32_t basic = AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER;
    const uint32_t read = basic | AETHER_RIGHT_READ | AETHER_RIGHT_MAP;
    struct aether_output_binding *stream[] = {&io.input, &io.output.streams[0],
                                              &io.output.streams[1]};
    for (size_t i = 0; i < sizeof(stream) / sizeof(*stream); ++i) {
        int status = transfer_handle(&stream[i]->state, handles,
                                     read | AETHER_RIGHT_WRITE);
        if (!status)
            status = transfer_handle(&io.guards[i], handles, basic);
        if (!status)
            status = transfer_handle(&stream[i]->data, handles,
                                     read | (i ? AETHER_RIGHT_WRITE : 0U));
        if (status)
            return status;
    }
    io.version = AETHER_STDIO_STARTUP;
    io.output.version = AETHER_OUTPUT_STARTUP;
    io.extension = 0;
    io.path_offset = sizeof(io);
    io.path_length = strlen(cwd) + 1;
    if (io.path_length > SIZE_MAX - sizeof(io))
        return AETHER_LIMIT;
    int64_t memory = aether_memory_create(sizeof(io) + io.path_length,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return memory;
    aether_handle_t handle = (aether_handle_t)memory;
    int status = aether_memory_write(handle, 0, &io, sizeof(io));
    if (!status)
        status = aether_memory_write(handle, sizeof(io), cwd, io.path_length);
    int64_t child =
        status ? status
               : aether_duplicate_handle(handle, handles, AETHER_RIGHT_READ);
    (void)aether_destroy_handle(handle);
    return child;
}

static int64_t pty_read(struct aether_pty *pty, size_t mapped,
                        unsigned char *data, size_t size,
                        struct aether_futex_wait words[2]) {
    size_t capacity = (mapped - sizeof(*pty)) / (2 * sizeof(uint16_t));
    ulock_lock(&pty->lock);
    struct aether_pty_queue *queue = &pty->input;
    int64_t status = AETHER_BUSY;
    if (queue->head >= capacity || queue->length > capacity ||
        queue->ready > queue->length)
        status = AETHER_INVALID;
    else if (atomic_exchange(&pty->events.interrupt, 0))
        status = AETHER_INTERRUPTED;
    else if (queue->ready) {
        size_t count = 0;
        while (queue->ready && count < size) {
            uint16_t byte = pty->data[queue->head];
            queue->head = (queue->head + 1) % capacity;
            --queue->length;
            --queue->ready;
            if (byte == AETHER_PTY_EOF)
                break;
            data[count++] = (unsigned char)byte;
        }
        status = (int64_t)count;
    } else if (atomic_load(&pty->master_closed))
        status = 0;
    else {
        words[0] = (struct aether_futex_wait){
            (uintptr_t)&pty->changed, aether_ring_arm(&pty->changed), 0};
        words[1] = (struct aether_futex_wait){
            .address = (uintptr_t)&pty->master_closed};
    }
    ulock_unlock(&pty->lock);
    if (status >= 0)
        aether_ring_notify(&pty->changed);
    return status;
}

int64_t input_read(struct input *in, void *data, size_t size) {
    if (!size)
        return 0;
    switch (in->binding.kind) {
    case AETHER_OUTPUT_CLOSED:
    case AETHER_OUTPUT_DISCARD:
        return 0;
    case AETHER_OUTPUT_CONSOLE:
        return console_read(in, data, size);
    case AETHER_OUTPUT_FILE: {
        int status = root();
        if (status)
            return status;
        struct aether_stream_state *state = in->state;
        if (state)
            ulock_lock(&state->lock);
        int64_t count = aether_tree_transfer(
            &tree, in->binding.inode, in->binding.data,
            state ? &state->offset : &in->offset, &in->view, &in->mapped, data,
            size, false, false, false);
        if (state)
            ulock_unlock(&state->lock);
        return count;
    }
    case AETHER_OUTPUT_PIPE:
    case AETHER_OUTPUT_PTY:
        for (;;) {
            struct aether_futex_wait words[2];
            size_t length = (size_t)in->binding.length;
            int64_t n = in->binding.kind == AETHER_OUTPUT_PIPE
                            ? aether_pipe_transfer(in->state, length, data,
                                                   size, false, words)
                            : pty_read(in->state, length, data, size, words);
            if (n != AETHER_BUSY ||
                (in->binding.flags & AETHER_OUTPUT_NONBLOCK))
                return n;
            int status = aether_futex_wait_many(words, 2, AETHER_WAIT_FOREVER);
            if (status && status != AETHER_BUSY)
                return status;
        }
    default:
        return AETHER_INVALID;
    }
}

int64_t next_line(struct reader *r, struct bytes *line) {
    line->size = 0;
    if (!r->buffer) {
        r->size = AETHER_PAGE_SIZE;
        r->buffer = umalloc(r->size);
        if (!r->buffer)
            return AETHER_NO_MEMORY;
    }
    for (;;) {
        if (r->at == r->end) {
            int64_t n = input_read(&r->input, r->buffer, r->size);
            if (n <= 0)
                return n < 0 ? n : (int64_t)line->size;
            r->at = 0;
            r->end = (size_t)n;
        }
        size_t start = r->at;
        while (r->at < r->end && r->buffer[r->at++] != '\n')
            ;
        int status = append(line, r->buffer + start, r->at - start);
        if (status)
            return status;
        if (r->buffer[r->at - 1] == '\n')
            return (int64_t)line->size;
    }
}

void reader_close(struct reader *r) {
    input_close(&r->input);
    ufree(r->buffer);
}

int aether_main(const struct aether_bootstrap *initial) {
    boot = initial;
    const char *const *argv = (const void *)(uintptr_t)boot->argv;
    name = boot->argument_count ? argv[0] : "command";
    if (!boot->argument_count || boot->argument_count > INT32_MAX)
        return 1;
    startup.input.kind = AETHER_OUTPUT_CONSOLE;
    startup.output.streams[0].kind = AETHER_OUTPUT_CONSOLE;
    startup.output.streams[1].kind = AETHER_OUTPUT_CONSOLE;
    if (boot->startup) {
        struct aether_stdio_startup io;
        if (!aether_memory_read(boot->startup, 0, &io, sizeof(io)) &&
            io.output.version == AETHER_OUTPUT_STARTUP &&
            io.version == AETHER_STDIO_STARTUP) {
            startup = io;
            if (!io.path_length || io.path_offset < sizeof(io) ||
                io.path_length > SIZE_MAX - io.path_offset)
                return 1;
            directory = umalloc(io.path_length);
            if (!directory)
                return 1;
            if (aether_memory_read(boot->startup, io.path_offset, directory,
                                   io.path_length) ||
                directory[0] != '/' ||
                strnlen(directory, io.path_length) != io.path_length - 1) {
                ufree(directory);
                return 1;
            }
        }
    }
    int status = aether_output_open(&diagnostics, boot, AETHER_OUTPUT_ERROR);
    if (!status) {
        status = aether_output_open(&output, boot, AETHER_OUTPUT_NORMAL);
        if (!status)
            status = command((int)boot->argument_count, argv);
    }
    aether_output_close(&output);
    aether_output_close(&diagnostics);
    if (tree.channel)
        device_disconnect(&tree);
    ufree(directory);
    return status != 0;
}
