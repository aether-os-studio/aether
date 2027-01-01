// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"
#include "jni_util.h"

#include <aether-c.h>
#include <aether/exec.h>
#include <aether/tree.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>

JNIEXPORT jintArray JNICALL
Java_java_util_prefs_FileSystemPreferences_lockFile0(JNIEnv *env, jclass type,
                                                     jstring file, jint mode,
                                                     jboolean shared) {
    jintArray array = (*env)->NewIntArray(env, 2);
    if (array == NULL)
        return NULL;
    const char *path = JNU_GetStringPlatformChars(env, file, NULL);
    if (path == NULL)
        return NULL;
    int flags = shared ? AETHER_FILE_READ_ONLY
                       : AETHER_FILE_READ_WRITE | AETHER_FILE_CREATE;
    int index = aether_c_open(path, flags, (unsigned)mode);
    jint result[2] = {0, index < 0 ? errno : 0};
    JNU_ReleaseStringPlatformChars(env, file, path);

    if (index == INT_MAX) {
        result[1] = EOVERFLOW;
        aether_c_close(index);
    } else if (index >= 0) {
        if (aether_c_file_lock(index, 0, UINT64_MAX, shared, 0) == 0) {
            result[0] = index + 1;
        } else {
            result[1] = errno;
            aether_c_close(index);
        }
    }
    (*env)->SetIntArrayRegion(env, array, 0, 2, result);
    if (result[0] != 0 && (*env)->ExceptionCheck(env))
        aether_c_close(index);
    return array;
}

JNIEXPORT jint JNICALL Java_java_util_prefs_FileSystemPreferences_unlockFile0(
    JNIEnv *env, jclass type, jint handle) {
    if (handle <= 0)
        return EBADF;
    int index = handle - 1;
    int status = aether_c_file_unlock(index, 0, UINT64_MAX) == 0 ? 0 : errno;
    if (aether_c_close(index) < 0 && status == 0)
        status = errno;
    return status;
}

JNIEXPORT jint JNICALL Java_java_util_prefs_FileSystemPreferences_chmod(
    JNIEnv *env, jclass type, jstring file, jint mode) {
    const char *path = JNU_GetStringPlatformChars(env, file, NULL);
    if (path == NULL)
        return ENOMEM;
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    int status = AETHER_BAD_HANDLE;
    if (boot != NULL) {
        struct device_session tree;
        status = tree_connect(&tree, boot->endpoint, "fs/root", TREE_MUTATE);
        if (status == AETHER_OK) {
            struct tree_info info;
            status = tree_lookup(&tree, path, true, &info);
            if (status == AETHER_OK)
                status = tree_set_mode(&tree, info.id, (uint32_t)mode);
            device_disconnect(&tree);
        }
    }
    JNU_ReleaseStringPlatformChars(env, file, path);
    return aether_c_error(status) == 0 ? 0 : errno;
}
