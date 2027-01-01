// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"

#include <aether/info.h>
#include <aether/syscall.h>
#include <stdbool.h>

JNIEXPORT jboolean JNICALL aether_jdk_seed(JNIEnv *env, jbyteArray array) {
    jsize size = (*env)->GetArrayLength(env, array);
    if (size == 0)
        return JNI_TRUE;

    jbyte *data = (*env)->GetByteArrayElements(env, array, NULL);
    if (!data)
        return JNI_FALSE;
    bool filled = true;
    for (jsize offset = 0; offset < size;) {
        jsize length = size - offset;
        if (length > (jsize)AETHER_INFO_RANDOM_MAX)
            length = AETHER_INFO_RANDOM_MAX;
        if (aether_get_kernel_info(AETHER_INFO_RANDOM, 0, data + offset,
                                   (size_t)length) != length) {
            filled = false;
            break;
        }
        offset += length;
    }
    (*env)->ReleaseByteArrayElements(env, array, data, filled ? 0 : JNI_ABORT);
    return filled ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_sun_security_provider_NativeSeedGenerator_fillSeed(JNIEnv *env,
                                                        jclass type,
                                                        jbyteArray array) {
    return aether_jdk_seed(env, array);
}
