#include "port.h"
#include <stdio.h>

/* The initial vector belongs to the loader, and a program may also replace
 * environ directly. Keep ownership of setenv strings separate from putenv
 * references and caller-owned vectors. */
static char **vector;
struct binding {
    struct binding *next;
    char text[];
};
static struct binding *allocated;

static bool matches(const char *entry, const char *name, size_t length) {
    return !strncmp(entry, name, length) && entry[length] == '=';
}

char *getenv(const char *name) {
    if (!name || !*name || strchr(name, '='))
        return NULL;
    size_t length = strlen(name);
    for (char **p = environ; p && *p; ++p)
        if (matches(*p, name, length))
            return *p + length + 1;
    return NULL;
}

static void release_string(char *entry) {
    for (struct binding **link = &allocated; *link; link = &(*link)->next) {
        struct binding *binding = *link;
        if (binding->text == entry) {
            *link = binding->next;
            free(binding);
            return;
        }
    }
}

static int replace(const char *name, size_t length, char *replacement) {
    size_t count = 0;
    while (environ && environ[count])
        ++count;
    if (count > SIZE_MAX / sizeof(char *) - 2)
        return port_error(ENOMEM);
    char **next = malloc((count + 2) * sizeof(*next));
    if (!next)
        return port_error(ENOMEM);
    size_t used = 0;
    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        char *entry = environ[i];
        if (!matches(entry, name, length)) {
            next[used++] = entry;
            continue;
        }
        if (replacement && !found)
            next[used++] = replacement;
        found = true;
    }
    if (replacement && !found)
        next[used++] = replacement;
    next[used] = NULL;
    for (size_t i = 0; i < count; ++i)
        if (environ[i] != replacement && matches(environ[i], name, length))
            release_string(environ[i]);
    free(vector);
    environ = vector = next;
    return 0;
}

int setenv(const char *name, const char *value, int overwrite) {
    if (!name || !*name || strchr(name, '=') || !value)
        return port_error(EINVAL);
    if (!overwrite && getenv(name))
        return 0;
    size_t key = strlen(name), size = strlen(value);
    if (size > SIZE_MAX - key - sizeof(struct binding) - 2)
        return port_error(ENOMEM);
    struct binding *binding = malloc(sizeof(*binding) + key + size + 2);
    if (!binding)
        return port_error(ENOMEM);
    memcpy(binding->text, name, key);
    binding->text[key] = '=';
    memcpy(binding->text + key + 1, value, size + 1);
    if (replace(name, key, binding->text)) {
        free(binding);
        return -1;
    }
    binding->next = allocated;
    allocated = binding;
    return 0;
}

int unsetenv(const char *name) {
    if (!name || !*name || strchr(name, '='))
        return port_error(EINVAL);
    return getenv(name) ? replace(name, strlen(name), NULL) : 0;
}

int putenv(char *entry) {
    if (!entry || !*entry || *entry == '=')
        return port_error(EINVAL);
    const char *sep = strchr(entry, '=');
    return sep ? replace(entry, (size_t)(sep - entry), entry) : unsetenv(entry);
}
