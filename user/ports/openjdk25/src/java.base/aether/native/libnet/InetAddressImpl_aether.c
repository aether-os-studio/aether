// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"

#include <stdlib.h>

static jstring local_name(JNIEnv *env) {
    const char *host = getenv("HOSTNAME");
    return (*env)->NewStringUTF(env, host && host[0] ? host : "localhost");
}

JNIEXPORT jstring JNICALL
Java_java_net_Inet4AddressImpl_getLocalHostName(JNIEnv *env, jobject self) {
    return local_name(env);
}

JNIEXPORT jstring JNICALL
Java_java_net_Inet6AddressImpl_getLocalHostName(JNIEnv *env, jobject self) {
    return local_name(env);
}

JNIEXPORT jboolean JNICALL
Java_sun_net_spi_DefaultProxySelector_init(JNIEnv *env, jclass type) {
    // Proxy properties are handled in Java. Aether exposes no system proxy.
    return JNI_FALSE;
}
