#pragma once
#include <sys/types.h>
typedef struct port_directory DIR;
struct dirent {
    ino_t d_ino;
    unsigned char d_type;
    char d_name[];
};
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12
#define DTTOIF(type) ((type) << 12)
DIR *opendir(const char *);
DIR *fdopendir(int);
int dirfd(DIR *);
struct dirent *readdir(DIR *);
void rewinddir(DIR *);
int closedir(DIR *);
long telldir(DIR *);
void seekdir(DIR *, long);
int alphasort(const struct dirent **, const struct dirent **);
int scandir(const char *, struct dirent ***, int (*)(const struct dirent *),
            int (*)(const struct dirent **, const struct dirent **));
