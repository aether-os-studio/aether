#include "credential.h"
#include "nodes.h"
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/syscall.h>

static uint32_t page_size;

void posix_credential_init(uint32_t page) { page_size = page; }

/* The identity a process made by nobody starts with. */
void posix_credential_root(struct posix_process *process) {
    process->uid = 0;
    process->gid = 0;
    process->euid = 0;
    process->egid = 0;
    process->suid = 0;
    process->sgid = 0;
    process->group_count = 0;
    ulock_init(&process->capability_lock);
    process->capabilities =
        (struct posix_capabilities){.effective = AETHER_POSIX_CAP_ALL,
                                    .permitted = AETHER_POSIX_CAP_ALL,
                                    .bounding = AETHER_POSIX_CAP_ALL};
}

/* What a child is, which is what its parent was: a fork makes a second copy of
 * a program and not a second program, and an identity that a fork reset would
 * be a privilege that cloning could take away -- `fork` would be a way to lose
 * the root, and a program that had given a privilege up would get it back by
 * cloning, depending on which way the reset went. */
void posix_credential_inherit(struct posix_process *child,
                              struct posix_process *parent) {
    ulock_init(&child->capability_lock);
    ulock_lock(&parent->capability_lock);
    child->capabilities = parent->capabilities;
    ulock_unlock(&parent->capability_lock);
    child->uid = parent->uid;
    child->gid = parent->gid;
    child->euid = parent->euid;
    child->egid = parent->egid;
    child->suid = parent->suid;
    child->sgid = parent->sgid;
    child->group_count = parent->group_count;
    for (uint32_t index = 0; index < AETHER_POSIX_GROUPS_LIMIT; ++index)
        child->groups[index] = parent->groups[index];
}

struct posix_identity posix_credential_save(struct posix_process *process) {
    ulock_lock(&process->capability_lock);
    struct posix_identity saved = {.uid = process->uid,
                                   .gid = process->gid,
                                   .euid = process->euid,
                                   .egid = process->egid,
                                   .suid = process->suid,
                                   .sgid = process->sgid,
                                   .capabilities = process->capabilities};
    ulock_unlock(&process->capability_lock);
    return saved;
}

void posix_credential_restore(struct posix_process *process,
                              const struct posix_identity *saved) {
    ulock_lock(&process->capability_lock);
    process->uid = saved->uid;
    process->gid = saved->gid;
    process->euid = saved->euid;
    process->egid = saved->egid;
    process->suid = saved->suid;
    process->sgid = saved->sgid;
    struct posix_capabilities *caps = &process->capabilities;
    caps->permitted = saved->capabilities.permitted;
    caps->inheritable = saved->capabilities.inheritable;
    caps->bounding = saved->capabilities.bounding;
    caps->ambient = saved->capabilities.ambient;
    caps->securebits = saved->capabilities.securebits;
    caps->no_new_privs = saved->capabilities.no_new_privs;
    __atomic_store_n(&caps->effective, saved->capabilities.effective,
                     __ATOMIC_RELEASE);
    ulock_unlock(&process->capability_lock);
}

void posix_credential_setid(struct posix_process *process,
                            const struct posix_setid *asked) {
    ulock_lock(&process->capability_lock);
    struct posix_capabilities *caps = &process->capabilities;
    uint64_t previous = caps->permitted;
    bool privileged = !caps->no_new_privs && (asked->user || asked->group);
    if (!caps->no_new_privs) {
        if (asked->user)
            process->euid = asked->uid;
        if (asked->group)
            process->egid = asked->gid;
    }
    process->suid = process->euid;
    process->sgid = process->egid;
    if (privileged)
        caps->ambient = 0;
    uint64_t permitted = caps->ambient;
    uint64_t effective = caps->ambient;
    if ((caps->securebits & AETHER_POSIX_SEC_NOROOT) == 0 &&
        (process->uid == 0 || process->euid == 0)) {
        permitted |= caps->bounding | caps->inheritable;
        if (process->euid == 0)
            effective = permitted;
    }
    if (caps->no_new_privs) {
        permitted &= previous;
        effective &= permitted;
    }
    caps->permitted = permitted;
    caps->securebits &= ~AETHER_POSIX_SEC_KEEP_CAPS;
    __atomic_store_n(&caps->effective, effective, __ATOMIC_RELEASE);
    ulock_unlock(&process->capability_lock);
}

