// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "aether-c.h"
#include "jni.h"
#include "jni_util.h"

#include <aether/ambus.h>
#include <aether/exec.h>
#include <aether/ipc.h>
#include <aether/lock.h>
#include <aether/process.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct child_process {
    struct child_process *next;
    aether_handle_t anchor;
    jlong pid, start;
    unsigned int references;
};

static struct ulock children_lock = ULOCK_INITIALIZER;
static struct child_process *children;
static jfieldID info_start_id, info_runtime_id, info_command_id;

static jlong current_pid(void) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    struct aether_program_info info;
    return boot && aether_program_info(boot->self, &info) == AETHER_OK
               ? (jlong)info.identifier
               : -1;
}

static struct child_process *acquire_child(jlong pid) {
    ulock_lock(&children_lock);
    struct child_process *child = children;
    while (child && child->pid != pid)
        child = child->next;
    if (child)
        __atomic_add_fetch(&child->references, 1, __ATOMIC_RELAXED);
    ulock_unlock(&children_lock);
    return child;
}

static void release_child(struct child_process *child) {
    if (__atomic_sub_fetch(&child->references, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    aether_destroy_handle(child->anchor);
    free(child);
}

static void reap_child(struct child_process *child) {
    ulock_lock(&children_lock);
    struct child_process **entry = &children;
    while (*entry && *entry != child)
        entry = &(*entry)->next;
    if (*entry) {
        *entry = child->next;
        release_child(child);
    }
    ulock_unlock(&children_lock);
}

static char *copy_bytes(JNIEnv *env, jbyteArray bytes, jsize *size) {
    if (!bytes) {
        *size = 0;
        return NULL;
    }
    *size = (*env)->GetArrayLength(env, bytes);
    char *copy = malloc((size_t)*size + 1);
    if (!copy) {
        JNU_ThrowOutOfMemoryError(env, "Aether process arguments");
        return NULL;
    }
    (*env)->GetByteArrayRegion(env, bytes, 0, *size, (jbyte *)copy);
    copy[*size] = 0;
    if ((*env)->ExceptionCheck(env)) {
        free(copy);
        return NULL;
    }
    return copy;
}

static bool decode_vector(char *data, size_t size, const char **entries,
                          size_t count) {
    if (count && !data)
        return false;
    for (size_t i = 0; i < count; ++i) {
        char *end = memchr(data, 0, size);
        if (!end)
            return false;
        entries[i] = data;
        size -= (size_t)(end - data) + 1;
        data = end + 1;
    }
    return size == 0;
}

static char *join_path(const char *directory, size_t prefix, const char *file) {
    size_t suffix = strlen(file);
    if (prefix > SIZE_MAX - suffix - 2) {
        errno = EOVERFLOW;
        return NULL;
    }
    char *path = malloc(prefix + suffix + 2);
    if (!path)
        return NULL;
    memcpy(path, directory, prefix);
    path[prefix] = '/';
    memcpy(path + prefix + 1, file, suffix + 1);
    return path;
}

static char *resolve_program(const char *program, const char *directory) {
    if (program[0] == '/')
        return aether_c_absolute_path(program);
    if (strchr(program, '/'))
        return join_path(directory, strlen(directory), program);

    const char *search = getenv("PATH");
    if (!search)
        search = "/bin:/usr/bin";
    int last_error = ENOENT;
    for (;;) {
        size_t size = strcspn(search, ":");
        char *path;
        if (size == 0) {
            path = join_path(directory, strlen(directory), program);
        } else if (search[0] == '/') {
            path = join_path(search, size, program);
        } else {
            char *relative = join_path(search, size, program);
            if (!relative)
                return NULL;
            path = join_path(directory, strlen(directory), relative);
            free(relative);
        }
        if (!path)
            return NULL;
        struct aether_c_file_info entry;
        if (aether_c_stat(path, &entry) == 0) {
            if ((entry.mode & TREE_KIND) == TREE_REGULAR && (entry.mode & 0111))
                return path;
            last_error = EACCES;
        } else if (errno != ENOENT && errno != ENOTDIR) {
            last_error = errno;
        }
        free(path);
        search += size;
        if (!*search)
            break;
        ++search;
    }
    errno = last_error;
    return NULL;
}

static int64_t start_program(const char *path, const char *const *args,
                             uint32_t argc, const char *const *env,
                             uint32_t envc, struct aether_c_stdio *stdio) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot)
        return AETHER_BAD_HANDLE;
    struct child_process *child = calloc(1, sizeof(*child));
    if (!child)
        return AETHER_NO_MEMORY;
    struct device_session tree = {0};
    int status = tree_connect(&tree, boot->endpoint, "fs/root", 0);
    if (status) {
        free(child);
        return status;
    }
    struct tree_images images;
    struct aether_image_source source = tree_images_open(&images, &tree);
    struct aether_spawn_options options = {
        .endpoint = boot->endpoint,
        .endpoint_rights = AMBUS_CHANNEL_RIGHTS,
        .argv = args,
        .argument_count = argc,
        .envp = env,
        .environment_count = envc,
        .inherit = aether_c_inherit_stdio,
        .context = stdio,
    };
    int64_t anchor = aether_process_prepare_source(&source, path, &options);
    device_disconnect(&tree);
    if (anchor < 0) {
        free(child);
        return anchor;
    }

    struct aether_program_info info;
    status = aether_program_info((aether_handle_t)anchor, &info);
    if (!status && info.identifier > INT64_MAX)
        status = AETHER_LIMIT;
    if (!status)
        status = aether_unblock_thread((aether_handle_t)anchor);
    if (status) {
        aether_stop_program((aether_handle_t)anchor, status);
        aether_destroy_handle((aether_handle_t)anchor);
        free(child);
        return status;
    }
    int64_t start = aether_clock(AETHER_CLOCK_REALTIME);
    child->pid = (jlong)info.identifier;
    child->anchor = (aether_handle_t)anchor;
    child->start = start > 0 ? start / 1000000 : 0;
    child->references = 1;
    jlong pid = child->pid;
    ulock_lock(&children_lock);
    child->next = children;
    children = child;
    ulock_unlock(&children_lock);
    return pid;
}

