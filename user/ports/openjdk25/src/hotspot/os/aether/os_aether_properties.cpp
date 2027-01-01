// SPDX-License-Identifier: GPL-2.0-only

#include "runtime/arguments.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/ostream.hpp"
#include "utilities/permitForbiddenFunctions.hpp"

extern "C" {
#include <aether/exec.h>
}

const char *os::file_separator() { return "/"; }
const char *os::line_separator() { return "\n"; }
const char *os::path_separator() { return ":"; }

static bool image_home(stringStream &home) {
    const char *configured = ::getenv("JAVA_HOME");
    if (configured != nullptr && configured[0] == '/') {
        home.print_raw(configured);
        return true;
    }
    const char *executable = aether_executable_path();
    if (executable == nullptr)
        return false;
    char *path = aether_c_canonical_path(executable, false);
    if (path == nullptr)
        return false;
    char *name = strrchr(path, '/');
    if (name != nullptr) {
        *name = '\0';
        char *bin = strrchr(path, '/');
        if (bin != nullptr && strcmp(bin + 1, "bin") == 0)
            home.write(path, bin == path ? 1 : static_cast<size_t>(bin - path));
    }
    permit_forbidden_function::free(path);
    return !home.is_empty();
}

void os::init_system_properties_values() {
    stringStream home;
    if (!image_home(home))
        vm_exit_during_initialization(
            "Cannot determine the Java image directory");
    Arguments::set_java_home(home.base());
    stringStream library_dir;
    library_dir.print("%s/lib", home.base());
    Arguments::set_dll_dir(library_dir.base());
    const char *environment = ::getenv("LD_LIBRARY_PATH");
    stringStream libraries;
    if (environment != nullptr && *environment != '\0') {
        libraries.print_raw(environment);
        libraries.put(':');
    }
    libraries.print_raw("/lib:/usr/lib");
    Arguments::set_library_path(libraries.base());
    if (!set_boot_path('/', ':'))
        vm_exit_during_initialization("Cannot find the Java boot class path",
                                      home.base());
}

void os::jvm_path(char *buffer, jint capacity) {
    if (capacity <= 0)
        return;
    buffer[0] = '\0';
    const char *home = Arguments::get_java_home();
    if (home != nullptr) {
        os::snprintf(buffer, static_cast<size_t>(capacity),
                     "%s/lib/" AETHER_JVM_VARIANT "/" JNI_LIB_NAME("jvm"),
                     home);
    }
}
