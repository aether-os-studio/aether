// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#ifndef AETHER_NET_JNI_H
#define AETHER_NET_JNI_H

#include "jni.h"

#include <aether/net.h>

enum { AETHER_INET4 = 2, AETHER_INET6 = 10 };
jint fdval(JNIEnv *env, jobject fd);
void setfdval(JNIEnv *env, jobject fd, jint index);
bool aether_java_address(JNIEnv *env, jobject inet, jint port,
                         struct aether_net_address *address);
jobject aether_java_inet(JNIEnv *env, const struct aether_net_address *address);
int aether_java_port(const struct aether_net_address *address);
jint aether_java_net_result(JNIEnv *env, int status, const char *operation,
                            bool binding);

#endif