static bool group_member(uint32_t primary, const uint32_t *groups,
                         uint32_t count, uint32_t group) {
    if (group == primary)
        return true;
    for (uint32_t index = 0; index < count; ++index)
        if (groups[index] == group)
            return true;
    return false;
}

bool posix_credential_group(const struct posix_process *process,
                            uint32_t group) {
    return group_member(process->egid, process->groups, process->group_count,
                        group);
}

struct posix_file_identity
posix_credential_file_identity(const struct posix_process *process,
                               bool effective) {
    struct posix_file_identity identity = {
        .uid = effective ? process->euid : process->uid,
        .gid = effective ? process->egid : process->gid,
        .groups = process->groups,
        .group_count = process->group_count,
    };
    if (effective)
        identity.capabilities =
            __atomic_load_n(&process->capabilities.effective, __ATOMIC_ACQUIRE);
    else if (identity.uid == 0)
        identity.capabilities = process->capabilities.permitted;
    return identity;
}

bool posix_file_identity_group(const struct posix_file_identity *identity,
                               uint32_t group) {
    return group_member(identity->gid, identity->groups, identity->group_count,
                        group);
}

struct posix_owner posix_credential_owner(const struct posix_process *process) {
    return (struct posix_owner){.uid = process->euid, .gid = process->egid};
}

/* The bit of a mode the three classes start at. */
static uint32_t class_shift(const struct posix_file_identity *identity,
                            const struct aether_archive_entry *entry) {
    if (identity->uid == entry->uid)
        return 6;
    if (posix_file_identity_group(identity, entry->gid))
        return 3;
    return 0;
}

bool posix_file_identity_access(const struct posix_file_identity *identity,
                                const struct aether_archive_entry *entry,
                                uint32_t access) {
    bool allowed;
    if (!posix_nodes_access(identity, entry->identifier, access, &allowed)) {
        uint32_t wanted = access << class_shift(identity, entry);
        allowed = (entry->mode & wanted) == wanted;
    }
    if (allowed)
        return true;
    bool directory = (entry->mode & 0170000U) == 0040000U;
    if ((identity->capabilities &
         (UINT64_C(1) << AETHER_POSIX_CAP_DAC_OVERRIDE)) != 0 &&
        ((access & POSIX_ACCESS_EXECUTE) == 0 || directory ||
         (entry->mode & 0111U) != 0))
        return true;
    return (identity->capabilities &
            (UINT64_C(1) << AETHER_POSIX_CAP_DAC_READ_SEARCH)) != 0 &&
           (access & POSIX_ACCESS_WRITE) == 0 &&
           ((access & POSIX_ACCESS_EXECUTE) == 0 || directory);
}

bool posix_credential_access(const struct posix_process *process,
                             const struct aether_archive_entry *entry,
                             uint32_t access) {
    struct posix_file_identity identity =
        posix_credential_file_identity(process, true);
    return posix_file_identity_access(&identity, entry, access);
}

bool posix_credential_owns(const struct posix_process *process,
                           const struct aether_archive_entry *entry) {
    return process->euid == entry->uid ||
           posix_capable(process, AETHER_POSIX_CAP_FOWNER);
}

bool posix_credential_sticky(const struct posix_process *process,
                             const struct aether_archive_entry *directory,
                             const struct aether_archive_entry *victim) {
    if ((directory->mode & 01000U) == 0)
        return true;
    return posix_credential_owns(process, directory) ||
           posix_credential_owns(process, victim);
}

