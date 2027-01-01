#include "aether-c.h"
#include "network.h"

#include <aether/format.h>
#include <aether/lock.h>
#include <aether/output.h>
#include <aether/ring.h>
#include <aether/syscall.h>
#include <aether/stream.h>
#include <aether/tree.h>
#include <aether/tty.h>
#include <aether/umalloc.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum stream_kind {
    FILE_TREE,
    FILE_INPUT,
    FILE_OUTPUT,
    FILE_ERROR,
    FILE_PIPE,
    FILE_SOCKET,
    FILE_DISCARD
};

struct _IO_FILE {
    struct ulock lock;
    struct ulock sequence;
    struct device_session tree;
    struct aether_output output;
    struct aether_output_binding binding;
    struct aether_stream_state *shared;
    aether_handle_t guard;
    aether_handle_t memory;
    uint64_t inode, position;
    uint64_t socket;
    void *view;
    size_t mapped;
    enum stream_kind kind;
    bool readable, writable, append, eof, error, closed;
    bool output_open, nonblocking;
    int pushed;
    int index;
    uint32_t references;
    FILE *next;
};

static FILE input_stream = {
    .references = 1, .kind = FILE_INPUT, .readable = true, .pushed = EOF};
static FILE output_stream = {
    .references = 1, .kind = FILE_OUTPUT, .writable = true, .pushed = EOF};
static FILE error_stream = {
    .references = 1, .kind = FILE_ERROR, .writable = true, .pushed = EOF};
FILE *const stdin = &input_stream;
FILE *const stdout = &output_stream;
FILE *const stderr = &error_stream;
static struct ulock index_lock = ULOCK_INITIALIZER;
static FILE *indexed_files;

static bool indexed(const FILE *file) {
    return file != stdin && file != stdout && file != stderr;
}

static int connect_tree(struct device_session *tree, bool mutate) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot)
        return AETHER_INVALID;
    return tree_connect(tree, boot->endpoint, "fs/root",
                        mutate ? TREE_MUTATE : 0);
}

char *aether_c_absolute_path(const char *path) {
    if (path[0] == '\0') {
        errno = ENOENT;
        return NULL;
    }
    const char *cwd = getenv("PWD");
    if (path[0] == '/' || !cwd || cwd[0] != '/') {
        size_t length = strlen(path) + 1;
        char *copy = malloc(length);
        return copy ? memcpy(copy, path, length) : NULL;
    }
    size_t prefix = strlen(cwd);
    size_t length = strlen(path) + 1;
    if (prefix > SIZE_MAX - length - 1) {
        errno = EOVERFLOW;
        return NULL;
    }
    char *result = malloc(prefix + length + 1);
    if (result) {
        memcpy(result, cwd, prefix);
        result[prefix] = '/';
        memcpy(result + prefix + 1, path, length);
    }
    return result;
}

static void copy_file_info(struct aether_c_file_info *info,
                           const struct tree_info *entry) {
    *info = (struct aether_c_file_info){entry->id, entry->size, entry->modified,
                                        entry->mode};
}

int aether_c_describe_path(const char *path, int follow,
                           struct aether_c_file_info *info) {
    char *absolute = aether_c_absolute_path(path);
    if (!absolute)
        return -1;
    struct device_session tree = {0};
    struct tree_info entry;
    int status = connect_tree(&tree, false);
    if (status == AETHER_OK) {
        status = tree_lookup(&tree, absolute, follow != 0, &entry);
        device_disconnect(&tree);
    }
    free(absolute);
    if (status != AETHER_OK)
        return aether_c_error(status);
    copy_file_info(info, &entry);
    return 0;
}

int aether_c_stat(const char *path, struct aether_c_file_info *info) {
    return aether_c_describe_path(path, 1, info);
}

struct aether_c_directory {
    struct device_session tree;
    uint64_t inode, cursor;
    char *name;
};

struct aether_c_directory *aether_c_directory_open(const char *path) {
    char *absolute = aether_c_absolute_path(path);
    if (!absolute)
        return NULL;
    struct aether_c_directory *directory = calloc(1, sizeof(*directory));
    if (!directory) {
        free(absolute);
        return NULL;
    }
    struct tree_info info;
    int status = connect_tree(&directory->tree, false);
    if (!status) {
        status = tree_lookup(&directory->tree, absolute, true, &info);
        if (status == AETHER_OK && (info.mode & TREE_KIND) != TREE_DIRECTORY)
            status = AETHER_WRONG_TYPE;
        if (status)
            device_disconnect(&directory->tree);
    }
    free(absolute);
    if (status == AETHER_OK) {
        directory->inode = info.id;
        return directory;
    }
    free(directory);
    aether_c_error(status);
    return NULL;
}

const char *aether_c_directory_read(struct aether_c_directory *directory) {
    ufree(directory->name);
    directory->name = NULL;
    struct tree_info info;
    int status = tree_child(&directory->tree, directory->inode,
                            &directory->cursor, &directory->name, &info);
    if (status != AETHER_OK && status != AETHER_NOT_FOUND)
        aether_c_error(status);
    return directory->name;
}

void aether_c_directory_close(struct aether_c_directory *directory) {
    ufree(directory->name);
    device_disconnect(&directory->tree);
    free(directory);
}

static void close_tree(FILE *file) {
    if (file->view)
        aether_unmap(0, (uintptr_t)file->view, file->mapped);
    if (file->memory)
        aether_destroy_handle(file->memory);
    if (file->tree.channel)
        device_disconnect(&file->tree);
}

