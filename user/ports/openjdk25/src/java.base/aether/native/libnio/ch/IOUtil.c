// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"
#include "aether-c.h"
#include "jni_util.h"
#include "sun_nio_ch_IOStatus.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>

static jfieldID fd_id;

jint fdval(JNIEnv *env, jobject fd) {
    return (*env)->GetIntField(env, fd, fd_id);
}

JNIEXPORT void JNICALL Java_sun_nio_ch_IOUtil_initIDs(JNIEnv *env,
                                                      jclass type) {
    jclass descriptor = (*env)->FindClass(env, "java/io/FileDescriptor");
    if (descriptor)
        fd_id = (*env)->GetFieldID(env, descriptor, "fd", "I");
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_IOUtil_fdVal(JNIEnv *env, jclass type,
                                                    jobject fd) {
    return fdval(env, fd);
}

JNIEXPORT void JNICALL Java_sun_nio_ch_IOUtil_setfdVal(JNIEnv *env, jclass type,
                                                       jobject fd, jint index) {
    (*env)->SetIntField(env, fd, fd_id, index);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_IOUtil_fdLimit(JNIEnv *env,
                                                      jclass type) {
    return INT_MAX;
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_IOUtil_iovMax(JNIEnv *env, jclass type) {
    return INT_MAX;
}

JNIEXPORT jlong JNICALL Java_sun_nio_ch_IOUtil_writevMax(JNIEnv *env,
                                                         jclass type) {
    return INT64_MAX;
}

JNIEXPORT jboolean JNICALL aether_jdk_seed(JNIEnv *env, jbyteArray array);

JNIEXPORT jboolean JNICALL
Java_sun_nio_ch_IOUtil_randomBytes(JNIEnv *env, jclass type, jbyteArray array) {
    return aether_jdk_seed(env, array);
}

JNIEXPORT jlong JNICALL Java_sun_nio_ch_IOUtil_makePipe(JNIEnv *env,
                                                        jclass type,
                                                        jboolean blocking) {
    int endpoints[2];
    if (aether_c_pipe(endpoints, blocking) < 0) {
        JNU_ThrowIOExceptionWithLastError(env, "Aether pipe creation failed");
        return -1;
    }
    return (jlong)(((uint64_t)(uint32_t)endpoints[0] << 32) |
                   (uint32_t)endpoints[1]);
}

JNIEXPORT void JNICALL Java_sun_nio_ch_IOUtil_configureBlocking(
    JNIEnv *env, jclass type, jobject fd, jboolean blocking) {
    if (aether_c_set_blocking(fdval(env, fd), blocking) < 0)
        JNU_ThrowIOExceptionWithLastError(env,
                                          "Aether blocking mode change failed");
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_IOUtil_write1(JNIEnv *env, jclass type,
                                                     jint index, jbyte value) {
    if (aether_c_write(index, &value, 1) == 1)
        return 1;
    if (errno == EINTR)
        return sun_nio_ch_IOStatus_INTERRUPTED;
    if (errno == EAGAIN)
        return sun_nio_ch_IOStatus_UNAVAILABLE;
    JNU_ThrowIOExceptionWithLastError(env, "Aether pipe write failed");
    return sun_nio_ch_IOStatus_THROWN;
}

JNIEXPORT jboolean JNICALL Java_sun_nio_ch_IOUtil_drain(JNIEnv *env,
                                                        jclass type,
                                                        jint index) {
    unsigned char buffer[sizeof(uint64_t)];
    jboolean drained = JNI_FALSE;
    for (;;) {
        int64_t read = aether_c_read(index, buffer, sizeof(buffer));
        if (read > 0)
            drained = JNI_TRUE;
        else if (read == 0 || errno == EAGAIN)
            return drained;
        else if (errno != EINTR) {
            JNU_ThrowIOExceptionWithLastError(env, "Aether pipe drain failed");
            return JNI_FALSE;
        }
    }
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_IOUtil_drain1(JNIEnv *env, jclass type,
                                                     jint index) {
    unsigned char byte;
    int64_t result = aether_c_read(index, &byte, 1);
    if (result >= 0 || errno == EAGAIN)
        return result > 0 ? 1 : 0;
    if (errno == EINTR)
        return sun_nio_ch_IOStatus_INTERRUPTED;
    JNU_ThrowIOExceptionWithLastError(env, "Aether pipe drain failed");
    return sun_nio_ch_IOStatus_THROWN;
}

void setfdval(JNIEnv *env, jobject fd, jint index) {
    (*env)->SetIntField(env, fd, fd_id, index);
}
