// SPDX-License-Identifier: GPL-2.0-only

#include "runtime/os.hpp"
#include "logging/log.hpp"
#include "utilities/ostream.hpp"

#include <aether-c.h>

extern "C" {
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/library.h>
}

static void explain_load_error(char *buffer, int length, int status) {
    if (buffer != nullptr && length > 0)
        os::snprintf(buffer, static_cast<size_t>(length),
                     "Aether library error %d", status);
}

void *os::dll_load(const char *path, char *error, int error_length) {
    aether_library *library;
    const int status = aether_c_library_open(path, &library);
    if (status != AETHER_OK) {
        explain_load_error(error, error_length, status);
        return nullptr;
    }
    return library;
}

void *os::dll_lookup(void *handle, const char *name) {
    return handle == aether_c_startup_library()
               ? aether_startup_symbol(name)
               : aether_library_find(static_cast<aether_library *>(handle),
                                     name);
}

void *os::lookup_function(const char *name) {
    return aether_startup_symbol(name);
}

bool os::pd_dll_unload(void *handle, char *error, int error_length) {
    const int status =
        aether_c_library_close(static_cast<aether_library *>(handle));
    if (status == AETHER_OK)
        return true;
    explain_load_error(error, error_length, status);
    return false;
}

void *os::get_default_process_handle() { return aether_c_startup_library(); }

void os::dll_unload(void *handle) {
    char error[128];
    if (!pd_dll_unload(handle, error, sizeof(error)))
        log_warning(library)("Failed to unload Aether library: %s", error);
}

void os::prepare_native_symbols() {}

// Both linker symbols are local to this ELF image. Native libraries loaded
// through the filesystem protocol have independent mappings.
extern "C" const unsigned char __ehdr_start[];
extern "C" const unsigned char _end[];

bool os::address_is_in_vm(address pc) {
    const uintptr_t value = reinterpret_cast<uintptr_t>(pc);
    return value >= reinterpret_cast<uintptr_t>(__ehdr_start) &&
           value < reinterpret_cast<uintptr_t>(_end);
}

bool os::dll_address_to_library_name(address pc, char *buffer, int capacity,
                                     int *offset) {
    if (offset != nullptr)
        *offset = -1;
    if (capacity <= 0)
        return false;
    buffer[0] = '\0';
    if (!address_is_in_vm(pc))
        return false;
    jvm_path(buffer, capacity);
    if (buffer[0] == '\0')
        return false;
    const uintptr_t distance = reinterpret_cast<uintptr_t>(pc) -
                               reinterpret_cast<uintptr_t>(__ehdr_start);
    if (offset != nullptr && distance <= INT_MAX)
        *offset = static_cast<int>(distance);
    return true;
}

bool os::dll_address_to_function_name(address, char *buffer, int capacity,
                                      int *offset, bool) {
    if (capacity > 0)
        buffer[0] = '\0';
    if (offset != nullptr)
        *offset = -1;
    return false;
}

void os::print_dll_info(outputStream *stream) {
    stream->print_cr("HotSpot mapped at " PTR_FORMAT "-" PTR_FORMAT,
                     p2i(__ehdr_start), p2i(_end));
}
