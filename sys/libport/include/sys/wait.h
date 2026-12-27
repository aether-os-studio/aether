#pragma once
#include <sys/types.h>
#define WNOHANG 1
#define WUNTRACED 2
#define WIFEXITED(s) (((s) & 127) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 255)
#define WTERMSIG(s) ((s) & 127)
#define WIFSIGNALED(s) (WTERMSIG(s) && WTERMSIG(s) != 127)
#define WIFSTOPPED(s) (((s) & 255) == 127)
#define WSTOPSIG(s) WEXITSTATUS(s)
#define WCOREDUMP(s) ((s) & 128)
pid_t waitpid(pid_t, int *, int);
pid_t wait(int *);