/* Whether this process may name `id` as one of its users. */
static bool user_permitted(const struct posix_process *process, uint32_t id) {
    return posix_capable(process, AETHER_POSIX_CAP_SETUID) ||
           id == process->uid || id == process->euid || id == process->suid;
}

/* The same for a group, where the identities a process has are the three it
 * goes by *and* the supplementary list: a person is in groups, and a process
 * that is one of those people may become one of them. */
static bool group_permitted(const struct posix_process *process, uint32_t id) {
    return posix_capable(process, AETHER_POSIX_CAP_SETGID) ||
           id == process->gid || id == process->egid || id == process->sgid;
}

/* Read three identities out of the request's slots, refusing a request that
 * names one that is not a number. */
static bool identities(const uint64_t *arguments, uint32_t *real,
                       uint32_t *effective, uint32_t *saved) {
    for (unsigned int index = 1; index <= 3; ++index)
        if (arguments[index] > UINT32_MAX)
            return false;
    *real = (uint32_t)arguments[1];
    *effective = (uint32_t)arguments[2];
    *saved = (uint32_t)arguments[3];
    return true;
}

/* The one-number form, which is `setuid` and `setgid`: what it writes depends
 * on who is asking, and that is the only reason it cannot be spelled by the
 * caller as the three-number form. */
static int change_one(struct posix_process *process, uint32_t wanted,
                      bool user) {
    if (wanted == AETHER_POSIX_CREDENTIAL_SAME)
        return AETHER_INVALID;
    bool permitted = user ? user_permitted(process, wanted)
                          : group_permitted(process, wanted);
    if (!permitted)
        return AETHER_POSIX_PERMISSION;
    bool privileged = posix_capable(process, user ? AETHER_POSIX_CAP_SETUID
                                                  : AETHER_POSIX_CAP_SETGID);
    if (user) {
        if (privileged) {
            process->uid = wanted;
            process->suid = wanted;
        }
        process->euid = wanted;
        return AETHER_OK;
    }
    if (privileged) {
        process->gid = wanted;
        process->sgid = wanted;
    }
    process->egid = wanted;
    return AETHER_OK;
}

/* The three-number form, which is `setresuid` and `setresgid`. */
static int change_all(struct posix_process *process, uint32_t real,
                      uint32_t effective, uint32_t saved, bool user) {
    bool same[3] = {real == AETHER_POSIX_CREDENTIAL_SAME,
                    effective == AETHER_POSIX_CREDENTIAL_SAME,
                    saved == AETHER_POSIX_CREDENTIAL_SAME};
    uint32_t named[3] = {real, effective, saved};
    for (unsigned int index = 0; index < 3; ++index) {
        if (same[index])
            continue;
        bool permitted = user ? user_permitted(process, named[index])
                              : group_permitted(process, named[index]);
        if (!permitted)
            return AETHER_POSIX_PERMISSION;
    }
    if (!same[0]) {
        if (user)
            process->uid = real;
        else
            process->gid = real;
    }
    if (!same[1]) {
        if (user)
            process->euid = effective;
        else
            process->egid = effective;
    }
    if (!same[2]) {
        if (user)
            process->suid = saved;
        else
            process->sgid = saved;
    }
    return AETHER_OK;
}

static int change(struct posix_process *process,
                  const struct aether_posix_control *control, bool user) {
    const uint64_t *arguments = control->arguments;
    uint32_t real = 0;
    uint32_t effective = 0;
    uint32_t saved = 0;
    if (!identities(arguments, &real, &effective, &saved))
        return AETHER_INVALID;
    if (arguments[0] == AETHER_POSIX_CREDENTIAL_SET_ONE) {
        /* The two slots the one-number form does not use are required to be
         * empty rather than ignored: a caller that filled them meant something
         * by them, and what it meant is a request this cannot answer. */
        if (arguments[2] != 0 || arguments[3] != 0)
            return AETHER_INVALID;
        return change_one(process, real, user);
    }
    if (arguments[0] != AETHER_POSIX_CREDENTIAL_SET)
        return AETHER_INVALID;
    return change_all(process, real, effective, saved, user);
}

