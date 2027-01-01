#ifndef AETHER_OUTPUT_H
#define AETHER_OUTPUT_H

#include <aether/libdevice.h>

struct aether_bootstrap;

enum aether_output_stream {
    AETHER_OUTPUT_NORMAL,
    AETHER_OUTPUT_ERROR,
    AETHER_OUTPUT_STREAMS
};

enum aether_output_kind {
    AETHER_OUTPUT_CLOSED,
    AETHER_OUTPUT_CONSOLE,
    AETHER_OUTPUT_PTY,
    AETHER_OUTPUT_PIPE,
    AETHER_OUTPUT_FILE,
    AETHER_OUTPUT_DISCARD
};

#define AETHER_OUTPUT_STARTUP UINT64_C(0x41454f5554505554)
#define AETHER_OUTPUT_NONBLOCK 1U
#define AETHER_OUTPUT_APPEND 2U

/* Optional prefix of the startup memory capability. Handles are in the
 * receiving program's handle space. A launcher may append its own data. */
struct aether_output_binding {
    uint32_t kind, flags;
    aether_handle_t state, data;
    uint64_t length, inode;
};

struct aether_output_startup {
    uint64_t version;
    struct aether_output_binding streams[AETHER_OUTPUT_STREAMS];
};

/* Standard streams shared by native launchers. A guard belongs to the same
 * endpoint as its binding and must follow it across subsequent launches.
 * With no extension the working directory follows this header directly. */
#define AETHER_STDIO_STARTUP UINT64_C(0x4145535444494f32)
struct aether_stdio_startup {
    struct aether_output_startup output;
    uint64_t version, extension;
    struct aether_output_binding input;
    aether_handle_t guards[3];
    size_t path_length, path_offset;
};

struct aether_output {
    const struct aether_bootstrap *boot;
    struct aether_output_binding binding;
    struct device_session session;
    struct device_lane *lane;
    void *state, *view;
    size_t mapped;
    bool error, kernel_log;
};

/* Programs started without output bindings use the kernel's console stream. */
int aether_output_open(struct aether_output *out,
                       const struct aether_bootstrap *boot,
                       enum aether_output_stream stream);
int aether_output_write(struct aether_output *out, const void *bytes,
                        size_t length);
void aether_output_close(struct aether_output *out);

#endif
