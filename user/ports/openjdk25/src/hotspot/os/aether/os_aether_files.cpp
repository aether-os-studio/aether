// SPDX-License-Identifier: GPL-2.0-only

#include "runtime/os.hpp"
#include "utilities/permitForbiddenFunctions.hpp"

struct AetherDirectory {
    aether_c_directory *stream;
    AetherDirectoryEntry entry;
};

int os::stat(const char *path, JVMFileInfo *info) {
    aether_c_file_info data;
    if (aether_c_stat(path, &data) != 0)
        return -1;
    if (data.size > INT64_MAX || data.modified > INT64_MAX)
        return aether_c_error(AETHER_LIMIT);
    *info = {data.mode, static_cast<int64_t>(data.size),
             static_cast<int64_t>(data.modified)};
    return 0;
}

int os::open(const char *path, int flags, int mode) {
    return aether_c_open(path, flags, static_cast<unsigned>(mode));
}

int os::close_file(int index) { return aether_c_close(index); }

ssize_t os::read_file(int index, void *data, size_t length) {
    return aether_c_read(index, data, length);
}

ssize_t os::pd_write(int index, const void *data, size_t length) {
    return aether_c_write(index, data, length);
}

ssize_t os::read_at(int index, void *data, unsigned int length, jlong offset) {
    if (offset < 0)
        return aether_c_error(AETHER_INVALID);
    return aether_c_read_at(index, data, length, static_cast<uint64_t>(offset));
}

FILE *os::fdopen(int index, const char *mode) { return aether_c_stream(index); }
int os::get_fileno(FILE *file) { return aether_c_index(file); }
void os::flockfile(FILE *file) { aether_c_lock(file); }
void os::funlockfile(FILE *file) { aether_c_unlock(file); }

int64_t os::ftell(FILE *file) { return ::ftell(file); }
int os::fseek(FILE *file, int64_t offset, int whence) {
    return ::fseek(file, offset, whence);
}

jlong os::lseek(int index, jlong offset, int whence) {
    return aether_c_seek(index, offset, whence);
}

int os::ftruncate(int index, jlong length) {
    if (length < 0)
        return aether_c_error(AETHER_INVALID);
    return aether_c_resize(index, static_cast<uint64_t>(length));
}

jlong os::current_file_offset(int index) { return lseek(index, 0, SEEK_CUR); }
jlong os::seek_to_file_offset(int index, jlong offset) {
    return lseek(index, offset, SEEK_SET);
}

DIR *os::opendir(const char *path) {
    aether_c_directory *stream = aether_c_directory_open(path);
    if (stream == nullptr)
        return nullptr;
    DIR *directory = static_cast<DIR *>(os::malloc(sizeof(DIR), mtInternal));
    if (directory == nullptr) {
        aether_c_directory_close(stream);
        aether_c_error(AETHER_NO_MEMORY);
    } else {
        *directory = {stream, {}};
    }
    return directory;
}

JVMDirectoryEntry *os::readdir(DIR *directory) {
    directory->entry.d_name = aether_c_directory_read(directory->stream);
    return directory->entry.d_name == nullptr ? nullptr : &directory->entry;
}

int os::closedir(DIR *directory) {
    aether_c_directory_close(directory->stream);
    os::free(directory);
    return 0;
}

bool os::dir_is_empty(const char *path) {
    DIR *directory = opendir(path);
    if (directory == nullptr)
        return false;
    errno = 0;
    bool empty = readdir(directory) == nullptr && errno == 0;
    closedir(directory);
    return empty;
}

char *os::native_path(char *path) { return path; }

char *os::realpath(const char *path, char *buffer, size_t capacity) {
    char *resolved = aether_c_canonical_path(path, false);
    if (resolved == nullptr)
        return nullptr;
    size_t length = strlen(resolved);
    if (length >= capacity) {
        permit_forbidden_function::free(resolved);
        errno = ENAMETOOLONG;
        return nullptr;
    }
    memcpy(buffer, resolved, length + 1);
    permit_forbidden_function::free(resolved);
    return buffer;
}

bool os::same_files(const char *first, const char *second) {
    if (first == nullptr || second == nullptr)
        return first == second;
    aether_c_file_info info_first, info_second;
    return aether_c_stat(first, &info_first) == 0 &&
           aether_c_stat(second, &info_second) == 0 &&
           info_first.inode == info_second.inode;
}

int os::compare_file_modified_times(const char *first, const char *second) {
    aether_c_file_info info_first, info_second;
    if (aether_c_stat(first, &info_first) != 0 ||
        aether_c_stat(second, &info_second) != 0)
        return 0;
    return (info_first.modified > info_second.modified) -
           (info_first.modified < info_second.modified);
}

const char *os::get_current_directory(char *buffer, size_t length) {
    const char *path = ::getenv("PWD");
    if (path == nullptr || path[0] != '/')
        path = "/";
    if (strlen(path) >= length) {
        errno = ERANGE;
        return nullptr;
    }
    return static_cast<char *>(memcpy(buffer, path, strlen(path) + 1));
}

const char *os::get_temp_directory() {
    const char *path = ::getenv("TMPDIR");
    return path == nullptr || path[0] == '\0' ? "/tmp" : path;
}
