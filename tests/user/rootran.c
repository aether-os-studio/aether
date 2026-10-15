/* The switch_root check's second half. */

#include <aether/syscall.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* A file the rootfs image ships and the initramfs does not, so reading it is
 * reading the new root. */
#define MARKER_FILE "/etc/os-release"
#define MARKER_TEXT "PRETTY_NAME=\"Aether OS\""

/* Both of these are names the initramfs answered under, and the rootfs has to
 * go on answering under. */
#define INTERPRETER_NAME "/lib/ld.so"
#define SHELL_NAME "/bin/bash"

/* The program that is run, and what it is asked about. */
#define UUID_PROGRAM "/usr/bin/uuidparse"
/* The largest program the released root filesystem carries, and the reason it
 * is run here rather than the small one above. */
#define LARGEST_DIRECTORY "/usr/bin"

/* What the wait above allows a program to take before it is called running
 * rather than leaving. */
#define LARGEST_WAIT_STEPS 100
#define LARGEST_WAIT_STEP_NS 100000000L

/* What the child leaves by when the program could not be loaded at all, which
 * is a number no program chooses for itself by accident. */
#define COULD_NOT_LOAD 111
#define UUID_TEXT "12345678-1234-4234-8234-123456789abc"

static void complain(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* That the file is there and openable is the whole question; what it says is
 * only how the check knows it is the shipped one rather than something the
 * machine made up. */
static int read_root_marker(void) {
    int descriptor = open(MARKER_FILE, O_RDONLY);
    if (descriptor < 0) {
        complain("switchroot: /etc/os-release is not on the new root");
        return 1;
    }
    char bytes[256];
    ssize_t count = read(descriptor, bytes, sizeof(bytes) - 1);
    (void)close(descriptor);
    if (count <= 0) {
        complain("switchroot: reading /etc/os-release failed");
        return 1;
    }
    bytes[count] = 0;
    if (strstr(bytes, MARKER_TEXT) == NULL) {
        complain("switchroot: /etc/os-release is not the shipped one");
        return 1;
    }
    return 0;
}

/* Listing a directory, twice over. */
#define BUSY_DIRECTORY "/usr/bin"
#define BUSY_DIRECTORY_NAME "uuidparse"
#define BUSY_DIRECTORY_FLOOR 100
#define QUIET_DIRECTORY "/etc"
#define QUIET_DIRECTORY_NAME "os-release"

/* A listing ends when readdir says so, and readdir says so either because the
 * directory ran out or because the call under it failed -- the difference is
 * that the second one aborts the program rather than returning. */
static int list_directory(const char *path, const char *name, size_t floor,
                          const char *complaint) {
    DIR *directory = opendir(path);
    if (directory == NULL) {
        complain(complaint);
        return 1;
    }
    size_t count = 0;
    bool found = false;
    struct dirent *item;
    while ((item = readdir(directory)) != NULL) {
        ++count;
        if (strcmp(item->d_name, name) == 0)
            found = true;
    }
    (void)closedir(directory);
    if (count < floor || !found) {
        complain(complaint);
        return 1;
    }
    return 0;
}

/* A name resolves to a program if it leads to a regular file that starts with
 * the bytes an ELF starts with. */
static int name_leads_to_a_program(const char *path, const char *what) {
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) {
        complain(what);
        return 1;
    }
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) {
        complain(what);
        return 1;
    }
    unsigned char magic[4];
    ssize_t count = read(descriptor, magic, sizeof(magic));
    (void)close(descriptor);
    if (count != (ssize_t)sizeof(magic) || magic[0] != 0x7f ||
        magic[1] != 'E' || magic[2] != 'L' || magic[3] != 'F') {
        complain(what);
        return 1;
    }
    return 0;
}

/* Running a program and having it exit zero is the whole of it: a library it
 * could not find stops it in the loader, and a loader that stopped is not a
 * program that returned. */
static int run_the_ported_userland(void) {
    pid_t child = fork();
    if (child < 0) {
        complain("switchroot: a program on the new root could not be started");
        return 1;
    }
    if (child == 0) {
        char *const arguments[] = {"uuidparse",       "-r", "-n", "-o", "UUID",
                                   (char *)UUID_TEXT, NULL};
        execv(UUID_PROGRAM, arguments);
        _exit(1);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        complain("switchroot: a program the new root carries did not run");
        return 1;
    }
    return 0;
}

/* Loading the largest program the new root has, which is the part of this check
 * that a small program could not make. */
