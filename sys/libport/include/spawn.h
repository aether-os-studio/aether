#pragma once
#include <sys/types.h>
typedef struct {
    void *opaque;
} posix_spawn_file_actions_t;
int posix_spawn_file_actions_init(posix_spawn_file_actions_t *);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *);
int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *, int);
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *, int, int);
int posix_spawnp(pid_t *, const char *, const posix_spawn_file_actions_t *,
                 const void *, char *const[], char *const[]);
