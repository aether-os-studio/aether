#include "procfs.h"
#include "cgroupfs.h"
#include "credential.h"
#include "files.h"
#include "inotify.h"
#include "state.h"
#include <aether/format.h>
#include <aether/info.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <aether/umalloc.h>

/* What an entry is. */
enum posix_proc_kind {
    POSIX_PROC_DIRECTORY,
    POSIX_PROC_MOUNTINFO,
    POSIX_PROC_MOUNTS,
    POSIX_PROC_SELF,
    POSIX_PROC_MOUNTS_LINK,
    POSIX_PROC_CMDLINE,
    POSIX_PROC_BOOT_ID,
    POSIX_PROC_CAP_LAST_CAP,
    POSIX_PROC_OVERFLOW_ID,
    POSIX_PROC_CGROUP,
    POSIX_PROC_OOM_SCORE_ADJ,
    POSIX_PROC_NR_OPEN,
    POSIX_PROC_FILE_MAX,
    POSIX_PROC_INOTIFY_WATCH_LIMIT,
    POSIX_PROC_CPUINFO,
    POSIX_PROC_STAT,
    POSIX_PROC_HOSTNAME,
    POSIX_PROC_MEMINFO,
    POSIX_PROC_EXE,
    POSIX_PROC_ROOT,
    POSIX_PROC_STATUS,
    POSIX_PROC_TASK_DIRECTORY,
    POSIX_PROC_TASK_CHILDREN,
    POSIX_PROC_TASK_COMM,
    POSIX_PROC_TASK_STAT,
    POSIX_PROC_TASK_STATUS,
};

/* Where /proc/mounts points. */
#define PROC_MOUNTS_TARGET "self/mounts"

/* An entry that is part of the tree itself rather than of any process. */
struct posix_proc_entry {
    const char *path;
    uint32_t mode;
    enum posix_proc_kind kind;
};

static const struct posix_proc_entry proc_entries[] = {
    {.path = "", .mode = 0040755U, .kind = POSIX_PROC_DIRECTORY},
    {.path = "self", .mode = 0120777U, .kind = POSIX_PROC_SELF},
    {.path = "mounts", .mode = 0120777U, .kind = POSIX_PROC_MOUNTS_LINK},
    {.path = "cmdline", .mode = 0100444U, .kind = POSIX_PROC_CMDLINE},
    /* What the machine's memory is doing. */
    {.path = "meminfo", .mode = 0100444U, .kind = POSIX_PROC_MEMINFO},
    {.path = "cpuinfo", .mode = 0100444U, .kind = POSIX_PROC_CPUINFO},
    {.path = "sys", .mode = 0040755U, .kind = POSIX_PROC_DIRECTORY},
    {.path = "sys/kernel", .mode = 0040755U, .kind = POSIX_PROC_DIRECTORY},
    {.path = "sys/kernel/cap_last_cap",
     .mode = 0100444U,
     .kind = POSIX_PROC_CAP_LAST_CAP},
    /* The identity a namespace shows for one it has no mapping for, which is
       the pair bwrap reads before it will make a namespace at all. */
    {.path = "sys/kernel/overflowuid",
     .mode = 0100444U,
     .kind = POSIX_PROC_OVERFLOW_ID},
    {.path = "sys/kernel/overflowgid",
     .mode = 0100444U,
     .kind = POSIX_PROC_OVERFLOW_ID},
    /* The same kind of answer as the one above, about descriptors rather than
       capabilities: the most a process may have open. */
    {.path = "sys/fs", .mode = 0040755U, .kind = POSIX_PROC_DIRECTORY},
    {.path = "sys/fs/nr_open", .mode = 0100444U, .kind = POSIX_PROC_NR_OPEN},
    /* The other half of the same question, and the one a program asks first:
       `nr_open` is the most a *single* process may have open, and this is the
       most the machine will have open across every process. */
    {.path = "sys/fs/file-max", .mode = 0100444U, .kind = POSIX_PROC_FILE_MAX},
    {.path = "sys/fs/inotify", .mode = 0040755U, .kind = POSIX_PROC_DIRECTORY},
    {.path = "sys/fs/inotify/max_user_watches",
     .mode = 0100444U,
     .kind = POSIX_PROC_INOTIFY_WATCH_LIMIT},
    /* What this machine is called, which is a file a program opens rather than
       a call it makes: the name is read once at startup and watched afterwards,
       and the watching is the point -- a program that keeps a record of what
       this machine was called is waiting for it to change. */
    {.path = "sys/kernel/hostname",
     .mode = 0100444U,
     .kind = POSIX_PROC_HOSTNAME},
    /* The identity of this boot, which is a number a program reads to tell one
       boot from another. */
    {.path = "sys/kernel/random",
     .mode = 0040755U,
     .kind = POSIX_PROC_DIRECTORY},
    {.path = "sys/kernel/random/boot_id",
     .mode = 0100444U,
     .kind = POSIX_PROC_BOOT_ID},
};

#define PROC_ENTRY_COUNT (sizeof(proc_entries) / sizeof(proc_entries[0]))

/* What the root holds, in the order it is listed. */
#define PROC_ENTRY_FIRST_ENTRY 1

/* What a process has, and what it is called. */
enum posix_proc_process_entry {
    POSIX_PROC_PROCESS_DIRECTORY,
    POSIX_PROC_PROCESS_MOUNTS,
    POSIX_PROC_PROCESS_MOUNTINFO,
    POSIX_PROC_PROCESS_FD,
    POSIX_PROC_PROCESS_FDINFO,
    POSIX_PROC_PROCESS_CGROUP,
    POSIX_PROC_PROCESS_OOM_SCORE_ADJ,
    POSIX_PROC_PROCESS_STAT,
    POSIX_PROC_PROCESS_EXE,
    POSIX_PROC_PROCESS_STATUS,
    POSIX_PROC_PROCESS_TASK,
    POSIX_PROC_PROCESS_ROOT,
};
#define PROC_PROCESS_ENTRY_COUNT 12
/* What a process's directory holds, in the order it is listed. The directory
 * itself is not one of its own entries, which is why this starts after it. */
#define PROC_PROCESS_FIRST_ENTRY 1
#define PROC_PROCESS_LISTED                                                    \
    (PROC_PROCESS_ENTRY_COUNT - PROC_PROCESS_FIRST_ENTRY)

static const enum posix_proc_kind proc_process_kinds[] = {
    POSIX_PROC_DIRECTORY,     POSIX_PROC_MOUNTS,         POSIX_PROC_MOUNTINFO,
    POSIX_PROC_DIRECTORY,     POSIX_PROC_DIRECTORY,      POSIX_PROC_CGROUP,
    POSIX_PROC_OOM_SCORE_ADJ, POSIX_PROC_STAT,           POSIX_PROC_EXE,
    POSIX_PROC_STATUS,        POSIX_PROC_TASK_DIRECTORY, POSIX_PROC_ROOT};
static const char *const proc_process_names[] = {
    "",     "mounts", "mountinfo", "fd",   "fdinfo", "cgroup", "oom_score_adj",
    "stat", "exe",    "status",    "task", "root"};

enum posix_proc_task_entry {
    POSIX_PROC_TASK_ENTRY_DIRECTORY,
    POSIX_PROC_TASK_ENTRY_CHILDREN,
    POSIX_PROC_TASK_ENTRY_COMM,
    POSIX_PROC_TASK_ENTRY_STAT,
    POSIX_PROC_TASK_ENTRY_STATUS,
    POSIX_PROC_TASK_ENTRY_COUNT,
};

#define POSIX_PROC_TASK_BASE (UINT64_C(1) << 60)
#define POSIX_PROC_TASK_STRIDE UINT64_C(16)

static const enum posix_proc_kind proc_task_kinds[] = {
    POSIX_PROC_TASK_DIRECTORY, POSIX_PROC_TASK_CHILDREN, POSIX_PROC_TASK_COMM,
    POSIX_PROC_TASK_STAT, POSIX_PROC_TASK_STATUS};
static const char *const proc_task_names[] = {"", "children", "comm", "stat",
                                              "status"};

/* Whether one of a process's entries is one of the things a process has. */
static bool proc_process_listed(unsigned int entry) {
    return entry >= (unsigned int)PROC_PROCESS_FIRST_ENTRY &&
           entry < (unsigned int)PROC_PROCESS_ENTRY_COUNT;
}

/* An entry is named by what it is rather than by where it was found: a
 * process's number is part of its name, so the same directory is the same entry
 * whichever way a program reached it -- through /proc/self or through
 * /proc/<pid> -- and an open descriptor of it keeps saying the same thing after
 * the process that opened it has gone. */
static uint64_t proc_identifier(uint32_t pid, unsigned int entry) {
    return POSIX_PROC_PID_BASE | ((uint64_t)pid << POSIX_PROC_PID_BITS) | entry;
}

static bool proc_is_process(uint64_t identifier, uint32_t *pid,
                            unsigned int *entry) {
    if ((identifier & ~(POSIX_PROC_PID_OFFSET_MASK)) != POSIX_PROC_PID_BASE)
        return false;
    *pid =
        (uint32_t)((identifier >> POSIX_PROC_PID_BITS) & POSIX_PROC_PID_MASK);
    *entry = (unsigned int)(identifier & (POSIX_PROC_PID_STRIDE - 1));
    return *entry < (unsigned int)PROC_PROCESS_ENTRY_COUNT && *pid != 0;
}

/* The process a number names, or NULL when nothing answers to it. */
static const struct posix_process *proc_process_for(uint32_t pid) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        const struct posix_process *process = posix_processes[index];
        if (process != NULL && process->pid == pid)
            return process;
    }
    return NULL;
}

static bool proc_process_live(uint32_t pid) {
    return proc_process_for(pid) != NULL;
}

static uint64_t proc_task_identifier(uint32_t tid, unsigned int entry) {
    return POSIX_PROC_TASK_BASE + (uint64_t)tid * POSIX_PROC_TASK_STRIDE +
           entry;
}

