// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

import java.io.IOException;

final class DefaultPollerProvider extends PollerProvider {
    @Override
    Poller readPoller(boolean subPoller) throws IOException {
        return new AetherPoller(Net.POLLIN, subPoller);
    }

    @Override
    Poller writePoller(boolean subPoller) throws IOException {
        return new AetherPoller(Net.POLLOUT, subPoller);
    }

    private static final class AetherPoller extends Poller {
        private final AetherPollQueue<Void> queue;
        private final int events;

        AetherPoller(int events, boolean subPoller) throws IOException {
            if (subPoller)
                throw new IOException("Aether I/O pollers require platform threads");
            this.events = events;
            this.queue = new AetherPollQueue<>();
        }

        @Override
        void implRegister(int fd) throws IOException {
            queue.arm(fd, events, null);
        }

        @Override
        void implDeregister(int fd, boolean polled) {
            queue.disarm(fd);
        }

        @Override
        int poll(int timeout) throws IOException {
            var ready = queue.poll(timeout);
            for (var event : ready)
                polled(event.descriptor());
            return ready.size();
        }
    }
}
