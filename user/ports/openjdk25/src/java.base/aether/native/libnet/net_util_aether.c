// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "net_util.h"

static jboolean ipv6 = JNI_TRUE;

JNIEXPORT jint JNICALL DEF_JNI_OnLoad(JavaVM *vm, void *reserved) {
    JNIEnv *env;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_2) != JNI_OK)
        return JNI_EVERSION;

    jclass type = (*env)->FindClass(env, "java/lang/Boolean");
    if (!type)
        return JNI_ERR;
    jmethodID get = (*env)->GetStaticMethodID(env, type, "getBoolean",
                                              "(Ljava/lang/String;)Z");
    if (!get)
        return JNI_ERR;
    jstring name = (*env)->NewStringUTF(env, "java.net.preferIPv4Stack");
    if (!name)
        return JNI_ERR;
    ipv6 = !(*env)->CallStaticBooleanMethod(env, type, get, name);
    return (*env)->ExceptionCheck(env) ? JNI_ERR : JNI_VERSION_1_2;
}

JNIEXPORT jint JNICALL ipv4_available(void) { return JNI_TRUE; }
JNIEXPORT jint JNICALL ipv6_available(void) { return ipv6; }
JNIEXPORT jint JNICALL reuseport_available(void) { return JNI_FALSE; }
