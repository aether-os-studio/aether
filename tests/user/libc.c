#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <limits.h>
#include <linux/magic.h>
#include <linux/netlink.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/futex.h>
#include <math.h>
#include <mntent.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <libintl.h>
#include <netinet/ether.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/statfs.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <termios.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>
#include <ucontext.h>
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/ipc.h>
#include <aether/posix.h>
#include <aether/syscall.h>

static _Thread_local volatile uint64_t initialized_tls = UINT64_C(0x13579bdf);
static _Thread_local volatile uint8_t zero_tls[64];
static int initialized;

#include <libc-arch.h>

static void io_interrupted(int number);
static int check_nocldstop(void);
static int check_signalfd(void);
static int check_inotify(void);
static int check_waitid(void);

static pthread_mutex_t thread_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t thread_condition = PTHREAD_COND_INITIALIZER;
static unsigned int thread_ready;
static unsigned int thread_counter;
static int thread_start;
static pthread_key_t thread_key;
static unsigned int thread_destructors;

static void thread_destructor(void *value) {
    if (value != NULL)
        __atomic_fetch_add(&thread_destructors, 1, __ATOMIC_RELAXED);
}

static void *thread_worker(void *argument) {
    uintptr_t identifier = (uintptr_t)argument;
    if (initialized_tls != UINT64_C(0x13579bdf) || zero_tls[0] != 0 ||
        pthread_setspecific(thread_key, argument) != 0)
        return NULL;
    initialized_tls = identifier;
    zero_tls[0] = (uint8_t)identifier;
    errno = (int)identifier;
    if (pthread_mutex_lock(&thread_mutex) != 0)
        return NULL;
    ++thread_ready;
    pthread_cond_broadcast(&thread_condition);
    while (!thread_start)
        if (pthread_cond_wait(&thread_condition, &thread_mutex) != 0)
            return NULL;
    pthread_mutex_unlock(&thread_mutex);
    for (unsigned int index = 0; index < 256; ++index) {
        unsigned char *memory = malloc(1024 + identifier);
        if (memory == NULL)
            return NULL;
        memset(memory, (int)identifier, 1024 + identifier);
        if (pthread_mutex_lock(&thread_mutex) != 0)
            return NULL;
        ++thread_counter;
        pthread_mutex_unlock(&thread_mutex);
        free(memory);
    }
    if (initialized_tls != identifier || zero_tls[0] != identifier ||
        errno != (int)identifier || pthread_getspecific(thread_key) != argument)
        return NULL;
    return argument;
}

static int check_threads(void) {
    pthread_t workers[4];
    if (pthread_key_create(&thread_key, thread_destructor) != 0 ||
        pthread_mutex_lock(&thread_mutex) != 0)
        return 1;
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0)
        return 1;
    deadline.tv_nsec = 1000000;
    if (pthread_cond_timedwait(&thread_condition, &thread_mutex, &deadline) !=
        ETIMEDOUT)
        return 1;
    pthread_mutex_unlock(&thread_mutex);
    for (uintptr_t index = 0; index < 4; ++index)
        if (pthread_create(&workers[index], NULL, thread_worker,
                           (void *)(index + 1)) != 0)
            return 1;
    pthread_mutex_lock(&thread_mutex);
    while (thread_ready != 4)
        if (pthread_cond_wait(&thread_condition, &thread_mutex) != 0)
            return 1;
    thread_start = 1;
    pthread_cond_broadcast(&thread_condition);
    pthread_mutex_unlock(&thread_mutex);
    for (uintptr_t index = 0; index < 4; ++index) {
        void *result;
        if (pthread_join(workers[index], &result) != 0 ||
            result != (void *)(index + 1))
            return 1;
    }
    return thread_counter != 1024 || thread_destructors != 4 ||
           initialized_tls != UINT64_C(0x13579bdf) || zero_tls[0] != 0 ||
           pthread_key_delete(thread_key) != 0;
}

struct stack_expectation {
    pthread_t main_thread;
    void *main_base;
    size_t main_size;
    void *base;
    size_t size;
    size_t guard;
};

static int check_stack_attributes(pthread_t thread, void *expected_base,
                                  size_t expected_size, size_t expected_guard,
                                  const void *local) {
    pthread_attr_t attr;
    int error = pthread_getattr_np(thread, &attr);
    if (error != 0)
        return error;
    void *base;
    size_t size, guard;
    error = pthread_attr_getstack(&attr, &base, &size);
    if (error == 0)
        error = pthread_attr_getguardsize(&attr, &guard);
    if (error == 0 &&
        ((expected_base != NULL && base != expected_base) ||
         size != expected_size || guard != expected_guard ||
         (local != NULL && ((uintptr_t)local < (uintptr_t)base ||
                            (uintptr_t)local - (uintptr_t)base >= size))))
        error = EINVAL;
    pthread_attr_destroy(&attr);
    return error;
}

static void *stack_attribute_worker(void *argument) {
    struct stack_expectation *expected = argument;
    int local;
    if (check_stack_attributes(expected->main_thread, expected->main_base,
                               expected->main_size, 0, NULL) != 0 ||
        check_stack_attributes(pthread_self(), expected->base, expected->size,
                               expected->guard, &local) != 0)
        return (void *)1;
    /* A fork from a worker retains that worker's stack, not the exec stack. */
    pid_t child = fork();
    if (child == 0)
        _exit(check_stack_attributes(pthread_self(), expected->base,
                                     expected->size, expected->guard,
                                     &local) != 0);
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return (void *)1;
    return NULL;
}

static int check_thread_stacks(void) {
    int local;
    void *base = (void *)getauxval(AETHER_AT_STACK_BASE);
    size_t size = getauxval(AETHER_AT_STACK_SIZE);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char resident;
    if (base == NULL || size == 0 ||
        check_stack_attributes(pthread_self(), base, size, 0, &local) != 0 ||
        mincore(base, page, &resident) != 0 ||
        mincore((char *)base + size - page, page, &resident) != 0 ||
        mincore((char *)base - page, page, &resident) != -1 || errno != ENOMEM)
        return 1;
    struct rlimit saved;
    if (getrlimit(RLIMIT_STACK, &saved) != 0)
        return 2;
    struct rlimit smaller = saved;
    smaller.rlim_cur = page * 32;
    if (setrlimit(RLIMIT_STACK, &smaller) != 0)
        return 2;
    int error = check_stack_attributes(pthread_self(), base, size, 0, &local);
    if (setrlimit(RLIMIT_STACK, &saved) != 0 || error != 0)
        return 2;
    pid_t child = fork();
    if (child == 0)
        _exit(check_stack_attributes(pthread_self(), base, size, 0, &local) !=
              0);
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 3;

    struct stack_expectation expected = {.main_thread = pthread_self(),
                                         .main_base = base,
                                         .main_size = size,
                                         .size = 256 * 1024,
                                         .guard = page};
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0 ||
        pthread_attr_setstacksize(&attr, expected.size) != 0 ||
        pthread_attr_setguardsize(&attr, page) != 0)
        return 4;
    pthread_t worker;
    void *result;
    if (pthread_create(&worker, &attr, stack_attribute_worker, &expected) !=
            0 ||
        pthread_join(worker, &result) != 0 || result != NULL)
        return 4;

    void *mapping = mmap(NULL, expected.size + 2 * page, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED)
        return 5;
    expected.base = (char *)mapping + page;
    expected.guard = 0; /* User supplied stacks ignore the guard attribute. */
    if (mprotect(expected.base, expected.size, PROT_READ | PROT_WRITE) != 0 ||
        pthread_attr_setstack(&attr, expected.base, expected.size) != 0 ||
        pthread_create(&worker, &attr, stack_attribute_worker, &expected) !=
            0 ||
        pthread_join(worker, &result) != 0 || result != NULL)
        return 5;
    return pthread_attr_destroy(&attr) != 0 ||
           munmap(mapping, expected.size + 2 * page) != 0;
}

static stack_t signal_stack;
static volatile sig_atomic_t signal_stack_calls;
static volatile sig_atomic_t signal_stack_error;
static volatile sig_atomic_t signal_stack_depth;
static volatile sig_atomic_t signal_stack_enabled;
static sigjmp_buf signal_stack_jump;
extern void __longjmp_chk(sigjmp_buf env, int value) __attribute__((noreturn));

#if defined(__x86_64__)
static volatile sig_atomic_t synchronous_signal;

static void illegal_instruction(int number, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    greg_t *registers = uc->uc_mcontext.gregs;
    synchronous_signal =
        number == SIGILL && info->si_code == ILL_ILLOPN &&
        (uintptr_t)info->si_addr == (uintptr_t)registers[REG_RIP] &&
        registers[REG_TRAPNO] == 6 && uc->uc_mcontext.fpregs != NULL;
    registers[REG_RIP] += 2;
}
#endif

static void alternate_jump(int number) {
    (void)number;
    __longjmp_chk(signal_stack_jump, 1);
}

static void alternate_handler(int number, siginfo_t *info, void *context) {
    int local;
    bool onstack = (uintptr_t)&local - (uintptr_t)signal_stack.ss_sp <
                   signal_stack.ss_size;
    stack_t observed, disabled = {.ss_flags = SS_DISABLE};
    ucontext_t *uc = context;
    if (number != SIGUSR2 || info->si_signo != SIGUSR2 ||
        onstack != (signal_stack_enabled != 0) ||
        sigaltstack(NULL, &observed) != 0 ||
        observed.ss_flags != (signal_stack_enabled ? SS_ONSTACK : SS_DISABLE))
        signal_stack_error = 1;
    if (signal_stack_enabled &&
        (observed.ss_sp != signal_stack.ss_sp ||
         observed.ss_size != signal_stack.ss_size ||
         uc->uc_stack.ss_sp != signal_stack.ss_sp ||
         uc->uc_stack.ss_size != signal_stack.ss_size ||
         uc->uc_stack.ss_flags != (signal_stack_depth ? SS_ONSTACK : 0) ||
         sigaltstack(&disabled, NULL) != -1 || errno != EPERM))
        signal_stack_error = 2;
    ++signal_stack_calls;
    if (signal_stack_depth == 0) {
        signal_stack_depth = 1;
        if (raise(SIGUSR2) != 0)
            signal_stack_error = 3;
        signal_stack_depth = 0;
    }
}

static void *alternate_worker(void *unused) {
    (void)unused;
    stack_t observed;
    return sigaltstack(NULL, &observed) != 0 || observed.ss_flags != SS_DISABLE
               ? (void *)1
               : NULL;
}

static int check_signal_stack(void) {
    stack_t saved, observed, disabled = {.ss_flags = SS_DISABLE};
    if (sigaltstack(NULL, &saved) != 0 || saved.ss_flags != SS_DISABLE)
        return 1;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t size = 64 * 1024;
    void *mapping = mmap(NULL, size + 2 * page, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED ||
        mprotect((char *)mapping + page, size, PROT_READ | PROT_WRITE) != 0)
        return 2;
    signal_stack = (stack_t){.ss_sp = (char *)mapping + page, .ss_size = size};
    stack_t invalid = signal_stack;
    invalid.ss_size = MINSIGSTKSZ - 1;
    if (sigaltstack(&invalid, NULL) != -1 || errno != ENOMEM)
        return 3;
    invalid = signal_stack;
    invalid.ss_flags = -1;
    if (sigaltstack(&invalid, NULL) != -1 || errno != EINVAL ||
        syscall(SYS_sigaltstack, &signal_stack, &observed) != 0 ||
        observed.ss_flags != SS_DISABLE)
        return 4;
    struct sigaction action = {.sa_sigaction = alternate_handler,
                               .sa_flags =
                                   SA_ONSTACK | SA_NODEFER | SA_SIGINFO};
    struct sigaction old, returned;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR2, &action, &old) != 0 ||
        sigaction(SIGUSR2, NULL, &returned) != 0 ||
        returned.sa_flags != action.sa_flags)
        return 5;
    signal_stack_enabled = 1;
    if (raise(SIGUSR2) != 0 || signal_stack_calls != 2 || signal_stack_error ||
        sigaltstack(NULL, &observed) != 0 || observed.ss_flags != 0)
        return 6;
    pid_t child = fork();
    if (child == 0) {
        signal_stack_calls = 0;
        _exit(raise(SIGUSR2) != 0 || signal_stack_calls != 2 ||
              signal_stack_error);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 7;
    pthread_t worker;
    void *result;
    if (pthread_create(&worker, NULL, alternate_worker, NULL) != 0 ||
        pthread_join(worker, &result) != 0 || result != NULL)
        return 8;
    struct sigaction jumping = {.sa_handler = alternate_jump,
                                .sa_flags = SA_ONSTACK};
    sigemptyset(&jumping.sa_mask);
    if (sigaction(SIGUSR2, &jumping, NULL) != 0)
        return 9;
    if (sigsetjmp(signal_stack_jump, 1) == 0) {
        raise(SIGUSR2);
        return 9;
    }
    if (sigaltstack(NULL, &observed) != 0 || observed.ss_flags != 0 ||
        sigaction(SIGUSR2, &action, NULL) != 0)
        return 9;
    signal_stack_enabled = 0;
    if (sigaltstack(&disabled, &observed) != 0 || observed.ss_flags != 0 ||
        observed.ss_sp != signal_stack.ss_sp || raise(SIGUSR2) != 0 ||
        signal_stack_calls != 4 || signal_stack_error ||
        sigaction(SIGUSR2, &old, NULL) != 0 ||
        munmap(mapping, size + 2 * page) != 0)
        return 9;
    return 0;
}

static int readonly_segments(struct dl_phdr_info *info, size_t size,
                             void *context) {
    (void)size;
    unsigned int *checked = context;
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    for (size_t index = 0; index < info->dlpi_phnum; ++index) {
        const ElfW(Phdr) *segment = &info->dlpi_phdr[index];
        if (segment->p_type != PT_GNU_RELRO)
            continue;
        uintptr_t begin = (info->dlpi_addr + segment->p_vaddr) & ~(page - 1);
        uintptr_t end =
            (info->dlpi_addr + segment->p_vaddr + segment->p_memsz) &
            ~(page - 1);
        if (end == begin)
            continue;
        if (getentropy((void *)begin, 1) != -1 || errno != EFAULT)
            return 1;
        ++*checked;
    }
    return 0;
}

__attribute__((constructor)) static void initialize(void) {
    unsigned int checked = 0;
    if (initialized_tls == UINT64_C(0x13579bdf) && zero_tls[0] == 0 &&
        dl_iterate_phdr(readonly_segments, &checked) == 0 && checked != 0 &&
        check_threads() == 0)
        initialized = 7;
}

static void *console_reader(void *argument) {
    int descriptor = *(const int *)argument;
    char input[13];
    size_t received = 0;
    while (received < sizeof(input)) {
        ssize_t length =
            read(descriptor, input + received, sizeof(input) - received);
        if (length <= 0)
            return (void *)1;
        received += (size_t)length;
    }
    return memcmp(input, "serial-input\n", sizeof(input)) == 0 ? NULL
                                                               : (void *)1;
}

static int check_console(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0)
        return 43;
    int slave = ioctl(master, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
    int available = -1;
    if (slave < 0 || (fcntl(slave, F_GETFD) & FD_CLOEXEC) == 0 ||
        !isatty(slave) || ioctl(master, FIONREAD, &available) != 0 ||
        available != 0 || write(slave, "peer", 4) != 4 ||
        ioctl(master, FIONREAD, &available) != 0 || available != 4)
        return 43;
    char peer_bytes[4];
    if (read(master, peer_bytes, sizeof(peer_bytes)) != sizeof(peer_bytes) ||
        memcmp(peer_bytes, "peer", sizeof(peer_bytes)) != 0 ||
        ioctl(master, FIONREAD, &available) != 0 || available != 0 ||
        write(master, "ab", 2) != 2 ||
        ioctl(slave, FIONREAD, &available) != 0 || available != 0 ||
        write(master, "\n", 1) != 1 ||
        ioctl(slave, FIONREAD, &available) != 0 || available != 3 ||
        read(slave, peer_bytes, sizeof(peer_bytes)) != 3 ||
        memcmp(peer_bytes, "ab\n", 3) != 0 ||
        ioctl(slave, TIOCGPTPEER, O_RDWR | O_NOCTTY) != -1 || errno != ENOTTY ||
        close(slave) != 0 || close(master) != 0)
        return 43;
    int terminal = open("/dev/console", O_RDWR);
    struct termios cooked, raw;
    struct winsize window = {.ws_row = 30, .ws_col = 100}, observed;
    if (terminal < 0 || !isatty(terminal) ||
        tcgetattr(terminal, &cooked) != 0 || (cooked.c_lflag & ICANON) == 0 ||
        ioctl(terminal, TIOCSWINSZ, &window) != 0 ||
        ioctl(terminal, TIOCGWINSZ, &observed) != 0 || observed.ws_row != 30 ||
        observed.ws_col != 100)
        return 43;
    struct {
        uint32_t flags[4];
        uint8_t line, characters[19];
        uint64_t guard;
    } kernel_attributes = {.guard = UINT64_C(0x123456789abcdef0)};
    if (syscall(SYS_ioctl, (long)terminal, (long)TCGETS, &kernel_attributes) !=
            0 ||
        kernel_attributes.guard != UINT64_C(0x123456789abcdef0) ||
        kernel_attributes.flags[3] != cooked.c_lflag ||
        kernel_attributes.characters[VINTR] != cooked.c_cc[VINTR] ||
        syscall(SYS_ioctl, (long)terminal, (long)TCSETS, &kernel_attributes) !=
            0)
        return 43;
    /* A flag the terminal does not keep, so that asking for it is refused. */
    raw = cooked;
    raw.c_iflag |= IMAXBEL;
    if (tcsetattr(terminal, TCSANOW, &raw) != -1 || errno != ENOTSUP)
        return 43;
    raw = cooked;
    cfmakeraw(&raw);
    if (tcsetattr(terminal, TCSAFLUSH, &raw) != 0 || close(terminal) != 0)
        return 43;
    for (unsigned int index = 0; index < 40; ++index) {
        int transient = open("/dev/console", O_RDONLY | O_NONBLOCK);
        char unused;
        int attributes = transient < 0 ? -1 : tcgetattr(transient, &raw);
        if (attributes != 0 || (raw.c_lflag & ICANON) != 0) {
            char failure[112];
            int length =
                snprintf(failure, sizeof(failure),
                         "console: transient=%u fd=%d attributes=%d "
                         "flags=%x errno=%d",
                         index, transient, attributes, raw.c_lflag, errno);
            (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
            return 360;
        }
        if (read(transient, &unused, 1) != -1 || errno != EAGAIN ||
            close(transient) != 0)
            return 361;
    }
    int descriptor = open("/dev/console", O_RDWR | O_NONBLOCK);
    struct stat info;
    char byte;
    if (descriptor < 0 || fstat(descriptor, &info) != 0 ||
        !S_ISCHR(info.st_mode))
        return 362;
    if (read(descriptor, &byte, 1) != -1 || errno != EAGAIN)
        return 363;
    if (lseek(descriptor, 0, SEEK_SET) != -1 || errno != ESPIPE)
        return 364;
    if (pread(descriptor, &byte, 1, 0) != -1 || errno != ESPIPE ||
        read(descriptor, NULL, 0) != 0 || write(descriptor, NULL, 0) != 0)
        return 365;
    int alias = dup(descriptor);
    if (alias < 0 || fcntl(alias, F_SETFL, 0) != 0 ||
        (fcntl(descriptor, F_GETFL) & O_NONBLOCK) != 0 ||
        close(descriptor) != 0)
        return 37;
    pthread_t reader;
    if (pthread_create(&reader, NULL, console_reader, &alias) != 0)
        return 38;
    (void)aether_wait_queues(NULL, 0,
                             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                 UINT64_C(100000000));
    const char ready[] = "console: ready for input\n";
    if (write(alias, ready, sizeof(ready) - 1) != sizeof(ready) - 1)
        return 39;
    void *result;
    if (pthread_join(reader, &result) != 0 || result != NULL)
        return 40;
    FILE *stream = fdopen(alias, "w");
    if (stream == NULL ||
        fputs("console: concurrent read/write passed\n", stream) < 0 ||
        fflush(stream) != 0 || fclose(stream) != 0)
        return 41;
    terminal = open("/dev/console", O_RDWR);
    if (terminal < 0 || tcsetattr(terminal, TCSADRAIN, &cooked) != 0)
        return 44;
    const char canonical[] = "console: canonical input\n";
    char input[16];
    if (write(terminal, canonical, sizeof(canonical) - 1) !=
            sizeof(canonical) - 1 ||
        read(terminal, input, sizeof(input)) != 4 ||
        memcmp(input, "abc\n", 4) != 0 ||
        read(terminal, input, sizeof(input)) != 0)
        return 44;
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    if (tcsetattr(terminal, TCSAFLUSH, &raw) != 0)
        return 45;
    uint64_t started = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (read(terminal, input, sizeof(input)) != 0 ||
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) - started <
            UINT64_C(100000000))
        return 45;
    raw.c_cc[VMIN] = 3;
    const char timed[] = "console: interbyte input\n";
    if (tcsetattr(terminal, TCSANOW, &raw) != 0 ||
        write(terminal, timed, sizeof(timed) - 1) != sizeof(timed) - 1 ||
        read(terminal, input, sizeof(input)) != 2 ||
        memcmp(input, "xy", 2) != 0 || tcflush(terminal, TCIOFLUSH) != 0 ||
        tcsetattr(terminal, TCSANOW, &cooked) != 0)
        return 46;
    const char passed[] = "console: termios passed\n";
    if (write(terminal, passed, sizeof(passed) - 1) != sizeof(passed) - 1 ||
        tcdrain(terminal) != 0 || close(terminal) != 0)
        return 46;
    return 0;
}

static int check_standard_streams(int count, char **arguments) {
    if (initialized != 7 || getpid() <= 0 || getppid() <= 0 ||
        getsid(0) != getpid() || getpgrp() != getpid() ||
        getsid(getppid()) == getpid() || getpgid(getppid()) == getpid() ||
        tcgetsid(STDIN_FILENO) != getpid() ||
        tcgetpgrp(STDIN_FILENO) != getpid())
        return 47;
    int terminal = open("/dev/tty", O_RDWR | O_NOCTTY);
    if (terminal < 0 || tcgetsid(terminal) != getpid() || close(terminal) != 0)
        return 47;
    struct stat input, output;
    if (fstat(STDIN_FILENO, &input) != 0 || !S_ISCHR(input.st_mode) ||
        fstat(STDOUT_FILENO, &output) != 0 || !S_ISCHR(output.st_mode) ||
        !isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) ||
        (fcntl(STDIN_FILENO, F_GETFL) & O_ACCMODE) != O_RDONLY ||
        (fcntl(STDOUT_FILENO, F_GETFL) & O_ACCMODE) != O_WRONLY)
        return 47;
    if (count == 3) {
        if (strcmp(arguments[1], "boot") != 0 ||
            strcmp(arguments[2], "argument") != 0 ||
            getenv("AETHER_STDIO") == NULL ||
            strcmp(getenv("AETHER_STDIO"), "ready") != 0)
            return 48;
        if (!isatty(STDERR_FILENO) ||
            fcntl(STDERR_FILENO, F_SETFL, O_NONBLOCK) != 0 ||
            (fcntl(STDOUT_FILENO, F_GETFL) & O_NONBLOCK) == 0 ||
            fcntl(STDERR_FILENO, F_SETFL, 0) != 0 ||
            dup2(STDOUT_FILENO, 5) != 5 || fcntl(5, F_SETFD, FD_CLOEXEC) != 0 ||
            close(STDERR_FILENO) != 0)
            return 48;
        char *next[] = {arguments[0], "after-exec", NULL};
        char *environment[] = {NULL};
        (void)execve(arguments[0], next, environment);
        return 48;
    }
    if (count != 2 || strcmp(arguments[1], "after-exec") != 0 ||
        fcntl(STDERR_FILENO, F_GETFD) != -1 || errno != EBADF ||
        fcntl(5, F_GETFD) != -1 || errno != EBADF ||
        dup2(STDOUT_FILENO, STDERR_FILENO) != STDERR_FILENO)
        return 49;
    if (puts("stdio: inherited streams survived exec") < 0 ||
        fflush(stdout) != 0 ||
        fputs("stdio: explicit stderr restoration passed\n", stderr) < 0 ||
        fflush(stderr) != 0 ||
        puts("stdio: session and controlling terminal survived exec") < 0 ||
        fflush(stdout) != 0)
        return 49;
    return 0;
}

static unsigned int fork_prepared, fork_parents, fork_children;
static _Atomic uint32_t fork_release;
static _Atomic uint32_t fork_iterations;
static pthread_mutex_t fork_mutex = PTHREAD_MUTEX_INITIALIZER;
static int fork_handler_error;

static void fork_prepare(void) {
    fork_handler_error |= pthread_mutex_lock(&fork_mutex);
    ++fork_prepared;
}
static void fork_parent(void) {
    fork_handler_error |= pthread_mutex_unlock(&fork_mutex);
    ++fork_parents;
}
static void fork_child(void) {
    fork_handler_error |= pthread_mutex_unlock(&fork_mutex);
    ++fork_children;
}

static void *fork_sleeper(void *argument) {
    while (atomic_load_explicit(&fork_release, memory_order_acquire) == 0)
        (void)aether_futex_wait((const uint32_t *)&fork_release, 0,
                                AETHER_WAIT_FOREVER);
    return argument;
}

static void *fork_writer(void *argument) {
    while (atomic_load_explicit(&fork_release, memory_order_acquire) == 0)
        atomic_fetch_add_explicit(&fork_iterations, 1, memory_order_relaxed);
    return argument;
}

static int check_fork(void) {
    if (pthread_atfork(fork_prepare, fork_parent, fork_child) != 0)
        return 50;
    if (gettid() != getpid())
        return 5111;
    if (syscall(SYS_gettid) != getpid())
        return 5112;
    if (tgkill(getpid(), gettid(), 0) != 0)
        return 5113;
    if (syscall(SYS_tgkill, (long)getpid(), (long)gettid(), 0L) != 0)
        return 5114;
    int linux_error = check_linux_instructions();
    if (linux_error != 0)
        return 5200 + linux_error;
    pthread_t sleeper, writer;
    if (pthread_create(&sleeper, NULL, fork_sleeper, NULL) != 0 ||
        pthread_create(&writer, NULL, fork_writer, NULL) != 0)
        return 5102;
    while (atomic_load_explicit(&fork_iterations, memory_order_relaxed) == 0)
        sched_yield();
    pid_t threaded = fork();
    if (threaded == 0) {
        uint32_t iterations =
            atomic_load_explicit(&fork_iterations, memory_order_relaxed);
        struct timespec delay = {.tv_nsec = 10000000};
        if (gettid() != getpid() || nanosleep(&delay, NULL) != 0 ||
            atomic_load_explicit(&fork_iterations, memory_order_relaxed) !=
                iterations ||
            fork_prepared != 1 || fork_parents != 0 || fork_children != 1 ||
            fork_handler_error != 0)
            _exit(51);
        _exit(0);
    }
    int threaded_status = 0;
    if (threaded < 0 || waitpid(threaded, &threaded_status, 0) != threaded ||
        !WIFEXITED(threaded_status) || WEXITSTATUS(threaded_status) != 0 ||
        fork_prepared != 1 || fork_parents != 1 || fork_children != 0 ||
        fork_handler_error != 0) {
        char failure[128];
        int length =
            snprintf(failure, sizeof(failure),
                     "fork child: pid=%d status=%d handlers=%u/%u/%u error=%d",
                     threaded, threaded_status, fork_prepared, fork_parents,
                     fork_children, fork_handler_error);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return 5103;
    }
    char *busy_arguments[] = {"startup", NULL};
    char *busy_environment[] = {NULL};
    if (execve("/tests/startup.elf", busy_arguments, busy_environment) != -1 ||
        errno != EAGAIN)
        return 5104;
    atomic_store_explicit(&fork_release, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)&fork_release, UINT32_MAX);
    if (pthread_join(sleeper, NULL) != 0 || pthread_join(writer, NULL) != 0)
        return 5105;
    struct sigaction signal_action = {.sa_handler = io_interrupted};
    struct sigaction previous_action, observed_action;
    sigset_t signal_mask, previous_mask, pending;
    sigemptyset(&signal_action.sa_mask);
    sigemptyset(&signal_mask);
    sigaddset(&signal_mask, SIGUSR1);
    if (sigaction(SIGUSR1, &signal_action, &previous_action) != 0 ||
        pthread_sigmask(SIG_BLOCK, &signal_mask, &previous_mask) != 0 ||
        raise(SIGUSR1) != 0)
        return 52;
    int file = open("/etc/aether/boot.conf", O_RDONLY | O_CLOEXEC);
    int alias = dup(file);
    int terminal = open("/dev/console", O_WRONLY);
    unsigned char *memory = malloc(64);
    char bytes[4];
    if (file < 0 || alias < 0 || terminal < 0 || memory == NULL ||
        read(file, bytes, sizeof(bytes)) != sizeof(bytes) ||
        write(terminal, "fork: begin\n", 12) != 12)
        return 52;
    memory[0] = 55;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0)
        return 53;
    if (child == 0) {
        if (sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 0 ||
            pthread_sigmask(SIG_SETMASK, NULL, &signal_mask) != 0 ||
            sigismember(&signal_mask, SIGUSR1) != 1 ||
            sigaction(SIGUSR1, NULL, &observed_action) != 0 ||
            observed_action.sa_handler != io_interrupted)
            _exit(54);
        if (getpid() == parent || getppid() != parent || fork_prepared != 2 ||
            fork_parents != 1 || fork_children != 1 ||
            fork_handler_error != 0 || memory[0] != 55 ||
            initialized_tls != UINT64_C(0x13579bdf) ||
            fcntl(file, F_GETFD) != FD_CLOEXEC || fcntl(alias, F_GETFD) != 0 ||
            read(alias, bytes, sizeof(bytes)) != sizeof(bytes) ||
            memcmp(bytes, "/sbi", sizeof(bytes)) != 0)
            _exit(54);
        memory[0] = 99;
        initialized_tls = 77;
        free(memory);
        if (pthread_create(&sleeper, NULL, fork_sleeper, NULL) != 0 ||
            pthread_join(sleeper, NULL) != 0 ||
            write(terminal, "fork: child\n", 12) != 12)
            _exit(55);
        pid_t grandchild = fork();
        if (grandchild < 0)
            _exit(56);
        if (grandchild == 0)
            _exit(23);
        int status;
        if (waitpid(grandchild, &status, 0) != grandchild ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 23)
            _exit(56);
        char keep[24], drop[24], identity[24];
        snprintf(keep, sizeof(keep), "%d", alias);
        snprintf(drop, sizeof(drop), "%d", file);
        snprintf(identity, sizeof(identity), "%d", getpid());
        char *arguments[] = {"fork-exec", keep, drop, identity, NULL};
        char *environment[] = {"CHECK=keep", NULL};
        if (raise(SIGUSR1) != 0)
            _exit(57);
        execve("/tests/startup.elf", arguments, environment);
        _exit(57);
    }
    int status;
    pid_t waited = waitpid(child, &status, 0);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 61 ||
        getpid() != parent || memory[0] != 55 ||
        initialized_tls != UINT64_C(0x13579bdf) || fork_prepared != 2 ||
        fork_parents != 2 || fork_children != 0 || fork_handler_error != 0 ||
        lseek(file, 0, SEEK_CUR) != 8 || fcntl(file, F_GETFD) != FD_CLOEXEC ||
        close(alias) != 0 || close(file) != 0 ||
        write(terminal, "fork: exec/wait passed\n", 23) != 23 ||
        close(terminal) != 0) {
        char failure[128];
        int length =
            snprintf(failure, sizeof(failure),
                     "fork: wait=%d child=%d status=%x handlers=%u/%u/%u "
                     "handler_error=%d",
                     waited, child, status, fork_prepared, fork_parents,
                     fork_children, fork_handler_error);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return 58;
    }
    if (sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 1 ||
        pthread_sigmask(SIG_SETMASK, &previous_mask, NULL) != 0 ||
        sigaction(SIGUSR1, &previous_action, NULL) != 0)
        return 58;
    free(memory);
    return 0;
}

struct clone_check {
    uintptr_t stack;
    size_t size;
    pid_t parent;
    pid_t parent_tid;
    pid_t child_tid;
    int value;
    int prepared;
    int parents;
    int children;
};

static int clone_callback(void *argument) {
    struct clone_check *check = argument;
    uintptr_t local = (uintptr_t)&check;
    if (local < check->stack || local >= check->stack + check->size ||
        getppid() != check->parent || getpid() == check->parent ||
        check->parent_tid != -1 || check->child_tid != getpid() ||
        check->value != 31 || fork_prepared != check->prepared ||
        fork_parents != check->parents || fork_children != check->children)
        return 81;
    check->value = 99;
    return 37;
}

static void *raw_futex_waker(void *pointer) {
    atomic_uint *word = pointer;
    usleep(20000);
    atomic_store_explicit(word, 0, memory_order_release);
    long result = syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 1);
    return (void *)(uintptr_t)(result < 0);
}

enum { VECTOR_WORDS = 129 };
struct vector_wake {
    atomic_uint words[VECTOR_WORDS];
    atomic_uint request;
    atomic_bool stop;
};

static void *vector_waker(void *pointer) {
    struct vector_wake *wake = pointer;
    unsigned int previous = 0;
    while (!atomic_load_explicit(&wake->stop, memory_order_acquire)) {
        unsigned int request =
            atomic_load_explicit(&wake->request, memory_order_acquire);
        if (request == previous) {
            sched_yield();
            continue;
        }
        previous = request;
        unsigned int index = (request - 1) % VECTOR_WORDS;
        atomic_store_explicit(&wake->words[index], request,
                              memory_order_release);
        if (aether_futex_wake((const uint32_t *)&wake->words[index],
                              UINT32_MAX) < 0)
            return (void *)1;
    }
    return NULL;
}

static int check_futex_vector(void) {
    struct vector_wake wake = {0};
    struct aether_futex_wait words[VECTOR_WORDS];
    pthread_t worker;
    if (pthread_create(&worker, NULL, vector_waker, &wake) != 0)
        return 89;
    int error = 0;
    for (unsigned int turn = 1; turn <= 256; ++turn) {
        for (unsigned int i = 0; i < VECTOR_WORDS; ++i)
            words[i] = (struct aether_futex_wait){
                .address = (uintptr_t)&wake.words[i],
                .expected =
                    atomic_load_explicit(&wake.words[i], memory_order_acquire)};
        atomic_store_explicit(&wake.request, turn, memory_order_release);
        uint64_t deadline =
            aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(1000000000);
        unsigned int index = (turn - 1) % VECTOR_WORDS;
        while (atomic_load_explicit(&wake.words[index], memory_order_acquire) !=
               turn) {
            int result = aether_futex_wait_many(words, VECTOR_WORDS, deadline);
            if (result != AETHER_OK && result != AETHER_BUSY) {
                error = 89;
                break;
            }
        }
        if (error != 0)
            break;
    }
    atomic_store_explicit(&wake.stop, true, memory_order_release);
    void *result = NULL;
    if (pthread_join(worker, &result) != 0 || result != NULL)
        error = 89;
    if (error == 0) {
        const char passed[] =
            "libc: multi-futex registration and concurrent wake passed";
        (void)aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
    }
    return error;
}

static int check_raw_futex(void) {
    if (check_futex_vector() != 0)
        return 89;
    atomic_uint word = 1;
    struct timespec timeout = {.tv_nsec = 20000000};
    long woken = syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 0);
    if (woken != 0)
        return 89;
    long mismatched = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, NULL);
    if (mismatched != -1 || errno != EAGAIN)
        return 89;
    struct timespec before, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before) != 0)
        return 89;
    long timed = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &timeout);
    if (timed != -1 || errno != ETIMEDOUT)
        return 89;
    if (clock_gettime(CLOCK_MONOTONIC, &after) != 0)
        return 89;
    int64_t elapsed = (after.tv_sec - before.tv_sec) * INT64_C(1000000000) +
                      after.tv_nsec - before.tv_nsec;
    if (elapsed < 20000000)
        return 89;
    pthread_t worker;
    int created = pthread_create(&worker, NULL, raw_futex_waker, &word);
    if (created != 0)
        return 89;
    timeout = (struct timespec){.tv_sec = 1};
    long waited = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &timeout);
    int error = errno;
    void *result;
    if (pthread_join(worker, &result) != 0 || result != NULL ||
        atomic_load_explicit(&word, memory_order_acquire) != 0 ||
        (waited != 0 && (waited != -1 || error != EAGAIN))) {
        return 89;
    }
    return 0;
}

