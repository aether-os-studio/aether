/* A command built only from the installed source-port SDK. */
#include <aether/boot.h>
#include <aether/syscall.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <poll.h>
#include <port-ipc.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Noreturn void fail(int line) {
    char message[96];
    int n = snprintf(message, sizeof(message),
                     "port: failure at line %d (errno %d)", line, errno);
    (void)aether_log_print(AETHER_LOG_ERROR, message, (size_t)n);
    _exit(1);
}

#define CHECK(expr)                                                            \
    do {                                                                       \
        if (!(expr))                                                           \
            fail(__LINE__);                                                    \
    } while (0)

static void calendar(void) {
    time_t t = -1;
    struct tm broken;
    CHECK(gmtime_r(&t, &broken) == &broken);
    char date[64];
    CHECK(strftime(date, sizeof(date), "%F %T %z", &broken) > 0);
    CHECK(!strcmp(date, "1969-12-31 23:59:59 +0000"));
    broken = (struct tm){.tm_year = 100, .tm_mon = 1, .tm_mday = 29};
    CHECK(timegm(&broken) == 951782400 && broken.tm_wday == 2);
    CHECK(strftime(date, sizeof(date), "%a %b %j", &broken) > 0);
    CHECK(!strcmp(date, "Tue Feb 060"));
    CHECK(!strftime(date, 3, "%Y", &broken));
    t = 1609459200;
    CHECK(strftime(date, sizeof(date), "%G-W%V-%u", localtime(&t)) > 0);
    CHECK(!strcmp(date, "2020-W53-5"));
}

static void variables(void) {
    CHECK(getenv("HOME") && !strcmp(getenv("HOME"), "/"));
    CHECK(setenv("PORT_TEST", "first", 0) == 0);
    CHECK(setenv("PORT_TEST", "ignored", 0) == 0);
    CHECK(!strcmp(getenv("PORT_TEST"), "first"));
    char pair[] = "PORT_TEST=borrowed";
    CHECK(putenv(pair) == 0);
    pair[10] = 'B';
    CHECK(!strcmp(getenv("PORT_TEST"), "Borrowed"));
    CHECK(unsetenv("PORT_TEST") == 0 && !getenv("PORT_TEST"));
    CHECK(setenv("NOT=VALID", "no", 0) == -1 && errno == EINVAL);
    CHECK(setenv("PORT_TEST", "inherited", 1) == 0);
    char path[] = "/tmp/a///b/";
    CHECK(!strcmp(basename(path), "b"));
    CHECK(!strcmp(dirname(path), "/tmp/a"));
    jmp_buf buf;
    int value = setjmp(buf);
    if (!value)
        longjmp(buf, 17);
    CHECK(value == 17);
}

static void streams(void) {
    char temp[] = "file-XXXXXX";
    int fd = mkstemp(temp);
    CHECK(fd >= 0);
    CHECK(fchmod(fd, 0640) == 0);
    struct stat st;
    CHECK(!fstat(fd, &st) && (st.st_mode & 0777U) == 0640);
    FILE *file = fdopen(fd, "w+");
    CHECK(file);
    char area[7];
    CHECK(!setvbuf(file, area, _IOFBF, sizeof(area)));
    CHECK(fprintf(file, "first\nsecond\n") == 13);
    CHECK(ftell(file) == 13 && !fflush(file));
    CHECK(!fstat(fd, &st) && st.st_size == 13);
    rewind(file);
    char *line = NULL;
    size_t size = 0;
    CHECK(getline(&line, &size, file) == 6 && !strcmp(line, "first\n"));
    CHECK(ftell(file) == 6);
    CHECK(!fseek(file, 0, SEEK_CUR));
    CHECK(getline(&line, &size, file) == 7 && !strcmp(line, "second\n"));
    CHECK(fgetc(file) == EOF && feof(file) && !ferror(file));
    free(line);
    CHECK(!unlink(temp));
    CHECK(!fseek(file, 1, SEEK_SET) && fgetc(file) == 'i');
    CHECK(!fclose(file));
}

static void channel_pipe(void) {
    int channel[2], ends[2];
    CHECK(!port_pair(channel) && !pipe2(ends, O_NONBLOCK));
    CHECK(port_send(channel[0], "a", 1, ends[1]) == 1);
    CHECK(!close(ends[1]));
    char byte;
    CHECK(read(ends[0], &byte, 1) < 0 && errno == EAGAIN);
    struct port_packet p;
    CHECK(port_receive(channel[1], &p) == 1 && p.fd >= 0 && p.size == 1 &&
          p.data[0] == 'a');
    CHECK(port_send(channel[1], NULL, 0, p.fd) == 0 && !close(p.fd));
    CHECK(port_receive(channel[0], &p) == 1 && p.fd >= 0);
    CHECK(fcntl(p.fd, F_GETFL) & O_NONBLOCK);
    CHECK(write(p.fd, "b", 1) == 1 && !close(p.fd));
    CHECK(read(ends[0], &byte, 1) == 1 && byte == 'b');
    CHECK(read(ends[0], &byte, 1) == 0);
    CHECK(!close(ends[0]) && !close(channel[0]) && !close(channel[1]));
}

