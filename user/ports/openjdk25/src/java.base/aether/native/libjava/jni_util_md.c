// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni_util.h"

#include <aether-c.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

void *getProcessHandle(void) { return aether_c_startup_library(); }

jstring getLastErrorString(JNIEnv *env) {
    int error = errno;
    return error ? (*env)->NewStringUTF(env, strerror(error)) : NULL;
}

JNIEXPORT int JNICALL getErrorString(int error, char *buffer, size_t size) {
    if (error == 0 || size == 0)
        return 0;
    int length = snprintf(buffer, size, "%s", strerror(error));
    return length < 0 || (size_t)length >= size ? ERANGE : 0;
}
