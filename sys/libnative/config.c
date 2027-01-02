#include <aether/config.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

static size_t rounded(size_t size) {
    return (size + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
}

int uarchive_map(const struct aether_bootstrap *boot,
                 struct aether_archive *archive) {
    if (!boot->initramfs || !boot->initramfs_size ||
        boot->initramfs_size > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return AETHER_INVALID;
    size_t size = (size_t)boot->initramfs_size;
    int64_t address =
        aether_map_any(0, boot->initramfs, 0, rounded(size), AETHER_PROT_READ);
    if (address < 0)
        return (int)address;
    int result = aether_archive_open(archive, (void *)(uintptr_t)address, size);
    if (result)
        (void)aether_unmap(0, (uintptr_t)address, rounded(size));
    return result;
}

void uarchive_unmap(struct aether_archive *archive) {
    if (archive->data)
        (void)aether_unmap(0, (uintptr_t)archive->data, rounded(archive->size));
    *archive = (struct aether_archive){0};
}

bool uequal(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool udecimal(const char *text, uint64_t *value) {
    *value = 0;
    if (!*text)
        return false;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' ||
            __builtin_mul_overflow(*value, UINT64_C(10), value) ||
            __builtin_add_overflow(*value, (uint64_t)(*text - '0'), value))
            return false;
    }
    return true;
}

bool umatches(const char *pattern, const char *text) {
    const char *star = NULL, *skip = NULL;
    while (*text) {
        if (*pattern == '*') {
            star = ++pattern;
            skip = text;
        } else if (*pattern == *text || *pattern == '?') {
            ++pattern;
            ++text;
        } else if (star) {
            pattern = star;
            text = ++skip;
        } else {
            return false;
        }
    }
    while (*pattern == '*')
        ++pattern;
    return !*pattern;
}

void uline_free(struct uline *line) {
    ufree(line->words);
    ufree(line->text);
    *line = (struct uline){0};
}

static bool space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

int uline_next(const struct aether_archive_entry *file, size_t *cursor,
               struct uline *line) {
    *line = (struct uline){0};
    while (*cursor < file->size) {
        size_t start = *cursor;
        while (*cursor < file->size && file->data[*cursor] != '\n') {
            if (!file->data[*cursor])
                return AETHER_INVALID;
            ++*cursor;
        }
        size_t length = *cursor - start;
        if (*cursor < file->size)
            ++*cursor;
        char *s = line->text = umalloc(length + 1);
        if (!s)
            return AETHER_NO_MEMORY;
        memcpy(s, file->data + start, length);
        s[length] = 0;
        size_t capacity = 0;
        while (*s) {
            while (space(*s))
                ++s;
            if (!*s || *s == '#')
                break;
            if (line->count == capacity) {
                if (capacity > SIZE_MAX / 2 / sizeof(char *))
                    goto fail;
                capacity = capacity ? capacity * 2 : 4;
                char **words = urealloc(line->words, capacity * sizeof(*words));
                if (!words)
                    goto fail;
                line->words = words;
            }
            line->words[line->count++] = s;
            while (*s && !space(*s))
                ++s;
            if (*s)
                *s++ = 0;
        }
        if (line->count)
            return AETHER_OK;
        uline_free(line);
    }
    return AETHER_NOT_FOUND;
fail:
    uline_free(line);
    return AETHER_NO_MEMORY;
}
