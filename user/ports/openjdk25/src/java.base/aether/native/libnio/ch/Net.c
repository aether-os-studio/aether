// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "aether-c.h"
#include "aether_net_jni.h"
#include "jni.h"
#include "jni_util.h"
#include "sun_nio_ch_IOStatus.h"

#include <aether/ipc.h>
#include <aether/syscall.h>
#include <errno.h>
#include <stddef.h>

_Static_assert(sizeof(struct aether_file_watch) == 8, "Java poll record size");
_Static_assert(offsetof(struct aether_file_watch, events) == 4,
               "Java poll record events");
_Static_assert(offsetof(struct aether_file_watch, ready) == 6,
               "Java poll record readiness");

static int poll_events(JNIEnv *env, struct aether_file_watch *watches,
                       size_t count, int64_t timeout) {
    uint64_t deadline = 0;
    if (timeout < 0) {
        deadline = AETHER_WAIT_FOREVER;
    } else if (timeout > 0) {
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now < 0) {
            aether_c_error((int)now);
            JNU_ThrowIOExceptionWithLastError(env, "Aether clock unavailable");
            return sun_nio_ch_IOStatus_THROWN;
        }
        uint64_t remaining = UINT64_MAX - 1 - (uint64_t)now;
        uint64_t millis = (uint64_t)timeout;
        deadline =
            (uint64_t)now +
            (millis > remaining / 1000000 ? remaining : millis * 1000000);
    }
    int count_ready = aether_c_poll(watches, count, deadline);
    if (count_ready >= 0)
        return count_ready;
    if (errno == EINTR)
        return sun_nio_ch_IOStatus_INTERRUPTED;
    JNU_ThrowIOExceptionWithLastError(env, "Aether readiness wait failed");
    return sun_nio_ch_IOStatus_THROWN;
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_PollSelectorImpl_poll(
    JNIEnv *env, jclass type, jlong address, jint count, jint timeout) {
    return poll_events(env, (struct aether_file_watch *)(uintptr_t)address,
                       (size_t)count, timeout);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_Net_poll(JNIEnv *env, jclass type,
                                                jobject fd, jint events,
                                                jlong timeout) {
    struct aether_file_watch watch = {.index = fdval(env, fd),
                                      .events = (uint16_t)events};
    int result = poll_events(env, &watch, 1, timeout);
    return result > 0 ? watch.ready : result;
}

JNIEXPORT jshort JNICALL Java_sun_nio_ch_Net_pollinValue(JNIEnv *env,
                                                         jclass type) {
    return AETHER_FILE_READABLE;
}

JNIEXPORT jshort JNICALL Java_sun_nio_ch_Net_polloutValue(JNIEnv *env,
                                                          jclass type) {
    return AETHER_FILE_WRITABLE;
}

JNIEXPORT jshort JNICALL Java_sun_nio_ch_Net_pollconnValue(JNIEnv *env,
                                                           jclass type) {
    return AETHER_FILE_WRITABLE;
}

JNIEXPORT jshort JNICALL Java_sun_nio_ch_Net_pollerrValue(JNIEnv *env,
                                                          jclass type) {
    return AETHER_FILE_ERROR;
}

JNIEXPORT jshort JNICALL Java_sun_nio_ch_Net_pollhupValue(JNIEnv *env,
                                                          jclass type) {
    return AETHER_FILE_HANGUP;
}

JNIEXPORT jshort JNICALL Java_sun_nio_ch_Net_pollnvalValue(JNIEnv *env,
                                                           jclass type) {
    return AETHER_FILE_INVALID;
}

JNIEXPORT void JNICALL Java_sun_nio_ch_Net_initIDs(JNIEnv *env, jclass type) {}

JNIEXPORT jint JNICALL
Java_sun_nio_ch_Net_isExclusiveBindAvailable(JNIEnv *env, jclass type) {
    return -1;
}

JNIEXPORT jboolean JNICALL Java_sun_nio_ch_Net_isIPv6Available0(JNIEnv *env,
                                                                jclass type) {
    jclass boolean_class = (*env)->FindClass(env, "java/lang/Boolean");
    if (!boolean_class)
        return JNI_FALSE;
    jmethodID get = (*env)->GetStaticMethodID(env, boolean_class, "getBoolean",
                                              "(Ljava/lang/String;)Z");
    if (!get)
        return JNI_FALSE;
    jstring property = (*env)->NewStringUTF(env, "java.net.preferIPv4Stack");
    return property &&
           !(*env)->CallStaticBooleanMethod(env, boolean_class, get, property);
}

JNIEXPORT jboolean JNICALL Java_sun_nio_ch_UnixDomainSockets_init(JNIEnv *env,
                                                                  jclass type) {
    return JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_sun_nio_ch_Net_isReusePortAvailable0(JNIEnv *env, jclass type) {
    return JNI_FALSE;
}

bool aether_java_address(JNIEnv *env, jobject inet, jint port,
                         struct aether_net_address *address) {
    jclass type = (*env)->GetObjectClass(env, inet);
    jmethodID get_bytes = (*env)->GetMethodID(env, type, "getAddress", "()[B");
    if (!get_bytes)
        return false;
    jbyteArray bytes = (*env)->CallObjectMethod(env, inet, get_bytes);
    if (!bytes)
        return false;

    jsize size = (*env)->GetArrayLength(env, bytes);
    *address = (struct aether_net_address){0};
    if (size == 4)
        address->family = AETHER_INET4;
    else if (size == 16)
        address->family = AETHER_INET6;
    else {
        JNU_ThrowByName(env, "java/net/SocketException", "Invalid IP address");
        return false;
    }
    (*env)->GetByteArrayRegion(env, bytes, 0, size, (jbyte *)address->bytes);
    uint8_t *wire_port = (uint8_t *)&address->port;
    wire_port[0] = (uint8_t)(port >> 8);
    wire_port[1] = (uint8_t)port;
    if (size == 16) {
        jmethodID scope = (*env)->GetMethodID(env, type, "getScopeId", "()I");
        if (!scope)
            return false;
        address->scope = (uint32_t)(*env)->CallIntMethod(env, inet, scope);
    }
    return !(*env)->ExceptionCheck(env);
}

int aether_java_port(const struct aether_net_address *address) {
    const uint8_t *wire_port = (const uint8_t *)&address->port;
    return (wire_port[0] << 8) | wire_port[1];
}

jobject aether_java_inet(JNIEnv *env,
                         const struct aether_net_address *address) {
    jsize size = address->family == AETHER_INET4 ? 4 : 16;
    jbyteArray bytes = (*env)->NewByteArray(env, size);
    if (!bytes)
        return NULL;
    (*env)->SetByteArrayRegion(env, bytes, 0, size,
                               (const jbyte *)address->bytes);
    if (address->family == AETHER_INET6 && address->scope != 0) {
        jclass type = (*env)->FindClass(env, "java/net/Inet6Address");
        if (!type)
            return NULL;
        jmethodID create = (*env)->GetStaticMethodID(
            env, type, "getByAddress",
            "(Ljava/lang/String;[BI)Ljava/net/Inet6Address;");
        return create
                   ? (*env)->CallStaticObjectMethod(env, type, create, NULL,
                                                    bytes, (jint)address->scope)
                   : NULL;
    }
    jclass type = (*env)->FindClass(env, "java/net/InetAddress");
    if (!type)
        return NULL;
    jmethodID create = (*env)->GetStaticMethodID(env, type, "getByAddress",
                                                 "([B)Ljava/net/InetAddress;");
    return create ? (*env)->CallStaticObjectMethod(env, type, create, bytes)
                  : NULL;
}

jint aether_java_net_result(JNIEnv *env, int status, const char *operation,
                            bool binding) {
    if (!status)
        return 0;
    if (status == AETHER_BUSY)
        return sun_nio_ch_IOStatus_UNAVAILABLE;
    if (status == AETHER_INTERRUPTED)
        return sun_nio_ch_IOStatus_INTERRUPTED;

    const char *exception = "java/net/SocketException";
    switch (status) {
    case AETHER_NET_ADDRESS_IN_USE:
        exception = "java/net/BindException";
        break;
    case AETHER_NET_CONNECTION_REFUSED:
        exception = "java/net/ConnectException";
        break;
    case AETHER_NET_NETWORK_UNREACHABLE:
        exception = "java/net/NoRouteToHostException";
        break;
    case AETHER_NET_CONNECTION_RESET:
        exception = "sun/net/ConnectionResetException";
        break;
    default:
        if (binding)
            exception = "java/net/BindException";
        break;
    }
    aether_c_error(status);
    JNU_ThrowByNameWithMessageAndLastError(env, exception, operation);
    return sun_nio_ch_IOStatus_THROWN;
}

static int request_socket(JNIEnv *env, jobject fd,
                          struct aether_net_control *ctrl) {
    return aether_c_socket_request(fdval(env, fd), ctrl, NULL, 0, false);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_Net_socket0(JNIEnv *env, jclass type,
                                                   jboolean ipv6,
                                                   jboolean stream,
                                                   jboolean reuse,
                                                   jboolean fast_loopback) {
    int index =
        aether_c_socket_create(ipv6 ? AETHER_INET6 : AETHER_INET4,
                               stream ? AETHER_NET_TCP : AETHER_NET_UDP);
    if (index < 0) {
        JNU_ThrowByNameWithMessageAndLastError(env, "java/net/SocketException",
                                               "Aether socket creation failed");
        return -1;
    }
    if (reuse) {
        struct aether_net_control request = {
            .operation = AETHER_NET_OPTION, .value = 2, .flags = 1};
        int status = aether_c_socket_request(index, &request, NULL, 0, false);
        if (status) {
            aether_c_close(index);
            aether_java_net_result(env, status,
                                   "Aether reuse-address option failed", false);
            return -1;
        }
    }
    return index;
}

JNIEXPORT void JNICALL Java_sun_nio_ch_Net_bind0(JNIEnv *env, jclass type,
                                                 jobject fd, jboolean ipv6,
                                                 jboolean exclusive,
                                                 jobject inet, jint port) {
    struct aether_net_control request = {.operation = AETHER_NET_BIND};
    if (aether_java_address(env, inet, port, &request.address))
        aether_java_net_result(env, request_socket(env, fd, &request),
                               "Aether bind failed", true);
}

JNIEXPORT void JNICALL Java_sun_nio_ch_Net_listen(JNIEnv *env, jclass type,
                                                  jobject fd, jint backlog) {
    struct aether_net_control request = {.operation = AETHER_NET_LISTEN,
                                         .value = (uint32_t)backlog};
    aether_java_net_result(env, request_socket(env, fd, &request),
                           "Aether listen failed", false);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_Net_connect0(JNIEnv *env, jclass type,
                                                    jboolean ipv6, jobject fd,
                                                    jobject inet, jint port) {
    struct aether_net_control request = {.operation = AETHER_NET_CONNECT};
    if (!aether_java_address(env, inet, port, &request.address))
        return sun_nio_ch_IOStatus_THROWN;
    int status = request_socket(env, fd, &request);
    return status ? aether_java_net_result(env, status, "Aether connect failed",
                                           false)
                  : 1;
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_Net_accept(JNIEnv *env, jclass type,
                                                  jobject fd, jobject accepted,
                                                  jobjectArray addresses) {
    struct aether_net_control request = {.operation = AETHER_NET_ACCEPT};
    int status = request_socket(env, fd, &request);
    if (status)
        return aether_java_net_result(env, status, "Aether accept failed",
                                      false);

    int index = aether_c_socket_adopt(request.socket);
    if (index < 0) {
        JNU_ThrowIOExceptionWithLastError(
            env, "Cannot register accepted Aether socket");
        return sun_nio_ch_IOStatus_THROWN;
    }
    jobject inet = aether_java_inet(env, &request.address);
    jobject endpoint = NULL;
    if (inet) {
        jclass type = (*env)->FindClass(env, "java/net/InetSocketAddress");
        jmethodID constructor =
            type ? (*env)->GetMethodID(env, type, "<init>",
                                       "(Ljava/net/InetAddress;I)V")
                 : NULL;
        if (constructor)
            endpoint = (*env)->NewObject(env, type, constructor, inet,
                                         aether_java_port(&request.address));
    }
    if (!endpoint) {
        aether_c_close(index);
        return sun_nio_ch_IOStatus_THROWN;
    }
    (*env)->SetObjectArrayElement(env, addresses, 0, endpoint);
    if ((*env)->ExceptionCheck(env)) {
        aether_c_close(index);
        return sun_nio_ch_IOStatus_THROWN;
    }
    setfdval(env, accepted, index);
    return 1;
}

JNIEXPORT void JNICALL Java_sun_nio_ch_Net_shutdown(JNIEnv *env, jclass type,
                                                    jobject fd, jint how) {
    struct aether_net_control request = {.operation = AETHER_NET_SHUTDOWN,
                                         .value = (uint32_t)how};
    aether_java_net_result(env, request_socket(env, fd, &request),
                           "Aether socket shutdown failed", false);
}

static int socket_address(JNIEnv *env, jobject fd, bool peer,
                          struct aether_net_address *address) {
    struct aether_net_control request = {.operation = AETHER_NET_ADDRESS,
                                         .value = peer};
    int status = request_socket(env, fd, &request);
    if (!status)
        *address = request.address;
    return aether_java_net_result(env, status,
                                  "Cannot query Aether socket address", false);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_Net_localPort(JNIEnv *env, jclass type,
                                                     jobject fd) {
    struct aether_net_address inet;
    return socket_address(env, fd, false, &inet) ? 0 : aether_java_port(&inet);
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_Net_remotePort(JNIEnv *env, jclass type,
                                                      jobject fd) {
    struct aether_net_address inet;
    return socket_address(env, fd, true, &inet) ? 0 : aether_java_port(&inet);
}

JNIEXPORT jobject JNICALL Java_sun_nio_ch_Net_localInetAddress(JNIEnv *env,
                                                               jclass type,
                                                               jobject fd) {
    struct aether_net_address inet;
    return socket_address(env, fd, false, &inet) ? NULL
                                                 : aether_java_inet(env, &inet);
}

JNIEXPORT jobject JNICALL Java_sun_nio_ch_Net_remoteInetAddress(JNIEnv *env,
                                                                jclass type,
                                                                jobject fd) {
    struct aether_net_address inet;
    return socket_address(env, fd, true, &inet) ? NULL
                                                : aether_java_inet(env, &inet);
}

JNIEXPORT jboolean JNICALL Java_sun_nio_ch_Net_pollConnect(JNIEnv *env,
                                                           jclass type,
                                                           jobject fd,
                                                           jlong timeout) {
    struct aether_file_watch watch = {.index = fdval(env, fd),
                                      .events = AETHER_FILE_WRITABLE};
    if (poll_events(env, &watch, 1, timeout) <= 0)
        return JNI_FALSE;
    struct aether_net_control request = {.operation = AETHER_NET_STATUS,
                                         .flags = 1};
    int status = request_socket(env, fd, &request);
    if (status)
        aether_java_net_result(env, status, "Aether connection failed", false);
    return !status && request.value == 1;
}

JNIEXPORT jint JNICALL Java_sun_nio_ch_Net_available(JNIEnv *env, jclass type,
                                                     jobject fd) {
    struct aether_net_control request = {.operation = AETHER_NET_PENDING};
    int status = request_socket(env, fd, &request);
    return status ? aether_java_net_result(env, status,
                                           "Aether socket query failed", false)
                  : (jint)request.length;
}

JNIEXPORT jint JNICALL
Java_sun_nio_ch_Net_getIntOption0(JNIEnv *env, jclass type, jobject fd,
                                  jboolean convert, jint level, jint option) {
    struct aether_net_control request = {.operation = AETHER_NET_GET_OPTION,
                                         .value = (uint32_t)option};
    int status = request_socket(env, fd, &request);
    return status ? aether_java_net_result(
                        env, status, "Cannot read Aether socket option", false)
                  : (jint)request.flags;
}

JNIEXPORT void JNICALL Java_sun_nio_ch_Net_setIntOption0(
    JNIEnv *env, jclass type, jobject fd, jboolean convert, jint level,
    jint option, jint value, jboolean ipv6) {
    struct aether_net_control request = {.operation = AETHER_NET_OPTION,
                                         .value = (uint32_t)option,
                                         .flags = (uint32_t)value};
    aether_java_net_result(env, request_socket(env, fd, &request),
                           "Cannot change Aether socket option", false);
}

JNIEXPORT jboolean JNICALL
Java_sun_nio_ch_Net_shouldShutdownWriteBeforeClose0(JNIEnv *env, jclass type) {
    return JNI_FALSE;
}