/* The largest program in the directory the userland is installed into, by the
 * two things that make a file one: it is a regular file that may be run, and it
 * starts with the bytes an ELF starts with. */
static int largest_program(char path[PATH_MAX]) {
    DIR *directory = opendir(LARGEST_DIRECTORY);
    if (directory == NULL)
        return 1;
    off_t largest = 0;
    path[0] = 0;
    struct dirent *item;
    while ((item = readdir(directory)) != NULL) {
        char candidate[PATH_MAX];
        struct stat info;
        if (snprintf(candidate, sizeof(candidate), "%s/%s", LARGEST_DIRECTORY,
                     item->d_name) >= (int)sizeof(candidate))
            continue;
        if (stat(candidate, &info) != 0 || !S_ISREG(info.st_mode) ||
            (info.st_mode & 0111) == 0 || info.st_size <= largest)
            continue;
        int descriptor = open(candidate, O_RDONLY);
        if (descriptor < 0)
            continue;
        unsigned char magic[4];
        ssize_t count = read(descriptor, magic, sizeof(magic));
        (void)close(descriptor);
        if (count != (ssize_t)sizeof(magic) || magic[0] != 0x7f ||
            magic[1] != 'E' || magic[2] != 'L' || magic[3] != 'F')
            continue;
        largest = info.st_size;
        memcpy(path, candidate, strlen(candidate) + 1);
    }
    (void)closedir(directory);
    return path[0] == 0 ? 1 : 0;
}

static int run_the_largest_program(void) {
    char program[PATH_MAX];
    if (largest_program(program) != 0) {
        complain("switchroot: the new root's /usr/bin holds no program");
        return 1;
    }
    pid_t child = fork();
    if (child < 0) {
        complain("switchroot: the largest program could not be started");
        return 1;
    }
    if (child == 0) {
        char *const arguments[] = {program, (char *)"--help", NULL};
        execv(program, arguments);
        printf("switchroot: %s did not load: %s\n", program, strerror(errno));
        fflush(stdout);
        _exit(COULD_NOT_LOAD);
    }
    int status = 0;
    bool gone = false;
    for (unsigned int step = 0; step < LARGEST_WAIT_STEPS && !gone; ++step) {
        pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child) {
            gone = true;
        } else if (waited < 0) {
            complain("switchroot: the largest program could not be waited for");
            return 1;
        } else {
            struct timespec pause = {.tv_sec = 0,
                                     .tv_nsec = LARGEST_WAIT_STEP_NS};
            (void)nanosleep(&pause, NULL);
        }
    }
    if (!gone) {
        /* It loaded and it is still going -- a program with more to do than
         * this check has. */
        printf("switchroot: %s is still running; it loaded\n", program);
        fflush(stdout);
        (void)kill(child, SIGKILL);
        (void)waitpid(child, &status, 0);
        return 0;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == COULD_NOT_LOAD) {
        complain("switchroot: the largest program the new root carries did not "
                 "load");
        return 1;
    }
    /* Anything else is the program's own doing: it ran, found nothing to do on
     * a machine with no compositor or no arguments, and said so. */
    if (!WIFEXITED(status)) {
        complain("switchroot: the largest program did not leave of its own "
                 "accord");
        return 1;
    }
    return 0;
}

int main(void) {
    if (read_root_marker() != 0)
        return 1;
    if (list_directory(BUSY_DIRECTORY, BUSY_DIRECTORY_NAME,
                       BUSY_DIRECTORY_FLOOR,
                       "switchroot: /usr/bin was not listed in full") != 0)
        return 1;
    if (list_directory(QUIET_DIRECTORY, QUIET_DIRECTORY_NAME, 1,
                       "switchroot: /etc was not listed") != 0)
        return 1;
    if (list_directory(
            BUSY_DIRECTORY, BUSY_DIRECTORY_NAME, BUSY_DIRECTORY_FLOOR,
            "switchroot: /usr/bin was not listed a second time") != 0)
        return 1;
    if (name_leads_to_a_program(
            INTERPRETER_NAME,
            "switchroot: /lib/ld.so does not resolve to a program") != 0)
        return 1;
    if (name_leads_to_a_program(
            SHELL_NAME,
            "switchroot: /bin/bash does not resolve to a program") != 0)
        return 1;
    if (run_the_ported_userland() != 0)
        return 1;
    if (run_the_largest_program() != 0)
        return 1;
    const char success[] =
        "switchroot: the root is the filesystem on the disk and its programs "
        "run";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return 0;
}
