// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

import java.io.IOException;
import java.io.UncheckedIOException;
import java.nio.channels.AsynchronousChannelGroup;
import java.nio.channels.AsynchronousServerSocketChannel;
import java.nio.channels.AsynchronousSocketChannel;
import java.nio.channels.IllegalChannelGroupException;
import java.nio.channels.spi.AsynchronousChannelProvider;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.locks.ReentrantLock;

public final class DefaultAsynchronousChannelProvider extends AsynchronousChannelProvider {
    private volatile AetherPort defaultPort;

    private DefaultAsynchronousChannelProvider() {}

    public static AsynchronousChannelProvider create() {
        return new DefaultAsynchronousChannelProvider();
    }

    private AetherPort port(AsynchronousChannelGroup group) throws IOException {
        if (group != null) {
            if (!(group instanceof AetherPort port))
                throw new IllegalChannelGroupException();
            return port;
        }

        AetherPort port = defaultPort;
        if (port != null)
            return port;
        synchronized (this) {
            if (defaultPort == null)
                defaultPort = new AetherPort(this, ThreadPool.getDefault()).start();
            return defaultPort;
        }
    }

    @Override
    public AsynchronousChannelGroup openAsynchronousChannelGroup(int threads,
                                                               ThreadFactory factory)
            throws IOException {
        return new AetherPort(this, ThreadPool.create(threads, factory)).start();
    }

    @Override
    public AsynchronousChannelGroup openAsynchronousChannelGroup(ExecutorService executor,
                                                               int initialSize)
            throws IOException {
        return new AetherPort(this, ThreadPool.wrap(executor, initialSize)).start();
    }

    @Override
    public AsynchronousServerSocketChannel openAsynchronousServerSocketChannel(
            AsynchronousChannelGroup group) throws IOException {
        return new UnixAsynchronousServerSocketChannelImpl(port(group));
    }

    @Override
    public AsynchronousSocketChannel openAsynchronousSocketChannel(
            AsynchronousChannelGroup group) throws IOException {
        return new UnixAsynchronousSocketChannelImpl(port(group));
    }

    private static final class AetherPort extends Port {
        private final AetherPollQueue<PollableChannel> queue;
        private final ReentrantLock pollLock = new ReentrantLock();
        private volatile boolean stopping;

        AetherPort(AsynchronousChannelProvider provider, ThreadPool pool) throws IOException {
            super(provider, pool);
            queue = new AetherPollQueue<>();
        }

        AetherPort start() {
            startThreads(this::run);
            return this;
        }

        @Override
        void startPoll(int descriptor, int events) {
            fdToChannelLock.readLock().lock();
            try {
                PollableChannel channel = fdToChannel.get(descriptor);
                if (channel != null)
                    queue.arm(descriptor, events, channel);
            } catch (IOException failure) {
                throw new UncheckedIOException(failure);
            } finally {
                fdToChannelLock.readLock().unlock();
            }
        }

        @Override
        protected void preUnregister(int descriptor) {
            queue.disarm(descriptor);
        }

        @Override
        void executeOnHandlerTask(Runnable task) {
            synchronized (this) {
                if (stopping)
                    throw new RejectedExecutionException();
                offerTask(task);
                try {
                    queue.wakeup();
                } catch (IOException failure) {
                    throw new UncheckedIOException(failure);
                }
            }
        }

        @Override
        void shutdownHandlerTasks() {
            synchronized (this) {
                if (stopping)
                    return;
                stopping = true;
                try {
                    if (threadCount() == 0)
                        queue.close();
                    else
                        queue.wakeup();
                } catch (IOException failure) {
                    throw new UncheckedIOException(failure);
                }
            }
        }

        private void run() {
            Runnable handler = this::run;
            boolean replace = false;
            try {
                for (;;) {
                    Runnable task = pollTask();
                    if (task != null) {
                        replace = true;
                        task.run();
                        replace = false;
                        continue;
                    }

                    List<AetherPollQueue.Ready<PollableChannel>> ready;
                    pollLock.lock();
                    try {
                        if (stopping)
                            return;
                        ready = queue.poll(-1);
                    } finally {
                        pollLock.unlock();
                    }

                    for (var event : ready) {
                        replace = true;
                        event.attachment().onEvent(event.events(), Invoker.isBoundToAnyGroup());
                        replace = false;
                    }
                }
            } catch (IOException failure) {
                throw new UncheckedIOException(failure);
            } finally {
                if (threadExit(handler, replace && !stopping) == 0 && stopping) {
                    try {
                        queue.close();
                    } catch (IOException failure) {
                        throw new UncheckedIOException(failure);
                    }
                }
            }
        }
    }
}
