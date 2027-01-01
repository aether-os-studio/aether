// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "aether-c.h"
#include "aether-mapped-file.h"
#include "jni_util.h"

#include <aether/exec.h>
#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <stdlib.h>
#include <string.h>

struct file_mapping {
    struct file_mapping *next;
    struct device_session tree;
    uint64_t inode, offset;
    uintptr_t address;
    size_t length;
};

static struct file_mapping *mappings;
static struct ulock mappings_lock = ULOCK_INITIALIZER;

void *aether_java_map_shared_file(int fd, uint64_t offset, size_t length) {
    struct aether_c_file_info info;
    if (aether_c_describe_file(fd, &info) < 0)
        return NULL;
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (boot == NULL) {
        aether_c_error(AETHER_BAD_HANDLE);
        return NULL;
    }
    struct file_mapping *mapping = malloc(sizeof(*mapping));
    if (mapping == NULL) {
        aether_c_error(AETHER_NO_MEMORY);
        return NULL;
    }
    int status =
        tree_connect(&mapping->tree, boot->endpoint, "fs/root", TREE_MUTATE);
    if (status != AETHER_OK) {
        free(mapping);
        aether_c_error(status);
        return NULL;
    }
    void *address = aether_c_map_file(fd, offset, NULL, length, 1, 0, 1, 0);
    if (address == NULL) {
        device_disconnect(&mapping->tree);
        free(mapping);
        return NULL;
    }
    mapping->address = (uintptr_t)address;
    mapping->length = length;
    mapping->inode = info.inode;
    mapping->offset = offset;
    ulock_lock(&mappings_lock);
    mapping->next = mappings;
    mappings = mapping;
    ulock_unlock(&mappings_lock);
    return address;
}

static int writeback(struct file_mapping *mapping, size_t start, size_t length,
                     bool flush) {
    if (!(mapping->tree.features & TREE_WRITEBACK))
        return AETHER_OK;
    struct tree_info info;
    int status = tree_describe(&mapping->tree, mapping->inode, &info);
    uint64_t offset = mapping->offset + start;
    if (status == AETHER_OK && offset < info.size) {
        uint64_t available = info.size - offset;
        if (length > available)
            length = (size_t)available;
        status = tree_commit(&mapping->tree, mapping->inode, offset, length);
    }
    if (status == AETHER_OK && flush)
        status = tree_flush(&mapping->tree);
    return status;
}

int aether_java_force_mapping(uintptr_t address, size_t length) {
    int status = AETHER_OK;
    ulock_lock(&mappings_lock);
    for (struct file_mapping *entry = mappings; entry != NULL;
         entry = entry->next) {
        if (address < entry->address ||
            address - entry->address >= entry->length)
            continue;
        size_t start = address - entry->address;
        size_t available = entry->length - start;
        status = writeback(entry, start,
                           length > available ? available : length, true);
        break;
    }
    ulock_unlock(&mappings_lock);
    return status;
}

int aether_java_unmap_file(uintptr_t address, size_t length) {
    ulock_lock(&mappings_lock);
    struct file_mapping **link = &mappings;
    while (*link && (*link)->address != address)
        link = &(*link)->next;
    struct file_mapping *entry = *link;
    if (entry != NULL)
        (void)writeback(entry, 0, entry->length, false);
    int status = aether_unmap(0, address, length);
    if (entry != NULL && status == AETHER_OK)
        *link = entry->next;
    ulock_unlock(&mappings_lock);
    if (entry != NULL && status == AETHER_OK) {
        device_disconnect(&entry->tree);
        free(entry);
    }
    return status;
}

static jboolean JNICALL is_loaded(JNIEnv *env, jclass type, jlong address,
                                  jlong length, jlong pages) {
    if (length <= 0 || pages <= 0 ||
        (uint64_t)pages != ((uint64_t)length - 1) / AETHER_PAGE_SIZE + 1)
        return JNI_FALSE;
    unsigned char *vector = malloc((size_t)pages);
    if (vector == NULL) {
        JNU_ThrowOutOfMemoryError(env, "Cannot allocate page residency vector");
        return JNI_FALSE;
    }
    int status = aether_mincore(0, (uintptr_t)address, (size_t)length, vector);
    jboolean loaded =
        status == AETHER_OK && memchr(vector, 0, (size_t)pages) == NULL;
    free(vector);
    return loaded;
}

static void JNICALL advise(JNIEnv *env, jclass type, jlong address,
                           jlong length) {
    // The shared Java load routine touches each page itself.
}

static void JNICALL force(JNIEnv *env, jclass type, jobject fd, jlong address,
                          jlong length) {
    int status = aether_java_force_mapping((uintptr_t)address, (size_t)length);
    if (aether_c_error(status) != 0)
        JNU_ThrowIOExceptionWithLastError(env, "Cannot flush Aether mapping");
}

JNIEXPORT void JNICALL
Java_java_nio_MappedMemoryUtils_registerNatives(JNIEnv *env, jclass type) {
    static const JNINativeMethod methods[] = {
        {"isLoaded0", "(JJJ)Z", (void *)is_loaded},
        {"load0", "(JJ)V", (void *)advise},
        {"unload0", "(JJ)V", (void *)advise},
        {"force0", "(Ljava/io/FileDescriptor;JJ)V", (void *)force},
    };
    (*env)->RegisterNatives(env, type, methods,
                            sizeof(methods) / sizeof(methods[0]));
}
