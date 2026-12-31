#include <llvm/ADT/Twine.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/Signals.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace llvm::sys {
std::error_code fs::openFileForWrite(const Twine &name, int &fd,
                                     fs::OpenFlags flags, unsigned mode) {
    int access = flags & F_RW ? O_RDWR : O_WRONLY;
    access |= O_CREAT | O_CLOEXEC;
    access |= flags & F_Append ? O_APPEND : O_TRUNC;
    if (flags & F_Excl)
        access |= O_EXCL;
    fd = open(name.str().c_str(), access, mode);
    return fd < 0 ? std::error_code(errno, std::generic_category())
                  : std::error_code{};
}

/* Aether streams are byte-oriented. */
std::error_code ChangeStdoutToBinary() { return {}; }

static std::mutex pending_lock;
static std::vector<std::string> pending;

bool RemoveFileOnSignal(StringRef path, std::string *) {
    std::lock_guard lock(pending_lock);
    pending.emplace_back(path.str());
    return false;
}

void DontRemoveFileOnSignal(StringRef path) {
    std::lock_guard lock(pending_lock);
    pending.erase(std::remove(pending.begin(), pending.end(), path.str()),
                  pending.end());
}

void RunInterruptHandlers() {
    std::lock_guard lock(pending_lock);
    for (const auto &path : pending)
        remove(path.c_str());
    pending.clear();
}
} // namespace llvm::sys
