#include "sqlite-aether.h"
#include "journal.h"
#include <aether/boot.h>
#include <aether/fs.h>
#include <aether/info.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <sqlite3.h>

#define PATH_CAPACITY 1024U
#define TRANSFER_SIZE 65536U

struct native_file {
    sqlite3_file base;
    uint64_t inode, token;
    int level;
    bool readonly;
};

static struct fs_session fs;
static struct ulock fs_lock = ULOCK_INITIALIZER;
static uint8_t *window;
static uint64_t next_token;
static bool measuring;
static struct sqlite3_aether_io_stats io_stats;

static uint64_t measure_start(void) {
    return measuring ? (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) : 0;
}

static void measure_end(struct sqlite3_aether_io_counter *counter,
                        uint64_t start, uint32_t bytes) {
    ++counter->calls;
    counter->bytes += bytes;
    counter->nanoseconds +=
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) - start;
}

void sqlite3_aether_io_measure(struct sqlite3_aether_io_stats *result) {
    ulock_lock(&fs_lock);
    if (result)
        *result = io_stats;
    else
        io_stats = (struct sqlite3_aether_io_stats){0};
    measuring = !result;
    ulock_unlock(&fs_lock);
}

static int status_code(int status, int io_error) {
    switch (status) {
    case AETHER_OK:
        return SQLITE_OK;
    case AETHER_BUSY:
        return SQLITE_BUSY;
    case AETHER_NO_MEMORY:
        return SQLITE_NOMEM;
    case AETHER_NO_SPACE:
        return SQLITE_FULL;
    case AETHER_DENIED:
        return SQLITE_READONLY;
    default:
        return io_error;
    }
}

/* All RPCs share a single session and transfer window. Hold fs_lock over
 * each operation, including window preparation and consumption. */
static int io(uint32_t op, uint64_t inode, uint64_t offset, uint32_t mode,
              uint32_t length, uint32_t *done) {
    struct fs_command command = {.operation = op,
                                 .inode = inode,
                                 .position = offset,
                                 .mode = mode,
                                 .length = length};
    uint64_t start = measure_start();
    int status = fs_control(&fs, &command, done);
    if (measuring) {
        struct sqlite3_aether_io_counter *counter = &io_stats.metadata;
        if (op == AETHER_FS_FETCH)
            counter = &io_stats.read;
        else if (op == AETHER_FS_COMMIT)
            counter = &io_stats.write;
        else if (op == AETHER_FS_FLUSH)
            counter = &io_stats.flush;
        measure_end(counter, start, !status && done ? *done : 0);
    }
    return status;
}

static int lock_rpc(struct device_rpc *rpc) {
    uint64_t start = measure_start();
    int status = device_control(&fs.device, rpc);
    if (measuring)
        measure_end(&io_stats.lock, start, 0);
    return status;
}

static int metadata(uint32_t op, uint64_t dir, const char *name, size_t length,
                    struct aether_fs_stat *stat) {
    if (length > AETHER_FS_NAME_MAX)
        return AETHER_LIMIT;
    uint32_t capacity = sizeof(*stat);
    if (name) {
        memcpy(window, name, length);
        window[length] = 0;
        if (capacity < length + 1)
            capacity = (uint32_t)length + 1;
    }
    uint32_t done;
    int status =
        io(op, dir, 0, op == AETHER_FS_CREATE ? 0600 : 0, capacity, &done);
    if (!status && stat) {
        if (done != sizeof(*stat))
            return AETHER_FAULT;
        memcpy(stat, window, sizeof(*stat));
    }
    return status;
}

/* Relative database names are relative to the selected volume root. Reject
 * aliases through symlinks so journals and their databases share a pathname. */
static int full_path(sqlite3_vfs *vfs, const char *path, int capacity,
                     char *out) {
    (void)vfs;
    int used = 0;
    while (*path) {
        while (*path == '/')
            ++path;
        const char *start = path;
        while (*path && *path != '/')
            ++path;
        size_t size = (size_t)(path - start);
        if (size == 0 || (size == 1 && start[0] == '.'))
            continue;
        if ((size == 2 && start[0] == '.' && start[1] == '.') ||
            size > AETHER_FS_NAME_MAX || capacity - used <= (int)size + 1)
            return SQLITE_CANTOPEN;
        out[used++] = '/';
        memcpy(out + used, start, size);
        used += (int)size;
    }
    if (!used)
        return SQLITE_CANTOPEN;
    out[used] = 0;
    return SQLITE_OK;
}

