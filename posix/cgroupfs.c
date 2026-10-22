#include "cgroupfs.h"
#include "state.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* The cgroup2 hierarchy. */

/* The room a number of a cgroup takes in an identifier: one byte for which
 * entry of the cgroup it is, and the rest for which cgroup. */
#define POSIX_CGROUP_STRIDE 256U
#define POSIX_CGROUP_DIRECTORY 255U

/* The files every cgroup has, in the order a listing of one reports them. */
enum posix_cgroup_file {
    POSIX_CGROUP_PROCS,
    POSIX_CGROUP_THREADS,
    POSIX_CGROUP_CONTROLLERS,
    POSIX_CGROUP_SUBTREE_CONTROL,
    POSIX_CGROUP_EVENTS,
    POSIX_CGROUP_TYPE,
    POSIX_CGROUP_STAT,
    POSIX_CGROUP_MAX_DEPTH,
    POSIX_CGROUP_MAX_DESCENDANTS,
    POSIX_CGROUP_FREEZE,
    POSIX_CGROUP_FILE_COUNT
};

/* What each of them is called and who may write to it. */
static const struct {
    const char *name;
    uint32_t mode;
} cgroup_files[POSIX_CGROUP_FILE_COUNT] = {
    {"cgroup.procs", 0100644U},
    {"cgroup.threads", 0100644U},
    {"cgroup.controllers", 0100444U},
    {"cgroup.subtree_control", 0100644U},
    {"cgroup.events", 0100444U},
    {"cgroup.type", 0100444U},
    {"cgroup.stat", 0100444U},
    {"cgroup.max.depth", 0100644U},
    {"cgroup.max.descendants", 0100644U},
    {"cgroup.freeze", 0100644U},
};

/* A cgroup. */
struct posix_cgroup {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    size_t parent;
    bool used;
};

/* The name a cgroup answers to, kept beside it rather than inside it for the
 * reason the node filesystems keep theirs this way: removing a directory is
 * then removing a name and a group, and neither moves the other. */
struct posix_cgroup_name {
    struct session_link link;
    size_t parent;
    size_t child;
    char name[AETHER_POSIX_NAME_MAX];
};

/* Where a process was put. A process that is in no group is in the root, which
 * is what makes the root the whole system rather than one more group in it. */
struct posix_cgroup_member {
    struct session_link link;
    size_t group;
    uint32_t pid;
};

/* A place this filesystem is mounted at. */
struct posix_cgroup_mount {
    struct session_link link;
    struct posix_mount_names names;
};

/* The groups, the names and the members are each a pool rather than a table of
 * fixed length: how many a machine has is what its programs make, and a number
 * written into the binary is a boot that stops being able to make a cgroup
 * while it is still making them -- which is what a boot with systemd does, one
 * cgroup for every unit it starts. */
#define CGROUP_GROUP_CHUNK 1U
#define CGROUP_NAME_CHUNK 8U
#define CGROUP_MEMBER_CHUNK 16U
#define CGROUP_MOUNT_CHUNK 1U
static struct session_pool group_pool = {.live = NULL,
                                         .free = NULL,
                                         .table = NULL,
                                         .table_capacity = 0,
                                         .next_id = 0,
                                         .id_limit = (size_t)-1,
                                         .element_size =
                                             sizeof(struct posix_cgroup),
                                         .chunk = CGROUP_GROUP_CHUNK,
                                         .live_count = 0};
static struct session_pool name_pool = {.live = NULL,
                                        .free = NULL,
                                        .table = NULL,
                                        .table_capacity = 0,
                                        .next_id = 0,
                                        .id_limit = (size_t)-1,
                                        .element_size =
                                            sizeof(struct posix_cgroup_name),
                                        .chunk = CGROUP_NAME_CHUNK,
                                        .live_count = 0};
static struct session_pool member_pool = {
    .live = NULL,
    .free = NULL,
    .table = NULL,
    .table_capacity = 0,
    .next_id = 0,
    .id_limit = (size_t)-1,
    .element_size = sizeof(struct posix_cgroup_member),
    .chunk = CGROUP_MEMBER_CHUNK,
    .live_count = 0};
static struct session_pool cgroup_mount_pool = {
    .live = NULL,
    .free = NULL,
    .table = NULL,
    .table_capacity = 0,
    .next_id = 0,
    .id_limit = (size_t)-1,
    .element_size = sizeof(struct posix_cgroup_mount),
    .chunk = CGROUP_MOUNT_CHUNK,
    .live_count = 0};
static bool started;

static const struct posix_filesystem cgroup_filesystem;

int posix_cgroupfs_init(void) {
    if (started)
        return AETHER_OK;
    /* The root is the hierarchy itself: every process is in it until it is put
     * somewhere, so there is one to be in before anything is mounted. */
    size_t id = 0;
    struct posix_cgroup *root = session_pool_acquire(&group_pool, &id);
    if (root == NULL)
        return AETHER_LIMIT;
    root->parent = 0;
    root->used = true;
    started = true;
    return AETHER_OK;
}