static bool proc_is_task(uint64_t identifier, uint32_t *tid,
                         unsigned int *entry) {
    if (identifier < POSIX_PROC_TASK_BASE)
        return false;
    uint64_t offset = identifier - POSIX_PROC_TASK_BASE;
    uint64_t thread = offset / POSIX_PROC_TASK_STRIDE;
    unsigned int which = (unsigned int)(offset % POSIX_PROC_TASK_STRIDE);
    if (thread == 0 || thread > UINT32_MAX ||
        which >= (unsigned int)POSIX_PROC_TASK_ENTRY_COUNT)
        return false;
    *tid = (uint32_t)thread;
    *entry = which;
    return true;
}

static int proc_task_info(const struct posix_process *process, uint32_t tid,
                          struct aether_thread_info *info) {
    int64_t handle = aether_program_thread(process->thread, tid);
    if (handle < 0)
        return (int)handle;
    struct aether_thread_info ignored;
    int result = aether_thread_info((aether_handle_t)handle,
                                    info != NULL ? info : &ignored);
    int closed = aether_destroy_handle((aether_handle_t)handle);
    return result == AETHER_OK ? closed : result;
}

static int proc_task_info_at(const struct posix_process *process, size_t index,
                             struct aether_thread_info *info) {
    int64_t handle = aether_program_thread_at(process->thread, index);
    if (handle < 0)
        return (int)handle;
    int result = aether_thread_info((aether_handle_t)handle, info);
    int closed = aether_destroy_handle((aether_handle_t)handle);
    if (result != AETHER_OK)
        return result;
    return closed;
}

static struct posix_process *
proc_task_process_for(uint32_t tid, struct aether_thread_info *info) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = posix_processes[index];
        if (process != NULL && process->pid != 0 &&
            proc_task_info(process, tid, info) == AETHER_OK)
            return process;
    }
    return NULL;
}

/* One of a process's open descriptors, as a name: /proc/<pid>/fd/<n>. */
static uint64_t proc_fd_identifier(uint32_t pid, uint32_t descriptor) {
    return POSIX_PROC_FD_BASE + (uint64_t)pid * POSIX_PROC_FD_STRIDE +
           descriptor;
}

static bool proc_is_fd(uint64_t identifier, uint32_t *pid,
                       uint32_t *descriptor) {
    /* The range ends where the next one begins. */
    if (identifier < POSIX_PROC_FD_BASE || identifier >= POSIX_PROC_FDINFO_BASE)
        return false;
    uint64_t offset = identifier - POSIX_PROC_FD_BASE;
    if (offset >= (POSIX_PROC_PID_MASK + 1) * POSIX_PROC_FD_STRIDE)
        return false;
    *descriptor = (uint32_t)(offset % POSIX_PROC_FD_STRIDE);
    *pid = (uint32_t)(offset / POSIX_PROC_FD_STRIDE);
    return *pid != 0 && *descriptor < AETHER_POSIX_FD_LIMIT &&
           proc_process_live(*pid);
}

int posix_procfs_self_fd(const struct posix_process *requester,
                         uint64_t identifier, struct posix_description **file) {
    *file = NULL;
    uint32_t pid, descriptor;
    if (!proc_is_fd(identifier, &pid, &descriptor) || pid != requester->pid)
        return AETHER_OK;
    /* The caller's descriptor table is stable for the duration of its
     * request. Reopening another process's table needs an additional lifetime
     * protocol; those links retain their existing path resolution. */
    *file = requester->descriptors[descriptor].description;
    return *file != NULL ? AETHER_OK : AETHER_NOT_FOUND;
}

int posix_procfs_reopen(const struct posix_process *requester,
                        uint64_t identifier, bool socket,
                        struct posix_description **file) {
    struct posix_description *description;
    int result = posix_procfs_self_fd(requester, identifier, &description);
    *file = NULL;
    if (result != AETHER_OK || description == NULL)
        return result;
    bool eligible = socket
                        ? (description->status & AETHER_POSIX_PATH) != 0 &&
                              (description->entry.mode & 0170000U) == 0140000U
                        : description->kind == POSIX_DESCRIPTION_MEMFD ||
                              description->kind == POSIX_DESCRIPTION_PIPE;
    if (!eligible)
        return AETHER_OK;
    *file = description;
    return AETHER_OK;
}

/* The same descriptor, named under the other file about it: what the descriptor
 * is doing rather than where it leads. */
static uint64_t proc_fdinfo_identifier(uint32_t pid, uint32_t descriptor) {
    return POSIX_PROC_FDINFO_BASE + (uint64_t)pid * POSIX_PROC_FD_STRIDE +
           descriptor;
}

static bool proc_is_fdinfo(uint64_t identifier, uint32_t *pid,
                           uint32_t *descriptor) {
    if (identifier < POSIX_PROC_FDINFO_BASE)
        return false;
    uint64_t offset = identifier - POSIX_PROC_FDINFO_BASE;
    /* Reject other inode namespaces before narrowing the encoded PID. */
    if (offset >= (POSIX_PROC_PID_MASK + 1) * POSIX_PROC_FD_STRIDE)
        return false;
    *descriptor = (uint32_t)(offset % POSIX_PROC_FD_STRIDE);
    *pid = (uint32_t)(offset / POSIX_PROC_FD_STRIDE);
    return *pid != 0 && *descriptor < AETHER_POSIX_FD_LIMIT &&
           proc_process_live(*pid);
}

/* The processes there are, in the order their table holds them. */
static size_t proc_processes(uint32_t *pids, size_t limit) {
    size_t count = 0;
    for (size_t index = 0; index < posix_process_capacity && count < limit;
         ++index) {
        const struct posix_process *process = posix_processes[index];
        if (process != NULL && process->pid != 0)
            pids[count++] = process->pid;
    }
    return count;
}

/* How long the text under a process is, which is what its file reports as its
 * size. */
/* The most the kernel will carry out of the bootloader, which is what it will
 * report of it as well: asking for more is not how a longer line is got. */
#define PROC_CMDLINE_MAX 4096

/* The command line the bootloader passed, as /proc/cmdline shows it. */
static size_t proc_cmdline(char *bytes, size_t capacity, size_t offset) {
    char line[PROC_CMDLINE_MAX + 1];
    int64_t got =
        aether_get_kernel_info(AETHER_INFO_CMDLINE, 0, line, PROC_CMDLINE_MAX);
    size_t length = got > 0 ? (size_t)got : 0;
    line[length] = 0;
    size_t total = length + 1;
    if (bytes != NULL && offset < total) {
        size_t available = total - offset;
        size_t count = available < capacity ? available : capacity;
        for (size_t index = 0; index < count; ++index) {
            size_t at = offset + index;
            bytes[index] = at < length ? line[at] : '\n';
        }
    }
    return total;
}

/* How many capabilities this system names, as /proc/sys/kernel/cap_last_cap
 * shows it: the highest number, and the newline that ends the line. */
#define PROC_CAP_LAST_CAP "40\n"

/* The piece of a text that one read asked for: from `offset` on, at most
 * `capacity` bytes of it, and nothing at all when the caller asked only for the
 * length. */
static size_t proc_window(const char *text, size_t total, char *bytes,
                          size_t capacity, size_t offset) {
    if (bytes != NULL && offset < total) {
        size_t available = total - offset;
        size_t take = available < capacity ? available : capacity;
        memcpy(bytes, text + offset, take);
    }
    return total;
}

/* A whole number written out, and nothing else: what is written is the sign and
 * the digits, and the answer is how much of `text` they took. */
static size_t proc_digits(char *text, uint64_t magnitude, bool negative) {
    char digits[20];
    size_t count = 0;
    size_t at = 0;
    if (negative)
        text[at++] = '-';
    do {
        digits[count++] = (char)('0' + (int)(magnitude % 10));
        magnitude /= 10;
    } while (magnitude != 0);
    while (count != 0)
        text[at++] = digits[--count];
    return at;
}

/* One number and the newline that ends the line, which is what a file here
 * that is one number says. */
static size_t proc_number(char *text, uint64_t magnitude, bool negative) {
    size_t at = proc_digits(text, magnitude, negative);
    text[at++] = '\n';
    return at;
}

static size_t proc_cap_last_cap(char *bytes, size_t capacity, size_t offset) {
    static const char text[] = PROC_CAP_LAST_CAP;
    return proc_window(text, sizeof(text) - 1, bytes, capacity, offset);
}

/* What a namespace calls an identity it cannot name, as the two files above
 * say it: Linux's own answer, which is the one nobody owns. */
#define PROC_OVERFLOW_ID 65534

static size_t proc_overflow_id(char *bytes, size_t capacity, size_t offset) {
    char text[16];
    size_t total = proc_number(text, PROC_OVERFLOW_ID, false);
    return proc_window(text, total, bytes, capacity, offset);
}

/* What this machine is called, which is the one name the whole system answers
 * with rather than this server's opinion of it. */
static size_t proc_hostname(char *bytes, size_t capacity, size_t offset) {
    static const char text[] = AETHER_HOSTNAME "\n";
    return proc_window(text, sizeof(text) - 1, bytes, capacity, offset);
}

/* The identity of this boot, as /proc/sys/kernel/random/boot_id shows it: a
 * hundred and twenty-eight bits in thirty-two lowercase hexadecimal digits, and
 * a newline. */
static char proc_boot_id_text[37];
static bool proc_boot_id_made;

