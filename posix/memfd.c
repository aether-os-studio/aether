#include "memfd.h"
#include "dmabuf.h"
#include "nodes.h"
#include <aether/string.h>
#include <aether/syscall.h>

static uint32_t page_size;

void posix_memfd_init(uint32_t page) { page_size = page; }

static uint64_t rounded(uint64_t value) {
    return (value + page_size - 1) & ~((uint64_t)page_size - 1);
}

/* How long a memfd is when it is made: one page, which is the smallest a memory
 * object can be. */
#define MEMFD_CAPACITY_MINIMUM 1U

/* Make the file longer by making the memory object longer. */
static int memfd_grow(struct posix_description *description, uint64_t needed) {
    /* Every refusal in this file that comes from a seal answers EPERM, which is
     * what Linux answers for all four of them -- a grow or a shrink a seal
     * forbids, a write to a write-sealed file, and a seal added to one that is
     * already sealed. */
    if (needed > description->memfd->length &&
        (description->memfd->seals & AETHER_POSIX_SEAL_GROW) != 0)
        return AETHER_POSIX_PERMISSION;
    if (needed <= description->memfd->capacity)
        return AETHER_OK;
    uint64_t capacity = rounded(needed);
    /* What a length may be at most is the kernel's to say, and it says it: a
     * size past what a memory object can be is refused there. */
    int result =
        aether_memory_resize(description->memfd->memory, (size_t)capacity);
    if (result != AETHER_OK)
        return result;
    description->memfd->capacity = capacity;
    return AETHER_OK;
}

int posix_memfd_create(struct posix_process *process,
                       struct aether_posix_control *control,
                       aether_handle_t memory,
                       const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length == 0 ||
        completion->length > AETHER_POSIX_NAME_MAX)
        return AETHER_INVALID;
    uint64_t size = rounded(completion->length);
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    /* The name is read and let go. */
    size_t length = (size_t)completion->length;
    int result = AETHER_INVALID;
    if (strnlen((const char *)(uintptr_t)window, length) < length)
        result = AETHER_OK;
    int unmapped = aether_unmap(0, (uint64_t)window, size);
    if (result != AETHER_OK)
        return result;
    if (unmapped != AETHER_OK)
        return unmapped;
    /* Executable too: a JIT maps a memfd twice, to write and to run. */
    int64_t object = aether_memory_create_shared(
        MEMFD_CAPACITY_MINIMUM * (size_t)page_size,
        AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE);
    if (object < 0)
        return (int)object;
    uint64_t flags = arguments[0];
    /* MFD_ALLOW_SEALING is accepted and ignored. */
    result = posix_install_memfd(
        process, (aether_handle_t)object,
        MEMFD_CAPACITY_MINIMUM * (size_t)page_size,
        /* A file that was just made has nothing in it, which is what the
         * length says and what `ftruncate` is for. */
        0, AETHER_POSIX_READ | AETHER_POSIX_WRITE,
        (flags & AETHER_POSIX_MFD_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0,
        NULL);
    if (result < 0) {
        (void)aether_destroy_handle((aether_handle_t)object);
        return result;
    }
    process->descriptors[result].description->memfd->fs_context =
        (flags & AETHER_POSIX_MFD_FS_CONTEXT) != 0;
    arguments[0] = (uint64_t)result;
    return AETHER_OK;
}

/* A file made over memory the caller already holds, which is `MEMFD_CREATE`
 * with the two roles swapped: there the capability was the name and the memory
 * was made here, and here the capability is the memory and there is nothing to
 * read out of it. */
