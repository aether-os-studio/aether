// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "aether-c.h"
#include "../aether-mapped-file.h"
#include "jni.h"
#include "jni_util.h"
#include "sun_nio_ch_IOStatus.h"

#include <aether/syscall.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>

#define DISPATCH(name) Java_sun_nio_ch_UnixFileDispatcherImpl_##name

jint fdval(JNIEnv *env, jobject fd);

static jlong io_result(JNIEnv *env, int64_t count, bool reading) {
    if (count > 0 || (count == 0 && !reading))
        return count;
    if (count == 0)
        return sun_nio_ch_IOStatus_EOF;
    if (errno == EINTR)
        return sun_nio_ch_IOStatus_INTERRUPTED;
    if (errno == EAGAIN)
        return sun_nio_ch_IOStatus_UNAVAILABLE;
    JNU_ThrowIOExceptionWithLastError(env, "Aether file transfer failed");
    return sun_nio_ch_IOStatus_THROWN;
}

static jlong file_result(JNIEnv *env, int64_t result) {
    if (result < 0)
        JNU_ThrowIOExceptionWithLastError(env, "Aether file operation failed");
    return result;
}

JNIEXPORT jint JNICALL DISPATCH(read0)(JNIEnv *env, jclass type, jobject fd,
                                       jlong address, jint length) {
    return (jint)io_result(
        env, aether_c_read(fdval(env, fd), (void *)(uintptr_t)address, length),
        length != 0);
}

JNIEXPORT jint JNICALL DISPATCH(pread0)(JNIEnv *env, jclass type, jobject fd,
                                        jlong address, jint length, jlong at) {
    return (jint)io_result(env,
                           aether_c_read_at(fdval(env, fd),
                                            (void *)(uintptr_t)address, length,
                                            (uint64_t)at),
                           length != 0);
}

JNIEXPORT jint JNICALL DISPATCH(write0)(JNIEnv *env, jclass type, jobject fd,
                                        jlong address, jint length) {
    return (jint)io_result(env,
                           aether_c_write(fdval(env, fd),
                                          (const void *)(uintptr_t)address,
                                          length),
                           false);
}

JNIEXPORT jint JNICALL DISPATCH(pwrite0)(JNIEnv *env, jclass type, jobject fd,
                                         jlong address, jint length, jlong at) {
    return (jint)io_result(env,
                           aether_c_write_at(fdval(env, fd),
                                             (const void *)(uintptr_t)address,
                                             length, (uint64_t)at),
                           false);
}

JNIEXPORT jlong JNICALL DISPATCH(readv0)(JNIEnv *env, jclass type, jobject fd,
                                         jlong address, jint count) {
    return io_result(env,
                     aether_c_transfer_vector(
                         fdval(env, fd),
                         (const struct aether_c_io_vector *)(uintptr_t)address,
                         count, false),
                     count != 0);
}

JNIEXPORT jlong JNICALL DISPATCH(writev0)(JNIEnv *env, jclass type, jobject fd,
                                          jlong address, jint count) {
    return io_result(env,
                     aether_c_transfer_vector(
                         fdval(env, fd),
                         (const struct aether_c_io_vector *)(uintptr_t)address,
                         count, true),
                     false);
}

JNIEXPORT jlong JNICALL DISPATCH(seek0)(JNIEnv *env, jclass type, jobject fd,
                                        jlong offset) {
    return file_result(env,
                       aether_c_seek(fdval(env, fd), offset == -1 ? 0 : offset,
                                     offset == -1 ? SEEK_CUR : SEEK_SET));
}

JNIEXPORT jint JNICALL DISPATCH(force0)(JNIEnv *env, jclass type, jobject fd,
                                        jboolean metadata) {
    return (jint)file_result(env, aether_c_sync(fdval(env, fd)));
}

JNIEXPORT jint JNICALL DISPATCH(truncate0)(JNIEnv *env, jclass type, jobject fd,
                                           jlong size) {
    return (jint)file_result(env,
                             aether_c_resize(fdval(env, fd), (uint64_t)size));
}

JNIEXPORT jlong JNICALL DISPATCH(size0)(JNIEnv *env, jclass type, jobject fd) {
    return file_result(env, aether_c_file_size(fdval(env, fd)));
}

JNIEXPORT jint JNICALL DISPATCH(available0)(JNIEnv *env, jclass type,
                                            jobject fd) {
    jlong available = file_result(env, aether_c_available(fdval(env, fd)));
    return available > INT_MAX ? INT_MAX : (jint)available;
}

JNIEXPORT jboolean JNICALL DISPATCH(isOther0)(JNIEnv *env, jclass type,
                                              jobject fd) {
    return file_result(env, aether_c_regular_file(fdval(env, fd))) == 0;
}

JNIEXPORT void JNICALL DISPATCH(closeIntFD)(JNIEnv *env, jclass type, jint fd) {
    file_result(env, aether_c_close(fd));
}

