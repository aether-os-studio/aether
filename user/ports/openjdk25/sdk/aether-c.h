#ifndef AETHER_C_RUNTIME_H
#define AETHER_C_RUNTIME_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#include <aether/boot.h>

#include <aether/c-thread.h>

int aether_c_thread_enter(struct aether_c_thread *state);
void aether_c_thread_leave(void);
int aether_c_thread_stack(uintptr_t *base, size_t *size);
int aether_c_error(int status);

enum aether_file_open {
    AETHER_FILE_READ_ONLY = 0,
    AETHER_FILE_WRITE_ONLY = 1,
    AETHER_FILE_READ_WRITE = 2,
    AETHER_FILE_CREATE = 4,
    AETHER_FILE_TRUNCATE = 8,
    AETHER_FILE_EXCLUSIVE = 16,
    AETHER_FILE_APPEND = 32,
    AETHER_FILE_NOFOLLOW = 64
};

int aether_c_open(const char *path, int flags, unsigned mode);
FILE *aether_c_stream(int index);
int aether_c_index(FILE *file);
int aether_c_close(int index);
struct aether_c_stdio {
    int descriptors[3];
    const char *directory;
};
int64_t aether_c_inherit_stdio(aether_handle_t target, void *context);
int aether_c_init_stdio(const struct aether_bootstrap *boot);
int aether_c_pipe(int endpoints[2], int blocking);
int aether_c_set_blocking(int index, int blocking);
int aether_c_preclose(int index);
struct aether_net_control;
int aether_c_socket_create(uint16_t family, unsigned protocol);
int aether_c_socket_adopt(uint64_t socket);
int aether_c_socket_request(int index, struct aether_net_control *request,
                            void *data, size_t capacity, int output);
int aether_c_network_request(struct aether_net_control *request, void *data,
                             size_t capacity, int output);
enum aether_file_events {
    AETHER_FILE_READABLE = 1,
    AETHER_FILE_WRITABLE = 2,
    AETHER_FILE_ERROR = 4,
    AETHER_FILE_HANGUP = 8,
    AETHER_FILE_INVALID = 16
};
struct aether_file_watch {
    int32_t index;
    uint16_t events, ready;
};
int aether_c_poll(struct aether_file_watch *watches, size_t count,
                  uint64_t deadline);
int64_t aether_c_read(int index, void *data, size_t length);
int64_t aether_c_read_at(int index, void *data, size_t length, uint64_t offset);
int64_t aether_c_write(int index, const void *data, size_t length);
int64_t aether_c_write_at(int index, const void *data, size_t length,
                          uint64_t offset);
struct aether_c_io_vector {
    void *data;
    size_t length;
};
int64_t aether_c_transfer_vector(int index,
                                 const struct aether_c_io_vector *vectors,
                                 size_t count, int writing);
int64_t aether_c_seek(int index, int64_t offset, int whence);
int64_t aether_c_file_size(int index);
int64_t aether_c_available(int index);
int aether_c_regular_file(int index);
int aether_c_is_append(int index);
int aether_c_sync(int index);
int aether_c_file_lock(int index, uint64_t offset, uint64_t length, int shared,
                       int blocking);
int aether_c_file_unlock(int index, uint64_t offset, uint64_t length);
int aether_c_resize(int index, uint64_t length);
void *aether_c_map_file(int index, uint64_t offset, void *base, size_t length,
                        int writable, int executable, int shared, int replace);
void aether_c_lock(FILE *file);
void aether_c_unlock(FILE *file);
int64_t aether_c_getline(char **line, size_t *capacity, FILE *file);

struct aether_c_file_info {
    uint64_t inode;
    uint64_t size;
    uint64_t modified;
    uint32_t mode;
};

struct aether_c_directory;
struct tm;

char *aether_c_absolute_path(const char *path);
char *aether_c_canonical_path(const char *path, int allow_missing);
int aether_c_stat(const char *path, struct aether_c_file_info *info);
int aether_c_describe_path(const char *path, int follow,
                           struct aether_c_file_info *info);
int aether_c_describe_file(int index, struct aether_c_file_info *info);
int aether_c_set_file_mode(int index, unsigned mode);
struct aether_c_directory *aether_c_directory_open(const char *path);
const char *aether_c_directory_read(struct aether_c_directory *directory);
void aether_c_directory_close(struct aether_c_directory *directory);
struct tm *aether_c_utc(int64_t seconds, struct tm *result);
struct aether_library;
void aether_c_library_finalize(const struct aether_library *library);
int aether_c_library_open(const char *path, struct aether_library **out);
int aether_c_library_close(struct aether_library *library);
struct aether_library *aether_c_library_pin(const void *address);
void *aether_c_startup_library(void);

#ifdef __cplusplus
}
#endif

#endif
