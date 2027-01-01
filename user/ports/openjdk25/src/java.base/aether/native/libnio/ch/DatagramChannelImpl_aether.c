// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "aether-c.h"
#include "aether_net_jni.h"
#include "jni_util.h"
#include "sun_nio_ch_IOStatus.h"

#include <stdlib.h>
#include <string.h>

static jint datagram_result(JNIEnv *env, int status, bool connected) {
    if (status == AETHER_NET_CONNECTION_REFUSED && connected) {
        JNU_ThrowByName(env, "java/net/PortUnreachableException",
                        "Aether datagram destination is unreachable");
        return sun_nio_ch_IOStatus_THROWN;
    }
    return aether_java_net_result(env, status,
                                  "Aether datagram transfer failed", false);
}

static jint datagram(JNIEnv *env, jobject fd, void *data, size_t capacity,
                     struct aether_net_address *peer, bool writing,
                     bool connected) {
    if (writing && capacity > AETHER_NET_TRANSFER_MAX)
        return datagram_result(env, AETHER_NET_MESSAGE_SIZE, connected);
    if (capacity > AETHER_NET_TRANSFER_MAX)
        capacity = AETHER_NET_TRANSFER_MAX;
    struct aether_net_control request = {
        .operation = writing ? AETHER_NET_SEND : AETHER_NET_RECEIVE,
        .length = (uint32_t)capacity,
    };
    if (writing && peer)
        request.address = *peer;
    int status = aether_c_socket_request(fdval(env, fd), &request, data,
                                         capacity, !writing);
    if (status)
        return datagram_result(env, status, connected);
    if (!writing && peer)
        *peer = request.address;
    return (jint)request.length;
}

JNIEXPORT void JNICALL Java_sun_nio_ch_DatagramChannelImpl_disconnect0(
    JNIEnv *env, jclass type, jobject fd, jboolean ipv6) {
    struct aether_net_control request = {.operation = AETHER_NET_DISCONNECT};
    int status =
        aether_c_socket_request(fdval(env, fd), &request, NULL, 0, false);
    aether_java_net_result(env, status, "Aether datagram disconnect failed",
                           false);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_DatagramChannelImpl_receive0(
    JNIEnv *env, jclass type, jobject fd, jlong data, jint length, jlong source,
    jboolean connected) {
    return datagram(env, fd, (void *)(uintptr_t)data, (size_t)length,
                    (struct aether_net_address *)(uintptr_t)source, false,
                    connected);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_DatagramChannelImpl_send0(
    JNIEnv *env, jclass type, jobject fd, jlong data, jint length,
    jlong address, jint address_size) {
    if (address_size != sizeof(struct aether_net_address))
        return datagram_result(env, AETHER_INVALID, false);
    return datagram(env, fd, (void *)(uintptr_t)data, (size_t)length,
                    (struct aether_net_address *)(uintptr_t)address, true,
                    true);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_DatagramDispatcher_read0(
    JNIEnv *env, jclass type, jobject fd, jlong data, jint length) {
    return datagram(env, fd, (void *)(uintptr_t)data, (size_t)length, NULL,
                    false, true);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_DatagramDispatcher_write0(
    JNIEnv *env, jclass type, jobject fd, jlong data, jint length) {
    return datagram(env, fd, (void *)(uintptr_t)data, (size_t)length, NULL,
                    true, true);
}

static jint vectors(JNIEnv *env, jobject fd, jlong address, jint count,
                    bool writing) {
    const struct aether_c_io_vector *segments =
        (const struct aether_c_io_vector *)(uintptr_t)address;
    size_t capacity = 0;
    for (jint i = 0; i < count; ++i) {
        if (segments[i].length > AETHER_NET_TRANSFER_MAX - capacity) {
            if (writing)
                return datagram_result(env, AETHER_NET_MESSAGE_SIZE, true);
            capacity = AETHER_NET_TRANSFER_MAX;
            break;
        }
        capacity += segments[i].length;
    }
    if (!capacity)
        return 0;
    unsigned char *buffer = malloc(capacity);
    if (!buffer) {
        JNU_ThrowOutOfMemoryError(env, "Aether datagram buffer");
        return sun_nio_ch_IOStatus_THROWN;
    }
    if (writing) {
        for (jint i = 0, offset = 0; i < count; ++i) {
            memcpy(buffer + offset, segments[i].data, segments[i].length);
            offset += (jint)segments[i].length;
        }
    }

    jint result = datagram(env, fd, buffer, capacity, NULL, writing, true);
    if (!writing && result > 0) {
        size_t offset = 0;
        for (jint i = 0; i < count && offset < (size_t)result; ++i) {
            size_t length = segments[i].length;
            if (length > (size_t)result - offset)
                length = (size_t)result - offset;
            memcpy(segments[i].data, buffer + offset, length);
            offset += length;
        }
    }
    free(buffer);
    return result;
}

JNIEXPORT jlong JNICALL Java_sun_nio_ch_DatagramDispatcher_readv0(
    JNIEnv *env, jclass type, jobject fd, jlong address, jint count) {
    return vectors(env, fd, address, count, false);
}

JNIEXPORT jlong JNICALL Java_sun_nio_ch_DatagramDispatcher_writev0(
    JNIEnv *env, jclass type, jobject fd, jlong address, jint count) {
    return vectors(env, fd, address, count, true);
}