static FILE *open_tree(const char *path, int flags, unsigned mode) {
    bool exclusive = (flags & (AETHER_FILE_CREATE | AETHER_FILE_EXCLUSIVE)) ==
                     (AETHER_FILE_CREATE | AETHER_FILE_EXCLUSIVE);
    bool follow = (flags & AETHER_FILE_NOFOLLOW) == 0;
    char *absolute = aether_c_absolute_path(path);
    if (!absolute)
        return NULL;
    FILE *file = calloc(1, sizeof(*file));
    if (!file) {
        free(absolute);
        return NULL;
    }
    int access = flags & (AETHER_FILE_WRITE_ONLY | AETHER_FILE_READ_WRITE);
    file->readable = access != AETHER_FILE_WRITE_ONLY;
    file->writable = access != AETHER_FILE_READ_ONLY;
    file->append = (flags & AETHER_FILE_APPEND) != 0;
    file->pushed = EOF;
    file->index = -1;
    file->references = 1;

    if (!strcmp(absolute, "/dev/null")) {
        free(absolute);
        file->kind = FILE_DISCARD;
        return file;
    }

    struct tree_info info;
    int status = connect_tree(&file->tree,
                              file->writable || (flags & AETHER_FILE_CREATE));
    if (status == AETHER_OK) {
        if (!exclusive)
            status = tree_lookup(&file->tree, absolute, follow, &info);
        if (exclusive ||
            (status == AETHER_NOT_FOUND && (flags & AETHER_FILE_CREATE))) {
            status = tree_create(&file->tree, absolute,
                                 TREE_REGULAR | (mode & 0777), &info);
            if (status == AETHER_EXISTS && !exclusive)
                status = tree_lookup(&file->tree, absolute, follow, &info);
        }
    }
    free(absolute);
    if (status == AETHER_OK && !follow && (info.mode & TREE_KIND) == TREE_LINK)
        status = AETHER_CYCLE;
    if (status == AETHER_OK && (info.mode & TREE_KIND) != TREE_REGULAR)
        status = AETHER_WRONG_TYPE;
    if (status == AETHER_OK) {
        int64_t memory = tree_map(&file->tree, info.id, file->writable);
        if (memory < 0)
            status = (int)memory;
        else {
            file->memory = (aether_handle_t)memory;
            file->inode = info.id;
            if (flags & AETHER_FILE_TRUNCATE)
                status = tree_resize(&file->tree, info.id, 0);
        }
    }
    if (status == AETHER_OK)
        return file;
    close_tree(file);
    free(file);
    aether_c_error(status);
    return NULL;
}

FILE *fopen(const char *restrict path, const char *restrict mode) {
    int flags;
    switch (*mode) {
    case 'r':
        flags = AETHER_FILE_READ_ONLY;
        break;
    case 'w':
        flags =
            AETHER_FILE_WRITE_ONLY | AETHER_FILE_CREATE | AETHER_FILE_TRUNCATE;
        break;
    case 'a':
        flags =
            AETHER_FILE_WRITE_ONLY | AETHER_FILE_CREATE | AETHER_FILE_APPEND;
        break;
    default:
        errno = EINVAL;
        return NULL;
    }
    if (strchr(mode, '+'))
        flags = (flags & ~AETHER_FILE_WRITE_ONLY) | AETHER_FILE_READ_WRITE;
    if (*mode == 'w' && strchr(mode, 'x'))
        flags |= AETHER_FILE_EXCLUSIVE;
    return open_tree(path, flags, 0666);
}

