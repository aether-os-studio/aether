#include <errno.h>
#include <fcntl.h>
#include <linux/securebits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/capability.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define ALL_CAPS ((UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1)
#define BIT(cap) (UINT64_C(1) << (cap))

static int failure(const char *step) {
    printf("capability: %s failed, errno=%d\n", step, errno);
    return 1;
}

static int get_sets(pid_t pid, uint64_t sets[3]) {
    struct __user_cap_header_struct header = {
        .version = _LINUX_CAPABILITY_VERSION_3, .pid = pid};
    struct __user_cap_data_struct data[2] = {0};
    if (syscall(SYS_capget, &header, data) != 0)
        return -1;
    sets[0] = data[0].effective | ((uint64_t)data[1].effective << 32);
    sets[1] = data[0].permitted | ((uint64_t)data[1].permitted << 32);
    sets[2] = data[0].inheritable | ((uint64_t)data[1].inheritable << 32);
    return 0;
}

static int set_sets(uint64_t effective, uint64_t permitted,
                    uint64_t inheritable) {
    struct __user_cap_header_struct header = {.version =
                                                  _LINUX_CAPABILITY_VERSION_3};
    struct __user_cap_data_struct data[2] = {
        {.effective = (uint32_t)effective,
         .permitted = (uint32_t)permitted,
         .inheritable = (uint32_t)inheritable},
        {.effective = (uint32_t)(effective >> 32),
         .permitted = (uint32_t)(permitted >> 32),
         .inheritable = (uint32_t)(inheritable >> 32)}};
    return (int)syscall(SYS_capset, &header, data);
}

static bool refused(int result, int error) {
    return result == -1 && errno == error;
}

static int wait_success(pid_t child) {
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child &&
                   WIFEXITED(status) && WEXITSTATUS(status) == 0
               ? 0
               : failure("child");
}

static int current_thread_sets(void) {
    struct __user_cap_header_struct header = {
        .version = _LINUX_CAPABILITY_VERSION_3, .pid = gettid()};
    struct __user_cap_data_struct data[2] = {0};
    uint64_t sets[3];
    if (capget(&header, data) != 0 || get_sets(0, sets) != 0 ||
        (data[0].effective | ((uint64_t)data[1].effective << 32)) != sets[0] ||
        (data[0].permitted | ((uint64_t)data[1].permitted << 32)) != sets[1] ||
        (data[0].inheritable | ((uint64_t)data[1].inheritable << 32)) !=
            sets[2] ||
        capset(&header, data) != 0)
        return failure("capget/capset addressed to current thread");
    return 0;
}

static int restrictions(void) {
    uint64_t sets[3];
    if (!refused(prctl(-1), EINVAL) ||
        !refused((int)syscall(SYS_prctl, -1L, 0L, 0L, 0L, 0L), EINVAL))
        return failure("unknown prctl option");
    if (current_thread_sets() != 0)
        return 1;
    if (get_sets(0, sets) != 0 || sets[0] != ALL_CAPS || sets[1] != ALL_CAPS ||
        sets[2] != 0 ||
        !refused(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE,
                       (unsigned long)CAP_KILL),
                 EPERM))
        return failure("initial sets and ambient constraint");
    if (prctl(PR_CAPBSET_DROP, (unsigned long)CAP_SYS_ADMIN) != 0 ||
        prctl(PR_CAPBSET_READ, (unsigned long)CAP_SYS_ADMIN) != 0 ||
        get_sets(0, sets) != 0 || (sets[1] & BIT(CAP_SYS_ADMIN)) == 0 ||
        !refused(set_sets(ALL_CAPS, ALL_CAPS, BIT(CAP_SYS_ADMIN)), EPERM))
        return failure("bounding drop");
    unsigned long bits =
        SECBIT_NO_CAP_AMBIENT_RAISE | SECBIT_NO_CAP_AMBIENT_RAISE_LOCKED;
    if (prctl(PR_SET_SECUREBITS, bits) != 0 ||
        prctl(PR_GET_SECUREBITS) != (int)bits ||
        !refused(prctl(PR_SET_SECUREBITS, 0UL), EPERM) ||
        prctl(PR_SET_KEEPCAPS, 1UL) != 0 || prctl(PR_GET_KEEPCAPS) != 1 ||
        prctl(PR_SET_SECUREBITS,
              bits | SECBIT_KEEP_CAPS | SECBIT_KEEP_CAPS_LOCKED) != 0 ||
        !refused(prctl(PR_SET_KEEPCAPS, 0UL), EPERM))
        return failure("securebit locks");
    if (prctl(PR_SET_NO_NEW_PRIVS, 1UL) != 0 ||
        prctl(PR_GET_NO_NEW_PRIVS) != 1 ||
        !refused(prctl(PR_SET_NO_NEW_PRIVS, 0UL), EINVAL) ||
        !refused(
            (int)syscall(SYS_prctl, (long)PR_GET_NO_NEW_PRIVS, 0L, 1L, 0L, 0L),
            EINVAL))
        return failure("no_new_privs");
    uint64_t dropped = BIT(CAP_SETUID) | BIT(CAP_SYS_CHROOT) |
                       BIT(CAP_DAC_OVERRIDE) | BIT(CAP_DAC_READ_SEARCH) |
                       BIT(CAP_SYS_ADMIN) | BIT(CAP_SETPCAP);
    uint64_t kept = ALL_CAPS & ~dropped;
    if (set_sets(kept, kept, BIT(CAP_KILL)) != 0 ||
        !refused(set_sets(ALL_CAPS, ALL_CAPS, 0), EPERM) ||
        !refused(setuid(1000), EPERM) || !refused(chroot("/"), EPERM) ||
        !refused(open("/tmp/capability-private", O_RDONLY), EACCES) ||
        !refused(prctl(PR_CAPBSET_DROP, (unsigned long)CAP_KILL), EPERM) ||
        !refused(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE,
                       (unsigned long)CAP_KILL),
                 EPERM))
        return failure("dropped capabilities enforce permissions");
    pid_t child = fork();
    if (child == 0) {
        bool valid = get_sets(0, sets) == 0 && sets[0] == kept &&
                     sets[1] == kept && sets[2] == BIT(CAP_KILL) &&
                     prctl(PR_GET_NO_NEW_PRIVS) == 1 &&
                     prctl(PR_CAPBSET_READ, (unsigned long)CAP_SYS_ADMIN) == 0;
        _exit(valid ? 0 : failure("fork inheritance"));
    }
    return wait_success(child);
}

