// SPDX-License-Identifier: GPL-2.0-only

#include "classfile/vmSymbols.hpp"
#include "runtime/globals.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/os.hpp"
#include "runtime/perfMemory.hpp"

void PerfMemory::create_memory_region(size_t size) {
    FLAG_SET_ERGO(PerfDisableSharedMem, true);
    _start = os::reserve_memory(size, mtInternal);
    if (_start != nullptr && !os::commit_memory(_start, size, false)) {
        os::release_memory(_start, size);
        _start = nullptr;
    }
    if (_start != nullptr)
        _capacity = size;
}

void PerfMemory::delete_memory_region() {
    if (PerfDataSaveToFile || PerfDataSaveFile != nullptr) {
        char *path = get_perfdata_file_path();
        if (FILE *file = os::fopen(path, "wb")) {
            fwrite(start(), 1, capacity(), file);
            fclose(file);
        }
        FREE_C_HEAP_ARRAY(char, path);
    }
    // Existing in-process ByteBuffers can still address the region during
    // shutdown. The address space owns the mapping until process exit.
}

void PerfMemory::attach(int vmid, char **base, size_t *size, TRAPS) {
    if (vmid != 0 && vmid != os::current_process_id()) {
        THROW_MSG(vmSymbols::java_lang_UnsupportedOperationException(),
                  "Remote performance memory is unavailable on Aether");
    }
    *base = start();
    *size = capacity();
}

void PerfMemory::detach(char *base, size_t bytes) {
    assert(contains(base) && bytes <= static_cast<size_t>(end() - base),
           "only local performance memory is supported");
}