static int clone_exit_callback(void *argument) {
    (void)argument;
    struct timespec delay = {.tv_nsec = 100000000};
    if (nanosleep(&delay, NULL) != 0)
        return 1;
    return 42;
}

static bool check_clone_pidfd(pid_t child, int descriptor, int status,
                              int options) {
    siginfo_t info = {0};
    return child > 0 && fcntl(descriptor, F_GETFD) == FD_CLOEXEC &&
           waitid(P_PIDFD, (id_t)descriptor, &info, WEXITED | options) == 0 &&
           info.si_pid == child && info.si_code == CLD_EXITED &&
           info.si_status == status && close(descriptor) == 0;
}

static int check_clone(void) {
    size_t stack_size = 65536;
    void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED)
        return 80;
    struct clone_check check = {.stack = (uintptr_t)stack,
                                .size = stack_size,
                                .parent = getpid(),
                                .parent_tid = -1,
                                .child_tid = -1,
                                .value = 31,
                                .prepared = fork_prepared,
                                .parents = fork_parents,
                                .children = fork_children};
    int flags = SIGCHLD | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
    pid_t child = clone(clone_callback, (char *)stack + stack_size, flags,
                        &check, &check.parent_tid, NULL, &check.child_tid);
    int status;
    if (child <= 0 || check.parent_tid != child ||
        waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 37 || check.value != 31 || check.child_tid != -1)
        return 82;
    int pidfd = -1;
    if (syscall(SYS_waitid, P_PIDFD, INT_MAX, NULL, WEXITED | WNOHANG, NULL) !=
            -1 ||
        errno != EBADF)
        return 82;
    child = clone(clone_exit_callback, (char *)stack + stack_size,
                  SIGCHLD | CLONE_VM | CLONE_VFORK | CLONE_PIDFD, NULL, &pidfd);
    if (!check_clone_pidfd(child, pidfd, 42, WNOHANG))
        return 82;
    if (clone(NULL, (char *)stack + stack_size, SIGCHLD, NULL) != -1 ||
        errno != EINVAL ||
        clone(clone_callback, (char *)stack + stack_size, SIGCHLD | CLONE_NEWNS,
              &check) != -1 ||
        errno != EINVAL || munmap(stack, stack_size) != 0)
        return 83;

    pid_t parent_tid = -1, child_tid = -1;
    child = test_raw_clone((unsigned long)flags, &parent_tid, &child_tid);
    if (child == 0)
        _exit(child_tid == getpid() && parent_tid == -1 ? 38 : 84);
    if (child <= 0 || parent_tid != child || child_tid != -1 ||
        waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 38)
        return 84;

    child = syscall(SYS_clone, (unsigned long)SIGCHLD, NULL);
    if (child == 0)
        _exit(39);
    if (child <= 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 39)
        return 85;

    pidfd = -1;
    child = (pid_t)syscall(SYS_clone, (unsigned long)(SIGCHLD | CLONE_PIDFD),
                           NULL, &pidfd);
    if (child == 0)
        _exit(43);
    if (!check_clone_pidfd(child, pidfd, 43, 0))
        return 85;

    struct {
        struct clone_args args;
        uint64_t extension;
    } input = {.args = {.flags = CLONE_PARENT_SETTID | CLONE_CHILD_SETTID,
                        .parent_tid = (uintptr_t)&parent_tid,
                        .child_tid = (uintptr_t)&child_tid,
                        .exit_signal = SIGCHLD}};
    const size_t sizes[] = {64, 80, sizeof(input.args), sizeof(input)};
    for (size_t index = 0; index < sizeof(sizes) / sizeof(sizes[0]); ++index) {
        parent_tid = -1;
        child = syscall(SYS_clone3, &input, sizes[index]);
        if (child == 0)
            _exit(child_tid == getpid() && parent_tid == -1 ? 40 : 86);
        if (child <= 0 || parent_tid != child || child_tid != -1 ||
            waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 40)
            return 86;
    }
    if (syscall(SYS_clone3, &input, (size_t)63) != -1 || errno != EINVAL ||
        syscall(SYS_clone3, NULL, sizeof(input.args)) != -1 ||
        errno != EFAULT || syscall(SYS_clone3, &input, (size_t)4097) != -1 ||
        errno != E2BIG ||
        syscall(SYS_clone, (unsigned long)SIGCHLD, &input) != -1 ||
        errno != ENOSYS)
        return 87;
    input.extension = 1;
    if (syscall(SYS_clone3, &input, sizeof(input)) != -1 || errno != E2BIG)
        return 87;
    input.args.flags = CLONE_NEWNS;
    if (syscall(SYS_clone3, &input.args, sizeof(input.args)) != -1 ||
        errno != EINVAL)
        return 87;
    input.args.flags = CLONE_VM;
    if (syscall(SYS_clone3, &input.args, sizeof(input.args)) != -1 ||
        errno != ENOSYS)
        return 87;
    input.args.flags = 0;
    input.args.stack = (uintptr_t)&input;
    input.args.stack_size = sizeof(input);
    if (syscall(SYS_clone3, &input.args, sizeof(input.args)) != -1 ||
        errno != ENOSYS)
        return 87;
    input.args.stack = 0;
    input.args.stack_size = 0;

    struct sigaction handler = {.sa_handler = io_interrupted};
    struct sigaction ignored = {.sa_handler = SIG_IGN};
    struct sigaction previous_usr1, previous_usr2, observed;
    sigemptyset(&handler.sa_mask);
    sigemptyset(&ignored.sa_mask);
    if (sigaction(SIGUSR1, &handler, &previous_usr1) != 0 ||
        sigaction(SIGUSR2, &ignored, &previous_usr2) != 0)
        return 88;
    input.args.flags = CLONE_CLEAR_SIGHAND;
    child = syscall(SYS_clone3, &input.args, sizeof(input.args));
    if (child == 0) {
        if (sigaction(SIGUSR1, NULL, &observed) != 0 ||
            observed.sa_handler != SIG_DFL ||
            sigaction(SIGUSR2, NULL, &observed) != 0 ||
            observed.sa_handler != SIG_IGN)
            _exit(88);
        _exit(41);
    }
    if (child <= 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 41 ||
        sigaction(SIGUSR1, NULL, &observed) != 0 ||
        observed.sa_handler != io_interrupted ||
        sigaction(SIGUSR1, &previous_usr1, NULL) != 0 ||
        sigaction(SIGUSR2, &previous_usr2, NULL) != 0 ||
        fork_prepared != check.prepared || fork_parents != check.parents ||
        fork_children != check.children)
        return 88;
    return 0;
}

struct pipe_writer {
    int descriptor;
    const unsigned char *data;
    size_t size;
    int error;
};

static atomic_uint io_interrupts;
static volatile sig_atomic_t io_console = -1;

struct interrupt_target {
    aether_handle_t native;
    pthread_t thread;
    int release;
};

static void io_interrupted(int number) {
    if (io_console >= 0 &&
        write(io_console, "console: signal write\n", 22) != 22)
        atomic_fetch_add_explicit(&io_interrupts, 100, memory_order_relaxed);
    atomic_fetch_add_explicit(&io_interrupts,
                              (number == SIGUSR1 || number == SIGUSR2 ||
                               number == SIGPIPE || number == SIGCHLD ||
                               number == SIGCONT) &&
                                      getpid() > 0
                                  ? 1U
                                  : 100U,
                              memory_order_relaxed);
    errno = EDOM;
}

static void *interrupt_io(void *pointer) {
    const struct interrupt_target *target = pointer;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(3000000000);
    while ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline) {
        struct aether_thread_info info;
        if (aether_thread_info(target->native, &info) != AETHER_OK)
            return (void *)1;
        if (info.state == AETHER_THREAD_BLOCKED) {
            (void)aether_wait_queues(
                NULL, 0,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(50000000));
            int error = pthread_kill(target->thread, SIGUSR1);
            if (error == 0 && target->release >= 0 &&
                write(target->release, "r", 1) != 1)
                error = EIO;
            return (void *)(intptr_t)error;
        }
        aether_yield();
    }
    return (void *)1;
}

static int check_io_interrupt(int descriptor, unsigned char *buffer,
                              ssize_t *written, int release) {
    const struct aether_bootstrap *bootstrap =
        (const void *)getauxval(AETHER_AT_BOOTSTRAP);
    if (bootstrap == NULL || bootstrap->self == 0)
        return 79;
    atomic_store_explicit(&io_interrupts, 0, memory_order_relaxed);
    struct sigaction action = {.sa_handler = io_interrupted,
                               .sa_flags = release >= 0 ? SA_RESTART : 0};
    struct sigaction previous;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, &previous) != 0)
        return 79;
    struct interrupt_target target = {.native = bootstrap->self,
                                      .thread = pthread_self(),
                                      .release = release};
    pthread_t thread;
    if (pthread_create(&thread, NULL, interrupt_io, &target) != 0)
        return 79;
    int wait_status = 0;
    ssize_t result = descriptor < 0    ? waitpid(-descriptor, &wait_status, 0)
                     : written != NULL ? write(descriptor, buffer, 65536)
                                       : read(descriptor, buffer, 1);
    int error = errno;
    void *outcome = (void *)1;
    if (pthread_join(thread, &outcome) != 0 || outcome != NULL ||
        sigaction(SIGUSR1, &previous, NULL) != 0 ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 1)
        return 79;
    if (release >= 0) {
        if (descriptor < 0 ? result != -descriptor || !WIFEXITED(wait_status) ||
                                 WEXITSTATUS(wait_status) != 81
                           : result != 1 || buffer[0] != 'r')
            return 80;
    } else if (written != NULL) {
        if (result != 32768)
            return 80;
        *written = result;
    } else if (result != -1 || error != EINTR) {
        return 80;
    }
    return 0;
}

struct orphan_reader {
    int input;
    int ready;
};

static void *read_after_main_exit(void *pointer) {
    const struct orphan_reader reader = *(struct orphan_reader *)pointer;
    free(pointer);
    const struct aether_bootstrap *bootstrap =
        (const void *)getauxval(AETHER_AT_BOOTSTRAP);
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(3000000000);
    for (;;) {
        struct aether_thread_info info;
        if (bootstrap == NULL || bootstrap->self == 0 ||
            aether_thread_info(bootstrap->self, &info) != AETHER_OK)
            _exit(82);
        if (info.state == AETHER_THREAD_DEAD)
            break;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            _exit(82);
        aether_yield();
    }
    unsigned char byte = 1;
    if (write(reader.ready, &byte, 1) != 1 || close(reader.ready) != 0)
        _exit(82);
    _exit(read(reader.input, &byte, 1) == 1 ? 81 : 82);
}

static int check_cancelled_io(void) {
    int pair[2];
    unsigned char *buffer = malloc(65536);
    if (buffer == NULL || pipe2(pair, O_NONBLOCK) != 0)
        return 79;
    memset(buffer, 0x5c, 65536);
    if (read(pair[0], buffer, 1) != -1 || errno != EAGAIN ||
        fcntl(pair[0], F_SETFL, 0) != 0)
        return 79;
    int error = check_io_interrupt(pair[0], buffer, NULL, -1);
    if (error == 0)
        error = check_io_interrupt(pair[0], buffer, NULL, pair[1]);
    if (error != 0)
        return error;
    memset(buffer, 0x5c, 65536);
    if (write(pair[1], buffer, 32768) != 32768 ||
        fcntl(pair[1], F_SETFL, 0) != 0)
        return 79;
    ssize_t written;
    error = check_io_interrupt(pair[1], buffer, &written, -1);
    if (error != 0)
        return error;
    if (close(pair[1]) != 0)
        return 79;
    size_t count = 0;
    ssize_t amount;
    while ((amount = read(pair[0], buffer, 65536)) > 0) {
        for (ssize_t index = 0; index < amount; ++index)
            if (buffer[index] != 0x5c)
                return 80;
        count += (size_t)amount;
    }
    if (amount != 0 || count != 32768 + (size_t)written || close(pair[0]) != 0)
        return 80;
    int console = open("/dev/console", O_RDWR | O_NONBLOCK);
    if (console < 0 || tcflush(console, TCIFLUSH) != 0 ||
        read(console, buffer, 1) != -1 || errno != EAGAIN ||
        fcntl(console, F_SETFL, 0) != 0)
        return 79;
    io_console = console;
    error = check_io_interrupt(console, buffer, NULL, -1);
    io_console = -1;
    if (error != 0 || close(console) != 0)
        return error != 0 ? error : 79;
    int ready[2];
    if (pipe(pair) != 0 || pipe(ready) != 0)
        return 79;
    pid_t child = fork();
    if (child < 0)
        return 79;
    if (child == 0) {
        close(pair[1]);
        close(ready[0]);
        struct orphan_reader *reader = malloc(sizeof(*reader));
        if (reader == NULL)
            _exit(82);
        *reader = (struct orphan_reader){.input = pair[0], .ready = ready[1]};
        pthread_t thread;
        if (pthread_create(&thread, NULL, read_after_main_exit, reader) != 0)
            _exit(82);
        pthread_exit(NULL);
    }
    int status = 0;
    if (close(pair[0]) != 0 || close(ready[1]) != 0 ||
        read(ready[0], buffer, 1) != 1 || close(ready[0]) != 0 ||
        waitpid(child, &status, WNOHANG) != 0)
        return 79;
    error = check_io_interrupt(-child, buffer, NULL, -1);
    if (error != 0)
        return error;
    error = check_io_interrupt(-child, buffer, NULL, pair[1]);
    if (error != 0)
        return error;
    if (close(pair[1]) != 0 || waitpid(child, &status, 0) != -1 ||
        errno != ECHILD)
        return 80;
    free(buffer);
    return 0;
}

static void *signal_mask_worker(void *argument) {
    sigset_t mask, pending;
    if (pthread_sigmask(SIG_SETMASK, NULL, &mask) != 0 ||
        sigismember(&mask, SIGUSR1) != 1 || raise(SIGUSR1) != 0 ||
        raise(SIGUSR1) != 0 || sigpending(&pending) != 0 ||
        sigismember(&pending, SIGUSR1) != 1)
        return (void *)1;
    /* The raw signal ABI writes only its eight-byte mask, even though libc's
     * public sigset_t is larger. */
    struct {
        uint64_t mask;
        uint64_t guard[15];
    } raw = {0};
    for (size_t index = 0; index < 15; ++index)
        raw.guard[index] = UINT64_C(0x123456789abcdef0);
    if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &raw.mask,
                sizeof(raw.mask)) != 0 ||
        (raw.mask & (UINT64_C(1) << (SIGUSR1 - 1))) == 0 ||
        syscall(SYS_rt_sigpending, &raw.mask, sizeof(raw.mask)) != 0 ||
        (raw.mask & (UINT64_C(1) << (SIGUSR1 - 1))) == 0 ||
        syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &raw.mask,
                sizeof(raw)) != -1 ||
        errno != EINVAL)
        return (void *)1;
    for (size_t index = 0; index < 15; ++index)
        if (raw.guard[index] != UINT64_C(0x123456789abcdef0))
            return (void *)1;
    return argument;
}

static volatile sig_atomic_t nesting;
static volatile sig_atomic_t nested_calls;

static void nested_signal(int number) {
    ++nesting;
    ++nested_calls;
    if (nesting == 1 && raise(number) != 0)
        nested_calls = 100;
    --nesting;
}

static int check_stop_continue(void) {
    int ready[2], input[2];
    if (pipe(ready) != 0 || pipe(input) != 0)
        return 88;
    pid_t child = fork();
    if (child < 0)
        return 88;
    if (child == 0) {
        close(ready[0]);
        close(input[1]);
        sigset_t mask, pending;
        sigemptyset(&mask);
        sigaddset(&mask, SIGCONT);
        sigaddset(&mask, SIGTSTP);
        struct sigaction action = {.sa_handler = io_interrupted};
        sigemptyset(&action.sa_mask);
        pthread_t sleeper;
        atomic_store_explicit(&io_interrupts, 0, memory_order_relaxed);
        atomic_store_explicit(&fork_release, 0, memory_order_release);
        if (setpgid(0, 0) != 0 || getpgrp() != getpid() ||
            sigaction(SIGCONT, &action, NULL) != 0 ||
            sigprocmask(SIG_BLOCK, &mask, NULL) != 0 ||
            pthread_create(&sleeper, NULL, fork_sleeper, NULL) != 0 ||
            write(ready[1], "r", 1) != 1)
            _exit(88);
        char byte;
        if (read(input[0], &byte, 1) != 1 || byte != 'a' ||
            sigpending(&pending) != 0 || sigismember(&pending, SIGCONT) != 1 ||
            sigismember(&pending, SIGTSTP) != 0 ||
            sigprocmask(SIG_UNBLOCK, &mask, NULL) != 0 ||
            atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 1)
            _exit(89);
        atomic_store_explicit(&fork_release, 1, memory_order_release);
        aether_futex_wake((const uint32_t *)&fork_release, UINT32_MAX);
        if (pthread_join(sleeper, NULL) != 0 || write(ready[1], "r", 1) != 1 ||
            raise(SIGTSTP) != 0)
            _exit(89);
        for (;;)
            aether_yield();
    }
    char byte;
    int status;
    if (close(ready[1]) != 0 || close(input[0]) != 0 ||
        read(ready[0], &byte, 1) != 1 || kill(child, SIGTSTP) != 0 ||
        waitpid(child, &status, __WALL | WNOHANG | WUNTRACED) != 0 ||
        kill(child, SIGCONT) != 0 || kill(child, SIGSTOP) != 0 ||
        waitpid(child, &status, WUNTRACED) != child || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGSTOP || waitpid(child, &status, WNOHANG) != 0 ||
        fcntl(ready[0], F_SETFL, O_NONBLOCK) != 0 ||
        write(input[1], "a", 1) != 1)
        return 88;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(20000000);
    while ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        aether_yield();
    if (read(ready[0], &byte, 1) != -1 || errno != EAGAIN ||
        kill(child, SIGCONT) != 0 ||
        waitpid(child, &status, WCONTINUED) != child || !WIFCONTINUED(status) ||
        fcntl(ready[0], F_SETFL, 0) != 0 || read(ready[0], &byte, 1) != 1 ||
        waitpid(child, &status, WUNTRACED) != child || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGTSTP || kill(child, SIGTERM) != 0 ||
        waitpid(child, &status, WNOHANG | WUNTRACED) != 0 ||
        kill(child, SIGCONT) != 0 || waitpid(child, &status, 0) != child ||
        !WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM ||
        close(ready[0]) != 0 || close(input[1]) != 0)
        return 89;
    child = fork();
    if (child < 0)
        return 89;
    if (child == 0) {
        if (setsid() != getpid() || getsid(0) != getpid() ||
            raise(SIGTSTP) != 0 || raise(SIGSTOP) != 0)
            _exit(89);
        _exit(90);
    }
    if (waitpid(child, &status, WUNTRACED) != child || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGSTOP || kill(child, SIGKILL) != 0 ||
        waitpid(child, &status, 0) != child || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL)
        return 89;
    return 0;
}

static volatile sig_atomic_t job_signals;

static void job_signal(int number) {
    if (number == SIGHUP)
        job_signals |= 1;
    if (number == SIGCONT)
        job_signals |= 2;
    if (number == SIGINT)
        job_signals |= 4;
    if (number == SIGQUIT)
        job_signals |= 8;
    if (number == SIGWINCH)
        job_signals |= 16;
    if (number == SIGTTIN)
        job_signals |= 32;
}

static int terminal_signal_worker(int terminal, int ready) {
    struct termios saved, attributes;
    if (tcgetattr(terminal, &saved) != 0)
        return 97;
    attributes = saved;
    attributes.c_lflag |= ISIG | ICANON;
    attributes.c_lflag &= ~(ECHO | NOFLSH);
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGQUIT);
    sigaddset(&blocked, SIGWINCH);
    struct sigaction action = {.sa_handler = job_signal, .sa_mask = blocked};
    if (sigaction(SIGINT, &action, NULL) != 0 ||
        sigaction(SIGQUIT, &action, NULL) != 0 ||
        sigaction(SIGWINCH, &action, NULL) != 0 ||
        sigprocmask(SIG_BLOCK, &blocked, &previous) != 0 ||
        tcsetattr(terminal, TCSAFLUSH, &attributes) != 0 ||
        write(ready, "r", 1) != 1)
        return 97;
    const char replies[] = "iqw";
    for (unsigned int stage = 0; stage < 3; ++stage) {
        while ((job_signals & (4 << stage)) == 0)
            if (sigsuspend(&previous) != -1 || errno != EINTR)
                return 97;
        if (stage == 0) {
            attributes.c_lflag |= NOFLSH;
            if (tcsetattr(terminal, TCSANOW, &attributes) != 0)
                return 97;
        }
        if (write(ready, &replies[stage], 1) != 1)
            return 97;
    }
    char data[8];
    if (read(terminal, data, sizeof(data)) != 7 ||
        memcmp(data, "keptok\n", 7) != 0 || job_signals != 28 ||
        tcsetattr(terminal, TCSAFLUSH, &saved) != 0 ||
        sigprocmask(SIG_SETMASK, &previous, NULL) != 0 ||
        write(ready, "s", 1) != 1)
        return 98;
    return 0;
}

static int job_exec(int count, char **arguments) {
    if (count != 4)
        return 91;
    int terminal = atoi(arguments[1]), input = atoi(arguments[2]);
    int output = atoi(arguments[3]);
    char byte;
    if (tcgetsid(terminal) != getppid() || tcgetpgrp(terminal) != getppid() ||
        getpgrp() != getpid() || write(output, "e", 1) != 1 ||
        read(input, &byte, 1) != 1 || ioctl(terminal, TIOCNOTTY, 0) != 0 ||
        tcgetpgrp(terminal) != -1 || errno != ENOTTY || isatty(terminal) != 1 ||
        open("/dev/tty", O_RDWR) != -1 || errno != ENXIO)
        return 91;
    return 0;
}

static int job_leader(void) {
    int terminal = open("/dev/console", O_RDWR | O_NOCTTY);
    if (terminal < 0 || setsid() != getpid() || tcgetpgrp(terminal) != -1 ||
        errno != ENOTTY || open("/dev/tty", O_RDWR) != -1 || errno != ENXIO ||
        ioctl(terminal, TIOCSCTTY, 1) != 0 || tcgetpgrp(terminal) != getpid() ||
        tcgetsid(terminal) != getsid(0))
        return 92;
    int alias = open("/dev/tty", O_RDWR | O_NOCTTY);
    int input[2], ready[2];
    if (alias < 0 || tcgetpgrp(alias) != getpid() || pipe(input) != 0 ||
        pipe(ready) != 0)
        return 92;
    struct termios attributes;
    if (tcgetattr(terminal, &attributes) != 0)
        return 92;
    attributes.c_lflag |= TOSTOP;
    if (tcsetattr(terminal, TCSANOW, &attributes) != 0)
        return 92;
    pid_t worker = fork();
    if (worker < 0)
        return 92;
    char byte;
    if (worker == 0) {
        close(input[1]);
        close(ready[0]);
        if (read(input[0], &byte, 1) != 1 || getpgrp() != getpid())
            _exit(93);
        sigset_t blocked;
        struct sigaction caught = {.sa_handler = job_signal}, previous;
        sigemptyset(&caught.sa_mask);
        if (sigaction(SIGTTIN, &caught, &previous) != 0 ||
            read(terminal, &byte, 1) != -1 || errno != EINTR ||
            (job_signals & 32) == 0 || sigaction(SIGTTIN, &previous, NULL) != 0)
            _exit(93);
        job_signals &= ~32;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGTTIN);
        if (sigprocmask(SIG_BLOCK, &blocked, NULL) != 0 ||
            read(terminal, &byte, 1) != -1 || errno != EIO ||
            sigprocmask(SIG_UNBLOCK, &blocked, NULL) != 0 ||
            fcntl(terminal, F_SETFL, O_NONBLOCK) != 0 ||
            read(terminal, &byte, 1) != -1 || errno != EAGAIN ||
            fcntl(terminal, F_SETFL, 0) != 0 || write(ready[1], "b", 1) != 1 ||
            read(input[0], &byte, 1) != 1 || write(terminal, "\n", 1) != 1 ||
            write(ready[1], "b", 1) != 1 || read(input[0], &byte, 1) != 1 ||
            tcgetattr(terminal, &attributes) != 0 ||
            tcsetattr(terminal, TCSANOW, &attributes) != 0 ||
            write(ready[1], "b", 1) != 1 || read(input[0], &byte, 1) != 1 ||
            tcsetpgrp(terminal, getpgrp()) != 0)
            _exit(93);
        int signal_error = terminal_signal_worker(terminal, ready[1]);
        if (signal_error != 0)
            _exit(signal_error);
        if (read(input[0], &byte, 1) != 1)
            _exit(93);
        char terminal_text[16], input_text[16], output_text[16];
        snprintf(terminal_text, sizeof(terminal_text), "%d", terminal);
        snprintf(input_text, sizeof(input_text), "%d", input[0]);
        snprintf(output_text, sizeof(output_text), "%d", ready[1]);
        char *arguments[] = {"job-exec", terminal_text, input_text, output_text,
                             NULL};
        char *environment[] = {NULL};
        execve("/tests/startup.elf", arguments, environment);
        _exit(93);
    }
    close(input[0]);
    close(ready[1]);
    int status;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTTOU);
    if (setpgid(worker, worker) != 0 || getpgid(worker) != worker ||
        getsid(worker) != getpid() || write(input[1], "g", 1) != 1)
        return 93;
    for (unsigned int stage = 0; stage < 4; ++stage) {
        if (waitpid(worker, &status, WUNTRACED) != worker ||
            !WIFSTOPPED(status) ||
            WSTOPSIG(status) != (stage == 0 ? SIGTTIN : SIGTTOU) ||
            tcsetpgrp(terminal, worker) != 0 || kill(worker, SIGCONT) != 0 ||
            read(ready[0], &byte, 1) != 1)
            return 93;
        if (stage == 3)
            break;
        if (byte != 'b' || sigprocmask(SIG_BLOCK, &mask, NULL) != 0 ||
            tcsetpgrp(terminal, getpgrp()) != 0 ||
            sigprocmask(SIG_UNBLOCK, &mask, NULL) != 0)
            return 93;
        if (stage == 1) {
            attributes.c_lflag &= ~TOSTOP;
            if (tcsetattr(terminal, TCSANOW, &attributes) != 0)
                return 93;
        }
        if (write(input[1], "g", 1) != 1)
            return 93;
    }
    if (read(terminal, &byte, 1) != -1 || errno != EIO ||
        tcsetattr(terminal, TCSANOW, &attributes) != -1 || errno != EIO ||
        sigprocmask(SIG_BLOCK, &mask, NULL) != 0)
        return 97;
    struct winsize changed = {.ws_row = 31, .ws_col = 101};
    if (write(terminal, "console: interrupt signal\n", 26) != 26 ||
        read(ready[0], &byte, 1) != 1 || byte != 'i' ||
        write(terminal, "console: quit signal\n", 21) != 21 ||
        read(ready[0], &byte, 1) != 1 || byte != 'q' ||
        ioctl(terminal, TIOCSWINSZ, &changed) != 0 ||
        read(ready[0], &byte, 1) != 1 || byte != 'w' ||
        write(terminal, "console: suspend signal\n", 24) != 24 ||
        waitpid(worker, &status, WUNTRACED) != worker || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGTSTP || kill(worker, SIGCONT) != 0 ||
        write(terminal, "console: resumed input\n", 23) != 23 ||
        read(ready[0], &byte, 1) != 1 || byte != 's')
        return 97;
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0 ||
        tcsetpgrp(alias, getpgrp()) != 0 ||
        sigprocmask(SIG_UNBLOCK, &mask, NULL) != 0 ||
        write(input[1], "e", 1) != 1 || read(ready[0], &byte, 1) != 1 ||
        byte != 'e')
        return 9401;
    if (setpgid(worker, worker) != -1 || errno != EACCES)
        return 9402;
    if (tcsetpgrp(terminal, getpgid(getppid())) != -1 || errno != EPERM)
        return 9403;
    if (write(input[1], "d", 1) != 1 || waitpid(worker, &status, 0) != worker ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 9404;
    if (getpgid(worker) != -1 || errno != ESRCH)
        return 9405;
    close(input[1]);
    close(ready[0]);
    pid_t middle = fork();
    if (middle < 0)
        return 95;
    if (middle == 0) {
        struct sigaction action = {.sa_handler = job_signal};
        sigemptyset(&action.sa_mask);
        sigaddset(&action.sa_mask, SIGHUP);
        sigaddset(&action.sa_mask, SIGCONT);
        if (sigaction(SIGHUP, &action, NULL) != 0 ||
            sigaction(SIGCONT, &action, NULL) != 0)
            _exit(95);
        pid_t member = fork();
        if (member < 0)
            _exit(95);
        if (member == 0) {
            if (setpgid(0, 0) != 0 || raise(SIGSTOP) != 0)
                _exit(95);
            _exit(job_signals == 3 ? 0 : 95);
        }
        if (waitpid(member, &status, WUNTRACED) != member ||
            !WIFSTOPPED(status) || setsid() != getpid() ||
            tcgetsid(terminal) != -1 || errno != ENOTTY ||
            waitpid(member, &status, 0) != member || !WIFEXITED(status))
            _exit(95);
        _exit(WEXITSTATUS(status));
    }
    if (waitpid(middle, &status, 0) != middle || !WIFEXITED(status))
        return 95;
    if (WEXITSTATUS(status) != 0)
        return WEXITSTATUS(status);
    struct sigaction ignored = {.sa_handler = SIG_IGN};
    sigemptyset(&ignored.sa_mask);
    if (sigaction(SIGHUP, &ignored, NULL) != 0 ||
        ioctl(alias, TIOCNOTTY, 0) != 0 || open("/dev/tty", O_RDWR) != -1 ||
        errno != ENXIO || tcgetsid(terminal) != -1 || errno != ENOTTY)
        return 96;
    int console = open("/dev/console", O_RDWR);
    if (console < 0 || tcgetsid(console) != -1 || errno != ENOTTY ||
        close(console) != 0)
        return 96;
    int acquired = open("/dev/tty1", O_RDWR);
    if (acquired < 0 || tcgetsid(acquired) != getpid())
        return 96;
    return 0;
}

static int check_job_control(void) {
    pid_t child = fork();
    if (child < 0)
        return 92;
    if (child == 0)
        _exit(job_leader());
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status))
        return 96;
    return WEXITSTATUS(status);
}

static _Thread_local volatile sig_atomic_t worker_signals;
static void worker_signal_handler(int number) {
    (void)number;
    ++worker_signals;
}