static int parent_of(const char *path, uint64_t *dir, const char **leaf) {
    *dir = AETHER_FS_ROOT;
    const char *part = path + 1;
    for (const char *p = part; *p; ++p) {
        if (*p != '/')
            continue;
        struct aether_fs_stat stat;
        int status =
            metadata(AETHER_FS_LOOKUP, *dir, part, (size_t)(p - part), &stat);
        if (status)
            return status;
        if ((stat.mode & TREE_KIND) != TREE_DIRECTORY)
            return AETHER_WRONG_TYPE;
        *dir = stat.inode;
        part = p + 1;
    }
    *leaf = part;
    return AETHER_OK;
}

static int lock_change(struct native_file *file, int level) {
    if (file->level == level)
        return SQLITE_OK;
    struct device_rpc rpc = {
        .method = AETHER_FS_LOCK_SET,
        .arg = {file->inode, file->token, (uint64_t)level}};
    int error = level < file->level ? SQLITE_IOERR_UNLOCK : SQLITE_IOERR_LOCK;
    int status = lock_rpc(&rpc);
    if (!status)
        file->level = level;
    /* EXCLUSIVE can acquire a server-side PENDING lock and return BUSY. */
    else if (status == AETHER_BUSY && rpc.arg[2] <= AETHER_FS_PENDING)
        file->level = (int)rpc.arg[2];
    return status_code(status, error);
}

static int file_unlock(sqlite3_file *base, int level) {
    struct native_file *file = (struct native_file *)base;
    ulock_lock(&fs_lock);
    int rc = lock_change(file, level);
    ulock_unlock(&fs_lock);
    return rc;
}

static int file_close(sqlite3_file *base) {
    return file_unlock(base, SQLITE_LOCK_NONE);
}

static int file_lock(sqlite3_file *base, int level) {
    struct native_file *file = (struct native_file *)base;
    ulock_lock(&fs_lock);
    int rc = level <= file->level ? SQLITE_OK : lock_change(file, level);
    ulock_unlock(&fs_lock);
    return rc;
}

static int file_reserved(sqlite3_file *base, int *reserved) {
    struct native_file *file = (struct native_file *)base;
    struct device_rpc rpc = {.method = AETHER_FS_LOCK_QUERY,
                             .arg = {file->inode}};
    ulock_lock(&fs_lock);
    int status = lock_rpc(&rpc);
    ulock_unlock(&fs_lock);
    *reserved = !status && rpc.arg[0] >= AETHER_FS_RESERVED;
    return status_code(status, SQLITE_IOERR_CHECKRESERVEDLOCK);
}

static int transfer(struct native_file *file, void *data, int length,
                    sqlite3_int64 offset, bool write) {
    if (offset < 0 || (uint64_t)offset + (unsigned)length > UINT32_MAX)
        return write ? SQLITE_FULL : SQLITE_IOERR_READ;
    uint8_t *bytes = data;
    while (length) {
        uint32_t size =
            (unsigned)length < TRANSFER_SIZE ? (unsigned)length : TRANSFER_SIZE;
        if (write)
            memcpy(window, bytes, size);
        uint32_t done;
        int status = io(write ? AETHER_FS_COMMIT : AETHER_FS_FETCH, file->inode,
                        (uint64_t)offset, 0, size, &done);
        if (status)
            return status_code(status,
                               write ? SQLITE_IOERR_WRITE : SQLITE_IOERR_READ);
        if (!write) {
            memcpy(bytes, window, done);
            if (done < size) {
                memset(bytes + done, 0, (size_t)length - done);
                return SQLITE_IOERR_SHORT_READ;
            }
        } else if (!done) {
            return SQLITE_IOERR_WRITE;
        }
        bytes += done;
        length -= (int)done;
        offset += done;
    }
    return SQLITE_OK;
}

