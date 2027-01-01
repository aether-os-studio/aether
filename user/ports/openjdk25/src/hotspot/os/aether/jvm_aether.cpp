// SPDX-License-Identifier: GPL-2.0-only

#include "jvm.h"

// Aether exposes interrupt and fault gates, without a process signal table.
// Report the unsupported operations through the JNI signal API's error values.
JNIEXPORT void *JNICALL JVM_RegisterSignal(jint, void *) {
    return reinterpret_cast<void *>(static_cast<intptr_t>(-1));
}

JNIEXPORT jboolean JNICALL JVM_RaiseSignal(jint) { return JNI_FALSE; }
