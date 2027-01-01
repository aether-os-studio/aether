#pragma once
#include <sys/types.h>
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define _SC_CLK_TCK 1
#define _SC_PAGESIZE 2
#define _SC_OPEN_MAX 3
#define _SC_NPROCESSORS_ONLN 4
#define _SC_NPROCESSORS_CONF 5
#define _SC_PHYS_PAGES 6
#define _SC_AVPHYS_PAGES 7
int getpagesize(void);
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
extern char **environ;
ssize_t read(int, void *, size_t);
ssize_t write(int, const void *, size_t);
off_t lseek(int, off_t, int);
int fsync(int);
int close(int);
int dup(int);
int dup2(int, int);
int isatty(int);
char *ttyname(int);
int access(const char *, int);
int faccessat(int, const char *, int, int);
int chdir(const char *);
char *getcwd(char *, size_t);
int unlink(const char *);
int rmdir(const char *);
ssize_t readlink(const char *, char *, size_t);
int ftruncate(int, off_t);
int pipe(int *);
int pipe2(int *, int);
pid_t getpid(void);
pid_t gettid(void);
pid_t getppid(void);
pid_t getpgrp(void);
pid_t fork(void);
int execve(const char *, char *const *, char *const *);
int execv(const char *, char *const *);
int execvp(const char *, char *const *);
_Noreturn void _exit(int);
unsigned sleep(unsigned);
int usleep(unsigned);
unsigned alarm(unsigned);
long sysconf(int);
int gethostname(char *, size_t);
uid_t getuid(void);
gid_t getgid(void);
uid_t geteuid(void);
gid_t getegid(void);
int getgroups(int, gid_t *);
int setuid(uid_t);
int setgid(gid_t);
ssize_t pread(int, void *, size_t, off_t);
