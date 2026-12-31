#pragma once
#include <sys/types.h>
typedef struct port_directory DIR;
struct dirent {
    ino_t d_ino;
    unsigned char d_type;
    char d_name[];
};
DIR *opendir(const char *);
struct dirent *readdir(DIR *);
int closedir(DIR *);
int alphasort(const struct dirent **, const struct dirent **);
int scandir(const char *, struct dirent ***, int (*)(const struct dirent *),
            int (*)(const struct dirent **, const struct dirent **));