JNIEXPORT void JNICALL Java_java_lang_ProcessImpl_init(JNIEnv *env,
                                                       jclass type) {}

JNIEXPORT jlong JNICALL Java_java_lang_ProcessImpl_spawnAether(
    JNIEnv *env, jobject self, jbyteArray jprogram, jbyteArray jargs, jint argc,
    jbyteArray jenv, jint envc, jbyteArray jdirectory, jintArray jfds,
    jboolean merge_stderr) {
    jint redirects[3];
    (*env)->GetIntArrayRegion(env, jfds, 0, 3, redirects);
    if ((*env)->ExceptionCheck(env))
        return -1;
    jint parent[3] = {-1, -1, -1};
    struct aether_c_stdio stdio = {.descriptors = {-1, -1, -1}};
    jlong pid = -1;
    jsize program_size, arg_size, env_size, dir_size;
    char *program = copy_bytes(env, jprogram, &program_size);
    char *arguments = NULL, *environment = NULL, *requested_dir = NULL;
    char *directory = NULL, *pwd = NULL, *path = NULL;
    const char **argv = NULL, **envp = NULL;
    if (!program)
        goto finish;
    arguments = copy_bytes(env, jargs, &arg_size);
    if (!arguments)
        goto finish;
    environment = copy_bytes(env, jenv, &env_size);
    if (jenv && !environment)
        goto finish;
    requested_dir = copy_bytes(env, jdirectory, &dir_size);
    if (jdirectory && !requested_dir)
        goto finish;

    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || argc < 0 || envc < 0) {
        JNU_ThrowIOException(env, "Invalid Aether process launch data");
        goto finish;
    }
    uint32_t variables = jenv ? (uint32_t)envc : boot->environment_count;
    if (variables == UINT32_MAX) {
        JNU_ThrowOutOfMemoryError(env, "Aether process environment");
        goto finish;
    }
    argv = calloc((size_t)argc + 1, sizeof(*argv));
    envp = calloc((size_t)variables + 1, sizeof(*envp));
    if (!argv || !envp) {
        JNU_ThrowOutOfMemoryError(env,
                                  "Aether process arguments or environment");
        goto finish;
    }
    if (!decode_vector(arguments, (size_t)arg_size, argv + 1, (size_t)argc) ||
        (jenv &&
         !decode_vector(environment, (size_t)env_size, envp, variables))) {
        JNU_ThrowIOException(env, "Invalid Aether process argument block");
        goto finish;
    }
    if (!jenv && variables)
        memcpy(envp, (const void *)(uintptr_t)boot->envp,
               variables * sizeof(*envp));
    argv[0] = program;

    const char *cwd = getenv("PWD");
    directory = aether_c_canonical_path(
        requested_dir ? requested_dir : (cwd && cwd[0] == '/' ? cwd : "/"), 0);
    if (!directory) {
        JNU_ThrowIOExceptionWithLastError(
            env, "Cannot resolve the Aether working directory");
        goto finish;
    }
    struct aether_c_file_info entry;
    if (aether_c_stat(directory, &entry) < 0 ||
        (entry.mode & TREE_KIND) != TREE_DIRECTORY) {
        JNU_ThrowIOException(env, "Aether working directory is unavailable");
        goto finish;
    }
    size_t pwd_size = strlen(directory) + sizeof("PWD=");
    pwd = malloc(pwd_size);
    if (!pwd) {
        JNU_ThrowOutOfMemoryError(env, "Aether working directory");
        goto finish;
    }
    snprintf(pwd, pwd_size, "PWD=%s", directory);
    uint32_t index = 0;
    for (uint32_t i = 0; i < variables; ++i) {
        if (strncmp(envp[i], "PWD=", 4) != 0)
            envp[index++] = envp[i];
    }
    envp[index++] = pwd;

    path = resolve_program(program, directory);
    if (!path) {
        JNU_ThrowIOExceptionWithLastError(
            env, "Cannot resolve the Aether executable");
        goto finish;
    }

    stdio.directory = directory;
    for (int i = 0; i < 3; ++i) {
        if (i == 2 && merge_stderr) {
            stdio.descriptors[i] = stdio.descriptors[1];
        } else if (redirects[i] != -1) {
            stdio.descriptors[i] = redirects[i];
        } else {
            int ends[2];
            if (aether_c_pipe(ends, 1) < 0) {
                JNU_ThrowIOExceptionWithLastError(env,
                                                  "Cannot create process pipe");
                goto finish;
            }
            stdio.descriptors[i] = ends[i != 0];
            parent[i] = ends[i == 0];
        }
    }
    pid = start_program(path, argv, (uint32_t)argc + 1, envp, index, &stdio);
    if (pid < 0) {
        aether_c_error((int)pid);
        JNU_ThrowIOExceptionWithLastError(env,
                                          "Cannot start the Aether program");
    } else {
        (*env)->SetIntArrayRegion(env, jfds, 0, 3, parent);
    }

