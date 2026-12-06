#ifndef POSIX_CREDENTIAL_H
#define POSIX_CREDENTIAL_H

#include "state.h"
#include "vfs.h"

/* Who a process is. */
void posix_credential_init(uint32_t page);
void posix_credential_root(struct posix_process *process);
void posix_credential_inherit(struct posix_process *child,
                              struct posix_process *parent);
bool posix_capable(const struct posix_process *process,
                   unsigned int capability);
int posix_capability_request(struct posix_process *process,
                             struct aether_posix_control *control);
int posix_prctl_request(struct posix_process *process,
                        struct aether_posix_control *control);
void posix_capability_uid_fixup(struct posix_process *process,
                                const struct posix_identity *previous);

/* Whether the group is effective or supplementary for file access. */
bool posix_credential_group(const struct posix_process *process,
                            uint32_t group);

/* Who a thing this process makes belongs to. */
struct posix_owner posix_credential_owner(const struct posix_process *process);

/* Apply exec identity and capability changes, including no_new_privs. */
void posix_credential_setid(struct posix_process *process,
                            const struct posix_setid *asked);

/* Keep the identity somewhere it can be put back from, and put it back. See
 * `struct posix_identity` for the one caller and why it needs them. */
struct posix_identity posix_credential_save(struct posix_process *process);
void posix_credential_restore(struct posix_process *process,
                              const struct posix_identity *saved);

/* What a caller wants to do with a file, as the three bits a mode has. */
#define POSIX_ACCESS_EXECUTE 1U
#define POSIX_ACCESS_WRITE 2U
#define POSIX_ACCESS_READ 4U

struct posix_file_identity {
    uint32_t uid, gid;
    const uint32_t *groups;
    uint32_t group_count;
    uint64_t capabilities;
};

struct posix_file_identity
posix_credential_file_identity(const struct posix_process *process,
                               bool effective);
bool posix_file_identity_group(const struct posix_file_identity *identity,
                               uint32_t group);
bool posix_file_identity_access(const struct posix_file_identity *identity,
                                const struct aether_archive_entry *entry,
                                uint32_t access);

/* Whether this process may do `access` to this entry, by its mode. */
bool posix_credential_access(const struct posix_process *process,
                             const struct aether_archive_entry *entry,
                             uint32_t access);

/* Whether this process may change what an entry *is*: its permissions, its
 * times, its owner. */
bool posix_credential_owns(const struct posix_process *process,
                           const struct aether_archive_entry *entry);

/* Whether the sticky bit of a directory lets this process take a name out of
 * it, or land a name on top of one that is already there. */
bool posix_credential_sticky(const struct posix_process *process,
                             const struct aether_archive_entry *directory,
                             const struct aether_archive_entry *victim);

int posix_credential_uid(struct posix_process *process,
                         struct aether_posix_control *control);
int posix_credential_gid(struct posix_process *process,
                         struct aether_posix_control *control);
int posix_credential_groups(struct posix_process *process,
                            struct aether_posix_control *control,
                            aether_handle_t memory,
                            const struct aether_completion *completion);

#endif
