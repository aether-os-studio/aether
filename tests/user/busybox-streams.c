#include <aether/boot.h>
#include <aether/format.h>
#include <aether/syscall.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(unsigned line) {
    char message[64];
    int length = usnprintf(message, sizeof(message),
                           "busybox streams: check failed at line %u", line);
    (void)aether_log_print(AETHER_LOG_ERROR, message, (size_t)length);
    _exit(1);
}

#define CHECK(value)                                                           \
    do {                                                                       \
        if (!(value))                                                          \
            fail(__LINE__);                                                    \
    } while (0)

enum { CHUNKS = 16, LINES_PER_CHUNK = 1024 };
static const char match[] = "match 42\n";
static const char input_line[] = "match 42\nignore\n";
static char chunk[LINES_PER_CHUNK * (sizeof(input_line) - 1)];

static void write_input(void) {
    int fd = open("/grep-input", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    memset(chunk, 'x', sizeof(chunk));
    chunk[sizeof(chunk) - 1] = '\n';
    CHECK(write(fd, chunk, sizeof(chunk)) == sizeof(chunk));
    for (size_t i = 0; i < sizeof(chunk); i += sizeof(input_line) - 1)
        memcpy(chunk + i, input_line, sizeof(input_line) - 1);
    for (unsigned i = 0; i < CHUNKS; ++i)
        CHECK(write(fd, chunk, sizeof(chunk)) == sizeof(chunk));
    CHECK(write(fd, "last", 4) == 4 && close(fd) == 0);
}

static void run_pipeline(void) {
    static const char script[] =
        "export PATH=/bin\n"
        "trap 'printf \"bash line %s failed (%s)\\n\" \"$LINENO\" \"$?\" >&2' "
        "ERR\n"
        "set -eo pipefail\n"
        "dd if=/grep-input bs=32K status=none | grep -E '^match [0-9]+$' | "
        "dd of=/grep-output bs=64K iflag=fullblock status=none\n"
        "dd if=/dev/zero of=/zero-output ibs=3 obs=8 count=5 seek=2 "
        "conv=fsync status=none\n"
        "[[ $(grep -Fx last /grep-input) == last ]]\n"
        "[[ $(grep -F -A 1 -m 1 'match 42' /grep-input) == "
        "$'match 42\\nignore' ]]\n"
        "grep -q '^match [[:digit:]][[:digit:]]$' /grep-input\n"
        "if grep -q absent /grep-input; then exit 1; else [[ $? == 1 ]]; fi\n"
        "if grep -sq match /; then exit 1; else [[ $? == 2 ]]; fi\n"
        "if grep -sq '[' /dev/null; then exit 1; else [[ $? == 2 ]]; fi\n"
        "set +o pipefail\n"
        "dd if=/grep-input bs=32K status=none 2>/dev/null | grep -q match\n";
    int log = open("/stream-errors", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(log >= 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(dup2(log, STDERR_FILENO) == STDERR_FILENO && close(log) == 0);
        execv("/bin/bash", (char *const[]){"bash", "--noprofile", "--norc",
                                           "-c", (char *)script, NULL});
        fail(__LINE__);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        CHECK(lseek(log, 0, SEEK_SET) == 0);
        char error[512];
        ssize_t length = read(log, error, sizeof(error));
        if (length > 0)
            (void)aether_log_print(AETHER_LOG_ERROR, error, (size_t)length);
        fail(__LINE__);
    }
    CHECK(close(log) == 0);
}

static void verify_pipeline(void) {
    int fd = open("/grep-output", O_RDONLY);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < CHUNKS; ++i) {
        const size_t bytes = LINES_PER_CHUNK * (sizeof(match) - 1);
        CHECK(read(fd, chunk, bytes) == (ssize_t)bytes);
        for (size_t j = 0; j < bytes; j += sizeof(match) - 1)
            CHECK(memcmp(chunk + j, match, sizeof(match) - 1) == 0);
    }
    CHECK(read(fd, chunk, 1) == 0 && close(fd) == 0);
    fd = open("/zero-output", O_RDONLY);
    CHECK(fd >= 0 && read(fd, chunk, sizeof(chunk)) == 31 && close(fd) == 0);
    for (unsigned i = 0; i < 31; ++i)
        CHECK(chunk[i] == 0);
}

int port_main(int argc, char **argv, char **envp) {
    (void)argc;
    (void)argv;
    (void)envp;
    write_input();
    run_pipeline();
    verify_pipeline();
    static const char message[] = "busybox streams: dd and grep passed";
    return aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
}