static int proc_boot_id(void) {
    if (proc_boot_id_made)
        return AETHER_OK;
    unsigned char raw[16];
    size_t filled = 0;
    while (filled != sizeof(raw)) {
        size_t chunk = sizeof(raw) - filled;
        if (chunk > AETHER_INFO_RANDOM_MAX)
            chunk = AETHER_INFO_RANDOM_MAX;
        int64_t result;
        do {
            result = aether_get_kernel_info(AETHER_INFO_RANDOM, 0, raw + filled,
                                            chunk);
            if (result == AETHER_BUSY)
                aether_yield();
        } while (result == AETHER_BUSY);
        /* Half a boot id is not half an answer: nothing downstream could tell
         * it from a whole one, and two boots that shared a half would look like
         * one boot. */
        if (result != (int64_t)chunk)
            return result < 0 ? (int)result : AETHER_INVALID;
        filled += chunk;
    }
    static const char digits[] = "0123456789abcdef";
    static const size_t dashes[] = {4, 6, 8, 10};
    size_t written = 0;
    for (size_t index = 0; index < sizeof(raw); ++index) {
        for (size_t which = 0; which < sizeof(dashes) / sizeof(dashes[0]);
             ++which)
            if (dashes[which] == index)
                proc_boot_id_text[written++] = '-';
        proc_boot_id_text[written++] = digits[raw[index] >> 4];
        proc_boot_id_text[written++] = digits[raw[index] & 0xFU];
    }
    proc_boot_id_text[written++] = '\n';
    proc_boot_id_made = true;
    return AETHER_OK;
}

/* How many files a process may have open at once, as /proc/sys/fs/nr_open shows
 * it. */
static size_t proc_limit(enum posix_proc_kind kind, char *bytes,
                         size_t capacity, size_t offset) {
    uint64_t limit = AETHER_POSIX_FD_LIMIT;
    if (kind == POSIX_PROC_FILE_MAX)
        limit *= POSIX_PROCESS_LIMIT;
    else if (kind == POSIX_PROC_INOTIFY_WATCH_LIMIT)
        limit = posix_inotify_watch_limit();
    char text[24];
    size_t total = proc_number(text, limit, false);
    return proc_window(text, total, bytes, capacity, offset);
}

static char *cpuinfo_text;
static size_t cpuinfo_size;

int posix_procfs_init(uint32_t cpu_count) {
#if defined(__x86_64__)
    const char format[] = "processor\t: %u\napicid\t\t: %llu\n\n";
#elif defined(__aarch64__)
    const char format[] = "processor\t: %u\nCPU implementer\t: 0x%02x\n"
                          "CPU architecture: 8\nCPU variant\t: 0x%x\n"
                          "CPU part\t: 0x%03x\nCPU revision\t: %u\n\n";
#else
    const char format[] = "processor\t: %u\n\n";
#endif
    size_t record_size = sizeof(format) + 32;
    if (cpu_count > SIZE_MAX / record_size)
        return AETHER_LIMIT;
    cpuinfo_text = umalloc(cpu_count * record_size);
    if (cpuinfo_text == NULL)
        return AETHER_NO_MEMORY;
    for (uint32_t index = 0; index < cpu_count; ++index) {
        struct aether_cpu_info info;
        if (aether_get_kernel_info(AETHER_INFO_CPU,
                                   (uint64_t)index * sizeof(info), &info,
                                   sizeof(info)) != sizeof(info) ||
            (info.flags & AETHER_CPU_ONLINE) == 0)
            continue;
        int length =
            usnprintf(cpuinfo_text + cpuinfo_size, record_size, format, index
#if defined(__x86_64__)
                      ,
                      (unsigned long long)info.hardware_id
#elif defined(__aarch64__)
                      ,
                      info.signature >> 24, (info.signature >> 20) & 0xfU,
                      (info.signature >> 4) & 0xfffU, info.signature & 0xfU
#endif
            );
        if (length > 0 && (size_t)length < record_size)
            cpuinfo_size += (size_t)length;
    }
    return AETHER_OK;
}

/* What the machine's memory is doing, as /proc/meminfo describes it. */
#define PROC_MEMINFO_LABEL_WIDTH 14
#define PROC_MEMINFO_NUMBER_WIDTH 20
#define PROC_MEMINFO_LINE_SIZE                                                 \
    (PROC_MEMINFO_LABEL_WIDTH + PROC_MEMINFO_NUMBER_WIDTH + 4)
#define PROC_MEMINFO_LINES 7
#define PROC_MEMINFO_SIZE (PROC_MEMINFO_LINE_SIZE * PROC_MEMINFO_LINES)

/* One line of it: the name, the number right-aligned in its field, and the unit
 * every one of them is in. */
static size_t proc_meminfo_line(char *text, const char *label,
                                uint64_t kilobytes) {
    size_t at = 0;
    for (const char *letter = label; *letter != 0; ++letter)
        text[at++] = *letter;
    while (at < PROC_MEMINFO_LABEL_WIDTH)
        text[at++] = ' ';
    char digits[PROC_MEMINFO_NUMBER_WIDTH];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(kilobytes % 10));
        kilobytes /= 10;
    } while (kilobytes != 0 && count < sizeof(digits));
    while (count < sizeof(digits))
        digits[count++] = ' ';
    while (count != 0)
        text[at++] = digits[--count];
    text[at++] = ' ';
    text[at++] = 'k';
    text[at++] = 'B';
    text[at++] = '\n';
    return at;
}

/* The kernel's count of the machine, or a failure. */
static int proc_memory(struct aether_kernel_info *info) {
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, info, sizeof(*info)) !=
            (int64_t)sizeof(*info) ||
        info->page_size == 0)
        return AETHER_NOT_SUPPORTED;
    return AETHER_OK;
}

static size_t proc_meminfo(char *bytes, size_t capacity, size_t offset,
                           const struct aether_kernel_info *info) {
    uint64_t bytes_total = (uint64_t)info->total_pages * info->page_size;
    uint64_t bytes_free = (uint64_t)info->available_pages * info->page_size;
    char text[PROC_MEMINFO_SIZE];
    size_t at = 0;
    at += proc_meminfo_line(text + at, "MemTotal:", bytes_total / 1024);
    at += proc_meminfo_line(text + at, "MemFree:", bytes_free / 1024);
    at += proc_meminfo_line(text + at, "MemAvailable:", bytes_free / 1024);
    at += proc_meminfo_line(text + at, "Buffers:", 0);
    at += proc_meminfo_line(text + at, "Cached:", 0);
    at += proc_meminfo_line(text + at, "SwapTotal:", 0);
    at += proc_meminfo_line(text + at, "SwapFree:", 0);
    return proc_window(text, at, bytes, capacity, offset);
}

/* The range a process's OOM score adjustment may have, which is the range Linux
 * keeps. */
#define PROC_OOM_SCORE_ADJ_MIN (-1000)
#define PROC_OOM_SCORE_ADJ_MAX 1000

/* One process, as /proc/<pid>/stat describes it: the number, the name in
 * brackets, and then the fields that are about the process rather than about
 * anything it has done. */
static size_t proc_stat_line(char *bytes, size_t capacity, size_t offset,
                             uint32_t pid) {
    const struct posix_process *process = posix_find(pid);
    if (process == NULL)
        return 0;
    char text[240 + POSIX_COMM_LENGTH];
    size_t at = 0;
    at += proc_digits(text + at, pid, false);
    text[at++] = ' ';
    text[at++] = '(';
    size_t length = strlen(process->comm);
    memcpy(text + at, process->comm, length);
    at += length;
    text[at++] = ')';
    text[at++] = ' ';
    /* The character Linux would report: a zombie, a stopped process, or the
     * main thread sleeping or running, as the kernel keeps it. */
    struct aether_thread_info info = {0};
    bool known = process->state != AETHER_POSIX_ZOMBIE &&
                 aether_thread_info(process->thread, &info) == AETHER_OK;
    text[at++] = process->state == AETHER_POSIX_ZOMBIE ? 'Z'
                 : process->stopped                    ? 'T'
                 : known && info.state != AETHER_THREAD_RUNNING &&
                         info.state != AETHER_THREAD_READY
                     ? 'S'
                     : 'R';
    text[at++] = ' ';
    at += proc_digits(text + at, process->ppid, false);
    text[at++] = ' ';
    at += proc_digits(text + at, process->pgid, false);
    text[at++] = ' ';
    at += proc_digits(text + at, process->sid, false);
    /* tty_nr through cmajflt, then utime in Linux's 1/100 s; stime stays 0
     * because the kernel does not split the two. */
    static const char unknown[] = " 0 0 0 0 0 0 0 ";
    memcpy(text + at, unknown, sizeof(unknown) - 1U);
    at += sizeof(unknown) - 1U;
    at += proc_digits(text + at, info.runtime_ns / UINT64_C(10000000), false);
    /* stime, cutime, cstime, priority and nice. */
    static const char scheduling[] = " 0 0 0 20 0 ";
    memcpy(text + at, scheduling, sizeof(scheduling) - 1);
    at += sizeof(scheduling) - 1;
    struct aether_program_info program = {0};
    if (known)
        (void)aether_program_info(process->thread, &program);
    at += proc_digits(text + at, program.members, false);
    text[at++] = ' ';
    text[at++] = '0';
    text[at++] = ' ';
    at += proc_digits(text + at, process->start_ticks, false);
    text[at++] = '\n';
    return proc_window(text, at, bytes, capacity, offset);
}

static size_t proc_status(char *bytes, size_t capacity, size_t offset,
                          uint32_t pid) {
    struct posix_process *process = posix_find(pid);
    if (process == NULL)
        return 0;
    struct posix_identity id = posix_credential_save(process);
    int seccomp = 0;
    if (process->thread != 0)
        (void)aether_call6(AETHER_SYS_SECCOMP, AETHER_SECCOMP_GET_MODE,
                           process->thread, (uintptr_t)&seccomp, 0, 0, 0);
    char text[192];
    int length = usnprintf(text, sizeof(text),
                           "Tgid:\t%u\nPid:\t%u\nPPid:\t%u\n"
                           "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\n"
                           "NoNewPrivs:\t%u\nSeccomp:\t%u\n",
                           pid, pid, process->ppid, id.uid, id.euid, id.suid,
                           id.euid, id.gid, id.egid, id.sgid, id.egid,
                           (unsigned int)id.capabilities.no_new_privs,
                           (unsigned int)seccomp);
    return proc_window(text, (size_t)length, bytes, capacity, offset);
}

