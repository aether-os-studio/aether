#pragma once
#include <sys/types.h>
#include <time.h>
#include <sys/time.h>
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
int fchdir(int);
int futimens(int, const struct timespec[2]);
int futimesat(int, const char *, const struct timeval[2]);
int lutimes(const char *, const struct timeval[2]);
int utimes(const char *, const struct timeval[2]);
int mknod(const char *, mode_t, dev_t);
int mkfifo(const char *, mode_t);
int lchmod(const char *, mode_t);
int utimensat(int, const char *, const struct timespec[2], int);
char *getcwd(char *, size_t);
int unlink(const char *);
int rmdir(const char *);
ssize_t readlink(const char *, char *, size_t);
ssize_t readlinkat(int, const char *, char *, size_t);
int unlinkat(int, const char *, int);
int symlink(const char *, const char *);
int symlinkat(const char *, int, const char *);
int link(const char *, const char *);
int linkat(int, const char *, int, const char *, int);
int ftruncate(int, off_t);
int truncate(const char *, off_t);
int pipe(int *);
int pipe2(int *, int);
pid_t getpid(void);
pid_t gettid(void);
pid_t getppid(void);
pid_t getpgrp(void);
pid_t fork(void);
pid_t vfork(void);
pid_t setsid(void);
#define MFD_CLOEXEC 0x0001U
int posix_openpt(int);
int grantpt(int);
int unlockpt(int);
int memfd_create(const char *, unsigned int);
int nice(int);
int execve(const char *, char *const *, char *const *);
int execv(const char *, char *const *);
int execvp(const char *, char *const *);
_Noreturn void _exit(int);
unsigned sleep(unsigned);
int usleep(unsigned);
unsigned alarm(unsigned);
long sysconf(int);
#define _SC_GETPW_R_SIZE_MAX 70
#define _SC_GETGR_R_SIZE_MAX 71
#define _PC_NAME_MAX 3
#define _PC_PATH_MAX 4
long fpathconf(int, int);
long pathconf(const char *, int);
int gethostname(char *, size_t);
uid_t getuid(void);
gid_t getgid(void);
uid_t geteuid(void);
gid_t getegid(void);
int getgroups(int, gid_t *);
int setuid(uid_t);
int setgid(gid_t);
int chown(const char *, uid_t, gid_t);
int lchown(const char *, uid_t, gid_t);
int fchown(int, uid_t, gid_t);
ssize_t pread(int, void *, size_t, off_t);
ssize_t pwrite(int, const void *, size_t, off_t);
ssize_t copy_file_range(int, off_t *, int, off_t *, size_t, unsigned int);
int syncfs(int);
int sync_file_range(int, off_t, off_t, unsigned int);
int fdatasync(int);