/* Two strings are the same when they are as long as each other and the bytes
 * agree. */
static bool same_text(const char *left, const char *right, size_t length) {
    return strlen(left) == length && memcmp(left, right, length) == 0;
}

/* Which of a cgroup's files a name is, or POSIX_CGROUP_FILE_COUNT when it is
 * not one of them. */
static unsigned int file_named(const char *name, size_t length) {
    for (unsigned int index = 0; index < POSIX_CGROUP_FILE_COUNT; ++index)
        if (same_text(cgroup_files[index].name, name, length))
            return index;
    return POSIX_CGROUP_FILE_COUNT;
}

/* The name entry that names a group, or NULL when none does. */
/* The name a group is known by, with the pool's lock held by the caller. */
static struct posix_cgroup_name *name_of_locked(size_t child) {
    for (struct session_link *link = name_pool.live; link != NULL;
         link = link->next) {
        struct posix_cgroup_name *candidate = (struct posix_cgroup_name *)link;
        if (candidate->child == child)
            return candidate;
    }
    return NULL;
}

static size_t child_named_locked(size_t parent, const char *name,
                                 size_t length) {
    for (struct session_link *link = name_pool.live; link != NULL;
         link = link->next) {
        struct posix_cgroup_name *candidate = (struct posix_cgroup_name *)link;
        if (candidate->parent == parent &&
            same_text(candidate->name, name, length))
            return candidate->child;
    }
    return SIZE_MAX;
}

static size_t child_named(size_t parent, const char *name, size_t length) {
    ulock_lock(&name_pool.lock);
    size_t child = child_named_locked(parent, name, length);
    ulock_unlock(&name_pool.lock);
    return child;
}

static size_t cgroup_children(size_t group) {
    size_t count = 0;
    ulock_lock(&name_pool.lock);
    for (struct session_link *link = name_pool.live; link != NULL;
         link = link->next)
        if (((struct posix_cgroup_name *)link)->parent == group)
            ++count;
    ulock_unlock(&name_pool.lock);
    return count;
}

/* Whether a process is one that is still in the cgroup it was put in, which is
 * the same question as whether it is still running. */
static bool pid_live(uint32_t pid) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        const struct posix_process *process = posix_processes[index];
        if (process != NULL && process->pid == pid)
            return process->state == AETHER_POSIX_RUNNING;
    }
    return false;
}

/* The entry for a process, with the pool's lock held by the caller. */
static struct posix_cgroup_member *member_of_locked(uint32_t pid) {
    for (struct session_link *link = member_pool.live; link != NULL;
         link = link->next) {
        struct posix_cgroup_member *candidate =
            (struct posix_cgroup_member *)link;
        if (candidate->pid == pid)
            return candidate;
    }
    return NULL;
}

/* Forget the members that have exited, so that the room they take can be used
 * again. */
static void member_prune(void) {
    ulock_lock(&member_pool.lock);
    for (struct session_link *link = member_pool.live; link != NULL;) {
        struct posix_cgroup_member *member = (struct posix_cgroup_member *)link;
        link = link->next;
        /* A member with no pid yet is one being *made* and not one whose
         * process has gone: `session_pool_acquire` puts the room on this list
         * and `member_add` writes the pid into it afterwards, so between those
         * two moments an entry sits here with nothing in it. */
        if (member->pid == 0)
            continue;
        if (!pid_live(member->pid))
            session_pool_release_locked(&member_pool, member);
    }
    ulock_unlock(&member_pool.lock);
}

static bool member_add(size_t group, uint32_t pid) {
    /* A slot a member that has left gave back is one the next can be taken
     * from, so the pool is swept when it has none rather than on every add: the
     * sweep is every member against every process, and there is no reason to
     * pay for it while there is room. */
    if (member_pool.free == NULL)
        member_prune();
    size_t id = 0;
    struct posix_cgroup_member *member =
        session_pool_acquire(&member_pool, &id);
    if (member == NULL)
        return false;
    member->group = group;
    member->pid = pid;
    return true;
}

/* Which group a process is in. A process that is in no group is in the root,
 * which is why the root is not asked of the table. */
static size_t group_of(uint32_t pid) {
    ulock_lock(&member_pool.lock);
    const struct posix_cgroup_member *member = member_of_locked(pid);
    size_t group = member == NULL ? 0 : member->group;
    ulock_unlock(&member_pool.lock);
    return group;
}

/* Whether a process is in a group, which it can only be while it is still in
 * the system: a name that has stopped answering belongs to no group, and a
 * group that holds only such names holds nothing. */
static bool pid_in_group(size_t group, uint32_t pid) {
    return pid_live(pid) && group_of(pid) == group;
}