int posix_memfd_adopt(struct posix_process *process,
                      struct aether_posix_control *control,
                      aether_handle_t memory,
                      const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length == 0)
        return AETHER_INVALID;
    uint64_t capacity = rounded(completion->length);
    /* Mapped once and let go, for the reason `MEMFD_CREATE` maps the name: it
     * is the one check that separates "a memory object this caller holds" from
     * "a number", and the failure it catches is a descriptor that stands for
     * nothing and would only be discovered by whoever mapped it next. */
    int64_t window =
        aether_map_any(0, memory, 0, (size_t)capacity, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    int unmapped = aether_unmap(0, (uint64_t)window, (size_t)capacity);
    if (unmapped != AETHER_OK)
        return unmapped;
    uint64_t flags = arguments[0];
    bool readonly = (flags & AETHER_POSIX_MFD_DMABUF_RDONLY) != 0;
    if (readonly && !(flags & AETHER_POSIX_MFD_DMABUF))
        return AETHER_INVALID;
    struct posix_dmabuf *lease = NULL;
    if (flags & AETHER_POSIX_MFD_SYNC) {
        if ((flags & AETHER_POSIX_MFD_DMABUF) ||
            completion->length != page_size)
            return AETHER_INVALID;
        int fd = posix_install_sync(
            process, memory, (uint32_t)arguments[1],
            flags & AETHER_POSIX_MFD_CLOEXEC ? AETHER_POSIX_FD_CLOEXEC : 0);
        if (fd < 0)
            return fd;
        arguments[0] = (uint64_t)fd;
        return AETHER_OK;
    }
    if ((flags & AETHER_POSIX_MFD_DMABUF) != 0) {
        int result = posix_dmabuf_acquire((uint32_t)arguments[1], memory,
                                          completion->length, &lease);
        if (result != AETHER_OK)
            return result;
    } else if (arguments[1] != 0) {
        return AETHER_INVALID;
    }
    int result = posix_install_memfd(
        process, memory, capacity, completion->length,
        AETHER_POSIX_READ | (readonly ? 0U : AETHER_POSIX_WRITE),
        (flags & AETHER_POSIX_MFD_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0,
        lease);
    if (result < 0) {
        posix_dmabuf_release(lease);
        return result;
    }
    arguments[0] = (uint64_t)result;
    return AETHER_OK;
}

int posix_sync_memory(struct posix_process *process,
                      struct aether_posix_control *control, bool poll) {
    uint64_t fd = control->arguments[0];
    if (fd >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[fd].description;
    if (!description)
        return AETHER_BAD_HANDLE;
    if (description->kind != POSIX_DESCRIPTION_SYNC)
        return AETHER_NOT_SUPPORTED;
    /* Pollers map the status page. Importers pass its capability back to the
     * GPU, which checks its identity before installing the Linux file. */
    process->request->response.memory = description->sync_memory;
    process->request->response.offset = 0;
    process->request->response.length = page_size;
    process->request->response.rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP;
    if (!poll)
        process->request->response.rights |= AETHER_RIGHT_INSPECT |
                                             AETHER_RIGHT_DUPLICATE |
                                             AETHER_RIGHT_TRANSFER;
    control->arguments[0] = page_size;
    control->arguments[1] = page_size;
    return AETHER_OK;
}

int posix_memfd_request(struct posix_process *process,
                        struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    if (arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[arguments[0]].description;
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    uint64_t command = arguments[1];
    if (description->kind == POSIX_DESCRIPTION_SYNC) {
        if (command == AETHER_POSIX_SYNC_PROVIDER && !arguments[2]) {
            arguments[0] = description->sync_minor;
            return AETHER_OK;
        }
        return command == AETHER_POSIX_SYNC_MEMORY && !arguments[2]
                   ? posix_sync_memory(process, control, false)
                   : AETHER_NOT_SUPPORTED;
    }
    if (command == AETHER_POSIX_FILE_MEMORY) {
        if (arguments[2] > 1)
            return AETHER_INVALID;
        if ((description->status & AETHER_POSIX_READ) == 0 ||
            (arguments[2] != 0 &&
             (description->status & AETHER_POSIX_WRITE) == 0))
            return AETHER_POSIX_ACCESS;
        aether_handle_t memory;
        uint64_t used, capacity;
        if (description->kind == POSIX_DESCRIPTION_MEMFD) {
            memory = description->memfd->memory;
            used = description->memfd->length;
            capacity = description->memfd->capacity;
        } else {
            int result = posix_nodes_memory(description->entry.identifier,
                                            &memory, &used, &capacity);
            if (result != AETHER_OK)
                return result;
        }
        uint32_t rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                          AETHER_RIGHT_TRANSFER | AETHER_RIGHT_INSPECT |
                          AETHER_RIGHT_DUPLICATE;
        uint32_t access = AETHER_PROT_READ;
        if ((description->status & AETHER_POSIX_WRITE) != 0 &&
            (description->kind != POSIX_DESCRIPTION_MEMFD ||
             (description->memfd->seals & AETHER_POSIX_SEAL_WRITE) == 0)) {
            rights |= AETHER_RIGHT_WRITE;
            access |= AETHER_PROT_WRITE;
        }
        if (arguments[2] != 0 && (access & AETHER_PROT_WRITE) == 0)
            return AETHER_POSIX_PERMISSION;
        /* Only memfd_create's own memory was made executable. */
        bool executable = description->kind == POSIX_DESCRIPTION_MEMFD &&
                          description->memfd->lease == NULL;
        if (executable)
            rights |= AETHER_RIGHT_EXECUTE;
        process->request->response.memory = memory;
        process->request->response.offset = 0;
        process->request->response.length = capacity;
        process->request->response.rights = rights;
        arguments[0] = capacity;
        arguments[1] = used;
        arguments[2] = access;
        arguments[3] = executable ? 1U : 0U;
        return AETHER_OK;
    }
    if (description->kind != POSIX_DESCRIPTION_MEMFD)
        return AETHER_BAD_HANDLE;
    if (command == AETHER_POSIX_MEMFD_MEMORY) {
        if (arguments[2] != 0)
            return AETHER_INVALID;
        if ((description->status & AETHER_POSIX_READ) == 0)
            return AETHER_POSIX_ACCESS;
        /* The handle handed back is the server's own handle to the memory and
         * not a copy of it, which is what makes the mapping shared: the client
         * is given a handle to the same memory object, so a mapping it makes is
         * a mapping of the pages the file is made of. */
        process->request->response.memory = description->memfd->memory;
        process->request->response.offset = 0;
        process->request->response.length = description->memfd->capacity;
        /* `INSPECT` travels with the rest because the memory's identity is a
         * question the kernel answers and not one this server does: a program
         * that has to say *which* buffer a piece of memory is -- the display
         * service does, when another program hands it a descriptor -- asks the
         * kernel for the device's address, and a handle without this right is
         * one it cannot ask about. */
        /* `DUPLICATE` is here because a program that keeps a mapping of this
         * memory past the descriptor that named it has to keep a handle to it
         * as well, and a handle is kept by asking for another one: the C
         * library's window table does exactly that, and a copy it is refused is
         * a shared pool that cannot be grown. */
        process->request->response.rights =
            AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_TRANSFER |
            AETHER_RIGHT_INSPECT | AETHER_RIGHT_DUPLICATE;
        if ((description->status & AETHER_POSIX_WRITE) != 0 &&
            (description->memfd->seals & AETHER_POSIX_SEAL_WRITE) == 0)
            process->request->response.rights |= AETHER_RIGHT_WRITE;
        arguments[0] = description->memfd->capacity;
        arguments[1] = description->memfd->length;
        return AETHER_OK;
    }
    if (command == AETHER_POSIX_MEMFD_GET_SEALS) {
        if (arguments[2] != 0)
            return AETHER_INVALID;
        arguments[0] = description->memfd->seals;
        return AETHER_OK;
    }
    if (command != AETHER_POSIX_MEMFD_ADD_SEALS)
        return AETHER_INVALID;
    if ((description->status & AETHER_POSIX_WRITE) == 0)
        return AETHER_POSIX_PERMISSION;
    uint64_t seals = arguments[2];
    if ((seals &
         ~(uint64_t)(AETHER_POSIX_SEAL_SEAL | AETHER_POSIX_SEAL_SHRINK |
                     AETHER_POSIX_SEAL_GROW | AETHER_POSIX_SEAL_WRITE)) != 0)
        return AETHER_INVALID;
    /* A seal that has been sealed is final, which is the whole point of
     * SEAL_SEAL: a program that sent a sealed memfd to another program has
     * agreed something with it, and one side being able to widen the agreement
     * later is the thing the seal exists to prevent. */
    if ((description->memfd->seals & AETHER_POSIX_SEAL_SEAL) != 0)
        return AETHER_POSIX_PERMISSION;
    /* SEAL_WRITE is the kernel's own promise about the object -- no new
     * writable mapping of it -- and the kernel is the only thing that can make
     * it, because it is the only thing that knows which mappings exist. */
    if ((seals & AETHER_POSIX_SEAL_WRITE) != 0) {
        int sealed = aether_memory_seal(description->memfd->memory);
        if (sealed != AETHER_OK)
            return sealed;
    }
    description->memfd->seals |= (uint32_t)seals;
    arguments[0] = 0;
    return AETHER_OK;
}

int posix_memfd_truncate(struct posix_description *description,
                         uint64_t length) {
    /* A length that does not fit in the signed number the call takes is a
     * negative length, and negative lengths are refused. */
    if (length > (uint64_t)INT64_MAX)
        return AETHER_INVALID;
    if (length > description->memfd->length) {
        int result = memfd_grow(description, length);
        if (result != AETHER_OK)
            return result;
    } else if (length < description->memfd->length &&
               (description->memfd->seals & AETHER_POSIX_SEAL_SHRINK) != 0) {
        return AETHER_POSIX_PERMISSION;
    }
    /* What a shrink hides it does not scrub: growing back into a part of the
     * object that was below the end and is now above it shows the bytes that
     * were there, where Linux would show zeros. */
    description->memfd->length = length;
    return AETHER_OK;
}

int posix_memfd_read(struct posix_description *description, uint64_t position,
                     uint8_t *destination, size_t count, size_t *actual) {
    *actual = 0;
    if (position >= description->memfd->length)
        return AETHER_OK;
    uint64_t remaining = description->memfd->length - position;
    if ((uint64_t)count > remaining)
        count = (size_t)remaining;
    int64_t window =
        aether_map_any(0, description->memfd->memory, 0,
                       description->memfd->capacity, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    memcpy(destination, (const uint8_t *)(uintptr_t)window + position, count);
    int result =
        aether_unmap(0, (uint64_t)window, description->memfd->capacity);
    if (result != AETHER_OK)
        return result;
    *actual = count;
    return AETHER_OK;
}

int posix_memfd_write(struct posix_description *description, uint64_t position,
                      const uint8_t *source, size_t count, size_t *actual) {
    *actual = 0;
    /* A sealed file takes no writes at all, and the kernel's promise about a
     * mapping of it is the same promise as this one: the bytes cannot change,
     * so a writer is told the file is read-only. */
    if ((description->memfd->seals & AETHER_POSIX_SEAL_WRITE) != 0)
        return AETHER_POSIX_PERMISSION;
    if (count != 0 && position > (uint64_t)INT64_MAX - count)
        return AETHER_INVALID;
    int result = memfd_grow(description, position + count);
    if (result != AETHER_OK)
        return result;
    int64_t window = aether_map_any(0, description->memfd->memory, 0,
                                    description->memfd->capacity,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    memcpy((uint8_t *)(uintptr_t)window + position, source, count);
    int unmapped =
        aether_unmap(0, (uint64_t)window, description->memfd->capacity);
    if (unmapped != AETHER_OK)
        return unmapped;
    /* A write past the end makes the file longer, which is what it does to any
     * file: what was written is in the file and the file is as long as what is
     * in it. */
    if (position + count > description->memfd->length)
        description->memfd->length = position + count;
    *actual = count;
    return AETHER_OK;
}