static int ambient_exec(void) {
    uint64_t sets[3];
    if (set_sets(ALL_CAPS, ALL_CAPS, BIT(CAP_KILL)) != 0 ||
        prctl(PR_SET_KEEPCAPS, 1UL) != 0 || setuid(1000) != 0 ||
        get_sets(0, sets) != 0 || sets[0] != 0 || sets[1] != ALL_CAPS ||
        sets[2] != BIT(CAP_KILL))
        return failure("keepcaps across setuid");
    uid_t real, effective, saved;
    if (getresuid(&real, &effective, &saved) != 0 || real != 1000 ||
        effective != 1000 || saved != 1000 ||
        set_sets(0, BIT(CAP_KILL), BIT(CAP_KILL)) != 0 ||
        prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, (unsigned long)CAP_KILL) !=
            0 ||
        prctl(PR_SET_NO_NEW_PRIVS, 1UL) != 0)
        return failure("ambient raise after dropping uid");
    execl("/tests/capability.elf", "capability", "ambient-exec", NULL);
    return failure("exec");
}

static int after_exec(void) {
    uint64_t sets[3];
    if (current_thread_sets() != 0)
        return 1;
    if (get_sets(0, sets) != 0 || sets[0] != BIT(CAP_KILL) ||
        sets[1] != BIT(CAP_KILL) || sets[2] != BIT(CAP_KILL) ||
        geteuid() != 1000 || prctl(PR_GET_KEEPCAPS) != 0 ||
        prctl(PR_GET_NO_NEW_PRIVS) != 1 ||
        prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, (unsigned long)CAP_KILL) !=
            1 ||
        !refused(setuid(0), EPERM))
        return failure("ambient survives exec");
    cap_t caps = cap_get_proc();
    cap_flag_value_t flag = CAP_CLEAR;
    if (caps == NULL ||
        cap_get_flag(caps, CAP_KILL, CAP_EFFECTIVE, &flag) != 0 ||
        flag != CAP_SET || cap_set_proc(caps) != 0 || cap_free(caps) != 0 ||
        set_sets(0, 0, 0) != 0 ||
        prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, (unsigned long)CAP_KILL) !=
            0 ||
        !refused(set_sets(0, BIT(CAP_KILL), 0), EPERM))
        return failure("cap handles and irreversible permitted drop");
    return 0;
}

int main(int count, char **arguments) {
    if (count == 2 && strcmp(arguments[1], "ambient-exec") == 0)
        return after_exec();
    int file =
        open("/tmp/capability-private", O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (file < 0 || fchmod(file, 0000) != 0 || close(file) != 0)
        return failure("private file setup");
    pid_t child = fork();
    if (child == 0)
        _exit(restrictions());
    if (wait_success(child) != 0)
        return 1;
    child = fork();
    if (child == 0)
        _exit(ambient_exec());
    if (wait_success(child) != 0 || unlink("/tmp/capability-private") != 0)
        return failure("ambient child");
    puts("capability: permission checks, fork and ambient exec passed");
    return 0;
}