static size_t proc_task_text(char *bytes, size_t capacity, size_t offset,
                             uint32_t tid, enum posix_proc_kind kind) {
    struct aether_thread_info info;
    struct posix_process *process = proc_task_process_for(tid, &info);
    if (process == NULL)
        return 0;
    if (kind == POSIX_PROC_TASK_CHILDREN)
        return proc_window("\n", 1, bytes, capacity, offset);
    if (kind == POSIX_PROC_TASK_COMM) {
        char text[POSIX_COMM_LENGTH + 1];
        size_t length = strlen(process->comm);
        if (length > sizeof(text) - 1)
            length = sizeof(text) - 1;
        memcpy(text, process->comm, length);
        text[length++] = '\n';
        return proc_window(text, length, bytes, capacity, offset);
    }
    if (kind == POSIX_PROC_TASK_STATUS) {
        struct posix_identity identity = posix_credential_save(process);
        char text[256 + POSIX_COMM_LENGTH];
        int length = usnprintf(text, sizeof(text),
                               "Name:\t%s\nTgid:\t%u\nPid:\t%u\nPPid:\t%u\n"
                               "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\n",
                               process->comm, process->pid, tid, process->ppid,
                               identity.uid, identity.euid, identity.suid,
                               identity.euid, identity.gid, identity.egid,
                               identity.sgid, identity.egid);
        return proc_window(text, (size_t)length, bytes, capacity, offset);
    }
    if (kind == POSIX_PROC_TASK_STAT) {
        char text[256 + POSIX_COMM_LENGTH];
        char state = info.state == AETHER_THREAD_RUNNING ||
                             info.state == AETHER_THREAD_READY
                         ? 'R'
                         : 'S';
        int length = usnprintf(
            text, sizeof(text),
            "%u (%s) %c %u %u %u 0 0 0 0 0 0 0 %lu 0 0 0 20 0 "
            "0 0 %lu\n",
            tid, process->comm, state, process->ppid, process->pgid,
            process->sid, (unsigned long)(info.runtime_ns / UINT64_C(10000000)),
            (unsigned long)process->start_ticks);
        return proc_window(text, (size_t)length, bytes, capacity, offset);
    }
    return 0;
}

/* What a process has asked to be scored as when the machine runs out of memory,
 * as /proc/<pid>/oom_score_adj reads it: a signed decimal and the newline that
 * ends the line. */
static size_t proc_oom_score_adj(char *bytes, size_t capacity, size_t offset,
                                 uint32_t pid) {
    const struct posix_process *process = posix_find(pid);
    int64_t value = process != NULL
                        ? atomic_load_explicit(&process->oom_score_adjust,
                                               memory_order_relaxed)
                        : 0;
    char text[24];
    uint64_t magnitude = 0;
    if (value < 0)
        magnitude = (uint64_t)(-(value + 1)) + 1;
    else
        magnitude = (uint64_t)value;
    size_t total = proc_number(text, magnitude, value < 0);
    return proc_window(text, total, bytes, capacity, offset);
}

/* What a process's place in the cgroup hierarchy reads as, which is the line
 * Linux answers with: the hierarchy, the controllers, and the path. */
static void proc_put(char *bytes, size_t capacity, size_t offset,
                     size_t *written, const char *text) {
    size_t length = strlen(text);
    for (size_t index = 0; index < length; ++index) {
        size_t at = *written + index;
        if (bytes != NULL && at >= offset && at - offset < capacity)
            bytes[at - offset] = text[index];
    }
    *written += length;
}

/* A number in octal, with no leading zero: what the flags line of an fdinfo
 * file holds, and what everything that reads one parses it as. */
static size_t proc_octal(char *text, uint64_t value) {
    char digits[24];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (char)(value & 7U));
        value >>= 3;
    } while (value != 0 && count < sizeof(digits));
    size_t at = 0;
    while (count != 0)
        text[at++] = digits[--count];
    return at;
}

/* What a descriptor is doing, as /proc/<pid>/fdinfo/<n> describes it. */
static size_t proc_fdinfo_text(char *bytes, size_t capacity, size_t offset,
                               uint32_t pid, uint32_t descriptor) {
    const struct posix_process *process = proc_process_for(pid);
    const struct posix_description *description =
        process != NULL ? process->descriptors[descriptor].description : NULL;
    if (description == NULL)
        return 0;
    size_t total = 0;
    char number[32];
    proc_put(bytes, capacity, offset, &total, "pos:\t");
    size_t used = proc_digits(number, (uint64_t)description->offset, false);
    number[used] = 0;
    proc_put(bytes, capacity, offset, &total, number);
    proc_put(bytes, capacity, offset, &total, "\n");
    uint64_t flags = 0;
    if ((description->status & AETHER_POSIX_WRITE) != 0)
        flags = 01U;
    if ((description->status & AETHER_POSIX_READ) != 0 &&
        (description->status & AETHER_POSIX_WRITE) != 0)
        flags = 02U;
    if ((description->status & AETHER_POSIX_APPEND) != 0)
        flags |= 00002000U;
    if ((description->status & AETHER_POSIX_NONBLOCK) != 0)
        flags |= 00004000U;
    if ((description->status & AETHER_POSIX_SYNC) != 0)
        flags |= 04010000U;
    else if ((description->status & AETHER_POSIX_DSYNC) != 0)
        flags |= 00010000U;
    if ((description->status & AETHER_POSIX_FD_CLOEXEC) != 0)
        flags |= 02000000U;
    proc_put(bytes, capacity, offset, &total, "flags:\t0");
    used = proc_octal(number, flags);
    number[used] = 0;
    proc_put(bytes, capacity, offset, &total, number);
    proc_put(bytes, capacity, offset, &total, "\n");
    if (description->path != NULL) {
        proc_put(bytes, capacity, offset, &total, "mnt_id:\t");
        used =
            proc_digits(number, posix_vfs_mount_id(description->path), false);
        number[used] = 0;
        proc_put(bytes, capacity, offset, &total, number);
        proc_put(bytes, capacity, offset, &total, "\n");
    }
    proc_put(bytes, capacity, offset, &total, "ino:\t");
    used = proc_digits(number, description->inode, false);
    number[used] = 0;
    proc_put(bytes, capacity, offset, &total, number);
    proc_put(bytes, capacity, offset, &total, "\n");
    /* The fifth line, and the only one that is not about every descriptor:
     * which process a pidfd watches. */
    if (description->kind == POSIX_DESCRIPTION_PIDFD) {
        proc_put(bytes, capacity, offset, &total, "Pid:\t");
        used = proc_digits(number, description->pidfd, false);
        number[used] = 0;
        proc_put(bytes, capacity, offset, &total, number);
        proc_put(bytes, capacity, offset, &total, "\n");
    }
    return total;
}

static size_t proc_cgroup(char *bytes, size_t capacity, size_t offset,
                          uint32_t pid) {
    char path[AETHER_POSIX_PATH_MAX];
    /* A process whose place cannot be named is at the root: the hierarchy is
     * the one thing here that always has an answer, and the root is where a
     * process that was never put anywhere is. */
    if (posix_cgroupfs_path(pid, path, sizeof(path)) != AETHER_OK)
        path[0] = 0;
    size_t total = 0;
    proc_put(bytes, capacity, offset, &total, "0::");
    proc_put(bytes, capacity, offset, &total, path);
    proc_put(bytes, capacity, offset, &total, "\n");
    return total;
}

/* Whether this identifier names the mount table, under either of the two names
 * it has. */
bool posix_procfs_mount_table(uint64_t identifier) {
    enum posix_proc_kind kind;
    uint32_t pid = 0;
    unsigned int which = 0;
    if (proc_is_process(identifier, &pid, &which))
        kind = proc_process_kinds[which];
    else if (identifier >= POSIX_PROC_IDENTIFIER_BASE &&
             identifier - POSIX_PROC_IDENTIFIER_BASE < PROC_ENTRY_COUNT)
        kind = proc_entries[identifier - POSIX_PROC_IDENTIFIER_BASE].kind;
    else
        return false;
    return kind == POSIX_PROC_MOUNTINFO || kind == POSIX_PROC_MOUNTS;
}

/* How long a file is. */
static size_t proc_size(uint64_t identifier, enum posix_proc_kind kind) {
    if (kind == POSIX_PROC_MOUNTINFO)
        return posix_vfs_mountinfo(NULL, 0, 0);
    if (kind == POSIX_PROC_MOUNTS)
        return posix_vfs_mounts(NULL, 0, 0);
    if (kind == POSIX_PROC_CMDLINE)
        return proc_cmdline(NULL, 0, 0);
    /* Thirty-two digits and the newline. */
    if (kind == POSIX_PROC_BOOT_ID)
        return sizeof(proc_boot_id_text);
    if (kind == POSIX_PROC_CAP_LAST_CAP)
        return proc_cap_last_cap(NULL, 0, 0);
    if (kind == POSIX_PROC_OVERFLOW_ID)
        return proc_overflow_id(NULL, 0, 0);
    if (kind == POSIX_PROC_NR_OPEN || kind == POSIX_PROC_FILE_MAX ||
        kind == POSIX_PROC_INOTIFY_WATCH_LIMIT)
        return proc_limit(kind, NULL, 0, 0);
    if (kind == POSIX_PROC_CPUINFO)
        return cpuinfo_size;
    if (kind == POSIX_PROC_HOSTNAME)
        return proc_hostname(NULL, 0, 0);
    /* A constant, and deliberately not measured: every field of this file is
     * written in a fixed width so that its length is the same whatever the
     * machine is doing at the time. */
    if (kind == POSIX_PROC_MEMINFO)
        return PROC_MEMINFO_SIZE;
    if (kind == POSIX_PROC_CGROUP || kind == POSIX_PROC_OOM_SCORE_ADJ ||
        kind == POSIX_PROC_STAT || kind == POSIX_PROC_STATUS) {
        uint32_t pid = 0;
        unsigned int which = 0;
        if (!proc_is_process(identifier, &pid, &which))
            return 0;
        if (kind == POSIX_PROC_CGROUP)
            return proc_cgroup(NULL, 0, 0, pid);
        if (kind == POSIX_PROC_OOM_SCORE_ADJ)
            return proc_oom_score_adj(NULL, 0, 0, pid);
        if (kind == POSIX_PROC_STATUS)
            return proc_status(NULL, 0, 0, pid);
        return proc_stat_line(NULL, 0, 0, pid);
    }
    if (kind == POSIX_PROC_TASK_CHILDREN || kind == POSIX_PROC_TASK_COMM ||
        kind == POSIX_PROC_TASK_STAT || kind == POSIX_PROC_TASK_STATUS) {
        uint32_t tid = 0;
        unsigned int which = 0;
        if (!proc_is_task(identifier, &tid, &which))
            return 0;
        return proc_task_text(NULL, 0, 0, tid, kind);
    }
    return 0;
}