static void *signal_worker_stress(void *unused) {
    (void)unused;
    sigset_t mask, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &mask, NULL) != 0)
        return (void *)1;
    for (sig_atomic_t round = 0; round < 64; ++round) {
        if (pthread_kill(pthread_self(), SIGUSR1) != 0 ||
            sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 1 ||
            pthread_sigmask(SIG_UNBLOCK, &mask, NULL) != 0)
            return (void *)2;
        uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                            UINT64_C(2000000000);
        while (worker_signals <= round &&
               (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
            sched_yield();
        if (worker_signals != round + 1 ||
            pthread_sigmask(SIG_BLOCK, &mask, NULL) != 0)
            return (void *)3;
    }
    return NULL;
}

static int check_signal_workers(void) {
    /* Independent processes and threads share the control service, while
     * each process's masks, dispositions and delivery stay on its worker. */
    pid_t children[3];
    for (size_t index = 0; index < 3; ++index) {
        children[index] = fork();
        if (children[index] < 0)
            return 1;
        if (children[index] == 0) {
            struct sigaction action = {.sa_handler = worker_signal_handler};
            if (sigaction(SIGUSR1, &action, NULL) != 0)
                _exit(5);
            pthread_t thread;
            if (pthread_create(&thread, NULL, signal_worker_stress, NULL) != 0)
                _exit(2);
            void *result = signal_worker_stress(NULL), *other = (void *)1;
            if (pthread_join(thread, &other) != 0 || result != NULL ||
                other != NULL) {
                printf("signal worker child: main=%ld thread=%ld errno=%d\n",
                       (long)result, (long)other, errno);
                fflush(stdout);
                _exit(3);
            }
            _exit(0);
        }
    }
    for (size_t index = 0; index < 3; ++index) {
        int status;
        if (waitpid(children[index], &status, 0) != children[index] ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            return 4;
    }
    return 0;
}

static int check_signals(void) {
    sigset_t mask, previous_mask, pending, empty;
    sigemptyset(&mask);
    sigemptyset(&empty);
    sigaddset(&mask, SIGUSR1);
    struct sigaction action = {.sa_handler = io_interrupted};
    struct sigaction previous, observed;
    sigemptyset(&action.sa_mask);
    atomic_store_explicit(&io_interrupts, 0, memory_order_relaxed);
    if (sigaction(SIGUSR1, &action, &previous) != 0 ||
        sigaction(SIGKILL, &action, NULL) != -1 || errno != EINVAL ||
        pthread_sigmask(SIG_BLOCK, &mask, &previous_mask) != 0 ||
        kill(getpid(), SIGUSR1) != 0 || kill(getpid(), SIGUSR1) != 0 ||
        sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 1)
        return 83;
    sigset_t blocked = {0}, unmaskable;
    if (pthread_sigmask(SIG_SETMASK, NULL, &blocked) != 0)
        return 8301;
    sigemptyset(&unmaskable);
    sigaddset(&unmaskable, SIGKILL);
    sigaddset(&unmaskable, SIGSTOP);
    struct aether_thread_info before, after;
    if (aether_thread_info(0, &before) != AETHER_OK)
        return 8302;
    uint64_t begin = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    for (unsigned int round = 0; round < 512; ++round) {
        sigset_t observed_mask = {0};
        if (sigprocmask(-1, NULL, &observed_mask) != 0 ||
            memcmp(&observed_mask, &blocked, sizeof(blocked)) != 0 ||
            pthread_sigmask(SIG_BLOCK, &mask, &observed_mask) != 0 ||
            memcmp(&observed_mask, &blocked, sizeof(blocked)) != 0 ||
            pthread_sigmask(SIG_UNBLOCK, &empty, NULL) != 0 ||
            pthread_sigmask(SIG_BLOCK, &unmaskable, NULL) != 0 ||
            pthread_sigmask(SIG_SETMASK, &blocked, NULL) != 0)
            return 8303;
    }
    uint64_t elapsed = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) - begin;
    if (aether_thread_info(0, &after) != AETHER_OK ||
        sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 1 ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 0)
        return 8304;
    printf("libc: unchanged signal masks passed (%llu us, %llu switches)\n",
           (unsigned long long)(elapsed / 1000),
           (unsigned long long)(after.switches - before.switches));
    pthread_t thread;
    void *outcome = (void *)1;
    if (pthread_create(&thread, NULL, signal_mask_worker, NULL) != 0 ||
        pthread_join(thread, &outcome) != 0 || outcome != NULL ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 0 ||
        sigsuspend(&empty) != -1 || errno != EINTR ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 1 ||
        pthread_sigmask(SIG_SETMASK, NULL, &observed.sa_mask) != 0 ||
        sigismember(&observed.sa_mask, SIGUSR1) != 1 ||
        sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 0 ||
        pthread_sigmask(SIG_SETMASK, &previous_mask, NULL) != 0 ||
        sigaction(SIGUSR1, &previous, NULL) != 0)
        return 84;
    action.sa_handler = nested_signal;
    action.sa_flags = SA_NODEFER;
    if (sigaction(SIGUSR2, &action, &previous) != 0 || raise(SIGUSR2) != 0 ||
        nested_calls != 2 || nesting != 0)
        return 85;
    action.sa_handler = io_interrupted;
    action.sa_flags = SA_RESETHAND;
    errno = EBUSY;
    if (sigaction(SIGUSR2, &action, NULL) != 0 || raise(SIGUSR2) != 0 ||
        errno != EBUSY || sigaction(SIGUSR2, NULL, &observed) != 0 ||
        observed.sa_handler != SIG_DFL ||
        sigaction(SIGUSR2, &previous, NULL) != 0)
        return 85;
    action.sa_flags = SA_RESTART;
    if (sigaction(SIGCHLD, &action, &previous) != 0)
        return 8601;
    atomic_store_explicit(&io_interrupts, 0, memory_order_relaxed);
    int ready[2];
    if (pipe(ready) != 0)
        return 8602;
    pid_t child = fork();
    if (child < 0)
        return 8603;
    if (child == 0) {
        close(ready[0]);
        if (pthread_create(&thread, NULL, fork_sleeper, NULL) != 0 ||
            write(ready[1], "r", 1) != 1)
            _exit(87);
        for (;;)
            aether_yield();
    }
    unsigned char byte;
    int status = 0;
    int reaped = close(ready[1]) == 0 && read(ready[0], &byte, 1) == 1 &&
                 close(ready[0]) == 0 && kill(child, SIGTERM) == 0 &&
                 waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
                 WTERMSIG(status) == SIGTERM;
    uint64_t signal_deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(5000000000);
    while (reaped &&
           atomic_load_explicit(&io_interrupts, memory_order_relaxed) == 0 &&
           (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < signal_deadline)
        sched_yield();
    if (!reaped ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 1) {
        fprintf(stderr, "SIGCHLD: status=%d calls=%d errno=%d\n", status,
                atomic_load_explicit(&io_interrupts, memory_order_relaxed),
                errno);
        return 8604;
    }
    action.sa_handler = SIG_IGN;
    action.sa_flags = 0;
    if (sigaction(SIGCHLD, &action, NULL) != 0)
        return 8605;
    for (unsigned int attempt = 0; attempt < 32; ++attempt) {
        child = fork();
        if (child < 0)
            return 8606;
        if (child == 0)
            _exit(12);
        pid_t waited = waitpid(child, &status, 0);
        if (waited != -1 || errno != ECHILD) {
            fprintf(
                stderr,
                "SIGCHLD ignored: attempt=%u waited=%d status=%d errno=%d\n",
                attempt, (int)waited, status, errno);
            return 8607;
        }
    }
    if (sigaction(SIGCHLD, &previous, NULL) != 0)
        return 8611;
    if (kill(INT32_MAX, 0) != -1 || errno != ESRCH) {
        fprintf(stderr, "kill missing: errno=%d\n", errno);
        return 8612;
    }
    if (check_stop_continue() != 0)
        return 8608;
    int stopped = check_nocldstop();
    if (stopped != 0)
        return stopped;
    int watched = check_signalfd();
    if (watched != 0)
        return watched;
    int changed = check_inotify();
    return changed != 0 ? changed : check_waitid();
}

/* A parent that asks not to be told when its children stop. */
static int check_nocldstop(void) {
    struct sigaction action = {.sa_handler = io_interrupted};
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_NOCLDSTOP;
    struct sigaction previous;
    if (sigaction(SIGCHLD, &action, &previous) != 0)
        return 403;
    atomic_store_explicit(&io_interrupts, 0, memory_order_relaxed);
    int gate[2];
    if (pipe(gate) != 0)
        return 403;
    pid_t child = fork();
    if (child < 0)
        return 403;
    if (child == 0) {
        char byte;
        if (close(gate[1]) != 0 || kill(getpid(), SIGSTOP) != 0 ||
            read(gate[0], &byte, 1) != 1)
            _exit(404);
        _exit(0);
    }
    if (close(gate[0]) != 0)
        return 403;
    int status;
    if (waitpid(child, &status, WUNTRACED) != child || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGSTOP)
        return 404;
    if (atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 0)
        return 405;
    if (kill(child, SIGCONT) != 0 ||
        waitpid(child, &status, WCONTINUED) != child || !WIFCONTINUED(status))
        return 406;
    /* Starting again is the same thing seen from the other side, and is the
     * other half of what the flag covers. */
    if (atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 0)
        return 407;
    if (write(gate[1], "x", 1) != 1 || close(gate[1]) != 0 ||
        waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return 408;
    /* The end of the child is announced to the same handler the stop was not
     * announced to. */
    for (unsigned int spin = 0; spin < 1000000; ++spin) {
        if (atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 0)
            break;
        aether_yield();
    }
    if (atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 1)
        return 409;
    if (sigaction(SIGCHLD, &previous, NULL) != 0)
        return 409;
    const char passed[] =
        "libc: a parent can ask not to be told of a child stopping";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* A descriptor that reports the signals a program has blocked. */
static int check_signalfd(void) {
    static const int numbers[2] = {SIGUSR1, SIGUSR2};
    sigset_t mask, previous, pending;
    int descriptors[2] = {-1, -1};
    int result = 0;
    /* Both are blocked for the whole check: a signal with somewhere to go is
     * not waiting to be read, it is on its way to a handler. */
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    if (pthread_sigmask(SIG_BLOCK, &mask, &previous) != 0)
        return 410;
    for (unsigned int index = 0; index < 2; ++index) {
        sigemptyset(&mask);
        sigaddset(&mask, numbers[index]);
        descriptors[index] = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (descriptors[index] < 0) {
            result = 410;
            goto cleanup;
        }
    }
    struct signalfd_siginfo info;
    struct pollfd waiting = {.fd = descriptors[0], .events = POLLIN};
    /* Nothing has arrived, and a descriptor that was asked not to wait says so
     * rather than waiting -- as does a wait of no duration on it. */
    if (read(descriptors[0], &info, sizeof(info)) != -1 || errno != EAGAIN ||
        poll(&waiting, 1, 0) != 0) {
        result = 411;
        goto cleanup;
    }
    if (kill(getpid(), SIGUSR1) != 0) {
        result = 412;
        goto cleanup;
    }
    /* What was sent is now waiting, and a wait on the descriptor says so --
     * which is what a program that supervises others waits in. */
    waiting.revents = 0;
    if (poll(&waiting, 1, 0) != 1 || (waiting.revents & POLLIN) == 0) {
        result = 412;
        goto cleanup;
    }
    if (read(descriptors[0], &info, sizeof(info)) != (ssize_t)sizeof(info) ||
        info.ssi_signo != SIGUSR1) {
        result = 413;
        goto cleanup;
    }
    /* Reading it took it: what was read is not pending any more, and reading
     * again is told to come back rather than handed the same signal twice. */
    if (sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 0 ||
        read(descriptors[0], &info, sizeof(info)) != -1 || errno != EAGAIN) {
        result = 414;
        goto cleanup;
    }
    /* A buffer too small to hold a report is refused, which is Linux's answer
     * and the one that matters: a caller that got a partial report would never
     * learn which signal it had just consumed. */
    if (read(descriptors[0], &info, 1) != -1 || errno != EINVAL) {
        result = 415;
        goto cleanup;
    }
    /* The other signal is blocked as well and the first descriptor is not about
     * it: it is not reported there, and it is still waiting for the descriptor
     * that is. */
    if (kill(getpid(), SIGUSR2) != 0 ||
        read(descriptors[0], &info, sizeof(info)) != -1 || errno != EAGAIN ||
        sigpending(&pending) != 0 || sigismember(&pending, SIGUSR2) != 1 ||
        read(descriptors[1], &info, sizeof(info)) != (ssize_t)sizeof(info) ||
        info.ssi_signo != SIGUSR2) {
        result = 416;
        goto cleanup;
    }
cleanup:
    for (unsigned int index = 0; index < 2; ++index)
        if (descriptors[index] >= 0 && close(descriptors[index]) != 0 &&
            result == 0)
            result = 417;
    /* Nothing is left waiting here, so the mask can be put back without a
     * signal arriving on the way out. */
    if (pthread_sigmask(SIG_SETMASK, &previous, NULL) != 0 && result == 0)
        result = 417;
    if (result != 0)
        return result;
    const char passed[] =
        "libc: a signalfd reports the signals that are waiting";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* What a program that supervises others watches a directory for: a name
 * appearing in it, the file behind that name changing, and the name going away.
 */
static int check_inotify(void) {
    static const char directory[] = "/tmp/inotify-check";
    char file[64];
    snprintf(file, sizeof(file), "%s/file", directory);
    /* The watch goes on an empty place: anything an earlier run of this check
     * left behind is taken out first, so that what arrives afterwards is what
     * this run did and nothing else. */
    if (mkdir(directory, 0755) != 0 && errno != EEXIST)
        return 420;
    (void)unlink(file);
    int descriptor = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (descriptor < 0)
        return 420;
    int result = 0;
    /* A watch on a name that is not there is refused rather than made, which is
     * the same answer Linux gives and the one that matters: a program that
     * watches a directory it has not made yet would otherwise wait for
     * something that can never arrive. */
    if (inotify_add_watch(descriptor, "/tmp/inotify-check/absent", IN_CREATE) !=
            -1 ||
        errno != ENOENT) {
        result = 421;
        goto cleanup;
    }
    int watch = inotify_add_watch(descriptor, directory,
                                  IN_CREATE | IN_MODIFY | IN_DELETE);
    if (watch < 0) {
        result = 422;
        goto cleanup;
    }
    struct inotify_event events[8];
    /* Nothing has happened there yet, so there is nothing to read -- and a
     * wait of no duration agrees rather than blocking. */
    struct pollfd waiting = {.fd = descriptor, .events = POLLIN};
    if (read(descriptor, events, sizeof(events)) != -1 || errno != EAGAIN ||
        poll(&waiting, 1, 0) != 0) {
        result = 423;
        goto cleanup;
    }
    int opened = open(file, O_CREAT | O_WRONLY, 0644);
    if (opened < 0 || write(opened, "x", 1) != 1 || close(opened) != 0) {
        result = 424;
        goto cleanup;
    }
    if (unlink(file) != 0) {
        result = 425;
        goto cleanup;
    }
    /* Three things happened, so there are three records to read. */
    static const struct {
        uint32_t mask;
        const char *name;
    } expected[] = {
        {IN_CREATE, "file"}, {IN_MODIFY, "file"}, {IN_DELETE, "file"}};
    ssize_t count = read(descriptor, events, sizeof(events));
    size_t seen = 0;
    for (size_t at = 0; at < (size_t)(count > 0 ? count : 0);) {
        struct inotify_event *event =
            (struct inotify_event *)(void *)((unsigned char *)events + at);
        bool wanted = seen < sizeof(expected) / sizeof(expected[0]);
        if (event->wd != watch ||
            (wanted && (event->mask != expected[seen].mask ||
                        strcmp(event->name, expected[seen].name) != 0))) {
            result = 426;
            break;
        }
        ++seen;
        at += sizeof(*event) + event->len;
    }
    if (result == 0 && seen != sizeof(expected) / sizeof(expected[0]))
        result = 427;
cleanup:
    if (result == 0 && inotify_rm_watch(descriptor, 0) != -1)
        result = 428;
    if (result == 0 && inotify_rm_watch(descriptor, watch) != 0)
        result = 428;
    if (close(descriptor) != 0 && result == 0)
        result = 428;
    (void)rmdir(directory);
    if (result != 0)
        return result;
    const char passed[] =
        "libc: watching a directory reports the names that changed in it";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* `waitid` is not `waitpid` under another name. */
static int check_waitid(void) {
    int ready[2];
    if (pipe(ready) != 0)
        return 430;
    pid_t child = fork();
    if (child < 0)
        return 430;
    if (child == 0) {
        close(ready[0]);
        if (write(ready[1], "r", 1) != 1)
            _exit(1);
        close(ready[1]);
        _exit(37);
    }
    unsigned char byte;
    siginfo_t info;
    if (close(ready[1]) != 0 || read(ready[0], &byte, 1) != 1 ||
        close(ready[0]) != 0)
        return 430;
    if (waitid(P_ALL, 0, &info, WEXITED | WNOWAIT) != 0 ||
        info.si_pid != child || info.si_code != CLD_EXITED ||
        info.si_status != 37)
        return 431;
    char name[64];
    if (snprintf(name, sizeof(name), "/proc/%d/cgroup", (int)child) <= 0 ||
        access(name, F_OK) != 0)
        return 432;
    siginfo_t again;
    if (waitid(P_PGID, 0, &again, WEXITED | WNOWAIT) != 0 ||
        again.si_pid != child || again.si_code != CLD_EXITED ||
        again.si_status != 37)
        return 433;
    if (waitid(P_PGID, (id_t)getpgrp(), &info, WEXITED) != 0 ||
        info.si_pid != child || info.si_code != CLD_EXITED ||
        info.si_status != 37)
        return 434;
    errno = 0;
    if (waitid(P_PID, (id_t)child, &info, WEXITED | WNOHANG) != -1 ||
        errno != ECHILD)
        return 435;
    /* A death by signal is the same question with a different answer, and it is
     * the one a supervisor acts on: the code says which of the two happened and
     * the status is the signal's number rather than an exit code. */
    int gate[2];
    if (pipe(gate) != 0)
        return 436;
    child = fork();
    if (child < 0)
        return 436;
    if (child == 0) {
        close(gate[1]);
        unsigned char hold;
        (void)read(gate[0], &hold, 1);
        _exit(0);
    }
    if (close(gate[0]) != 0 || kill(child, SIGTERM) != 0)
        return 436;
    if (waitid(P_PID, (id_t)child, &info, WEXITED) != 0 ||
        info.si_pid != child || info.si_code != CLD_KILLED ||
        info.si_status != SIGTERM)
        return 437;
    if (close(gate[1]) != 0)
        return 437;
    if (pipe(ready) != 0)
        return 438;
    child = fork();
    if (child < 0)
        return 438;
    if (child == 0) {
        close(ready[0]);
        if (setpgid(0, 0) != 0 || write(ready[1], "g", 1) != 1)
            _exit(1);
        _exit(38);
    }
    if (close(ready[1]) != 0 || read(ready[0], &byte, 1) != 1 ||
        close(ready[0]) != 0)
        return 438;
    /* Group 1 must not select a child in its own process group. */
    errno = 0;
    if (waitid(P_PGID, 1, &info, WEXITED | WNOHANG) != -1 || errno != ECHILD)
        return 439;
    if (waitid(P_PID, (id_t)child, &info, WEXITED) != 0 ||
        info.si_pid != child || info.si_status != 38)
        return 439;
    const char passed[] =
        "libc: waitid reports how a child ended, and can look without taking";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

static void *pipe_write_thread(void *pointer) {
    struct pipe_writer *writer = pointer;
    writer->error = write(writer->descriptor, writer->data, writer->size) !=
                        (ssize_t)writer->size ||
                    close(writer->descriptor) != 0;
    return NULL;
}

static int pipe_copy(void) {
    unsigned char buffer[8192];
    for (;;) {
        ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (count == 0)
            return 62;
        if (count < 0 || write(STDOUT_FILENO, buffer, (size_t)count) != count)
            return 76;
    }
}

#define POLL_CACHE_PAIRS 80

static void *poll_cache_worker(void *pointer) {
    int (*pairs)[2] = pointer;
    for (size_t pass = 0; pass < 64; ++pass) {
        for (size_t index = 0; index < POLL_CACHE_PAIRS; ++index) {
            int pending = 0;
            struct pollfd entry = {.fd = pairs[index][0], .events = POLLIN};
            if (ioctl(entry.fd, FIONREAD, &pending) != 0 || pending != 1 ||
                poll(&entry, 1, 0) != 1 || entry.revents != POLLIN)
                return (void *)1;
        }
    }
    return NULL;
}

static int check_poll_cache(void) {
    int pairs[4][POLL_CACHE_PAIRS][2];
    pthread_t workers[4];
    size_t opened = 0;
    size_t started = 0;
    int error = 0;
    /* More live rings than cache slots force eviction during readiness reads.
     */
    for (size_t worker = 0; worker < 4 && error == 0; ++worker) {
        for (size_t index = 0; index < POLL_CACHE_PAIRS; ++index) {
            if (pipe(pairs[worker][index]) != 0) {
                error = 1;
                break;
            }
            ++opened;
            if (write(pairs[worker][index][1], "x", 1) != 1) {
                error = 1;
                break;
            }
        }
    }
    while (started < 4 && error == 0) {
        if (pthread_create(&workers[started], NULL, poll_cache_worker,
                           pairs[started]) != 0)
            error = 1;
        else
            ++started;
    }
    for (size_t index = 0; index < started; ++index) {
        void *result = NULL;
        if (pthread_join(workers[index], &result) != 0 || result != NULL)
            error = 1;
    }
    for (size_t index = 0; index < opened; ++index) {
        int *pair = pairs[index / POLL_CACHE_PAIRS][index % POLL_CACHE_PAIRS];
        if (close(pair[0]) != 0 || close(pair[1]) != 0)
            error = 1;
    }
    if (error == 0)
        puts("libc: concurrent poll ring cache eviction passed");
    return error;
}

struct poll_wake {
    int output;
    bool counter;
};

static void *poll_delayed_write(void *pointer) {
    struct poll_wake *wake = pointer;
    usleep(10000);
    uint64_t value = 1;
    ssize_t size = wake->counter ? sizeof(value) : 1;
    return (void *)(uintptr_t)(write(wake->output, &value, size) != size);
}

struct socket_wake {
    int socket;
    struct sockaddr_un address;
    unsigned int kind;
};

static void *socket_delayed_event(void *pointer) {
    struct socket_wake *wake = pointer;
    usleep(5000);
    if (wake->kind == 0)
        return (void *)(uintptr_t)(connect(wake->socket, (void *)&wake->address,
                                           sizeof(wake->address)) != 0);
    return (void *)(uintptr_t)(sendto(wake->socket, "x", 1, 0,
                                      (void *)&wake->address,
                                      sizeof(wake->address)) != 1);
}

static int check_unix_backlog(void) {
    const char path[] = "/tmp/aether-unix-backlog";
    for (unsigned int abstract = 0; abstract < 2; ++abstract) {
        struct socket_wake wake = {.address = {.sun_family = AF_UNIX}};
        memcpy(wake.address.sun_path + abstract, path, sizeof(path));
        if (!abstract)
            (void)unlink(path);
        int listener = socket(AF_UNIX, SOCK_STREAM, 0);
        int queued = socket(AF_UNIX, SOCK_STREAM, 0);
        int nonblocking = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        wake.socket = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr *address = (void *)&wake.address;
        socklen_t length = sizeof(wake.address);
        if (listener < 0 || queued < 0 || nonblocking < 0 || wake.socket < 0 ||
            bind(listener, address, length) != 0 || listen(listener, 0) != 0 ||
            connect(queued, address, length) != 0 ||
            connect(nonblocking, address, length) != -1 || errno != EAGAIN)
            return 1;
        pthread_t worker;
        if (pthread_create(&worker, NULL, socket_delayed_event, &wake) != 0)
            return 1;
        usleep(20000);
        int first = accept(listener, NULL, NULL);
        void *result = NULL;
        if (first < 0 || pthread_join(worker, &result) != 0 || result != NULL)
            return 1;
        int second = accept(listener, NULL, NULL);
        if (second < 0 || close(first) != 0 || close(second) != 0 ||
            close(listener) != 0 || close(queued) != 0 ||
            close(nonblocking) != 0 || close(wake.socket) != 0 ||
            (!abstract && unlink(path) != 0))
            return 1;
    }
    return 0;
}

static int check_socket_path(void) {
    struct sockaddr_un name = {.sun_family = AF_UNIX,
                               .sun_path = "/tmp/libc-socket-path"};
    (void)unlink(name.sun_path);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (listener < 0 || bind(listener, (void *)&name, sizeof(name)) != 0 ||
        listen(listener, 1) != 0)
        return 1;
    int path = open(name.sun_path, O_PATH | O_CLOEXEC);
    struct stat st;
    char byte;
    if (path < 0 || fcntl(path, F_GETFL) != O_PATH ||
        fcntl(path, F_GETFD) != FD_CLOEXEC || fstat(path, &st) != 0 ||
        !S_ISSOCK(st.st_mode) || fcntl(path, F_SETFL, O_NONBLOCK) != -1 ||
        errno != EBADF || read(path, &byte, 1) != -1 || errno != EBADF ||
        unlink(name.sun_path) != 0)
        return 1;
    int replacement = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int peer = socket(AF_UNIX, SOCK_STREAM, 0);
    if (replacement < 0 || peer < 0 ||
        bind(replacement, (void *)&name, sizeof(name)) != 0 ||
        listen(replacement, 1) != 0)
        return 1;
    struct sockaddr_un link = {.sun_family = AF_UNIX};
    snprintf(link.sun_path, sizeof(link.sun_path), "/proc/self/fd/%d", path);
    if (connect(peer, (void *)&link, sizeof(link)) != 0)
        return 1;
    int accepted = accept(listener, NULL, NULL);
    if (accepted < 0 || close(accepted) != 0 || close(peer) != 0 ||
        close(listener) != 0)
        return 1;
    peer = socket(AF_UNIX, SOCK_STREAM, 0);
    if (peer < 0 || connect(peer, (void *)&link, sizeof(link)) != -1 ||
        errno != ECONNREFUSED || close(peer) != 0 || close(path) != 0 ||
        close(replacement) != 0 || unlink(name.sun_path) != 0)
        return 1;
    return 0;
}

static int check_socket_notifications(void) {
    if (check_unix_backlog() != 0)
        return 1;
    /* Recreate each source to exercise mapping retirement and descriptor reuse.
       Wait on the socket, on epoll, and on the epoll descriptor itself. */
    for (unsigned int turn = 0; turn < 32; ++turn) {
        unsigned int kind = turn % 2;
        int source = socket(
            AF_UNIX, (kind == 0 ? SOCK_STREAM : SOCK_DGRAM) | SOCK_NONBLOCK, 0);
        if (source < 0)
            return 1;
        struct socket_wake wake = {
            .socket = source, .kind = kind, .address = {.sun_family = AF_UNIX}};
        snprintf(wake.address.sun_path, sizeof(wake.address.sun_path),
                 "/tmp/poll-socket-%u", turn);
        (void)unlink(wake.address.sun_path);
        if (bind(source, (void *)&wake.address, sizeof(wake.address)) != 0 ||
            (kind == 0 && listen(source, 4) != 0))
            return 1;
        int alias = dup(source);
        if (alias < 0 || close(source) != 0)
            return 1;
        source = alias;
        wake.socket = socket(AF_UNIX, kind == 0 ? SOCK_STREAM : SOCK_DGRAM, 0);
        if (wake.socket < 0)
            return 1;
        int set = epoll_create1(0);
        struct epoll_event event = {.events = EPOLLIN | EPOLLET,
                                    .data.u32 = turn};
        struct pollfd entry = {.fd = source, .events = POLLIN};
        bool poll_set = (turn & 4U) != 0;
        bool wait_set = (turn & 2U) != 0;
        if (set < 0 || epoll_ctl(set, EPOLL_CTL_ADD, source, &event) != 0 ||
            poll(&entry, 1, 0) != 0 ||
            (!poll_set && epoll_wait(set, &event, 1, 0) != 0))
            return 1;
        pthread_t worker;
        if (pthread_create(&worker, NULL, socket_delayed_event, &wake) != 0)
            return 1;
        int ready;
        if (poll_set) {
            struct pollfd epoll = {.fd = set, .events = POLLIN};
            if (poll(&epoll, 1, 1000) != 1 || epoll.revents != POLLIN)
                return 1;
            ready = epoll_wait(set, &event, 1, 0);
        } else {
            ready = wait_set ? epoll_wait(set, &event, 1, 1000)
                             : poll(&entry, 1, 1000);
        }
        void *result = NULL;
        if (pthread_join(worker, &result) != 0 || result != NULL || ready != 1)
            return 1;
        if ((poll_set || wait_set) &&
            (event.data.u32 != turn || event.events != EPOLLIN))
            return 1;
        if (kind == 0) {
            int accepted = accept4(source, NULL, NULL, SOCK_NONBLOCK);
            if (accepted < 0 || close(accepted) != 0)
                return 1;
        } else {
            char buffer[16384];
            if (recv(source, buffer, sizeof(buffer), 0) <= 0)
                return 1;
        }
        if (poll(&entry, 1, 0) != 0 || close(set) != 0 || close(source) != 0)
            return 1;
        if (close(wake.socket) != 0 || unlink(wake.address.sun_path) != 0)
            return 1;
    }
    const char passed[] =
        "libc: listener and inbox readiness notifications passed";
    (void)aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
    return 0;
}

struct delayed_watch {
    int set;
    int descriptor;
};

static void *poll_delayed_add(void *pointer) {
    const struct delayed_watch *watch = pointer;
    struct epoll_event event = {.events = EPOLLIN,
                                .data.fd = watch->descriptor};
    usleep(10000);
    return (void *)(uintptr_t)(epoll_ctl(watch->set, EPOLL_CTL_ADD,
                                         watch->descriptor, &event) != 0);
}

static int check_poll_notifications(void) {
    int pairs[36][2], counter = eventfd(0, EFD_NONBLOCK);
    if (counter < 0)
        return 1;
    struct pollfd entries[73];
    for (unsigned int i = 0; i < 36; ++i) {
        if (pipe(pairs[i]) != 0)
            return 1;
        entries[2 * i] = entries[2 * i + 1] =
            (struct pollfd){.fd = pairs[i][0], .events = POLLIN};
    }
    entries[72] = (struct pollfd){.fd = counter, .events = POLLIN};
    int set = epoll_create1(0);
    if (set < 0)
        return 1;
    struct delayed_watch watch = {.set = set, .descriptor = counter};
    pthread_t adding;
    if (eventfd_write(counter, 1) != 0 ||
        pthread_create(&adding, NULL, poll_delayed_add, &watch) != 0)
        return 1;
    struct epoll_event added;
    int reported = epoll_wait(set, &added, 1, 1000);
    void *added_result;
    eventfd_t initial;
    if (pthread_join(adding, &added_result) != 0 || added_result != NULL ||
        reported != 1 || added.data.fd != counter ||
        epoll_ctl(set, EPOLL_CTL_DEL, counter, NULL) != 0 ||
        eventfd_read(counter, &initial) != 0 || initial != 1)
        return 1;
    for (unsigned int i = 0; i < 36; ++i) {
        struct epoll_event event = {.events = EPOLLIN, .data.u32 = i};
        if (epoll_ctl(set, EPOLL_CTL_ADD, pairs[i][0], &event) != 0)
            return 1;
    }
    struct epoll_event event = {.events = EPOLLIN, .data.u32 = 36};
    if (epoll_ctl(set, EPOLL_CTL_ADD, counter, &event) != 0)
        return 1;
    for (unsigned int turn = 0; turn < 12; ++turn) {
        unsigned int index = (turn * 7) % 36;
        struct poll_wake wake = {.output = turn % 3 ? pairs[index][1] : counter,
                                 .counter = turn % 3 == 0};
        pthread_t worker;
        if (pthread_create(&worker, NULL, poll_delayed_write, &wake) != 0)
            return 1;
        int ready;
        if (turn % 2 == 0)
            ready = poll(entries, 73, 1000);
        else {
            struct epoll_event raised;
            ready = epoll_wait(set, &raised, 1, 1000);
            if (ready == 1 && raised.data.u32 != (wake.counter ? 36 : index))
                return 1;
        }
        void *result = NULL;
        if (pthread_join(worker, &result) != 0 || result != NULL ||
            ready != (turn % 2 == 0 && !wake.counter ? 2 : 1))
            return 1;
        uint64_t value = 0;
        ssize_t size = wake.counter ? sizeof(value) : 1;
        if (read(wake.counter ? counter : pairs[index][0], &value, size) !=
            size)
            return 1;
    }
    for (unsigned int i = 0; i < 36; ++i)
        if (close(pairs[i][0]) != 0 || close(pairs[i][1]) != 0)
            return 1;
    if (close(set) != 0 || close(counter) != 0)
        return 1;
    const char passed[] =
        "libc: poll and epoll notification vectors and overflow passed";
    (void)aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
    return 0;
}

static int check_pidfd_notifications(void) {
    for (unsigned int iteration = 0; iteration < 8; ++iteration) {
        int gate[2];
        if (pipe(gate) != 0)
            return 1;
        pid_t child = fork();
        if (child == 0) {
            char byte;
            close(gate[1]);
            _exit(read(gate[0], &byte, 1) == 1 ? 23 : 24);
        }
        if (child < 0)
            return 1;
        close(gate[0]);
        int watched = (int)syscall(SYS_pidfd_open, child, 0);
        int alias = dup(watched);
        int set = epoll_create1(EPOLL_CLOEXEC);
        struct statfs space;
        struct epoll_event event = {.events = EPOLLIN | EPOLLOUT | EPOLLET,
                                    .data.fd = alias};
        if (watched < 0 || alias < 0 || set < 0 ||
            fstatfs(alias, &space) != 0 ||
            space.f_type != ANON_INODE_FS_MAGIC ||
            epoll_ctl(set, EPOLL_CTL_ADD, alias, &event) != 0)
            return 1;
        struct pollfd probe = {.fd = watched, .events = POLLIN | POLLOUT};
        if ((iteration & 1) == 0 &&
            (poll(&probe, 1, 0) != 0 || epoll_wait(set, &event, 1, 0) != 0))
            return 1;
        if (write(gate[1], "x", 1) != 1 || close(gate[1]) != 0)
            return 1;
        if ((iteration & 1) == 0 &&
            (epoll_wait(set, &event, 1, 2000) != 1 ||
             (event.events & EPOLLIN) == 0 || (event.events & EPOLLOUT) != 0))
            return 1;
        int status;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 23 || close(watched) != 0)
            return 1;
        probe.fd = alias;
        if (poll(&probe, 1, 0) != 1 ||
            (probe.revents & (POLLIN | POLLHUP)) != (POLLIN | POLLHUP) ||
            (probe.revents & POLLOUT) != 0 || close(alias) != 0 ||
            close(set) != 0)
            return 1;
    }
    const char passed[] = "libc: pidfd notifications, aliases and reap passed";
    (void)aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
    return 0;
}

/* poll(2), which is the readiness call a program falls back to when it has no
 * epoll. */
static int check_poll(void) {
    if (check_socket_path() != 0 || check_poll_notifications() != 0 ||
        check_socket_notifications() != 0 || check_poll_cache() != 0 ||
        check_pidfd_notifications() != 0)
        return 63;
    int pair[2];
    if (pipe(pair) != 0)
        return 63;
    struct pollfd entry = {.fd = pair[0], .events = POLLIN, .revents = 0};
    if (poll(&entry, 1, 0) != 0 || entry.revents != 0)
        return 64;
    /* A slot asking for no events is not a descriptor to report on, whatever
     * state it is in; neither is one the caller left out of the array. */
    struct pollfd idle = {.fd = pair[0], .events = 0, .revents = 0};
    struct pollfd absent = {.fd = -1, .events = POLLIN, .revents = 0};
    if (poll(&idle, 1, 0) != 0 || idle.revents != 0 ||
        poll(&absent, 1, 0) != 0 || absent.revents != 0)
        return 64;
    unsigned char byte = 0x2a;
    if (write(pair[1], &byte, 1) != 1)
        return 65;
    entry.revents = 0;
    if (poll(&entry, 1, 0) != 1 || (entry.revents & POLLIN) == 0 ||
        read(pair[0], &byte, 1) != 1 || byte != 0x2a)
        return 65;
    struct pollfd writable = {.fd = pair[1], .events = POLLOUT, .revents = 0};
    if (poll(&writable, 1, 0) != 1 || (writable.revents & POLLOUT) == 0)
        return 66;
    struct timespec before, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before) != 0)
        return 67;
    entry.revents = 0;
    if (poll(&entry, 1, 50) != 0 || entry.revents != 0 ||
        clock_gettime(CLOCK_MONOTONIC, &after) != 0)
        return 67;
    int64_t waited =
        ((int64_t)after.tv_sec - (int64_t)before.tv_sec) * 1000 +
        ((int64_t)after.tv_nsec - (int64_t)before.tv_nsec) / 1000000;
    if (waited < 40 || waited > 4000)
        return 68;
    /* Closed, so the call must say so in the event and leave errno alone: a
     * caller that cannot tell POLLNVAL from a failed poll has no way to find
     * the descriptor it closed by accident. */
    struct pollfd closed = {.fd = pair[0], .events = POLLIN, .revents = 0};
    if (close(pair[0]) != 0 || close(pair[1]) != 0)
        return 69;
    errno = 0;
    if (poll(&closed, 1, 0) != 1 || closed.revents != POLLNVAL || errno != 0)
        return 69;
    const char passed[] = "libc: poll readiness, timeout and POLLNVAL passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* epoll, which is poll's question asked once about a set of descriptors instead
 * of once per call about an array. */
static int check_epoll(void) {
    int pair[2];
    if (pipe(pair) != 0)
        return 301;
    int set = epoll_create1(0);
    if (set < 0)
        return 302;
    struct epoll_event event = {.events = EPOLLIN, .data = {.u64 = 0x5eed1e}};
    if (epoll_ctl(set, EPOLL_CTL_ADD, pair[0], &event) != 0)
        return 303;
    /* Registering the same descriptor twice is a mistake worth being told
     * about rather than a second entry. */
    errno = 0;
    if (epoll_ctl(set, EPOLL_CTL_ADD, pair[0], &event) != -1 || errno != EEXIST)
        return 304;
    struct epoll_event events[4];
    if (epoll_wait(set, events, 4, 0) != 0)
        return 305;
    unsigned char byte = 0x5a;
    if (write(pair[1], &byte, 1) != 1)
        return 306;
    /* What is asked for is returned with the token it was registered with, not
     * with the descriptor: that is the whole of what an event loop reads. */
    if (epoll_wait(set, events, 4, 0) != 1 ||
        (events[0].events & EPOLLIN) == 0 || events[0].data.u64 != 0x5eed1e ||
        read(pair[0], &byte, 1) != 1 || byte != 0x5a)
        return 306;
    /* The set has nothing more to report now that the byte has been taken out
     * of the pipe, and asking it not to wait says so. */
    if (epoll_wait(set, events, 4, 0) != 0)
        return 307;
    /* A pipe's write end is the descriptor that is always ready to be written,
     * which is what makes it worth registering beside the read end: a set that
     * held one descriptor and reported it whatever was asked about would pass
     * everything above and fail here. */
    struct epoll_event writable = {.events = EPOLLOUT,
                                   .data = {.u64 = 0x5eed1f}};
    if (epoll_ctl(set, EPOLL_CTL_ADD, pair[1], &writable) != 0)
        return 308;
    if (epoll_wait(set, events, 4, 0) != 1 ||
        (events[0].events & EPOLLOUT) == 0 || events[0].data.u64 != 0x5eed1f)
        return 308;
    /* Now registered for the direction it can never be ready in. */
    struct epoll_event reading = {.events = EPOLLIN, .data = {.u64 = 0x5eed20}};
    if (epoll_ctl(set, EPOLL_CTL_MOD, pair[1], &reading) != 0)
        return 309;
    struct timespec before, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before) != 0)
        return 310;
    int raised = epoll_wait(set, events, 4, 50);
    if (raised != 0 || clock_gettime(CLOCK_MONOTONIC, &after) != 0)
        return 310;
    int64_t waited =
        ((int64_t)after.tv_sec - (int64_t)before.tv_sec) * 1000 +
        ((int64_t)after.tv_nsec - (int64_t)before.tv_nsec) / 1000000;
    if (waited < 40 || waited > 4000)
        return 311;
    if (epoll_ctl(set, EPOLL_CTL_DEL, pair[1], NULL) != 0)
        return 312;
    /* What was taken out is not watched any more, so the descriptor that was
     * just registered for writing and then dropped is not reported. */
    if (epoll_wait(set, events, 4, 0) != 0)
        return 312;
    /* Every call about a set that is not one, and the close that makes a set
     * stop being one: the descriptor a set is named by never came from the
     * server, so close is the one call that has to answer for it without
     * asking. */
    errno = 0;
    if (epoll_ctl(set - 1, EPOLL_CTL_ADD, pair[1], &reading) != -1 ||
        errno != EBADF)
        return 313;
    if (close(set) != 0)
        return 314;
    errno = 0;
    if (epoll_wait(set, events, 4, 0) != -1 || errno != EBADF)
        return 314;
    errno = 0;
    if (close(set) != -1 || errno != EBADF)
        return 314;
    if (close(pair[0]) != 0 || close(pair[1]) != 0)
        return 315;
    /* Tokio watches both directions with EPOLLET. An initial writable event
     * must not swallow incoming data while the socket remains writable. */
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair) != 0)
        return 316;
    set = epoll_create1(EPOLL_CLOEXEC);
    event.events = EPOLLIN | EPOLLOUT | EPOLLET;
    if (set < 0 || epoll_ctl(set, EPOLL_CTL_ADD, pair[0], &event) != 0 ||
        epoll_wait(set, events, 4, 0) != 1 || events[0].events != EPOLLOUT ||
        epoll_wait(set, events, 4, 0) != 0)
        return 317;
    for (int turn = 0; turn < 2; ++turn) {
        if (send(pair[1], &byte, 1, 0) != 1 ||
            epoll_wait(set, events, 4, 100) != 1 ||
            (events[0].events & EPOLLIN) == 0 ||
            events[0].data.u64 != event.data.u64 ||
            epoll_wait(set, events, 4, 0) != 0 ||
            recv(pair[0], &byte, 1, 0) != 1)
            return 318;
    }
    if (epoll_wait(set, events, 4, 0) != 0)
        return 318;
    if (close(pair[0]) != 0 || close(pair[1]) != 0 || close(set) != 0)
        return 319;
    /* A compositor watches EPOLLIN and expects an unrequested EPOLLHUP
     * when a client disconnects. A write-half shutdown still allows replies. */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 319;
    set = epoll_create1(EPOLL_CLOEXEC);
    event.events = EPOLLIN | EPOLLRDHUP;
    if (set < 0 || epoll_ctl(set, EPOLL_CTL_ADD, pair[0], &event) != 0 ||
        shutdown(pair[1], SHUT_WR) != 0 ||
        epoll_wait(set, events, 1, 100) != 1 ||
        events[0].events != (EPOLLIN | EPOLLRDHUP) ||
        recv(pair[0], &byte, 1, MSG_DONTWAIT) != 0 ||
        send(pair[1], &byte, 1, MSG_NOSIGNAL) != -1 || errno != EPIPE ||
        write(pair[0], &byte, 1) != 1 || read(pair[1], &byte, 1) != 1)
        return 319;
    event.events = EPOLLIN;
    if (epoll_ctl(set, EPOLL_CTL_MOD, pair[0], &event) != 0 ||
        close(pair[1]) != 0 || epoll_wait(set, events, 1, 100) != 1 ||
        events[0].events != (EPOLLIN | EPOLLHUP) ||
        read(pair[0], &byte, 1) != 0 || close(pair[0]) != 0 || close(set) != 0)
        return 319;
    int counter = eventfd(1, EFD_NONBLOCK);
    int sockets[3][2];
    set = epoll_create1(0);
    event = (struct epoll_event){.events = EPOLLIN, .data.fd = counter};
    if (counter < 0 || set < 0 ||
        epoll_ctl(set, EPOLL_CTL_ADD, counter, &event))
        return 319;
    for (size_t index = 0; index < 3; ++index) {
        if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, sockets[index]))
            return 319;
        event.data.fd = sockets[index][0];
        if (epoll_ctl(set, EPOLL_CTL_ADD, event.data.fd, &event) ||
            send(sockets[index][1], &byte, 1, 0) != 1 ||
            epoll_wait(set, events, 4, 0) != (int)index + 2)
            return 319;
    }
    pid_t child = fork();
    if (child == 0)
        _exit(epoll_wait(set, events, 4, 0) == 4 && close(set) == 0 ? 0 : 1);
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        epoll_wait(set, events, 4, 0) != 4)
        return 319;
    if (recv(sockets[0][0], &byte, 1, 0) != 1 ||
        epoll_wait(set, events, 4, 0) != 3 ||
        epoll_ctl(set, EPOLL_CTL_DEL, sockets[1][0], NULL) || close(counter) ||
        epoll_wait(set, events, 4, 0) != 1 ||
        events[0].data.fd != sockets[2][0] ||
        recv(sockets[2][0], &byte, 1, 0) != 1 ||
        epoll_wait(set, events, 4, 0) != 0)
        return 319;
    for (size_t index = 0; index < 3; ++index)
        if (close(sockets[index][0]) || close(sockets[index][1]))
            return 319;
    if (close(set))
        return 319;
    const char passed[] =
        "libc: epoll registration, readiness, timeout and close passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* eventfd(2), the counter a program waits on when it wants to be woken rather
 * than told something. */
