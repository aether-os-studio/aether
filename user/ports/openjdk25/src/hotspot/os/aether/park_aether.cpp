// SPDX-License-Identifier: GPL-2.0-only

#include "runtime/interfaceSupport.inline.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/os.hpp"
#include "runtime/osThread.hpp"
#include "runtime/park.hpp"

extern "C" {
#include <aether/types.h>
}

static int park_event(AetherParkPermit &permit, uint64_t deadline) {
    int status;
    do {
        status = permit.wait(deadline);
    } while (status == AETHER_INTERRUPTED);
    if (status == AETHER_TIMED_OUT) {
        return OS_TIMEOUT;
    }
    guarantee(status == AETHER_OK, "Aether park failed: %d", status);
    return OS_OK;
}

void PlatformEvent::park() { park_event(_permit, UINT64_MAX); }

int PlatformEvent::park(jlong millis) {
    assert(millis > 0, "positive timeout required");
    return park_event(_permit,
                      aether_deadline_after_ms(static_cast<uint64_t>(millis)));
}

int PlatformEvent::park_nanos(jlong nanos) {
    assert(nanos > 0, "positive timeout required");
    return park_event(_permit,
                      aether_deadline_after_ns(static_cast<uint64_t>(nanos)));
}

void Parker::park(bool absolute, jlong time) {
    if (_permit.consume()) {
        return;
    }
    JavaThread *thread = JavaThread::current();
    if (thread->is_interrupted(false) || time < 0 || (absolute && time == 0)) {
        return;
    }
    uint64_t deadline = UINT64_MAX;
    if (absolute) {
        const jlong now = os::javaTimeMillis();
        if (time <= now) {
            return;
        }
        deadline = aether_deadline_after_ms(static_cast<uint64_t>(time) -
                                            static_cast<uint64_t>(now));
    } else if (time > 0) {
        deadline = aether_deadline_after_ns(static_cast<uint64_t>(time));
    }

    ThreadBlockInVM blocked(thread);
    OSThreadWaitState waiting(thread->osthread(), false);
    const int status = _permit.wait(deadline);
    guarantee(status == AETHER_OK || status == AETHER_TIMED_OUT ||
                  status == AETHER_INTERRUPTED,
              "Aether park failed: %d", status);
}

void Parker::unpark() { _permit.signal(); }