static int file_read(sqlite3_file *base, void *data, int size,
                     sqlite3_int64 offset) {
    ulock_lock(&fs_lock);
    int rc = transfer((struct native_file *)base, data, size, offset, false);
    ulock_unlock(&fs_lock);
    return rc;
}

static int file_write(sqlite3_file *base, const void *data, int size,
                      sqlite3_int64 offset) {
    struct native_file *file = (struct native_file *)base;
    if (file->readonly)
        return SQLITE_READONLY;
    ulock_lock(&fs_lock);
    int rc = transfer(file, (void *)data, size, offset, true);
    ulock_unlock(&fs_lock);
    return rc;
}

static int file_truncate(sqlite3_file *base, sqlite3_int64 size) {
    struct native_file *file = (struct native_file *)base;
    if (file->readonly)
        return SQLITE_READONLY;
    if (size < 0 || size > UINT32_MAX)
        return SQLITE_FULL;
    ulock_lock(&fs_lock);
    int status =
        io(AETHER_FS_TRUNCATE, file->inode, (uint64_t)size, 0, 0, NULL);
    ulock_unlock(&fs_lock);
    return status_code(status, SQLITE_IOERR_TRUNCATE);
}

static int file_size(sqlite3_file *base, sqlite3_int64 *size) {
    struct native_file *file = (struct native_file *)base;
    struct aether_fs_stat stat;
    ulock_lock(&fs_lock);
    int status = metadata(AETHER_FS_STAT, file->inode, NULL, 0, &stat);
    ulock_unlock(&fs_lock);
    if (!status)
        *size = (sqlite3_int64)stat.size;
    return status_code(status, SQLITE_IOERR_FSTAT);
}

static int file_sync(sqlite3_file *base, int flags) {
    (void)base;
    (void)flags;
    ulock_lock(&fs_lock);
    int status = io(AETHER_FS_FLUSH, 0, 0, 0, 0, NULL);
    ulock_unlock(&fs_lock);
    return status_code(status, SQLITE_IOERR_FSYNC);
}

static int journal_write(struct native_file *file,
                         const struct aether_sqlite_journal_record *record) {
    if (record->page_size > TRANSFER_SIZE - 8)
        return SQLITE_NOTFOUND;
    if (file->readonly)
        return SQLITE_READONLY;
    uint32_t length = record->page_size + 8;
    if (record->offset < 0 || (uint64_t)record->offset + length > UINT32_MAX)
        return SQLITE_FULL;
    ulock_lock(&fs_lock);
    memcpy(window, record->number, sizeof(record->number));
    memcpy(window + 4, record->page, record->page_size);
    memcpy(window + 4 + record->page_size, record->checksum,
           sizeof(record->checksum));
    uint32_t done;
    int status = io(AETHER_FS_COMMIT, file->inode, (uint64_t)record->offset, 0,
                    length, &done);
    ulock_unlock(&fs_lock);
    if (!status && done != length)
        return SQLITE_IOERR_WRITE;
    return status_code(status, SQLITE_IOERR_WRITE);
}

static int file_control(sqlite3_file *base, int operation, void *arg) {
    struct native_file *file = (struct native_file *)base;
    if (operation == AETHER_SQLITE_FCNTL_JOURNAL_RECORD)
        return journal_write(file, arg);
    if (operation != SQLITE_FCNTL_LOCKSTATE)
        return SQLITE_NOTFOUND;
    ulock_lock(&fs_lock);
    *(int *)arg = file->level;
    ulock_unlock(&fs_lock);
    return SQLITE_OK;
}

static int sector_size(sqlite3_file *base) {
    (void)base;
    return AETHER_PAGE_SIZE;
}

static int characteristics(sqlite3_file *base) {
    (void)base;
    return 0;
}