static void *eventfd_waker(void *argument) {
    int descriptor = (int)(intptr_t)argument;
    uint64_t value = 3;
    /* Long enough that the waiter is in the poll below when this arrives --
     * a write that landed first would prove nothing about being woken. */
    usleep(20000);
    if (write(descriptor, &value, sizeof(value)) != (ssize_t)sizeof(value))
        return (void *)1;
    return NULL;
}

struct eventfd_race {
    int descriptor;
    atomic_bool start;
    atomic_uint done;
};

static void *eventfd_writer(void *argument) {
    struct eventfd_race *race = argument;
    while (!atomic_load_explicit(&race->start, memory_order_acquire))
        sched_yield();
    void *result = NULL;
    for (unsigned int index = 0; index < 10000; ++index) {
        if (eventfd_write(race->descriptor, 1) != 0) {
            result = (void *)1;
            break;
        }
    }
    atomic_fetch_add_explicit(&race->done, 1, memory_order_release);
    return result;
}

static bool eventfd_concurrent(int flags) {
    struct eventfd_race race = {.descriptor = eventfd(0, EFD_NONBLOCK | flags)};
    if (race.descriptor < 0)
        return false;
    pthread_t writers[4];
    size_t started = 0;
    for (; started < 4; ++started)
        if (pthread_create(&writers[started], NULL, eventfd_writer, &race) != 0)
            break;
    atomic_store_explicit(&race.start, true, memory_order_release);
    bool success = started == 4;
    uint64_t total = 0;
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(5000000000);
    for (;;) {
        bool finished =
            atomic_load_explicit(&race.done, memory_order_acquire) == started;
        uint64_t value;
        if (eventfd_read(race.descriptor, &value) == 0) {
            total += value;
        } else if (errno != EAGAIN) {
            success = false;
            break;
        } else if (finished) {
            break;
        } else {
            sched_yield();
        }
        if (aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline) {
            success = false;
            break;
        }
    }
    for (size_t index = 0; index < started; ++index) {
        void *result;
        if (pthread_join(writers[index], &result) != 0 || result != NULL)
            success = false;
    }
    if (close(race.descriptor) != 0)
        success = false;
    if (total != started * 10000)
        fprintf(stderr, "libc: eventfd concurrent count=%llu expected=%zu\n",
                (unsigned long long)total, started * 10000);
    return success && total == started * 10000;
}

static int check_eventfd(void) {
    int counter = eventfd(0, EFD_NONBLOCK);
    if (counter < 0)
        return 320;
    int alias = dup(counter), enabled = 0;
    if (alias < 0 || (fcntl(alias, F_GETFL) & O_NONBLOCK) == 0 ||
        ioctl(counter, FIONBIO, &enabled) != 0 ||
        (fcntl(alias, F_GETFL) & O_NONBLOCK) != 0 ||
        fcntl(alias, F_SETFL, O_NONBLOCK) != 0 ||
        (fcntl(counter, F_GETFL) & O_NONBLOCK) == 0 || close(alias) != 0)
        return 320;
    /* Empty, so nothing to read -- and with EFD_NONBLOCK that is a failure to
     * report rather than a wait, which is what makes the check above it
     * meaningful. */
    uint64_t value = 0;
    errno = 0;
    if (read(counter, &value, sizeof(value)) != -1 || errno != EAGAIN)
        return 321;
    struct pollfd entry = {.fd = counter, .events = POLLIN, .revents = 0};
    if (poll(&entry, 1, 0) != 0 || entry.revents != 0)
        return 322;
    /* A counter is always writable until it is full, so this is the one
     * readiness that does not have to be waited for. */
    struct pollfd writable = {.fd = counter, .events = POLLOUT, .revents = 0};
    if (poll(&writable, 1, 0) != 1 || (writable.revents & POLLOUT) == 0)
        return 322;
    uint64_t added = 5;
    if (write(counter, &added, sizeof(added)) != (ssize_t)sizeof(added))
        return 323;
    entry.revents = 0;
    if (poll(&entry, 1, 0) != 1 || (entry.revents & POLLIN) == 0)
        return 323;
    /* Reading empties it: what comes back is everything that was added, and the
     * next read finds nothing again. */
    if (read(counter, &value, sizeof(value)) != (ssize_t)sizeof(value) ||
        value != 5)
        return 324;
    errno = 0;
    if (read(counter, &value, sizeof(value)) != -1 || errno != EAGAIN)
        return 324;
    /* The wakeup itself: one thread waits in poll, another adds to the counter
     * after a delay, and the wait has to end because of that and not because
     * its timeout ran out. */
    int waiting = eventfd(0, EFD_NONBLOCK);
    if (waiting < 0)
        return 325;
    pthread_t waker;
    if (pthread_create(&waker, NULL, eventfd_waker,
                       (void *)(intptr_t)waiting) != 0)
        return 325;
    struct pollfd blocked = {.fd = waiting, .events = POLLIN, .revents = 0};
    struct timespec before, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before) != 0)
        return 326;
    if (poll(&blocked, 1, 5000) != 1 || (blocked.revents & POLLIN) == 0 ||
        clock_gettime(CLOCK_MONOTONIC, &after) != 0)
        return 326;
    int64_t waited =
        ((int64_t)after.tv_sec - (int64_t)before.tv_sec) * 1000 +
        ((int64_t)after.tv_nsec - (int64_t)before.tv_nsec) / 1000000;
    /* Woken, and woken by the write rather than by the timeout: a poll that ran
     * its five seconds out and then reported readiness would satisfy the count
     * and fail here. */
    if (waited > 2000)
        return 327;
    if (read(waiting, &value, sizeof(value)) != (ssize_t)sizeof(value) ||
        value != 3)
        return 327;
    void *result = NULL;
    if (pthread_join(waker, &result) != 0 || result != NULL)
        return 328;
    if (eventfd_write(counter, UINT64_MAX - 1) != 0 ||
        eventfd_write(counter, 1) != -1 || errno != EAGAIN ||
        eventfd_read(counter, &value) != 0 || value != UINT64_MAX - 1 ||
        eventfd_write(counter, UINT64_MAX) != -1 || errno != EINVAL)
        return 329;
    pid_t child = fork();
    if (child < 0)
        return 329;
    if (child == 0) {
        usleep(20000);
        _exit(eventfd_write(waiting, 42) != 0);
    }
    bool shared = poll(&blocked, 1, 2000) == 1 &&
                  eventfd_read(waiting, &value) == 0 && value == 42;
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 || !shared)
        return 329;
    if (close(waiting) != 0 || close(counter) != 0)
        return 329;
    if (!eventfd_concurrent(0) || !eventfd_concurrent(EFD_SEMAPHORE))
        return 329;
    const char passed[] =
        "libc: eventfd counts, polls and wakes a waiting thread";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* timerfd(2), which is a deadline a program waits on rather than a sleep it
 * takes. */
static void *rearm_timerfd(void *argument) {
    int descriptor = *(int *)argument;
    usleep(50000);
    struct itimerspec setting = {.it_value = {0, 20000000}};
    return (void *)(intptr_t)timerfd_settime(descriptor, 0, &setting, NULL);
}

static int check_timerfd_rearm(int timer) {
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = timer};
    if (epoll < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, timer, &event) != 0)
        return 362;
    for (unsigned int mode = 0; mode < 4; ++mode) {
        /* Arm an inactive timer, or shorten a deadline already being waited
         * on, from another thread. Both poll and epoll must notice rearming. */
        struct itimerspec setting = {.it_value = {mode & 1 ? 2 : 0, 0}};
        if (timerfd_settime(timer, 0, &setting, NULL) != 0)
            return 363;
        pthread_t thread;
        if (pthread_create(&thread, NULL, rearm_timerfd, &timer) != 0)
            return 364;
        struct pollfd entry = {.fd = timer, .events = POLLIN};
        int ready =
            mode < 2 ? poll(&entry, 1, 500) : epoll_wait(epoll, &event, 1, 500);
        void *result;
        if (pthread_join(thread, &result) != 0 || result != NULL || ready != 1)
            return 365;
        uint64_t fired;
        if (read(timer, &fired, sizeof(fired)) != sizeof(fired) || fired != 1)
            return 366;
    }
    return close(epoll) != 0 ? 367 : 0;
}

static int check_timerfd(void) {
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (timer < 0)
        return 350;
    /* A timer that was never set is not a timer that has gone off. */
    uint64_t fired = 0;
    errno = 0;
    if (read(timer, &fired, sizeof(fired)) != -1 || errno != EAGAIN)
        return 351;
    struct pollfd entry = {.fd = timer, .events = POLLIN, .revents = 0};
    if (poll(&entry, 1, 0) != 0 || entry.revents != 0)
        return 351;
    /* Set for a tenth of a second: not due yet, then due. */
    struct itimerspec setting = {.it_interval = {0, 0},
                                 .it_value = {0, 100000000}};
    if (timerfd_settime(timer, 0, &setting, NULL) != 0)
        return 352;
    if (poll(&entry, 1, 0) != 0 || entry.revents != 0)
        return 352;
    entry.revents = 0;
    if (poll(&entry, 1, 2000) != 1 || (entry.revents & POLLIN) == 0)
        return 353;
    if (read(timer, &fired, sizeof(fired)) != (ssize_t)sizeof(fired) ||
        fired != 1)
        return 353;
    /* A one-shot that has gone off does not go off again. */
    errno = 0;
    if (read(timer, &fired, sizeof(fired)) != -1 || errno != EAGAIN)
        return 354;
    /* Repeating, with a tenth-of-a-second interval left unread for about a
     * third of a second: three expirations, and the next one due on the
     * original phase rather than a third of a second from now. */
    struct itimerspec repeating = {.it_interval = {0, 100000000},
                                   .it_value = {0, 100000000}};
    if (timerfd_settime(timer, 0, &repeating, NULL) != 0)
        return 355;
    struct itimerspec reported;
    if (timerfd_gettime(timer, &reported) != 0 ||
        reported.it_interval.tv_nsec != 100000000)
        return 355;
    usleep(350000);
    if (read(timer, &fired, sizeof(fired)) != (ssize_t)sizeof(fired))
        return 356;
    if (fired < 2 || fired > 5)
        return 356;
    /* What is left of the current interval must be less than a whole one --
     * which is what says the deadline advanced by whole intervals from where it
     * was set, not from where it was read. */
    if (timerfd_gettime(timer, &reported) != 0 ||
        reported.it_value.tv_sec != 0 || reported.it_value.tv_nsec >= 100000000)
        return 357;
    /* Disarming is a time of zero, and a disarmed timer is not readable and
     * reports nothing due. */
    struct itimerspec off = {.it_interval = {0, 0}, .it_value = {0, 0}};
    if (timerfd_settime(timer, 0, &off, &reported) != 0)
        return 358;
    if (reported.it_interval.tv_nsec != 100000000)
        return 358;
    errno = 0;
    if (read(timer, &fired, sizeof(fired)) != -1 || errno != EAGAIN)
        return 359;
    /* An alarm clock is refused rather than answered with a timer that can
     * never do what it was asked for: nothing here suspends, so nothing here
     * can wake the machine from one. */
    errno = 0;
    if (timerfd_create(CLOCK_REALTIME_ALARM, 0) != -1 || errno != ENOTSUP)
        return 360;
    int rearm_error = check_timerfd_rearm(timer);
    if (rearm_error != 0)
        return rearm_error;
    if (close(timer) != 0)
        return 361;
    /* Closed, so no longer a descriptor at all. */
    errno = 0;
    if (timerfd_settime(timer, 0, &off, NULL) != -1 || errno != EBADF)
        return 361;
    const char passed[] =
        "libc: timerfd deadlines, counts, phase and disarm passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* What a mount that was made noexec does to the programs in it. */
static int execve_child_error(const char *path) {
    pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        char *const arguments[] = {(char *)path, NULL};
        char *const environment[] = {NULL};
        execve(path, arguments, environment);
        /* Only reached when the exec was refused, which is the whole of what
         * the child is here to report. */
        _exit(errno == 0 ? 1 : errno);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child)
        return -1;
    if (!WIFEXITED(status))
        return -2;
    return WEXITSTATUS(status);
}

static int check_noexec(void) {
    static const char contents[] = "this is not a program\n";
    const char *noexec_path = "/tmp/noexec/program";
    const char *plain_path = "/tmp/plain/program";
    if (mkdir("/tmp/noexec", 0777) != 0 && errno != EEXIST)
        return 330;
    if (mkdir("/tmp/plain", 0777) != 0 && errno != EEXIST)
        return 330;
    if (mount("tmpfs", "/tmp/noexec", "tmpfs", MS_NOEXEC, NULL) != 0)
        return 331;
    if (mount("tmpfs", "/tmp/plain", "tmpfs", 0, NULL) != 0)
        return 331;
    /* The same bytes, written the same way, into two mounts that differ only
     * in the flag. */
    const char *paths[] = {noexec_path, plain_path};
    for (unsigned int index = 0; index < 2; ++index) {
        int file = open(paths[index], O_CREAT | O_WRONLY | O_TRUNC, 0777);
        if (file < 0)
            return 332;
        if (write(file, contents, sizeof(contents) - 1) !=
                (ssize_t)(sizeof(contents) - 1) ||
            close(file) != 0)
            return 332;
    }
    int refused = execve_child_error(noexec_path);
    int allowed = execve_child_error(plain_path);
    if (refused != EACCES)
        return refused < 0 ? 333 : 340 + (refused & 0x3f);
    /* Not a claim about what the other mount answers, only that it is not the
     * same answer: the file is unreadable to the loader either way, and it is
     * the mount that made the difference. */
    if (allowed == EACCES || allowed == -1 || allowed == -2)
        return allowed == EACCES ? 334 : 335;
    /* And the table has to say so. */
    char table[4096];
    int listing = open("/proc/self/mountinfo", O_RDONLY);
    if (listing < 0)
        return 336;
    ssize_t used = read(listing, table, sizeof(table) - 1);
    if (used <= 0 || close(listing) != 0)
        return 336;
    table[used] = 0;
    char *line = strstr(table, "/tmp/noexec ");
    if (line == NULL || strstr(line, "noexec") == NULL)
        return 337;
    line = strstr(table, "/tmp/plain ");
    if (line == NULL)
        return 338;
    /* The plain mount's line ends at the next newline, so a `noexec` past that
     * belongs to a later mount and is not this one's. */
    char *end = strchr(line, '\n');
    if (end != NULL)
        *end = 0;
    if (strstr(line, "noexec") != NULL)
        return 339;
    const char passed[] =
        "libc: a noexec mount refuses to run what a plain one does not";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* The filesystem type Linux reports for a cgroup2 hierarchy, which is the
 * number systemd compares against to decide whether a cgroup mount is the
 * unified one. */
#define CHECK_CGROUP2_MAGIC 0x63677270L
#define CHECK_TMPFS_MAGIC 0x01021994L

/* Read a whole small file, and say how much of it there was or -1. */
static ssize_t read_text(const char *path, char *buffer, size_t capacity) {
    int file = open(path, O_RDONLY);
    if (file < 0)
        return -1;
    ssize_t used = read(file, buffer, capacity - 1);
    if (used < 0 || close(file) != 0)
        return -1;
    buffer[used] = 0;
    return used;
}

/* Whether a file of one number per line has this number in it. */
static bool lists_number(const char *text, const char *number) {
    size_t length = strlen(number);
    const char *cursor = text;
    for (;;) {
        const char *end = strchr(cursor, '\n');
        size_t here = end == NULL ? strlen(cursor) : (size_t)(end - cursor);
        if (here == length && memcmp(cursor, number, length) == 0)
            return true;
        if (end == NULL)
            return false;
        cursor = end + 1;
    }
}

/* The cgroup2 hierarchy, as much of it as this system can answer for. */
static int check_cgroup(void) {
    const char *root = "/tmp/cgroup";
    if (mkdir(root, 0777) != 0 && errno != EEXIST)
        return 370;
    if (mount("cgroup2", root, "cgroup2", 0, NULL) != 0)
        return 371;
    /* The one field statfs has that statvfs does not, and the reason this
     * filesystem exists at all: a program that reads it is asking which kind of
     * filesystem it is standing in, and nothing else can tell it. */
    struct statfs space;
    if (statfs(root, &space) != 0)
        return 372;
    if (space.f_type != CHECK_CGROUP2_MAGIC)
        return 373;
    char text[512];
    ssize_t used =
        read_text("/tmp/cgroup/cgroup.controllers", text, sizeof(text));
    if (used != 0)
        return 374;
    /* A group, and a group inside it: the tree is a tree, not a floor. */
    if (mkdir("/tmp/cgroup/system.slice", 0777) != 0)
        return 375;
    if (mkdir("/tmp/cgroup/system.slice/test.service", 0777) != 0)
        return 376;
    if (mkdir("/tmp/cgroup/system.slice/test.service", 0777) != -1 ||
        errno != EEXIST)
        return 377;
    if (statfs("/tmp/cgroup/system.slice", &space) != 0 ||
        space.f_type != CHECK_CGROUP2_MAGIC)
        return 378;
    /* This process, put in the group it just made and read back out again. */
    char number[32], entry[40];
    if (snprintf(number, sizeof(number), "%d", (int)getpid()) <= 0 ||
        snprintf(entry, sizeof(entry), "%s\n", number) <= 0)
        return 379;
    size_t length = strlen(entry);
    const char *procs = "/tmp/cgroup/system.slice/test.service/cgroup.procs";
    int file = open(procs, O_WRONLY);
    if (file < 0)
        return 380;
    if (write(file, entry, length) != (ssize_t)length || close(file) != 0)
        return 381;
    used = read_text(procs, text, sizeof(text));
    if (used <= 0 || strcmp(text, entry) != 0)
        return 382;
    /* A process is in one group, so being put somewhere is being taken out of
     * where it was: the root no longer lists it. */
    char root_text[4096];
    used = read_text("/tmp/cgroup/cgroup.procs", root_text, sizeof(root_text));
    if (used < 0 || lists_number(root_text, number))
        return 383;
    /* And the group says it is holding something, which the one above it
     * reports as a descendant rather than as a member. */
    used = read_text("/tmp/cgroup/system.slice/test.service/cgroup.events",
                     text, sizeof(text));
    if (used <= 0 || strstr(text, "populated 1") == NULL)
        return 384;
    used =
        read_text("/tmp/cgroup/system.slice/cgroup.stat", text, sizeof(text));
    if (used <= 0 || strstr(text, "nr_descendants 1") == NULL)
        return 385;
    used = read_text("/tmp/cgroup/system.slice/test.service/cgroup.type", text,
                     sizeof(text));
    if (used <= 0 || strcmp(text, "domain\n") != 0)
        return 386;
    /* A group is not something to freeze here, and the file says so rather
     * than accepting a value it would not keep to. */
    file =
        open("/tmp/cgroup/system.slice/test.service/cgroup.freeze", O_WRONLY);
    if (file < 0)
        return 387;
    ssize_t wrote = write(file, "1\n", 2);
    int refused = errno;
    if (close(file) != 0)
        return 388;
    if (wrote != -1 || refused != EOPNOTSUPP)
        return 388;
    /* A group with a group in it is not one that can go, and one with a
     * process in it is not either. */
    if (rmdir("/tmp/cgroup/system.slice") != -1 || errno != ENOTEMPTY)
        return 389;
    if (rmdir("/tmp/cgroup/system.slice/test.service") != -1)
        return 390;
    /* Put the process back where it was so the group it is leaving can go, and
     * then take the tree down. */
    file = open("/tmp/cgroup/cgroup.procs", O_WRONLY);
    if (file < 0)
        return 391;
    if (write(file, entry, length) != (ssize_t)length || close(file) != 0)
        return 392;
    if (rmdir("/tmp/cgroup/system.slice/test.service") != 0 ||
        rmdir("/tmp/cgroup/system.slice") != 0)
        return 393;
    /* The process is in the root again -- putting it there is what let the
     * groups go -- and the tree it left is gone from under the same mount. */
    used = read_text("/tmp/cgroup/cgroup.procs", root_text, sizeof(root_text));
    if (used < 0 || !lists_number(root_text, number))
        return 394;
    if (access("/tmp/cgroup/system.slice", F_OK) != -1 || errno != ENOENT)
        return 395;
    /* The mount stays. */
    const char passed[] =
        "libc: a cgroup2 mount reports its type and holds the processes in it";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* A mount asked for by descriptor rather than by name, which is how a program
 * mounts on a path it will not have followed. */
static int check_mount_by_descriptor(void) {
    if (mkdir("/tmp/place", 0777) != 0 && errno != EEXIST)
        return 396;
    int file = open("/tmp/place", O_PATH | O_NOFOLLOW);
    if (file < 0)
        return 397;
    char target[64];
    if (snprintf(target, sizeof(target), "/proc/self/fd/%d", file) <= 0)
        return 398;
    /* A cgroup2 rather than a tmpfs, and for a reason: /tmp is a tmpfs, so a
     * tmpfs put here would be the same answer as no mount at all and this would
     * pass whether the mount landed or not. */
    if (mount("cgroup2", target, "cgroup2", 0, NULL) != 0)
        return 399;
    struct statfs space;
    if (fstatfs(file, &space) != 0 || space.f_type != CHECK_TMPFS_MAGIC ||
        close(file) != 0)
        return 400;
    /* Read through the name the program gave rather than through the one it
     * mounted at: what the mount is of is a directory of a filesystem, and the
     * path it is reached by afterwards is the ordinary one. */
    if (statfs("/tmp/place", &space) != 0)
        return 401;
    if (space.f_type != CHECK_CGROUP2_MAGIC)
        return 402;
    const char passed[] = "libc: a mount asked for by descriptor lands where "
                          "the descriptor points";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

static void *mount_for_poll(void *path) {
    usleep(20000);
    return mount("tmpfs", path, "tmpfs", 0, NULL) == 0 ? NULL : path;
}

static int check_mount_notifications(void) {
    char path[] = "/tmp/mount-watch";
    if (mkdir(path, 0700) != 0)
        return 1;
    int table = open("/proc/self/mountinfo", O_RDONLY);
    int alias = dup(table);
    int mounts = open("/proc/mounts", O_RDONLY);
    int set = epoll_create1(0);
    struct pollfd changed = {.fd = table, .events = POLLPRI};
    struct pollfd nested = {.fd = set, .events = POLLIN};
    struct epoll_event event = {.events = EPOLLPRI | EPOLLET};
    if (table < 0 || alias < 0 || mounts < 0 || set < 0 ||
        epoll_ctl(set, EPOLL_CTL_ADD, mounts, &event) != 0 ||
        poll(&changed, 1, 0) != 0 || poll(&nested, 1, 0) != 0)
        return 1;
    pthread_t worker;
    if (pthread_create(&worker, NULL, mount_for_poll, path) != 0)
        return 1;
    int ready = poll(&changed, 1, 2000);
    void *result;
    if (pthread_join(worker, &result) != 0 || result != NULL || ready != 1 ||
        changed.revents != (POLLERR | POLLPRI))
        return 1;
    changed.fd = alias;
    if (poll(&changed, 1, 0) != 0 || poll(&nested, 1, 0) != 1 ||
        epoll_wait(set, &event, 1, 0) != 1 ||
        event.events != (EPOLLERR | EPOLLPRI) || umount(path) != 0 ||
        epoll_wait(set, &event, 1, 0) != 1 ||
        event.events != (EPOLLERR | EPOLLPRI) || poll(&nested, 1, 0) != 0 ||
        poll(&changed, 1, 0) != 1 || changed.revents != (POLLERR | POLLPRI) ||
        poll(&changed, 1, 0) != 0)
        return 1;
    if (close(set) != 0 || close(mounts) != 0 || close(alias) != 0 ||
        close(table) != 0 || rmdir(path) != 0)
        return 1;
    const char passed[] = "libc: mount table readiness notifications passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

static int check_mount_context(void) {
    for (unsigned int index = 0; index < 96; ++index) {
        char name[64];
        snprintf(name, sizeof(name), "/tmp/tmpfs-many-%u", index);
        int file = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (file < 0 || write(file, "x", 1) != 1 || close(file))
            return 1110;
    }
    for (unsigned int index = 0; index < 96; ++index) {
        char name[64];
        snprintf(name, sizeof(name), "/tmp/tmpfs-many-%u", index);
        if (unlink(name))
            return 1111;
    }
    int context = fsopen("tmpfs", FSOPEN_CLOEXEC);
    if (context < 0 ||
        fsconfig(context, FSCONFIG_SET_STRING, "mode", "0700", 0) ||
        fsconfig(context, FSCONFIG_SET_STRING, "uid", "1000", 0) ||
        fsconfig(context, FSCONFIG_SET_STRING, "gid", "1001", 0) ||
        fsconfig(context, FSCONFIG_CMD_CREATE, NULL, NULL, 0))
        return 1101;
    errno = 0;
    if (fsmount(context, FSMOUNT_CLOEXEC, MOUNT_ATTR_NOSYMFOLLOW) != -1 ||
        errno != EINVAL)
        return 1102;
    int tree =
        fsmount(context, FSMOUNT_CLOEXEC,
                MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC);
    if (tree < 0)
        return 1103;
    char descriptor[64], path[256];
    snprintf(descriptor, sizeof(descriptor), "/proc/self/fd/%d", tree);
    ssize_t length = readlink(descriptor, path, sizeof(path) - 1);
    if (length < 0)
        return 1104;
    path[length] = 0;
    struct stat root;
    if (fstat(tree, &root) != 0 || (root.st_mode & 07777) != 0700 ||
        root.st_uid != 1000 || root.st_gid != 1001)
        return 1112;
    if (fsconfig(context, FSCONFIG_SET_FLAG, "ro", NULL, 0) ||
        fsconfig(context, FSCONFIG_CMD_RECONFIGURE, NULL, NULL, 0))
        return 1105;
    FILE *mounts = setmntent("/proc/self/mounts", "r");
    if (mounts == NULL)
        return 1106;
    bool found = false;
    struct mntent *entry;
    while ((entry = getmntent(mounts)) != NULL) {
        if (strcmp(entry->mnt_dir, path) == 0 && hasmntopt(entry, "ro") &&
            hasmntopt(entry, "nosuid") && hasmntopt(entry, "nodev") &&
            hasmntopt(entry, "noexec"))
            found = true;
    }
    endmntent(mounts);
    if (!found)
        return 1106;
    if (close(tree) || close(context) || umount2(path, MNT_DETACH) ||
        rmdir(path))
        return 1107;
    return 0;
}

/* Entropy without opening a device node, used for machine IDs and hash seeds.
 */
static int check_random(void) {
    unsigned char small[32], other[32], large[1000];
    memset(small, 0, sizeof(small));
    memset(other, 0, sizeof(other));
    memset(large, 0, sizeof(large));
    if (getrandom(small, sizeof(small), 0) != (ssize_t)sizeof(small) ||
        getrandom(other, sizeof(other), 0) != (ssize_t)sizeof(other) ||
        memcmp(small, other, sizeof(small)) == 0)
        return 99;
    /* A request for nothing is answered with nothing. */
    if (getrandom(small, 0, 0) != 0)
        return 99;
    if (getrandom(large, sizeof(large), 0) != (ssize_t)sizeof(large))
        return 100;
    size_t zeroes = 0;
    for (size_t index = 0; index < sizeof(large); ++index)
        zeroes += large[index] == 0;
    if (zeroes == sizeof(large))
        return 100;
    /* An unknown flag is refused rather than ignored; the three this kernel
     * can always honour are accepted. */
    errno = 0;
    if (getrandom(small, sizeof(small), 0x8000u) != -1 || errno != EINVAL)
        return 101;
    if (getrandom(small, sizeof(small),
                  GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE) !=
        (ssize_t)sizeof(small))
        return 101;
    /* The device nodes that serve the same bytes. */
    int descriptor = open("/dev/urandom", O_RDONLY);
    memset(other, 0, sizeof(other));
    if (descriptor < 0 ||
        read(descriptor, other, sizeof(other)) != (ssize_t)sizeof(other) ||
        memcmp(small, other, sizeof(small)) == 0 || close(descriptor) != 0)
        return 102;
    /* /dev/random is the same source here: this kernel has no separate
     * blocking pool, so it answers instead of stalling whoever read it. */
    descriptor = open("/dev/random", O_RDONLY);
    if (descriptor < 0 ||
        read(descriptor, other, sizeof(other)) != (ssize_t)sizeof(other) ||
        close(descriptor) != 0)
        return 103;
    const char passed[] =
        "libc: getrandom and /dev/urandom fill, chunk and refuse bad flags "
        "passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* Setting a file's length, by descriptor and by name. */
static int check_file_times(void) {
    const char *path = "/tmp/libc-times";
    int file = open(path, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (file < 0)
        return 230;
    struct stat info;
    const struct utimbuf seconds = {.actime = 1234567890,
                                    .modtime = 1234567891};
    if (utime(path, &seconds) != 0 || stat(path, &info) != 0 ||
        info.st_mtim.tv_sec != seconds.modtime)
        return 231;
    struct timeval times[2] = {{1234567892, 123456}, {1234567893, 654321}};
    if (utimes(path, times) != 0 || stat(path, &info) != 0 ||
        info.st_mtim.tv_sec != times[1].tv_sec)
        return 232;
    times[0].tv_usec = 1000000;
    if (utimes(path, times) != -1 || errno != EINVAL)
        return 233;
    times[0].tv_usec = -1;
    if (utimes(path, times) != -1 || errno != EINVAL)
        return 233;
    if (utime(path, NULL) != 0 || utimes(path, NULL) != 0 ||
        stat(path, &info) != 0 || info.st_mtim.tv_sec < 1234567893 ||
        utime("/tmp/libc-times-missing", NULL) != -1 || errno != ENOENT ||
        close(file) != 0 || unlink(path) != 0)
        return 234;
    return 0;
}

static int check_truncate(void) {
    const char path[] = "/tmp/libc-truncate";
    unsigned char written[100], read_back[8];
    for (size_t index = 0; index < sizeof(written); ++index)
        written[index] = (unsigned char)(index + 1);
    (void)unlink(path);
    int descriptor = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (descriptor < 0 ||
        write(descriptor, written, sizeof(written)) != (ssize_t)sizeof(written))
        return 104;
    struct stat info;
    if (fstat(descriptor, &info) != 0 || info.st_size != 100)
        return 104;
    /* Shorter, and what is left is the beginning of what was there. */
    if (ftruncate(descriptor, 40) != 0)
        return 105;
    if (fstat(descriptor, &info) != 0 || info.st_size != 40)
        return 106;
    if (lseek(descriptor, 0, SEEK_SET) != 0)
        return 107;
    if (read(descriptor, read_back, sizeof(read_back)) !=
            (ssize_t)sizeof(read_back) ||
        memcmp(read_back, written, sizeof(read_back)) != 0)
        return 108;
    /* Longer: the byte before the new end reads back as a zero nobody wrote. */
    if (ftruncate(descriptor, 5000) != 0)
        return 109;
    if (fstat(descriptor, &info) != 0 || info.st_size != 5000)
        return 110;
    memset(read_back, 0xff, sizeof(read_back));
    if (lseek(descriptor, 4999, SEEK_SET) != 4999)
        return 111;
    if (read(descriptor, read_back, 1) != 1 || read_back[0] != 0)
        return 112;
    if (close(descriptor) != 0)
        return 113;
    /* The name, on the file the descriptor just made. */
    if (truncate(path, 10) != 0)
        return 114;
    if (stat(path, &info) != 0 || info.st_size != 10)
        return 115;
    /* A directory is not something whose length may be chosen, and the caller
     * is told so rather than told the request is unknown. */
    errno = 0;
    if (truncate("/tmp", 0) != -1 || errno != EISDIR)
        return 116;
    if (chmod(path, 0444) != 0)
        return 117;
    int directory = open("/tmp", O_RDONLY | O_DIRECTORY);
    const char link[] = "/tmp/libc-access-link";
    if (directory < 0 || symlink("libc-access-missing", link) != 0 ||
        faccessat(directory, "libc-access-link", F_OK, AT_SYMLINK_NOFOLLOW) !=
            0 ||
        faccessat(directory, "libc-access-link", F_OK, 0) != -1 ||
        errno != ENOENT || unlink(link) != 0)
        return 117;
    pid_t child = fork();
    if (child == 0) {
        if (setresuid(1000, 0, 0) != 0 || access(path, W_OK) != -1 ||
            errno != EACCES ||
            faccessat(directory, "libc-truncate", W_OK, AT_EACCESS) != 0 ||
            euidaccess(path, W_OK) != 0 || faccessat(-1, path, R_OK, 0) != 0 ||
            faccessat(AT_FDCWD, path, R_OK | X_OK, AT_EACCESS) != -1 ||
            errno != EACCES || setuid(1000) != 0)
            _exit(1);
        int readable = open(path, O_RDONLY);
        if (readable < 0 || faccessat(readable, "", R_OK, AT_EMPTY_PATH) != 0 ||
            faccessat(readable, "", W_OK, AT_EMPTY_PATH) != -1 ||
            errno != EACCES || euidaccess(path, W_OK) != -1 ||
            errno != EACCES ||
            syscall(SYS_faccessat2, (long)readable, "", (long)W_OK,
                    (long)AT_EMPTY_PATH) != -1 ||
            errno != EACCES || close(readable) != 0)
            _exit(2);
        if (open(path, O_RDONLY | O_TRUNC) != -1 || errno != EACCES)
            _exit(3);
        _exit(0);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        stat(path, &info) != 0 || info.st_size != 10)
        return 117;
    if (close(directory) != 0 || unlink(path) != 0)
        return 117;
    const char passed[] = "libc: truncate and ftruncate set the length passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

static int async_signal(int descriptor, int timeout) {
    struct pollfd watched = {.fd = descriptor, .events = POLLIN};
    int ready = poll(&watched, 1, timeout);
    if (ready <= 0)
        return ready;
    struct signalfd_siginfo info;
    return read(descriptor, &info, sizeof(info)) == sizeof(info)
               ? (int)info.ssi_signo
               : -1;
}

static int check_async_io(void) {
    sigset_t signals, saved;
    sigemptyset(&signals);
    sigaddset(&signals, SIGIO);
    if (sigprocmask(SIG_BLOCK, &signals, &saved) != 0)
        return 941;
    int notifications = signalfd(-1, &signals, SFD_NONBLOCK | SFD_CLOEXEC);
    int pair[2], enabled = 1;
    if (notifications < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 942;
    int alias = dup(pair[0]);
    if (alias < 0 || fcntl(pair[0], F_GETOWN) != 0 ||
        fcntl(pair[0], F_SETOWN, INT32_MAX) != -1 || errno != ESRCH ||
        fcntl(pair[0], F_SETOWN, -getpgrp()) != 0 ||
        fcntl(alias, F_GETOWN) != -getpgrp() ||
        fcntl(alias, F_SETOWN, getpid()) != 0 ||
        ioctl(pair[0], FIOASYNC, &enabled) != 0 ||
        (fcntl(alias, F_GETFL) & O_ASYNC) == 0)
        return 943;
    if (async_signal(notifications, 20) != 0)
        return 944;
    char byte;
    for (unsigned int turn = 0; turn < 2; ++turn)
        if (write(pair[1], "a", 1) != 1 ||
            async_signal(notifications, 2000) != SIGIO ||
            read(alias, &byte, 1) != 1 || byte != 'a')
            return 945;
    enabled = 0;
    if (ioctl(alias, FIOASYNC, &enabled) != 0 ||
        (fcntl(pair[0], F_GETFL) & O_ASYNC) != 0 ||
        write(pair[1], "b", 1) != 1 || async_signal(notifications, 20) != 0 ||
        read(alias, &byte, 1) != 1 || byte != 'b' ||
        fcntl(alias, F_SETFL, fcntl(alias, F_GETFL) | O_ASYNC) != 0)
        return 946;
    pid_t parent = getpid(), child = fork();
    if (child == 0) {
        if (fcntl(alias, F_GETOWN) != parent ||
            (fcntl(alias, F_GETFL) & O_ASYNC) == 0 || close(pair[0]) != 0 ||
            close(alias) != 0 || write(pair[1], "c", 1) != 1)
            _exit(1);
        _exit(0);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        async_signal(notifications, 2000) != SIGIO ||
        read(alias, &byte, 1) != 1 || byte != 'c' || close(pair[0]) != 0 ||
        close(alias) != 0 || close(pair[1]) != 0 || close(notifications) != 0)
        return 947;
    if (sigprocmask(SIG_SETMASK, &saved, NULL) != 0)
        return 948;
    puts("libc: async socket ownership, SIGIO, dup and fork passed");
    return 0;
}

static int check_sendfile(void) {
#define SENDFILE_CHECK(x)                                                      \
    do {                                                                       \
        if (!(x)) {                                                            \
            printf("libc: sendfile line=%d errno=%d\n", __LINE__, errno);      \
            return 949;                                                        \
        }                                                                      \
    } while (0)
    static unsigned char data[131109], received[8191];
    for (size_t i = 0; i < sizeof(data); ++i)
        data[i] = (unsigned char)(i * 31U + i / 251U);
    for (int kind = 0; kind < 2; ++kind) {
        int source = kind == 0 ? memfd_create("sendfile", 0)
                               : open("/tmp/sendfile-source",
                                      O_CREAT | O_TRUNC | O_RDWR, 0600);
        int pair[2];
        SENDFILE_CHECK(source >= 0 &&
                       write(source, data, sizeof(data)) == sizeof(data));
        SENDFILE_CHECK(kind == 0
                           ? pipe2(pair, O_NONBLOCK) == 0
                           : socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0,
                                        pair) == 0);
        SENDFILE_CHECK(lseek(source, 17, SEEK_SET) == 17);
        int pending = -1;
        SENDFILE_CHECK(ioctl(source, FIONREAD, &pending) == 0 &&
                       pending == sizeof(data) - 17);
        int alias = dup(source);
        off_t offset = 3;
        ssize_t n = sendfile(pair[1], source, &offset, sizeof(data));
        SENDFILE_CHECK(alias >= 0 && n == 65536 && offset == 3 + n &&
                       lseek(alias, 0, SEEK_CUR) == 17);
        SENDFILE_CHECK(sendfile(pair[1], source, &offset, 1) == -1 &&
                       errno == EAGAIN && offset == 65539);
        size_t taken = 0;
        while (taken < sizeof(data) - 3) {
            n = read(pair[0], received, sizeof(received));
            SENDFILE_CHECK(n > 0 &&
                           memcmp(received, data + 3 + taken, (size_t)n) == 0);
            taken += (size_t)n;
            off_t previous = offset;
            n = sendfile(pair[1], source, &offset, sizeof(data));
            SENDFILE_CHECK(n >= 0 && offset == previous + n);
        }
        SENDFILE_CHECK(offset == sizeof(data) &&
                       sendfile(pair[1], source, &offset, 99) == 0);
        SENDFILE_CHECK(lseek(source, 0, SEEK_CUR) == 17 &&
                       sendfile(pair[1], alias, NULL, 11) == 11 &&
                       lseek(source, 0, SEEK_CUR) == 28 &&
                       read(pair[0], received, 11) == 11 &&
                       memcmp(received, data + 17, 11) == 0);
        off64_t wide = 4093;
        SENDFILE_CHECK(sendfile64(pair[1], source, &wide, 127) == 127 &&
                       wide == 4220 && read(pair[0], received, 127) == 127 &&
                       memcmp(received, data + 4093, 127) == 0);
#ifdef SYS_sendfile
        offset = 8193;
        SENDFILE_CHECK(syscall(SYS_sendfile, pair[1], source, &offset, 31) ==
                           31 &&
                       offset == 8224 && read(pair[0], received, 31) == 31 &&
                       memcmp(received, data + 8193, 31) == 0);
#endif
        offset = -1;
        SENDFILE_CHECK(sendfile(pair[1], source, &offset, 1) == -1 &&
                       errno == EINVAL && offset == -1);
        SENDFILE_CHECK(sendfile(pair[1], -1, NULL, 1) == -1 && errno == EBADF);
        SENDFILE_CHECK(sendfile(pair[1], pair[0], NULL, 1) == -1 &&
                       errno == EINVAL);
        SENDFILE_CHECK(fcntl(pair[1], F_SETFL, O_APPEND | O_NONBLOCK) == 0 &&
                       sendfile(pair[1], source, NULL, 1) == -1 &&
                       errno == EINVAL &&
                       fcntl(pair[1], F_SETFL, O_NONBLOCK) == 0);
        SENDFILE_CHECK(close(pair[0]) == 0);
        void (*previous)(int) = signal(SIGPIPE, SIG_IGN);
        SENDFILE_CHECK(previous != SIG_ERR &&
                       sendfile(pair[1], source, NULL, 1) == -1 &&
                       errno == EPIPE && lseek(source, 0, SEEK_CUR) == 28 &&
                       signal(SIGPIPE, previous) != SIG_ERR);
        SENDFILE_CHECK(close(pair[1]) == 0 && close(alias) == 0 &&
                       close(source) == 0);
    }
    SENDFILE_CHECK(unlink("/tmp/sendfile-source") == 0);
    puts("libc: sendfile offsets, short writes, backpressure and stream "
         "integrity passed");
#undef SENDFILE_CHECK
    return 0;
}

/* A socketpair, which is how two ends that are each other's peer are made. */
static int check_socketpair(void) {
    int sent = check_sendfile();
    if (sent != 0)
        return sent;
    int asynchronous = check_async_io();
    if (asynchronous != 0)
        return asynchronous;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 118;
    struct stat info;
    if (fstat(pair[0], &info) != 0 || !S_ISSOCK(info.st_mode) ||
        fstat(pair[1], &info) != 0 || !S_ISSOCK(info.st_mode))
        return 119;
    int alias = dup(pair[0]);
    uint64_t first_cookie, second_cookie, alias_cookie;
    socklen_t cookie_size = sizeof(first_cookie) - 1;
    if (getsockopt(pair[0], SOL_SOCKET, SO_COOKIE, &first_cookie,
                   &cookie_size) != -1 ||
        errno != EINVAL)
        return 119;
    cookie_size = sizeof(first_cookie);
    if (getsockopt(pair[0], SOL_SOCKET, SO_COOKIE, &first_cookie,
                   &cookie_size) != 0 ||
        cookie_size != sizeof(first_cookie) || first_cookie == 0 ||
        getsockopt(pair[1], SOL_SOCKET, SO_COOKIE, &second_cookie,
                   &cookie_size) != 0 ||
        second_cookie == 0 || first_cookie == second_cookie || alias < 0 ||
        getsockopt(alias, SOL_SOCKET, SO_COOKIE, &alias_cookie, &cookie_size) !=
            0 ||
        alias_cookie != first_cookie)
        return 119;
    int nonblocking = 1;
    char byte;
    if (alias < 0 || ioctl(pair[0], FIONBIO, &nonblocking) != 0 ||
        (fcntl(alias, F_GETFL) & O_NONBLOCK) == 0 ||
        read(alias, &byte, 1) != -1 || errno != EAGAIN)
        return 119;
    nonblocking = 0;
    if (ioctl(alias, FIONBIO, &nonblocking) != 0 ||
        (fcntl(pair[0], F_GETFL) & O_NONBLOCK) != 0 || close(alias) != 0 ||
        ioctl(pair[0], FIONBIO, NULL) != -1 || errno != EFAULT)
        return 119;
    /* Both ends are readable and writable, unlike a pipe end. */
    const char first[] = "written by the first end";
    const char second[] = "written by the second end";
    if (write(pair[0], first, sizeof(first)) != (ssize_t)sizeof(first))
        return 120;
    if (write(pair[1], second, sizeof(second)) != (ssize_t)sizeof(second))
        return 121;
    char buffer[64];
    memset(buffer, 0, sizeof(buffer));
    if (read(pair[1], buffer, sizeof(buffer)) != (ssize_t)sizeof(first) ||
        memcmp(buffer, first, sizeof(first)) != 0)
        return 122;
    memset(buffer, 0, sizeof(buffer));
    if (read(pair[0], buffer, sizeof(buffer)) != (ssize_t)sizeof(second) ||
        memcmp(buffer, second, sizeof(second)) != 0)
        return 123;
    /* Closing one end leaves the other reading an end of file, not a
     * permission to keep writing into a socket nobody holds. */
    if (close(pair[0]) != 0)
        return 124;
    if (read(pair[1], buffer, sizeof(buffer)) != 0)
        return 125;
    if (close(pair[1]) != 0)
        return 126;
    /* Internet sockets exist, but socketpair is a local Unix operation. */
    errno = 0;
    if (socketpair(AF_INET, SOCK_STREAM, 0, pair) != -1 || errno != EOPNOTSUPP)
        return 127;
    errno = 0;
    if (socketpair(0x7fff, SOCK_STREAM, 0, pair) != -1 || errno != EAFNOSUPPORT)
        return 127;
    /* The types this system has are the three below and the one
     * check_datagram_sockets covers, so the type refused here is one it does
     * not have: a reliably delivered message, which is a promise about delivery
     * this system makes to nobody. */
    errno = 0;
    if (socketpair(AF_UNIX, SOCK_RDM, 0, pair) != -1 || errno != EOPNOTSUPP)
        return 128;
    /* A sequential-packet pair is a conversation whose messages keep their
     * edges, so both halves are checked here: that the pair is made at all, and
     * that a message comes back whole -- one send, one receive, and not a byte
     * more or less. */
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) != 0)
        return 149;
    int kind = 0;
    socklen_t kind_length = sizeof(kind);
    if (getsockopt(pair[0], SOL_SOCKET, SO_TYPE, &kind, &kind_length) != 0 ||
        kind != SOCK_SEQPACKET)
        return 150;
    if (send(pair[0], second, sizeof(second), 0) != (ssize_t)sizeof(second) ||
        send(pair[0], first, sizeof(first), 0) != (ssize_t)sizeof(first))
        return 151;
    memset(buffer, 0, sizeof(buffer));
    if (recv(pair[1], buffer, sizeof(buffer), 0) != (ssize_t)sizeof(second) ||
        memcmp(buffer, second, sizeof(second)) != 0 ||
        recv(pair[1], buffer, sizeof(buffer), 0) != (ssize_t)sizeof(first) ||
        memcmp(buffer, first, sizeof(first)) != 0)
        return 152;
    if (close(pair[0]) != 0 || close(pair[1]) != 0)
        return 153;
    errno = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM, IPPROTO_TCP, pair) != -1 ||
        errno != EPROTONOSUPPORT)
        return 129;
    errno = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM | 0x4000, 0, pair) != -1 ||
        errno != EINVAL)
        return 130;
    /* The flags that come in the type argument are carried through the same way
     * pipe's are, so a check that they were is a check that they were not
     * quietly dropped on the way. */
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0,
                   pair) != 0)
        return 131;
    if (fcntl(pair[0], F_GETFD) != FD_CLOEXEC ||
        (fcntl(pair[0], F_GETFL) & O_NONBLOCK) == 0 ||
        fcntl(pair[1], F_GETFD) != FD_CLOEXEC ||
        (fcntl(pair[1], F_GETFL) & O_NONBLOCK) == 0)
        return 132;
    if (read(pair[0], buffer, 1) != -1 || errno != EAGAIN ||
        close(pair[0]) != 0 || close(pair[1]) != 0)
        return 133;
    /* What the socket says about itself, which is the half of a socket that is
     * not its bytes. */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 134;
    int number = -1;
    socklen_t size = sizeof(number);
    if (getsockopt(pair[0], SOL_SOCKET, SO_TYPE, &number, &size) != 0 ||
        number != SOCK_STREAM || size != sizeof(number))
        return 135;
    size = sizeof(number);
    if (getsockopt(pair[0], SOL_SOCKET, SO_DOMAIN, &number, &size) != 0 ||
        number != AF_UNIX)
        return 136;
    size = sizeof(number);
    if (getsockopt(pair[0], SOL_SOCKET, SO_PROTOCOL, &number, &size) != 0 ||
        number != 0)
        return 137;
    /* Both ends report the same peer, which is this process: this is the
     * question a daemon asks before it trusts a caller, so an answer that named
     * the wrong process would be worse than no answer. */
    struct ucred peer;
    size = sizeof(peer);
    if (getsockopt(pair[0], SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 ||
        size != sizeof(peer) || peer.pid != (int)getpid())
        return 138;
    size = sizeof(peer);
    if (getsockopt(pair[1], SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 ||
        peer.pid != (int)getpid())
        return 139;
    int enabled = 1;
    if (setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &enabled,
                   sizeof(enabled)) != 0 ||
        setsockopt(pair[0], SOL_SOCKET, SO_KEEPALIVE, &enabled,
                   sizeof(enabled)) != 0)
        return 140;
    size = sizeof(number);
    if (getsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &number, &size) != 0 ||
        number == 0)
        return 141;
    size = sizeof(number);
    enabled = 0;
    if (setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &enabled,
                   sizeof(enabled)) != 0)
        return 142;
    if (getsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &number, &size) != 0 ||
        number != 0)
        return 143;
    /* The other end's options are its own: a socketpair is two sockets, and an
     * option set on one that appeared on the other would mean they were one. */
    size = sizeof(number);
    if (getsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &number, &size) != 0 ||
        number != 0)
        return 144;
    /* An option nobody has is refused rather than answered with a zero, and a
     * level that is not the socket's is refused the same way. */
    size = sizeof(number);
    errno = 0;
    if (getsockopt(pair[0], SOL_SOCKET, 0x7ff, &number, &size) != -1 ||
        errno != ENOPROTOOPT)
        return 145;
    errno = 0;
    if (getsockopt(pair[0], 0x7ff, SO_TYPE, &number, &size) != -1 ||
        errno != ENOPROTOOPT)
        return 146;
    if (close(pair[0]) != 0 || close(pair[1]) != 0)
        return 147;
    /* A descriptor that is not a socket is told it is a bad descriptor rather
     * than that sockets are unsupported: the mistake is which descriptor was
     * passed. */
    int file = open("/dev/null", O_RDONLY);
    errno = 0;
    if (file < 0 ||
        getsockopt(file, SOL_SOCKET, SO_TYPE, &number, &size) != -1 ||
        errno != EBADF || close(file) != 0)
        return 148;
    const char passed[] =
        "libc: socketpair connects two ends that both read and write passed";
    return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
}

