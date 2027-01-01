// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"
#include <aether/exec.h>

JNIEXPORT jlong JNICALL Java_jdk_internal_foreign_SystemLookup_findAetherSymbol(
    JNIEnv *env, jclass type, jstring symbol) {
    const char *name = (*env)->GetStringUTFChars(env, symbol, NULL);
    if (!name)
        return 0;
    void *address = aether_startup_symbol(name);
    (*env)->ReleaseStringUTFChars(env, symbol, name);
    return (jlong)(uintptr_t)address;
}