int posix_cgroupfs_path(uint32_t pid, char *path, size_t capacity) {
    if (path == NULL || capacity < 2)
        return AETHER_INVALID;
    /* The path is written from its end backwards, one name at a time, because
     * that is the direction the names are chained: a group knows the group
     * above it and not the ones below, so walking up arrives at the leaf first
     * and at the root last, and the answer is read the other way round. */
    size_t used = capacity;
    path[--used] = 0;
    for (size_t group = group_of(pid); group != 0;) {
        /* The step and the two fields it needs -- the name and the parent to
         * walk up to -- are read under one hold of the lock, because the name
         * being taken is what the step is, and a group does not change its
         * parent: the answer is copied out and the lock goes back before the
         * next step is looked up, which is what keeps this from being a lock
         * taken once per name for the length of the whole path. */
        char step_name[AETHER_POSIX_NAME_MAX];
        size_t next = 0;
        ulock_lock(&name_pool.lock);
        const struct posix_cgroup_name *found = name_of_locked(group);
        /* A group that no name reaches cannot be made through this filesystem
         * -- a group is made by making its name -- so this is a tree that has
         * come apart rather than a path that is longer than most. */
        if (found == NULL) {
            ulock_unlock(&name_pool.lock);
            return AETHER_NOT_FOUND;
        }
        size_t length = strlen(found->name);
        memcpy(step_name, found->name, length + 1);
        next = found->parent;
        ulock_unlock(&name_pool.lock);
        if (used < length + 1)
            return AETHER_LIMIT;
        used -= length;
        memcpy(path + used, step_name, length);
        path[--used] = '/';
        group = next;
    }
    /* A process that was never put anywhere is in the root, and the root is one
     * name rather than no name: an empty path is a path to nothing. */
    if (used == capacity - 1)
        path[--used] = '/';
    /* What was built sits at the end of the buffer, because it was built there;
     * the caller asked for a path and not for where in its buffer it ended up,
     * so it is moved to the front -- the terminator with it. */
    size_t length = capacity - used;
    for (size_t index = 0; index < length; ++index)
        path[index] = path[used + index];
    return AETHER_OK;
}

/* Whether a group has anything in it, directly or below it. */
static bool group_populated_locked(size_t group) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        const struct posix_process *process = posix_processes[index];
        uint32_t pid = process != NULL ? process->pid : 0;
        if (pid != 0 && pid_in_group(group, pid))
            return true;
    }
    for (struct session_link *link = name_pool.live; link != NULL;
         link = link->next) {
        struct posix_cgroup_name *name = (struct posix_cgroup_name *)link;
        if (name->parent == group && group_populated_locked(name->child))
            return true;
    }
    return false;
}

/* Whether a group has anything in it, directly or below it. */
static bool group_populated(size_t group) {
    ulock_lock(&name_pool.lock);
    bool populated = group_populated_locked(group);
    ulock_unlock(&name_pool.lock);
    return populated;
}

/* The text a reader gets, built as it is handed out rather than kept: what a
 * cgroup reports is a fact about the system right now, and a copy taken when
 * the file was opened would be a fact about then. */
struct posix_cgroup_text {
    uint8_t *bytes;
    size_t capacity;
    size_t offset;
    size_t total;
};

static void put_bytes(struct posix_cgroup_text *text, const char *value,
                      size_t length) {
    for (size_t index = 0; index < length; ++index) {
        size_t at = text->total + index;
        if (text->bytes != NULL && at >= text->offset &&
            at - text->offset < text->capacity)
            text->bytes[at - text->offset] = (uint8_t)value[index];
    }
    text->total += length;
}

static void put_text(struct posix_cgroup_text *text, const char *value) {
    put_bytes(text, value, strlen(value));
}

static void put_number(struct posix_cgroup_text *text, uint64_t value) {
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (char)(value % 10));
        value /= 10;
    } while (value != 0 && count < sizeof(digits));
    for (size_t index = 0; index < count; ++index)
        put_bytes(text, &digits[count - 1 - index], 1);
}

/* Every process in a group and nothing else: the ones that were put there, and
 * the ones that were never put anywhere when the group is the root. */
static void put_members(struct posix_cgroup_text *text, size_t group) {
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        const struct posix_process *process = posix_processes[index];
        uint32_t pid = process != NULL ? process->pid : 0;
        if (pid == 0 || !pid_in_group(group, pid))
            continue;
        put_number(text, pid);
        put_text(text, "\n");
    }
}

static size_t group_descendants_locked(size_t group) {
    size_t count = 0;
    for (struct session_link *link = name_pool.live; link != NULL;
         link = link->next) {
        struct posix_cgroup_name *name = (struct posix_cgroup_name *)link;
        if (name->parent == group) {
            ++count;
            count += group_descendants_locked(name->child);
        }
    }
    return count;
}

/* How many groups are below this one. */
static size_t group_descendants(size_t group) {
    ulock_lock(&name_pool.lock);
    size_t count = group_descendants_locked(group);
    ulock_unlock(&name_pool.lock);
    return count;
}

