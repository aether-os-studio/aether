// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_INCLUDE_JVM_MD_H
#define OS_AETHER_INCLUDE_JVM_MD_H

#include <stddef.h>
#include <stdint.h>

#define JNI_LIB_PREFIX "lib"
#define JNI_LIB_SUFFIX ".so"
#define JNI_LIB_NAME(name) JNI_LIB_PREFIX name JNI_LIB_SUFFIX
#define VERSIONED_JNI_LIB_NAME(name, version) JNI_LIB_NAME(name) "." version

typedef struct AetherDirectory DIR;

#endif // OS_AETHER_INCLUDE_JVM_MD_H
