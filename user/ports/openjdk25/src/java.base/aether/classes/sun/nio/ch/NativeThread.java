// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

public final class NativeThread {
    private static final long VIRTUAL_THREAD_ID = -1;

    private NativeThread() {}

    public static long current() {
        Thread thread = Thread.currentThread();
        return thread.isVirtual() ? VIRTUAL_THREAD_ID : thread.threadId();
    }

    public static void signal(long tid) {
        if (!isNativeThread(tid))
            throw new IllegalArgumentException("Invalid I/O thread token");
        // Aether I/O waits are woken by closing the endpoint.
    }

    static boolean isNativeThread(long tid) {
        return tid > 0;
    }

    static boolean isVirtualThread(long tid) {
        return tid == VIRTUAL_THREAD_ID;
    }

    static boolean supportPendingSignals() {
        return false;
    }
}
