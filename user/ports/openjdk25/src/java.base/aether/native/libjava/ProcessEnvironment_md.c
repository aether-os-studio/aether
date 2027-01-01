// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"
#include "jni_util.h"

#include <aether/boot.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

static bool set_bytes(JNIEnv *env, jobjectArray array, jsize index,
                      const char *data, size_t length) {
    if (length > INT32_MAX) {
        JNU_ThrowOutOfMemoryError(
            env, "Aether environment entry exceeds a Java array");
        return false;
    }
    jbyteArray bytes = (*env)->NewByteArray(env, (jsize)length);
    if (!bytes)
        return false;
    if (length)
        (*env)->SetByteArrayRegion(env, bytes, 0, (jsize)length,
                                   (const jbyte *)data);
    (*env)->SetObjectArrayElement(env, array, index, bytes);
    (*env)->DeleteLocalRef(env, bytes);
    return !(*env)->ExceptionCheck(env);
}

JNIEXPORT jobjectArray JNICALL
Java_java_lang_ProcessEnvironment_environ(JNIEnv *env, jclass type) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    const char *const *entries =
        boot ? (const char *const *)(uintptr_t)boot->envp : NULL;
    uint32_t length = boot ? boot->environment_count : 0;
    jsize count = 0;
    for (uint32_t i = 0; i < length; ++i) {
        if (strchr(entries[i], '=')) {
            if (count > INT32_MAX - 2) {
                JNU_ThrowOutOfMemoryError(
                    env, "Aether environment exceeds a Java array");
                return NULL;
            }
            count += 2;
        }
    }
    jclass bytes = (*env)->FindClass(env, "[B");
    if (!bytes)
        return NULL;
    jobjectArray result = (*env)->NewObjectArray(env, count, bytes, NULL);
    if (!result)
        return NULL;
    jsize index = 0;
    for (uint32_t i = 0; i < length; ++i) {
        const char *entry = entries[i];
        const char *equals = strchr(entry, '=');
        if (!equals)
            continue;
        if (!set_bytes(env, result, index++, entry, (size_t)(equals - entry)) ||
            !set_bytes(env, result, index++, equals + 1, strlen(equals + 1)))
            return NULL;
    }
    return result;
}
