// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "java_io_FileDescriptor.h"
#include "java_io_FileCleanable.h"
#include "io_util_md.h"
#include "io_util.h"

jfieldID IO_fd_fdID;
jfieldID IO_append_fdID;

JNIEXPORT void JNICALL Java_java_io_FileDescriptor_initIDs(JNIEnv *env,
                                                           jclass type) {
    CHECK_NULL(IO_fd_fdID = (*env)->GetFieldID(env, type, "fd", "I"));
    CHECK_NULL(IO_append_fdID = (*env)->GetFieldID(env, type, "append", "Z"));
}

JNIEXPORT void JNICALL Java_java_io_FileDescriptor_sync0(JNIEnv *env,
                                                         jobject descriptor) {
    if (aether_c_sync(THIS_FD(descriptor)) < 0)
        JNU_ThrowByName(env, "java/io/SyncFailedException", "Sync failed");
}

JNIEXPORT jlong JNICALL Java_java_io_FileDescriptor_getHandle(JNIEnv *env,
                                                              jclass type,
                                                              jint file) {
    return -1;
}

JNIEXPORT jboolean JNICALL Java_java_io_FileDescriptor_getAppend(JNIEnv *env,
                                                                 jclass type,
                                                                 jint file) {
    return aether_c_is_append(file) > 0;
}

JNIEXPORT void JNICALL Java_java_io_FileDescriptor_close0(JNIEnv *env,
                                                          jobject descriptor) {
    fileDescriptorClose(env, descriptor);
}

JNIEXPORT void JNICALL Java_java_io_FileCleanable_cleanupClose0(JNIEnv *env,
                                                                jclass type,
                                                                jint file,
                                                                jlong unused) {
    if (file != -1 && aether_c_close(file) < 0)
        JNU_ThrowIOExceptionWithLastError(env, "Close failed");
}
