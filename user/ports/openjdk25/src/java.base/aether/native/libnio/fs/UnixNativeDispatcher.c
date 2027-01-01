// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "aether-c.h"
#include "jni.h"
#include "jni_util.h"

#include <aether/syscall.h>
#include <aether/tree.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static jfieldID mode_id, inode_id, size_id, modified_id, accessed_id,
    changed_id;

#define DISPATCH(name) Java_sun_nio_fs_UnixNativeDispatcher_##name

static void throw_file_error(JNIEnv *env, int error) {
    jclass type = (*env)->FindClass(env, "sun/nio/fs/UnixException");
    if (!type)
        return;
    jmethodID constructor = (*env)->GetMethodID(env, type, "<init>", "(I)V");
    if (constructor) {
        jobject exception = (*env)->NewObject(env, type, constructor, error);
        if (exception)
            (*env)->Throw(env, exception);
    }
}

static jbyteArray bytes(JNIEnv *env, const char *data, size_t size) {
    if (size > INT32_MAX) {
        throw_file_error(env, EOVERFLOW);
        return NULL;
    }
    jbyteArray array = (*env)->NewByteArray(env, (jsize)size);
    if (array && size)
        (*env)->SetByteArrayRegion(env, array, 0, (jsize)size,
                                   (const jbyte *)data);
    return array;
}

static int open_tree(struct device_session *tree, uint64_t features) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    return boot ? tree_connect(tree, boot->endpoint, "fs/root", features)
                : AETHER_BAD_HANDLE;
}

static int resolve_tree(struct device_session *tree, const char *path,
                        bool follow, struct tree_info *entry) {
    char *absolute = aether_c_absolute_path(path);
    if (!absolute)
        return -1;
    int status = tree_lookup(tree, absolute, follow, entry);
    free(absolute);
    return aether_c_error(status);
}

static const char *path_at(jlong address) {
    return (const char *)(uintptr_t)address;
}

JNIEXPORT jint JNICALL DISPATCH(init)(JNIEnv *env, jclass type) {
    jclass attributes = (*env)->FindClass(env, "sun/nio/fs/UnixFileAttributes");
    if (!attributes)
        return 0;
    mode_id = (*env)->GetFieldID(env, attributes, "st_mode", "I");
    inode_id = (*env)->GetFieldID(env, attributes, "st_ino", "J");
    size_id = (*env)->GetFieldID(env, attributes, "st_size", "J");
    modified_id = (*env)->GetFieldID(env, attributes, "st_mtime_sec", "J");
    accessed_id = (*env)->GetFieldID(env, attributes, "st_atime_sec", "J");
    changed_id = (*env)->GetFieldID(env, attributes, "st_ctime_sec", "J");
    return 0;
}

JNIEXPORT jbyteArray JNICALL DISPATCH(getcwd)(JNIEnv *env, jclass type) {
    const char *cwd = getenv("PWD");
    if (!cwd || cwd[0] != '/')
        cwd = "/";
    return bytes(env, cwd, strlen(cwd));
}

JNIEXPORT jint JNICALL DISPATCH(open0)(JNIEnv *env, jclass type, jlong address,
                                       jint flags, jint mode) {
    const int file_flags = AETHER_FILE_WRITE_ONLY | AETHER_FILE_READ_WRITE |
                           AETHER_FILE_CREATE | AETHER_FILE_TRUNCATE |
                           AETHER_FILE_EXCLUSIVE | AETHER_FILE_APPEND |
                           AETHER_FILE_NOFOLLOW;
    int fd = aether_c_open(path_at(address), flags & file_flags, mode);
    if (fd < 0)
        throw_file_error(env, errno);
    return fd;
}

JNIEXPORT void JNICALL DISPATCH(close0)(JNIEnv *env, jclass type, jint fd) {
    if (aether_c_close(fd) < 0)
        throw_file_error(env, errno);
}

static void set_attributes(JNIEnv *env, jobject attrs,
                           const struct aether_c_file_info *entry) {
    (*env)->SetIntField(env, attrs, mode_id, entry->mode);
    (*env)->SetLongField(env, attrs, inode_id, entry->inode);
    (*env)->SetLongField(env, attrs, size_id, entry->size);
    (*env)->SetLongField(env, attrs, modified_id, entry->modified);
    (*env)->SetLongField(env, attrs, accessed_id, entry->modified);
    (*env)->SetLongField(env, attrs, changed_id, entry->modified);
}

JNIEXPORT jint JNICALL DISPATCH(stat0)(JNIEnv *env, jclass type, jlong address,
                                       jobject attrs) {
    struct aether_c_file_info entry;
    if (aether_c_stat(path_at(address), &entry) < 0)
        return errno;
    set_attributes(env, attrs, &entry);
    return 0;
}

JNIEXPORT void JNICALL DISPATCH(lstat0)(JNIEnv *env, jclass type, jlong address,
                                        jobject attrs) {
    struct aether_c_file_info entry;
    if (aether_c_describe_path(path_at(address), 0, &entry) < 0) {
        throw_file_error(env, errno);
        return;
    }
    set_attributes(env, attrs, &entry);
}