finish:
    for (int i = 0; i < 3; ++i) {
        if (parent[i] < 0)
            continue;
        aether_c_close(stdio.descriptors[i]);
        if (pid < 0)
            aether_c_close(parent[i]);
    }
    free(path);
    free(pwd);
    free(directory);
    free(envp);
    free(argv);
    free(requested_dir);
    free(environment);
    free(arguments);
    free(program);
    return pid;
}

#define HANDLE(name) Java_java_lang_ProcessHandleImpl_##name

JNIEXPORT void JNICALL HANDLE(initNative)(JNIEnv *env, jclass type) {}

JNIEXPORT jlong JNICALL HANDLE(getCurrentPid0)(JNIEnv *env, jclass type) {
    return current_pid();
}

JNIEXPORT jlong JNICALL HANDLE(isAlive0)(JNIEnv *env, jclass type, jlong pid) {
    if (pid == current_pid())
        return 0;
    struct child_process *child = acquire_child(pid);
    if (!child)
        return -1;
    struct aether_program_info info;
    int status = aether_program_info(child->anchor, &info);
    jlong start =
        status || info.state == AETHER_PROGRAM_DEAD ? -1 : child->start;
    release_child(child);
    return start;
}

JNIEXPORT jlong JNICALL HANDLE(parent0)(JNIEnv *env, jclass type, jlong pid,
                                        jlong start) {
    struct child_process *child = acquire_child(pid);
    if (!child)
        return -1;
    jlong parent = child->start == start || start == 0 ? current_pid() : -1;
    release_child(child);
    return parent;
}