static void cgroup_contents(unsigned int file, size_t group,
                            struct posix_cgroup_text *text) {
    switch (file) {
    case POSIX_CGROUP_PROCS:
    case POSIX_CGROUP_THREADS:
        /* Threads are processes here in the way that matters to this file: a
         * process on this system has one thread, and that thread is the
         * process. */
        put_members(text, group);
        return;
    case POSIX_CGROUP_CONTROLLERS:
        /* Nothing. */
        return;
    case POSIX_CGROUP_SUBTREE_CONTROL:
        /* What was enabled below this group, which is also nothing, and for the
         * same reason. */
        return;
    case POSIX_CGROUP_EVENTS:
        put_text(text, "populated ");
        put_number(text, group_populated(group) ? 1 : 0);
        put_text(text, "\nfrozen 0\n");
        return;
    case POSIX_CGROUP_TYPE:
        /* Every group here is a domain: the threaded kind is for a hierarchy
         * where a process's threads may sit in different groups, and a process
         * here is one thread and one group. */
        put_text(text, "domain\n");
        return;
    case POSIX_CGROUP_STAT:
        put_text(text, "nr_descendants ");
        put_number(text, (uint64_t)group_descendants(group));
        put_text(text, "\nnr_dying_descendants 0\n");
        return;
    case POSIX_CGROUP_MAX_DEPTH:
    case POSIX_CGROUP_MAX_DESCENDANTS:
        /* There is a limit -- the tree is a table in this server, and a table
         * has a size -- but it is not the one these two numbers are. */
        put_text(text, "max\n");
        return;
    case POSIX_CGROUP_FREEZE:
        put_text(text, "0\n");
        return;
    default:
        return;
    }
}

static size_t cgroup_size(size_t group, unsigned int file) {
    struct posix_cgroup_text text = {
        .bytes = NULL, .capacity = 0, .offset = 0, .total = 0};
    cgroup_contents(file, group, &text);
    return text.total;
}

/* Make the entry an identifier names. `which` is one of the files or
 * POSIX_CGROUP_DIRECTORY for the group's own directory. */
static int cgroup_entry(size_t group, unsigned int which,
                        struct aether_archive_entry *entry) {
    const struct posix_cgroup *record = session_pool_find(&group_pool, group);
    bool present = record != NULL && record->used;
    session_pool_put(&group_pool, record);
    if (!present)
        return AETHER_NOT_FOUND;
    bool directory = which == POSIX_CGROUP_DIRECTORY;
    *entry = (struct aether_archive_entry){
        .name = NULL,
        .data = NULL,
        .size = directory ? 0 : cgroup_size(group, which),
        .mode = directory ? 0040755U : cgroup_files[which].mode,
        .uid = 0,
        .gid = 0,
        .links = directory ? (uint32_t)(2 + cgroup_children(group)) : 1,
        .modified = 0,
        .identifier = POSIX_CGROUP_IDENTIFIER_BASE +
                      (uint64_t)group * POSIX_CGROUP_STRIDE + which,
        .device = 0};
    return AETHER_OK;
}

/* Which group and which of its files an identifier names. */
static bool cgroup_decoded(uint64_t identifier, size_t *group,
                           unsigned int *which) {
    if (identifier < POSIX_CGROUP_IDENTIFIER_BASE)
        return false;
    uint64_t offset = identifier - POSIX_CGROUP_IDENTIFIER_BASE;
    uint64_t index = offset / POSIX_CGROUP_STRIDE;
    uint32_t part = (uint32_t)(offset % POSIX_CGROUP_STRIDE);
    const struct posix_cgroup *record =
        session_pool_find(&group_pool, (size_t)index);
    bool present = record != NULL && record->used;
    session_pool_put(&group_pool, record);
    if (!present)
        return false;
    if (part >= POSIX_CGROUP_FILE_COUNT && part != POSIX_CGROUP_DIRECTORY)
        return false;
    *group = (size_t)index;
    *which = part;
    return true;
}

/* Resolve a relative path to the group and entry it names. */
static int cgroup_resolve(const char *relative, size_t *group,
                          unsigned int *which) {
    size_t index = 0;
    const char *cursor = relative;
    while (*cursor != 0) {
        size_t length = 0;
        while (cursor[length] != 0 && cursor[length] != '/')
            ++length;
        bool last = cursor[length] == 0;
        if (length == 0 || length >= AETHER_POSIX_NAME_MAX)
            return AETHER_NOT_FOUND;
        if (last) {
            unsigned int file = file_named(cursor, length);
            if (file < POSIX_CGROUP_FILE_COUNT) {
                *group = index;
                *which = file;
                return AETHER_OK;
            }
        }
        size_t child = child_named(index, cursor, length);
        if (child == SIZE_MAX)
            return AETHER_NOT_FOUND;
        index = child;
        cursor += length;
        if (*cursor == '/')
            ++cursor;
    }
    *group = index;
    *which = POSIX_CGROUP_DIRECTORY;
    return AETHER_OK;
}