static const sqlite3_io_methods methods = {.iVersion = 1,
                                           .xClose = file_close,
                                           .xRead = file_read,
                                           .xWrite = file_write,
                                           .xTruncate = file_truncate,
                                           .xSync = file_sync,
                                           .xFileSize = file_size,
                                           .xLock = file_lock,
                                           .xUnlock = file_unlock,
                                           .xCheckReservedLock = file_reserved,
                                           .xFileControl = file_control,
                                           .xSectorSize = sector_size,
                                           .xDeviceCharacteristics =
                                               characteristics};

static int vfs_open(sqlite3_vfs *vfs, const char *path, sqlite3_file *base,
                    int flags, int *opened) {
    struct native_file *file = (struct native_file *)base;
    *file = (struct native_file){0};
    char full[PATH_CAPACITY];
    if (!path || (flags & (SQLITE_OPEN_DELETEONCLOSE | SQLITE_OPEN_WAL)) ||
        full_path(vfs, path, sizeof(full), full) != SQLITE_OK)
        return SQLITE_CANTOPEN;
    ulock_lock(&fs_lock);
    bool readonly = (flags & SQLITE_OPEN_READONLY) ||
                    !(fs.device.features & AETHER_FS_MUTATE);
    uint64_t dir;
    const char *leaf;
    struct aether_fs_stat stat;
    int status = window ? parent_of(full, &dir, &leaf) : AETHER_NOT_FOUND;
    if (!status) {
        size_t size = strlen(leaf);
        status = metadata(AETHER_FS_LOOKUP, dir, leaf, size, &stat);
        if (status == AETHER_NOT_FOUND && !readonly &&
            (flags & SQLITE_OPEN_CREATE)) {
            status = metadata(AETHER_FS_CREATE, dir, leaf, size, &stat);
            if (status == AETHER_EXISTS && !(flags & SQLITE_OPEN_EXCLUSIVE))
                status = metadata(AETHER_FS_LOOKUP, dir, leaf, size, &stat);
        } else if (!status && (flags & SQLITE_OPEN_EXCLUSIVE)) {
            status = AETHER_EXISTS;
        }
        if (!status && (stat.mode & TREE_KIND) != TREE_REGULAR)
            status = AETHER_WRONG_TYPE;
    }
    if (!status && next_token == UINT64_MAX)
        status = AETHER_LIMIT;
    if (!status) {
        file->base.pMethods = &methods;
        file->inode = stat.inode;
        file->token = ++next_token;
        file->readonly = readonly;
        if (opened)
            *opened = readonly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE;
    }
    ulock_unlock(&fs_lock);
    return status_code(status, SQLITE_CANTOPEN);
}

static int vfs_delete(sqlite3_vfs *vfs, const char *path, int sync_directory) {
    char full[PATH_CAPACITY];
    if (full_path(vfs, path, sizeof(full), full) != SQLITE_OK)
        return SQLITE_IOERR_DELETE;
    ulock_lock(&fs_lock);
    uint64_t dir;
    const char *leaf;
    int status = window ? parent_of(full, &dir, &leaf) : AETHER_NOT_FOUND;
    if (!status)
        status = metadata(AETHER_FS_UNLINK, dir, leaf, strlen(leaf), NULL);
    int rc = status == AETHER_NOT_FOUND
                 ? SQLITE_IOERR_DELETE_NOENT
                 : status_code(status, SQLITE_IOERR_DELETE);
    if (!status && sync_directory)
        rc = status_code(io(AETHER_FS_FLUSH, 0, 0, 0, 0, NULL),
                         SQLITE_IOERR_DIR_FSYNC);
    ulock_unlock(&fs_lock);
    return rc;
}

static int vfs_access(sqlite3_vfs *vfs, const char *path, int flags, int *out) {
    char full[PATH_CAPACITY];
    *out = 0;
    if (full_path(vfs, path, sizeof(full), full) != SQLITE_OK)
        return SQLITE_OK;
    ulock_lock(&fs_lock);
    uint64_t dir;
    const char *leaf;
    struct aether_fs_stat stat;
    int status = window ? parent_of(full, &dir, &leaf) : AETHER_NOT_FOUND;
    if (!status)
        status = metadata(AETHER_FS_LOOKUP, dir, leaf, strlen(leaf), &stat);
    if (!status && (stat.mode & TREE_KIND) == TREE_REGULAR)
        *out = flags != SQLITE_ACCESS_READWRITE ||
               (fs.device.features & AETHER_FS_MUTATE) != 0;
    ulock_unlock(&fs_lock);
    return status == AETHER_NOT_FOUND
               ? SQLITE_OK
               : status_code(status, SQLITE_IOERR_ACCESS);
}