static void release_file(FILE *file) {
    if (__atomic_sub_fetch(&file->references, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    if (file->shared)
        aether_unmap(0, (uintptr_t)file->shared, file->binding.length);
    if (file->binding.state)
        aether_destroy_handle(file->binding.state);
    if (file->binding.data)
        aether_destroy_handle(file->binding.data);
    if (indexed(file))
        free(file);
}

static void unregister_file(FILE *file) {
    if (!indexed(file)) {
        file->index = -1;
        return;
    }
    FILE **link = &indexed_files;
    while (*link && *link != file)
        link = &(*link)->next;
    if (*link) {
        *link = file->next;
        file->index = -1;
    }
}

static void mark_closed(FILE *file) {
    if (file->closed)
        return;
    file->closed = true;
    if (file->guard) {
        aether_destroy_handle(file->guard);
        file->guard = 0;
    }
    if (file->kind == FILE_PIPE && file->shared)
        aether_ring_notify(&file->shared->changed);
}

static int close_file(FILE *file) {
    ulock_lock(&file->lock);
    mark_closed(file);
    if (file->socket) {
        struct aether_net_control request = {.operation = AETHER_NET_CLOSE,
                                             .socket = file->socket};
        aether_network_request(&request, NULL, 0, false);
        file->socket = 0;
        aether_network_notify();
    }
    if (file->output_open)
        aether_output_close(&file->output);
    close_tree(file);
    ulock_unlock(&file->lock);
    release_file(file);
    return 0;
}

int fclose(FILE *file) {
    ulock_lock(&index_lock);
    unregister_file(file);
    ulock_unlock(&index_lock);
    return close_file(file);
}

static FILE *std_file(int index) {
    switch (index) {
    case 0:
        return stdin;
    case 1:
        return stdout;
    case 2:
        return stderr;
    default:
        return NULL;
    }
}

static FILE *lookup_file(int index) {
    FILE *file = std_file(index);
    if (file)
        return file->index < 0 ? NULL : file;
    for (file = indexed_files; file && file->index < index; file = file->next) {
    }
    return file && file->index == index ? file : NULL;
}

static FILE *acquire_file(int index) {
    ulock_lock(&index_lock);
    FILE *file = lookup_file(index);
    if (file)
        __atomic_add_fetch(&file->references, 1, __ATOMIC_RELAXED);
    ulock_unlock(&index_lock);
    if (!file)
        errno = EBADF;
    return file;
}

int aether_c_index(FILE *file) {
    if (!indexed(file))
        return file == stdin ? 0 : file == stdout ? 1 : 2;
    ulock_lock(&index_lock);
    if (file->index < 0) {
        int index = 3;
        FILE **link = &indexed_files;
        while (*link && (*link)->index == index && index < INT_MAX) {
            link = &(*link)->next;
            ++index;
        }
        if (*link && (*link)->index == index) {
            errno = EMFILE;
        } else {
            file->index = index;
            file->next = *link;
            *link = file;
        }
    }
    int index = file->index;
    ulock_unlock(&index_lock);
    return index;
}

int aether_c_open(const char *path, int flags, unsigned mode) {
    FILE *file = open_tree(path, flags, mode);
    if (!file)
        return -1;
    int index = aether_c_index(file);
    if (index < 0)
        close_file(file);
    return index;
}

FILE *aether_c_stream(int index) {
    ulock_lock(&index_lock);
    FILE *file = lookup_file(index);
    ulock_unlock(&index_lock);
    if (!file)
        errno = EBADF;
    return file;
}

int aether_c_close(int index) {
    ulock_lock(&index_lock);
    FILE *file = lookup_file(index);
    if (file)
        unregister_file(file);
    ulock_unlock(&index_lock);
    return file ? close_file(file) : aether_c_error(AETHER_BAD_HANDLE);
}

int aether_c_network_request(struct aether_net_control *request, void *data,
                             size_t capacity, int output) {
    return aether_network_request(request, data, capacity, output != 0);
}

int aether_c_socket_adopt(uint64_t socket) {
    if (!socket)
        return aether_c_error(AETHER_BAD_HANDLE);
    FILE *file = calloc(1, sizeof(*file));
    if (!file) {
        struct aether_net_control request = {.operation = AETHER_NET_CLOSE,
                                             .socket = socket};
        aether_network_request(&request, NULL, 0, false);
        return aether_c_error(AETHER_NO_MEMORY);
    }
    *file = (FILE){.kind = FILE_SOCKET,
                   .socket = socket,
                   .readable = true,
                   .writable = true,
                   .pushed = EOF,
                   .index = -1,
                   .references = 1};
    int index = aether_c_index(file);
    if (index < 0)
        close_file(file);
    return index;
}

int aether_c_socket_create(uint16_t family, unsigned protocol) {
    struct aether_net_control request = {.operation = AETHER_NET_CREATE,
                                         .address.family = family,
                                         .value = protocol};
    int status = aether_network_request(&request, NULL, 0, false);
    return status ? aether_c_error(status)
                  : aether_c_socket_adopt(request.socket);
}

int aether_c_socket_request(int index, struct aether_net_control *request,
                            void *data, size_t capacity, int output) {
    FILE *file = acquire_file(index);
    if (!file)
        return AETHER_BAD_HANDLE;
    ulock_lock(&file->lock);
    int status = AETHER_BAD_HANDLE;
    if (!file->closed && file->kind == FILE_SOCKET) {
        request->socket = file->socket;
        status = aether_network_request(request, data, capacity, output != 0);
    }
    ulock_unlock(&file->lock);
    release_file(file);
    return status;
}

static int map_stream(FILE *file) {
    size_t minimum = sizeof(struct aether_stream_state);
    if (file->binding.kind == AETHER_OUTPUT_PIPE)
        minimum += AETHER_RING_ATOMIC_SIZE;
    if (file->binding.length < minimum)
        return AETHER_INVALID;
    int64_t address =
        aether_map_any(0, file->binding.state, 0, file->binding.length,
                       AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0)
        return (int)address;
    file->shared = (void *)(uintptr_t)address;
    return AETHER_OK;
}

int aether_c_init_stdio(const struct aether_bootstrap *boot) {
    struct aether_stdio_startup io = {0};
    if (!boot->startup ||
        aether_memory_read(boot->startup, 0, &io.output, sizeof(io.output)) ||
        io.output.version != AETHER_OUTPUT_STARTUP) {
        for (int i = 0; i < 3; ++i)
            std_file(i)->binding.kind = AETHER_OUTPUT_CONSOLE;
        return AETHER_OK;
    }
    struct aether_stdio_startup full;
    if (!aether_memory_read(boot->startup, 0, &full, sizeof(full)) &&
        full.version == AETHER_STDIO_STARTUP)
        io = full;
    else
        io.input.kind = AETHER_OUTPUT_CONSOLE;
    for (int i = 0; i < 3; ++i) {
        FILE *file = std_file(i);
        file->binding = i ? io.output.streams[i - 1] : io.input;
        file->guard = io.guards[i];
        file->append = (file->binding.flags & AETHER_OUTPUT_APPEND) != 0;
        file->nonblocking = (file->binding.flags & AETHER_OUTPUT_NONBLOCK) != 0;
        if (file->binding.kind == AETHER_OUTPUT_PIPE) {
            int status = map_stream(file);
            if (status)
                return status;
            file->kind = FILE_PIPE;
        } else if (file->binding.kind == AETHER_OUTPUT_DISCARD) {
            file->kind = FILE_DISCARD;
        } else if (file == stdin && file->binding.kind == AETHER_OUTPUT_FILE) {
            int status = map_stream(file);
            if (status)
                return status;
            file->inode = file->binding.inode;
            status = connect_tree(&file->tree, false);
            if (status)
                return status;
        }
    }
    return AETHER_OK;
}

#define STREAM_RIGHTS (AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER)
#define STATE_RIGHTS                                                           \
    (STREAM_RIGHTS | AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_WRITE)

static int copy_handle(aether_handle_t target, aether_handle_t *handle,
                       uint32_t rights) {
    if (!*handle)
        return AETHER_OK;
    int64_t copy = aether_duplicate_handle(*handle, target, rights);
    if (copy < 0)
        return (int)copy;
    *handle = (aether_handle_t)copy;
    return AETHER_OK;
}

static int bind_stream(FILE *file, int fd, aether_handle_t target,
                       struct aether_stdio_startup *io) {
    if (file->closed || !(fd ? file->writable : file->readable))
        return AETHER_BAD_HANDLE;
    if (file->kind == FILE_SOCKET)
        return AETHER_NOT_SUPPORTED;
    struct aether_output_binding *binding =
        fd ? &io->output.streams[fd - 1] : &io->input;
    if (file->kind == FILE_TREE && !file->binding.state) {
        size_t length = AETHER_PAGE_SIZE;
        int64_t state = aether_memory_create_shared(
            length, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (state < 0)
            return (int)state;
        file->binding = (struct aether_output_binding){
            .kind = AETHER_OUTPUT_FILE,
            .flags = file->append ? AETHER_OUTPUT_APPEND : 0,
            .state = (aether_handle_t)state,
            .length = length,
            .inode = file->inode};
    }
    *binding = file->binding;
    if (file->kind == FILE_TREE)
        binding->data = file->memory;
    if (file->kind == FILE_DISCARD)
        binding->kind = AETHER_OUTPUT_DISCARD;
    if (file->kind == FILE_PIPE)
        binding->flags = file->nonblocking ? AETHER_OUTPUT_NONBLOCK : 0;
    io->guards[fd] = file->guard;
    int status = copy_handle(target, &binding->state, STATE_RIGHTS);
    if (!status)
        status =
            copy_handle(target, &binding->data,
                        STREAM_RIGHTS | AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                            (fd ? AETHER_RIGHT_WRITE : 0));
    if (!status)
        status = copy_handle(target, &io->guards[fd], STREAM_RIGHTS);
    return status;
}

int64_t aether_c_inherit_stdio(aether_handle_t target, void *context) {
    const struct aether_c_stdio *launch = context;
    struct aether_stdio_startup io = {.output.version = AETHER_OUTPUT_STARTUP,
                                      .version = AETHER_STDIO_STARTUP,
                                      .path_offset = sizeof(io),
                                      .path_length =
                                          strlen(launch->directory) + 1};
    for (int fd = 0; fd < 3; ++fd) {
        FILE *file = acquire_file(launch->descriptors[fd]);
        if (!file) {
            if (std_file(launch->descriptors[fd]))
                continue;
            return AETHER_BAD_HANDLE;
        }
        ulock_lock(&file->lock);
        int status = bind_stream(file, fd, target, &io);
        ulock_unlock(&file->lock);
        release_file(file);
        if (status)
            return status;
    }
    if (io.path_length > SIZE_MAX - sizeof(io))
        return AETHER_LIMIT;
    int64_t memory = aether_memory_create(sizeof(io) + io.path_length,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return memory;
    int64_t result = aether_memory_write(memory, 0, &io, sizeof(io));
    if (!result)
        result = aether_memory_write(memory, sizeof(io), launch->directory,
                                     io.path_length);
    if (!result)
        result = aether_duplicate_handle(memory, target, AETHER_RIGHT_READ);
    aether_destroy_handle(memory);
    return result;
}

static int pipe_endpoint(FILE *file, bool reader, bool blocking,
                         aether_handle_t memory, size_t length) {
    *file = (FILE){.kind = FILE_PIPE,
                   .binding = {.kind = AETHER_OUTPUT_PIPE,
                               .state = memory,
                               .length = length},
                   .readable = reader,
                   .writable = !reader,
                   .nonblocking = !blocking,
                   .pushed = EOF,
                   .index = -1,
                   .references = 1};
    int status = map_stream(file);
    if (status)
        return status;
    int64_t guard =
        aether_futex_guard((uint32_t *)(reader ? &file->shared->read_closed
                                               : &file->shared->write_closed));
    if (guard < 0)
        return (int)guard;
    file->guard = (aether_handle_t)guard;
    return AETHER_OK;
}

int aether_c_pipe(int endpoints[2], int blocking) {
    FILE *reader = calloc(1, sizeof(*reader));
    FILE *writer = calloc(1, sizeof(*writer));
    size_t length = (sizeof(struct aether_stream_state) +
                     AETHER_RING_ATOMIC_SIZE + AETHER_PAGE_SIZE - 1) &
                    ~(AETHER_PAGE_SIZE - 1);
    int64_t memory = reader && writer
                         ? aether_memory_create_shared(
                               length, AETHER_PROT_READ | AETHER_PROT_WRITE)
                         : AETHER_NO_MEMORY;
    if (memory < 0) {
        free(reader);
        free(writer);
        return aether_c_error((int)memory);
    }
    int status = pipe_endpoint(reader, true, blocking, memory, length);
    aether_handle_t copy = (aether_handle_t)memory;
    if (!status)
        status = copy_handle(0, &copy, STATE_RIGHTS);
    if (status) {
        fclose(reader);
        free(writer);
        return aether_c_error(status);
    }
    status = pipe_endpoint(writer, false, blocking, copy, length);
    if (status) {
        fclose(writer);
        fclose(reader);
        return aether_c_error(status);
    }
    int read_index = aether_c_index(reader);
    int write_index = read_index >= 0 ? aether_c_index(writer) : -1;
    if (write_index < 0) {
        fclose(writer);
        fclose(reader);
        return -1;
    }
    endpoints[0] = read_index;
    endpoints[1] = write_index;
    return 0;
}

int aether_c_set_blocking(int index, int blocking) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int status = file->closed ? AETHER_BAD_HANDLE : AETHER_OK;
    if (!status && file->kind == FILE_PIPE &&
        file->nonblocking == (blocking != 0)) {
        file->nonblocking = !blocking;
        aether_ring_notify(&file->shared->changed);
    }
    ulock_unlock(&file->lock);
    release_file(file);
    return aether_c_error(status);
}

int aether_c_preclose(int index) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    mark_closed(file);
    if (file->socket)
        aether_network_notify();
    ulock_unlock(&file->lock);
    release_file(file);
    return 0;
}

static uint16_t file_watch(FILE *file, uint16_t events,
                           struct aether_futex_wait *wait) {
    if (!file)
        return AETHER_FILE_INVALID;
    ulock_lock(&file->lock);
    uint16_t ready = 0;
    if (file->closed) {
        ready = AETHER_FILE_HANGUP;
    } else if (file->socket) {
        struct aether_net_control request = {.operation = AETHER_NET_STATUS,
                                             .socket = file->socket};
        int status = aether_network_request(&request, NULL, 0, false);
        if (status || (request.flags & AETHER_NET_ERROR))
            ready |= AETHER_FILE_ERROR;
        if (request.flags & AETHER_NET_HANGUP)
            ready |= AETHER_FILE_HANGUP;
        if (request.flags & (AETHER_NET_READABLE | AETHER_NET_READ_HANGUP))
            ready |= events & AETHER_FILE_READABLE;
        if (request.flags & AETHER_NET_WRITABLE)
            ready |= events & AETHER_FILE_WRITABLE;
    } else if (file->kind == FILE_PIPE) {
        struct aether_stream_state *ring = file->shared;
        wait[0] = (struct aether_futex_wait){
            .address = (uintptr_t)&ring->changed,
            .expected = aether_ring_arm(&ring->changed)};
        /* Last-close notification may come from the kernel on process exit. */
        wait[1] = (struct aether_futex_wait){
            .address = (uintptr_t)(file->readable ? &ring->write_closed
                                                  : &ring->read_closed)};
        ulock_lock(&ring->lock);
        if (file->readable) {
            if (ring->used)
                ready |= events & AETHER_FILE_READABLE;
            if (atomic_load(&ring->write_closed))
                ready |= AETHER_FILE_HANGUP;
        } else if (atomic_load(&ring->read_closed)) {
            ready |= AETHER_FILE_ERROR;
        } else if (ring->used < file->binding.length - sizeof(*ring)) {
            ready |= events & AETHER_FILE_WRITABLE;
        }
        ulock_unlock(&ring->lock);
    } else if (file->kind == FILE_TREE || file->kind == FILE_OUTPUT ||
               file->kind == FILE_ERROR || file->kind == FILE_DISCARD ||
               (file->kind == FILE_INPUT && file->shared)) {
        ready = events & ((file->readable ? AETHER_FILE_READABLE : 0) |
                          (file->writable ? AETHER_FILE_WRITABLE : 0));
    }
    ulock_unlock(&file->lock);
    return ready;
}

int aether_c_poll(struct aether_file_watch *watches, size_t count,
                  uint64_t deadline) {
    if (count > INT_MAX)
        return aether_c_error(AETHER_LIMIT);
    FILE **files = count ? calloc(count, sizeof(*files)) : NULL;
    struct aether_futex_wait *words = calloc(count * 2 + 1, sizeof(*words));
    if (!words || (count && !files)) {
        free(files);
        free(words);
        return aether_c_error(AETHER_NO_MEMORY);
    }
    bool sockets = false;
    for (size_t i = 0; i < count; ++i) {
        files[i] = watches[i].index < 0 ? NULL : acquire_file(watches[i].index);
        if (files[i] && files[i]->kind == FILE_SOCKET)
            sockets = true;
    }
    int ready;
    for (;;) {
        ready = 0;
        size_t waits = 0;
        if (sockets)
            aether_network_arm(&words[waits++]);
        for (size_t i = 0; i < count; ++i) {
            uint16_t events = 0;
            if (watches[i].index >= 0) {
                words[waits].address = 0;
                events = file_watch(files[i], watches[i].events, &words[waits]);
                if (words[waits].address)
                    waits += 2;
            }
            watches[i].ready = events;
            ready += events != 0;
        }
        if (ready || !deadline)
            break;
        uint32_t idle = 0;
        int status = sockets ? aether_network_wait(words, waits, deadline)
                     : waits ? aether_futex_wait_many(words, waits, deadline)
                             : aether_futex_wait(&idle, 0, deadline);
        if (status == AETHER_TIMED_OUT)
            break;
        if (status && status != AETHER_BUSY) {
            ready = aether_c_error(status);
            break;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (files[i])
            release_file(files[i]);
    }
    free(words);
    free(files);
    return ready;
}

static int64_t read_input(void *buffer, size_t capacity) {
    static struct device_session tty;
    static struct device_lane *input;
    static uint32_t mode = TTY_DEFAULT;
    int status;
    if (!tty.channel) {
        const struct aether_bootstrap *boot = aether_entry_bootstrap();
        if (!boot)
            return AETHER_INVALID;
        status = device_connect(&tty, boot->endpoint, "tty/0", TTY_PROTOCOL,
                                TTY_INPUT, 0);
        if (status)
            return status;
        status = device_attach(&tty, TTY_INPUT, DEVICE_FROM_DRIVER,
                               AETHER_PAGE_SIZE, &input);
        if (status) {
            device_disconnect(&tty);
            return status;
        }
    }
    void *span;
    size_t length;
    status = device_span(input, &span, &length);
    if (status == AETHER_BUSY) {
        struct device_rpc request = {.method = TTY_FOCUS};
        status = device_control(&tty, &request);
        if (status)
            return status;
        mode = (uint32_t)request.arg[0];
        while ((status = device_span(input, &span, &length)) == AETHER_BUSY) {
            status = device_wait(input, AETHER_WAIT_FOREVER);
            if (status && status != AETHER_BUSY) {
                device_control(&tty,
                               &(struct device_rpc){.method = TTY_RELEASE});
                return status;
            }
        }
    }
    if (status)
        return status;
    if (length > capacity)
        length = capacity;
    memcpy(buffer, span, length);
    status = device_advance(input, length);
    if (status)
        return status;
    if (length && ((unsigned char *)buffer)[length - 1] == 3 &&
        (mode & TTY_SIGNALS))
        return AETHER_INTERRUPTED;
    if (length && ((unsigned char *)buffer)[length - 1] == 4 &&
        (mode & TTY_CANONICAL))
        --length;
    return (int64_t)length;
}

static int64_t pipe_transfer(FILE *file, void *data, size_t length,
                             bool writing) {
    for (;;) {
        if (file->closed)
            return AETHER_BAD_HANDLE;
        struct aether_futex_wait words[2];
        int64_t result = aether_pipe_transfer(
            file->shared, file->binding.length, data, length, writing, words);
        if (result != AETHER_BUSY || file->nonblocking)
            return result;
        ulock_unlock(&file->lock);
        int status = aether_futex_wait_many(words, 2, AETHER_WAIT_FOREVER);
        ulock_lock(&file->lock);
        if (status && status != AETHER_BUSY)
            return status;
    }
}

static int64_t socket_transfer(FILE *file, void *data, size_t length,
                               bool writing) {
    size_t capacity =
        length < AETHER_NET_TRANSFER_MAX ? length : AETHER_NET_TRANSFER_MAX;
    struct aether_net_control request = {
        .operation = writing ? AETHER_NET_SEND : AETHER_NET_RECEIVE,
        .socket = file->socket,
        .length = (uint32_t)capacity,
    };
    int status = aether_network_request(&request, data, capacity, !writing);
    return status ? status : request.length;
}

static int64_t read_bytes(FILE *file, void *data, size_t length) {
    if (!file->readable || file->closed)
        return AETHER_BAD_HANDLE;
    if (file->kind == FILE_DISCARD)
        return 0;
    if (file->kind == FILE_INPUT) {
        if (file->binding.kind == AETHER_OUTPUT_CLOSED)
            return AETHER_BAD_HANDLE;
        if (file->binding.kind != AETHER_OUTPUT_FILE)
            return read_input(data, length);
        ulock_lock(&file->shared->lock);
        int64_t count = aether_tree_transfer(
            &file->tree, file->inode, file->binding.data, &file->shared->offset,
            &file->view, &file->mapped, data, length, false, false, false);
        ulock_unlock(&file->shared->lock);
        return count;
    }
    if (file->kind == FILE_PIPE)
        return pipe_transfer(file, data, length, false);
    if (file->socket)
        return socket_transfer(file, data, length, false);
    return aether_tree_transfer(&file->tree, file->inode, file->memory,
                                &file->position, &file->view, &file->mapped,
                                data, length, false, false, file->writable);
}

static int64_t write_bytes(FILE *file, const void *data, size_t length) {
    if (!file->writable || file->closed)
        return AETHER_BAD_HANDLE;
    if (file->kind == FILE_DISCARD)
        return (int64_t)length;
    if (file->kind == FILE_PIPE)
        return pipe_transfer(file, (void *)data, length, true);
    if (file->socket)
        return socket_transfer(file, (void *)data, length, true);
    if (file->kind == FILE_TREE)
        return aether_tree_transfer(&file->tree, file->inode, file->memory,
                                    &file->position, &file->view, &file->mapped,
                                    (void *)data, length, true, file->append,
                                    true);
    if (!file->output_open) {
        const struct aether_bootstrap *boot = aether_entry_bootstrap();
        if (!boot)
            return AETHER_INVALID;
        int status =
            aether_output_open(&file->output, boot,
                               file->kind == FILE_ERROR ? AETHER_OUTPUT_ERROR
                                                        : AETHER_OUTPUT_NORMAL);
        if (status)
            return status;
        file->output_open = true;
    }
    int status = aether_output_write(&file->output, data, length);
    return status ? status : (int64_t)length;
}

static int64_t transfer(int index, void *data, size_t length, bool writing,
                        const uint64_t *offset) {
    if (length > INT64_MAX)
        return aether_c_error(AETHER_LIMIT);
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int64_t result = 0;
    if (length && offset) {
        uint64_t position = *offset;
        if (file->closed || file->kind != FILE_TREE ||
            !(writing ? file->writable : file->readable)) {
            result = AETHER_BAD_HANDLE;
        } else {
            result = aether_tree_transfer(
                &file->tree, file->inode, file->memory, &position, &file->view,
                &file->mapped, data, length, writing, false, file->writable);
        }
    } else if (length) {
        result = writing ? write_bytes(file, data, length)
                         : read_bytes(file, data, length);
    }
    ulock_unlock(&file->lock);
    release_file(file);
    return result < 0 ? aether_c_error((int)result) : result;
}

int64_t aether_c_read(int index, void *data, size_t length) {
    return transfer(index, data, length, false, NULL);
}

int64_t aether_c_read_at(int index, void *data, size_t length,
                         uint64_t offset) {
    return transfer(index, data, length, false, &offset);
}

int64_t aether_c_write(int index, const void *data, size_t length) {
    return transfer(index, (void *)data, length, true, NULL);
}

int64_t aether_c_write_at(int index, const void *data, size_t length,
                          uint64_t offset) {
    return transfer(index, (void *)data, length, true, &offset);
}

int64_t aether_c_transfer_vector(int index,
                                 const struct aether_c_io_vector *vectors,
                                 size_t count, int writing) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t length = vectors[i].length;
        if (length == 0)
            continue;
        if (length > (uint64_t)(INT64_MAX - total))
            length = (size_t)(INT64_MAX - total);
        if (length == 0)
            break;
        int64_t transferred = writing
                                  ? write_bytes(file, vectors[i].data, length)
                                  : read_bytes(file, vectors[i].data, length);
        if (transferred < 0) {
            if (total == 0)
                total = aether_c_error((int)transferred);
            break;
        }
        total += transferred;
        if ((uint64_t)transferred < length)
            break;
    }
    ulock_unlock(&file->lock);
    release_file(file);
    return total;
}

int aether_c_describe_file(int index, struct aether_c_file_info *info) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    struct tree_info entry;
    int status = file->closed || file->kind != FILE_TREE
                     ? AETHER_BAD_HANDLE
                     : tree_describe(&file->tree, file->inode, &entry);
    ulock_unlock(&file->lock);
    release_file(file);
    if (status)
        return aether_c_error(status);
    copy_file_info(info, &entry);
    return 0;
}

