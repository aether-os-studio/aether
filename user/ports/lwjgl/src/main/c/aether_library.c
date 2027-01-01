// SPDX-License-Identifier: BSD-3-Clause

#include "jni.h"

#include <aether-c.h>
#include <aether/exec.h>
#include <aether/library.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void throw_error(JNIEnv *env, const char *type, const char *message) {
    jclass klass = (*env)->FindClass(env, type);
    if (klass != NULL)
        (*env)->ThrowNew(env, klass, message);
}

static char *copy_name(JNIEnv *env, jbyteArray bytes) {
    jsize length = (*env)->GetArrayLength(env, bytes);
    char *name = malloc((size_t)length + 1);
    if (name == NULL) {
        throw_error(env, "java/lang/OutOfMemoryError", "Aether library name");
        return NULL;
    }
    (*env)->GetByteArrayRegion(env, bytes, 0, length, (jbyte *)name);
    if ((*env)->ExceptionCheck(env)) {
        free(name);
        return NULL;
    }
    if (memchr(name, 0, (size_t)length) != NULL) {
        free(name);
        throw_error(env, "java/lang/IllegalArgumentException",
                    "Embedded NUL in library name");
        return NULL;
    }
    name[length] = 0;
    return name;
}

JNIEXPORT jlong JNICALL Java_org_lwjgl_system_aether_AetherLibrary_openNative(
    JNIEnv *env, jclass type, jbyteArray bytes) {
    char *path = copy_name(env, bytes);
    if (path == NULL)
        return 0;
    struct aether_library *library = NULL;
    int status = aether_c_library_open(path, &library);
    free(path);
    if (status != AETHER_OK) {
        char error[80];
        snprintf(error, sizeof(error), "Cannot open Aether shared library (%d)",
                 status);
        throw_error(env, "java/lang/UnsatisfiedLinkError", error);
        return 0;
    }
    return (jlong)(uintptr_t)library;
}

JNIEXPORT jlong JNICALL Java_org_lwjgl_system_aether_AetherLibrary_lookupNative(
    JNIEnv *env, jclass type, jlong handle, jbyteArray bytes) {
    char *name = copy_name(env, bytes);
    if (name == NULL)
        return 0;
    void *address =
        aether_library_find((struct aether_library *)(uintptr_t)handle, name);
    free(name);
    return (jlong)(uintptr_t)address;
}

JNIEXPORT void JNICALL Java_org_lwjgl_system_aether_AetherLibrary_closeNative(
    JNIEnv *env, jclass type, jlong handle) {
    int status =
        aether_c_library_close((struct aether_library *)(uintptr_t)handle);
    if (status != AETHER_OK)
        throw_error(env, "java/lang/IllegalStateException",
                    "Cannot close Aether shared library");
}