static void channel_stream(void) {
    int fds[2];
    CHECK(port_pair(fds) == 0);
    size_t length = AETHER_PAGE_SIZE * 3 + 37;
    unsigned char *data = malloc(length), *received = malloc(length);
    CHECK(data && received);
    for (size_t i = 0; i < length; ++i)
        data[i] = (unsigned char)(i * 17 + i / 251);

    /* Leave a partially consumed packet in front of an inline write and
     * a larger mapping. POLLIN must cover bytes outside the IPC queue. */
    size_t first = AETHER_PAGE_SIZE - 19;
    struct iovec parts[] = {{data, first},
                            {data + first, 7},
                            {data + first + 7, length - first - 7}};
    CHECK(port_stream_writev(fds[0], parts, 1) == (ssize_t)first);
    CHECK(port_stream_read(fds[1], received, 13) == 13);
    struct pollfd reader = {fds[1], POLLIN, 0};
    CHECK(poll(&reader, 1, 0) == 1 && (reader.revents & POLLIN));
    int a = port_memory_create(AETHER_PAGE_SIZE);
    int b = port_memory_create(2 * AETHER_PAGE_SIZE);
    CHECK(a >= 0 && b >= 0);
    CHECK(port_send(fds[0], NULL, 0, a) == 0 && !close(a));
    CHECK(port_stream_writev(fds[0], parts + 1, 1) == 7);
    CHECK(port_send(fds[0], NULL, 0, b) == 0 && !close(b));
    CHECK(port_stream_writev(fds[0], parts + 2, 1) ==
          (ssize_t)parts[2].iov_len);
    CHECK(port_stream_read(fds[1], received + 13, length - 13) ==
          (ssize_t)(length - 13));
    CHECK(!memcmp(received, data, length));
    struct stat st;
    a = port_stream_take_fd(fds[1]);
    b = port_stream_take_fd(fds[1]);
    CHECK(a >= 0 && b >= 0 && a != b);
    CHECK(!fstat(a, &st) && st.st_size == AETHER_PAGE_SIZE);
    CHECK(!fstat(b, &st) && st.st_size == 2 * AETHER_PAGE_SIZE);
    CHECK(!close(a) && !close(b));
    CHECK(port_stream_take_fd(fds[1]) == -1 && errno == EAGAIN);

    /* Reuse a wrapping lane with mismatched read and write boundaries. */
    for (size_t i = 1; i < 19; ++i) {
        data[first] = (unsigned char)i;
        CHECK(port_stream_writev(fds[0], parts, 3) == (ssize_t)length);
        CHECK(port_stream_read(fds[1], received, i) == (ssize_t)i);
        CHECK(port_stream_read(fds[1], received + i, length - i) ==
              (ssize_t)(length - i));
        CHECK(!memcmp(received, data, length));
    }
    CHECK(port_stream_writev(fds[0], parts, 3) == (ssize_t)length);
    CHECK(!close(fds[0]));
    CHECK(port_stream_read(fds[1], received, length) == (ssize_t)length);
    CHECK(!memcmp(received, data, length));
    CHECK(!port_stream_read(fds[1], received, 1));
    CHECK(!close(fds[1]));
    free(received);
    free(data);
}

static void channels(void) {
    int ends[2];
    CHECK(!pipe(ends));
    struct pollfd events[] = {{.fd = ends[0], .events = POLLIN},
                              {.fd = ends[1], .events = POLLOUT}};
    CHECK(poll(events, 2, 0) == 1 && events[1].revents == POLLOUT);
    CHECK(poll(events, 1, 1) == 0);
    CHECK(!fcntl(ends[0], F_SETFL, O_NONBLOCK));
    char byte;
    CHECK(read(ends[0], &byte, 1) == -1 && errno == EAGAIN);
    CHECK(!fcntl(ends[0], F_SETFL, 0));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ends[0]);
        usleep(10000);
        CHECK(write(ends[1], "q", 1) == 1);
        _exit(34);
    }
    CHECK(!close(ends[1]));
    CHECK(poll(events, 1, 2000) == 1 && (events[0].revents & POLLIN));
    CHECK(read(ends[0], &byte, 1) == 1 && byte == 'q');
    CHECK(!read(ends[0], &byte, 1) && !close(ends[0]));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WEXITSTATUS(status) == 34);
}

