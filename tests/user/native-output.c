#include <aether/boot.h>
#include <aether/format.h>
#include <aether/syscall.h>
#include <fcntl.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(unsigned line) {
    char message[64];
    int length = usnprintf(message, sizeof(message),
                           "native output: check failed at line %u", line);
    (void)aether_log_print(AETHER_LOG_ERROR, message, (size_t)length);
    _exit(1);
}

#define CHECK(value)                                                           \
    do {                                                                       \
        if (!(value))                                                          \
            fail(__LINE__);                                                    \
    } while (0)

static void child_status(pid_t child, int code) {
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          WEXITSTATUS(status) == code);
}

static void read_exact(int fd, char *buffer, size_t length) {
    while (length) {
        ssize_t count = read(fd, buffer, length);
        CHECK(count > 0);
        buffer += count;
        length -= (size_t)count;
    }
}

static void terminal(void) {
    int master;
    pid_t child = forkpty(&master, NULL, NULL, NULL);
    CHECK(child >= 0);
    if (!child) {
        execv("/bin/ab", (char *const[]){"/bin/ab", "-V", NULL});
        fail(__LINE__);
    }
    static const char expected[] =
        "This is ApacheBench, Version 2.3 (Aether)\r\n";
    char actual[sizeof(expected) - 1];
    read_exact(master, actual, sizeof(actual));
    CHECK(memcmp(actual, expected, sizeof(actual)) == 0);
    CHECK(read(master, actual, sizeof(actual)) == 0);
    CHECK(close(master) == 0);
    child_status(child, 0);
}

static void pipeline(void) {
    int ends[2];
    CHECK(pipe(ends) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(close(ends[0]) == 0 &&
              dup2(ends[1], STDOUT_FILENO) == STDOUT_FILENO);
        CHECK(close(ends[1]) == 0);
        execv("/bin/sqlite3",
              (char *const[]){"/bin/sqlite3", ":memory:",
                              "SELECT printf('%.*c', 18000, 'x'), 42;", NULL});
        fail(__LINE__);
    }
    CHECK(close(ends[1]) == 0);
    char data[1200];
    for (unsigned i = 0; i < 15; ++i) {
        read_exact(ends[0], data, sizeof(data));
        for (size_t j = 0; j < sizeof(data); ++j)
            CHECK(data[j] == 'x');
    }
    read_exact(ends[0], data, 4);
    CHECK(memcmp(data, "|42\n", 4) == 0 &&
          read(ends[0], data, sizeof(data)) == 0);
    CHECK(close(ends[0]) == 0);
    child_status(child, 0);
}

static void redirect_file(void) {
    int file = open("/output", O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(file >= 0);
    CHECK(write(file, "start\n", 6) == 6);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(dup2(file, STDERR_FILENO) == STDERR_FILENO && close(file) == 0);
        CHECK(dup2(STDERR_FILENO, STDOUT_FILENO) == STDOUT_FILENO &&
              close(STDERR_FILENO) == 0);
        execv("/bin/sqlite3",
              (char *const[]){"/bin/sqlite3", ":memory:", "SELECT 7;", NULL});
        fail(__LINE__);
    }
    child_status(child, 0);
    CHECK(write(file, "end\n", 4) == 4 && close(file) == 0);
    file = open("/output", O_RDONLY);
    CHECK(file >= 0);
    char data[sizeof("start\n7\nend\n") - 1];
    read_exact(file, data, sizeof(data));
    CHECK(memcmp(data, "start\n7\nend\n", sizeof(data)) == 0 &&
          read(file, data, sizeof(data)) == 0);
    CHECK(close(file) == 0 && unlink("/output") == 0);
}

static void redirect_error(void) {
    int ends[2];
    CHECK(pipe(ends) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(close(STDOUT_FILENO) == 0 && close(ends[0]) == 0);
        CHECK(dup2(ends[1], STDERR_FILENO) == STDERR_FILENO &&
              close(ends[1]) == 0);
        execv("/bin/sqlite3", (char *const[]){"/bin/sqlite3", ":memory:",
                                              "SELECT missing_column;", NULL});
        fail(__LINE__);
    }
    CHECK(close(ends[1]) == 0);
    static const char expected[] = "no such column: missing_column\n";
    char data[sizeof(expected) - 1];
    read_exact(ends[0], data, sizeof(data));
    CHECK(memcmp(data, expected, sizeof(data)) == 0 &&
          read(ends[0], data, sizeof(data)) == 0);
    CHECK(close(ends[0]) == 0);
    child_status(child, 1);
}

int port_main(int argc, char **argv, char **envp) {
    (void)argc;
    (void)argv;
    (void)envp;
    terminal();
    pipeline();
    redirect_file();
    redirect_error();
    static const char message[] =
        "native output: PTY, pipe and file redirection passed";
    return aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
}
