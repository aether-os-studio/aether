// SPDX-License-Identifier: GPL-2.0-only

#include "runtime/java.hpp"
#include "jvm_io.h"
#include "runtime/os.hpp"
#include "runtime/vm_version.hpp"
#include "utilities/defaultStream.hpp"
#include "utilities/ostream.hpp"
#include "utilities/vmError.hpp"

extern "C" {
#include <aether/info.h>
#include <aether/thread.h>
}

int os::get_last_error() { return errno; }

void os::get_summary_os_info(char *buffer, size_t size) {
    aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) ==
        sizeof(info))
        os::snprintf(buffer, size, "Aether (ABI %u)", info.abi_version);
    else
        os::snprintf(buffer, size, "Aether");
}

void os::get_summary_cpu_info(char *buffer, size_t size) {
    os::snprintf(buffer, size, "%s", VM_Version::cpu_info_string());
}

void os::pd_print_cpu_info(outputStream *stream, char *buffer, size_t size) {
    get_summary_cpu_info(buffer, size);
    stream->print_cr("CPU: %s", buffer);
}

void os::print_os_info(outputStream *stream) {
    char description[sizeof("Aether (ABI 4294967295)")];
    get_summary_os_info(description, sizeof(description));
    stream->print_cr("OS: %s", description);
}

void os::print_memory_info(outputStream *stream) {
    physical_memory_size_type available;
    if (available_memory(available)) {
        stream->print_cr("Memory: total " UINT64_FORMAT
                         " bytes, available " UINT64_FORMAT " bytes",
                         static_cast<uint64_t>(physical_memory()),
                         static_cast<uint64_t>(available));
    }
}

void os::print_user_info(outputStream *stream) {
    const char *user = ::getenv("USER");
    if (user != nullptr)
        stream->print_cr("User: %s", user);
}

void os::print_active_locale(outputStream *stream) {
    const char *name = ::getenv("LC_ALL");
    if (name == nullptr || *name == '\0')
        name = ::getenv("LANG");
    stream->print_cr("Locale: %s",
                     name != nullptr && *name != '\0' ? name : "C.UTF-8");
}

bool os::get_host_name(char *buffer, size_t size) {
    const char *host = ::getenv("HOSTNAME");
    if (host == nullptr || *host == '\0')
        return false;
    return jio_snprintf(buffer, size, "%s", host) >= 0;
}

char *os::local_time_string(char *buffer, size_t size) {
    const time_t seconds = javaTimeMillis() / MILLIUNITS;
    struct tm value;
    if (localtime_pd(&seconds, &value) != nullptr &&
        strftime(buffer, size, "%Y-%m-%d %H:%M:%S", &value) != 0)
        return buffer;
    if (size)
        buffer[0] = '\0';
    return buffer;
}

const char *os::exception_name(int vector, char *buffer, size_t size) {
    const char *name;
    switch (vector) {
    case 0:
        name = "Divide error";
        break;
    case 3:
        name = "Breakpoint";
        break;
    case 6:
        name = "Invalid opcode";
        break;
    case 13:
        name = "General protection";
        break;
    case 14:
        name = "Page fault";
        break;
    default:
        return nullptr;
    }
    return jio_snprintf(buffer, size, "%s", name) >= 0 ? buffer : nullptr;
}

static const char *const register_names[] = {"RAX", "RBX", "RCX", "RDX", "RSI",
                                             "RDI", "RBP", "R8",  "R9",  "R10",
                                             "R11", "R12", "R13", "R14", "R15"};

void os::print_context(outputStream *stream, const void *context) {
    const auto *registers = static_cast<const aether_registers *>(context);
    if (registers == nullptr)
        return;
    stream->print_cr("RIP=" INTPTR_FORMAT " RSP=" INTPTR_FORMAT, registers->pc,
                     registers->stack);
    for (unsigned i = 0; i < ARRAY_SIZE(register_names); ++i) {
        stream->print("%s=" INTPTR_FORMAT " ", register_names[i],
                      registers->general[i]);
        if ((i + 1) % 3 == 0)
            stream->cr();
    }
}

void os::print_register_info(outputStream *stream, const void *context,
                             int &next) {
    const auto *registers = static_cast<const aether_registers *>(context);
    if (registers == nullptr)
        return;
    while (next < static_cast<int>(ARRAY_SIZE(register_names))) {
        const int index = next++;
        stream->print("%s=", register_names[index]);
        print_location(stream, registers->general[index]);
    }
}

void os::print_signal_handlers(outputStream *stream, char *buffer,
                               size_t size) {
    stream->print_cr(
        "Aether delivers synchronous exceptions through native fault gates.");
}

bool os::signal_sent_by_kill(const void *info) { return false; }
void os::print_siginfo(outputStream *, const void *) {}

bool os::message_box(const char *title, const char *message) {
    FILE *output = defaultStream::error_stream();
    jio_fprintf(output, "%s\n%s\n", title, message);
    return false;
}

bool os::start_debugging(char *, int) { return false; }
void os::wait_for_keypress_at_exit() {}

void os::check_core_dump_prerequisites(char *buffer, size_t capacity,
                                       bool print) {
    jio_snprintf(buffer, capacity, "Aether does not provide core dumps");
    VMError::record_coredump_status(buffer, false);
    if (print)
        warning("%s", buffer);
}

bool os::find(address pc, outputStream *stream) {
    return print_function_and_library_name(stream, pc, nullptr, 0);
}

void VMError::install_secondary_signal_handler() {}
void VMError::check_failing_cds_access(outputStream *, const void *) {}
void VMError::reporting_started() {}
void VMError::interrupt_reporting_thread() {}