JNIEXPORT jlong JNICALL DISPATCH(allocationGranularity0)(JNIEnv *env,
                                                         jclass type) {
    return AETHER_PAGE_SIZE;
}

JNIEXPORT jlong JNICALL DISPATCH(map0)(JNIEnv *env, jclass type, jobject fd,
                                       jint mode, jlong at, jlong size,
                                       jboolean sync) {
    enum { MAP_READ_ONLY, MAP_READ_WRITE, MAP_PRIVATE };
    if (sync || mode < MAP_READ_ONLY || mode > MAP_PRIVATE) {
        JNU_ThrowIOException(env, "Unsupported Aether file mapping mode");
        return sun_nio_ch_IOStatus_THROWN;
    }
    int index = fdval(env, fd);
    void *address =
        mode == MAP_READ_WRITE
            ? aether_java_map_shared_file(index, (uint64_t)at, (size_t)size)
            : aether_c_map_file(index, (uint64_t)at, NULL, (size_t)size,
                                mode == MAP_PRIVATE, false,
                                mode == MAP_READ_ONLY, false);
    if (!address) {
        JNU_ThrowIOExceptionWithLastError(env, "Aether file mapping failed");
        return sun_nio_ch_IOStatus_THROWN;
    }
    return (jlong)(uintptr_t)address;
}

JNIEXPORT jint JNICALL DISPATCH(unmap0)(JNIEnv *env, jclass type, jlong address,
                                        jlong size) {
    if (size < 0 || (uint64_t)size > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return AETHER_INVALID;
    size_t length =
        ((size_t)size + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
    return aether_java_unmap_file((uintptr_t)address, length);
}

JNIEXPORT jint JNICALL DISPATCH(lock0)(JNIEnv *env, jclass type, jobject fd,
                                       jboolean blocking, jlong at, jlong size,
                                       jboolean shared) {
    enum { NO_LOCK = -1, LOCKED = 0, INTERRUPTED = 2 };
    if (aether_c_file_lock(fdval(env, fd), (uint64_t)at, (uint64_t)size, shared,
                           blocking) == 0)
        return LOCKED;
    if (errno == EAGAIN)
        return NO_LOCK;
    if (errno == EINTR)
        return INTERRUPTED;
    JNU_ThrowIOExceptionWithLastError(env, "Cannot acquire Aether file lock");
    return sun_nio_ch_IOStatus_THROWN;
}

JNIEXPORT void JNICALL DISPATCH(release0)(JNIEnv *env, jclass type, jobject fd,
                                          jlong at, jlong size) {
    if (aether_c_file_unlock(fdval(env, fd), (uint64_t)at, (uint64_t)size) < 0)
        JNU_ThrowIOExceptionWithLastError(env,
                                          "Cannot release Aether file lock");
}

JNIEXPORT jint JNICALL DISPATCH(setDirect0)(JNIEnv *env, jclass type,
                                            jobject fd) {
    JNU_ThrowIOException(env, "The Aether file tree offers no direct I/O mode");
    return sun_nio_ch_IOStatus_THROWN;
}

JNIEXPORT void JNICALL Java_sun_nio_ch_FileKey_init(JNIEnv *env, jclass type,
                                                    jobject fd,
                                                    jlongArray key) {
    struct aether_c_file_info entry;
    if (file_result(env, aether_c_describe_file(fdval(env, fd), &entry)) < 0)
        return;
    jlong identity[] = {0, entry.inode};
    (*env)->SetLongArrayRegion(env, key, 0, 2, identity);
}

JNIEXPORT void JNICALL Java_sun_nio_ch_UnixDispatcher_init(JNIEnv *env,
                                                           jclass type) {}

JNIEXPORT void JNICALL Java_sun_nio_ch_UnixDispatcher_close0(JNIEnv *env,
                                                             jclass type,
                                                             jobject fd) {
    int index = fdval(env, fd);
    if (index >= 0)
        file_result(env, aether_c_close(index));
}

JNIEXPORT void JNICALL Java_sun_nio_ch_UnixDispatcher_preClose0(JNIEnv *env,
                                                                jclass type,
                                                                jobject fd) {
    file_result(env, aether_c_preclose(fdval(env, fd)));
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_SocketDispatcher_read0(
    JNIEnv *env, jclass type, jobject fd, jlong address, jint length) {
    return DISPATCH(read0)(env, type, fd, address, length);
}

JNIEXPORT jlong JNICALL Java_sun_nio_ch_SocketDispatcher_readv0(
    JNIEnv *env, jclass type, jobject fd, jlong address, jint count) {
    return DISPATCH(readv0)(env, type, fd, address, count);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_SocketDispatcher_write0(
    JNIEnv *env, jclass type, jobject fd, jlong address, jint length) {
    return DISPATCH(write0)(env, type, fd, address, length);
}

JNIEXPORT jlong JNICALL Java_sun_nio_ch_SocketDispatcher_writev0(
    JNIEnv *env, jclass type, jobject fd, jlong address, jint count) {
    return DISPATCH(writev0)(env, type, fd, address, count);
}
