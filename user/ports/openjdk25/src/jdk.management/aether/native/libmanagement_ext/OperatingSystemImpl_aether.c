// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"

#include <aether/info.h>
#include <aether/syscall.h>

JNIEXPORT jlong JNICALL
Java_com_sun_management_internal_OperatingSystemImpl_physicalMemory(
    JNIEnv *env, jclass type, jboolean available) {
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
            sizeof(info) ||
        info.page_size == 0)
        return -1;
    uint64_t pages = available ? info.available_pages : info.total_pages;
    return pages > INT64_MAX / info.page_size ? -1
                                              : (jlong)(pages * info.page_size);
}
