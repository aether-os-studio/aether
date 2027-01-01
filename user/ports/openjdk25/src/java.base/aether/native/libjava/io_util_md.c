// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "io_util_md.h"
#include "io_util.h"
#include "jni_util.h"

FD getFD(JNIEnv *env, jobject object, jfieldID field) {
    jobject descriptor = (*env)->GetObjectField(env, object, field);
    return descriptor ? THIS_FD(descriptor) : -1;
}

void fileOpen(JNIEnv *env, jobject object, jstring path, jfieldID field,
              int flags) {
    jobject descriptor = (*env)->GetObjectField(env, object, field);
    if (!descriptor) {
        if (!(*env)->ExceptionCheck(env))
            JNU_ThrowIOException(env, "Missing file descriptor");
        return;
    }
    WITH_PLATFORM_STRING(env, path, filename) {
        FD file = aether_c_open(filename, flags, 0666);
        if (file < 0) {
            throwFileNotFoundException(env, path);
        } else {
            (*env)->SetIntField(env, descriptor, IO_fd_fdID, file);
            (*env)->SetBooleanField(env, descriptor, IO_append_fdID,
                                    (flags & O_APPEND) != 0);
        }
    }
    END_PLATFORM_STRING(env, filename);
}

void fileDescriptorClose(JNIEnv *env, jobject descriptor) {
    FD file = THIS_FD(descriptor);
    if (file < 0 || (*env)->ExceptionCheck(env))
        return;
    (*env)->SetIntField(env, descriptor, IO_fd_fdID, -1);
    if (!(*env)->ExceptionCheck(env) && aether_c_close(file) < 0)
        JNU_ThrowIOExceptionWithLastError(env, "Close failed");
}

jint handleAvailable(FD file, jlong *bytes) {
    const int64_t available = aether_c_available(file);
    if (available < 0)
        return 0;
    *bytes = available;
    return 1;
}

jint handleSetLength(FD file, jlong length) {
    return length < 0 ? aether_c_error(AETHER_INVALID)
                      : aether_c_resize(file, (uint64_t)length);
}

jboolean handleIsRegularFile(JNIEnv *env, FD file) {
    int regular = aether_c_regular_file(file);
    if (regular < 0)
        JNU_ThrowIOExceptionWithLastError(env, "Cannot describe file");
    return regular > 0;
}
