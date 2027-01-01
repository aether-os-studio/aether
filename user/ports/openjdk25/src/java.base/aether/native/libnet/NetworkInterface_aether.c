// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "net_util.h"
#include "jni_util.h"

#include <aether-c.h>
#include <aether/net.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static int enumerate_interfaces(struct aether_net_interface **interfaces,
                                uint32_t *count) {
    size_t capacity = 0;
    struct aether_net_control request;
    for (;;) {
        request =
            (struct aether_net_control){.operation = AETHER_NET_INTERFACES};
        int status =
            aether_c_network_request(&request, *interfaces, capacity, 1);
        if (status == AETHER_NOT_FOUND && capacity == 0)
            return AETHER_OK;
        if (status != AETHER_OK && status != AETHER_NO_SPACE)
            return status;
        if (request.length % sizeof(**interfaces) != 0 ||
            request.value != request.length / sizeof(**interfaces) ||
            request.value > INT_MAX)
            return AETHER_INVALID;
        if (status == AETHER_OK && request.length <= capacity) {
            *count = request.value;
            return AETHER_OK;
        }
        if (request.length <= capacity)
            return AETHER_INVALID;
        capacity = request.length;
        void *grown = realloc(*interfaces, capacity);
        if (grown == NULL)
            return AETHER_NO_MEMORY;
        *interfaces = grown;
    }
}

static jbyteArray new_bytes(JNIEnv *env, const void *bytes, jsize length) {
    jbyteArray result = (*env)->NewByteArray(env, length);
    if (result != NULL)
        (*env)->SetByteArrayRegion(env, result, 0, length, bytes);
    return result;
}

static jobject new_interface(JNIEnv *env, jclass type, jmethodID factory,
                             const struct aether_net_interface *entry) {
    char name[sizeof(entry->name) + 1];
    memcpy(name, entry->name, sizeof(entry->name));
    name[sizeof(entry->name)] = '\0';
    jstring ifname = (*env)->NewStringUTF(env, name);
    if (ifname == NULL)
        return NULL;

    const uint8_t zero[sizeof(entry->address6)] = {0};
    jbyteArray mac = NULL, ipv4 = NULL, mask = NULL, ipv6 = NULL;
    if (memcmp(entry->mac, zero, sizeof(entry->mac)) != 0) {
        mac = new_bytes(env, entry->mac, sizeof(entry->mac));
        if (mac == NULL)
            return NULL;
    }
    if (entry->address != 0) {
        ipv4 = new_bytes(env, &entry->address, sizeof(entry->address));
        if (ipv4 == NULL)
            return NULL;
        mask = new_bytes(env, &entry->netmask, sizeof(entry->netmask));
        if (mask == NULL)
            return NULL;
    }
    if (ipv6_available() &&
        memcmp(entry->address6, zero, sizeof(entry->address6)) != 0) {
        ipv6 = new_bytes(env, entry->address6, sizeof(entry->address6));
        if (ipv6 == NULL)
            return NULL;
    }
    return (*env)->CallStaticObjectMethod(
        env, type, factory, ifname, (jint)entry->index, (jint)entry->flags,
        (jint)entry->mtu, mac, ipv4, mask, ipv6);
}

JNIEXPORT jobjectArray JNICALL
Java_java_net_NetworkInterface_getAllAether(JNIEnv *env, jclass type) {
    struct aether_net_interface *interfaces = NULL;
    uint32_t count = 0;
    int status = enumerate_interfaces(&interfaces, &count);
    jobjectArray result = NULL;
    if (status == AETHER_NO_MEMORY) {
        JNU_ThrowOutOfMemoryError(env, "network interfaces");
        goto done;
    }
    if (status != AETHER_OK) {
        JNU_ThrowByName(env, "java/net/SocketException",
                        "Cannot enumerate Aether network interfaces");
        goto done;
    }

    jmethodID factory = (*env)->GetStaticMethodID(
        env, type, "newAetherInterface",
        "(Ljava/lang/String;III[B[B[B[B)Ljava/net/NetworkInterface;");
    if (factory == NULL)
        goto done;
    result = (*env)->NewObjectArray(env, (jsize)count, type, NULL);
    if (result == NULL)
        goto done;
    for (uint32_t i = 0; i < count; i++) {
        if ((*env)->PushLocalFrame(env, 8) != JNI_OK)
            break;
        jobject entry = new_interface(env, type, factory, &interfaces[i]);
        if (entry != NULL)
            (*env)->SetObjectArrayElement(env, result, (jsize)i, entry);
        (*env)->PopLocalFrame(env, NULL);
        if (entry == NULL || (*env)->ExceptionCheck(env))
            break;
    }
done:
    free(interfaces);
    return (*env)->ExceptionCheck(env) ? NULL : result;
}
