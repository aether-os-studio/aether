#ifndef AETHER_COMMAND_H
#define AETHER_COMMAND_H

#include <aether/boot.h>
#include <aether/config.h>
#include <aether/output.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <aether/umalloc.h>

extern const struct aether_bootstrap *boot;
extern struct aether_output output;
extern struct device_session tree;

struct input {
    struct aether_output_binding binding;
    struct device_session console;
    struct device_lane *lane;
    void *state, *view;
    size_t mapped;
    uint64_t offset;
    uint32_t mode;
    bool owned;
};

struct reader {
    struct input input;
    unsigned char *buffer;
    size_t size, at, end;
};

struct bytes {
    char *data;
    size_t size, capacity;
};

int print(const char *format, ...);
int notice(const char *text);
int error(const char *subject, int status);
bool number(const char *text, uint64_t *value);
int append(struct bytes *out, const void *data, size_t length);
int root(void);
char *absolute(const char *path);
int input_open(struct input *in, const char *path);
void input_close(struct input *in);
int64_t input_read(struct input *in, void *data, size_t size);
int input_hidden(struct input *in, uint32_t *saved);
void input_visible(struct input *in, uint32_t saved);
bool input_on_console(void);
int64_t inherit_stdio(aether_handle_t handles, void *context);
int64_t next_line(struct reader *reader, struct bytes *line);
void reader_close(struct reader *reader);
int command(int argc, const char *const *argv);

#endif