/* One control buffer, and the room a cmsg needs inside it. */
union message_control {
    struct cmsghdr header;
    unsigned char space[CMSG_SPACE(2 * sizeof(int))];
};

/* The same thing for a message that carries credentials, which is a cmsg of its
 * own size rather than the same size: the room a receiver gives is the room it
 * is told it has, and one that is too small is told the message came with more
 * than it could take. */
union credential_control {
    struct cmsghdr header;
    unsigned char
        space[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int))];
};

static struct cmsghdr *message_rights(union message_control *control,
                                      const int *descriptors, size_t count) {
    memset(control, 0, sizeof(*control));
    struct cmsghdr *cmsg = (struct cmsghdr *)control->space;
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(count * sizeof(int));
    memcpy(CMSG_DATA(cmsg), descriptors, count * sizeof(int));
    return cmsg;
}

static int check_discarded_rights(bool read_payload) {
    int pair[2], carried[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0 ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, carried) != 0)
        return 1112;
    char byte = 'x';
    struct iovec vector = {.iov_base = &byte, .iov_len = 1};
    union message_control control;
    message_rights(&control, carried, 1);
    struct msghdr message = {.msg_iov = &vector,
                             .msg_iovlen = 1,
                             .msg_control = control.space,
                             .msg_controllen = CMSG_SPACE(sizeof(int))};
    if (sendmsg(pair[0], &message, 0) != 1 || close(carried[0]) != 0 ||
        close(carried[1]) != 0)
        return 1113;

    /* Discarding the queued descriptor closes the last end of another
     * socket, whose queue must also be collected. */
    byte = 0;
    if (read_payload && (read(pair[1], &byte, 1) != 1 || byte != 'x'))
        return 1114;
    if (close(pair[0]) != 0 || close(pair[1]) != 0)
        return 1115;
    return 0;
}

/* SCM_RIGHTS shares the sender's open file description. Stream payloads may
 * arrive in parts, but the descriptors accompany the first received bytes. */
static int check_message_vectors(int pair[2], char *data) {
    enum { capacity = 65536, room = 4101, prefix = capacity - room };
    char *received = data + capacity;
    for (size_t index = 0; index < capacity; ++index)
        data[index] = (char)(index * 37 + index / 256);
    struct iovec segments[] = {{NULL, 0},
                               {data, 37},
                               {NULL, 0},
                               {data + 37, capacity - 37},
                               {data, 1}};
    struct msghdr sending = {.msg_iov = segments, .msg_iovlen = 5};
    struct iovec targets[] = {
        {received, 13}, {NULL, 0}, {received + 13, capacity - 13}};
    struct msghdr receiving = {.msg_iov = targets, .msg_iovlen = 3};
    if (sendmsg(pair[0], &sending, MSG_DONTWAIT) != capacity ||
        sendmsg(pair[0], &sending, MSG_DONTWAIT) != -1 || errno != EAGAIN ||
        recvmsg(pair[1], &receiving, MSG_DONTWAIT) != capacity ||
        memcmp(received, data, capacity) != 0)
        return 1128;
    memset(received, 0, capacity);
    if (send(pair[0], data, prefix, 0) != prefix ||
        sendmsg(pair[0], &sending, MSG_DONTWAIT) != room ||
        recvmsg(pair[1], &receiving, MSG_DONTWAIT) != capacity ||
        memcmp(received, data, prefix) != 0 ||
        memcmp(received + prefix, data, room) != 0 ||
        send(pair[0], "short", 5, 0) != 5 ||
        recvmsg(pair[1], &receiving, MSG_DONTWAIT) != 5 ||
        memcmp(received, "short", 5) != 0 || received[5] != data[5])
        return 1129;
    return 0;
}

static int check_messages(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 200;
    /* Wayland batches buffer descriptors in a single stream message. */
    enum { wayland_fds = 28 };
    int sent_fds[wayland_fds];
    for (size_t index = 0; index < wayland_fds; ++index)
        sent_fds[index] = pair[0];
    union {
        struct cmsghdr header;
        unsigned char bytes[CMSG_SPACE(sizeof(sent_fds))];
    } batch_control = {0};
    char batch_byte = 'b';
    struct iovec batch_iov = {.iov_base = &batch_byte, .iov_len = 1};
    struct msghdr batch = {.msg_iov = &batch_iov,
                           .msg_iovlen = 1,
                           .msg_control = batch_control.bytes,
                           .msg_controllen = sizeof(batch_control.bytes)};
    struct msghdr plain = batch;
    plain.msg_flags = MSG_CTRUNC;
    plain.msg_namelen = sizeof(struct sockaddr_un);
    if (recv(pair[1], &batch_byte, 1, MSG_DONTWAIT) != -1 || errno != EAGAIN ||
        (fcntl(pair[1], F_GETFL) & O_NONBLOCK) != 0 ||
        send(pair[0], "p", 1, MSG_DONTWAIT | MSG_NOSIGNAL) != 1 ||
        recv(pair[1], &batch_byte, 1, MSG_PEEK) != 1 || batch_byte != 'p' ||
        recvmsg(pair[1], &plain, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) != 1 ||
        batch_byte != 'p' || plain.msg_flags != 0 || plain.msg_namelen != 0 ||
        plain.msg_controllen != 0)
        return 1127;
    batch_byte = 'b';
    struct cmsghdr *batch_cmsg = CMSG_FIRSTHDR(&batch);
    batch_cmsg->cmsg_level = SOL_SOCKET;
    batch_cmsg->cmsg_type = SCM_RIGHTS;
    batch_cmsg->cmsg_len = CMSG_LEN(sizeof(sent_fds));
    memcpy(CMSG_DATA(batch_cmsg), sent_fds, sizeof(sent_fds));
    if (sendmsg(pair[0], &batch, 0) != 1)
        return 1124;
    batch_byte = 0;
    memset(batch_control.bytes, 0, sizeof(batch_control.bytes));
    if (recvmsg(pair[1], &batch, MSG_CMSG_CLOEXEC) != 1 || batch_byte != 'b' ||
        batch.msg_flags != 0 || batch_cmsg->cmsg_level != SOL_SOCKET ||
        batch_cmsg->cmsg_type != SCM_RIGHTS ||
        batch_cmsg->cmsg_len != CMSG_LEN(sizeof(sent_fds)))
        return 1125;
    int received_fds[wayland_fds];
    memcpy(received_fds, CMSG_DATA(batch_cmsg), sizeof(received_fds));
    for (size_t index = 0; index < wayland_fds; ++index)
        if (fcntl(received_fds[index], F_GETFD) != FD_CLOEXEC ||
            close(received_fds[index]) != 0)
            return 1126;
    char *large = malloc(128 * 1024);
    if (large == NULL)
        return 1108;
    struct iovec large_vector = {.iov_base = large, .iov_len = 128 * 1024};
    struct msghdr large_message = {.msg_iov = &large_vector, .msg_iovlen = 1};
    if (write(pair[0], "test", 4) != 4 ||
        recvmsg(pair[1], &large_message, 0) != 4 ||
        large_message.msg_flags != 0 || memcmp(large, "test", 4))
        return 1109;
    int vector_error = check_message_vectors(pair, large);
    free(large);
    if (vector_error != 0)
        return vector_error;
    int pending = -1;
    if (ioctl(pair[1], FIONREAD, &pending) != 0 || pending != 0 ||
        ioctl(pair[1], FIONREAD, NULL) != -1 || errno != EFAULT ||
        ioctl(-1, FIONREAD, &pending) != -1 || errno != EBADF)
        return 926;
    int tube[2];
    if (pipe(tube) != 0)
        return 201;
    const char marker[] = "written before it was sent";
    if (write(tube[1], marker, sizeof(marker)) != (ssize_t)sizeof(marker))
        return 202;
    if (ioctl(tube[0], FIONREAD, &pending) != 0 ||
        pending != (int)sizeof(marker) ||
        ioctl(tube[1], FIONREAD, &pending) != 0 ||
        pending != (int)sizeof(marker))
        return 927;
    const char payload[] = "with a descriptor";
    union message_control control;
    struct cmsghdr *rights = message_rights(&control, &tube[0], 1);
    struct iovec out_vector = {.iov_base = (void *)payload,
                               .iov_len = sizeof(payload)};
    struct msghdr out = {.msg_iov = &out_vector,
                         .msg_iovlen = 1,
                         .msg_control = control.space,
                         .msg_controllen = CMSG_SPACE(sizeof(int))};
    if (sendmsg(pair[0], &out, 0) != (ssize_t)sizeof(payload))
        return 203;
    /* The Wayland proxy queries this repeatedly before recvmsg. The query
     * must leave both the bytes and the queued SCM_RIGHTS untouched. */
    for (unsigned int index = 0; index < 2; ++index)
        if (ioctl(pair[1], FIONREAD, &pending) != 0 ||
            pending != (int)sizeof(payload))
            return 928;
    /* The sender lets go of its own copy, and the message still holds one:
     * what was sent is not the sender's to take back. */
    if (close(tube[0]) != 0)
        return 204;
    char received[64];
    memset(received, 0, sizeof(received));
    union message_control answer;
    memset(&answer, 0, sizeof(answer));
    struct iovec in_vector = {.iov_base = received,
                              .iov_len = sizeof(received)};
    struct msghdr in = {.msg_iov = &in_vector,
                        .msg_iovlen = 1,
                        .msg_control = answer.space,
                        .msg_controllen = sizeof(answer.space)};
    if (recvmsg(pair[1], &in, 0) != (ssize_t)sizeof(payload) ||
        memcmp(received, payload, sizeof(payload)) != 0)
        return 205;
    if (ioctl(pair[1], FIONREAD, &pending) != 0 || pending != 0)
        return 929;
    struct cmsghdr *arrived = CMSG_FIRSTHDR(&in);
    if (arrived == NULL || arrived->cmsg_level != SOL_SOCKET ||
        arrived->cmsg_type != SCM_RIGHTS ||
        arrived->cmsg_len != CMSG_LEN(sizeof(int)))
        return 206;
    int passed = -1;
    memcpy(&passed, CMSG_DATA(arrived), sizeof(passed));
    /* The number is the receiver's own: a descriptor is a number in a process,
     * and one that arrived under the sender's number would be one the receiver
     * had not agreed to hold. */
    if (passed < 0 || passed == pair[0] || passed == pair[1])
        return 207;
    /* What arrived is the pipe's reading end, and the bytes written before it
     * was sent are still there to be read from it -- which is the whole of what
     * "the same open file" means. */
    memset(received, 0, sizeof(received));
    if (read(passed, received, sizeof(received)) != (ssize_t)sizeof(marker) ||
        memcmp(received, marker, sizeof(marker)) != 0)
        return 208;
    if (close(passed) != 0 || close(tube[1]) != 0)
        return 209;
    /* A message naming a descriptor the sender does not hold is refused, and
     * refused as a bad descriptor: nothing of it is sent, which is why the
     * stream after this holds only what the calls below put in it. */
    int absent = 0x7fff;
    message_rights(&control, &absent, 1);
    errno = 0;
    if (sendmsg(pair[0], &out, 0) != -1 || errno != EBADF)
        return 210;
    /* Two descriptors in one message arrive as two, in the order they were
     * sent, and the second of them is not the first. */
    int twice[2];
    if (pipe(twice) != 0)
        return 211;
    int carried[2] = {twice[1], twice[0]};
    const char both[] = "two of them";
    out_vector.iov_base = (void *)both;
    out_vector.iov_len = sizeof(both);
    message_rights(&control, carried, 2);
    out.msg_controllen = CMSG_SPACE(2 * sizeof(int));
    if (sendmsg(pair[0], &out, 0) != (ssize_t)sizeof(both) ||
        close(twice[1]) != 0 || close(twice[0]) != 0)
        return 212;
    memset(&answer, 0, sizeof(answer));
    in.msg_controllen = sizeof(answer.space);
    memset(received, 0, sizeof(received));
    if (recvmsg(pair[1], &in, 0) != (ssize_t)sizeof(both) ||
        memcmp(received, both, sizeof(both)) != 0)
        return 213;
    arrived = CMSG_FIRSTHDR(&in);
    int pair_of[2] = {-1, -1};
    if (arrived == NULL || arrived->cmsg_len != CMSG_LEN(2 * sizeof(int)))
        return 214;
    memcpy(pair_of, CMSG_DATA(arrived), sizeof(pair_of));
    if (pair_of[0] < 0 || pair_of[1] < 0 || pair_of[0] == pair_of[1])
        return 215;
    /* The first is the writing end of that pipe and the second its reading end,
     * which is what says they arrived in the order they were sent rather than
     * merely both arriving. */
    const char through[] = "round the pipe again";
    if (write(pair_of[0], through, sizeof(through)) !=
            (ssize_t)sizeof(through) ||
        read(pair_of[1], received, sizeof(through)) !=
            (ssize_t)sizeof(through) ||
        memcmp(received, through, sizeof(through)) != 0)
        return 216;
    if (close(pair_of[0]) != 0 || close(pair_of[1]) != 0)
        return 217;
    /* A message is taken whole: a receiver that is handed descriptors is handed
     * the bytes they were sent with and no more, even though the stream has
     * more in it by the time it looks. */
    int last[2];
    if (pipe(last) != 0)
        return 218;
    const char first[] = "first";
    const char second[] = "this is not part of that message";
    out_vector.iov_base = (void *)first;
    out_vector.iov_len = sizeof(first);
    message_rights(&control, &last[0], 1);
    out.msg_control = control.space;
    out.msg_controllen = CMSG_SPACE(sizeof(int));
    if (sendmsg(pair[0], &out, 0) != (ssize_t)sizeof(first) ||
        close(last[0]) != 0)
        return 219;
    if (send(pair[0], second, sizeof(second), MSG_NOSIGNAL) !=
        (ssize_t)sizeof(second))
        return 220;
    memset(&answer, 0, sizeof(answer));
    memset(received, 0, sizeof(received));
    in.msg_control = answer.space;
    in.msg_controllen = sizeof(answer.space);
    if (recvmsg(pair[1], &in, 0) != (ssize_t)sizeof(first) ||
        memcmp(received, first, sizeof(first)) != 0)
        return 221;
    arrived = CMSG_FIRSTHDR(&in);
    int last_read = -1;
    if (arrived == NULL || arrived->cmsg_len != CMSG_LEN(sizeof(int)))
        return 222;
    memcpy(&last_read, CMSG_DATA(arrived), sizeof(last_read));
    if (last_read < 0 || close(last_read) != 0 || close(last[1]) != 0)
        return 223;
    /* What came after the message is still in the stream and is read as the
     * bytes it is, which is what says the message ended where it did. */
    memset(received, 0, sizeof(received));
    if (read(pair[1], received, sizeof(received)) != (ssize_t)sizeof(second) ||
        memcmp(received, second, sizeof(second)) != 0)
        return 224;
    /* Asking whether a message is there must not be a way of taking it. */
    int watched[2];
    if (pipe(watched) != 0)
        return 225;
    message_rights(&control, &watched[0], 1);
    out_vector.iov_base = (void *)first;
    out_vector.iov_len = sizeof(first);
    if (sendmsg(pair[0], &out, 0) != (ssize_t)sizeof(first) ||
        close(watched[0]) != 0)
        return 226;
    struct pollfd ready = {.fd = pair[1], .events = POLLIN, .revents = 0};
    if (poll(&ready, 1, 0) != 1 || (ready.revents & POLLIN) == 0)
        return 227;
    memset(&answer, 0, sizeof(answer));
    memset(received, 0, sizeof(received));
    in.msg_control = answer.space;
    in.msg_controllen = sizeof(answer.space);
    if (recvmsg(pair[1], &in, 0) != (ssize_t)sizeof(first) ||
        memcmp(received, first, sizeof(first)) != 0)
        return 228;
    arrived = CMSG_FIRSTHDR(&in);
    int watched_read = -1;
    if (arrived == NULL || arrived->cmsg_len != CMSG_LEN(sizeof(int)))
        return 229;
    memcpy(&watched_read, CMSG_DATA(arrived), sizeof(watched_read));
    if (watched_read < 0 || close(watched_read) != 0 || close(watched[1]) != 0)
        return 230;
    /* A short stream receive must deliver the fd immediately and leave the
     * remaining bytes readable without delivering that fd a second time. */
    int partial[2];
    if (pipe(partial) != 0)
        return 920;
    message_rights(&control, &partial[0], 1);
    out_vector.iov_base = (void *)payload;
    out_vector.iov_len = sizeof(payload);
    if (sendmsg(pair[0], &out, 0) != (ssize_t)sizeof(payload) ||
        close(partial[0]) != 0)
        return 921;
    memset(&answer, 0, sizeof(answer));
    in.msg_controllen = sizeof(answer.space);
    in_vector.iov_len = 0;
    if (recvmsg(pair[1], &in, 0) != 0 || in.msg_controllen != 0 ||
        in.msg_flags != 0)
        return 926;
    in.msg_controllen = sizeof(answer.space);
    in_vector.iov_len = 3;
    if (recvmsg(pair[1], &in, MSG_CMSG_CLOEXEC) != 3 ||
        memcmp(received, payload, 3) != 0 ||
        (in.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) != 0)
        return 922;
    arrived = CMSG_FIRSTHDR(&in);
    if (arrived == NULL || arrived->cmsg_level != SOL_SOCKET ||
        arrived->cmsg_type != SCM_RIGHTS ||
        arrived->cmsg_len != CMSG_LEN(sizeof(int)))
        return 923;
    int partial_read = -1;
    memcpy(&partial_read, CMSG_DATA(arrived), sizeof(partial_read));
    if (partial_read < 0 || (fcntl(partial_read, F_GETFD) & FD_CLOEXEC) == 0 ||
        write(partial[1], marker, sizeof(marker)) != (ssize_t)sizeof(marker) ||
        read(partial_read, received, sizeof(received)) !=
            (ssize_t)sizeof(marker) ||
        memcmp(received, marker, sizeof(marker)) != 0)
        return 924;
    in_vector.iov_len = sizeof(received);
    in.msg_controllen = sizeof(answer.space);
    if (recvmsg(pair[1], &in, 0) != (ssize_t)(sizeof(payload) - 3) ||
        memcmp(received, payload + 3, sizeof(payload) - 3) != 0 ||
        in.msg_controllen != 0 || in.msg_flags != 0 ||
        close(partial_read) != 0 || close(partial[1]) != 0)
        return 925;
    if (close(pair[0]) != 0 || close(pair[1]) != 0)
        return 231;
    const char passed_message[] =
        "libc: messages carry descriptors between two ends passed";
    return aether_log_print(AETHER_LOG_INFO, passed_message,
                            sizeof(passed_message) - 1);
}

