#ifndef INIT_PROGRAM_H
#define INIT_PROGRAM_H

#include <aether/boot.h>
#include <stdbool.h>
#include <stddef.h>

/* The program the configuration starts first is the boot's reason for existing: the machine exists to run it, and once it is gone there is nothing left to supervise. */
uint32_t init_program_bootstrap_pid(void);
/* Its wait status, as waitpid reports it, once it has been reaped. */
uint64_t init_program_bootstrap_status(void);

int init_standard_streams(const struct aether_bootstrap *bootstrap,
                          aether_handle_t bus, const char *path, size_t page);
int init_program_environment(const char *assignment);
int init_program_start(const char *command, uint32_t flags);
/* Reaps finished POSIX programs. */
int init_program_poll(bool *failed, bool *session_failed, uint32_t *reaped);
bool init_programs_pending(void);

#endif
