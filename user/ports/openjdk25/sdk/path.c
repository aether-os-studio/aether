#include "aether-c.h"

#include <aether/syscall.h>
#include <aether/tree.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct path_frame {
    struct path_frame *next;
    uint64_t link;
    char *cursor;
    char text[];
};

static char *link_target(struct device_session *tree,
                         const struct tree_info *entry,
                         struct path_frame **frame) {
    if (!entry->size || entry->size >= SIZE_MAX - sizeof(**frame)) {
        errno = EINVAL;
        return NULL;
    }
    size_t length = (size_t)entry->size;
    struct path_frame *link = malloc(sizeof(*link) + length + 1);
    if (!link)
        return NULL;
    int64_t handle = tree_map(tree, entry->id, false);
    int status = handle < 0 ? (int)handle : AETHER_BAD_HANDLE;
    if (handle > 0) {
        status =
            aether_memory_read((aether_handle_t)handle, 0, link->text, length);
        aether_destroy_handle((aether_handle_t)handle);
    }
    if (status != AETHER_OK || memchr(link->text, '\0', length)) {
        free(link);
        aether_c_error(status != AETHER_OK ? status : AETHER_INVALID);
        return NULL;
    }
    link->text[length] = '\0';
    link->link = entry->id;
    link->cursor = link->text;
    link->next = *frame;
    *frame = link;
    return link->text;
}

char *aether_c_canonical_path(const char *path, int allow_missing) {
    char *absolute = aether_c_absolute_path(path);
    if (!absolute)
        return NULL;
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    struct device_session tree = {0};
    int status = boot ? tree_connect(&tree, boot->endpoint, "fs/root", 0)
                      : AETHER_INVALID;
    if (status != AETHER_OK) {
        free(absolute);
        aether_c_error(status);
        return NULL;
    }
    size_t capacity = strlen(absolute) + 2;
    char *result = malloc(capacity);
    if (!result) {
        device_disconnect(&tree);
        free(absolute);
        return NULL;
    }
    result[0] = '/';
    result[1] = '\0';
    size_t used = 1;
    struct path_frame initial = {.cursor = absolute};
    struct path_frame *frame = &initial;
    while (frame) {
        frame->cursor += strspn(frame->cursor, "/");
        if (*frame->cursor == '\0') {
            struct path_frame *next = frame->next;
            if (frame != &initial)
                free(frame);
            frame = next;
            continue;
        }
        char *part = frame->cursor;
        size_t length = strcspn(part, "/");
        frame->cursor += length;
        if (length == 1 && part[0] == '.')
            continue;
        if (length == 2 && part[0] == '.' && part[1] == '.') {
            while (used > 1 && result[used - 1] != '/')
                --used;
            if (used > 1)
                --used;
            result[used] = '\0';
            continue;
        }
        if (length >= SIZE_MAX - used - 1) {
            errno = EOVERFLOW;
            goto fail;
        }
        size_t previous = used;
        size_t need = used + length + (used > 1) + 1;
        if (need > capacity) {
            size_t larger = capacity <= SIZE_MAX / 2 ? capacity * 2 : need;
            if (larger < need)
                larger = need;
            char *memory = realloc(result, larger);
            if (!memory)
                goto fail;
            result = memory;
            capacity = larger;
        }
        if (used > 1)
            result[used++] = '/';
        memcpy(result + used, part, length);
        used += length;
        result[used] = '\0';

        struct tree_info entry;
        status = tree_lookup(&tree, result, false, &entry);
        if (allow_missing && status == AETHER_NOT_FOUND)
            continue;
        if (status != AETHER_OK) {
            aether_c_error(status);
            goto fail;
        }
        uint32_t kind = entry.mode & TREE_KIND;
        if (kind != TREE_LINK) {
            if (!allow_missing && kind != TREE_DIRECTORY) {
                for (struct path_frame *pending = frame; pending;
                     pending = pending->next) {
                    if (*pending->cursor != '\0') {
                        errno = ENOTDIR;
                        goto fail;
                    }
                }
            }
            continue;
        }
        for (struct path_frame *active = frame; active; active = active->next) {
            if (active->link == entry.id) {
                errno = ELOOP;
                goto fail;
            }
        }
        const char *target = link_target(&tree, &entry, &frame);
        if (!target)
            goto fail;
        used = target[0] == '/' ? 1 : previous;
        result[used] = '\0';
    }
    device_disconnect(&tree);
    free(absolute);
    return result;

fail:
    while (frame && frame != &initial) {
        struct path_frame *next = frame->next;
        free(frame);
        frame = next;
    }
    free(result);
    free(absolute);
    device_disconnect(&tree);
    return NULL;
}
