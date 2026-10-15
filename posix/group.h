#ifndef POSIX_GROUP_H
#define POSIX_GROUP_H

#include "state.h"

struct posix_group_snapshot {
    uint32_t groups[POSIX_PROCESS_LIMIT];
    bool orphaned[POSIX_PROCESS_LIMIT];
    size_t count;
};

bool posix_group_exists(uint32_t group, uint32_t session);
bool posix_group_orphaned(uint32_t group);
void posix_groups_snapshot(struct posix_group_snapshot *snapshot);
void posix_groups_changed(const struct posix_group_snapshot *snapshot);
int64_t posix_group_identity(struct posix_process *process, uint32_t pid,
                             bool session);

#endif
