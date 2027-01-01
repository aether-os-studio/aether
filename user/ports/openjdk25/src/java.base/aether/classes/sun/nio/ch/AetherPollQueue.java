// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

import java.io.Closeable;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;

final class AetherPollQueue<T> implements Closeable {
    private static final int RECORD_SIZE = 8;
    private static final int EVENTS_OFFSET = 4;
    private static final int READY_OFFSET = 6;

    private record Watch<T>(int descriptor, int events, T attachment) {}
    record Ready<T>(int descriptor, int events, T attachment) {}

    private final HashMap<Integer, Watch<T>> registrations = new HashMap<>();
    private final int readEnd;
    private final int writeEnd;
    private boolean closed;

    AetherPollQueue() throws IOException {
        long pipe = IOUtil.makePipe(false);
        readEnd = (int)(pipe >>> 32);
        writeEnd = (int)pipe;
    }

    void arm(int descriptor, int events, T attachment) throws IOException {
        synchronized (registrations) {
            registrations.put(descriptor, new Watch<>(descriptor, events, attachment));
        }
        wakeup();
    }

    void disarm(int descriptor) {
        synchronized (registrations) {
            registrations.remove(descriptor);
        }
    }

    void wakeup() throws IOException {
        while (IOUtil.write1(writeEnd, (byte)1) == IOStatus.INTERRUPTED) {
            // Retry if entry into the native call was interrupted.
        }
    }

    List<Ready<T>> poll(int timeout) throws IOException {
        List<Watch<T>> snapshot;
        synchronized (registrations) {
            snapshot = new ArrayList<>(registrations.values());
        }

        long count = (long)snapshot.size() + 1;
        var memory = new AllocatedNativeObject(count * RECORD_SIZE, false);
        try {
            var unsafe = Util.unsafe();
            long start = memory.address();
            unsafe.putInt(start, readEnd);
            unsafe.putShort(start + EVENTS_OFFSET, Net.POLLIN);
            long address = start + RECORD_SIZE;
            for (Watch<T> watch : snapshot) {
                unsafe.putInt(address, watch.descriptor());
                unsafe.putShort(address + EVENTS_OFFSET, (short) watch.events());
                address += RECORD_SIZE;
            }
            if (PollSelectorImpl.poll(start, Math.toIntExact(count), timeout) <= 0)
                return List.of();
            if (unsafe.getShort(start + READY_OFFSET) != 0)
                IOUtil.drain(readEnd);

            var result = new ArrayList<Ready<T>>();
            address = start + RECORD_SIZE;
            synchronized (registrations) {
                for (Watch<T> watch : snapshot) {
                    int ready = unsafe.getShort(address + READY_OFFSET);
                    address += RECORD_SIZE;
                    if (ready != 0 && registrations.get(watch.descriptor()) == watch) {
                        registrations.remove(watch.descriptor());
                        result.add(new Ready<>(watch.descriptor(), ready, watch.attachment()));
                    }
                }
            }
            return result;
        } finally {
            memory.free();
        }
    }

    @Override
    public synchronized void close() throws IOException {
        if (closed)
            return;
        closed = true;
        try {
            UnixFileDispatcherImpl.closeIntFD(readEnd);
        } finally {
            UnixFileDispatcherImpl.closeIntFD(writeEnd);
        }
    }
}