int aether_c_set_file_mode(int index, unsigned mode) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int status = file->closed || file->kind != FILE_TREE
                     ? AETHER_BAD_HANDLE
                     : tree_set_mode(&file->tree, file->inode, mode & 0777);
    ulock_unlock(&file->lock);
    release_file(file);
    return aether_c_error(status);
}

int aether_c_resize(int index, uint64_t length) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int status = file->kind != FILE_TREE || file->closed || !file->writable
                     ? AETHER_BAD_HANDLE
                     : tree_resize(&file->tree, file->inode, length);
    ulock_unlock(&file->lock);
    release_file(file);
    return aether_c_error(status);
}

static int64_t file_extent(int index, bool remaining) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    struct tree_info info;
    int status = file->closed ? AETHER_BAD_HANDLE : AETHER_OK;
    uint64_t size = 0;
    if (!status && remaining && file->kind == FILE_PIPE) {
        ulock_lock(&file->shared->lock);
        size = file->shared->used;
        ulock_unlock(&file->shared->lock);
    } else if (!status && (file->kind == FILE_TREE ||
                           (file->kind == FILE_INPUT && file->shared))) {
        status = tree_describe(&file->tree, file->inode, &info);
        if (!status) {
            uint64_t position = remaining ? file->position : 0;
            if (remaining && file->shared) {
                ulock_lock(&file->shared->lock);
                position = file->shared->offset;
                ulock_unlock(&file->shared->lock);
            }
            size = info.size > position ? info.size - position : 0;
        }
    }
    ulock_unlock(&file->lock);
    release_file(file);
    if (!status && size > INT64_MAX)
        status = AETHER_LIMIT;
    return status ? aether_c_error(status) : (int64_t)size;
}