static volatile sig_atomic_t fired;
static void catch_alarm(int sig) { fired = sig; }

static void timers(void) {
#if defined(__x86_64__)
    for (unsigned op = AETHER_THREAD_READ_TLS; op <= AETHER_THREAD_READ_AUX;
         op += 2) {
        CHECK(aether_thread_pointer(op, 0) ==
              aether_call6(AETHER_SYS_THREAD_POINTER, op, 0, 0, 0, 0, 0));
        CHECK(aether_thread_pointer(op, 1) == AETHER_INVALID);
    }
#endif
    struct timespec ts;
    CHECK(clock_gettime(123, &ts) == -1 && errno == EINVAL);
    CHECK(nanosleep(&(struct timespec){0, 1000000000}, NULL) == -1 &&
          errno == EINVAL);
    CHECK(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts));
    CHECK(clock() >= ts.tv_sec * CLOCKS_PER_SEC + ts.tv_nsec / 1000);
    CHECK(signal(SIGALRM, catch_alarm) == SIG_DFL);
    CHECK(!alarm(1));
    CHECK(poll(NULL, 0, -1) == -1 && errno == EINTR && fired == SIGALRM);
    fired = 0;
    CHECK(!alarm(1));
    CHECK(nanosleep(&(struct timespec){5, 0}, &ts) == -1 && errno == EINTR);
    CHECK(fired == SIGALRM && ts.tv_sec > 0 && ts.tv_sec < 5 && !alarm(0));
    CHECK(signal(SIGALRM, SIG_DFL) == catch_alarm);

    struct tms t;
    CHECK(times(&t) >= 0 && t.tms_utime > 0 && t.tms_cutime > 0);
    struct rusage usage;
    CHECK(!getrusage(RUSAGE_SELF, &usage));
    CHECK(usage.ru_utime.tv_sec * CLOCKS_PER_SEC + usage.ru_utime.tv_usec >=
          t.tms_utime);
    CHECK(!getrusage(RUSAGE_CHILDREN, &usage));
    CHECK(usage.ru_utime.tv_sec * CLOCKS_PER_SEC + usage.ru_utime.tv_usec ==
          t.tms_cutime);
    CHECK(getrusage(17, &usage) == -1 && errno == EINVAL);
}

/* The reader must see hangup even if the writer never runs its exit path. */
static void abrupt_close(void) {
    int pair[2];
    CHECK(!pipe(pair));
    int other = dup(pair[1]);
    CHECK(other >= 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        close(pair[1]);
        CHECK(write(other, "!", 1) == 1);
        for (;;)
            sleep(5);
    }
    close(other);
    close(pair[1]);
    char byte;
    CHECK(read(pair[0], &byte, 1) == 1 && byte == '!');
    int status;
    CHECK(waitpid(child, &status, WNOHANG) == 0);
    CHECK(!kill(child, SIGKILL));
    struct pollfd events = {.fd = pair[0], .events = POLLIN};
    CHECK(poll(&events, 1, 3000) == 1 && (events.revents & POLLHUP));
    CHECK(!read(pair[0], &byte, 1) && !close(pair[0]));
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(wait(NULL) == -1 && errno == ECHILD);
}

static int replaced(char **argv) {
    CHECK(atoi(argv[2]) == getpid() && atoi(argv[3]) == getpgrp());
    struct aether_program_info info;
    CHECK(!aether_program_info(aether_entry_bootstrap()->self, &info));
    CHECK(info.identifier == (uint64_t)getpid());
    CHECK(signal(SIGUSR1, SIG_DFL) == SIG_IGN);
    sigset_t mask;
    CHECK(!sigprocmask(SIG_SETMASK, NULL, &mask) &&
          sigismember(&mask, SIGUSR2));
    CHECK(!sigpending(&mask) && sigismember(&mask, SIGUSR2));
    CHECK(alarm(0) > 0);
    int status;
    CHECK(waitpid(atoi(argv[4]), &status, 0) == atoi(argv[4]));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 37);
    return 61;
}

/* Test a private snapshot of a writable executable. Reject corrupt inputs
 * before touching the old process, including dependencies outside /lib. */