/* How many names point at an entry: a file has one, and a directory has the two
 * a directory always has -- itself and its parent -- plus one for each
 * directory inside it. */
static uint32_t proc_links(bool directory, size_t children) {
    return directory ? (uint32_t)(2 + children) : 1;
}

/* What permissions a process's own entry reports. */
static uint32_t proc_process_mode(enum posix_proc_kind kind) {
    if (kind == POSIX_PROC_EXE || kind == POSIX_PROC_ROOT)
        return 0120777U;
    if (kind == POSIX_PROC_DIRECTORY || kind == POSIX_PROC_TASK_DIRECTORY)
        return 0040555U;
    if (kind == POSIX_PROC_OOM_SCORE_ADJ)
        return 0100644U;
    return 0100444U;
}

/* A number written out, which is what a name under this filesystem is: a
 * process goes by its number and a descriptor by the number open gave it, and
 * both are the name a program writes down and asks for again. */
static size_t proc_decimal(uint32_t number, char *name, size_t capacity) {
    char digits[16];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + number % 10);
        number /= 10;
    } while (number != 0 && count < sizeof(digits));
    if (count + 1 > capacity)
        return 0;
    for (size_t index = 0; index < count; ++index)
        name[index] = digits[count - 1 - index];
    name[count] = 0;
    return count;
}

/* A descriptor whose target is not a path: what it is, and which one it is,
 * between brackets. */
static int proc_label(char *target, size_t capacity, const char *kind,
                      uint64_t number) {
    size_t used = strlen(kind);
    if (used + 3 > capacity)
        return AETHER_LIMIT;
    memcpy(target, kind, used);
    target[used++] = '[';
    char digits[24];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (char)(number % 10));
        number /= 10;
    } while (number != 0 && count < sizeof(digits));
    if (used + count + 2 > capacity)
        return AETHER_LIMIT;
    while (count != 0)
        target[used++] = digits[--count];
    target[used++] = ']';
    target[used] = 0;
    return AETHER_OK;
}

/* Put one more name at the end of the name being built, with the separator
 * before it when there is already something there. */
static bool proc_append(char *name, size_t *used, size_t capacity,
                        const char *leaf) {
    size_t length = strlen(leaf);
    if (*used != 0) {
        if (*used + 1 >= capacity)
            return false;
        name[(*used)++] = '/';
    }
    if (*used + length >= capacity)
        return false;
    memcpy(name + *used, leaf, length + 1);
    *used += length;
    return true;
}

/* Make the entry an identifier names. A process that has gone is not one any
 * more: what is left of it is a number, and nothing answers to that. */
static int proc_entry_of(uint64_t identifier,
                         struct aether_archive_entry *entry) {
    uint32_t pid = 0;
    unsigned int which = 0;
    if (proc_is_fd(identifier, &pid, &which)) {
        /* A descriptor is a link to what it names, which is what it is on
         * Linux: a program asks what a number was opened by, and the answer is
         * the path. */
        *entry = (struct aether_archive_entry){.name = NULL,
                                               .data = NULL,
                                               .size = 0,
                                               .mode = 0120777U,
                                               .uid = 0,
                                               .gid = 0,
                                               .links = 1,
                                               .modified = 0,
                                               .identifier = identifier,
                                               .device = 0};
        return AETHER_OK;
    }
    if (proc_is_fdinfo(identifier, &pid, &which)) {
        /* The other file about a descriptor: a text this filesystem makes, the
         * same kind of thing as the texts below a process. */
        *entry = (struct aether_archive_entry){
            .name = NULL,
            .data = NULL,
            .size = proc_fdinfo_text(NULL, 0, 0, pid, which),
            .mode = 0100444U,
            .uid = 0,
            .gid = 0,
            .links = 1,
            .modified = 0,
            .identifier = identifier,
            .device = 0};
        return AETHER_OK;
    }
    if (proc_is_task(identifier, &pid, &which)) {
        struct aether_thread_info info;
        const struct posix_process *process = proc_task_process_for(pid, &info);
        if (process == NULL)
            return AETHER_NOT_FOUND;
        enum posix_proc_kind kind = proc_task_kinds[which];
        bool directory = kind == POSIX_PROC_TASK_DIRECTORY;
        *entry = (struct aether_archive_entry){
            .name = NULL,
            .data = NULL,
            .size = directory ? 0 : proc_size(identifier, kind),
            .mode = directory ? 0040555U : 0100444U,
            .uid = process->euid,
            .gid = process->egid,
            .links = proc_links(directory, 0),
            .modified = 0,
            .identifier = identifier,
            .device = 0};
        return AETHER_OK;
    }
    if (proc_is_process(identifier, &pid, &which)) {
        const struct posix_process *process = proc_process_for(pid);
        if (process == NULL)
            return AETHER_NOT_FOUND;
        enum posix_proc_kind kind = proc_process_kinds[which];
        /* The number names the process's own directory and nothing else: the
         * files are inside it, and what they are is what the entry below says.
         */
        bool directory =
            kind == POSIX_PROC_DIRECTORY || kind == POSIX_PROC_TASK_DIRECTORY;
        bool owned_by_process = directory || kind == POSIX_PROC_OOM_SCORE_ADJ;
        struct aether_program_info program = {0};
        if (kind == POSIX_PROC_TASK_DIRECTORY)
            (void)aether_program_info(process->thread, &program);
        *entry = (struct aether_archive_entry){
            .name = NULL,
            .data = NULL,
            .size = directory ? 0 : proc_size(identifier, kind),
            .mode = proc_process_mode(kind),
            .uid = owned_by_process ? process->euid : 0,
            .gid = owned_by_process ? process->egid : 0,
            .links = proc_links(directory, (size_t)program.members),
            .modified = 0,
            .identifier = identifier,
            .device = 0};
        return AETHER_OK;
    }
    if (identifier < POSIX_PROC_IDENTIFIER_BASE ||
        identifier - POSIX_PROC_IDENTIFIER_BASE >= PROC_ENTRY_COUNT)
        return AETHER_NOT_FOUND;
    size_t index = (size_t)(identifier - POSIX_PROC_IDENTIFIER_BASE);
    const struct posix_proc_entry *described = &proc_entries[index];
    bool directory = described->kind == POSIX_PROC_DIRECTORY;
    /* A link is the one entry here that carries bytes of its own: where it
     * points is what it is, and resolving a path through it needs that before
     * it can go anywhere. */
    const char *target =
        described->kind == POSIX_PROC_MOUNTS_LINK ? PROC_MOUNTS_TARGET : NULL;
    /* Every process is a directory under the root and the two links are not,
     * so that is how many names the root has below it. */
    size_t subdirectories = 0;
    if (directory) {
        uint32_t pids[POSIX_PROCESS_LIMIT];
        subdirectories = proc_processes(pids, POSIX_PROCESS_LIMIT);
    }
    uint32_t modified = 0;
    size_t size = target != NULL ? strlen(target)
                                 : proc_size(identifier, described->kind);
    *entry = (struct aether_archive_entry){
        .name = NULL,
        .data = (const uint8_t *)(const void *)target,
        .size = size,
        .mode = described->mode,
        .uid = 0,
        .gid = 0,
        .links = proc_links(directory, subdirectories),
        .modified = modified,
        .identifier = identifier,
        .device = 0};
    return AETHER_OK;
}

/* What a link that has nothing stored points at. */
static int proc_link_target(void *context, uint64_t identifier, uint32_t pid,
                            char *target, size_t capacity) {
    (void)context;
    uint32_t owner = 0;
    uint32_t descriptor = 0;
    if (proc_is_fd(identifier, &owner, &descriptor)) {
        const struct posix_process *process = proc_process_for(owner);
        if (process == NULL)
            return AETHER_NOT_FOUND;
        const struct posix_description *description =
            process->descriptors[descriptor].description;
        /* A number that is not open names nothing at all: the link is still
         * listed in the directory it was in, and what it leads to has gone. */
        if (description == NULL)
            return AETHER_NOT_FOUND;
        int result =
            posix_files_descriptor_path(process, descriptor, target, capacity);
        if (result == AETHER_OK)
            return result;
        /* A descriptor that leads somewhere with no name of its own is answered
         * with what it is and which one it is, which is what Linux answers the
         * same question with. */
        const char *kind;
        if (description->socket != NULL)
            kind = "socket";
        else if (description->pipe != NULL)
            kind = "pipe";
        else
            kind = "anon_inode";
        return proc_label(target, capacity, kind, description->inode);
    }
    unsigned int which = 0;
    if (proc_is_process(identifier, &owner, &which) &&
        (proc_process_kinds[which] == POSIX_PROC_EXE ||
         proc_process_kinds[which] == POSIX_PROC_ROOT)) {
        const struct posix_process *process = proc_process_for(owner);
        if (process == NULL)
            return AETHER_NOT_FOUND;
        const char *path = proc_process_kinds[which] == POSIX_PROC_ROOT
                               ? process->root
                               : process->executable;
        if (path == NULL || path[0] == 0)
            return AETHER_NOT_FOUND;
        size_t length = strlen(path);
        if (length >= capacity)
            return AETHER_POSIX_NAME_TOO_LONG;
        memcpy(target, path, length + 1);
        return AETHER_OK;
    }
    if (identifier < POSIX_PROC_IDENTIFIER_BASE ||
        identifier - POSIX_PROC_IDENTIFIER_BASE >= PROC_ENTRY_COUNT)
        return AETHER_NOT_FOUND;
    size_t index = (size_t)(identifier - POSIX_PROC_IDENTIFIER_BASE);
    if (proc_entries[index].kind != POSIX_PROC_SELF || pid == 0)
        return AETHER_NOT_FOUND;
    return proc_decimal(pid, target, capacity) != 0
               ? AETHER_OK
               : (int)AETHER_POSIX_NAME_TOO_LONG;
}