int64_t aether_c_file_size(int index) { return file_extent(index, false); }
int64_t aether_c_available(int index) { return file_extent(index, true); }

int aether_c_regular_file(int index) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int result = file->closed ? aether_c_error(AETHER_BAD_HANDLE)
                              : file->kind == FILE_TREE;
    ulock_unlock(&file->lock);
    release_file(file);
    return result;
}

int aether_c_sync(int index) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int status = AETHER_OK;
    if (file->closed)
        status = AETHER_BAD_HANDLE;
    else if (file->kind == FILE_TREE && file->writable)
        status = tree_flush(&file->tree);
    ulock_unlock(&file->lock);
    release_file(file);
    return aether_c_error(status);
}

int aether_c_file_lock(int index, uint64_t offset, uint64_t length, int shared,
                       int blocking) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    const uint32_t word = 0;
    int status;
    for (;;) {
        ulock_lock(&file->lock);
        status = AETHER_BAD_HANDLE;
        if (file->kind == FILE_TREE && !file->closed &&
            (shared ? file->readable : file->writable))
            status =
                tree_lock(&file->tree, file->inode, offset, length, shared);
        ulock_unlock(&file->lock);
        if (!blocking || status != AETHER_BUSY)
            break;
        uint64_t next =
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + 10000000;
        status = aether_futex_wait(&word, 0, next);
        if (status != AETHER_TIMED_OUT && status != AETHER_OK)
            break;
    }
    release_file(file);
    return aether_c_error(status);
}