static int cgroup_lookup(void *context, const char *path,
                         struct aether_archive_entry *entry) {
    const struct posix_cgroup_mount *mount = context;
    const char *relative = posix_vfs_name_relative(&mount->names, path);
    if (relative == NULL)
        return AETHER_NOT_FOUND;
    size_t group = 0;
    unsigned int which = 0;
    int result = cgroup_resolve(relative, &group, &which);
    if (result != AETHER_OK)
        return result;
    return cgroup_entry(group, which, entry);
}

/* What a directory holds: the files every group has, and then the groups below
 * it. */
static int cgroup_next(void *context, const char *path, uint64_t *position,
                       struct aether_archive_entry *entry,
                       char name[AETHER_POSIX_NAME_MAX]) {
    struct aether_archive_entry directory;
    int result = cgroup_lookup(context, path, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    size_t group = 0;
    unsigned int which = 0;
    if (!cgroup_decoded(directory.identifier, &group, &which))
        return AETHER_NOT_FOUND;
    size_t cursor = (size_t)*position;
    if (cursor < POSIX_CGROUP_FILE_COUNT) {
        unsigned int file = (unsigned int)cursor;
        size_t length = strlen(cgroup_files[file].name);
        memcpy(name, cgroup_files[file].name, length + 1);
        *position = cursor + 1;
        return cgroup_entry(group, file, entry);
    }
    size_t wanted = cursor - POSIX_CGROUP_FILE_COUNT;
    size_t listed = 0;
    /* The name and the number of the entry being listed are copied out under
     * the lock and the entry itself is made after it goes back: making an entry
     * is the layer's own work and asks this table nothing, and the listing is a
     * cursor into a list that is being walked -- what the cursor counts has to
     * be the list as it was when this answered. */
    bool taken = false;
    size_t child = 0;
    ulock_lock(&name_pool.lock);
    for (struct session_link *link = name_pool.live; link != NULL;
         link = link->next) {
        struct posix_cgroup_name *found = (struct posix_cgroup_name *)link;
        if (found->parent != group)
            continue;
        if (listed++ != wanted)
            continue;
        size_t length = strlen(found->name);
        memcpy(name, found->name, length + 1);
        child = found->child;
        taken = true;
        break;
    }
    ulock_unlock(&name_pool.lock);
    if (taken) {
        *position = cursor + 1;
        return cgroup_entry(child, POSIX_CGROUP_DIRECTORY, entry);
    }
    *position = (uint64_t)POSIX_CGROUP_FILE_COUNT + (uint64_t)listed;
    return AETHER_NOT_FOUND;
}

static bool cgroup_owns(void *context, uint64_t identifier) {
    (void)context;
    size_t group = 0;
    unsigned int which = 0;
    return cgroup_decoded(identifier, &group, &which);
}

static int cgroup_stat(void *context, uint64_t identifier,
                       struct aether_archive_entry *entry) {
    (void)context;
    size_t group = 0;
    unsigned int which = 0;
    if (!cgroup_decoded(identifier, &group, &which))
        return AETHER_NOT_FOUND;
    return cgroup_entry(group, which, entry);
}

static int cgroup_read_bytes(void *context, uint64_t identifier,
                             uint64_t offset, uint8_t *bytes, size_t length,
                             size_t *actual) {
    (void)context;
    size_t group = 0;
    unsigned int which = 0;
    if (!cgroup_decoded(identifier, &group, &which))
        return AETHER_NOT_FOUND;
    if (which == POSIX_CGROUP_DIRECTORY)
        return AETHER_POSIX_IS_DIRECTORY;
    struct posix_cgroup_text text = {.bytes = bytes,
                                     .capacity = length,
                                     .offset = (size_t)offset,
                                     .total = 0};
    cgroup_contents(which, group, &text);
    size_t from = (size_t)offset < text.total ? (size_t)offset : text.total;
    size_t available = text.total - from;
    *actual = available < length ? available : length;
    return AETHER_OK;
}

static bool is_space(uint8_t byte) {
    return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r';
}

/* How many processes a written list names, or a negative answer. */
static int cgroup_process_list(const uint8_t *bytes, size_t length,
                               uint32_t *pids, size_t limit) {
    size_t position = 0;
    size_t count = 0;
    while (position < length) {
        while (position < length && is_space(bytes[position]))
            ++position;
        if (position == length)
            break;
        if (bytes[position] < '0' || bytes[position] > '9')
            return AETHER_INVALID;
        uint64_t pid = 0;
        while (position < length && bytes[position] >= '0' &&
               bytes[position] <= '9') {
            pid = pid * 10 + (uint64_t)(bytes[position] - '0');
            if (pid > UINT32_MAX)
                return AETHER_INVALID;
            ++position;
        }
        if (position < length && !is_space(bytes[position]))
            return AETHER_INVALID;
        if (count == limit)
            return AETHER_LIMIT;
        if (pid == 0 || !pid_live((uint32_t)pid))
            return AETHER_POSIX_NO_PROCESS;
        pids[count++] = (uint32_t)pid;
    }
    return (int)count;
}

/* Move processes into a group. */
static int cgroup_move(size_t group, const uint8_t *bytes, size_t length,
                       size_t *actual) {
    uint32_t pids[POSIX_PROCESS_LIMIT];
    int counted = cgroup_process_list(bytes, length, pids, POSIX_PROCESS_LIMIT);
    if (counted < 0)
        return counted;
    for (int index = 0; index < counted; ++index) {
        /* A process is in one group, so one that was already written down
         * leaves the group it was in before it is put in this one. */
        /* Finding the old entry and giving it back is one critical section: the
         * search is for the entry this is about to release, so the release has
         * to be of the one that was found. */
        ulock_lock(&member_pool.lock);
        struct posix_cgroup_member *member = member_of_locked(pids[index]);
        if (member != NULL)
            session_pool_release_locked(&member_pool, member);
        ulock_unlock(&member_pool.lock);
        if (group != 0 && !member_add(group, pids[index]))
            return AETHER_LIMIT;
    }
    *actual = length;
    return AETHER_OK;
}

/* What a written controller list asks for. */
static int cgroup_subtree(size_t group, const uint8_t *bytes, size_t length,
                          size_t *actual) {
    (void)group;
    size_t position = 0;
    while (position < length) {
        while (position < length && is_space(bytes[position]))
            ++position;
        if (position == length)
            break;
        return AETHER_NOT_FOUND;
    }
    *actual = length;
    return AETHER_OK;
}

static int cgroup_write_bytes(void *context, uint64_t identifier,
                              uint64_t offset, const uint8_t *bytes,
                              size_t length, size_t *actual) {
    (void)context;
    size_t group = 0;
    unsigned int which = 0;
    if (!cgroup_decoded(identifier, &group, &which))
        return AETHER_NOT_FOUND;
    if (which == POSIX_CGROUP_DIRECTORY)
        return AETHER_POSIX_IS_DIRECTORY;
    /* Every file here is a value rather than a stream: what is written is the
     * whole of what the file says, and a write that starts anywhere but the
     * beginning is not a write to one of these. */
    if (offset != 0)
        return AETHER_INVALID;
    switch (which) {
    case POSIX_CGROUP_PROCS:
    case POSIX_CGROUP_THREADS:
        return cgroup_move(group, bytes, length, actual);
    case POSIX_CGROUP_SUBTREE_CONTROL:
        return cgroup_subtree(group, bytes, length, actual);
    case POSIX_CGROUP_FREEZE: {
        /* Nothing here can hold a process still: freezing is something a kernel
         * does to a process at a point it chooses, and there is no such point
         * here. */
        size_t position = 0;
        while (position < length && is_space(bytes[position]))
            ++position;
        if (position < length && bytes[position] == '0' &&
            (position + 1 == length || is_space(bytes[position + 1]))) {
            *actual = length;
            return AETHER_OK;
        }
        return AETHER_POSIX_NOT_SUPPORTED;
    }
    case POSIX_CGROUP_MAX_DEPTH:
    case POSIX_CGROUP_MAX_DESCENDANTS: {
        /* The value these report is "no limit", and writing that is asking for
         * what is already true. */
        size_t position = 0;
        while (position < length && is_space(bytes[position]))
            ++position;
        if (position + 3 == length && memcmp(bytes + position, "max", 3) == 0) {
            *actual = length;
            return AETHER_OK;
        }
        return AETHER_POSIX_NOT_SUPPORTED;
    }
    default:
        /* A file that reports what the system is doing is not one a program can
         * tell it to do something else. */
        return AETHER_POSIX_READ_ONLY;
    }
}

static int cgroup_read(void *context, uint64_t identifier, uint64_t offset,
                       aether_handle_t memory, uint64_t memory_offset,
                       size_t length, size_t *actual) {
    uint8_t *bytes = umalloc(length == 0 ? 1 : length);
    if (bytes == NULL)
        return AETHER_NO_MEMORY;
    int result =
        cgroup_read_bytes(context, identifier, offset, bytes, length, actual);
    if (result == AETHER_OK && *actual != 0)
        result = aether_memory_write(memory, memory_offset, bytes, *actual);
    ufree(bytes);
    return result;
}

static int cgroup_write(void *context, uint64_t identifier, uint64_t offset,
                        aether_handle_t memory, uint64_t memory_offset,
                        size_t length, size_t *actual) {
    uint8_t *bytes = umalloc(length == 0 ? 1 : length);
    if (bytes == NULL)
        return AETHER_NO_MEMORY;
    int result = length == 0
                     ? AETHER_OK
                     : aether_memory_read(memory, memory_offset, bytes, length);
    if (result == AETHER_OK)
        result = cgroup_write_bytes(context, identifier, offset, bytes, length,
                                    actual);
    ufree(bytes);
    return result;
}

/* Name a group that is already open. */
static int cgroup_path(void *context, uint64_t identifier, char *path,
                       size_t capacity) {
    const struct posix_cgroup_mount *mount = context;
    if (mount->names.count == 0)
        return AETHER_NOT_FOUND;
    size_t group = 0;
    unsigned int which = 0;
    if (!cgroup_decoded(identifier, &group, &which))
        return AETHER_NOT_FOUND;
    /* The names are chained leaf to root and a path is read the other way, so
     * the part below the mount point is measured by walking up and then written
     * by walking up again, each name placed before the one to its right. */
    size_t parts = 0;
    size_t letters = 0;
    if (which != POSIX_CGROUP_DIRECTORY) {
        ++parts;
        letters += strlen(cgroup_files[which].name);
    }
    /* The walk up is one critical section per pass: what it reads at each step
     * is a name and the parent to go to next, and a level that let the lock go
     * would be measuring a different chain than the one written below. */
    ulock_lock(&name_pool.lock);
    for (size_t step = group; step != 0;) {
        const struct posix_cgroup_name *found = name_of_locked(step);
        if (found == NULL) {
            ulock_unlock(&name_pool.lock);
            return AETHER_NOT_FOUND;
        }
        ++parts;
        letters += strlen(found->name);
        step = found->parent;
    }
    ulock_unlock(&name_pool.lock);
    size_t counted = parts == 0 ? 0 : letters + (parts - 1);
    size_t base = mount->names.lengths[0];
    if (base + (counted != 0 ? counted + 1 : 0) + 1 > capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(path, mount->names.paths[0], base);
    size_t used = base;
    if (counted != 0 && path[used - 1] != '/')
        path[used++] = '/';
    size_t at = used + counted;
    path[at] = 0;
    /* Placed from the right: the file first, because it is the last name in the
     * path, and then each group from the leaf up -- which leaves the root
     * leftmost, where a path begins. */
    if (which != POSIX_CGROUP_DIRECTORY) {
        const char *part = cgroup_files[which].name;
        size_t length = strlen(part);
        at -= length;
        memcpy(path + at, part, length);
        if (group != 0) {
            path[--at] = '/';
        }
    }
    ulock_lock(&name_pool.lock);
    for (size_t step = group; step != 0;) {
        const struct posix_cgroup_name *found = name_of_locked(step);
        if (found == NULL) {
            ulock_unlock(&name_pool.lock);
            return AETHER_NOT_FOUND;
        }
        size_t length = strlen(found->name);
        at -= length;
        memcpy(path + at, found->name, length);
        step = found->parent;
        if (step != 0)
            path[--at] = '/';
    }
    ulock_unlock(&name_pool.lock);
    /* The two walks measure and write the same names, so the writing arrives
     * exactly where the measuring said it would. */
    if (at != used)
        return AETHER_NOT_FOUND;
    return AETHER_OK;
}

/* Split a path into the directory holding it and its own name. */
static int split(const char *path, char *parent, size_t parent_capacity,
                 char *name, size_t name_capacity) {
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/')
        --length;
    size_t at = length;
    while (at > 0 && path[at - 1] != '/')
        --at;
    size_t leaf = length - at;
    if (leaf == 0 || leaf >= name_capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(name, path + at, leaf);
    name[leaf] = 0;
    size_t kept = at > 1 ? at - 1 : 1;
    if (kept >= parent_capacity)
        return AETHER_POSIX_NAME_TOO_LONG;
    memcpy(parent, path, kept);
    parent[kept] = 0;
    return AETHER_OK;
}

/* Make a group. */
static int cgroup_create(void *context, const char *path, uint32_t mode,
                         struct posix_owner owner,
                         struct aether_archive_entry *entry) {
    /* A group is the hierarchy's rather than anyone's: who asked for one is not
     * written down anywhere, and the entry this reports is made up out of the
     * table rather than stored, so there is nothing here for an owner to be
     * kept in. */
    (void)owner;
    if ((mode & 0170000U) != 0040000U)
        return AETHER_POSIX_READ_ONLY;
    char parent[AETHER_POSIX_PATH_MAX];
    char name[AETHER_POSIX_NAME_MAX];
    int result = split(path, parent, sizeof(parent), name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    if (file_named(name, strlen(name)) < POSIX_CGROUP_FILE_COUNT)
        return AETHER_EXISTS;
    struct aether_archive_entry directory;
    result = cgroup_lookup(context, parent, &directory);
    if (result != AETHER_OK)
        return result;
    if ((directory.mode & 0170000U) != 0040000U)
        return AETHER_POSIX_NOT_DIRECTORY;
    size_t holder = 0;
    unsigned int which = 0;
    if (!cgroup_decoded(directory.identifier, &holder, &which))
        return AETHER_NOT_FOUND;
    /* The slots are taken last, after everything that can refuse without one,
     * and the group before the name so that a name that could not be made
     * leaves no group behind it. */
    size_t slot = 0;
    struct posix_cgroup *group = session_pool_acquire(&group_pool, &slot);
    if (group == NULL)
        return AETHER_LIMIT;
    size_t name_id = 0;
    struct posix_cgroup_name *named =
        session_pool_acquire(&name_pool, &name_id);
    if (named == NULL) {
        session_pool_release(&group_pool, group);
        return AETHER_LIMIT;
    }
    group->parent = holder;
    group->used = true;
    named->parent = holder;
    named->child = slot;
    size_t length = strlen(name);
    memcpy(named->name, name, length + 1);
    return cgroup_entry(slot, POSIX_CGROUP_DIRECTORY, entry);
}

/* Remove a group. */
static int cgroup_unlink(void *context, const char *path, bool directory) {
    char parent[AETHER_POSIX_PATH_MAX];
    char name[AETHER_POSIX_NAME_MAX];
    int result = split(path, parent, sizeof(parent), name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    struct aether_archive_entry holding;
    result = cgroup_lookup(context, parent, &holding);
    if (result != AETHER_OK)
        return result;
    size_t holder = 0;
    unsigned int which = 0;
    if (!cgroup_decoded(holding.identifier, &holder, &which))
        return AETHER_NOT_FOUND;
    size_t group = child_named(holder, name, strlen(name));
    if (group == SIZE_MAX)
        return AETHER_NOT_FOUND;
    if (!directory)
        return AETHER_POSIX_IS_DIRECTORY;
    if (cgroup_children(group) != 0 || group_populated(group))
        return AETHER_POSIX_NOT_EMPTY;
    /* The name goes first and the group after it, so the tree a walk up sees
     * never has a group whose name is already gone. */
    /* The last thing the group is asked about and the last thing it is, done
     * under one hold: the name is taken away because the group is going, and
     * between the two a walk up from a process in it would be reading a tree
     * the group is halfway out of. */
    ulock_lock(&name_pool.lock);
    struct posix_cgroup_name *named = name_of_locked(group);
    if (named != NULL)
        session_pool_release_locked(&name_pool, named);
    ulock_unlock(&name_pool.lock);
    struct posix_cgroup *record = session_pool_find(&group_pool, group);
    if (record != NULL) {
        session_pool_release(&group_pool, record);
        /* The lookup's reference, and the pool's with it. */
        session_pool_put(&group_pool, record);
    }
    return AETHER_OK;
}

/* A cgroup holds nothing, so it has no room to report -- and it is right to say
 * so, because there is nothing a program can fill up. */
static int cgroup_stats(void *context, struct posix_filesystem_space *space) {
    (void)context;
    size_t made =
        atomic_load_explicit(&group_pool.next_id, memory_order_relaxed);
    size_t used = group_pool.live_count;
    *space = (struct posix_filesystem_space){.block_size = 0,
                                             .blocks = 0,
                                             .free_blocks = 0,
                                             .reserved_blocks = 0,
                                             .inodes = made,
                                             .free_inodes = made - used};
    return AETHER_OK;
}

static int cgroup_attach(void *context, const char *path) {
    return posix_vfs_name_add(&((struct posix_cgroup_mount *)context)->names,
                              path);
}

static int cgroup_detach(void *context, const char *path) {
    return posix_vfs_name_remove(&((struct posix_cgroup_mount *)context)->names,
                                 path);
}

static const struct posix_filesystem cgroup_filesystem = {
    .name = "cgroup2",
    .read_only = false,
    .lookup = cgroup_lookup,
    .next = cgroup_next,
    .create = cgroup_create,
    .unlink = cgroup_unlink,
    .owns = cgroup_owns,
    .stat = cgroup_stat,
    .read = cgroup_read,
    .write = cgroup_write,
    .stats = cgroup_stats,
    .path = cgroup_path,
    .attach = cgroup_attach,
    .detach = cgroup_detach};

int posix_cgroupfs_mount(const char *path,
                         const struct posix_mount_origin *origin) {
    if (!started)
        return AETHER_NOT_SUPPORTED;
    /* The slot is taken last, and given back either way the mount can fail, so
     * a mount that was never made holds nothing. */
    size_t id = 0;
    struct posix_cgroup_mount *mount =
        session_pool_acquire(&cgroup_mount_pool, &id);
    if (mount == NULL)
        return AETHER_LIMIT;
    int result = posix_vfs_name_add(&mount->names, path);
    if (result != AETHER_OK) {
        session_pool_release(&cgroup_mount_pool, mount);
        return result;
    }
    result = posix_vfs_mount(path, &cgroup_filesystem, mount, origin);
    if (result != AETHER_OK) {
        session_pool_release(&cgroup_mount_pool, mount);
        return result;
    }
    return AETHER_OK;
}