static int randomness(sqlite3_vfs *vfs, int size, char *bytes) {
    (void)vfs;
    int done = 0;
    while (done < size) {
        unsigned amount = (unsigned)(size - done);
        if (amount > AETHER_INFO_RANDOM_MAX)
            amount = AETHER_INFO_RANDOM_MAX;
        int64_t got =
            aether_get_kernel_info(AETHER_INFO_RANDOM, 0, bytes + done, amount);
        if (got <= 0)
            break;
        done += (int)got;
    }
    return done;
}

static int sleep_us(sqlite3_vfs *vfs, int us) {
    (void)vfs;
    if (us <= 0)
        return 0;
    uint64_t until = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                     (unsigned)us * UINT64_C(1000);
    atomic_uint word = 0;
    struct aether_futex_wait wait = {.address = (uintptr_t)&word};
    while ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < until) {
        int status = aether_wait_sources(NULL, 0, &wait, 1, until);
        if (status != AETHER_OK && status != AETHER_INTERRUPTED &&
            status != AETHER_TIMED_OUT)
            break;
    }
    return us;
}

static int current_time(sqlite3_vfs *vfs, sqlite3_int64 *out) {
    (void)vfs;
    int64_t now = aether_clock(AETHER_CLOCK_REALTIME);
    if (now < 0)
        return SQLITE_ERROR;
    *out = INT64_C(210866760000000) + now / INT64_C(1000000);
    return SQLITE_OK;
}

static sqlite3_vfs native_vfs = {.iVersion = 2,
                                 .szOsFile = sizeof(struct native_file),
                                 .mxPathname = PATH_CAPACITY - 1,
                                 .zName = "aether",
                                 .xOpen = vfs_open,
                                 .xDelete = vfs_delete,
                                 .xAccess = vfs_access,
                                 .xFullPathname = full_path,
                                 .xRandomness = randomness,
                                 .xSleep = sleep_us,
                                 .xCurrentTimeInt64 = current_time};

int sqlite3_os_init(void) { return sqlite3_vfs_register(&native_vfs, 1); }

int sqlite3_os_end(void) {
    ulock_lock(&fs_lock);
    if (window)
        device_disconnect(&fs.device);
    window = NULL;
    next_token = 0;
    measuring = false;
    ulock_unlock(&fs_lock);
    return sqlite3_vfs_unregister(&native_vfs);
}

int sqlite3_aether_mount(const char *service) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || !boot->endpoint || !service || !*service)
        return SQLITE_MISUSE;
    int rc = sqlite3_initialize();
    if (rc)
        return rc;
    ulock_lock(&fs_lock);
    if (window) {
        rc = SQLITE_MISUSE;
    } else {
        int status = fs_connect(&fs, boot->endpoint, service, AETHER_FS_LOCKS,
                                TRANSFER_SIZE);
        if (!status)
            window = device_window(fs.window, 0, TRANSFER_SIZE);
        if (!window && !status) {
            device_disconnect(&fs.device);
            status = AETHER_FAULT;
        }
        rc = status_code(status, SQLITE_CANTOPEN);
    }
    ulock_unlock(&fs_lock);
    return rc;
}

_Static_assert((int)SQLITE_LOCK_NONE == (int)AETHER_FS_UNLOCKED &&
                   (int)SQLITE_LOCK_SHARED == (int)AETHER_FS_SHARED &&
                   (int)SQLITE_LOCK_RESERVED == (int)AETHER_FS_RESERVED &&
                   (int)SQLITE_LOCK_PENDING == (int)AETHER_FS_PENDING &&
                   (int)SQLITE_LOCK_EXCLUSIVE == (int)AETHER_FS_EXCLUSIVE,
               "SQLite and native filesystem lock levels");
