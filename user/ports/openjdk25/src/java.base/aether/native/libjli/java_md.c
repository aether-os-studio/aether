// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "java.h"

#include <aether/exec.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <stdarg.h>

char *JLI_AetherApplicationHome(void) {
    const char *path = aether_executable_path();
    if (!path)
        return NULL;
    char *home = aether_c_canonical_path(path, 0);
    if (!home)
        return NULL;
    char *name = strrchr(home, '/');
    if (name && name > home) {
        *name = '\0';
        char *bin = strrchr(home, '/');
        if (bin && strcmp(bin + 1, "bin") == 0) {
            if (bin == home)
                ++bin;
            *bin = '\0';
            return home;
        }
    }
    free(home);
    return NULL;
}

static char *join(const char *left, const char *right) {
    size_t prefix = strlen(left), suffix = strlen(right);
    if (prefix > SIZE_MAX - suffix - 1)
        return NULL;
    char *path = JLI_MemAlloc(prefix + suffix + 1);
    memcpy(path, left, prefix);
    memcpy(path + prefix, right, suffix + 1);
    return path;
}

char *JLI_AetherVMPath(int *argc, char ***argv) {
    char *home = JLI_AetherApplicationHome();
    if (!home) {
        JLI_ReportErrorMessage(CFG_ERROR5);
        exit(1);
    }
    char *config = join(home, "/lib/jvm.cfg");
    if (ReadKnownVMs(config, JNI_FALSE) < 1) {
        JLI_ReportErrorMessage(CFG_ERROR7, config);
        exit(1);
    }
    free(config);
    const char *variant = CheckJvmType(argc, argv, JNI_FALSE);
    if (!variant || strcmp(variant, AETHER_JVM_VARIANT) != 0) {
        JLI_ReportErrorMessage("This Aether launcher is linked to the %s VM.",
                               AETHER_JVM_VARIANT);
        exit(1);
    }
    char *path = join(home, "/lib/" AETHER_JVM_VARIANT "/" JNI_LIB_NAME("jvm"));
    free(home);
    return path;
}

jboolean LoadJavaVM(const char *path, InvocationFunctions *functions) {
    functions->CreateJavaVM = JNI_CreateJavaVM;
    functions->GetDefaultJavaVMInitArgs = JNI_GetDefaultJavaVMInitArgs;
    functions->GetCreatedJavaVMs = JNI_GetCreatedJavaVMs;
    return JNI_TRUE;
}

jlong CurrentTimeMicros(void) {
    return aether_clock(AETHER_CLOCK_MONOTONIC) / 1000;
}

void InitLauncher(jboolean javaw) {}
void RegisterThread(void) {}
void PostJVMInit(JNIEnv *env, jclass main_class, JavaVM *vm) {}
jboolean ProcessPlatformOption(const char *option) { return JNI_FALSE; }
jboolean IsJavaw(void) { return JNI_FALSE; }

void *SplashProcAddress(const char *name) { return NULL; }

jobjectArray CreateApplicationArgs(JNIEnv *env, char **arguments, int count) {
    return NewPlatformStringArray(env, arguments, count);
}

jclass FindBootStrapClass(JNIEnv *env, const char *name) {
    return JVM_FindClassFromBootLoader(env, name);
}

struct main_arguments {
    void *java_main;
    uintptr_t stack;
    size_t stack_size;
};

static void run_java_main(uint64_t argument) {
    const struct main_arguments *main = (const void *)(uintptr_t)argument;
    struct aether_c_thread state = {
        .stack_base = main->stack,
        .stack_size = main->stack_size,
    };
    if (aether_c_thread_enter(&state) != AETHER_OK)
        aether_thread_exit(1);
    int result = JavaMain(main->java_main);
    aether_c_thread_leave();
    aether_thread_exit(result);
}

int CallJavaMainInNewThread(jlong stack_size, void *args) {
    const size_t page = AETHER_PAGE_SIZE;
    if (stack_size == 0)
        stack_size = 1024 * 1024;
    if (stack_size < 0 || (uint64_t)stack_size > SIZE_MAX - 2 * page) {
        JLI_ReportErrorMessage("Invalid Java main thread stack size");
        return 1;
    }
    size_t size = ((size_t)stack_size + page - 1) & ~(page - 1);
    const struct aether_map_options memory = {
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = AETHER_MAP_ANONYMOUS,
        .length = page + size,
    };
    int64_t mapping = aether_map(&memory);
    if (mapping < 0) {
        JLI_ReportErrorMessage("Cannot allocate Java main thread stack");
        return 1;
    }

    struct main_arguments main = {args, (uintptr_t)mapping + page, size};
    int status = aether_protect(0, main.stack, size,
                                AETHER_PROT_READ | AETHER_PROT_WRITE);
    int result = 1;
    if (status == AETHER_OK) {
        const struct aether_thread_options options = {
            .entry = (uintptr_t)run_java_main,
            .stack = aether_thread_entry_stack(main.stack + size),
            .argument = (uintptr_t)&main,
            .cpu = AETHER_CPU_ANY,
        };
        int64_t thread = aether_thread_create(&options);
        if (thread >= 0) {
            aether_handle_t handle = (aether_handle_t)thread;
            status = aether_unblock_thread(handle);
            if (status != AETHER_OK)
                (void)aether_stop_thread(handle, status);
            do {
                status = aether_wait_thread(handle, AETHER_WAIT_FOREVER);
            } while (status == AETHER_INTERRUPTED);
            struct aether_thread_info info;
            if (status == AETHER_OK &&
                aether_thread_info(handle, &info) == AETHER_OK)
                result = (int)info.exit_code;
            else
                (void)aether_stop_thread(handle, status);
            (void)aether_destroy_handle(handle);
        } else {
            status = (int)thread;
        }
    }
    (void)aether_unmap(0, (uint64_t)mapping, page + size);
    if (status != AETHER_OK)
        JLI_ReportErrorMessage(
            "Cannot start Java main thread (Aether error %d)", status);
    return result;
}

int JVMInit(InvocationFunctions *functions, jlong stack_size, int argc,
            char **argv, int mode, char *what, int result) {
    return ContinueInNewThread(functions, stack_size, argc, argv, mode, what,
                               result);
}

static void report(FILE *file, const char *message, va_list args) {
    vfprintf(file, message, args);
    fputc('\n', file);
}

JNIEXPORT void JNICALL JLI_ReportErrorMessage(const char *message, ...) {
    va_list args;
    va_start(args, message);
    report(stderr, message, args);
    va_end(args);
}

JNIEXPORT void JNICALL JLI_ReportExceptionDescription(JNIEnv *env) {
    (*env)->ExceptionDescribe(env);
}