/* One thread's call that has to wait must not hold up another thread's call. */
static atomic_uint concurrent_receiver_armed;
static atomic_uint concurrent_receiver_done;
static int concurrent_receiver_descriptors[2];
static int concurrent_receiver_failed;
static uint64_t concurrent_elapsed;

static void *concurrent_receiver(void *argument) {
    (void)argument;
    char received[8];
    union message_control answer;
    memset(&answer, 0, sizeof(answer));
    struct iovec vector = {.iov_base = received, .iov_len = sizeof(received)};
    struct msghdr header = {.msg_iov = &vector,
                            .msg_iovlen = 1,
                            .msg_control = answer.space,
                            .msg_controllen = sizeof(answer.space)};
    atomic_store_explicit(&concurrent_receiver_armed, 1U, memory_order_release);
    ssize_t moved = recvmsg(concurrent_receiver_descriptors[1], &header, 0);
    concurrent_receiver_failed = moved != (ssize_t)sizeof(received);
    atomic_store_explicit(&concurrent_receiver_done, 1U, memory_order_release);
    return NULL;
}

struct idle_receiver {
    int descriptor;
    atomic_uint ready;
    atomic_uint done;
    uint64_t runtime, switches;
};

static void *idle_receive(void *opaque) {
    struct idle_receiver *receiver = opaque;
    struct aether_thread_info before, after;
    if (aether_thread_info(0, &before) != AETHER_OK)
        return (void *)1;
    atomic_store_explicit(&receiver->ready, 1, memory_order_release);
    char byte;
    struct iovec vector = {.iov_base = &byte, .iov_len = 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    if (recvmsg(receiver->descriptor, &message, 0) != 1 || byte != 'r' ||
        aether_thread_info(0, &after) != AETHER_OK)
        return (void *)2;
    receiver->runtime = after.runtime_ns - before.runtime_ns;
    receiver->switches = after.switches - before.switches;
    atomic_store_explicit(&receiver->done, 1, memory_order_release);
    return NULL;
}

static int check_idle_receivers(void) {
    enum { COUNT = 8 };
    int pair[2];
    pthread_t threads[COUNT];
    struct idle_receiver receivers[COUNT] = {0};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 2691;
    for (unsigned int index = 0; index < COUNT; ++index) {
        receivers[index].descriptor = pair[1];
        if (pthread_create(&threads[index], NULL, idle_receive,
                           &receivers[index]) != 0)
            return 2692;
    }
    for (unsigned int index = 0; index < COUNT; ++index)
        while (!atomic_load_explicit(&receivers[index].ready,
                                     memory_order_acquire))
            aether_yield();
    struct stat information;
    for (unsigned int round = 0; round < 64; ++round)
        if (fstat(pair[0], &information) != 0 || !S_ISSOCK(information.st_mode))
            return 2693;
    const struct timespec idle = {.tv_nsec = 300000000};
    if (nanosleep(&idle, NULL) != 0)
        return 2694;
    for (unsigned int index = 0; index < COUNT; ++index)
        if (atomic_load_explicit(&receivers[index].done, memory_order_acquire))
            return 2695;
    char bytes[COUNT];
    memset(bytes, 'r', sizeof(bytes));
    struct iovec vector = {.iov_base = bytes, .iov_len = sizeof(bytes)};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    if (sendmsg(pair[0], &message, 0) != sizeof(bytes))
        return 2696;
    uint64_t runtime = 0, switches = 0;
    for (unsigned int index = 0; index < COUNT; ++index) {
        void *result;
        if (pthread_join(threads[index], &result) != 0 || result != NULL ||
            !atomic_load_explicit(&receivers[index].done, memory_order_acquire))
            return 2697;
        runtime += receivers[index].runtime;
        switches += receivers[index].switches;
    }
    char report[112];
    int length = snprintf(
        report, sizeof(report),
        "libc: 8 blocked readers used %llu us CPU, %llu switches",
        (unsigned long long)(runtime / 1000), (unsigned long long)switches);
    if (length > 0)
        (void)aether_log_print(AETHER_LOG_INFO, report, (size_t)length);
    if (close(pair[0]) != 0 || close(pair[1]) != 0)
        return 2698;
    return 0;
}

static int check_concurrent_calls(void) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, concurrent_receiver_descriptors) !=
        0)
        return 260;
    concurrent_receiver_failed = 0;
    pthread_t receiver;
    if (pthread_create(&receiver, NULL, concurrent_receiver, NULL) != 0)
        return 261;
    while (atomic_load_explicit(&concurrent_receiver_armed,
                                memory_order_acquire) == 0)
        aether_yield();
    /* Long enough that the receive has reached the server and parked there,
     * and nowhere near the five seconds a call is given before it gives up. */
    uint64_t settle =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(30000000);
    while ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < settle)
        aether_yield();
    /* A receive that came back on its own was not waiting for anything, and
     * there would be nothing for the calls below to have been made beside. */
    if (atomic_load_explicit(&concurrent_receiver_done, memory_order_acquire) !=
        0)
        return 262;
    struct stat information;
    uint64_t begin = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    /* Exercise server replies even when umask is satisfied locally. */
    for (unsigned int index = 0; index < 64; ++index)
        if (fstat(concurrent_receiver_descriptors[0], &information) != 0 ||
            !S_ISSOCK(information.st_mode))
            return 263;
    concurrent_elapsed = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) - begin;
    if (atomic_load_explicit(&concurrent_receiver_done, memory_order_acquire) !=
        0)
        return 264;
    if (concurrent_elapsed > UINT64_C(200000000))
        return 265;
    /* A recvmsg parked on an empty stream must wake for a plain send without
     * ancillary data. */
    const char word[8] = "release!";
    struct iovec pieces[2] = {{.iov_base = (void *)word, .iov_len = 4},
                              {.iov_base = (void *)(word + 4), .iov_len = 4}};
    struct msghdr message = {.msg_iov = pieces, .msg_iovlen = 2};
    if (sendmsg(concurrent_receiver_descriptors[0], &message, 0) !=
        (ssize_t)sizeof(word))
        return 266;
    void *result;
    if (pthread_join(receiver, &result) != 0 || concurrent_receiver_failed != 0)
        return 267;
    if (close(concurrent_receiver_descriptors[0]) != 0 ||
        close(concurrent_receiver_descriptors[1]) != 0)
        return 268;
    char passed[96];
    int length =
        snprintf(passed, sizeof(passed),
                 "libc: 64 calls took %llu us while another thread was "
                 "blocked",
                 (unsigned long long)(concurrent_elapsed / 1000));
    if (length > 0)
        (void)aether_log_print(AETHER_LOG_INFO, passed, (size_t)length);
    return check_idle_receivers();
}

static pid_t connect_as_user(const struct sockaddr_un *address, int error) {
    pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        int peer = socket(AF_UNIX, SOCK_STREAM, 0);
        if (peer < 0 || setgid(1000) != 0 || setuid(1000) != 0)
            _exit(1);
        int result =
            connect(peer, (const struct sockaddr *)address, sizeof(*address));
        if (error != 0)
            _exit(result != -1 || errno != error);
        struct ucred credentials;
        socklen_t size = sizeof(credentials);
        _exit(result != 0 ||
              getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &credentials, &size) !=
                  0 ||
              credentials.pid != getppid() || credentials.uid != 0 ||
              credentials.gid != 0);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                   WEXITSTATUS(status) == 0
               ? child
               : -1;
}

/* A socket that is given a name, and a connection made to that name. */
static int check_named_sockets(void) {
    const char *path = "/tmp/aether-libc-socket";
    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path) + 1);
    if (unlink(path) != 0 && errno != ENOENT)
        return 240;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0)
        return 241;
    /* A socket with nothing on the other end is a socket: what it is missing is
     * a connection, and every call that would move bytes through it says
     * exactly that rather than answering as a bad descriptor would. */
    char byte = 0;
    errno = 0;
    if (write(listener, &byte, 1) != -1 || errno != ENOTCONN)
        return 242;
    errno = 0;
    if (read(listener, &byte, 1) != -1 || errno != ENOTCONN)
        return 243;
    /* Nothing can be accepted from a socket that is not listening, and a socket
     * with no name has nothing to listen on: listening is serving a name, and a
     * socket with none is serving nothing. */
    errno = 0;
    if (accept(listener, NULL, NULL) != -1 || errno != EINVAL)
        return 244;
    errno = 0;
    if (listen(listener, 8) != -1 || errno != EINVAL)
        return 245;
    /* A name that is not there is a name nothing answers to, and it is told
     * apart from a name that is there and refusing. */
    errno = 0;
    if (connect(listener, (const struct sockaddr *)&address, sizeof(address)) !=
            -1 ||
        errno != ENOENT)
        return 246;
    if (bind(listener, (const struct sockaddr *)&address, sizeof(address)) != 0)
        return 247;
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISSOCK(info.st_mode))
        return 248;
    /* One name reaches one socket. */
    int peer = socket(AF_UNIX, SOCK_STREAM, 0);
    if (peer < 0)
        return 249;
    errno = 0;
    if (bind(peer, (const struct sockaddr *)&address, sizeof(address)) != -1 ||
        errno != EADDRINUSE)
        return 250;
    errno = 0;
    if (connect(peer, (const struct sockaddr *)&address, sizeof(address)) !=
            -1 ||
        errno != ECONNREFUSED)
        return 251;
    /* A socket is called what it was named, which is what a program that
     * serves several names tells them apart by. */
    struct sockaddr_un seen;
    socklen_t seen_length = sizeof(seen);
    memset(&seen, 0, sizeof(seen));
    if (getsockname(listener, (struct sockaddr *)&seen, &seen_length) != 0 ||
        seen.sun_family != AF_UNIX || strcmp(seen.sun_path, path) != 0)
        return 252;
    /* Rust's UnixListener requests the maximum backlog with -1. Linux
     * treats negative values as unsigned and caps them at the limit. */
    if (listen(listener, -1) != 0)
        return 253;
    errno = 0;
    if (listen(-1, -1) != -1 || errno != EBADF)
        return 253;
    int number = 0;
    socklen_t size = sizeof(number);
    if (getsockopt(listener, SOL_SOCKET, SO_ACCEPTCONN, &number, &size) != 0 ||
        number == 0 || size != sizeof(number))
        return 254;
    /* The connection is made by the program that connects, so by the time
     * anything is accepted the bytes are already on their way: what accept
     * hands over is a connection that exists rather than one it completes. */
    const char first[] = "written by the connecting end";
    const char second[] = "written by the accepting end";
    if (connect(peer, (const struct sockaddr *)&address, sizeof(address)) != 0)
        return 255;
    if (write(peer, first, sizeof(first)) != (ssize_t)sizeof(first))
        return 256;
    int connection = accept(listener, NULL, NULL);
    if (connection < 0)
        return 257;
    if (fstat(connection, &info) != 0 || !S_ISSOCK(info.st_mode))
        return 258;
    char buffer[64];
    memset(buffer, 0, sizeof(buffer));
    if (read(connection, buffer, sizeof(buffer)) != (ssize_t)sizeof(first) ||
        memcmp(buffer, first, sizeof(first)) != 0)
        return 259;
    if (write(connection, second, sizeof(second)) != (ssize_t)sizeof(second))
        return 260;
    memset(buffer, 0, sizeof(buffer));
    if (read(peer, buffer, sizeof(buffer)) != (ssize_t)sizeof(second) ||
        memcmp(buffer, second, sizeof(second)) != 0)
        return 261;
    /* The end that was accepted knows which process it is talking to, which is
     * the question a server asks before it believes anything it is told. */
    struct ucred credentials;
    size = sizeof(credentials);
    if (getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &credentials, &size) !=
            0 ||
        credentials.pid != (int)getpid())
        return 262;
    seen_length = sizeof(seen);
    memset(&seen, 0, sizeof(seen));
    if (getpeername(connection, (struct sockaddr *)&seen, &seen_length) != 0 ||
        seen.sun_family != AF_UNIX || seen_length != sizeof(sa_family_t))
        return 263;
    /* An accept with nothing waiting is told so at once on a socket the
     * program set non-blocking, rather than made to wait. */
    int status = fcntl(listener, F_GETFL);
    if (status < 0 || fcntl(listener, F_SETFL, status | O_NONBLOCK) < 0)
        return 264;
    errno = 0;
    if (accept(listener, NULL, NULL) != -1 || errno != EAGAIN)
        return 265;
    if (fcntl(listener, F_SETFL, status) < 0)
        return 266;
    if (close(connection) != 0 || close(peer) != 0)
        return 267;
    if (chmod(path, 0600) != 0 || connect_as_user(&address, EACCES) < 0 ||
        chmod(path, 0666) != 0)
        return 267;
    pid_t child = connect_as_user(&address, 0);
    if (child < 0 || (connection = accept(listener, NULL, NULL)) < 0)
        return 267;
    size = sizeof(credentials);
    if (getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &credentials, &size) !=
            0 ||
        credentials.pid != child || credentials.uid != 1000 ||
        credentials.gid != 1000 || close(connection) != 0)
        return 267;
    /* The name can be taken away, and what is left is a name that is gone:
     * taking it away does not close the socket that had it, it stops that
     * socket being reachable -- which is what a program that unlinks a name it
     * is serving is asking for. */
    if (unlink(path) != 0)
        return 268;
    int late = socket(AF_UNIX, SOCK_STREAM, 0);
    if (late < 0)
        return 269;
    errno = 0;
    if (connect(late, (const struct sockaddr *)&address, sizeof(address)) !=
            -1 ||
        errno != ENOENT || close(late) != 0)
        return 270;
    if (close(listener) != 0)
        return 271;
    /* Who sent a message is the one thing about it that its sender cannot
     * write. */
    const char *credential_path = "/tmp/aether-libc-credentials";
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, credential_path, strlen(credential_path) + 1);
    if (unlink(credential_path) != 0 && errno != ENOENT)
        return 272;
    int server_end = socket(AF_UNIX, SOCK_STREAM, 0);
    int client_end = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_end < 0 || client_end < 0)
        return 273;
    if (bind(server_end, (const struct sockaddr *)&address, sizeof(address)) !=
            0 ||
        listen(server_end, 8) != 0 ||
        connect(client_end, (const struct sockaddr *)&address,
                sizeof(address)) != 0)
        return 274;
    int served = accept(server_end, NULL, NULL);
    if (served < 0)
        return 275;
    const char calling[] = "who goes there";
    const char claim[] = "and here is who I say I am";
    union credential_control credentials_room;
    char answer_bytes[64];
    struct iovec credential_vector = {.iov_base = (void *)calling,
                                      .iov_len = sizeof(calling)};
    struct iovec receiving = {.iov_base = answer_bytes,
                              .iov_len = sizeof(answer_bytes)};
    struct msghdr sending = {.msg_iov = &credential_vector, .msg_iovlen = 1};
    struct msghdr getting = {.msg_iov = &receiving, .msg_iovlen = 1};
    /* A socket that was not asked to pass credentials passes none: it is the
     * receiving program's choice to be told who calls it, and a program that
     * never asked is not one that should start being told. */
    if (sendmsg(client_end, &sending, 0) != (ssize_t)sizeof(calling))
        return 276;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(answer_bytes, 0, sizeof(answer_bytes));
    getting.msg_control = credentials_room.space;
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(served, &getting, 0) != (ssize_t)sizeof(calling) ||
        memcmp(answer_bytes, calling, sizeof(calling)) != 0 ||
        CMSG_FIRSTHDR(&getting) != NULL)
        return 277;
    int enabled = 1;
    if (setsockopt(served, SOL_SOCKET, SO_PASSCRED, &enabled,
                   sizeof(enabled)) != 0)
        return 278;
    /* The sender writes credentials of its own choosing -- somebody else's --
     * and what arrives is not what it wrote: the claim is there, of the size
     * credentials are, and the system puts the truth in its place. */
    memset(&credentials_room, 0, sizeof(credentials_room));
    struct cmsghdr *forged = (struct cmsghdr *)credentials_room.space;
    forged->cmsg_level = SOL_SOCKET;
    forged->cmsg_type = SCM_CREDENTIALS;
    forged->cmsg_len = CMSG_LEN(sizeof(struct ucred));
    const struct ucred lie = {.pid = getpid() == 1 ? 2 : 1, .uid = 0, .gid = 0};
    memcpy(CMSG_DATA(forged), &lie, sizeof(lie));
    credential_vector.iov_base = (void *)claim;
    credential_vector.iov_len = sizeof(claim);
    sending.msg_control = credentials_room.space;
    sending.msg_controllen = CMSG_SPACE(sizeof(struct ucred));
    if (sendmsg(client_end, &sending, 0) != (ssize_t)sizeof(claim))
        return 279;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(answer_bytes, 0, sizeof(answer_bytes));
    /* The room is what the receiving call is told it has, and it is the call
     * that empties it: a receive that was given no room is one that asked for
     * none, and it is told nothing rather than told less. */
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(served, &getting, 0) != (ssize_t)sizeof(claim) ||
        memcmp(answer_bytes, claim, sizeof(claim)) != 0)
        return 280;
    struct cmsghdr *told = CMSG_FIRSTHDR(&getting);
    struct ucred who;
    if (told == NULL || told->cmsg_level != SOL_SOCKET ||
        told->cmsg_type != SCM_CREDENTIALS ||
        told->cmsg_len != CMSG_LEN(sizeof(struct ucred)) ||
        CMSG_NXTHDR(&getting, told) != NULL)
        return 281;
    memcpy(&who, CMSG_DATA(told), sizeof(who));
    if (who.pid != (int)getpid() || who.pid == lie.pid) {
        fprintf(stderr, "credentials: pid=%d expected=%d uid=%u gid=%u\n",
                who.pid, (int)getpid(), who.uid, who.gid);
        return 282;
    }
    /* SO_PASSCRED also authenticates messages without an explicit claim. */
    credential_vector.iov_base = (void *)calling;
    credential_vector.iov_len = sizeof(calling);
    sending.msg_control = NULL;
    sending.msg_controllen = 0;
    if (sendmsg(client_end, &sending, 0) != (ssize_t)sizeof(calling))
        return 283;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(answer_bytes, 0, sizeof(answer_bytes));
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(served, &getting, 0) != (ssize_t)sizeof(calling) ||
        memcmp(answer_bytes, calling, sizeof(calling)) != 0 ||
        (getting.msg_flags & MSG_CTRUNC) != 0)
        return 284;
    told = CMSG_FIRSTHDR(&getting);
    if (told == NULL || told->cmsg_level != SOL_SOCKET ||
        told->cmsg_type != SCM_CREDENTIALS ||
        told->cmsg_len != CMSG_LEN(sizeof(struct ucred)) ||
        CMSG_NXTHDR(&getting, told) != NULL)
        return 284;
    memcpy(&who, CMSG_DATA(told), sizeof(who));
    if (who.pid != getpid() || who.uid != getuid() || who.gid != getgid())
        return 284;
    /* A cached shared-ring mapping must respect newly enabled SO_PASSCRED. */
    for (int passcred = 0; passcred < 3; ++passcred) {
        int setting = passcred != 1;
        if (setsockopt(served, SOL_SOCKET, SO_PASSCRED, &setting,
                       sizeof(setting)) != 0 ||
            write(client_end, calling, sizeof(calling)) != sizeof(calling))
            return 284;
        memset(&credentials_room, 0, sizeof(credentials_room));
        getting.msg_controllen = sizeof(credentials_room.space);
        if (recvmsg(served, &getting, 0) != sizeof(calling) ||
            memcmp(answer_bytes, calling, sizeof(calling)) != 0 ||
            (getting.msg_flags & MSG_CTRUNC) != 0)
            return 284;
        told = CMSG_FIRSTHDR(&getting);
        if (!setting) {
            if (told != NULL)
                return 284;
        } else {
            if (told == NULL || told->cmsg_type != SCM_CREDENTIALS ||
                told->cmsg_len != CMSG_LEN(sizeof(who)))
                return 284;
            memcpy(&who, CMSG_DATA(told), sizeof(who));
            if (who.pid != getpid() || who.uid != getuid() ||
                who.gid != getgid())
                return 284;
        }
    }
    union message_control rights_control;
    message_rights(&rights_control, &client_end, 1);
    sending.msg_control = rights_control.space;
    sending.msg_controllen = CMSG_SPACE(sizeof(int));
    if (sendmsg(client_end, &sending, 0) != sizeof(calling))
        return 284;
    memset(&credentials_room, 0, sizeof(credentials_room));
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(served, &getting, MSG_CMSG_CLOEXEC) != sizeof(calling) ||
        (getting.msg_flags & MSG_CTRUNC) != 0)
        return 284;
    told = CMSG_FIRSTHDR(&getting);
    if (told == NULL || told->cmsg_type != SCM_CREDENTIALS)
        return 284;
    memcpy(&who, CMSG_DATA(told), sizeof(who));
    told = CMSG_NXTHDR(&getting, told);
    if (who.pid != getpid() || told == NULL || told->cmsg_type != SCM_RIGHTS ||
        told->cmsg_len != CMSG_LEN(sizeof(int)))
        return 284;
    int credential_fd;
    memcpy(&credential_fd, CMSG_DATA(told), sizeof(credential_fd));
    if (fcntl(credential_fd, F_GETFD) != FD_CLOEXEC ||
        close(credential_fd) != 0)
        return 284;
    /* A message with no claim about its sender is still a message whose sender
     * the system knows, and it is told after whatever the sender did write --
     * including a cmsg this system has never heard of, which is passed through
     * untouched and is not confused with the one appended after it. */
    memset(&credentials_room, 0, sizeof(credentials_room));
    struct cmsghdr *stranger = (struct cmsghdr *)credentials_room.space;
    stranger->cmsg_level = 0x1234;
    stranger->cmsg_type = 0x5678;
    stranger->cmsg_len = CMSG_LEN(sizeof(int));
    int mark = 0x5A5A5A5A;
    memcpy(CMSG_DATA(stranger), &mark, sizeof(mark));
    credential_vector.iov_base = (void *)claim;
    credential_vector.iov_len = sizeof(claim);
    sending.msg_control = credentials_room.space;
    sending.msg_controllen = CMSG_SPACE(sizeof(int));
    if (sendmsg(client_end, &sending, 0) != (ssize_t)sizeof(claim))
        return 285;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(answer_bytes, 0, sizeof(answer_bytes));
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(served, &getting, 0) != (ssize_t)sizeof(claim) ||
        memcmp(answer_bytes, claim, sizeof(claim)) != 0 ||
        (getting.msg_flags & MSG_CTRUNC) != 0)
        return 286;
    told = CMSG_FIRSTHDR(&getting);
    if (told == NULL || told->cmsg_level != 0x1234 ||
        told->cmsg_type != 0x5678 || told->cmsg_len != CMSG_LEN(sizeof(int)))
        return 287;
    memcpy(&mark, CMSG_DATA(told), sizeof(mark));
    if (mark != 0x5A5A5A5A)
        return 288;
    told = CMSG_NXTHDR(&getting, told);
    if (told == NULL || told->cmsg_type != SCM_CREDENTIALS ||
        told->cmsg_len != CMSG_LEN(sizeof(struct ucred)) ||
        CMSG_NXTHDR(&getting, told) != NULL)
        return 289;
    memcpy(&who, CMSG_DATA(told), sizeof(who));
    if (who.pid != (int)getpid())
        return 290;
    /* A receiver with room for everything the sender wrote and none left over
     * is told the message came with more than it could be given, rather than
     * handed the message as though nothing had been left out of it. */
    if (sendmsg(client_end, &sending, 0) != (ssize_t)sizeof(claim))
        return 291;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(answer_bytes, 0, sizeof(answer_bytes));
    getting.msg_controllen = CMSG_SPACE(sizeof(int));
    errno = 0;
    if (recvmsg(served, &getting, 0) != (ssize_t)sizeof(claim) ||
        (getting.msg_flags & MSG_CTRUNC) == 0 ||
        (getting.msg_flags & MSG_TRUNC) != 0)
        return 292;
    /* And a socket that is no longer asked to pass credentials passes none:
     * what the sender wrote is there, and nothing is said about the sender. */
    int disabled = 0;
    if (setsockopt(served, SOL_SOCKET, SO_PASSCRED, &disabled,
                   sizeof(disabled)) != 0)
        return 293;
    if (sendmsg(client_end, &sending, 0) != (ssize_t)sizeof(claim))
        return 294;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(answer_bytes, 0, sizeof(answer_bytes));
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(served, &getting, 0) != (ssize_t)sizeof(claim) ||
        (getting.msg_flags & MSG_CTRUNC) != 0)
        return 295;
    told = CMSG_FIRSTHDR(&getting);
    if (told == NULL || told->cmsg_type != 0x5678 ||
        CMSG_NXTHDR(&getting, told) != NULL)
        return 296;
    if (close(served) != 0 || close(server_end) != 0 ||
        close(client_end) != 0 || unlink(credential_path) != 0)
        return 297;
    const char passed_credentials[] =
        "libc: messages carry the sender's identity past its own claim passed";
    if (aether_log_print(AETHER_LOG_INFO, passed_credentials,
                         sizeof(passed_credentials) - 1) < 0)
        return 298;
    const char passed_named[] =
        "libc: named sockets bind, connect, listen and accept passed";
    return aether_log_print(AETHER_LOG_INFO, passed_named,
                            sizeof(passed_named) - 1);
}

/* A socket that is addressed rather than connected, which is what a program
 * that is told where to send by a command line, an environment variable or a
 * configuration file has instead of a connection. */
static int check_datagram_sockets(void) {
    int pair[2], pending = -1;
    char bytes[8];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0 ||
        ioctl(pair[1], FIONREAD, &pending) != 0 || pending != 0 ||
        send(pair[0], "", 0, 0) != 0 || send(pair[0], "abcd", 4, 0) != 4 ||
        send(pair[0], "xy", 2, 0) != 2 ||
        ioctl(pair[1], FIONREAD, &pending) != 0 || pending != 0 ||
        recv(pair[1], bytes, sizeof(bytes), 0) != 0)
        return 950;
    for (int query = 0; query < 2; ++query)
        if (ioctl(pair[1], FIONREAD, &pending) != 0 || pending != 4)
            return 951;
    if (recv(pair[1], bytes, sizeof(bytes), 0) != 4 ||
        memcmp(bytes, "abcd", 4) != 0 ||
        ioctl(pair[1], FIONREAD, &pending) != 0 || pending != 2 ||
        recv(pair[1], bytes, sizeof(bytes), 0) != 2 ||
        memcmp(bytes, "xy", 2) != 0 ||
        ioctl(pair[1], FIONREAD, &pending) != 0 || pending != 0 ||
        close(pair[0]) != 0 || close(pair[1]) != 0)
        return 952;
    const char *path = "/tmp/aether-libc-dgram";
    const char *refusing = "/tmp/aether-libc-dgram-refusing";
    const char *missing = "/tmp/aether-libc-dgram-missing";
    struct sockaddr_un address;
    struct sockaddr_un other;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path) + 1);
    memset(&other, 0, sizeof(other));
    other.sun_family = AF_UNIX;
    memcpy(other.sun_path, refusing, strlen(refusing) + 1);
    if ((unlink(path) != 0 && errno != ENOENT) ||
        (unlink(refusing) != 0 && errno != ENOENT) ||
        (unlink(missing) != 0 && errno != ENOENT))
        return 300;
    int inbox = socket(AF_UNIX, SOCK_DGRAM, 0);
    int sender = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (inbox < 0 || sender < 0)
        return 301;
    union message_control malformed;
    struct cmsghdr *bad = message_rights(&malformed, &inbox, 1);
    char marker = 'x';
    struct iovec bad_vector = {.iov_base = &marker, .iov_len = 1};
    struct msghdr bad_message = {.msg_iov = &bad_vector,
                                 .msg_iovlen = 1,
                                 .msg_control = malformed.space,
                                 .msg_controllen = sizeof(malformed.space)};
    size_t bad_lengths[] = {CMSG_LEN(0) - 1, sizeof(malformed.space) + 1,
                            SIZE_MAX};
    for (size_t index = 0; index < 3; ++index) {
        bad->cmsg_len = bad_lengths[index];
        errno = 0;
        if (sendmsg(sender, &bad_message, 0) != -1 || errno != EINVAL)
            return 303;
    }
    struct stat info;
    if (fstat(inbox, &info) != 0 || !S_ISSOCK(info.st_mode) ||
        fstat(sender, &info) != 0 || !S_ISSOCK(info.st_mode))
        return 302;
    /* A socket with no name is one nothing can be addressed to, so a send to it
     * is refused as a name that is not there rather than as a socket that is.
     */
    errno = 0;
    if (sendto(sender, "nowhere", 8, 0, (const struct sockaddr *)&other,
               sizeof(other)) != -1 ||
        errno != ENOENT)
        return 303;
    if (bind(inbox, (const struct sockaddr *)&address, sizeof(address)) != 0)
        return 304;
    if (stat(path, &info) != 0 || !S_ISSOCK(info.st_mode))
        return 305;
    /* One name reaches one socket, whether what it receives is connections or
     * messages. */
    errno = 0;
    int second = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (second < 0)
        return 306;
    if (bind(second, (const struct sockaddr *)&address, sizeof(address)) !=
            -1 ||
        errno != EADDRINUSE)
        return 307;
    if (close(second) != 0)
        return 308;
    /* Nothing has been sent yet, so there is nothing to be woken for. */
    struct pollfd waiting = {.fd = inbox, .events = POLLIN, .revents = 0};
    if (poll(&waiting, 1, 0) != 0 || waiting.revents != 0)
        return 309;
    /* A message sent to the name arrives at the socket that made it, without
     * the two ever having been connected to each other. */
    int enabled = 1;
    if (setsockopt(inbox, SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)) !=
        0)
        return 310;
    const char first[] = "a message addressed to a name";
    if (sendto(sender, first, sizeof(first), 0,
               (const struct sockaddr *)&address,
               sizeof(address)) != (ssize_t)sizeof(first))
        return 311;
    if (poll(&waiting, 1, 0) != 1 || (waiting.revents & POLLIN) == 0)
        return 312;
    union credential_control credentials_room;
    char buffer[64];
    struct iovec receiving = {.iov_base = buffer, .iov_len = sizeof(buffer)};
    struct msghdr getting = {.msg_iov = &receiving, .msg_iovlen = 1};
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(buffer, 0, sizeof(buffer));
    getting.msg_control = credentials_room.space;
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(inbox, &getting, 0) != (ssize_t)sizeof(first) ||
        memcmp(buffer, first, sizeof(first)) != 0)
        return 313;
    struct cmsghdr *told = CMSG_FIRSTHDR(&getting);
    struct ucred who;
    if (told == NULL || told->cmsg_level != SOL_SOCKET ||
        told->cmsg_type != SCM_CREDENTIALS ||
        told->cmsg_len != CMSG_LEN(sizeof(struct ucred)) ||
        CMSG_NXTHDR(&getting, told) != NULL)
        return 314;
    memcpy(&who, CMSG_DATA(told), sizeof(who));
    if (who.pid != (int)getpid())
        return 315;
    /* And the message is gone: what a receive takes out of a socket is taken
     * out of it, and an event loop that was told there was something to read
     * finds nothing a second time. */
    if (poll(&waiting, 1, 0) != 0 || waiting.revents != 0)
        return 316;
    /* A socket that was not asked to pass credentials passes none, even though
     * the sender is a program the system knows. */
    int disabled = 0;
    if (setsockopt(inbox, SOL_SOCKET, SO_PASSCRED, &disabled,
                   sizeof(disabled)) != 0)
        return 317;
    if (sendto(sender, first, sizeof(first), 0,
               (const struct sockaddr *)&address,
               sizeof(address)) != (ssize_t)sizeof(first))
        return 318;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(buffer, 0, sizeof(buffer));
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(inbox, &getting, 0) != (ssize_t)sizeof(first) ||
        memcmp(buffer, first, sizeof(first)) != 0 ||
        CMSG_FIRSTHDR(&getting) != NULL)
        return 319;
    /* A name that is there and is not something that takes messages is refused
     * rather than dropped: a stream socket bound to a name is a name that
     * answers connections, and a message sent to it is one nobody was waiting
     * for. */
    int stream = socket(AF_UNIX, SOCK_STREAM, 0);
    if (stream < 0)
        return 320;
    if (bind(stream, (const struct sockaddr *)&other, sizeof(other)) != 0)
        return 321;
    errno = 0;
    if (sendto(sender, first, sizeof(first), 0, (const struct sockaddr *)&other,
               sizeof(other)) != -1 ||
        errno != ECONNREFUSED)
        return 322;
    if (close(stream) != 0 || unlink(refusing) != 0)
        return 323;
    /* Taking the name away stops messages being addressed to it. */
    const char queued[] = "sent while the name was still there";
    if (sendto(sender, queued, sizeof(queued), 0,
               (const struct sockaddr *)&address,
               sizeof(address)) != (ssize_t)sizeof(queued))
        return 324;
    if (unlink(path) != 0)
        return 325;
    errno = 0;
    if (sendto(sender, first, sizeof(first), 0,
               (const struct sockaddr *)&address, sizeof(address)) != -1 ||
        errno != ENOENT)
        return 326;
    memset(&credentials_room, 0, sizeof(credentials_room));
    memset(buffer, 0, sizeof(buffer));
    getting.msg_controllen = sizeof(credentials_room.space);
    if (recvmsg(inbox, &getting, 0) != (ssize_t)sizeof(queued) ||
        memcmp(buffer, queued, sizeof(queued)) != 0)
        return 327;
    if (close(inbox) != 0 || close(sender) != 0)
        return 328;
    const char passed_datagram[] =
        "libc: datagram sockets deliver to a name and name their sender passed";
    return aether_log_print(AETHER_LOG_INFO, passed_datagram,
                            sizeof(passed_datagram) - 1);
}

/* udev reuses worker sockets made by the manager. Their netlink port IDs
 * differ from both the receiving process and the SCM_CREDENTIALS PID. */