JNIEXPORT void JNICALL DISPATCH(fstat0)(JNIEnv *env, jclass type, jint fd,
                                        jobject attrs) {
    struct aether_c_file_info entry;
    if (aether_c_describe_file(fd, &entry) < 0) {
        throw_file_error(env, errno);
        return;
    }
    set_attributes(env, attrs, &entry);
}

JNIEXPORT jint JNICALL DISPATCH(access0)(JNIEnv *env, jclass type,
                                         jlong address, jint flags) {
    struct aether_c_file_info entry;
    if (aether_c_stat(path_at(address), &entry) < 0)
        return errno;
    unsigned permissions = ((unsigned)flags & 7) << 6;
    return (entry.mode & permissions) == permissions ? 0 : EACCES;
}

JNIEXPORT jbyteArray JNICALL DISPATCH(realpath0)(JNIEnv *env, jclass type,
                                                 jlong address) {
    char *path = aether_c_canonical_path(path_at(address), 0);
    if (!path) {
        throw_file_error(env, errno);
        return NULL;
    }
    jbyteArray result = bytes(env, path, strlen(path));
    free(path);
    return result;
}

JNIEXPORT jbyteArray JNICALL DISPATCH(readlink0)(JNIEnv *env, jclass type,
                                                 jlong address) {
    struct device_session tree = {0};
    int status = open_tree(&tree, 0);
    if (status) {
        aether_c_error(status);
        throw_file_error(env, errno);
        return NULL;
    }
    struct tree_info entry;
    jbyteArray result = NULL;
    if (resolve_tree(&tree, path_at(address), false, &entry) < 0) {
        throw_file_error(env, errno);
    } else if ((entry.mode & TREE_KIND) != TREE_LINK) {
        throw_file_error(env, EINVAL);
    } else if (entry.size > INT32_MAX) {
        throw_file_error(env, EOVERFLOW);
    } else {
        char *target = malloc(entry.size ? (size_t)entry.size : 1);
        if (!target) {
            JNU_ThrowOutOfMemoryError(env, NULL);
        } else {
            int64_t memory = tree_map(&tree, entry.id, false);
            if (memory < 0) {
                status = (int)memory;
            } else {
                status = aether_memory_read((aether_handle_t)memory, 0, target,
                                            (size_t)entry.size);
                aether_destroy_handle((aether_handle_t)memory);
            }
            if (status) {
                aether_c_error(status);
                throw_file_error(env, errno);
            } else {
                result = bytes(env, target, (size_t)entry.size);
            }
            free(target);
        }
    }
    device_disconnect(&tree);
    return result;
}

JNIEXPORT jlong JNICALL DISPATCH(opendir0)(JNIEnv *env, jclass type,
                                           jlong address) {
    struct aether_c_directory *directory =
        aether_c_directory_open(path_at(address));
    if (!directory)
        throw_file_error(env, errno);
    return (jlong)(uintptr_t)directory;
}

JNIEXPORT jbyteArray JNICALL DISPATCH(readdir0)(JNIEnv *env, jclass type,
                                                jlong handle) {
    errno = 0;
    const char *name =
        aether_c_directory_read((struct aether_c_directory *)(uintptr_t)handle);
    if (name)
        return bytes(env, name, strlen(name));
    if (errno)
        throw_file_error(env, errno);
    return NULL;
}

JNIEXPORT void JNICALL DISPATCH(closedir)(JNIEnv *env, jclass type,
                                          jlong handle) {
    aether_c_directory_close((struct aether_c_directory *)(uintptr_t)handle);
}

static void change_path(JNIEnv *env, const char *path, bool create,
                        bool directory, jint mode) {
    char *absolute = aether_c_absolute_path(path);
    if (!absolute) {
        throw_file_error(env, errno);
        return;
    }
    struct device_session tree = {0};
    int status = open_tree(&tree, TREE_MUTATE);
    if (!status) {
        status =
            create ? tree_create(&tree, absolute,
                                 TREE_DIRECTORY | ((uint32_t)mode & 0777), NULL)
                   : tree_remove(&tree, absolute, directory);
        device_disconnect(&tree);
    }
    free(absolute);
    if (status) {
        aether_c_error(status);
        int error = errno;
        if (!create && status == AETHER_WRONG_TYPE && !directory)
            error = EISDIR;
        if (!create && status == AETHER_BUSY && directory)
            error = ENOTEMPTY;
        throw_file_error(env, error);
    }
}

JNIEXPORT void JNICALL DISPATCH(mkdir0)(JNIEnv *env, jclass type, jlong address,
                                        jint mode) {
    change_path(env, path_at(address), true, true, mode);
}

JNIEXPORT void JNICALL DISPATCH(unlink0)(JNIEnv *env, jclass type,
                                         jlong address) {
    change_path(env, path_at(address), false, false, 0);
}

