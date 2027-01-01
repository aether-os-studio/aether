// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"
#include "jni_util.h"

JNIEXPORT JavaVM *jvm;

JNIEXPORT jboolean JNICALL AWTIsHeadless(void) { return JNI_TRUE; }

jint AWT_OnLoad(JavaVM *vm, void *reserved) {
    JNIEnv *env;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_2) != JNI_OK)
        return JNI_EVERSION;
    jvm = vm;
    jstring name = (*env)->NewStringUTF(env, "awt_headless");
    if (!name)
        return JNI_ERR;
    JNU_CallStaticMethodByName(env, NULL, "jdk/internal/loader/BootLoader",
                               "loadLibrary", "(Ljava/lang/String;)V", name);
    return (*env)->ExceptionCheck(env) ? JNI_ERR : JNI_VERSION_1_2;
}

JNIEXPORT jint JNICALL DEF_JNI_OnLoad(JavaVM *vm, void *reserved) {
    return AWT_OnLoad(vm, reserved);
}