/* The shape the two identity requests share, because they differ only in which
 * six numbers they are about. */
static int identity_request(struct posix_process *process,
                            struct aether_posix_control *control, bool user) {
    if (control->arguments[0] == AETHER_POSIX_CREDENTIAL_GET) {
        control->arguments[1] = user ? process->uid : process->gid;
        control->arguments[2] = user ? process->euid : process->egid;
        control->arguments[3] = user ? process->suid : process->sgid;
        return AETHER_OK;
    }
    struct posix_identity previous = posix_credential_save(process);
    int result = change(process, control, user);
    if (result == AETHER_OK) {
        if (user)
            posix_capability_uid_fixup(process, &previous);
        posix_publish(process);
    }
    return result;
}

int posix_credential_uid(struct posix_process *process,
                         struct aether_posix_control *control) {
    return identity_request(process, control, true);
}

int posix_credential_gid(struct posix_process *process,
                         struct aether_posix_control *control) {
    return identity_request(process, control, false);
}

/* The supplementary groups, which are the one part of the identity that is a
 * list and therefore the one part that does not fit in the slots. */
int posix_credential_groups(struct posix_process *process,
                            struct aether_posix_control *control,
                            aether_handle_t memory,
                            const struct aether_completion *completion) {
    uint64_t *arguments = control->arguments;
    size_t room = arguments[1] > SIZE_MAX / sizeof(uint32_t)
                      ? SIZE_MAX
                      : (size_t)arguments[1];
    if (arguments[0] == AETHER_POSIX_CREDENTIAL_GET) {
        if (room == 0) {
            arguments[1] = process->group_count;
            return AETHER_OK;
        }
        /* The room a reader asks with is its own buffer and is not this
         * system's limit: a program that reserves the room the C library
         * advertises is a program with room to spare, and refusing it for
         * asking for more than it will be given would refuse the ordinary way
         * of asking. */
        if (process->group_count > room)
            return AETHER_INVALID;
        size_t bytes = room * sizeof(uint32_t);
        if (completion->flags != AETHER_COMPLETION_MEMORY ||
            completion->offset != 0 || completion->length < bytes)
            return AETHER_INVALID;
        size_t size = (bytes + page_size - 1) & ~((size_t)page_size - 1);
        int64_t window = aether_map_any(0, memory, 0, size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (window < 0)
            return (int)window;
        memcpy((void *)(uintptr_t)window, process->groups, bytes);
        int unmapped = aether_unmap(0, (uint64_t)window, size);
        if (unmapped != AETHER_OK)
            return unmapped;
        arguments[1] = process->group_count;
        return AETHER_OK;
    }
    if (arguments[0] != AETHER_POSIX_CREDENTIAL_SET)
        return AETHER_INVALID;
    if (!posix_capable(process, AETHER_POSIX_CAP_SETGID))
        return AETHER_POSIX_PERMISSION;
    if (room > AETHER_POSIX_GROUPS_LIMIT)
        return AETHER_INVALID;
    if (room == 0) {
        process->group_count = 0;
        posix_publish(process);
        return AETHER_OK;
    }
    size_t bytes = room * sizeof(uint32_t);
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < bytes)
        return AETHER_INVALID;
    size_t size = (bytes + page_size - 1) & ~((size_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    memcpy(process->groups, (const void *)(uintptr_t)window, bytes);
    int unmapped = aether_unmap(0, (uint64_t)window, size);
    if (unmapped != AETHER_OK)
        return unmapped;
    process->group_count = (uint32_t)room;
    posix_publish(process);
    return AETHER_OK;
}
