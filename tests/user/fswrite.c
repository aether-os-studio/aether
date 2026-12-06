#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/fs.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

/* The kernel hands out addresses from half the user limit upwards, so a fixed
 * one has to stay below that: a 32-bit port's limit is a gigabyte. */
#define BUFFER_ADDRESS UINT64_C(0x10000000)
#define ROOT_INODE UINT64_C(2)
/* Large enough to need an indirect block at every supported block size: even
   with 4 KiB blocks the direct twelve run out before this much data. */
#define FILE_SIZE 100000U
#define CHUNK_SIZE 4096U

static aether_handle_t queue;
static const struct aether_queue_header *mapping;
static aether_handle_t memory;
static aether_handle_t session;
static uint64_t cookie = 1;

static uint8_t *buffer(void) { return (void *)BUFFER_ADDRESS; }

static uint8_t pattern(uint64_t offset) { return (uint8_t)(offset * 29U + 7U); }

static int receive(aether_handle_t *capability, uint32_t *flags,
                   uint32_t *length) {
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(6000000000);
    for (;;) {
        struct aether_completion completion;
        int result =
            aether_queue_receive(queue, mapping, &completion, capability);
        if (result == AETHER_OK) {
            struct aether_fs_control control;
            if (completion.cookie != cookie ||
                aether_fs_decode(&completion, &control) != AETHER_OK ||
                control.length > AETHER_FS_MAX_TRANSFER)
                return AETHER_INVALID;
            *flags = control.flags;
            *length = (uint32_t)control.length;
            return control.status;
        }
        if (result != AETHER_BUSY ||
            aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return result;
        (void)aether_queue_wait(queue, mapping, (uint64_t)deadline);
    }
}

/* Wait for the answer to the call just issued, and check that it is one. */
static int answer(uint32_t *result_length) {
    aether_handle_t capability;
    uint32_t flags = 0;
    int result = receive(&capability, &flags, result_length);
    if (result != AETHER_OK)
        return result;
    if (capability != 0)
        return AETHER_INVALID;
    if ((flags & AETHER_FS_WRITABLE) == 0)
        return AETHER_DENIED;
    return AETHER_OK;
}

/* Issue one request.  A length of zero means the operation carries no buffer,
   which is how TRUNCATE, FLUSH and CLOSE are sent. */
static int request(uint32_t operation, uint64_t inode, uint64_t offset,
                   uint32_t length, uint32_t *result_length) {
    ++cookie;
    int result = aether_fs_request(session, operation, inode, offset,
                                   length == 0 ? 0 : memory, 0, length, cookie);
    if (result != AETHER_OK)
        return result;
    return answer(result_length);
}

/* The same for the two operations that make a name, which carry the mode the
 * new inode is to have besides the name. */
static int create_request(uint32_t operation, uint64_t directory, uint32_t mode,
                          uint32_t uid, uint32_t gid, uint32_t length,
                          uint32_t *result_length) {
    ++cookie;
    int result = aether_fs_identity(session, operation, directory, memory,
                                    length, mode, uid, gid, cookie);
    if (result != AETHER_OK)
        return result;
    return answer(result_length);
}

/* Make a name with a mode and an owner the caller chose, and hand back the
 * inode the filesystem says it made. */
static int create_as(uint32_t operation, uint64_t directory, const char *name,
                     uint32_t mode, uint32_t uid, uint32_t gid,
                     struct aether_fs_stat *stat) {
    size_t size = strlen(name);
    if (size == 0 || size > AETHER_FS_NAME_MAX)
        return AETHER_INVALID;
    memset(buffer(), 0, sizeof(struct aether_fs_stat));
    memcpy(buffer(), name, size);
    uint32_t length = 0;
    int result =
        create_request(operation, directory, mode, uid, gid,
                       (uint32_t)sizeof(struct aether_fs_stat), &length);
    if (result != AETHER_OK)
        return result;
    if (length != sizeof(struct aether_fs_stat))
        return AETHER_INVALID;
    memcpy(stat, buffer(), sizeof(*stat));
    return AETHER_OK;
}

static int name_request(uint32_t operation, uint64_t directory,
                        const char *name, struct aether_fs_stat *stat) {
    size_t size = strlen(name);
    if (size == 0 || size > AETHER_FS_NAME_MAX)
        return AETHER_INVALID;
    memset(buffer(), 0, sizeof(struct aether_fs_stat));
    memcpy(buffer(), name, size);
    uint32_t length = 0;
    /* The two operations that make a name have to say what they are making,
     * because the filesystem has no way to work it out: what a file is, and who
     * it belongs to, is the caller's to decide. */
    int result =
        operation == AETHER_FS_CREATE || operation == AETHER_FS_MKDIR
            ? create_request(operation, directory,
                             operation == AETHER_FS_MKDIR ? 0755U : 0644U, 0, 0,
                             (uint32_t)sizeof(struct aether_fs_stat), &length)
            : request(operation, directory, 0,
                      (uint32_t)sizeof(struct aether_fs_stat), &length);
    if (result != AETHER_OK)
        return result;
    /* UNLINK answers with no payload at all; the rest answer with a stat. */
    if (length != sizeof(struct aether_fs_stat) &&
        !(operation == AETHER_FS_UNLINK && length == 0))
        return AETHER_INVALID;
    if (stat != NULL) {
        if (length != sizeof(*stat))
            return AETHER_INVALID;
        memcpy(stat, buffer(), sizeof(*stat));
    }
    return AETHER_OK;
}

static int stat_of(uint64_t inode, struct aether_fs_stat *stat) {
    uint32_t length = 0;
    int result = request(AETHER_FS_STAT, inode, 0,
                         (uint32_t)sizeof(struct aether_fs_stat), &length);
    if (result != AETHER_OK)
        return result;
    if (length != sizeof(*stat))
        return AETHER_INVALID;
    memcpy(stat, buffer(), sizeof(*stat));
    return AETHER_OK;
}

static int lookup(uint64_t directory, const char *name,
                  struct aether_fs_stat *stat) {
    return name_request(AETHER_FS_LOOKUP, directory, name, stat);
}

/* Write `size` bytes of the running pattern at `offset`, one chunk at a time
   so that both whole and partial blocks are exercised. */
static int write_pattern(uint64_t inode, uint64_t offset, uint32_t size) {
    uint64_t done = 0;
    while (done < size) {
        uint32_t chunk =
            size - done > CHUNK_SIZE ? CHUNK_SIZE : (uint32_t)(size - done);
        for (uint32_t index = 0; index < chunk; ++index)
            buffer()[index] = pattern(offset + done + index);
        uint32_t length = 0;
        int result =
            request(AETHER_FS_WRITE, inode, offset + done, chunk, &length);
        if (result != AETHER_OK || length != chunk)
            return result != AETHER_OK ? result : AETHER_FAULT;
        done += chunk;
    }
    return AETHER_OK;
}

static int check_pattern(uint64_t inode, uint64_t offset, uint32_t size) {
    uint32_t chunk =
        size < AETHER_FS_MAX_TRANSFER ? size : AETHER_FS_MAX_TRANSFER;
    uint64_t done = 0;
    while (done < size) {
        uint32_t amount = size - done < chunk ? (uint32_t)(size - done) : chunk;
        uint32_t length = 0;
        int result =
            request(AETHER_FS_READ, inode, offset + done, amount, &length);
        if (result != AETHER_OK || length != amount)
            return result != AETHER_OK ? result : AETHER_FAULT;
        for (uint32_t index = 0; index < amount; ++index) {
            if (buffer()[index] != pattern(offset + done + index))
                return AETHER_FAULT;
        }
        done += amount;
    }
    return AETHER_OK;
}

static bool name_matches(const struct aether_fs_dirent *entry,
                         const char *name) {
    size_t size = strlen(name);
    if (entry->name_length != size)
        return false;
    for (size_t index = 0; index < size; ++index) {
        if (entry->name[index] != name[index])
            return false;
    }
    return true;
}

static int readdir_find(uint64_t directory, const char *name, uint64_t *inode) {
    uint64_t offset = 0;
    for (unsigned int count = 0; count < 64; ++count) {
        uint32_t length = 0;
        int result =
            request(AETHER_FS_READDIR, directory, offset,
                    (uint32_t)sizeof(struct aether_fs_dirent), &length);
        if (result != AETHER_OK)
            return result;
        if (length == 0)
            break;
        if (length != sizeof(struct aether_fs_dirent))
            return AETHER_INVALID;
        struct aether_fs_dirent entry;
        memcpy(&entry, buffer(), sizeof(entry));
        if (entry.next <= offset)
            return AETHER_INVALID;
        if (name_matches(&entry, name)) {
            *inode = entry.inode;
            return AETHER_OK;
        }
        offset = entry.next;
    }
    return AETHER_NOT_FOUND;
}

/* Whether a name is absent, which is what a rename's two ends are asked about:
   the answer `lookup` gives for a name that is not there. */
static bool absent(uint64_t directory, const char *name) {
    return lookup(directory, name, NULL) == AETHER_NOT_FOUND;
}

/* A rename carries its two names in the region, the one being moved first and
 * the one it is to have second, and names the two directories out of band: the
 * one the first name is in travels in `offset` and the one the second is in is
 * the request's inode, exactly as every other call names the directory it works
 * in. */
static int rename_request(uint64_t from_parent, const char *from,
                          uint64_t to_parent, const char *to) {
    size_t from_size = strlen(from);
    size_t to_size = strlen(to);
    if (from_size == 0 || from_size > AETHER_FS_NAME_MAX || to_size == 0 ||
        to_size > AETHER_FS_NAME_MAX)
        return AETHER_INVALID;
    size_t total = from_size + 1 + to_size + 1;
    memset(buffer(), 0, total);
    memcpy(buffer(), from, from_size);
    memcpy(buffer() + from_size + 1, to, to_size);
    uint32_t length = 0;
    return request(AETHER_FS_RENAME, to_parent, from_parent, (uint32_t)total,
                   &length);
}

static int utimens_request(uint64_t inode,
                           const struct aether_fs_times *times) {
    memcpy(buffer(), times, sizeof(*times));
    uint32_t length = 0;
    return request(AETHER_FS_UTIMENS, inode, 0, (uint32_t)sizeof(*times),
                   &length);
}

static int check_symlink(uint32_t target_length, bool inline_target) {
    const char name[] = "wlink";
    char target[61];
    memset(target, 't', target_length);
    target[target_length] = 0;
    memcpy(buffer(), name, sizeof(name));
    memcpy(buffer() + sizeof(name), target, target_length + 1);
    uint32_t length = 0;
    int result = create_request(AETHER_FS_CREATE, ROOT_INODE, 0120777, 0, 0,
                                sizeof(name) + target_length + 1, &length);
    if (result != AETHER_OK || length != sizeof(struct aether_fs_stat))
        return result != AETHER_OK ? result : AETHER_FAULT;

    struct aether_fs_stat link;
    result = lookup(ROOT_INODE, name, &link);
    if (result != AETHER_OK || link.mode != 0120777 ||
        link.size != target_length || (link.blocks == 0) != inline_target)
        return result != AETHER_OK ? result : AETHER_FAULT;
    result = request(AETHER_FS_READ, link.inode, 0, target_length, &length);
    if (result != AETHER_OK || length != target_length ||
        memcmp(buffer(), target, length) != 0)
        return result != AETHER_OK ? result : AETHER_FAULT;
    return name_request(AETHER_FS_UNLINK, ROOT_INODE, name, NULL);
}

/* Which step a run got to, said out loud when one of them refuses. The check
   succeeds silently, so this is only ever read from a failing boot log. */
static int failed(const char *where, int result) {
    char text[96];
    size_t length = 0;
    const char *prefix = "fswrite: ";
    while (*prefix != 0)
        text[length++] = *prefix++;
    while (*where != 0)
        text[length++] = *where++;
    text[length++] = ' ';
    int value = result;
    if (value < 0 && value != AETHER_INVALID) {
        text[length++] = '-';
        value = -value;
    }
    if (value >= 100)
        text[length++] = (char)('0' + value / 100);
    if (value >= 10)
        text[length++] = (char)('0' + (value / 10) % 10);
    text[length++] = (char)('0' + value % 10);
    (void)aether_log_print(AETHER_LOG_INFO, text, length);
    return result;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, "fs/0", UINT64_C(5000000000));
    if (endpoint < 0)
        return (int)endpoint;
    int64_t handle = aether_queue_create(32);
    if (handle < 0)
        return (int)handle;
    queue = (uint64_t)handle;
    int64_t address = aether_queue_map(queue, 0, 0);
    if (address < 0)
        return (int)address;
    mapping = (const struct aether_queue_header *)(uintptr_t)address;
    int result = AETHER_OK;
    handle = aether_channel_create(queue);
    if (handle < 0)
        return (int)handle;
    result = aether_fs_connect((uint64_t)endpoint, (uint64_t)handle, cookie);
    if (result != AETHER_OK)
        return result;
    aether_handle_t capability;
    uint32_t flags = 0;
    uint32_t length = 0;
    result = receive(&capability, &flags, &length);
    if (result != AETHER_OK || capability == 0)
        return result != AETHER_OK ? result : AETHER_INVALID;
    session = capability;
    if ((flags & AETHER_FS_WRITABLE) == 0)
        return AETHER_DENIED;
    handle = aether_memory_create(AETHER_FS_MAX_TRANSFER,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    memory = (uint64_t)handle;
    result =
        aether_map_fixed(0, BUFFER_ADDRESS, memory, 0, AETHER_FS_MAX_TRANSFER,
                         AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result != AETHER_OK)
        return result;

    /* A file of more than twelve blocks, so the write path has to build an
       indirect block as well as the direct ones. */
    struct aether_fs_stat file;
    result = name_request(AETHER_FS_CREATE, ROOT_INODE, "wfile", &file);
    if (result != AETHER_OK || (file.mode & 0170000) != 0100000 ||
        file.links != 1 || file.size != 0)
        return result != AETHER_OK ? result : AETHER_INVALID;
    /* What a file is made with, and who it belongs to, is what it has
     * afterwards -- and the two are the same only because both travel. */
    struct aether_fs_stat specific;
    result = create_as(AETHER_FS_CREATE, ROOT_INODE, "wmode", 0640, 7, 11,
                       &specific);
    if (result != AETHER_OK || (specific.mode & 07777) != 0640 ||
        (specific.mode & 0170000) != 0100000 || specific.uid != 7 ||
        specific.gid != 11)
        return result != AETHER_OK ? result : AETHER_INVALID;
    /* And it is the same on the way back: an inode read again is an inode read,
     * and a mode that only the answer to the creation carried would be an
     * answer and not a fact. */
    struct aether_fs_stat reread;
    result = stat_of(specific.inode, &reread);
    if (result != AETHER_OK || reread.mode != specific.mode ||
        reread.uid != 7 || reread.gid != 11)
        return result != AETHER_OK ? result : AETHER_INVALID;
    struct aether_fs_stat socket;
    result = create_as(AETHER_FS_CREATE, ROOT_INODE, "wsocket", 0140600, 7, 11,
                       &socket);
    if (result != AETHER_OK || socket.mode != 0140600)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = lookup(ROOT_INODE, "wsocket", &reread);
    if (result != AETHER_OK || reread.mode != socket.mode ||
        reread.inode != socket.inode)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = name_request(AETHER_FS_UNLINK, ROOT_INODE, "wsocket", NULL);
    if (result != AETHER_OK)
        return result;
    result = check_symlink(59, true);
    if (result != AETHER_OK)
        return failed("inline symlink", result);
    result = check_symlink(60, false);
    if (result != AETHER_OK)
        return failed("block-backed symlink", result);
    result = name_request(AETHER_FS_CREATE, ROOT_INODE, "wfile", NULL);
    if (result != AETHER_EXISTS)
        return result == AETHER_OK ? AETHER_INVALID : result;
    uint64_t file_inode = file.inode;
    result = write_pattern(file_inode, 0, FILE_SIZE);
    if (result != AETHER_OK)
        return result;
    result = stat_of(file_inode, &file);
    if (result != AETHER_OK || file.size != FILE_SIZE ||
        file.blocks * 512 < FILE_SIZE)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = check_pattern(file_inode, 0, FILE_SIZE);
    if (result != AETHER_OK)
        return result;

    /* A directory, and a file inside it. */
    struct aether_fs_stat directory;
    result = name_request(AETHER_FS_MKDIR, ROOT_INODE, "wdir", &directory);
    if (result != AETHER_OK || (directory.mode & 0170000) != 0040000 ||
        directory.links != 2 || directory.size == 0)
        return result != AETHER_OK ? result : AETHER_INVALID;
    struct aether_fs_stat inner;
    result = name_request(AETHER_FS_CREATE, directory.inode, "inner", &inner);
    if (result != AETHER_OK || (inner.mode & 0170000) != 0100000)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = write_pattern(inner.inode, 0, 3000);
    if (result != AETHER_OK)
        return result;
    result = check_pattern(inner.inode, 0, 3000);
    if (result != AETHER_OK)
        return result;

    /* Both directories list what they should. */
    uint64_t found = 0;
    result = readdir_find(ROOT_INODE, "wfile", &found);
    if (result != AETHER_OK || found != file_inode)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = readdir_find(ROOT_INODE, "wdir", &found);
    if (result != AETHER_OK || found != directory.inode)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = readdir_find(directory.inode, "inner", &found);
    if (result != AETHER_OK || found != inner.inode)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = readdir_find(directory.inode, "wfile", &found);
    if (result != AETHER_NOT_FOUND)
        return result == AETHER_OK ? AETHER_INVALID : result;

    /* Removing a file, then an empty directory. */
    result = name_request(AETHER_FS_UNLINK, directory.inode, "inner", NULL);
    if (result != AETHER_OK)
        return result;
    result = lookup(directory.inode, "inner", NULL);
    if (result != AETHER_NOT_FOUND)
        return result == AETHER_OK ? AETHER_INVALID : result;
    struct aether_fs_stat empty;
    result = name_request(AETHER_FS_MKDIR, ROOT_INODE, "wempty", &empty);
    if (result != AETHER_OK)
        return result;
    result = name_request(AETHER_FS_UNLINK, ROOT_INODE, "wempty", NULL);
    if (result != AETHER_OK)
        return result;
    result = name_request(AETHER_FS_UNLINK, directory.inode, ".", NULL);
    if (result != AETHER_INVALID)
        return result == AETHER_OK ? AETHER_INVALID : result;

    /* Shrinking to nothing, then regrowing and cutting a block in half. */
    result = request(AETHER_FS_TRUNCATE, file_inode, 0, 0, &length);
    if (result != AETHER_OK)
        return result;
    result = stat_of(file_inode, &file);
    if (result != AETHER_OK || file.size != 0)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = write_pattern(file_inode, 0, 5000);
    if (result != AETHER_OK)
        return result;
    result = request(AETHER_FS_TRUNCATE, file_inode, 3000, 0, &length);
    if (result != AETHER_OK)
        return result;
    result = stat_of(file_inode, &file);
    if (result != AETHER_OK || file.size != 3000)
        return result != AETHER_OK ? result : AETHER_INVALID;
    result = check_pattern(file_inode, 0, 3000);
    if (result != AETHER_OK)
        return result;
    uint32_t zero = 0;
    result = request(AETHER_FS_READ, file_inode, 3000, 1, &zero);
    if (result != AETHER_OK || zero != 0)
        return result != AETHER_OK ? result : AETHER_FAULT;

    /* A name that is not taken. The file moves, and the inode it had is the
       inode the new name finds -- a rename changes names, not files. */
    result = rename_request(ROOT_INODE, "wfile", ROOT_INODE, "wrenamed");
    if (result != AETHER_OK)
        return failed("step1", result);
    if (!absent(ROOT_INODE, "wfile"))
        return failed("absent36", AETHER_INVALID);
    result = lookup(ROOT_INODE, "wrenamed", &file);
    if (result != AETHER_OK || file.inode != file_inode)
        return failed("step26", result != AETHER_OK ? result : AETHER_INVALID);
    result = check_pattern(file_inode, 0, 3000);
    if (result != AETHER_OK)
        return failed("step2", result);

    /* Into another directory, which is the one shape that has to correct the
     * ".." of what moved and to move a link count from one parent to the other.
     */
    result = name_request(AETHER_FS_MKDIR, ROOT_INODE, "wdest", &empty);
    if (result != AETHER_OK)
        return failed("step3", result);
    struct aether_fs_stat wdest = empty;
    result = rename_request(ROOT_INODE, "wrenamed", wdest.inode, "inner");
    if (result != AETHER_OK)
        return failed("step4", result);
    if (!absent(ROOT_INODE, "wrenamed"))
        return failed("absent37", AETHER_INVALID);
    result = lookup(wdest.inode, "inner", &file);
    if (result != AETHER_OK || file.inode != file_inode)
        return failed("step27", result != AETHER_OK ? result : AETHER_INVALID);
    result = check_pattern(file_inode, 0, 3000);
    if (result != AETHER_OK)
        return failed("step5", result);
    /* The file went in and the directory that received it has one more name. */
    result = stat_of(wdest.inode, &empty);
    if (result != AETHER_OK || empty.links != 2)
        return failed("step28", result != AETHER_OK ? result : AETHER_INVALID);

    /* Landing on a name that is already taken: the file that was there gives
       way, and what it named is gone from the filesystem entirely. */
    struct aether_fs_stat victim;
    result = name_request(AETHER_FS_CREATE, wdest.inode, "victim", &victim);
    if (result != AETHER_OK)
        return failed("step6", result);
    result = write_pattern(victim.inode, 0, 1200);
    if (result != AETHER_OK)
        return failed("step7", result);
    uint64_t victim_inode = victim.inode;
    result = rename_request(wdest.inode, "inner", wdest.inode, "victim");
    if (result != AETHER_OK)
        return failed("step8", result);
    if (!absent(wdest.inode, "inner"))
        return failed("absent38", AETHER_INVALID);
    result = lookup(wdest.inode, "victim", &victim);
    if (result != AETHER_OK || victim.inode != file_inode)
        return failed("step29", result != AETHER_OK ? result : AETHER_INVALID);
    result = check_pattern(file_inode, 0, 3000);
    if (result != AETHER_OK)
        return failed("step9", result);
    /* The inode that lost its only name was released rather than left behind,
     * so it no longer reads as a live file. */
    result = stat_of(victim_inode, &empty);
    if (result == AETHER_OK)
        return failed("gone41", AETHER_INVALID);

    /* A directory may be landed on only when it holds nothing, and the walk
       that decides that is the one an emptiness question runs. */
    result = name_request(AETHER_FS_MKDIR, ROOT_INODE, "wfull", &empty);
    if (result != AETHER_OK)
        return failed("step10", result);
    struct aether_fs_stat wfull = empty;
    result = name_request(AETHER_FS_MKDIR, ROOT_INODE, "wempty2", &empty);
    if (result != AETHER_OK)
        return failed("step11", result);
    result = name_request(AETHER_FS_CREATE, wfull.inode, "occupied", NULL);
    if (result != AETHER_OK)
        return failed("step12", result);
    result = rename_request(ROOT_INODE, "wempty2", ROOT_INODE, "wfull");
    if (result != AETHER_FS_NOT_EMPTY)
        return failed("step21", result == AETHER_OK ? AETHER_INVALID : result);
    /* A refusal leaves both names as they were: nothing moved, and nothing was
       taken away for having been asked. */
    if (absent(ROOT_INODE, "wempty2"))
        return failed("absent39", AETHER_INVALID);

    /* A file may not be landed on a directory, nor the reverse. */
    result = name_request(AETHER_FS_CREATE, ROOT_INODE, "wplain", NULL);
    if (result != AETHER_OK)
        return failed("step22", result);
    result = rename_request(wdest.inode, "victim", ROOT_INODE, "wfull");
    if (result != AETHER_FS_IS_DIRECTORY)
        return failed("step23", result == AETHER_OK ? AETHER_INVALID : result);
    result = rename_request(ROOT_INODE, "wempty2", ROOT_INODE, "wplain");
    if (result != AETHER_FS_NOT_DIRECTORY)
        return failed("step24", result == AETHER_OK ? AETHER_INVALID : result);
    /* Neither refusal moved anything. */
    if (absent(ROOT_INODE, "wplain") || absent(ROOT_INODE, "wempty2") ||
        absent(wdest.inode, "victim"))
        return failed("absent41", AETHER_INVALID);

    /* A directory with nothing in it may be landed on, and the one it
       displaces goes away. */
    result = name_request(AETHER_FS_MKDIR, ROOT_INODE, "wdisplaced", &empty);
    if (result != AETHER_OK)
        return failed("step13", result);
    uint64_t displaced = empty.inode;
    result = rename_request(ROOT_INODE, "wempty2", ROOT_INODE, "wdisplaced");
    if (result != AETHER_OK)
        return failed("step14", result);
    if (!absent(ROOT_INODE, "wempty2"))
        return failed("absent40", AETHER_INVALID);
    result = lookup(ROOT_INODE, "wdisplaced", &empty);
    if (result != AETHER_OK || empty.inode == displaced)
        return failed("step30", result != AETHER_OK ? result : AETHER_INVALID);
    /* The directory it displaced is gone the same way the file above was. */
    result = stat_of(displaced, &empty);
    if (result == AETHER_OK)
        return failed("gone42", AETHER_INVALID);

    /* A directory that changes parents has a ".." that still names the
       directory it came from until the rename corrects it. */
    result = name_request(AETHER_FS_MKDIR, wfull.inode, "nested", &empty);
    if (result != AETHER_OK)
        return failed("step15", result);
    struct aether_fs_stat nested = empty;
    result = rename_request(wfull.inode, "nested", ROOT_INODE, "moved");
    if (result != AETHER_OK)
        return failed("step16", result);
    result = lookup(ROOT_INODE, "moved", &empty);
    if (result != AETHER_OK || empty.inode != nested.inode)
        return failed("step31", result != AETHER_OK ? result : AETHER_INVALID);
    result = lookup(nested.inode, "..", &empty);
    if (result != AETHER_OK || empty.inode != ROOT_INODE)
        return failed("step32", result != AETHER_OK ? result : AETHER_INVALID);

    /* A name given to itself is answered without anything being written. */
    result = rename_request(ROOT_INODE, "moved", ROOT_INODE, "moved");
    if (result != AETHER_OK)
        return failed("step17", result);

    /* A missing name is the one thing a rename reports as not found. */
    result = rename_request(ROOT_INODE, "wmissing", ROOT_INODE, "wnowhere");
    if (result != AETHER_NOT_FOUND)
        return failed("step25", result == AETHER_OK ? AETHER_INVALID : result);

    /* Times are the other call that carries its argument inwards: four numbers,
     * two per stamp, with two markers standing in for "now" and "leave it". */
    struct aether_fs_times times = {.atime_seconds = 1000,
                                    .atime_nanoseconds = 0,
                                    .mtime_seconds = 2000,
                                    .mtime_nanoseconds = 0};
    result = utimens_request(file_inode, &times);
    if (result != AETHER_OK)
        return failed("step18", result);
    result = stat_of(file_inode, &file);
    if (result != AETHER_OK || file.atime != 1000 || file.mtime != 2000)
        return failed("step33", result != AETHER_OK ? result : AETHER_INVALID);
    /* "Now" is the filesystem's own clock, and it is asked for by the marker
       rather than by a time the caller happened to read. */
    times = (struct aether_fs_times){.atime_seconds = 0,
                                     .atime_nanoseconds = AETHER_FS_UTIME_NOW,
                                     .mtime_seconds = 0,
                                     .mtime_nanoseconds = AETHER_FS_UTIME_OMIT};
    result = utimens_request(file_inode, &times);
    if (result != AETHER_OK)
        return failed("step19", result);
    result = stat_of(file_inode, &file);
    if (result != AETHER_OK || file.mtime != 2000 || file.atime == 1000)
        return failed("step34", result != AETHER_OK ? result : AETHER_INVALID);
    uint64_t stamped = file.atime;
    /* Both omitted asks for nothing at all, and is answered all the same. */
    times = (struct aether_fs_times){.atime_seconds = 0,
                                     .atime_nanoseconds = AETHER_FS_UTIME_OMIT,
                                     .mtime_seconds = 0,
                                     .mtime_nanoseconds = AETHER_FS_UTIME_OMIT};
    result = utimens_request(file_inode, &times);
    if (result != AETHER_OK)
        return failed("step20", result);
    result = stat_of(file_inode, &file);
    if (result != AETHER_OK || file.atime != stamped || file.mtime != 2000)
        return failed("step35", result != AETHER_OK ? result : AETHER_INVALID);

    result = request(AETHER_FS_FLUSH, 0, 0, 0, &length);
    if (result != AETHER_OK)
        return result;
    result = request(AETHER_FS_CLOSE, 0, 0, 0, &length);
    if (result != AETHER_OK)
        return result;
    const char success[] = "fs: ext2 create/write/mkdir/unlink/truncate passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return AETHER_OK;
}