static void images(void) {
    const char *path = "/tests/port.elf";
    int source = open(path, O_RDONLY);
    struct stat st;
    CHECK(source >= 0 && !fstat(source, &st) && st.st_size > 0);
    size_t size = (size_t)st.st_size;
    char *image = malloc(size);
    CHECK(image && read(source, image, size) == (ssize_t)size &&
          !close(source));
    char candidate[] = "command-XXXXXX";
    int fd = mkstemp(candidate);
    char *args[] = {candidate, "replaced", NULL};
    CHECK(fd >= 0 && !fchmod(fd, 0700));
    CHECK(write(fd, image, 9) == 9);
    CHECK(execv(candidate, args) == -1 && errno == ENOEXEC);
    const char soname[] = "libport.so.1";
    size_t at = 0;
    while (at + sizeof(soname) <= size &&
           memcmp(image + at, soname, sizeof(soname)))
        ++at;
    CHECK(at + sizeof(soname) <= size);
    image[at] = '.';
    CHECK(!lseek(fd, 0, SEEK_SET) && write(fd, image, size) == (ssize_t)size);
    CHECK(execv(candidate, args) == -1 && errno == ENOEXEC);
    CHECK(lseek(fd, (off_t)at, SEEK_SET) == (off_t)at &&
          write(fd, "q", 1) == 1);
    CHECK(execv(candidate, args) == -1 && errno == ENOENT);
    CHECK(lseek(fd, (off_t)at, SEEK_SET) == (off_t)at &&
          write(fd, "l", 1) == 1);
    CHECK(!close(fd));
    free(image);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pid_t grandchild = fork();
        CHECK(grandchild >= 0);
        if (!grandchild)
            _exit(37);
        sigset_t set;
        CHECK(!sigemptyset(&set) && !sigaddset(&set, SIGUSR2));
        CHECK(!sigprocmask(SIG_BLOCK, &set, NULL));
        CHECK(signal(SIGUSR1, SIG_IGN) == SIG_DFL && !raise(SIGUSR2));
        CHECK(!alarm(40));
        char self[16], group[16], desc[16];
        snprintf(self, sizeof(self), "%d", getpid());
        snprintf(group, sizeof(group), "%d", getpgrp());
        snprintf(desc, sizeof(desc), "%d", grandchild);
        execv(candidate,
              (char *[]){candidate, "replaced", self, group, desc, NULL});
        fail(__LINE__);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          WEXITSTATUS(status) == 61);
    CHECK(!unlink(candidate));
}

enum { ARGUMENTS = 1025, STRING_BYTES = 100 };
static int child_run(int argc, char **argv) {
    CHECK(argc == ARGUMENTS && !argv[argc]);
    for (int i = 1; i < argc; ++i)
        CHECK(strlen(argv[i]) == STRING_BYTES && argv[i][0] == 'x');
    CHECK(!strcmp(getenv("PORT_TEST"), "inherited"));
    char *dir = getcwd(NULL, 0);
    CHECK(dir && !strncmp(dir, "/tmp/sdk-", 9));
    free(dir);
    char c;
    CHECK(read(300, &c, 1) == 1 && c == 'b');
    CHECK(fcntl(301, F_GETFD) < 0 && errno == EBADF);
    return 45;
}

static void launch(void) {
    int file = open("shared", O_CREAT | O_RDWR | O_EXCL, 0600);
    CHECK(file >= 0 && write(file, "abc", 3) == 3 &&
          lseek(file, 1, SEEK_SET) == 1);
    CHECK(dup2(file, 300) == 300);
    CHECK(fcntl(file, F_DUPFD_CLOEXEC, 301) == 301);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char **argv = calloc(ARGUMENTS + 1, sizeof(*argv));
        char arg[STRING_BYTES + 1];
        memset(arg, 'x', STRING_BYTES);
        arg[STRING_BYTES] = 0;
        CHECK(argv);
        argv[0] = "/tests/port.elf";
        for (int i = 1; i < ARGUMENTS; ++i)
            argv[i] = arg;
        execv(argv[0], argv);
        fail(__LINE__);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 45);
    char c;
    CHECK(read(file, &c, 1) == 1 && c == 'c');
    CHECK(!close(300) && !close(301) && !close(file));
    CHECK(!unlink("shared"));
}

int port_main(int argc, char **argv, char **envp) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    CHECK(!boot->devices && !boot->initramfs && !boot->ddi && envp == environ);
    if (argc == 5 && !strcmp(argv[1], "replaced"))
        return replaced(argv);
    if (argc > 1)
        return child_run(argc, argv);
    variables();
    calendar();
    char temp[] = "/tmp/sdk-XXXXXX";
    CHECK(mkdtemp(temp) && !chdir(temp));
    streams();
    channels();
    channel_pipe();
    channel_stream();
    abrupt_close();
    images();
    timers();
    launch();
    CHECK(!chdir("/") && !rmdir(temp));
    static const char ok[] = "port: shared SDK, streams, inherited "
                             "descriptors, poll and dynamic exec passed";
    return aether_log_print(AETHER_LOG_INFO, ok, sizeof(ok) - 1);
}
