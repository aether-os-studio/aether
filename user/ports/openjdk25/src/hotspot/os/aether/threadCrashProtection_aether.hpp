// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_THREADCRASHPROTECTION_AETHER_HPP
#define OS_AETHER_THREADCRASHPROTECTION_AETHER_HPP

class Thread;

// The native fault gate is installed by OSThread. JFR's crash recovery
// scope has no callers in this configuration.
class ThreadCrashProtection {
  public:
    static bool is_crash_protected(Thread *) { return false; }
};

#endif // OS_AETHER_THREADCRASHPROTECTION_AETHER_HPP