JNIEXPORT void JNICALL DISPATCH(rmdir0)(JNIEnv *env, jclass type,
                                        jlong address) {
    change_path(env, path_at(address), false, true, 0);
}

JNIEXPORT void JNICALL DISPATCH(rename0)(JNIEnv *env, jclass type, jlong from,
                                         jlong to) {
    if (rename(path_at(from), path_at(to)) != 0)
        throw_file_error(env, errno);
}

JNIEXPORT void JNICALL DISPATCH(chmod0)(JNIEnv *env, jclass type, jlong address,
                                        jint mode) {
    struct device_session tree = {0};
    int status = open_tree(&tree, TREE_MUTATE);
    if (status) {
        aether_c_error(status);
        throw_file_error(env, errno);
        return;
    }
    struct tree_info info;
    if (resolve_tree(&tree, path_at(address), true, &info) < 0) {
        throw_file_error(env, errno);
    } else {
        status = tree_set_mode(&tree, info.id, (uint32_t)mode & 0777);
        if (status) {
            aether_c_error(status);
            throw_file_error(env, errno);
        }
    }
    device_disconnect(&tree);
}

JNIEXPORT jint JNICALL DISPATCH(read0)(JNIEnv *env, jclass type, jint fd,
                                       jlong buffer, jint size) {
    int64_t count = aether_c_read(fd, (void *)(uintptr_t)buffer, (size_t)size);
    if (count < 0)
        throw_file_error(env, errno);
    return (jint)count;
}

JNIEXPORT jint JNICALL DISPATCH(write0)(JNIEnv *env, jclass type, jint fd,
                                        jlong buffer, jint size) {
    int64_t count = aether_c_write(fd, (void *)(uintptr_t)buffer, (size_t)size);
    if (count < 0)
        throw_file_error(env, errno);
    return (jint)count;
}

JNIEXPORT jbyteArray JNICALL DISPATCH(strerror)(JNIEnv *env, jclass type,
                                                jint error) {
    const char *message = strerror(error);
    return bytes(env, message, strlen(message));
}

JNIEXPORT jboolean JNICALL DISPATCH(fchmodatNoFollowSupported0)(JNIEnv *env,
                                                                jclass type) {
    return JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_sun_nio_fs_AetherFileStore_rootMutable(JNIEnv *env, jclass type) {
    struct device_session tree = {0};
    if (open_tree(&tree, TREE_MUTATE))
        return JNI_FALSE;
    device_disconnect(&tree);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL DISPATCH(fchmod0)(JNIEnv *env, jclass type, jint fd,
                                         jint mode) {
    if (aether_c_set_file_mode(fd, mode) != 0)
        throw_file_error(env, errno);
}

JNIEXPORT void JNICALL DISPATCH(fchown0)(JNIEnv *env, jclass type, jint fd,
                                         jint uid, jint gid) {
    if (uid != 0 || gid != 0)
        throw_file_error(env, ENOTSUP);
}

JNIEXPORT void JNICALL DISPATCH(futimens0)(JNIEnv *env, jclass type, jint fd,
                                           jlong accessed, jlong modified) {
    throw_file_error(env, ENOTSUP);
}

JNIEXPORT void JNICALL DISPATCH(utimensat0)(JNIEnv *env, jclass type, jint fd,
                                            jlong address, jlong accessed,
                                            jlong modified, jint flags) {
    throw_file_error(env, ENOTSUP);
}

JNIEXPORT void JNICALL DISPATCH(link0)(JNIEnv *env, jclass type, jlong source,
                                       jlong target) {
    throw_file_error(env, ENOTSUP);
}

JNIEXPORT void JNICALL DISPATCH(symlink0)(JNIEnv *env, jclass type,
                                          jlong source, jlong target) {
    throw_file_error(env, ENOTSUP);
}

JNIEXPORT void JNICALL Java_sun_nio_fs_UnixFileSystem_bufferedCopy0(
    JNIEnv *env, jclass type, jint destination, jint source, jlong address,
    jint capacity, jlong cancellation) {
    char *buffer = (char *)(uintptr_t)address;
    const volatile int *cancelled =
        (const volatile int *)(uintptr_t)cancellation;
    for (;;) {
        if (cancelled && *cancelled) {
            throw_file_error(env, ECANCELED);
            return;
        }
        int64_t count = aether_c_read(source, buffer, (size_t)capacity);
        if (count == 0)
            return;
        if (count < 0) {
            throw_file_error(env, errno);
            return;
        }
        for (int64_t offset = 0; offset < count;) {
            int64_t written = aether_c_write(destination, buffer + offset,
                                             (size_t)(count - offset));
            if (written <= 0) {
                throw_file_error(env, written == 0 ? EIO : errno);
                return;
            }
            offset += written;
        }
    }
}

JNIEXPORT void JNICALL DISPATCH(statvfs0)(JNIEnv *env, jclass type,
                                          jlong address, jobject attributes) {
    throw_file_error(env, ENOTSUP);
}