static int check_uevent_forwarding(void) {
    int sockets[3];
    struct sockaddr_nl addresses[3];
    for (unsigned int i = 0; i < 3; ++i) {
        sockets[i] =
            socket(AF_NETLINK, (i == 2 ? SOCK_DGRAM : SOCK_RAW) | SOCK_NONBLOCK,
                   NETLINK_KOBJECT_UEVENT);
        struct sockaddr_nl local = {.nl_family = AF_NETLINK,
                                    .nl_groups = i == 2 ? 2 : 0};
        int enabled = 1;
        socklen_t length = sizeof(addresses[i]);
        if (sockets[i] < 0 ||
            setsockopt(sockets[i], SOL_SOCKET, SO_PASSCRED, &enabled,
                       sizeof(enabled)) != 0 ||
            bind(sockets[i], (struct sockaddr *)&local, sizeof(local)) != 0 ||
            getsockname(sockets[i], (struct sockaddr *)&addresses[i],
                        &length) != 0 ||
            length != sizeof(addresses[i]) || addresses[i].nl_pid == 0)
            return 430;
    }
    if (addresses[0].nl_pid == addresses[1].nl_pid ||
        addresses[1].nl_pid == (uint32_t)getpid())
        return 431;
    static const char payload[] = "libudev\0forwarded device properties";
    for (unsigned int i = 0; i < 2; ++i) {
        int receiver = i == 0 ? sockets[0] : sockets[2];
        struct sockaddr_nl target =
            i == 0
                ? addresses[0]
                : (struct sockaddr_nl){.nl_family = AF_NETLINK, .nl_groups = 2};
        if (sendto(sockets[1], payload, sizeof(payload), 0,
                   (struct sockaddr *)&target,
                   sizeof(target)) != sizeof(payload))
            return 432;
        if (recv(receiver, NULL, 0, MSG_PEEK | MSG_TRUNC) != sizeof(payload))
            return 433;
        char buffer[sizeof(payload)];
        struct iovec part = {buffer, sizeof(buffer)};
        struct sockaddr_nl source = {0};
        union credential_control room = {0};
        struct msghdr message = {.msg_iov = &part,
                                 .msg_iovlen = 1,
                                 .msg_name = &source,
                                 .msg_namelen = sizeof(source),
                                 .msg_control = room.space,
                                 .msg_controllen = sizeof(room.space)};
        if (recvmsg(receiver, &message, 0) != sizeof(payload) ||
            memcmp(buffer, payload, sizeof(payload)) != 0 ||
            message.msg_flags != 0 || message.msg_namelen != sizeof(source) ||
            source.nl_family != AF_NETLINK ||
            source.nl_pid != addresses[1].nl_pid ||
            source.nl_groups != (i == 0 ? 0U : 2U))
            return 434;
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        struct ucred credentials;
        if (header == NULL || header->cmsg_level != SOL_SOCKET ||
            header->cmsg_type != SCM_CREDENTIALS ||
            header->cmsg_len != CMSG_LEN(sizeof(credentials)))
            return 435;
        memcpy(&credentials, CMSG_DATA(header), sizeof(credentials));
        if (credentials.pid != getpid() || credentials.uid != getuid() ||
            credentials.gid != getgid())
            return 436;
        if (recv(receiver, buffer, sizeof(buffer), 0) != -1 || errno != EAGAIN)
            return 437;
    }
    for (unsigned int i = 0; i < 3; ++i)
        if (close(sockets[i]) != 0)
            return 438;
    return 0;
}

/* The machine's device events, as the program that watches devices reads them.
 */
static int check_uevents(void) {
    int forwarding = check_uevent_forwarding();
    if (forwarding != 0)
        return forwarding;
    int descriptor = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
                            NETLINK_KOBJECT_UEVENT);
    if (descriptor < 0)
        return 77;
    struct sockaddr_nl local = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (bind(descriptor, (const struct sockaddr *)&local, sizeof(local)) != 0)
        return 77;
    /* `systemd-udevd` asks four things of a record before it will believe one:
     * that it is at least thirty-two bytes, that a sender was named for it,
     * that its first field has an `@/` in it, and that the address it arrived
     * from is the kernel's own multicast group with no port on it. */
    int enabled = 1;
    if (setsockopt(descriptor, SOL_SOCKET, SO_PASSCRED, &enabled,
                   sizeof(enabled)) != 0)
        return 77;
    /* What the record for /dev/null says, cut off where the number begins. */
    static const char wanted[] = "add@/class/mem/null\0"
                                 "ACTION=add\0"
                                 "DEVPATH=/class/mem/null\0"
                                 "SUBSYSTEM=mem\0"
                                 "DEVNAME=null\0"
                                 "MAJOR=1\0"
                                 "MINOR=3\0"
                                 "SEQNUM=";
    const size_t prefix = sizeof(wanted) - 1;
    char record[512];
    size_t records = 0;
    bool found = false;
    for (unsigned int attempt = 0; attempt < 256; ++attempt) {
        /* Both rooms are zeroed before the call, so that what is checked
         * afterwards is what the call wrote and not what the stack happened to
         * hold. */
        struct sockaddr_nl source;
        union credential_control room;
        memset(&source, 0, sizeof(source));
        memset(&room, 0, sizeof(room));
        struct iovec receiving = {.iov_base = record,
                                  .iov_len = sizeof(record)};
        struct msghdr getting = {.msg_iov = &receiving,
                                 .msg_iovlen = 1,
                                 .msg_name = &source,
                                 .msg_namelen = sizeof(source),
                                 .msg_control = room.space,
                                 .msg_controllen = sizeof(room.space)};
        ssize_t length = recvmsg(descriptor, &getting, 0);
        /* Nothing left is how this ends: the socket is not waiting, and every
         * record the machine had to give was in the ring before the first read
         * because they are put there by the bind. */
        if (length < 0) {
            if (errno != EAGAIN)
                return 78;
            break;
        }
        ++records;
        /* One record per receive, which is what makes each one parsable: a
         * program that was handed the tail of one event and the head of the
         * next would have neither. */
        if (length < 32 || record[length - 1] != '\0')
            return 78;
        if (memcmp(record, "add@/", sizeof("add@/") - 1U) != 0)
            return 78;
        /* Where it came from: the machine, which is port zero of the group the
         * kernel's own events go to. */
        if (getting.msg_namelen != sizeof(source) ||
            source.nl_family != AF_NETLINK || source.nl_pad != 0 ||
            source.nl_pid != 0 || source.nl_groups != 1)
            return 79;
        /* And who sent it, which is the machine as well -- uid zero. */
        struct cmsghdr *told = CMSG_FIRSTHDR(&getting);
        struct ucred who;
        if (told == NULL || told->cmsg_level != SOL_SOCKET ||
            told->cmsg_type != SCM_CREDENTIALS ||
            told->cmsg_len != CMSG_LEN(sizeof(struct ucred)))
            return 80;
        memcpy(&who, CMSG_DATA(told), sizeof(who));
        if (who.uid != 0 || who.pid != 0)
            return 80;
        if ((size_t)length > prefix && memcmp(record, wanted, prefix) == 0 &&
            record[prefix] >= '0' && record[prefix] <= '9')
            found = true;
    }
    /* The boot's own devices: the console, the terminal, nine virtual terminals
     * and the five memory devices. */
    if (records < 16 || !found)
        return 81;
    /* A socket that asked for no group is told nothing. */
    if (close(descriptor) != 0)
        return 81;
    descriptor =
        socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl none = {.nl_family = AF_NETLINK, .nl_groups = 0};
    if (descriptor < 0 ||
        bind(descriptor, (const struct sockaddr *)&none, sizeof(none)) != 0)
        return 81;
    if (recv(descriptor, record, sizeof(record), 0) != -1 || errno != EAGAIN)
        return 81;
    if (close(descriptor) != 0)
        return 81;
    const char passed_uevent[] =
        "libc: device events name the class, node and number of each device "
        "passed";
    return aether_log_print(AETHER_LOG_INFO, passed_uevent,
                            sizeof(passed_uevent) - 1);
}

static int check_pipes(void) {
    int pair[2];
    struct stat info;
    unsigned char buffer[4096];
    memset(buffer, 0x5a, sizeof(buffer));
    if (pipe2(pair, O_CLOEXEC | O_NONBLOCK) != 0 ||
        fstat(pair[0], &info) != 0 || !S_ISFIFO(info.st_mode) ||
        fcntl(pair[0], F_GETFD) != FD_CLOEXEC ||
        fcntl(pair[1], F_GETFD) != FD_CLOEXEC ||
        (fcntl(pair[0], F_GETFL) & (O_ACCMODE | O_NONBLOCK)) != O_NONBLOCK ||
        read(pair[0], buffer, 1) != -1 || errno != EAGAIN ||
        lseek(pair[0], 0, SEEK_CUR) != -1 || errno != ESPIPE ||
        isatty(pair[0]) != 0 || errno != ENOTTY)
        return 70;
    /* writev uses the server's message path even for an ordinary pipe. Its
     * bytes must remain a stream that can be read across vector boundaries. */
    struct iovec vectors[] = {{.iov_base = "ab", .iov_len = 2},
                              {.iov_base = "cde", .iov_len = 3}};
    if (writev(pair[1], vectors, 2) != 5 || read(pair[0], buffer, 3) != 3 ||
        memcmp(buffer, "abc", 3) != 0 || read(pair[0], buffer, 3) != 2 ||
        memcmp(buffer, "de", 2) != 0)
        return 70;
    memset(buffer, 0x5a, sizeof(buffer));
    for (unsigned int index = 0; index < 16; ++index)
        if (write(pair[1], buffer, sizeof(buffer)) != sizeof(buffer))
            return 71;
    if (write(pair[1], buffer, 1) != -1 || errno != EAGAIN ||
        read(pair[0], buffer, 2048) != 2048 ||
        write(pair[1], buffer, sizeof(buffer)) != -1 || errno != EAGAIN)
        return 71;
    size_t drained = 2048;
    ssize_t amount;
    while ((amount = read(pair[0], buffer, sizeof(buffer))) > 0)
        drained += (size_t)amount;
    struct sigaction action = {.sa_handler = io_interrupted};
    struct sigaction previous;
    sigemptyset(&action.sa_mask);
    atomic_store_explicit(&io_interrupts, 0, memory_order_relaxed);
    if (sigaction(SIGPIPE, &action, &previous) != 0)
        return 72;
    if (drained != 65536 || amount != -1 || errno != EAGAIN ||
        close(pair[1]) != 0 || read(pair[0], buffer, 1) != 0 ||
        close(pair[0]) != 0 || pipe(pair) != 0 || close(pair[0]) != 0 ||
        write(pair[1], buffer, 1) != -1 || errno != EPIPE ||
        close(pair[1]) != 0 ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 1 ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 72;
    for (unsigned int index = 0; index < 16; ++index)
        if (send(pair[1], buffer, sizeof(buffer), MSG_DONTWAIT) !=
            sizeof(buffer))
            return 72;
    if (send(pair[1], buffer, 1, MSG_DONTWAIT) != -1 || errno != EAGAIN ||
        recv(pair[0], buffer, 1, 0) != 1 ||
        send(pair[1], buffer, 1, MSG_DONTWAIT) != 1 || close(pair[0]) != 0 ||
        send(pair[1], buffer, 1, MSG_NOSIGNAL) != -1 || errno != EPIPE ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 1 ||
        send(pair[1], buffer, 1, 0) != -1 || errno != EPIPE ||
        atomic_load_explicit(&io_interrupts, memory_order_relaxed) != 2 ||
        close(pair[1]) != 0 || sigaction(SIGPIPE, &previous, NULL) != 0)
        return 72;
    if (pipe(pair) != 0)
        return 76;
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", pair[0]);
    int reopened = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (reopened < 0 || fcntl(reopened, F_GETFD) != FD_CLOEXEC ||
        (fcntl(pair[0], F_GETFL) & O_NONBLOCK) != 0 ||
        read(reopened, buffer, 1) != -1 || errno != EAGAIN ||
        close(pair[0]) != 0 || write(pair[1], "p", 1) != 1 ||
        close(pair[1]) != 0 || read(reopened, buffer, 1) != 1 ||
        buffer[0] != 'p' || read(reopened, buffer, 1) != 0 ||
        close(reopened) != 0)
        return 76;
    int returned[2];
    if (pipe(pair) != 0 || pipe(returned) != 0)
        return 73;
    pid_t child = fork();
    if (child < 0)
        return 73;
    if (child == 0) {
        int input = fcntl(pair[0], F_DUPFD_CLOEXEC, 16);
        int output = fcntl(returned[1], F_DUPFD_CLOEXEC, 16);
        if (input < 0 || output < 0 || close(pair[0]) != 0 ||
            close(pair[1]) != 0 || close(returned[0]) != 0 ||
            close(returned[1]) != 0 ||
            dup2(input, STDIN_FILENO) != STDIN_FILENO ||
            dup2(output, STDOUT_FILENO) != STDOUT_FILENO)
            _exit(74);
        close(input);
        close(output);
        char *arguments[] = {"pipe-copy", NULL};
        char *environment[] = {"CHECK=keep", NULL};
        execve("/tests/startup.elf", arguments, environment);
        _exit(77);
    }
    if (close(pair[0]) != 0 || close(returned[1]) != 0)
        return 74;
    size_t size = 256 * 1024;
    unsigned char *data = malloc(size);
    if (data == NULL)
        return 75;
    for (size_t index = 0; index < size; ++index)
        data[index] = (unsigned char)(index * 17 + 5);
    struct pipe_writer writer = {pair[1], data, size, 0};
    pthread_t thread;
    if (pthread_create(&thread, NULL, pipe_write_thread, &writer) != 0)
        return 75;
    size_t received = 0;
    while ((amount = read(returned[0], buffer, sizeof(buffer))) > 0) {
        if ((size_t)amount > size - received ||
            memcmp(data + received, buffer, (size_t)amount) != 0)
            return 75;
        received += (size_t)amount;
    }
    int status = 0;
    int read_error = errno;
    int closed = close(returned[0]);
    int joined = pthread_join(thread, NULL);
    pid_t waited = waitpid(child, &status, 0);
    if (amount != 0 || received != size || joined != 0 || writer.error ||
        closed != 0 || waited != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 62) {
        char failure[128];
        int length = snprintf(failure, sizeof(failure),
                              "pipe transfer: read=%ld bytes=%zu writer=%d "
                              "join=%d child=%x errno=%d",
                              (long)amount, received, writer.error, joined,
                              status, read_error);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return 75;
    }
    free(data);
    return 0;
}

/* A memfd grows after it has been mapped. */
static int check_shared_file(void) {
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *shared = mmap(NULL, 2 * page + 1, PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED ||
        mmap(shared, page, PROT_READ, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED,
             -1, 0) != shared ||
        shared[0] != 0 ||
        mprotect(shared, 3 * page, PROT_READ | PROT_WRITE) != 0)
        return 939;
    shared[0] = 41;
    pid_t child = fork();
    if (child == 0) {
        if (shared[0] != 41 || shared[2 * page] != 0)
            _exit(1);
        shared[0] = 42;
        shared[2 * page] = 43;
        _exit(0);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0 || shared[0] != 42 ||
        shared[2 * page] != 43 || munmap(shared, 2 * page + 1) != 0)
        return 940;
    const char *path = "/tmp/libc-shared-memory";
    int rw = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (rw < 0)
        return 450;
    int ro = open(path, O_RDONLY | O_CLOEXEC);
    if (ro < 0 || unlink(path) != 0 || fchmod(rw, 0) != 0 ||
        ftruncate(rw, 4096) != 0)
        return 451;
    char *writing = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    const char *reading = mmap(NULL, 4096, PROT_READ, MAP_SHARED, ro, 0);
    if (writing == MAP_FAILED || reading == MAP_FAILED)
        return 452;
    writing[0] = 'a';
    writing[4095] = 'z';
    if (reading[0] != 'a' || reading[4095] != 'z')
        return 453;
    char byte = 0;
    if (pread(ro, &byte, 1, 4095) != 1 || byte != 'z')
        return 454;
    byte = 'b';
    if (pwrite(rw, &byte, 1, 0) != 1 || reading[0] != 'b')
        return 455;
    errno = 0;
    void *forbidden =
        mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0);
    if (forbidden != MAP_FAILED || errno != EACCES)
        return 456;
    if (mprotect((void *)reading, 4096, PROT_READ | PROT_WRITE) != -1)
        return 457;
    const size_t grown = 8 * 1024 * 1024;
    if (ftruncate(rw, grown) != 0 || reading[0] != 'b' ||
        pwrite(rw, "q", 1, grown - 1) != 1 ||
        pread(ro, &byte, 1, grown - 1) != 1 || byte != 'q')
        return 460;
    char *expanded =
        mmap(NULL, grown, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    if (expanded == MAP_FAILED || expanded[grown - 1] != 'q' ||
        expanded[4096] != 0)
        return 461;
    expanded[0] = 'c';
    if (reading[0] != 'c' || ftruncate(rw, 4096) != 0 ||
        ftruncate(rw, grown) != 0 || expanded[grown - 1] != 0 ||
        munmap(expanded, grown - 1) != 0)
        return 462;
    if (close(rw) != 0 || close(ro) != 0 || reading[0] != 'c')
        return 458;
    if (munmap(writing, 4096) != 0 || munmap((void *)reading, 4096) != 0)
        return 459;
    return 0;
}

static int check_memfd_reopen(void) {
    int rw = memfd_create("reopen", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    char path[64];
    if (rw < 0 || snprintf(path, sizeof(path), "/proc/self/fd/%d", rw) <= 0)
        return 930;
    int ro = open(path, O_RDONLY | O_CLOEXEC);
    if (ro < 0 || (fcntl(ro, F_GETFL) & O_ACCMODE) != O_RDONLY ||
        fcntl(ro, F_GETFD) != FD_CLOEXEC)
        return 931;
    if (open(path, O_RDONLY | O_NOFOLLOW) != -1 || errno != ELOOP ||
        open(path, O_RDONLY | O_DIRECTORY) != -1 || errno != ENOTDIR)
        return 932;
    if (ftruncate(rw, 8192) != 0 || write(rw, "ab", 2) != 2)
        return 933;
    struct stat a, b;
    char bytes[2];
    if (fstat(rw, &a) != 0 || fstat(ro, &b) != 0 || a.st_ino != b.st_ino ||
        b.st_size != 8192 || read(ro, bytes, 1) != 1 || bytes[0] != 'a' ||
        lseek(rw, 0, SEEK_CUR) != 2 || lseek(ro, 0, SEEK_CUR) != 1 ||
        lseek(ro, 0, SEEK_END) != 8192)
        return 934;
    unsigned char *writing =
        mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    const unsigned char *reading =
        mmap(NULL, 8192, PROT_READ, MAP_SHARED, ro, 0);
    if (writing == MAP_FAILED || reading == MAP_FAILED)
        return 935;
    writing[4096] = 0x5a;
    if (reading[4096] != 0x5a || write(ro, "x", 1) != -1 || errno != EBADF ||
        ftruncate(ro, 0) != -1 || errno != EINVAL ||
        mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) !=
            MAP_FAILED ||
        errno != EACCES ||
        mprotect((void *)reading, 8192, PROT_READ | PROT_WRITE) != -1)
        return 936;
    if (fcntl(rw, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) != 0 ||
        fcntl(ro, F_GET_SEALS) != (F_SEAL_GROW | F_SEAL_SHRINK) ||
        fcntl(ro, F_ADD_SEALS, F_SEAL_SEAL) != -1 || errno != EPERM ||
        ftruncate(rw, 4096) != -1 || errno != EPERM)
        return 937;
    if (munmap(writing, 8192) != 0 || close(rw) != 0 ||
        pread(ro, bytes, 2, 0) != 2 || memcmp(bytes, "ab", 2) != 0 ||
        fstat(ro, &b) != 0 || b.st_size != 8192 ||
        fcntl(ro, F_GET_SEALS) != (F_SEAL_GROW | F_SEAL_SHRINK) ||
        close(ro) != 0 || reading[4096] != 0x5a ||
        munmap((void *)reading, 8192) != 0)
        return 938;
    return 0;
}

static int check_memfd_namespace(void) {
    int reopened = check_memfd_reopen();
    if (reopened != 0)
        return reopened;
    /* Exercise synthetic inode numbers whose low bits encode a live PID in
     * procfs. fstat must still describe the memfd, not its fdinfo text. */
    size_t count = ((size_t)getpid() + 1) * AETHER_POSIX_FD_LIMIT;
    for (size_t index = 0; index < count; ++index) {
        int file = memfd_create("inode-namespace", MFD_CLOEXEC);
        struct stat info;
        if (file < 0 || ftruncate(file, 8192) != 0 || fstat(file, &info) != 0 ||
            !S_ISREG(info.st_mode) || info.st_size != 8192 ||
            lseek(file, 0, SEEK_END) != 8192 || close(file) != 0)
            return 927;
    }
    return 0;
}

static int check_memfd(void) {
    int anonymous = check_memfd_namespace();
    if (anonymous != 0)
        return anonymous;
    int shared = check_shared_file();
    if (shared != 0)
        return shared;
    enum { FIRST = 4096, SECOND = 12288 };
    int fd = memfd_create("grow", 0);
    if (fd < 0)
        return 91;
    if (ftruncate(fd, FIRST) != 0)
        return 92;
    char *head = mmap(NULL, FIRST, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (head == MAP_FAILED)
        return 93;
    head[0] = 'a';
    head[FIRST - 1] = 'z';
    /* Grow it while that mapping is live. */
    if (ftruncate(fd, SECOND) != 0)
        return 94;
    if (head[0] != 'a' || head[FIRST - 1] != 'z')
        return 95;
    /* The part that is new can be mapped, and it is the same file. */
    char *tail = mmap(NULL, SECOND - FIRST, PROT_READ | PROT_WRITE, MAP_SHARED,
                      fd, (off_t)FIRST);
    if (tail == MAP_FAILED)
        return 96;
    tail[0] = 'm';
    char *whole = mmap(NULL, SECOND, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (whole == MAP_FAILED)
        return 97;
    if (whole[0] != 'a' || whole[FIRST] != 'm')
        return 98;
    whole[FIRST + 1] = 'n';
    if (tail[1] != 'n')
        return 99;
    /* And a private mapping of the same file, which is a copy of it rather than
     * a window on it. */
    char *private_copy = mmap(NULL, FIRST, PROT_READ, MAP_PRIVATE, fd, 0);
    if (private_copy == MAP_FAILED)
        return 101;
    if (private_copy[0] != 'a' || private_copy[FIRST - 1] != 'z')
        return 102;
    if (munmap(private_copy, FIRST) != 0)
        return 103;
    if (munmap(whole, SECOND) != 0 || munmap(tail, SECOND - FIRST) != 0 ||
        munmap(head, FIRST) != 0 || close(fd) != 0)
        return 100;
    /* And the way a compositor actually hands a client its keymap, which is not
     * quite the way above. */
    int keymap = memfd_create("keymap", 0);
    if (keymap < 0)
        return 104;
    if (posix_fallocate(keymap, 0, FIRST) != 0)
        return 105;
    struct stat measured;
    if (fstat(keymap, &measured) != 0)
        return 106;
    if (measured.st_size != FIRST)
        return 107;
    char *sent =
        mmap(NULL, FIRST, PROT_READ | PROT_WRITE, MAP_SHARED, keymap, 0);
    if (sent == MAP_FAILED)
        return 108;
    memcpy(sent, "the keymap", 10);
    char *taken = mmap(NULL, FIRST, PROT_READ, MAP_PRIVATE, keymap, 0);
    if (taken == MAP_FAILED)
        return 109;
    if (memcmp(taken, "the keymap", 10) != 0)
        return 110;
    /* A shared destination mapping can request write-only protection. */
    char *writing = mmap(NULL, FIRST, PROT_WRITE, MAP_SHARED, keymap, 0);
    if (writing == MAP_FAILED)
        return 112;
    memcpy(writing, "written", 7);
    if (memcmp(sent, "written", 7) != 0)
        return 113;
    if (munmap(writing, FIRST) != 0)
        return 114;
    if (munmap(taken, FIRST) != 0 || munmap(sent, FIRST) != 0 ||
        close(keymap) != 0)
        return 111;
    return 0;
}

struct fixed_mapping_race {
    void *address;
    size_t page;
    unsigned int ready;
    unsigned int start;
};

static void *fixed_mapping_allocator(void *argument) {
    struct fixed_mapping_race *race = argument;
    __atomic_fetch_add(&race->ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&race->start, __ATOMIC_ACQUIRE))
        sched_yield();
    for (unsigned int i = 0; i < 512; ++i) {
        void *mapped = mmap(race->address, race->page, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED || mapped == race->address)
            return (void *)1;
        if (munmap(mapped, race->page) != 0)
            return (void *)2;
    }
    return NULL;
}

static int check_fixed_memory(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *area = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED)
        return 1;
    area[0] = 17;
    area[2 * page] = 29;
    if (mmap(area, page, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) != MAP_FAILED ||
        errno != EEXIST || area[0] != 17)
        return 1;
    if (munmap(area + page, page) != 0 ||
        mmap(area, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
             -1, 0) != area ||
        mprotect(area, 3 * page, PROT_READ | PROT_WRITE) != 0 || area[0] != 0 ||
        area[2 * page] != 0)
        return 2;
    struct fixed_mapping_race race = {.address = area, .page = page};
    pthread_t workers[2];
    for (size_t i = 0; i < 2; ++i)
        if (pthread_create(&workers[i], NULL, fixed_mapping_allocator, &race))
            return 3;
    while (__atomic_load_n(&race.ready, __ATOMIC_ACQUIRE) != 2)
        sched_yield();
    __atomic_store_n(&race.start, 1, __ATOMIC_RELEASE);
    int failed = 0;
    for (unsigned int i = 0; i < 512; ++i)
        if (mmap(area, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                 -1, 0) != area)
            failed = 4;
    for (size_t i = 0; i < 2; ++i) {
        void *result;
        if (pthread_join(workers[i], &result) != 0 || result != NULL)
            failed = 5;
    }
    if (munmap(area, 3 * page) != 0)
        failed = 6;
    return failed;
}

static int check_jit_memory(void) {
    int fixed = check_fixed_memory();
    if (fixed != 0)
        return 20 + fixed;
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    const int rw = PROT_READ | PROT_WRITE, rx = PROT_READ | PROT_EXEC;
    unsigned char *area =
        mmap(NULL, 4 * page, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (area == MAP_FAILED)
        return 1;
    unsigned char *code = area + page;
    if (mmap(code, 2 * page, rx, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1,
             0) != code ||
        mprotect(code, page, rw) != 0)
        return 2;
    write_test_code(code, 17);
    if (mprotect(code, page, rx) != 0 || ((int (*)(void))code)() != 17)
        return 3;
    if (mprotect(code, page, PROT_NONE) != 0 || mprotect(code, page, rw) != 0)
        return 4;
    write_test_code(code, 29);
    /* A range containing both populated and untouched backing must preserve
     * the code and leave the untouched page zero-filled. */
    if (mprotect(code, page + 1, rx) != 0 || ((int (*)(void))code)() != 29 ||
        code[page] != 0)
        return 5;
    if (mprotect(code, 1, rw | PROT_EXEC) != 0 || ((int (*)(void))code)() != 29)
        return 6;
    pid_t child = fork();
    if (child < 0)
        return 7;
    if (child == 0) {
        if (((int (*)(void))code)() != 29)
            _exit(1);
        write_test_code(code, 41);
        if (((int (*)(void))code)() != 41)
            _exit(2);
        _exit(0);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 || ((int (*)(void))code)() != 29)
        return 8;
    if (munmap(code + page, page) != 0 || mprotect(code, 2 * page, rw) != -1 ||
        ((int (*)(void))code)() != 29)
        return 9;
    if (mmap(code + page, page, rw | PROT_EXEC,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != code + page ||
        code[page] != 0)
        return 10;
    write_test_code(code + page, 53);
    if (((int (*)(void))(code + page))() != 53)
        return 13;
    if (mprotect(code, 2 * page, rx) != 0 || ((int (*)(void))code)() != 29 ||
        ((int (*)(void))(code + page))() != 53)
        return 11;
    if (munmap(area, 4 * page) != 0)
        return 12;

    int fd = memfd_create("jit-private", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)(2 * page)) != 0 ||
        pwrite(fd, "X", 1, (off_t)page) != 1)
        return 14;
    code = mmap(NULL, page, rw, MAP_PRIVATE, fd, (off_t)page);
    if (code == MAP_FAILED || code[0] != 'X')
        return 15;
    write_test_code(code, 61);
    char original;
    if (mprotect(code, page, rw | PROT_EXEC) != 0 ||
        ((int (*)(void))code)() != 61 ||
        pread(fd, &original, 1, (off_t)page) != 1 || original != 'X')
        return 16;
    return munmap(code, page) != 0 || close(fd) != 0 ? 17 : 0;
}

static int check_paged_shared(void) {
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    const size_t length = 32 * page + 13;
    int fd = open("/disk/shared", O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, length) || pwrite(fd, "abc", 3, 0) != 3)
        return 31;
    int ro = open("/disk/shared", O_RDONLY);
    const char *reading = mmap(NULL, length, PROT_READ, MAP_SHARED, ro, 0);
    if (reading == MAP_FAILED || memcmp(reading, "abc", 3) ||
        munmap((void *)reading, length))
        return 32;
    struct stat info;
    if (fstat(fd, &info) || info.st_size != (off_t)length || close(ro))
        return 33;
    char *writing =
        mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (writing == MAP_FAILED)
        return 34;
    writing[0] = 'z';
    writing[length - 1] = 'q';
    if (munmap(writing, length) || fstat(fd, &info) ||
        info.st_size != (off_t)length)
        return 35;
    char byte;
    if (pread(fd, &byte, 1, 0) != 1 || byte != 'z' ||
        pread(fd, &byte, 1, length - 1) != 1 || byte != 'q' ||
        pread(fd, &byte, 1, page) != 1 || byte != 0 || close(fd))
        return 36;
    puts("libc: shared disk mappings preserve bytes and file size passed");
    return 0;
}

static int check_paged_fork(void) {
    for (unsigned int attempt = 0;; ++attempt) {
        if (mount("/dev/vda", "/disk", "ext2", 0, NULL) == 0)
            break;
        if (attempt == 200 || (errno != ENOENT && errno != EAGAIN))
            return 2;
        usleep(10000);
    }
    int shared = check_paged_shared();
    if (shared != 0)
        return shared;
    const size_t page = (size_t)sysconf(_SC_PAGESIZE), pages = 512;
    unsigned char *buffer = malloc(page);
    int fd = open("/disk/paged", O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (buffer == NULL || fd < 0)
        return 3;
    for (size_t i = 0; i < pages; ++i) {
        memset(buffer, (int)(i % 251 + 1), page);
        if (write(fd, buffer, page) != (ssize_t)page)
            return 4;
    }
    free(buffer);
    if (close(fd) != 0)
        return 5;
    int resume[2], answer[2];
    if (pipe(resume) != 0 || pipe(answer) != 0)
        return 6;
    pid_t parent = fork();
    if (parent < 0)
        return 7;
    if (parent == 0) {
        close(resume[1]);
        close(answer[0]);
        fd = open("/disk/paged", O_RDONLY);
        unsigned char *bytes = mmap(NULL, pages * page, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE, fd, 0);
        close(fd);
        if (bytes == MAP_FAILED || bytes[0] != 1)
            _exit(8);
        bytes[0] = 222;
        pid_t child = fork();
        if (child < 0)
            _exit(9);
        if (child != 0) {
            /* This page was absent at fork; the child must still see the
             * file's byte even if the parent touches and changes it first. */
            bytes[200 * page] = 223;
            _exit(0);
        }
        char go;
        if (read(resume[0], &go, 1) != 1)
            _exit(10);
        int error = bytes[0] != 222 ? 11 : 0;
        for (size_t i = 1; error == 0 && i < pages; ++i)
            if (bytes[i * page] != (unsigned char)(i % 251 + 1) ||
                bytes[(i + 1) * page - 1] != (unsigned char)(i % 251 + 1))
                error = 12;
        bytes[200 * page] = 224;
        fd = open("/disk/paged", O_RDONLY);
        unsigned char original = 0;
        if (pread(fd, &original, 1, (off_t)(200 * page)) != 1 ||
            original != 201)
            error = 13;
        close(fd);
        if (munmap(bytes, pages * page) != 0)
            error = 14;
        if (write(answer[1], &error, sizeof(error)) != sizeof(error))
            _exit(15);
        _exit(error);
    }
    close(resume[0]);
    close(answer[1]);
    int status = 0;
    if (waitpid(parent, &status, 0) != parent || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return 16;
    if (write(resume[1], "x", 1) != 1)
        return 17;
    close(resume[1]);
    int error = 0;
    if (read(answer[0], &error, sizeof(error)) != sizeof(error))
        return 18;
    close(answer[0]);
    return error;
}

static int check_file_paths(void) {
    mkdir("/tmp", 01777);
    struct stat info;
    const char *missing = "/tmp/missing-parent/child";
    if (open(missing, O_CREAT | O_WRONLY, 0600) != -1 || errno != ENOENT ||
        stat("/tmp/missing-parent", &info) != -1 || errno != ENOENT)
        return 1;
    if (mkdir(missing, 0700) != -1 || errno != ENOENT ||
        stat("/tmp/missing-parent", &info) != -1 || errno != ENOENT)
        return 2;
    if (mkfifo(missing, 0600) != -1 || errno != ENOENT ||
        symlink("target", missing) != -1 || errno != ENOENT ||
        stat("/tmp/missing-parent", &info) != -1 || errno != ENOENT)
        return 3;
    int fd = open("/tmp/path-source", O_CREAT | O_WRONLY, 0600);
    if (fd < 0 || write(fd, "keep", 4) != 4 || close(fd) != 0)
        return 4;
    if (link("/tmp/path-source", missing) != -1 || errno != ENOENT ||
        rename("/tmp/path-source", missing) != -1 || errno != ENOENT ||
        stat("/tmp/path-source", &info) != 0 || info.st_size != 4 ||
        stat("/tmp/missing-parent", &info) != -1 || errno != ENOENT)
        return 5;
    if (symlink("/tmp/missing-parent", "/tmp/path-link") != 0 ||
        open("/tmp/path-link/child", O_CREAT | O_WRONLY, 0600) != -1 ||
        errno != ENOENT || stat("/tmp/missing-parent", &info) != -1 ||
        errno != ENOENT)
        return 6;
    if (open("/tmp/missing-parent/../child", O_CREAT | O_WRONLY, 0600) != -1 ||
        errno != ENOENT || stat("/tmp/missing-parent", &info) != -1 ||
        errno != ENOENT)
        return 7;
    if (mkdir("/tmp/missing-parent/", 0700) != 0 ||
        stat("/tmp/missing-parent", &info) != 0 || !S_ISDIR(info.st_mode))
        return 8;
    fd = open(missing, O_CREAT | O_WRONLY, 0600);
    if (fd < 0 || close(fd) != 0)
        return 9;
    unlink(missing);
    unlink("/tmp/path-source");
    unlink("/tmp/path-link");
    rmdir("/tmp/missing-parent");
    return 0;
}

static int check_record_locks(void) {
    mkdir("/tmp", 01777);
    int fd = open("/tmp/record-lock", O_CREAT | O_RDWR | O_TRUNC, 0600);
    int alias = fcntl(fd, F_DUPFD_CLOEXEC, 256), ready[2], resume[2];
    if (fd < 0 || alias < 256 || fcntl(alias, F_GETFD) != FD_CLOEXEC ||
        ftruncate(fd, 128) != 0 || pipe(ready) != 0 || pipe(resume) != 0)
        return 1;
    struct flock lock = {
        .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 10, .l_len = 30};
    if (fcntl(fd, F_SETLK, &lock) != 0)
        return 2;
    lock.l_type = F_UNLCK;
    lock.l_start = 20;
    lock.l_len = 10;
    if (fcntl(alias, F_SETLK, &lock) != 0)
        return 3;
    pid_t child = fork();
    if (child < 0)
        return 4;
    if (child == 0) {
        close(ready[0]);
        close(resume[1]);
        int error = 0;
        struct flock query = {
            .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 10, .l_len = 1};
        if (fcntl(fd, F_GETLK, &query) != 0 || query.l_type != F_WRLCK ||
            query.l_pid != getppid() || query.l_start != 10 ||
            query.l_len != 10)
            error = 5;
        query = (struct flock){.l_type = F_WRLCK,
                               .l_whence = SEEK_SET,
                               .l_start = 20,
                               .l_len = 10};
        if (fcntl(fd, F_SETLK, &query) != 0)
            error = 6;
        query.l_start = 35;
        query.l_len = 1;
        if (fcntl(fd, F_SETLK, &query) != -1 || errno != EAGAIN)
            error = 7;
        if (write(ready[1], &error, sizeof(error)) != sizeof(error))
            _exit(8);
        char byte;
        if (read(resume[0], &byte, 1) != 1)
            _exit(9);
        /* Closing any parent alias releases both of its remaining ranges. */
        query = (struct flock){.l_type = F_WRLCK, .l_whence = SEEK_SET};
        if (fcntl(fd, F_SETLK, &query) != 0)
            error = 10;
        if (write(ready[1], &error, sizeof(error)) != sizeof(error))
            _exit(11);
        _exit(error);
    }
    close(ready[1]);
    close(resume[0]);
    int error = 0;
    if (read(ready[0], &error, sizeof(error)) != sizeof(error) || error != 0)
        return error != 0 ? error : 12;
    if (close(alias) != 0 || write(resume[1], "x", 1) != 1 ||
        read(ready[0], &error, sizeof(error)) != sizeof(error))
        return 13;
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 || error != 0)
        return error != 0 ? error : 14;
    /* Child locks die with it; a backward SEEK_END range normalizes correctly.
     */
    lock = (struct flock){
        .l_type = F_WRLCK, .l_whence = SEEK_END, .l_start = 0, .l_len = -128};
    if (fcntl(fd, F_SETLK, &lock) != 0)
        return 15;
    int readonly = open("/tmp/record-lock", O_RDONLY);
    if (readonly < 0 || fcntl(readonly, F_SETLK, &lock) != -1 || errno != EBADF)
        return 16;
    close(readonly);
    lock = (struct flock){.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fcntl(fd, F_SETLK, &lock) != 0)
        return 17;
    close(ready[0]);
    close(resume[1]);
    if (pipe(ready) != 0)
        return 18;
    child = fork();
    if (child < 0)
        return 19;
    if (child == 0) {
        close(ready[0]);
        if (write(ready[1], "x", 1) != 1)
            _exit(20);
        int result = fcntl(fd, F_SETLKW, &lock);
        if (result != 0)
            printf("libc: blocking record lock result=%d errno=%d\n", result,
                   errno);
        _exit(result == 0 ? 0 : 21);
    }
    close(ready[1]);
    char byte;
    if (read(ready[0], &byte, 1) != 1 || usleep(50000) != 0)
        return 22;
    lock.l_type = F_UNLCK;
    int unlocked = fcntl(fd, F_SETLK, &lock);
    pid_t waited = waitpid(child, &status, 0);
    if (unlocked != 0 || waited != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        printf("libc: record wait unlock=%d wait=%d status=%#x\n", unlocked,
               waited, status);
        return 23;
    }
    close(fd);
    close(ready[0]);
    fd = open("/tmp/record-lock", O_RDWR);
    alias = dup(fd);
    int other = open("/tmp/record-lock", O_RDWR);
    lock = (struct flock){.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fd < 0 || alias < 0 || other < 0 || fcntl(fd, F_OFD_SETLKW, &lock))
        return 24;
    struct flock query = lock;
    if (fcntl(other, F_OFD_GETLK, &query) || query.l_type != F_WRLCK ||
        query.l_pid != -1)
        return 25;
    if (fcntl(other, F_OFD_SETLK, &lock) != -1 || errno != EAGAIN ||
        fcntl(other, F_SETLK, &lock) != -1 || errno != EAGAIN)
        return 26;
    child = fork();
    if (child < 0)
        return 27;
    if (child == 0)
        _exit(fcntl(alias, F_OFD_SETLK, &lock) == 0 ? 0 : 28);
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 || close(fd))
        return 29;
    if (fcntl(other, F_OFD_SETLK, &lock) != -1 || errno != EAGAIN ||
        close(alias) || fcntl(other, F_OFD_SETLK, &lock) || close(other))
        return 30;
    unlink("/tmp/record-lock");
    return 0;
}

