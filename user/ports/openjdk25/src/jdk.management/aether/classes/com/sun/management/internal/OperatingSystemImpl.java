// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package com.sun.management.internal;

import com.sun.management.OperatingSystemMXBean;
import sun.management.BaseOperatingSystemImpl;
import sun.management.VMManagement;

final class OperatingSystemImpl extends BaseOperatingSystemImpl
        implements OperatingSystemMXBean {
    OperatingSystemImpl(VMManagement management) {
        super(management);
    }

    @Override
    public long getCommittedVirtualMemorySize() {
        return -1;
    }

    @Override
    public long getTotalSwapSpaceSize() {
        return 0;
    }

    @Override
    public long getFreeSwapSpaceSize() {
        return 0;
    }

    @Override
    public long getProcessCpuTime() {
        return -1;
    }

    @Override
    public long getFreeMemorySize() {
        return physicalMemory(true);
    }

    @Override
    public long getTotalMemorySize() {
        return physicalMemory(false);
    }

    @Override
    public double getCpuLoad() {
        return -1;
    }

    @Override
    public double getProcessCpuLoad() {
        return -1;
    }

    private static native long physicalMemory(boolean available);
}
