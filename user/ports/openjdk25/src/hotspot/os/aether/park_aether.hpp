// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_PARK_AETHER_HPP
#define OS_AETHER_PARK_AETHER_HPP

#include "aetherParkPermit.hpp"
#include "memory/allocation.hpp"
#include "utilities/globalDefinitions.hpp"

class PlatformEvent : public CHeapObj<mtSynchronizer> {
    AetherParkPermit _permit;

  public:
    void reset() { _permit.reset(); }
    int fired() { return _permit.is_signaled(); }
    void unpark() { _permit.signal(); }
    void park();
    int park(jlong millis);
    int park_nanos(jlong nanos);
};

class PlatformParker {
  protected:
    AetherParkPermit _permit;
};

#endif // OS_AETHER_PARK_AETHER_HPP