int aether_c_file_unlock(int index, uint64_t offset, uint64_t length) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int status = file->kind == FILE_TREE && !file->closed
                     ? tree_unlock(&file->tree, file->inode, offset, length)
                     : AETHER_BAD_HANDLE;
    ulock_unlock(&file->lock);
    release_file(file);
    return aether_c_error(status);
}

int aether_c_is_append(int index) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int result =
        file->closed ? aether_c_error(AETHER_BAD_HANDLE) : file->append;
    ulock_unlock(&file->lock);
    release_file(file);
    return result;
}

void *aether_c_map_file(int index, uint64_t offset, void *base, size_t length,
                        int writable, int executable, int shared, int replace) {
    if (length > SIZE_MAX - (AETHER_PAGE_SIZE - 1)) {
        errno = EOVERFLOW;
        return NULL;
    }
    length = (length + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
    FILE *file = acquire_file(index);
    if (!file)
        return NULL;
    ulock_lock(&file->lock);
    int64_t address = AETHER_BAD_HANDLE;
    if (file->kind == FILE_TREE && !file->closed &&
        (!shared || !writable || file->writable)) {
        struct aether_map_options options = {
            .version = AETHER_MAP_OPTIONS_VERSION,
            .flags = shared ? AETHER_MAP_SHARED : AETHER_MAP_PRIVATE,
            .memory = file->memory,
            .hint = (uintptr_t)base,
            .offset = offset,
            .length = length,
            .protections = AETHER_PROT_READ |
                           (writable ? AETHER_PROT_WRITE : 0) |
                           (executable ? AETHER_PROT_EXECUTE : 0),
        };
        if (base)
            options.flags |=
                AETHER_MAP_FIXED | (replace ? AETHER_MAP_REPLACE : 0);
        address = aether_map(&options);
    }
    ulock_unlock(&file->lock);
    release_file(file);
    if (address < 0) {
        aether_c_error((int)address);
        return NULL;
    }
    return (void *)(uintptr_t)address;
}

void aether_c_lock(FILE *file) { ulock_lock(&file->sequence); }
void aether_c_unlock(FILE *file) { ulock_unlock(&file->sequence); }

size_t fread(void *restrict data, size_t size, size_t count,
             FILE *restrict file) {
    if (size == 0 || count == 0)
        return 0;
    ulock_lock(&file->lock);
    size_t length, done = 0;
    if (__builtin_mul_overflow(size, count, &length)) {
        errno = EOVERFLOW;
        file->error = true;
    } else if (!file->eof) {
        if (file->pushed != EOF) {
            ((unsigned char *)data)[done++] = (unsigned char)file->pushed;
            file->pushed = EOF;
        }
        while (done < length) {
            int64_t bytes =
                read_bytes(file, (unsigned char *)data + done, length - done);
            if (bytes <= 0) {
                if (bytes < 0) {
                    aether_c_error((int)bytes);
                    file->error = true;
                } else {
                    file->eof = true;
                }
                break;
            }
            done += (size_t)bytes;
        }
    }
    ulock_unlock(&file->lock);
    return done / size;
}

size_t fwrite(const void *restrict data, size_t size, size_t count,
              FILE *restrict file) {
    if (size == 0 || count == 0)
        return 0;
    ulock_lock(&file->lock);
    size_t length;
    int64_t bytes = AETHER_LIMIT;
    if (!__builtin_mul_overflow(size, count, &length) && length <= INT64_MAX)
        bytes = write_bytes(file, data, length);
    if (bytes < 0) {
        file->error = true;
        aether_c_error((int)bytes);
        bytes = 0;
    }
    ulock_unlock(&file->lock);
    return (size_t)bytes / size;
}

static int seek_locked(FILE *file, long offset, int whence) {
    uint64_t base = 0;
    int status = AETHER_OK;
    if (file->kind != FILE_TREE || file->closed) {
        status = AETHER_BAD_HANDLE;
    } else if (whence == SEEK_CUR) {
        base = file->position - (file->position && file->pushed != EOF);
    } else if (whence == SEEK_END) {
        struct tree_info info;
        status = tree_describe(&file->tree, file->inode, &info);
        if (!status)
            base = info.size;
    } else if (whence != SEEK_SET) {
        status = AETHER_INVALID;
    }
    uint64_t position;
    if (!status && (__builtin_add_overflow(base, offset, &position) ||
                    position > LONG_MAX))
        status = AETHER_INVALID;
    if (!status) {
        file->position = position;
        file->eof = false;
        file->pushed = EOF;
    }
    return aether_c_error(status);
}

int fseek(FILE *file, long offset, int whence) {
    ulock_lock(&file->lock);
    int result = seek_locked(file, offset, whence);
    ulock_unlock(&file->lock);
    return result;
}

int64_t aether_c_seek(int index, int64_t offset, int whence) {
    FILE *file = acquire_file(index);
    if (!file)
        return -1;
    ulock_lock(&file->lock);
    int64_t result =
        seek_locked(file, offset, whence) ? -1 : (int64_t)file->position;
    ulock_unlock(&file->lock);
    release_file(file);
    return result;
}

long ftell(FILE *file) {
    ulock_lock(&file->lock);
    uint64_t position =
        file->position - (file->position && file->pushed != EOF);
    int status = file->kind != FILE_TREE || file->closed ? AETHER_BAD_HANDLE
                 : position > LONG_MAX                   ? AETHER_LIMIT
                                                         : AETHER_OK;
    ulock_unlock(&file->lock);
    return status ? aether_c_error(status) : (long)position;
}

int feof(FILE *file) {
    ulock_lock(&file->lock);
    int result = file->eof;
    ulock_unlock(&file->lock);
    return result;
}

int ferror(FILE *file) {
    ulock_lock(&file->lock);
    int result = file->error;
    ulock_unlock(&file->lock);
    return result;
}

void clearerr(FILE *file) {
    ulock_lock(&file->lock);
    file->eof = file->error = false;
    ulock_unlock(&file->lock);
}

int fflush(FILE *file) {
    // Each write is committed during fwrite.
    (void)file;
    return 0;
}

int fgetc(FILE *file) {
    unsigned char byte;
    return fread(&byte, 1, 1, file) == 1 ? byte : EOF;
}

int fputc(int c, FILE *file) {
    unsigned char byte = (unsigned char)c;
    return fwrite(&byte, 1, 1, file) == 1 ? byte : EOF;
}

int ungetc(int c, FILE *file) {
    if (c == EOF)
        return EOF;
    ulock_lock(&file->lock);
    int result = EOF;
    if (file->readable && !file->closed && file->pushed == EOF) {
        result = file->pushed = (unsigned char)c;
        file->eof = false;
    }
    ulock_unlock(&file->lock);
    return result;
}

int getc(FILE *file) { return fgetc(file); }
int getchar(void) { return fgetc(stdin); }
int putc(int c, FILE *file) { return fputc(c, file); }
int putchar(int c) { return fputc(c, stdout); }

char *fgets(char *restrict data, int size, FILE *restrict file) {
    if (size <= 0)
        return NULL;
    int count = 0;
    while (count < size - 1) {
        int byte = fgetc(file);
        if (byte == EOF) {
            if (count == 0 || ferror(file))
                return NULL;
            break;
        }
        data[count++] = (char)byte;
        if (byte == '\n')
            break;
    }
    data[count] = '\0';
    return data;
}

int64_t aether_c_getline(char **line, size_t *capacity, FILE *file) {
    size_t length = 0;
    for (int byte; (byte = fgetc(file)) != EOF;) {
        if (length == INT64_MAX - 1)
            return aether_c_error(AETHER_LIMIT);
        if (!*line || length + 1 >= *capacity) {
            size_t size = *line ? *capacity : 0;
            if (size <= SIZE_MAX / 2)
                size *= 2;
            if (size < length + 2)
                size = length + 2;
            char *memory = realloc(*line, size);
            if (!memory)
                return -1;
            *line = memory;
            *capacity = size;
        }
        (*line)[length++] = (char)byte;
        if (byte == '\n')
            break;
    }
    if (!length || ferror(file))
        return -1;
    (*line)[length] = '\0';
    return (int64_t)length;
}

int fputs(const char *restrict data, FILE *restrict file) {
    size_t length = strlen(data);
    return fwrite(data, 1, length, file) == length ? 0 : EOF;
}

int puts(const char *data) {
    return fputs(data, stdout) == EOF || putchar('\n') == EOF ? EOF : 0;
}

int vsnprintf(char *restrict data, size_t length, const char *restrict format,
              va_list ap) {
    return uvsnprintf(data, length, format, ap);
}

int snprintf(char *restrict data, size_t length, const char *restrict format,
             ...) {
    va_list ap;
    va_start(ap, format);
    int result = vsnprintf(data, length, format, ap);
    va_end(ap);
    return result;
}

int vfprintf(FILE *restrict file, const char *restrict format, va_list ap) {
    int size = vsnprintf(NULL, 0, format, ap);
    if (size < 0)
        return size;
    size_t length = (size_t)size;
    char *buffer = malloc(length + 1);
    if (!buffer)
        return EOF;
    int written = vsnprintf(buffer, length + 1, format, ap);
    if (written != size || fwrite(buffer, 1, length, file) != length)
        written = EOF;
    free(buffer);
    return written;
}

int fprintf(FILE *restrict file, const char *restrict format, ...) {
    va_list ap;
    va_start(ap, format);
    int result = vfprintf(file, format, ap);
    va_end(ap);
    return result;
}

int printf(const char *restrict format, ...) {
    va_list ap;
    va_start(ap, format);
    int result = vfprintf(stdout, format, ap);
    va_end(ap);
    return result;
}

int vprintf(const char *restrict format, va_list ap) {
    return vfprintf(stdout, format, ap);
}

void perror(const char *prefix) {
    int error = errno;
    if (prefix && *prefix)
        fprintf(stderr, "%s: %s\n", prefix, strerror(error));
    else
        fprintf(stderr, "%s\n", strerror(error));
}

int remove(const char *path) {
    char *absolute = aether_c_absolute_path(path);
    if (!absolute)
        return -1;
    struct device_session tree = {0};
    int status = connect_tree(&tree, true);
    if (status == AETHER_OK) {
        struct tree_info info;
        status = tree_lookup(&tree, absolute, false, &info);
        if (status == AETHER_OK)
            status = tree_remove(&tree, absolute,
                                 (info.mode & TREE_KIND) == TREE_DIRECTORY);
        device_disconnect(&tree);
    }
    free(absolute);
    return aether_c_error(status);
}

int rename(const char *from, const char *to) {
    char *from_path = aether_c_absolute_path(from);
    if (!from_path)
        return -1;
    char *to_path = aether_c_absolute_path(to);
    if (!to_path) {
        free(from_path);
        return -1;
    }
    struct device_session tree = {0};
    int status = connect_tree(&tree, true);
    if (status == AETHER_OK) {
        struct tree_info info;
        status = tree_lookup(&tree, from_path, false, &info);
        if (status == AETHER_OK)
            status = tree_move(&tree, info.id, to_path);
        device_disconnect(&tree);
    }
    free(to_path);
    free(from_path);
    return aether_c_error(status);
}