JNIEXPORT jboolean JNICALL HANDLE(destroy0)(JNIEnv *env, jclass type, jlong pid,
                                            jlong start, jboolean force) {
    struct child_process *child = acquire_child(pid);
    if (!child)
        return JNI_FALSE;
    int status = (start == 0 || child->start == start)
                     ? aether_stop_program(child->anchor, 1)
                     : AETHER_NOT_FOUND;
    release_child(child);
    return status == AETHER_OK;
}

JNIEXPORT jint JNICALL HANDLE(waitForProcessExit0)(JNIEnv *env, jclass type,
                                                   jlong pid, jboolean reap) {
    const jint not_a_child = -2;
    struct child_process *child = acquire_child(pid);
    if (!child)
        return not_a_child;
    struct aether_program_info info;
    int status;
    do {
        status = aether_wait_programs(&child->anchor, 1, NULL, 0,
                                      AETHER_WAIT_FOREVER);
    } while (status == AETHER_INTERRUPTED || status == AETHER_BUSY);
    if (!status)
        status = aether_program_info(child->anchor, &info);
    if (!status && reap)
        reap_child(child);
    release_child(child);
    return status ? -1 : (jint)info.exit_code;
}

static void set_process(JNIEnv *env, jsize index, jlongArray ids,
                        jlongArray parents, jlongArray times, jlong id,
                        jlong parent, jlong time) {
    (*env)->SetLongArrayRegion(env, ids, index, 1, &id);
    if (parents)
        (*env)->SetLongArrayRegion(env, parents, index, 1, &parent);
    if (times)
        (*env)->SetLongArrayRegion(env, times, index, 1, &time);
}

JNIEXPORT jint JNICALL HANDLE(getProcessPids0)(JNIEnv *env, jclass type,
                                               jlong parent, jlongArray ids,
                                               jlongArray parents,
                                               jlongArray times) {
    jlong self = current_pid();
    if (parent != 0 && parent != self)
        return 0;
    jsize capacity = (*env)->GetArrayLength(env, ids);
    jsize count = 0;
    if (parent == 0 && self > 0) {
        if (capacity)
            set_process(env, count, ids, parents, times, self, -1, 0);
        ++count;
    }
    ulock_lock(&children_lock);
    for (struct child_process *child = children; child && count < INT32_MAX;
         child = child->next) {
        struct aether_program_info info;
        if (aether_program_info(child->anchor, &info) ||
            info.state == AETHER_PROGRAM_DEAD)
            continue;
        if (count < capacity)
            set_process(env, count, ids, parents, times, child->pid, self,
                        child->start);
        ++count;
    }
    ulock_unlock(&children_lock);
    return count;
}

JNIEXPORT void JNICALL
Java_java_lang_ProcessHandleImpl_00024Info_initIDs(JNIEnv *env, jclass type) {
    info_start_id = (*env)->GetFieldID(env, type, "startTime", "J");
    info_runtime_id = (*env)->GetFieldID(env, type, "totalTime", "J");
    info_command_id =
        (*env)->GetFieldID(env, type, "command", "Ljava/lang/String;");
}

JNIEXPORT void JNICALL Java_java_lang_ProcessHandleImpl_00024Info_info0(
    JNIEnv *env, jobject self, jlong pid) {
    if (pid == current_pid()) {
        const char *path = aether_executable_path();
        if (path) {
            jstring command = JNU_NewStringPlatform(env, path);
            if (command)
                (*env)->SetObjectField(env, self, info_command_id, command);
        }
        (*env)->SetLongField(env, self, info_start_id, 0);
        return;
    }
    struct child_process *child = acquire_child(pid);
    if (!child)
        return;
    struct aether_thread_info info;
    if (aether_thread_info(child->anchor, &info) == AETHER_OK)
        (*env)->SetLongField(env, self, info_runtime_id,
                             (jlong)info.runtime_ns);
    (*env)->SetLongField(env, self, info_start_id, child->start);
    release_child(child);
}