/* A place this filesystem is mounted at. */
struct posix_proc_mount {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_mount_names names;
};

static const struct posix_filesystem procfs_filesystem;
/* How many places this filesystem can be mounted at once is what its programs
 * mount rather than a number in this file: the mounts live in a pool that grows
 * as they run dry, and the slot is what `posix_vfs_mount` keeps as its context,
 * so it stays put for as long as the mount answers. */
#define PROC_MOUNT_CHUNK 1U
static struct session_pool proc_mount_pool = {
    .live = NULL,
    .free = NULL,
    .table = NULL,
    .table_capacity = 0,
    .next_id = 0,
    .id_limit = (size_t)-1,
    .element_size = sizeof(struct posix_proc_mount),
    .chunk = PROC_MOUNT_CHUNK,
    .live_count = 0};

/* The name a path is known by: the tree itself first, and then the processes,
 * which are named by their numbers. */
static int proc_lookup(void *context, const char *path,
                       struct aether_archive_entry *entry) {
    const struct posix_proc_mount *mount = context;
    const char *relative = posix_vfs_name_relative(&mount->names, path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    for (size_t index = 0; index < PROC_ENTRY_COUNT; ++index) {
        const char *name = proc_entries[index].path;
        size_t length = strlen(name);
        if (strlen(relative) == length && memcmp(relative, name, length) == 0)
            return proc_entry_of(POSIX_PROC_IDENTIFIER_BASE + index, entry);
    }
    /* A process: its number, and then what is inside it. */
    const char *rest = relative;
    uint32_t pid = 0;
    unsigned int digits = 0;
    while (digits < 9 && rest[digits] >= '0' && rest[digits] <= '9') {
        pid = pid * 10 + (uint32_t)(rest[digits] - '0');
        ++digits;
    }
    if (digits == 0 || (rest[digits] != 0 && rest[digits] != '/'))
        return AETHER_NOT_FOUND;
    if (!proc_process_live(pid))
        return AETHER_NOT_FOUND;
    uint64_t process_identifier = proc_identifier(pid, 0);
    if (rest[digits] == 0)
        return proc_entry_of(process_identifier, entry);
    const char *leaf = rest + digits + 1;
    for (unsigned int index = PROC_PROCESS_FIRST_ENTRY;
         index < PROC_PROCESS_ENTRY_COUNT; ++index) {
        const char *name = proc_process_names[index];
        size_t length = strlen(name);
        if (strlen(leaf) < length || memcmp(leaf, name, length) != 0)
            continue;
        /* A name is matched only where it ends. */
        if (leaf[length] != 0 && leaf[length] != '/')
            continue;
        if (leaf[length] == 0)
            return proc_entry_of(proc_identifier(pid, index), entry);
        if (index == (unsigned int)POSIX_PROC_PROCESS_TASK) {
            if (leaf[length + 1] == 0)
                return proc_entry_of(proc_identifier(pid, index), entry);
            const char *number = leaf + length + 1;
            uint32_t tid = 0;
            unsigned int size = 0;
            while (size < 10 && number[size] >= '0' && number[size] <= '9') {
                uint32_t digit = (uint32_t)(number[size] - '0');
                if (tid > (UINT32_MAX - digit) / 10U)
                    return AETHER_NOT_FOUND;
                tid = tid * 10U + digit;
                ++size;
            }
            if (size == 0 || (number[size] != 0 && number[size] != '/') ||
                tid == 0)
                return AETHER_NOT_FOUND;
            const struct posix_process *process = proc_process_for(pid);
            if (process == NULL ||
                proc_task_info(process, tid, NULL) != AETHER_OK)
                return AETHER_NOT_FOUND;
            if (number[size] == 0 || number[size + 1] == 0)
                return proc_entry_of(
                    proc_task_identifier(tid, POSIX_PROC_TASK_ENTRY_DIRECTORY),
                    entry);
            const char *task_leaf = number + size + 1;
            for (unsigned int task_entry = 1;
                 task_entry < (unsigned int)POSIX_PROC_TASK_ENTRY_COUNT;
                 ++task_entry) {
                const char *task_name = proc_task_names[task_entry];
                size_t task_length = strlen(task_name);
                if (strlen(task_leaf) == task_length &&
                    memcmp(task_leaf, task_name, task_length) == 0)
                    return proc_entry_of(proc_task_identifier(tid, task_entry),
                                         entry);
            }
            return AETHER_NOT_FOUND;
        }
        /* The descriptors are numbered by the process rather than by this
         * filesystem. */
        if (index != (unsigned int)POSIX_PROC_PROCESS_FD &&
            index != (unsigned int)POSIX_PROC_PROCESS_FDINFO)
            return AETHER_NOT_FOUND;
        const char *number = leaf + length + 1;
        uint32_t descriptor = 0;
        unsigned int size = 0;
        while (size < 9 && number[size] >= '0' && number[size] <= '9') {
            descriptor = descriptor * 10 + (uint32_t)(number[size] - '0');
            ++size;
        }
        if (size == 0 || number[size] != 0 ||
            descriptor >= (uint32_t)AETHER_POSIX_FD_LIMIT)
            return AETHER_NOT_FOUND;
        return proc_entry_of(index == (unsigned int)POSIX_PROC_PROCESS_FD
                                 ? proc_fd_identifier(pid, descriptor)
                                 : proc_fdinfo_identifier(pid, descriptor),
                             entry);
    }
    return AETHER_NOT_FOUND;
}

/* What a directory holds, one entry at a time. */
static int proc_next(void *context, const char *path, uint64_t *position,
                     struct aether_archive_entry *entry,
                     char name[AETHER_POSIX_NAME_MAX]) {
    struct aether_archive_entry directory;
    int result = proc_lookup(context, path, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    uint32_t pid = 0;
    uint32_t tid = 0;
    unsigned int which = 0;
    size_t cursor = (size_t)*position;
    if (proc_is_task(directory.identifier, &tid, &which)) {
        unsigned int index =
            (unsigned int)cursor + (unsigned int)POSIX_PROC_TASK_ENTRY_CHILDREN;
        if (which != (unsigned int)POSIX_PROC_TASK_ENTRY_DIRECTORY ||
            index >= (unsigned int)POSIX_PROC_TASK_ENTRY_COUNT) {
            *position = POSIX_PROC_TASK_ENTRY_COUNT - 1U;
            return AETHER_NOT_FOUND;
        }
        size_t length = strlen(proc_task_names[index]);
        if (length >= AETHER_POSIX_NAME_MAX)
            return AETHER_POSIX_NAME_TOO_LONG;
        memcpy(name, proc_task_names[index], length + 1);
        *position = cursor + 1;
        return proc_entry_of(proc_task_identifier(tid, index), entry);
    }
    if (proc_is_process(directory.identifier, &pid, &which)) {
        if (which == (unsigned int)POSIX_PROC_PROCESS_FD ||
            which == (unsigned int)POSIX_PROC_PROCESS_FDINFO) {
            /* The numbers the process has open, in the order it holds them. */
            const struct posix_process *process = proc_process_for(pid);
            if (process == NULL)
                return AETHER_NOT_FOUND;
            size_t listed = 0;
            for (uint32_t descriptor = 0;
                 descriptor < (uint32_t)AETHER_POSIX_FD_LIMIT; ++descriptor) {
                if (process->descriptors[descriptor].description == NULL)
                    continue;
                if (listed++ != cursor)
                    continue;
                if (proc_decimal(descriptor, name, AETHER_POSIX_NAME_MAX) == 0)
                    return AETHER_LIMIT;
                *position = cursor + 1;
                return proc_entry_of(
                    which == (unsigned int)POSIX_PROC_PROCESS_FD
                        ? proc_fd_identifier(pid, descriptor)
                        : proc_fdinfo_identifier(pid, descriptor),
                    entry);
            }
            *position = listed;
            return AETHER_NOT_FOUND;
        }
        if (which == (unsigned int)POSIX_PROC_PROCESS_TASK) {
            const struct posix_process *process = proc_process_for(pid);
            if (process == NULL)
                return AETHER_NOT_FOUND;
            struct aether_thread_info info;
            int thread_result = proc_task_info_at(process, cursor, &info);
            if (thread_result == AETHER_NOT_FOUND ||
                thread_result == AETHER_CLOSED) {
                *position = cursor;
                return AETHER_NOT_FOUND;
            }
            if (thread_result != AETHER_OK)
                return thread_result;
            if (info.identifier == 0 || info.identifier > UINT32_MAX)
                return AETHER_LIMIT;
            tid = (uint32_t)info.identifier;
            if (proc_decimal(tid, name, AETHER_POSIX_NAME_MAX) == 0)
                return AETHER_LIMIT;
            *position = cursor + 1;
            return proc_entry_of(
                proc_task_identifier(tid, POSIX_PROC_TASK_ENTRY_DIRECTORY),
                entry);
        }
        /* The cursor counts from the first name in it rather than from the
         * directory, so that a listing starts at "mounts" and stops after the
         * last of them however many there come to be. */
        unsigned int index =
            (unsigned int)cursor + (unsigned int)PROC_PROCESS_FIRST_ENTRY;
        if (!proc_process_listed(index) || cursor > PROC_PROCESS_LISTED) {
            *position = PROC_PROCESS_LISTED;
            return AETHER_NOT_FOUND;
        }
        memcpy(name, proc_process_names[index],
               strlen(proc_process_names[index]) + 1);
        *position = cursor + 1;
        return proc_entry_of(proc_identifier(pid, index), entry);
    }
    /* The tree's own names are listed one level at a time: an entry belongs to
     * the directory that holds it, which is the part of its path before the
     * last separator, and to no other. */
    const struct posix_proc_mount *mount = context;
    const char *relative = posix_vfs_name_relative(&mount->names, path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    size_t here = strlen(relative);
    size_t listed = 0;
    for (size_t index = PROC_ENTRY_FIRST_ENTRY; index < PROC_ENTRY_COUNT;
         ++index) {
        const char *full = proc_entries[index].path;
        const char *leaf = full + strlen(full);
        while (leaf > full && leaf[-1] != '/')
            --leaf;
        size_t parent = (size_t)(leaf - full);
        if (parent > 0)
            --parent;
        if (here != parent || memcmp(relative, full, parent) != 0)
            continue;
        if (listed++ != cursor)
            continue;
        size_t length = strlen(leaf);
        if (length >= AETHER_POSIX_NAME_MAX)
            return AETHER_POSIX_NAME_TOO_LONG;
        memcpy(name, leaf, length + 1);
        *position = cursor + 1;
        return proc_entry_of(POSIX_PROC_IDENTIFIER_BASE + index, entry);
    }
    /* A directory that is not the root holds the names above it and nothing
     * else: the processes are at the root, and a listing that walked into a
     * directory would otherwise be able to find them there. */
    if (here != 0) {
        *position = listed;
        return AETHER_NOT_FOUND;
    }
    size_t fixed = listed;
    uint32_t pids[POSIX_PROCESS_LIMIT];
    size_t count = proc_processes(pids, POSIX_PROCESS_LIMIT);
    if (cursor - fixed >= count) {
        *position = fixed + count;
        return AETHER_NOT_FOUND;
    }
    pid = pids[cursor - fixed];
    proc_decimal(pid, name, AETHER_POSIX_NAME_MAX);
    *position = cursor + 1;
    return proc_entry_of(proc_identifier(pid, 0), entry);
}

static bool proc_owns(void *context, uint64_t identifier) {
    (void)context;
    uint32_t pid = 0;
    unsigned int which = 0;
    if (proc_is_process(identifier, &pid, &which))
        return true;
    uint32_t descriptor = 0;
    if (proc_is_fd(identifier, &pid, &descriptor))
        return true;
    if (proc_is_fdinfo(identifier, &pid, &descriptor))
        return true;
    if (proc_is_task(identifier, &pid, &which))
        return proc_task_process_for(pid, NULL) != NULL;
    return identifier >= POSIX_PROC_IDENTIFIER_BASE &&
           identifier - POSIX_PROC_IDENTIFIER_BASE < PROC_ENTRY_COUNT;
}

/* Name an entry that is already open. */
static int proc_path(void *context, uint64_t identifier, char *path,
                     size_t capacity) {
    const struct posix_proc_mount *mount = context;
    if (mount->names.count == 0)
        return AETHER_NOT_FOUND;
    char relative[AETHER_POSIX_NAME_MAX];
    size_t counted = 0;
    uint32_t pid = 0;
    uint32_t descriptor = 0;
    unsigned int which = 0;
    if (proc_is_fd(identifier, &pid, &descriptor)) {
        char number[16];
        counted = proc_decimal(pid, relative, sizeof(relative));
        if (counted == 0 ||
            !proc_append(relative, &counted, sizeof(relative),
                         proc_process_names[POSIX_PROC_PROCESS_FD]) ||
            proc_decimal(descriptor, number, sizeof(number)) == 0 ||
            !proc_append(relative, &counted, sizeof(relative), number))
            return AETHER_POSIX_NAME_TOO_LONG;
    } else if (proc_is_task(identifier, &pid, &which)) {
        const struct posix_process *process = proc_task_process_for(pid, NULL);
        if (process == NULL)
            return AETHER_NOT_FOUND;
        char thread[16];
        counted = proc_decimal(process->pid, relative, sizeof(relative));
        if (counted == 0 ||
            !proc_append(relative, &counted, sizeof(relative),
                         proc_process_names[POSIX_PROC_PROCESS_TASK]) ||
            proc_decimal(pid, thread, sizeof(thread)) == 0 ||
            !proc_append(relative, &counted, sizeof(relative), thread))
            return AETHER_POSIX_NAME_TOO_LONG;
        if (which != (unsigned int)POSIX_PROC_TASK_ENTRY_DIRECTORY &&
            !proc_append(relative, &counted, sizeof(relative),
                         proc_task_names[which]))
            return AETHER_POSIX_NAME_TOO_LONG;
    } else if (proc_is_process(identifier, &pid, &which)) {
        if (!proc_process_live(pid))
            return AETHER_NOT_FOUND;
        counted = proc_decimal(pid, relative, sizeof(relative));
        if (counted == 0 ||
            (which != 0 && !proc_append(relative, &counted, sizeof(relative),
                                        proc_process_names[which])))
            return AETHER_POSIX_NAME_TOO_LONG;
    } else {
        if (identifier < POSIX_PROC_IDENTIFIER_BASE ||
            identifier - POSIX_PROC_IDENTIFIER_BASE >= PROC_ENTRY_COUNT)
            return AETHER_NOT_FOUND;
        const char *name =
            proc_entries[identifier - POSIX_PROC_IDENTIFIER_BASE].path;
        counted = strlen(name);
        memcpy(relative, name, counted + 1);
    }
    size_t base = mount->names.lengths[0];
    if (base + counted + 2 > capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(path, mount->names.paths[0], base);
    size_t used = base;
    if (counted != 0) {
        /* The root's own name already ends in a separator. */
        if (path[used - 1] != '/')
            path[used++] = '/';
        memcpy(path + used, relative, counted);
        used += counted;
    }
    path[used] = 0;
    return AETHER_OK;
}

static int proc_stat(void *context, uint64_t identifier,
                     struct aether_archive_entry *entry) {
    (void)context;
    return proc_entry_of(identifier, entry);
}

/* Read one of the two texts. */
static int proc_read_bytes(void *context, uint64_t identifier, uint64_t offset,
                           uint8_t *bytes, size_t length, size_t *actual) {
    (void)context;
    struct aether_archive_entry entry;
    int result = proc_entry_of(identifier, &entry);
    if (result != AETHER_OK)
        return result;
    uint32_t type = entry.mode & 0170000U;
    if (type == 0040000U)
        return AETHER_POSIX_IS_DIRECTORY;
    /* A link's bytes are where it points, and they are read by resolving the
     * name rather than by reading the file: what a caller gets from opening one
     * is the file it leads to. */
    if (type == 0120000U)
        return AETHER_INVALID;
    /* Which text this is comes from the entry the identifier names -- from the
     * table for the tree's own files, and from the process table for a
     * process's. */
    enum posix_proc_kind kind;
    uint32_t pid = 0;
    unsigned int which = 0;
    /* A descriptor's own file is about the descriptor rather than about the
     * process, so it is answered from the number and not from a kind: the
     * entry's kind would be the directory it is listed under. */
    if (proc_is_fdinfo(identifier, &pid, &which)) {
        size_t made =
            proc_fdinfo_text((char *)bytes, length, (size_t)offset, pid, which);
        size_t from = (size_t)offset < made ? (size_t)offset : made;
        size_t available = made - from;
        *actual = available < length ? available : length;
        return AETHER_OK;
    }
    if (proc_is_task(identifier, &pid, &which))
        kind = proc_task_kinds[which];
    else if (proc_is_process(identifier, &pid, &which))
        kind = proc_process_kinds[which];
    else
        kind = proc_entries[identifier - POSIX_PROC_IDENTIFIER_BASE].kind;
    /* The text is made again for every read, into the caller's own buffer and
     * only from where it asked: there is nowhere to keep it, and keeping it
     * would be wrong anyway -- what it says is the mount table, and the mount
     * table is not the same two reads in a row. */
    size_t size;
    if (kind == POSIX_PROC_BOOT_ID) {
        /* The one file here whose text is not made again from state this server
         * already holds: it is a number drawn once and kept, so the drawing has
         * a way to fail that is worth reporting as a failure rather than as a
         * shorter file. */
        int made = proc_boot_id();
        if (made != AETHER_OK)
            return made;
        size = proc_window(proc_boot_id_text, sizeof(proc_boot_id_text),
                           (char *)bytes, length, (size_t)offset);
    } else if (kind == POSIX_PROC_CMDLINE)
        size = proc_cmdline((char *)bytes, length, (size_t)offset);
    else if (kind == POSIX_PROC_CAP_LAST_CAP)
        size = proc_cap_last_cap((char *)bytes, length, (size_t)offset);
    else if (kind == POSIX_PROC_OVERFLOW_ID)
        size = proc_overflow_id((char *)bytes, length, (size_t)offset);
    else if (kind == POSIX_PROC_NR_OPEN || kind == POSIX_PROC_FILE_MAX ||
             kind == POSIX_PROC_INOTIFY_WATCH_LIMIT)
        size = proc_limit(kind, (char *)bytes, length, (size_t)offset);
    else if (kind == POSIX_PROC_CPUINFO)
        size = proc_window(cpuinfo_text, cpuinfo_size, (char *)bytes, length,
                           (size_t)offset);
    else if (kind == POSIX_PROC_HOSTNAME)
        size = proc_hostname((char *)bytes, length, (size_t)offset);
    else if (kind == POSIX_PROC_MEMINFO) {
        /* The one file here whose numbers are not the server's to make up: how
         * much memory there is and how much is free are the kernel's to count,
         * and they are asked for here, at the read, so that what a program is
         * told is what the machine is doing rather than what it was doing when
         * the server started. */
        struct aether_kernel_info info;
        int asked = proc_memory(&info);
        if (asked != AETHER_OK)
            return asked;
        size = proc_meminfo((char *)bytes, length, (size_t)offset, &info);
    } else if (kind == POSIX_PROC_CGROUP)
        size = proc_cgroup((char *)bytes, length, (size_t)offset, pid);
    else if (kind == POSIX_PROC_OOM_SCORE_ADJ)
        size = proc_oom_score_adj((char *)bytes, length, (size_t)offset, pid);
    else if (kind == POSIX_PROC_STAT)
        size = proc_stat_line((char *)bytes, length, (size_t)offset, pid);
    else if (kind == POSIX_PROC_STATUS)
        size = proc_status((char *)bytes, length, (size_t)offset, pid);
    else if (kind == POSIX_PROC_TASK_CHILDREN || kind == POSIX_PROC_TASK_COMM ||
             kind == POSIX_PROC_TASK_STAT || kind == POSIX_PROC_TASK_STATUS) {
        uint32_t tid = 0;
        unsigned int task_entry = 0;
        if (!proc_is_task(identifier, &tid, &task_entry))
            return AETHER_NOT_FOUND;
        size = proc_task_text((char *)bytes, length, (size_t)offset, tid, kind);
    } else if (kind == POSIX_PROC_MOUNTINFO)
        size = posix_vfs_mountinfo((char *)bytes, length, (size_t)offset);
    else
        size = posix_vfs_mounts((char *)bytes, length, (size_t)offset);
    size_t from = (size_t)offset < size ? (size_t)offset : size;
    size_t available = size - from;
    *actual = available < length ? available : length;
    return AETHER_OK;
}

/* The one file here that takes bytes. */
static int proc_write_bytes(const struct posix_process *writer,
                            uint64_t identifier, uint64_t offset,
                            const uint8_t *bytes, size_t length,
                            size_t *actual) {
    uint32_t pid = 0;
    unsigned int which = 0;
    if (!proc_is_process(identifier, &pid, &which) ||
        proc_process_kinds[which] != POSIX_PROC_OOM_SCORE_ADJ)
        return AETHER_POSIX_READ_ONLY;
    /* The number is one number, so it is written from the start or not at all:
     * a write that landed anywhere else would leave two halves of two different
     * numbers in the same file. */
    if (offset != 0)
        return AETHER_INVALID;
    size_t cursor = 0;
    bool negative = false;
    uint64_t magnitude = 0;
    bool any = false;
    while (cursor < length && (bytes[cursor] == ' ' || bytes[cursor] == '\t' ||
                               bytes[cursor] == '\n' || bytes[cursor] == '\r'))
        ++cursor;
    if (cursor < length && (bytes[cursor] == '-' || bytes[cursor] == '+')) {
        negative = bytes[cursor] == '-';
        ++cursor;
    }
    while (cursor < length && bytes[cursor] >= '0' && bytes[cursor] <= '9') {
        any = true;
        /* Stopped at the first digit that puts it past the range rather than
         * after the whole number has been read: a magnitude that has stopped
         * meaning anything is one there is no point computing further. */
        if (magnitude > (uint64_t)PROC_OOM_SCORE_ADJ_MAX + 1)
            return AETHER_INVALID;
        magnitude = magnitude * 10 + (uint64_t)(bytes[cursor] - '0');
        ++cursor;
    }
    while (cursor < length && (bytes[cursor] == ' ' || bytes[cursor] == '\t' ||
                               bytes[cursor] == '\n' || bytes[cursor] == '\r'))
        ++cursor;
    /* Anything left over is not this number, and a write of nothing at all is
     * not one either: both are refused rather than read as zero. */
    if (!any || cursor != length)
        return AETHER_INVALID;
    int64_t value = negative ? -(int64_t)magnitude : (int64_t)magnitude;
    if (value < PROC_OOM_SCORE_ADJ_MIN || value > PROC_OOM_SCORE_ADJ_MAX)
        return AETHER_INVALID;
    bool privileged =
        writer != NULL && posix_capable(writer, AETHER_POSIX_CAP_SYS_RESOURCE);
    ulock_lock(&posix_process_pool.lock);
    struct posix_process *process = posix_find(pid);
    int result = AETHER_POSIX_NO_PROCESS;
    if (process != NULL) {
        result = AETHER_POSIX_PERMISSION;
        bool same_owner = writer != NULL && writer->euid == process->euid;
        if (privileged ||
            (same_owner && value >= process->oom_score_adjust_min)) {
            atomic_store_explicit(&process->oom_score_adjust, (int)value,
                                  memory_order_relaxed);
            if (privileged)
                process->oom_score_adjust_min = (int)value;
            *actual = length;
            result = AETHER_OK;
        }
    }
    ulock_unlock(&posix_process_pool.lock);
    return result;
}

static int proc_read(void *context, uint64_t identifier, uint64_t offset,
                     aether_handle_t memory, uint64_t memory_offset,
                     size_t length, size_t *actual) {
    uint8_t *bytes = umalloc(length == 0 ? 1 : length);
    if (bytes == NULL)
        return AETHER_NO_MEMORY;
    int result =
        proc_read_bytes(context, identifier, offset, bytes, length, actual);
    if (result == AETHER_OK && *actual != 0)
        result = aether_memory_write(memory, memory_offset, bytes, *actual);
    ufree(bytes);
    return result;
}

static int proc_write(void *context, const struct posix_process *process,
                      uint64_t identifier, uint64_t offset,
                      aether_handle_t memory, uint64_t memory_offset,
                      size_t length, size_t *actual) {
    (void)context;
    uint8_t *bytes = umalloc(length == 0 ? 1 : length);
    if (bytes == NULL)
        return AETHER_NO_MEMORY;
    int result = length == 0
                     ? AETHER_OK
                     : aether_memory_read(memory, memory_offset, bytes, length);
    if (result == AETHER_OK)
        result = proc_write_bytes(process, identifier, offset, bytes, length,
                                  actual);
    ufree(bytes);
    return result;
}

/* Truncating this generated number does not replace its computed bytes, and
 * Linux accepts every representable length as a no-op. */
static int proc_truncate(void *context, uint64_t identifier, uint64_t length) {
    (void)context;
    if (length > (uint64_t)INT64_MAX)
        return AETHER_INVALID;
    uint32_t pid = 0;
    unsigned int which = 0;
    if (!proc_is_process(identifier, &pid, &which) ||
        proc_process_kinds[which] != POSIX_PROC_OOM_SCORE_ADJ)
        return AETHER_POSIX_READ_ONLY;
    if (proc_process_for(pid) != NULL)
        return AETHER_OK;
    return AETHER_POSIX_NO_PROCESS;
}

/* A procfs has no room to report, and that is what it says. */
static int proc_stats(void *context, struct posix_filesystem_space *space) {
    (void)context;
    uint32_t pids[POSIX_PROCESS_LIMIT];
    size_t processes = proc_processes(pids, POSIX_PROCESS_LIMIT);
    /* The descriptors are counted the same way they are listed, which is what
     * `inodes` has to be: every number a process has open is a name under it,
     * and what a process has open is the only place that is written down. */
    size_t descriptors = 0;
    for (size_t index = 0; index < processes; ++index) {
        const struct posix_process *process = proc_process_for(pids[index]);
        if (process == NULL)
            continue;
        for (uint32_t descriptor = 0;
             descriptor < (uint32_t)AETHER_POSIX_FD_LIMIT; ++descriptor)
            if (process->descriptors[descriptor].description != NULL)
                ++descriptors;
    }
    *space = (struct posix_filesystem_space){
        .block_size = 0,
        .blocks = 0,
        .free_blocks = 0,
        .reserved_blocks = 0,
        .inodes = PROC_ENTRY_COUNT + processes * PROC_PROCESS_ENTRY_COUNT +
                  descriptors,
        .free_inodes = 0};
    return AETHER_OK;
}

static int proc_attach(void *context, const char *path) {
    return posix_vfs_name_add(&((struct posix_proc_mount *)context)->names,
                              path);
}

static int proc_detach(void *context, const char *path) {
    return posix_vfs_name_remove(&((struct posix_proc_mount *)context)->names,
                                 path);
}

static struct posix_file_events *proc_events(void *context,
                                             uint64_t identifier) {
    (void)context;
    return posix_procfs_mount_table(identifier) ? &posix_mount_events : NULL;
}

/* Not a read-only filesystem, though very nearly one. */
static const struct posix_filesystem procfs_filesystem = {
    .name = "proc",
    .read_only = false,
    .lookup = proc_lookup,
    .next = proc_next,
    .owns = proc_owns,
    .stat = proc_stat,
    .read = proc_read,
    .write = proc_write,
    .truncate = proc_truncate,
    .stats = proc_stats,
    .path = proc_path,
    .link_target = proc_link_target,
    .events = proc_events,
    .attach = proc_attach,
    .detach = proc_detach};

int posix_procfs_mount(const char *path,
                       const struct posix_mount_origin *origin) {
    if (path == NULL)
        return AETHER_LIMIT;
    /* The slot is taken last, and given back either way the mount can fail, so
     * a mount that was never made holds nothing. */
    size_t id = 0;
    struct posix_proc_mount *mount =
        session_pool_acquire(&proc_mount_pool, &id);
    if (mount == NULL)
        return AETHER_LIMIT;
    int result = posix_vfs_name_add(&mount->names, path);
    if (result != AETHER_OK) {
        session_pool_release(&proc_mount_pool, mount);
        return result;
    }
    result = posix_vfs_mount(path, &procfs_filesystem, mount, origin);
    if (result != AETHER_OK) {
        session_pool_release(&proc_mount_pool, mount);
        return result;
    }
    return AETHER_OK;
}
