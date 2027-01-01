// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "java_io_FileSystem.h"
#include "java_io_UnixFileSystem.h"
#include "io_util.h"

#include <aether/syscall.h>
#include <aether/tree.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static jfieldID path_id;

JNIEXPORT void JNICALL Java_java_io_UnixFileSystem_initIDs(JNIEnv *env,
                                                           jclass type) {
    jclass file = (*env)->FindClass(env, "java/io/File");
    if (file)
        path_id = (*env)->GetFieldID(env, file, "path", "Ljava/lang/String;");
}

JNIEXPORT jstring JNICALL Java_java_io_UnixFileSystem_canonicalize0(
    JNIEnv *env, jobject self, jstring name) {
    jstring result = NULL;
    WITH_PLATFORM_STRING(env, name, path) {
        char *canonical = aether_c_canonical_path(path, 1);
        if (canonical) {
            result = JNU_NewStringPlatform(env, canonical);
            free(canonical);
        } else {
            JNU_ThrowIOExceptionWithLastError(env, "Cannot resolve path");
        }
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

JNIEXPORT jint JNICALL Java_java_io_UnixFileSystem_getBooleanAttributes0(
    JNIEnv *env, jobject self, jobject file) {
    jint result = 0;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        struct aether_c_file_info entry;
        if (aether_c_stat(path, &entry) == 0) {
            result = java_io_FileSystem_BA_EXISTS;
            if ((entry.mode & TREE_KIND) == TREE_REGULAR)
                result |= java_io_FileSystem_BA_REGULAR;
            if ((entry.mode & TREE_KIND) == TREE_DIRECTORY)
                result |= java_io_FileSystem_BA_DIRECTORY;
        }
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

static unsigned access_mode(jint access, bool owner) {
    switch (access) {
    case java_io_FileSystem_ACCESS_READ:
        return owner ? 0400 : 0444;
    case java_io_FileSystem_ACCESS_WRITE:
        return owner ? 0200 : 0222;
    case java_io_FileSystem_ACCESS_EXECUTE:
        return owner ? 0100 : 0111;
    default:
        return 0;
    }
}

JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_checkAccess0(
    JNIEnv *env, jobject self, jobject file, jint access) {
    jboolean result = JNI_FALSE;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        struct aether_c_file_info entry;
        if (aether_c_stat(path, &entry) == 0)
            result = (entry.mode & access_mode(access, true)) != 0;
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

JNIEXPORT jlong JNICALL Java_java_io_UnixFileSystem_getLastModifiedTime0(
    JNIEnv *env, jobject self, jobject file) {
    jlong result = 0;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        struct aether_c_file_info entry;
        if (aether_c_stat(path, &entry) == 0 &&
            entry.modified <= INT64_MAX / 1000)
            result = (jlong)(entry.modified * 1000);
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

JNIEXPORT jlong JNICALL Java_java_io_UnixFileSystem_getLength0(JNIEnv *env,
                                                               jobject self,
                                                               jobject file) {
    jlong result = 0;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        struct aether_c_file_info entry;
        if (aether_c_stat(path, &entry) == 0 && entry.size <= INT64_MAX)
            result = (jlong)entry.size;
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

static bool change_mode(const char *path, unsigned enable, unsigned disable) {
    char *absolute = aether_c_absolute_path(path);
    if (!absolute)
        return false;
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    struct device_session tree = {0};
    int status = tree_connect(&tree, boot->endpoint, "fs/root", TREE_MUTATE);
    if (!status) {
        struct tree_info entry;
        status = tree_lookup(&tree, absolute, true, &entry);
        if (!status)
            status =
                tree_set_mode(&tree, entry.id,
                              ((entry.mode & ~TREE_KIND) | enable) & ~disable);
        device_disconnect(&tree);
    }
    free(absolute);
    return status == AETHER_OK;
}

JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_setPermission0(
    JNIEnv *env, jobject self, jobject file, jint access, jboolean enable,
    jboolean owner) {
    jboolean result = JNI_FALSE;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        unsigned mode = access_mode(access, owner);
        if (mode)
            result = change_mode(path, enable ? mode : 0, enable ? 0 : mode);
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_setReadOnly0(
    JNIEnv *env, jobject self, jobject file) {
    jboolean result = JNI_FALSE;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        result = change_mode(path, 0, 0222);
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_createFileExclusively0(
    JNIEnv *env, jobject self, jstring name) {
    jboolean result = JNI_FALSE;
    WITH_PLATFORM_STRING(env, name, path) {
        int file = aether_c_open(path,
                                 AETHER_FILE_CREATE | AETHER_FILE_EXCLUSIVE |
                                     AETHER_FILE_WRITE_ONLY,
                                 0666);
        if (file >= 0) {
            result = aether_c_close(file) == 0;
        } else if (errno != EEXIST) {
            JNU_ThrowIOExceptionWithLastError(env, "Cannot create file");
        }
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_delete0(JNIEnv *env,
                                                               jobject self,
                                                               jobject file) {
    jboolean result = JNI_FALSE;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        result = remove(path) == 0;
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_rename0(
    JNIEnv *env, jobject self, jobject source, jobject destination) {
    jboolean result = JNI_FALSE;
    WITH_FIELD_PLATFORM_STRING(env, source, path_id, from) {
        WITH_FIELD_PLATFORM_STRING(env, destination, path_id, to) {
            result = rename(from, to) == 0;
        }
        END_PLATFORM_STRING(env, to);
    }
    END_PLATFORM_STRING(env, from);
    return result;
}

JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_createDirectory0(
    JNIEnv *env, jobject self, jobject file) {
    jboolean result = JNI_FALSE;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        char *absolute = aether_c_absolute_path(path);
        if (absolute) {
            const struct aether_bootstrap *boot = aether_entry_bootstrap();
            struct device_session tree = {0};
            if (tree_connect(&tree, boot->endpoint, "fs/root", TREE_MUTATE) ==
                AETHER_OK) {
                result = tree_create(&tree, absolute, TREE_DIRECTORY | 0777,
                                     NULL) == AETHER_OK;
                device_disconnect(&tree);
            }
            free(absolute);
        }
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

struct name_entry {
    struct name_entry *next;
    char name[];
};

static jobjectArray directory_list(JNIEnv *env, const char *path) {
    struct aether_c_directory *directory = aether_c_directory_open(path);
    if (!directory)
        return NULL;
    struct name_entry *head = NULL, **tail = &head;
    jsize count = 0;
    jobjectArray array = NULL;
    errno = 0;
    for (const char *name; (name = aether_c_directory_read(directory));) {
        size_t length = strlen(name) + 1;
        struct name_entry *entry =
            count < INT_MAX && length <= SIZE_MAX - sizeof(*entry)
                ? malloc(sizeof(*entry) + length)
                : NULL;
        if (!entry) {
            JNU_ThrowOutOfMemoryError(env, "directory entries");
            break;
        }
        memcpy(entry->name, name, length);
        entry->next = NULL;
        *tail = entry;
        tail = &entry->next;
        ++count;
    }
    int error = errno;
    aether_c_directory_close(directory);
    if (!error && !(*env)->ExceptionCheck(env)) {
        jclass string = JNU_ClassString(env);
        if (string)
            array = (*env)->NewObjectArray(env, count, string, NULL);
    }
    for (jsize index = 0; head; ++index) {
        struct name_entry *entry = head;
        head = entry->next;
        if (array && !(*env)->ExceptionCheck(env)) {
            jstring name = JNU_NewStringPlatform(env, entry->name);
            if (name) {
                (*env)->SetObjectArrayElement(env, array, index, name);
                (*env)->DeleteLocalRef(env, name);
            }
        }
        free(entry);
    }
    return array;
}

JNIEXPORT jobjectArray JNICALL Java_java_io_UnixFileSystem_list0(JNIEnv *env,
                                                                 jobject self,
                                                                 jobject file) {
    jobjectArray result = NULL;
    WITH_FIELD_PLATFORM_STRING(env, file, path_id, path) {
        result = directory_list(env, path);
    }
    END_PLATFORM_STRING(env, path);
    return result;
}

// The filesystem service does not currently advertise these operations.
JNIEXPORT jboolean JNICALL Java_java_io_UnixFileSystem_setLastModifiedTime0(
    JNIEnv *env, jobject self, jobject file, jlong time) {
    return JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_java_io_UnixFileSystem_getSpace0(JNIEnv *env,
                                                              jobject self,
                                                              jobject file,
                                                              jint kind) {
    return 0;
}

JNIEXPORT jlong JNICALL Java_java_io_UnixFileSystem_getNameMax0(JNIEnv *env,
                                                                jobject self,
                                                                jstring path) {
    return INT_MAX;
}
