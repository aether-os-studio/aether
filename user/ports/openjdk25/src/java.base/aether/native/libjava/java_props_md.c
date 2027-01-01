// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "java_props.h"

#include <aether/info.h>
#include <aether/lock.h>
#include <stdio.h>
#include <stdlib.h>

static struct ulock properties_lock = ULOCK_INITIALIZER;
static java_props_t properties;

static char *environment(const char *name, char *fallback) {
    char *value = getenv(name);
    return value && *value ? value : fallback;
}

static char *kernel_version(void) {
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return "unknown";
    int length = snprintf(NULL, 0, "%u", info.abi_version);
    if (length < 0)
        return "unknown";
    char *version = malloc((size_t)length + 1);
    if (!version)
        return "unknown";
    snprintf(version, (size_t)length + 1, "%u", info.abi_version);
    return version;
}

java_props_t *GetJavaProperties(JNIEnv *env) {
    (void)env;
    ulock_lock(&properties_lock);
    if (!properties.os_name) {
        properties = (java_props_t){
            .os_name = "Aether",
            .os_version = kernel_version(),
            .os_arch = ARCHPROPNAME,
            .tmp_dir = environment("TMPDIR", "/tmp"),
            .user_dir = environment("PWD", "/"),
            .file_separator = "/",
            .path_separator = ":",
            .line_separator = "\n",
            .user_name = environment("USER", "unknown"),
            .user_home = environment("HOME", "/"),
            .encoding = "UTF-8",
            .sun_jnu_encoding = "UTF-8",
            .stdin_encoding = "UTF-8",
            .stdout_encoding = "UTF-8",
            .stderr_encoding = "UTF-8",
            .unicode_encoding = "UnicodeLittle",
            .cpu_endian = "little",
            .data_model = "64",
        };
    }
    ulock_unlock(&properties_lock);
    return &properties;
}

jstring GetStringPlatform(JNIEnv *env, nchar *text) {
    return JNU_NewStringPlatform(env, text);
}
