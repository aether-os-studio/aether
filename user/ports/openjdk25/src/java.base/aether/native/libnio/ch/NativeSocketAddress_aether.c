// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "aether_net_jni.h"
#include "jni_util.h"

#include <stddef.h>

#define ADDRESS_NATIVE(method) Java_sun_nio_ch_NativeSocketAddress_##method

JNIEXPORT jint JNICALL ADDRESS_NATIVE(AFINET)(JNIEnv *env, jclass type) {
    return AETHER_INET4;
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(AFINET6)(JNIEnv *env, jclass type) {
    return AETHER_INET6;
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(sizeofSockAddr4)(JNIEnv *env,
                                                       jclass type) {
    return sizeof(struct aether_net_address);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(sizeofSockAddr6)(JNIEnv *env,
                                                       jclass type) {
    return sizeof(struct aether_net_address);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(sizeofFamily)(JNIEnv *env, jclass type) {
    return sizeof(((struct aether_net_address *)0)->family);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(offsetFamily)(JNIEnv *env, jclass type) {
    return offsetof(struct aether_net_address, family);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(offsetSin4Port)(JNIEnv *env,
                                                      jclass type) {
    return offsetof(struct aether_net_address, port);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(offsetSin6Port)(JNIEnv *env,
                                                      jclass type) {
    return offsetof(struct aether_net_address, port);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(offsetSin4Addr)(JNIEnv *env,
                                                      jclass type) {
    return offsetof(struct aether_net_address, bytes);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(offsetSin6Addr)(JNIEnv *env,
                                                      jclass type) {
    return offsetof(struct aether_net_address, bytes);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(offsetSin6ScopeId)(JNIEnv *env,
                                                         jclass type) {
    return offsetof(struct aether_net_address, scope);
}

JNIEXPORT jint JNICALL ADDRESS_NATIVE(offsetSin6FlowInfo)(JNIEnv *env,
                                                          jclass type) {
    return -1;
}
