#include "port.h"
#include <mntent.h>

FILE *setmntent(const char *path, const char *mode) {
    return fopen(path, mode);
}

int endmntent(FILE *file) { return file ? fclose(file) : 1; }

struct mntent *getmntent_r(FILE *file, struct mntent *entry, char *buffer,
                           int length) {
    if (!file || !entry || !buffer || length <= 0)
        return NULL;
    while (fgets(buffer, (size_t)length, file)) {
        char *cursor = buffer;
        while (*cursor == ' ' || *cursor == '\t')
            ++cursor;
        if (!*cursor || *cursor == '#')
            continue;
        char *fields[6] = {0};
        size_t count = 0;
        while (*cursor && count < 6) {
            while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n')
                ++cursor;
            if (!*cursor || *cursor == '#')
                break;
            fields[count++] = cursor;
            while (*cursor && *cursor != ' ' && *cursor != '\t' &&
                   *cursor != '\n')
                ++cursor;
            if (*cursor)
                *cursor++ = 0;
        }
        if (count < 4)
            continue;
        entry->mnt_fsname = fields[0];
        entry->mnt_dir = fields[1];
        entry->mnt_type = fields[2];
        entry->mnt_opts = fields[3];
        entry->mnt_freq = count > 4 ? atoi(fields[4]) : 0;
        entry->mnt_passno = count > 5 ? atoi(fields[5]) : 0;
        return entry;
    }
    return NULL;
}

char *hasmntopt(const struct mntent *entry, const char *option) {
    if (!entry || !entry->mnt_opts || !option)
        return NULL;
    size_t length = strlen(option);
    for (char *cursor = entry->mnt_opts; *cursor;) {
        if (!strncmp(cursor, option, length) &&
            (cursor[length] == 0 || cursor[length] == ',' ||
             cursor[length] == '='))
            return cursor;
        cursor = strchr(cursor, ',');
        if (cursor)
            ++cursor;
    }
    return NULL;
}