/* Each stage below is one of the checks this program can be asked for by name:
 * the mode that runs one and the mode that runs all share one table. */
static int stage_file_paths(void) {
    int error = check_file_paths();
    if (error != 0) {
        printf("libc: file paths stage=%d errno=%d\n", error, errno);
        return error;
    }
    puts("libc: creation rejects missing parents and preserves paths passed");
    return 0;
}

static int stage_record_locks(void) {
    int error = check_record_locks();
    if (error != 0) {
        printf("libc: record locks stage=%d errno=%d\n", error, errno);
        return error;
    }
    puts("libc: record lock conflicts, ranges, fork and close passed");
    return 0;
}

static int stage_segment_bases(void) {
    int error = check_segment_bases();
    if (error != 0) {
        printf("libc: segment bases stage=%d errno=%d\n", error, errno);
        return error;
    }
    puts("libc: GS access, scheduling, signals and fork passed");
    return 0;
}

static int stage_jit_memory(void) {
    int error = check_jit_memory();
    if (error != 0) {
        printf("libc: JIT memory stage=%d errno=%d\n", error, errno);
        return error;
    }
    puts("libc: JIT execution, permission transitions and fork isolation "
         "passed");
    return 0;
}

static int stage_signal_stack(void) {
    int error = check_signal_stack();
    if (error != 0) {
        printf("libc: alternate signal stack stage=%d handler=%d errno=%d\n",
               error, signal_stack_error, errno);
        return error;
    }
#if defined(__x86_64__)
    struct sigaction illegal = {.sa_sigaction = illegal_instruction,
                                .sa_flags = SA_SIGINFO};
    struct sigaction previous;
    sigemptyset(&illegal.sa_mask);
    if (sigaction(SIGILL, &illegal, &previous) != 0)
        return 1;
    __asm__ volatile("ud2");
    if (sigaction(SIGILL, &previous, NULL) != 0 || !synchronous_signal)
        return 1;
#endif
    puts("libc: alternate signal stack, nesting and inheritance passed");
    return 0;
}

static void *fault_worker(void *address) { return *(void *volatile *)address; }

static int check_worker_fault(void) {
    pid_t child = fork();
    if (child < 0)
        return 1;
    if (child == 0) {
        void *address = mmap(NULL, (size_t)sysconf(_SC_PAGESIZE), PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        pthread_t worker;
        if (address == MAP_FAILED ||
            pthread_create(&worker, NULL, fault_worker, address) != 0)
            _exit(2);
        sleep(3);
        _exit(3);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
                   WTERMSIG(status) == SIGSEGV
               ? 0
               : 4;
}

static int stage_supervision(void) {
    int error = check_waitid();
    if (error == 0) {
        error = check_worker_fault();
        if (error != 0)
            fprintf(stderr,
                    "libc: worker fault did not terminate the process\n");
    }
    if (error == 0)
        error = check_named_sockets();
    if (error == 0)
        error = check_datagram_sockets();
    if (error == 0)
        error = check_uevents();
    if (error != 0) {
        fprintf(stderr, "libc: supervision stage=%d errno=%d\n", error, errno);
        return error;
    }
    puts("libc: child supervision and credentials passed");
    return 0;
}

static int stage_thread_stacks(void) {
    int error = check_thread_stacks();
    if (error != 0) {
        printf("libc: thread stacks stage=%d errno=%d\n", error, errno);
        return error;
    }
    puts("libc: initial, pthread and custom stacks across fork passed");
    return 0;
}

static int check_eventfd_rights(void) {
    int pair[2], original = eventfd(17, EFD_NONBLOCK),
                 semaphore = eventfd(3, EFD_SEMAPHORE | EFD_NONBLOCK);
    if (original < 0 || semaphore < 0 ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 1180;
    char byte = 'e';
    struct iovec vector = {&byte, 1};
    union message_control control;
    int sent[2] = {original, semaphore};
    message_rights(&control, sent, 2);
    struct msghdr message = {.msg_iov = &vector,
                             .msg_iovlen = 1,
                             .msg_control = control.space,
                             .msg_controllen = CMSG_SPACE(sizeof(sent))};
    if (sendmsg(pair[0], &message, 0) != 1 || close(original) != 0 ||
        close(semaphore) != 0)
        return 1181;
    memset(&control, 0, sizeof(control));
    message.msg_controllen = sizeof(control);
    if (recvmsg(pair[1], &message, MSG_CMSG_CLOEXEC) != 1 ||
        (message.msg_flags & MSG_CTRUNC))
        return 1182;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
    int received[2];
    if (cmsg == NULL || cmsg->cmsg_level != SOL_SOCKET ||
        cmsg->cmsg_type != SCM_RIGHTS ||
        cmsg->cmsg_len != CMSG_LEN(sizeof(received)))
        return 1183;
    memcpy(received, CMSG_DATA(cmsg), sizeof(received));
    uint64_t value;
    if (!(fcntl(received[0], F_GETFD) & FD_CLOEXEC) ||
        !(fcntl(received[1], F_GETFD) & FD_CLOEXEC) ||
        eventfd_read(received[1], &value) != 0 || value != 1 ||
        eventfd_read(received[1], &value) != 0 || value != 1 ||
        fcntl(received[0], F_SETFD, 0) != 0)
        return 1184;
    pid_t child = fork();
    if (child < 0)
        return 1185;
    if (child == 0) {
        char inherited[24], closed[24];
        snprintf(inherited, sizeof(inherited), "%d", received[0]);
        snprintf(closed, sizeof(closed), "%d", received[1]);
        execl("/proc/self/exe", "/proc/self/exe", "eventfd-exec-check",
              inherited, closed, (char *)NULL);
        _exit(1);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 ||
        (fcntl(received[0], F_GETFL) & O_NONBLOCK) != 0 ||
        eventfd_read(received[0], &value) != 0 || value != 42 ||
        eventfd_read(received[1], &value) != 0 || value != 1)
        return 1186;
    if (close(received[0]) || close(received[1]) || close(pair[0]) ||
        close(pair[1]))
        return 1187;
    /* Exceed the old libc-only eventfd table and exercise mapping cleanup. */
    int *many = calloc(80, sizeof(*many));
    if (many == NULL)
        return 1188;
    for (size_t i = 0; i < 80; ++i) {
        many[i] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (many[i] < 0 || eventfd_write(many[i], i + 1) != 0)
            return 1188;
    }
    for (size_t i = 0; i < 80; ++i)
        if (eventfd_read(many[i], &value) != 0 || value != i + 1 ||
            close(many[i]))
            return 1189;
    free(many);
    puts("libc: eventfd SCM_RIGHTS, exec inheritance and dynamic allocation "
         "passed");
    return 0;
}

static int stage_unix_messages(void) {
    int error = check_async_io();
    if (error == 0)
        error = check_messages();
    if (error == 0)
        error = check_discarded_rights(false);
    if (error == 0)
        error = check_discarded_rights(true);
    if (error == 0)
        error = check_memfd_namespace();
    if (error == 0)
        error = check_eventfd_rights();
    if (error != 0) {
        fprintf(stderr, "libc: Unix messages stage=%d errno=%d\n", error,
                errno);
        return error;
    }
    puts("libc: partial SCM_RIGHTS and anonymous inode namespaces passed");
    return 0;
}

/* The order here is the order the markers appear in, which is what the merged
 * check's verifier reads back out of the console. */
static int (*const stage_table[])(void) = {
    stage_file_paths,    stage_record_locks,  stage_segment_bases,
    stage_jit_memory,    stage_signal_stack,  stage_supervision,
    stage_thread_stacks, stage_unix_messages, check_poll_cache,
};

static int check_proc_root(void) {
    char path[64], target[64];
    snprintf(path, sizeof(path), "/proc/%d/root", (int)getpid());
    ssize_t length = readlink(path, target, sizeof(target));
    if (length != 1 || target[0] != '/')
        return 1;
    int root = open("/proc/self/root", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat actual, expected;
    int result =
        root < 0 || fstat(root, &actual) != 0 || stat("/", &expected) != 0 ||
        actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino;
    if (root >= 0)
        close(root);
    return result;
}

static int check_scheduler_policy(void) {
    struct sched_param original, realtime = {.sched_priority = 10};
    if (sched_get_priority_min(SCHED_FIFO) != 1 ||
        sched_get_priority_max(SCHED_FIFO) != 99 ||
        sched_get_priority_min(SCHED_RR) != 1 ||
        sched_get_priority_max(SCHED_RR) != 99)
        return 6;
    int policy = sched_getscheduler(0);
    if (policy < 0 || sched_getparam(0, &original) != 0)
        return 1;
    struct rlimit limit;
    if (getrlimit(RLIMIT_RTPRIO, &limit) != 0)
        return 2;
    if (geteuid() != 0 && limit.rlim_cur < (rlim_t)realtime.sched_priority)
        return 0;
    if (sched_setscheduler(0, SCHED_FIFO, &realtime) != 0)
        return 3;
    if (sched_getscheduler(0) != SCHED_FIFO ||
        sched_getparam(0, &realtime) != 0 || realtime.sched_priority != 10) {
        struct sched_param normal = {.sched_priority = 0};
        (void)sched_setscheduler(0, policy, &normal);
        return 4;
    }
    if (sched_setscheduler(0, SCHED_RR, &realtime) != 0 ||
        sched_getscheduler(0) != SCHED_RR) {
        struct sched_param normal = {.sched_priority = 0};
        (void)sched_setscheduler(0, policy, &normal);
        return 7;
    }
    struct sched_param normal = {.sched_priority = 0};
    if (sched_setscheduler(0, policy, &normal) != 0 ||
        sched_getscheduler(0) != policy)
        return 5;
    return 0;
}

int main(int count, char **arguments) {
    if (count == 4 && strcmp(arguments[1], "eventfd-exec-check") == 0) {
        int inherited = atoi(arguments[2]), closed = atoi(arguments[3]);
        uint64_t value;
        if (fcntl(closed, F_GETFD) != -1 || errno != EBADF ||
            !(fcntl(inherited, F_GETFL) & O_NONBLOCK) ||
            eventfd_read(inherited, &value) != 0 || value != 17 ||
            fcntl(inherited, F_SETFL, 0) != 0 ||
            eventfd_write(inherited, 42) != 0)
            return 1;
        return 0;
    }
    if (count == 2 && strcmp(arguments[1], "file-paths-check") == 0) {
        return stage_file_paths();
    }
    if (count == 2 && strcmp(arguments[1], "record-lock-check") == 0) {
        return stage_record_locks();
    }
    if (count == 2 && strcmp(arguments[1], "paged-fork-check") == 0) {
        int error = check_paged_fork();
        if (error != 0) {
            printf("libc: paged fork stage=%d errno=%d\n", error, errno);
            return error;
        }
        puts("libc: lazy file pages, fork isolation and parent exit passed");
        return 0;
    }
    if (count == 2 && strcmp(arguments[1], "segment-bases-check") == 0) {
        return stage_segment_bases();
    }
    if (count == 2 && strcmp(arguments[1], "jit-memory-check") == 0) {
        return stage_jit_memory();
    }
    if (count == 2 && strcmp(arguments[1], "signal-workers-check") == 0) {
        int error = check_signal_workers();
        if (error == 0)
            error = check_signals();
        if (error != 0) {
            printf("libc: signal workers stage=%d errno=%d\n", error, errno);
            return error;
        }
        puts("libc: concurrent signal workers and job control passed");
        return 0;
    }
    if (count == 2 && strcmp(arguments[1], "signal-stack-check") == 0) {
        return stage_signal_stack();
    }
    if (count == 2 && strcmp(arguments[1], "thread-stacks-check") == 0) {
        return stage_thread_stacks();
    }
    if (count == 2 && strcmp(arguments[1], "unix-messages-check") == 0) {
        return stage_unix_messages();
    }
    if (count == 2 && strcmp(arguments[1], "stages-check") == 0) {
        for (size_t stage = 0;
             stage < sizeof(stage_table) / sizeof(stage_table[0]); ++stage) {
            int error = stage_table[stage]();
            if (error != 0)
                return error;
        }
        puts("libc: every libc stage passed");
        return 0;
    }
    if (count == 2 && strcmp(arguments[1], "shared-file-check") == 0) {
        int error = check_shared_file();
        if (error != 0)
            fprintf(stderr, "libc: shared file stage=%d errno=%d\n", error,
                    errno);
        else
            puts("libc: shared tmpfs mappings and read-only access passed");
        return error != 0;
    }
    if (count == 2 && strcmp(arguments[1], "uevent-check") == 0) {
        int error = check_uevents();
        if (error != 0) {
            fprintf(stderr, "libc: uevent stage=%d errno=%d\n", error, errno);
            return error;
        }
        puts("libc: netlink uevents, source addresses and credentials passed");
        return 0;
    }
    if (count == 2 && strcmp(arguments[1], "supervision-check") == 0) {
        int error = check_waitid();
        if (error == 0)
            error = check_named_sockets();
        if (error == 0)
            error = check_datagram_sockets();
        if (error == 0)
            error = check_uevents();
        if (error != 0) {
            fprintf(stderr, "libc: supervision stage=%d errno=%d\n", error,
                    errno);
            return error;
        }
        puts("libc: child supervision and credentials passed");
        return 0;
    }
    if (count == 2 && strcmp(arguments[1], "file-times-check") == 0) {
        int error = check_file_times();
        if (error != 0)
            return error;
        puts("libc: utime and utimes passed");
        return 0;
    }
    const void *random = (const void *)getauxval(AT_RANDOM);
    uintptr_t guard;
    unsigned char first[32], second[32];
    if (random == NULL || getentropy(first, sizeof(first)) != 0 ||
        getentropy(second, sizeof(second)) != 0 ||
        memcmp(first, second, sizeof(first)) == 0)
        return 33;
    memcpy(&guard, random, sizeof(guard));
    guard &= ~(uintptr_t)0xff;
    if (guard != stack_guard())
        return 34;
    const struct aether_bootstrap *bootstrap =
        (const void *)getauxval(AETHER_AT_BOOTSTRAP);
    if (bootstrap == NULL || bootstrap->management != 0)
        return 35;
    if (bootstrap->posix == 0) {
        if (initialized != 7 || open("/etc/aether/boot.conf", O_RDONLY) != -1 ||
            errno != ENOSYS || fork() != -1 || errno != ENOSYS)
            return 35;
        const char message[] = "libc: pthread/TLS/malloc without POSIX passed";
        return aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
    }
    int concurrent_error = check_concurrent_calls();
    if (concurrent_error != 0) {
        char failure[112];
        int length = snprintf(
            failure, sizeof(failure),
            "libc: a blocked call held up its process stage=%d "
            "elapsed=%llu us",
            concurrent_error, (unsigned long long)(concurrent_elapsed / 1000));
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return concurrent_error;
    }
    if (count == 2 && strcmp(arguments[1], "clone-check") == 0) {
        int error = check_fork();
        if (error == 0)
            error = check_clone();
        if (error != 0) {
            char failure[64];
            int length =
                snprintf(failure, sizeof(failure),
                         "libc: fork/clone stage=%d errno=%d", error, errno);
            (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
            return error;
        }
        const char passed[] = "libc: fork, clone and clone3 passed";
        return aether_log_print(AETHER_LOG_INFO, passed, sizeof(passed) - 1);
    }
    if (count >= 1 && strcmp(arguments[0], "/tests/stdio.elf") == 0)
        return check_standard_streams(count, arguments);
    if (count == 1 && strcmp(arguments[0], "pipe-copy") == 0)
        return pipe_copy();
    if (count >= 1 && strcmp(arguments[0], "job-exec") == 0)
        return job_exec(count, arguments);
    if (count == 4 && strcmp(arguments[0], "fork-exec") == 0) {
        int alias = atoi(arguments[1]), file = atoi(arguments[2]);
        struct sigaction action;
        sigset_t mask, pending;
        return initialized == 7 && getpid() == atoi(arguments[3]) &&
                       sigaction(SIGUSR1, NULL, &action) == 0 &&
                       action.sa_handler == SIG_DFL &&
                       pthread_sigmask(SIG_SETMASK, NULL, &mask) == 0 &&
                       sigismember(&mask, SIGUSR1) == 1 &&
                       sigpending(&pending) == 0 &&
                       sigismember(&pending, SIGUSR1) == 1 &&
                       fcntl(file, F_GETFD) == -1 && errno == EBADF &&
                       fcntl(alias, F_GETFD) == 0 &&
                       lseek(alias, 0, SEEK_CUR) == 8 && close(alias) == 0
                   ? 61
                   : 59;
    }
    if (count != 3 || strcmp(arguments[0], "custom-name") != 0 ||
        (strcmp(arguments[1], "startup") != 0 &&
         strcmp(arguments[1], "after-libc") != 0) ||
        strcmp(arguments[2], "last") != 0 || getenv("CHECK") == NULL ||
        strcmp(getenv("CHECK"), "keep") != 0 || initialized != 7)
        return 1;
    if ((uintptr_t)arguments[1] !=
            (uintptr_t)arguments[0] + strlen(arguments[0]) + 1 ||
        (uintptr_t)arguments[2] !=
            (uintptr_t)arguments[1] + strlen(arguments[1]) + 1 ||
        (uintptr_t)getenv("CHECK") !=
            (uintptr_t)arguments[2] + strlen(arguments[2]) + sizeof("CHECK="))
        return 1;
    if (strcmp(arguments[1], "after-libc") == 0) {
        char path[64], data[4];
        if (getenv("PID") == NULL ||
            getpid() != strtol(getenv("PID"), NULL, 10) ||
            fcntl(8, F_GETFD) != -1 || errno != EBADF ||
            fcntl(9, F_GETFD) != 0 || lseek(9, 0, SEEK_CUR) != 18)
            return 17;
        if (getcwd(path, sizeof(path)) == NULL ||
            strcmp(path, "/etc/aether") != 0 ||
            pread(10, data, sizeof(data), 0) != sizeof(data) ||
            memcmp(data, "bus ", sizeof(data)) != 0)
            return 20;
        return 42;
    }
    /* Three surfaces that nothing else in this image reaches: the syscall
     * dispatcher, the message catalogue calls and the Ethernet address
     * conversions. */
    errno = 0;
    if (syscall(0x7ffffffeL) != -1 || errno != ENOSYS)
        return 36;
    errno = 0;
    if (syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                RB_DISABLE_CAD, 0) != -1 ||
        errno != EPERM)
        return 39;
    errno = 0;
    if (syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                LINUX_REBOOT_CMD_RESTART2, 0) != -1 ||
        errno != EINVAL)
        return 39;
    errno = 0;
    if (syscall(SYS_reboot, 0, LINUX_REBOOT_MAGIC2, RB_AUTOBOOT, 0) != -1 ||
        errno != EINVAL)
        return 39;
    {
        long page_size = sysconf(_SC_PAGESIZE);
        long physical = sysconf(_SC_PHYS_PAGES);
        long available = sysconf(_SC_AVPHYS_PAGES);
        if (page_size <= 0 || physical <= 0 || available <= 0 ||
            available > physical || page_size != AETHER_PAGE_SIZE)
            return 40;
    }
    if (strcmp(gettext("plain"), "plain") != 0 ||
        strcmp(dgettext("domain", "plain"), "plain") != 0 ||
        strcmp(textdomain("aether"), "aether") != 0 ||
        strcmp(ngettext("%d byte", "%d bytes", 1), "%d byte") != 0 ||
        strcmp(ngettext("%d byte", "%d bytes", 0), "%d bytes") != 0)
        return 37;
    struct ether_addr address;
    char notation[18];
    const unsigned char octets[6] = {0x00, 0x0b, 0xaa, 0x01, 0xfe, 0xff};
    memcpy(address.ether_addr_octet, octets, sizeof(octets));
    struct ether_addr *parsed = ether_aton("00:0B:aa:1:fe:FF");
    if (strcmp(ether_ntoa_r(&address, notation), "0:b:aa:1:fe:ff") != 0 ||
        parsed == NULL ||
        memcmp(parsed->ether_addr_octet, octets, sizeof(octets)) != 0 ||
        ether_aton("00:0B:aa:1:fe") != NULL ||
        ether_aton("00:0B:aa:1:fe:g") != NULL ||
        ether_aton("gg:0B:aa:1:fe:ff") != NULL)
        return 38;

    int scheduler_error = check_scheduler_policy();
    if (scheduler_error != 0) {
        printf("libc: real-time scheduler stage=%d errno=%d\n", scheduler_error,
               errno);
        return scheduler_error;
    }
    if (check_proc_root() != 0) {
        printf("libc: proc root link failed, errno=%d\n", errno);
        return 1;
    }
    int console_error = check_console();
    if (console_error != 0) {
        char failure[64];
        int length =
            snprintf(failure, sizeof(failure), "console: stage=%d errno=%d",
                     console_error, errno);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return console_error;
    }
    int memfd_error = check_memfd();
    if (memfd_error != 0) {
        char failure[48];
        int length =
            snprintf(failure, sizeof(failure),
                     "memfd: growth and mappings stage=%d", memfd_error);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return memfd_error;
    }
    int pipe_error = check_pipes();
    if (pipe_error == 0)
        pipe_error = check_poll();
    if (pipe_error == 0)
        pipe_error = check_epoll();
    if (pipe_error == 0)
        pipe_error = check_eventfd();
    if (pipe_error == 0)
        pipe_error = check_eventfd_rights();
    if (pipe_error == 0)
        pipe_error = check_timerfd();
    if (pipe_error == 0)
        pipe_error = check_noexec();
    if (pipe_error == 0)
        pipe_error = check_cgroup();
    if (pipe_error == 0)
        pipe_error = check_mount_by_descriptor();
    if (pipe_error == 0)
        pipe_error = check_mount_notifications();
    if (pipe_error == 0)
        pipe_error = check_mount_context();
    if (pipe_error == 0)
        pipe_error = check_random();
    if (pipe_error == 0)
        pipe_error = check_truncate();
    if (pipe_error == 0)
        pipe_error = check_file_times();
    if (pipe_error == 0)
        pipe_error = check_socketpair();
    if (pipe_error == 0)
        pipe_error = check_messages();
    if (pipe_error == 0)
        pipe_error = check_named_sockets();
    if (pipe_error == 0)
        pipe_error = check_datagram_sockets();
    if (pipe_error == 0)
        pipe_error = check_uevents();
    if (pipe_error == 0)
        pipe_error = check_cancelled_io();
    if (pipe_error == 0)
        pipe_error = check_signals();
    if (pipe_error == 0)
        pipe_error = check_job_control();
    if (pipe_error != 0) {
        char failure[80];
        int length = snprintf(failure, sizeof(failure),
                              "libc I/O and signals: stage=%d errno=%d",
                              pipe_error, errno);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return pipe_error;
    }
    int fork_error = check_fork();
    if (fork_error != 0) {
        char failure[80];
        int length =
            snprintf(failure, sizeof(failure), "libc fork: stage=%d errno=%d",
                     fork_error, errno);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return fork_error;
    }
    int futex_error = check_raw_futex();
    if (futex_error != 0)
        return futex_error;
    int clone_error = check_clone();
    if (clone_error != 0) {
        char failure[80];
        int length = snprintf(failure, sizeof(failure),
                              "clone: stage=%d errno=%d", clone_error, errno);
        (void)aether_log_print(AETHER_LOG_ERROR, failure, (size_t)length);
        return clone_error;
    }
    for (size_t index = 0; index < sizeof(zero_tls); ++index) {
        if (zero_tls[index] != 0)
            return 2;
        zero_tls[index] = (uint8_t)index;
    }
    initialized_tls += 1;
    errno = ERANGE;
    if (initialized_tls != UINT64_C(0x13579be0) || errno != ERANGE ||
        zero_tls[63] != 63)
        return 3;
    uint8_t *memory = calloc(8192, 1);
    if (memory == NULL)
        return 4;
    for (size_t index = 0; index < 8192; ++index) {
        if (memory[index] != 0)
            return 5;
        memory[index] = (uint8_t)index;
    }
    uint8_t *grown = realloc(memory, 131072);
    if (grown == NULL) {
        free(memory);
        return 6;
    }
    for (size_t index = 0; index < 8192; ++index) {
        if (grown[index] != (uint8_t)index)
            return 7;
    }
    free(grown);
    volatile double angle = 0.5;
    double value = sin(angle);
    if (value < 0.4794255385 || value > 0.4794255387)
        return 8;
    char buffer[64];
    if (snprintf(buffer, sizeof(buffer), "%s:%d:%.2f", "libc", 42, value) !=
            12 ||
        strcmp(buffer, "libc:42:0.48") != 0)
        return 9;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec < 0 ||
        now.tv_nsec < 0 || now.tv_nsec >= 1000000000)
        return 10;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0 || now.tv_sec < 1000000000 ||
        now.tv_nsec < 0 || now.tv_nsec >= 1000000000)
        return 11;
    struct timespec wall_start = now, mono_start, mono_end;
    if (clock_gettime(CLOCK_MONOTONIC, &mono_start) != 0)
        return 11;
    struct timespec delay = {.tv_nsec = 20000000}, remaining;
    while (nanosleep(&delay, &remaining) != 0) {
        if (errno != EINTR)
            return 11;
        delay = remaining;
    }
    if (clock_gettime(CLOCK_REALTIME, &now) != 0 ||
        clock_gettime(CLOCK_MONOTONIC, &mono_end) != 0)
        return 11;
    int64_t wall_elapsed =
        (now.tv_sec - wall_start.tv_sec) * INT64_C(1000000000) + now.tv_nsec -
        wall_start.tv_nsec;
    int64_t mono_elapsed =
        (mono_end.tv_sec - mono_start.tv_sec) * INT64_C(1000000000) +
        mono_end.tv_nsec - mono_start.tv_nsec;
    if (wall_elapsed < 20000000 ||
        llabs(wall_elapsed - mono_elapsed) > 10000000)
        return 11;
    pid_t process = getpid();
    if (process <= 0 || getppid() <= 0 || getppid() == process ||
        getpgrp() <= 0)
        return 12;
    int duplicate = fcntl(7, F_DUPFD_CLOEXEC, 8);
    if (duplicate < 8 || fcntl(duplicate, F_GETFD) != FD_CLOEXEC ||
        (fcntl(duplicate, F_GETFL) & O_ACCMODE) != O_RDONLY ||
        lseek(duplicate, 0, SEEK_CUR) != 18 || close(duplicate) != 0)
        return 13;
    mode_t old = umask(027);
    if (umask(old) != 027)
        return 14;
    if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD)
        return 15;
    char *empty[] = {NULL};
    if (execve("/does-not-exist", arguments, empty) != -1 || errno != ENOENT ||
        getpid() != process)
        return 16;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        return 28;
    size_t page = (size_t)page_size;
    unsigned char *mapping =
        mmap(NULL, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char resident[3] = {0};
    if (mapping == MAP_FAILED ||
        mincore(mapping, 2 * page + 1, resident) != 0 || resident[0] != 1 ||
        resident[1] != 1 || resident[2] != 1 ||
        mincore(mapping + 1, page, resident) != -1 || errno != EINVAL ||
        mincore(mapping, page, NULL) != -1 || errno != EFAULT ||
        mincore(mapping, 0, NULL) != -1 || errno != EINVAL ||
        mprotect(mapping, 3 * page, PROT_READ | PROT_WRITE) != 0)
        return 28;
    mapping[0] = 0x35;
    mapping[2 * page] = 0x72;
    if (mlock(mapping + 1, 2 * page) != 0 ||
        syscall(SYS_munlock, mapping + 1, 2 * page) != 0 ||
        munmap(mapping + page, 1) != 0 ||
        syscall(SYS_mlock, mapping + 1, 2 * page) != -1 || errno != ENOMEM ||
        munlock(mapping, 3 * page) != -1 || errno != ENOMEM ||
        syscall(SYS_mincore, mapping, 3 * page, resident) != -1 ||
        errno != ENOMEM || syscall(SYS_mincore, mapping, page, resident) != 0 ||
        mprotect(mapping, 3 * page, PROT_NONE) != -1 || errno != ENOMEM ||
        mapping[0] != 0x35 || mapping[2 * page] != 0x72)
        return 29;
    void *reused = mmap(NULL, page, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reused == MAP_FAILED || ((unsigned char *)reused)[0] != 0 ||
        mprotect(mapping, page, PROT_READ) != 0 ||
        mprotect(mapping, page, PROT_READ | PROT_WRITE) != 0 ||
        munmap(reused, page) != 0)
        return 30;
    void *repeated = mmap(NULL, page, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (repeated != reused || munmap(repeated, page) != 0 ||
        munmap(mapping, page) != 0 || munmap(mapping + 2 * page, page) != 0)
        return 30;
    char directory[64], bytes[8];
    if (getcwd(directory, sizeof(directory)) == NULL ||
        strcmp(directory, "/") != 0 || chdir("/etc/aether") != 0 ||
        getcwd(directory, sizeof(directory)) == NULL ||
        strcmp(directory, "/etc/aether") != 0)
        return 21;
    int file = open("./boot.conf", O_RDONLY | O_CLOEXEC);
    struct stat info, link_info;
    if (file < 0 || fstat(file, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < 8 || stat("boot.conf", &link_info) != 0 ||
        info.st_ino != link_info.st_ino || read(file, bytes, 4) != 4 ||
        memcmp(bytes, "bus ", 4) != 0)
        return 22;
    mapping = mmap(NULL, page, PROT_READ, MAP_PRIVATE, file, 0);
    void *libraries[270];
    for (size_t i = 0; i < 270; ++i) {
        libraries[i] = mmap(NULL, page, PROT_READ, MAP_PRIVATE, file, 0);
        if (libraries[i] == MAP_FAILED)
            return 31;
    }
    for (size_t i = 0; i < 270; ++i)
        if (memcmp(libraries[i], "bus ", 4) != 0 ||
            munmap(libraries[i], page) != 0)
            return 31;
    if (mapping == MAP_FAILED || memcmp(mapping, "bus ", 4) != 0 ||
        mapping[info.st_size] != 0 ||
        mprotect(mapping, page, PROT_READ | PROT_WRITE) != 0)
        return 31;
    mapping[0] = 'X';
    if (pread(file, bytes, 4, 0) != 4 || memcmp(bytes, "bus ", 4) != 0 ||
        munmap(mapping, page) != 0)
        return 32;
    int alias = dup(file);
    if (alias < 0 || read(alias, bytes, 4) != 4 ||
        memcmp(bytes, "/sbi", 4) != 0 || pread(file, bytes, 4, 0) != 4 ||
        memcmp(bytes, "bus ", 4) != 0 || lseek(file, 0, SEEK_CUR) != 8 ||
        lseek(alias, 0, SEEK_END) != info.st_size ||
        read(file, bytes, 1) != 0 || write(file, bytes, 1) != -1 ||
        errno != EBADF || close(alias) != 0 || close(file) != 0)
        return 23;
    FILE *stream = fopen("boot.conf", "r");
    char line[64];
    if (stream == NULL || fgets(line, sizeof(line), stream) == NULL ||
        strcmp(line, "bus /sbin/ambus.elf\n") != 0 || fclose(stream) != 0)
        return 24;
    if (stat("boot.conf/..", &info) != -1 || errno != ENOTDIR ||
        open("boot.conf", O_WRONLY) != -1 || errno != EROFS ||
        open("missing", O_RDONLY) != -1 || errno != ENOENT ||
        lstat("/tests/boot-link", &link_info) != 0 ||
        !S_ISLNK(link_info.st_mode) ||
        open("/tests/boot-link", O_RDONLY | O_NOFOLLOW) != -1 ||
        errno != ELOOP || open("/tests/loop", O_RDONLY) != -1 || errno != ELOOP)
        return 25;
    file = open(".", O_RDONLY | O_DIRECTORY);
    if (file < 0 || read(file, bytes, 1) != -1 || errno != EISDIR ||
        close(file) != 0)
        return 26;
    file = open("/tests/boot-link", O_RDONLY);
    if (file < 0 || dup2(file, 10) != 10 || close(file) != 0)
        return 27;
    char identity[32];
    if (snprintf(identity, sizeof(identity), "PID=%d", process) <= 0 ||
        fcntl(7, F_DUPFD_CLOEXEC, 8) != 8 || dup2(7, 9) != 9)
        return 18;
    char *next_arguments[] = {"custom-name", "after-libc", "last", NULL};
    char *next_environment[] = {"CHECK=keep", identity, NULL};
    (void)execve("../../tests/startup.elf", next_arguments, next_environment);
    return 19;
}
