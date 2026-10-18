/* A benchmark for the two byte-moving paths this system is built on: the
 * anonymous pipe and the Unix socket. */

#include <aether/ipc.h>
#include <aether/info.h>
#include <aether/syscall.h>
#include <aether/types.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* How much is moved and in what pieces. */
#define BLOCK_SIZE 65536U
#define PIPE_BYTES (32U * 1024U * 1024U)
#define SOCKET_BYTES (32U * 1024U * 1024U)
#define NAMED_BYTES (8U * 1024U * 1024U)
#define SMALL_WRITES 4000U
#define BASELINE_LOOPS 20000U
#define ROUND_TRIPS 2000U
#define RAW_ROUNDS 50000U
#define RAW_WARM_ROUNDS 128U
#define SERVER_LOOPS 2000U
#define TIMEOUT_LOOPS 200U
#define MAPPING_ROUNDS 2000U
#define PING_ROUNDS 2000U
/* How many children the wait for one that has already gone is timed over. */
#define REAP_LOOPS 32U

/* One byte-wide question asked and answered, which is the smallest transfer
 * there is: whatever this costs is the part of every other number here that
 * does not shrink as the blocks get smaller. */
#define LATENCY_BYTE 0x2a

static double now_seconds(void) {
    struct timespec moment;
    clock_gettime(CLOCK_MONOTONIC, &moment);
    return (double)moment.tv_sec + (double)moment.tv_nsec / 1000000000.0;
}

static void report(const char *what, size_t bytes, double seconds,
                   unsigned long requests) {
    double megabytes = (double)bytes / (1024.0 * 1024.0);
    double rate = seconds > 0.0 ? megabytes / seconds : 0.0;
    double microseconds = seconds > 0.0 && requests != 0
                              ? seconds * 1000000.0 / (double)requests
                              : 0.0;
    printf("bench: %-12s %8.2f MiB/s  %10.3f us/request  (%zu bytes in "
           "%.3f s)\n",
           what, rate, microseconds, bytes, seconds);
    fflush(stdout);
}

/* What a writer thread is told: where to put the bytes and how many of them
 * there are, in pieces of what size. */
struct writer {
    int descriptor;
    size_t total;
    size_t block;
    int close_after;
    int error;
    size_t done;
};

static void *write_bytes(void *pointer) {
    struct writer *writer = pointer;
    unsigned char *block = malloc(writer->block);
    if (block == NULL) {
        printf("bench: the writer had no room for %zu bytes (%s)\n",
               writer->block, strerror(errno));
        fflush(stdout);
        writer->error = 1;
        return NULL;
    }
    memset(block, 0xa5, writer->block);
    size_t written = 0;
    while (written < writer->total) {
        size_t amount = writer->total - written;
        if (amount > writer->block)
            amount = writer->block;
        ssize_t result = write(writer->descriptor, block, amount);
        if (result <= 0) {
            printf("bench: the writer stopped at %zu of %zu, %zu bytes at a "
                   "time on %d (%s)\n",
                   written, writer->total, writer->block, writer->descriptor,
                   strerror(errno));
            fflush(stdout);
            writer->error = 1;
            break;
        }
        written += (size_t)result;
        writer->done = written;
    }
    free(block);
    if (writer->close_after)
        if (close(writer->descriptor) != 0) {
            printf("bench: the writer's end (%d) would not close after %zu "
                   "bytes (%s)\n",
                   writer->descriptor, written, strerror(errno));
            fflush(stdout);
            writer->error = 1;
        }
    return NULL;
}

/* Read until the far end is gone, which is what makes a short block a partial
 * answer rather than the end of the stream. */
static int read_all(int descriptor, size_t block) {
    unsigned char *sink = malloc(block);
    if (sink == NULL)
        return -1;
    size_t taken = 0;
    for (;;) {
        ssize_t result = read(descriptor, sink, block);
        if (result == 0) {
            free(sink);
            return 0;
        }
        if (result < 0) {
            if (errno == EINTR)
                continue;
            printf("bench: the reader of %d stopped after %zu bytes (%s)\n",
                   descriptor, taken, strerror(errno));
            fflush(stdout);
            free(sink);
            return -1;
        }
        taken += (size_t)result;
    }
}

/* The two-thread shape every throughput question here shares: a writer on
 * another thread, a reader on this one, and the clock around the pair. */
static double transfer(int reading, int writing, size_t total, size_t block) {
    struct writer writer = {.descriptor = writing,
                            .total = total,
                            .block = block,
                            .close_after = 1};
    pthread_t thread;
    double start = now_seconds();
    if (pthread_create(&thread, NULL, write_bytes, &writer) != 0) {
        printf("bench: the writing thread was not made (%s)\n",
               strerror(errno));
        fflush(stdout);
        return -1.0;
    }
    if (read_all(reading, block) != 0) {
        printf("bench: the reader stopped (%s)\n", strerror(errno));
        fflush(stdout);
        (void)pthread_join(thread, NULL);
        return -1.0;
    }
    if (close(reading) != 0) {
        printf("bench: the read end would not close (%s)\n", strerror(errno));
        fflush(stdout);
        return -1.0;
    }
    if (pthread_join(thread, NULL) != 0 || writer.error) {
        printf("bench: the writer stopped (%s, %d)\n", strerror(errno),
               writer.error);
        fflush(stdout);
        return -1.0;
    }
    return now_seconds() - start;
}

/* What one request costs when the bytes are not the point: the same pipe and
 * the same threads, moving one byte at a time. */
static int bench_pipe(void) {
    int pair[2];
    if (pipe(pair) != 0) {
        printf("bench: pipe could not be made: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    double seconds = transfer(pair[0], pair[1], PIPE_BYTES, BLOCK_SIZE);
    if (seconds < 0.0) {
        printf("bench: pipe transfer failed: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    report("pipe-64k", PIPE_BYTES, seconds, PIPE_BYTES / BLOCK_SIZE);
    if (pipe(pair) != 0)
        return -1;
    size_t warm_bytes = 8U * PIPE_BYTES;
    seconds = transfer(pair[0], pair[1], warm_bytes, BLOCK_SIZE);
    if (seconds < 0.0)
        return -1;
    report("pipe-warm", warm_bytes, seconds, warm_bytes / BLOCK_SIZE);
    if (pipe(pair) != 0)
        return -1;
    seconds = transfer(pair[0], pair[1], SMALL_WRITES, 1);
    if (seconds < 0.0) {
        printf("bench: one-byte pipe transfer failed: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    report("pipe-1b", SMALL_WRITES, seconds, SMALL_WRITES);
    return 0;
}

static int bench_socketpair(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        printf("bench: socketpair could not be made: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    double seconds = transfer(pair[0], pair[1], SOCKET_BYTES, BLOCK_SIZE);
    if (seconds < 0.0) {
        printf("bench: socketpair transfer failed: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    report("socketpair", SOCKET_BYTES, seconds, SOCKET_BYTES / BLOCK_SIZE);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return -1;
    seconds = transfer(pair[0], pair[1], SMALL_WRITES, 1);
    if (seconds < 0.0) {
        printf("bench: one-byte socketpair failed: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    report("sock-1b", SMALL_WRITES, seconds, SMALL_WRITES);
    return 0;
}

/* A socket with a name, which is the path a program that is not the program it
 * is talking to has to take: the name is looked up in the filesystem, the
 * listening socket accepts, and only then are there two ends. */
#define NAMED_PATH "/tmp/aether-bench-socket"

struct connector {
    struct sockaddr_un address;
    const char *why;
    size_t written;
    int error;
};

static void *connect_named(void *pointer) {
    struct connector *connector = pointer;
    int peer = socket(AF_UNIX, SOCK_STREAM, 0);
    if (peer < 0) {
        connector->error = 1;
        connector->why = "socket";
        return NULL;
    }
    if (connect(peer, (const struct sockaddr *)&connector->address,
                sizeof(connector->address)) != 0) {
        connector->error = 1;
        connector->why = "connect";
        close(peer);
        return NULL;
    }
    struct writer writer = {.descriptor = peer,
                            .total = NAMED_BYTES,
                            .block = BLOCK_SIZE,
                            .close_after = 1,
                            .error = 0};
    (void)write_bytes(&writer);
    connector->error = writer.error;
    connector->why = "write";
    connector->written = writer.total;
    return NULL;
}

static int bench_named(void) {
    const char *path = NAMED_PATH;
    if (unlink(path) != 0 && errno != ENOENT)
        return -1;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0)
        return -1;
    struct connector connector;
    memset(&connector, 0, sizeof(connector));
    connector.address.sun_family = AF_UNIX;
    memcpy(connector.address.sun_path, path, strlen(path) + 1);
    if (bind(listener, (const struct sockaddr *)&connector.address,
             sizeof(connector.address)) != 0 ||
        listen(listener, 4) != 0) {
        printf("bench: named socket could not be bound: %s\n", strerror(errno));
        fflush(stdout);
        close(listener);
        return -1;
    }
    pthread_t thread;
    double start = now_seconds();
    if (pthread_create(&thread, NULL, connect_named, &connector) != 0) {
        close(listener);
        return -1;
    }
    int connection = accept(listener, NULL, NULL);
    if (connection < 0) {
        printf("bench: accept failed: %s\n", strerror(errno));
        fflush(stdout);
        (void)pthread_join(thread, NULL);
        close(listener);
        return -1;
    }
    if (read_all(connection, BLOCK_SIZE) != 0) {
        (void)pthread_join(thread, NULL);
        close(listener);
        return -1;
    }
    double seconds = now_seconds() - start;
    if (close(connection) != 0 || close(listener) != 0 ||
        pthread_join(thread, NULL) != 0 || connector.error ||
        unlink(path) != 0) {
        printf("bench: named socket transfer failed: %s after %zu bytes\n",
               connector.why != NULL ? connector.why : "near end",
               connector.written);
        fflush(stdout);
        return -1;
    }
    report("unix-named", NAMED_BYTES, seconds, NAMED_BYTES / BLOCK_SIZE);
    return 0;
}

/* The round trip of one byte on a socketpair, which is two requests -- a write
 * and the read that takes the byte -- and two answers. */
struct pinger {
    int descriptor;
    unsigned int round_trips;
    int error;
};

static void *echo(void *pointer) {
    struct pinger *pinger = pointer;
    unsigned char byte = 0;
    for (unsigned int index = 0; index < pinger->round_trips; ++index) {
        if (read(pinger->descriptor, &byte, 1) != 1) {
            pinger->error = 1;
            break;
        }
        if (write(pinger->descriptor, &byte, 1) != 1) {
            pinger->error = 1;
            break;
        }
    }
    return NULL;
}

/* What went wrong, and whether the program is still being served at all. */
static void stuck(int descriptor, unsigned int index, const char *what,
                  double start) {
    int failure = errno;
    printf("bench: round trip %s %u failed at %.3f s (%s)\n", what, index,
           now_seconds() - start, strerror(failure));
    fflush(stdout);
    struct pollfd watch = {.fd = descriptor, .events = POLLIN, .revents = 0};
    errno = 0;
    int ready = poll(&watch, 1, 0);
    printf("bench: readiness answered %d (%#x, %s) at %.3f s\n", ready,
           watch.revents, ready < 0 ? strerror(errno) : "no error",
           now_seconds() - start);
    fflush(stdout);
}

static int bench_latency(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        printf("bench: socketpair failed (%s)\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    struct pinger pinger = {pair[1], ROUND_TRIPS, 0};
    pthread_t thread;
    double start = now_seconds();
    if (pthread_create(&thread, NULL, echo, &pinger) != 0) {
        printf("bench: the echo thread was not made (%s)\n", strerror(errno));
        fflush(stdout);
        close(pair[0]);
        close(pair[1]);
        return -1;
    }
    unsigned char byte = LATENCY_BYTE;
    unsigned int reached = 0;
    for (unsigned int index = 0; index < ROUND_TRIPS; ++index) {
        reached = index;
        if (write(pair[0], &byte, 1) != 1) {
            stuck(pair[0], index, "write", start);
            pinger.error = 1;
            break;
        }
        if (read(pair[0], &byte, 1) != 1) {
            stuck(pair[0], index, "read", start);
            pinger.error = 1;
            break;
        }
    }
    double seconds = now_seconds() - start;
    if (close(pair[0]) != 0 || pthread_join(thread, NULL) != 0 ||
        pinger.error || close(pair[1]) != 0) {
        printf("bench: the round trip stopped at %u (echo error %d)\n", reached,
               pinger.error);
        fflush(stdout);
        return -1;
    }
    /* A round trip is not a request either -- it is four of them -- so it is
     * reported as the one thing it is: the time a byte takes to go out, be
     * answered, and come back to the program that sent it. */
    printf("bench: %-12s %10.3f us/round-trip  (%u one-byte round trips in "
           "%.3f s)\n",
           "round-trip", seconds * 1000000.0 / (double)ROUND_TRIPS, ROUND_TRIPS,
           seconds);
    fflush(stdout);
    return 0;
}

/* The measurement underneath every other one: a message that goes from one
 * thread to another with nothing in between but the kernel. */
struct raw_side {
    aether_handle_t queue;
    const struct aether_queue_header *mapping;
    aether_handle_t peer;
    unsigned int rounds;
    bool responder;
    int error;
};

/* One message in, one message out -- or the other way round for the side that
 * starts. */
static int raw_exchange(struct raw_side *side, bool sending) {
    for (unsigned int index = 0; index < side->rounds; ++index) {
        if (sending) {
            struct aether_message message = {.cookie = index + 1};
            if (aether_channel_send(side->peer, &message) != AETHER_OK)
                return -1;
        }
        struct aether_completion completion;
        aether_handle_t memory;
        for (;;) {
            int result = aether_queue_receive(side->queue, side->mapping,
                                              &completion, &memory);
            if (result == AETHER_OK)
                break;
            if (result != AETHER_BUSY)
                return -1;
            result = aether_queue_wait(side->queue, side->mapping, UINT64_MAX);
            if (result != AETHER_OK)
                return -1;
        }
        if (!sending) {
            struct aether_message message = {.cookie = completion.cookie};
            if (aether_channel_send(side->peer, &message) != AETHER_OK)
                return -1;
        }
    }
    return 0;
}

static void *raw_responder(void *pointer) {
    struct raw_side *side = pointer;
    if (aether_channel_map(side->peer) < 0) {
        side->error = -1;
        return NULL;
    }
    side->rounds = RAW_WARM_ROUNDS;
    side->error = raw_exchange(side, false);
    side->rounds = RAW_ROUNDS;
    if (side->error == 0)
        side->error = raw_exchange(side, false);
    return NULL;
}

/* The kernel's own round trip, reported beside the server's. */
static int bench_raw(void) {
    struct raw_side responder = {.rounds = RAW_ROUNDS, .responder = true};
    struct raw_side caller = {.rounds = RAW_ROUNDS};
    int64_t handle;
    handle = aether_queue_create(2);
    if (handle < 0)
        return -1;
    responder.queue = (uint64_t)handle;
    int64_t address = aether_queue_map(responder.queue, 0, 0);
    if (address < 0)
        return -1;
    responder.mapping = (const struct aether_queue_header *)address;
    handle = aether_queue_create(2);
    if (handle < 0)
        return -1;
    caller.queue = (uint64_t)handle;
    address = aether_queue_map(caller.queue, 0, 0);
    if (address < 0)
        return -1;
    caller.mapping = (const struct aether_queue_header *)address;
    /* Each side is sent to through a channel on the other side's queue, so
     * what one thread publishes is what the other one is waiting for. */
    handle = aether_channel_create(caller.queue);
    if (handle < 0)
        return -1;
    responder.peer = (uint64_t)handle;
    handle = aether_channel_create(responder.queue);
    if (handle < 0)
        return -1;
    caller.peer = (uint64_t)handle;
    if (aether_channel_map(caller.peer) < 0)
        return -1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, raw_responder, &responder) != 0)
        return -1;
    caller.rounds = RAW_WARM_ROUNDS;
    if (raw_exchange(&caller, true) != 0)
        return -1;
    caller.rounds = RAW_ROUNDS;
    double start = now_seconds();
    caller.error = raw_exchange(&caller, true);
    double seconds = now_seconds() - start;
    if (caller.error != 0 || pthread_join(thread, NULL) != 0 ||
        responder.error != 0)
        return -1;
    printf("bench: %-12s %10.3f us/round-trip  (%u fast ring round trips in "
           "%.3f s)\n",
           "raw-ipc", seconds * 1000000.0 / (double)RAW_ROUNDS, RAW_ROUNDS,
           seconds);
    fflush(stdout);
    /* The same exchange across two address spaces, to price the switch. */
    struct raw_side process_responder = {.rounds = RAW_ROUNDS};
    struct raw_side process_caller = {.rounds = RAW_ROUNDS};
    handle = aether_queue_create(2);
    if (handle < 0)
        return -1;
    process_responder.queue = (uint64_t)handle;
    address = aether_queue_map(process_responder.queue, 0, 0);
    if (address < 0)
        return -1;
    process_responder.mapping = (const struct aether_queue_header *)address;
    handle = aether_queue_create(2);
    if (handle < 0)
        return -1;
    process_caller.queue = (uint64_t)handle;
    address = aether_queue_map(process_caller.queue, 0, 0);
    if (address < 0)
        return -1;
    process_caller.mapping = (const struct aether_queue_header *)address;
    handle = aether_channel_create(process_caller.queue);
    if (handle < 0)
        return -1;
    process_responder.peer = (uint64_t)handle;
    handle = aether_channel_create(process_responder.queue);
    if (handle < 0)
        return -1;
    process_caller.peer = (uint64_t)handle;
    pid_t echo = fork();
    if (echo == 0) {
        if (aether_channel_map(process_responder.peer) < 0)
            _exit(1);
        process_responder.rounds = RAW_WARM_ROUNDS;
        if (raw_exchange(&process_responder, false) != 0)
            _exit(1);
        process_responder.rounds = RAW_ROUNDS;
        _exit(raw_exchange(&process_responder, false) != 0);
    }
    if (echo < 0 || aether_channel_map(process_caller.peer) < 0)
        return -1;
    process_caller.rounds = RAW_WARM_ROUNDS;
    if (raw_exchange(&process_caller, true) != 0)
        return -1;
    process_caller.rounds = RAW_ROUNDS;
    start = now_seconds();
    process_caller.error = raw_exchange(&process_caller, true);
    seconds = now_seconds() - start;
    int echo_status;
    if (process_caller.error != 0 || waitpid(echo, &echo_status, 0) != echo ||
        echo_status != 0)
        return -1;
    printf("bench: %-12s %10.3f us/round-trip  (%u cross-process round trips "
           "in %.3f s)\n",
           "raw-process", seconds * 1000000.0 / (double)RAW_ROUNDS, RAW_ROUNDS,
           seconds);
    fflush(stdout);
    /* What the send alone costs, with nobody waiting for it: the same call,
     * with the receiving taken out. */
    struct raw_side solo = {.rounds = 1};
    handle = aether_queue_create(2);
    if (handle < 0)
        return -1;
    solo.queue = (uint64_t)handle;
    address = aether_queue_map(solo.queue, 0, 0);
    if (address < 0)
        return -1;
    solo.mapping = (const struct aether_queue_header *)address;
    handle = aether_channel_create(solo.queue);
    if (handle < 0)
        return -1;
    solo.peer = (uint64_t)handle;
    if (aether_channel_map(solo.peer) < 0)
        return -1;
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
        struct aether_message message = {.cookie = index + 1};
        if (aether_channel_send(solo.peer, &message) != AETHER_OK) {
            printf("bench: raw send failed\n");
            fflush(stdout);
            return -1;
        }
        struct aether_completion completion;
        aether_handle_t memory;
        if (aether_queue_receive(solo.queue, solo.mapping, &completion,
                                 &memory) != AETHER_OK) {
            printf("bench: raw drain failed\n");
            fflush(stdout);
            return -1;
        }
    }
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u sends and drains in %.3f s)\n",
           "raw-send", seconds * 1000000.0 / (double)SERVER_LOOPS, SERVER_LOOPS,
           seconds);
    fflush(stdout);
    return 0;
}

/* The same round trip with the send and the wait for what comes back in one
 * call. */
static int raw_call_exchange(struct raw_side *side, bool sending) {
    struct aether_completion completion;
    aether_handle_t memory;
    for (unsigned int index = 0; index < side->rounds; ++index) {
        uint64_t cookie = index + 1;
        if (!sending) {
            /* This side answers, so the question has to have arrived first. */
            for (;;) {
                int result = aether_queue_receive(side->queue, side->mapping,
                                                  &completion, &memory);
                if (result == AETHER_OK)
                    break;
                if (result != AETHER_BUSY)
                    return -1;
                if (aether_queue_wait(side->queue, side->mapping, UINT64_MAX) !=
                    AETHER_OK)
                    return -1;
            }
            cookie = completion.cookie;
        }
        struct aether_message message = {.cookie = cookie};
        if (!sending && index + 1 == side->rounds) {
            /* Nobody answers the last one, so it is a send: a call would wait
             * for a message that is not coming. */
            if (aether_channel_send(side->peer, &message) != AETHER_OK)
                return -1;
            break;
        }
        int result = aether_channel_call(side->peer, &message, side->queue,
                                         side->mapping, UINT64_MAX);
        if (result != AETHER_OK)
            return -1;
        if (sending) {
            /* A cancelled wait may resume successfully before the reply.
             * Recheck the ring, as with a separate send and queue wait. */
            for (;;) {
                result = aether_queue_receive(side->queue, side->mapping,
                                              &completion, &memory);
                if (result == AETHER_OK)
                    break;
                if (result != AETHER_BUSY ||
                    aether_queue_wait(side->queue, side->mapping, UINT64_MAX) !=
                        AETHER_OK)
                    return -1;
            }
        }
    }
    return 0;
}

static void *raw_call_responder(void *pointer) {
    struct raw_side *side = pointer;
    if (aether_channel_map(side->peer) < 0) {
        side->error = -1;
        return NULL;
    }
    side->rounds = RAW_WARM_ROUNDS;
    side->error = raw_call_exchange(side, false);
    side->rounds = RAW_ROUNDS;
    if (side->error == 0)
        side->error = raw_call_exchange(side, false);
    return NULL;
}

static int bench_call(void) {
    struct raw_side responder = {.rounds = RAW_ROUNDS, .responder = true};
    struct raw_side caller = {.rounds = RAW_ROUNDS};
    int64_t handle = aether_queue_create(2);
    if (handle < 0)
        return -1;
    responder.queue = (uint64_t)handle;
    int64_t address = aether_queue_map(responder.queue, 0, 0);
    if (address < 0)
        return -1;
    responder.mapping = (const struct aether_queue_header *)address;
    handle = aether_queue_create(2);
    if (handle < 0)
        return -1;
    caller.queue = (uint64_t)handle;
    address = aether_queue_map(caller.queue, 0, 0);
    if (address < 0)
        return -1;
    caller.mapping = (const struct aether_queue_header *)address;
    handle = aether_channel_create(caller.queue);
    if (handle < 0)
        return -1;
    responder.peer = (uint64_t)handle;
    handle = aether_channel_create(responder.queue);
    if (handle < 0)
        return -1;
    caller.peer = (uint64_t)handle;
    pthread_t thread;
    if (pthread_create(&thread, NULL, raw_call_responder, &responder) != 0)
        return -1;
    caller.rounds = RAW_WARM_ROUNDS;
    if (raw_call_exchange(&caller, true) != 0)
        return -1;
    caller.rounds = RAW_ROUNDS;
    double start = now_seconds();
    caller.error = raw_call_exchange(&caller, true);
    double seconds = now_seconds() - start;
    if (caller.error != 0 || pthread_join(thread, NULL) != 0 ||
        responder.error != 0) {
        printf("bench: raw call failed\n");
        fflush(stdout);
        return -1;
    }
    printf("bench: %-12s %10.3f us/round-trip  (%u call round trips in "
           "%.3f s)\n",
           "raw-call", seconds * 1000000.0 / (double)RAW_ROUNDS, RAW_ROUNDS,
           seconds);
    fflush(stdout);
    return 0;
}

#define WAIT_WORKERS 8U
static int check_inline_ipc(void) {
    int64_t queue = aether_queue_create(2);
    if (queue < 0)
        return -1;
    int64_t address = aether_queue_map((uint64_t)queue, 0, 0);
    int64_t channel = aether_channel_create((uint64_t)queue);
    if (address < 0 || channel < 0)
        return -1;
    const struct aether_queue_header *mapping = (const void *)address;
    unsigned int lengths[] = {0, 1, 8, 9, 24, 25, 64};
    for (unsigned int call = 0; call < 2; ++call) {
        for (size_t index = 0; index < sizeof(lengths) / sizeof(lengths[0]);
             ++index) {
            struct aether_message message = {.cookie = UINT64_MAX - index,
                                             .control_length = lengths[index]};
            for (unsigned int byte = 0; byte < message.control_length; ++byte)
                message.control[byte] = (uint8_t)(byte + 0x80);
            int result =
                call ? aether_channel_call((uint64_t)channel, &message,
                                           (uint64_t)queue, mapping, UINT64_MAX)
                     : aether_channel_send((uint64_t)channel, &message);
            struct aether_completion completion;
            aether_handle_t held;
            if (result != AETHER_OK ||
                aether_queue_receive((uint64_t)queue, mapping, &completion,
                                     &held) != AETHER_OK ||
                held != 0 || completion.cookie != message.cookie ||
                completion.control_length != message.control_length ||
                memcmp(completion.control, message.control,
                       sizeof(message.control)) != 0 ||
                completion.sender_thread == 0 || completion.sender_program == 0)
                return -1;
        }
    }
    if (aether_call6(AETHER_SYS_CHANNEL_SEND_INLINE, (uint64_t)channel, 0, 25,
                     0, 0, 0) != AETHER_INVALID ||
        aether_call6(AETHER_SYS_WAIT_QUEUE, (uint64_t)queue, 0, 0, 1, 0, 0) !=
            AETHER_BAD_HANDLE ||
        aether_call6(AETHER_SYS_WAIT_QUEUE, (uint64_t)channel, 0, 0, 0, 0, 0) !=
            AETHER_WRONG_TYPE ||
        aether_call6(0x0f, 0, 0, 0, 0, 0, 0) != AETHER_NOT_SUPPORTED ||
        aether_call6(0xffff, 0, 0, 0, 0, 0, 0) != AETHER_NOT_SUPPORTED)
        return -1;
    int64_t restricted =
        aether_duplicate_handle((uint64_t)channel, 0, AETHER_RIGHT_INSPECT);
    struct aether_message empty = {0};
    if (restricted < 0 ||
        aether_channel_send((uint64_t)restricted, &empty) != AETHER_DENIED ||
        aether_channel_call((uint64_t)channel, &empty, 0, NULL, UINT64_MAX) !=
            AETHER_BAD_HANDLE)
        return -1;
    if (aether_destroy_handle((uint64_t)restricted) != AETHER_OK ||
        aether_destroy_handle((uint64_t)channel) != AETHER_OK ||
        aether_unmap(0, (uint64_t)address, mapping->mapping_size) !=
            AETHER_OK ||
        aether_destroy_handle((uint64_t)queue) != AETHER_OK)
        return -1;
    puts("bench: inline IPC lengths, rights and rejected calls passed");
    fflush(stdout);
    return 0;
}

static int check_fast_ipc(void) {
    int64_t queue = aether_queue_create(32);
    int64_t watcher = aether_queue_create(2);
    int64_t channel = aether_channel_create_tagged((uint64_t)queue, 0x5151);
    int64_t other = aether_channel_create((uint64_t)queue);
    if (queue < 0 || watcher < 0 || channel < 0 || other < 0)
        return -1;
    int64_t address = aether_queue_map((uint64_t)queue, 0, 0);
    int64_t channel_address = aether_channel_map((uint64_t)channel);
    if (address < 0 || channel_address < 0)
        return -1;
    const struct aether_queue_header *mapping = (const void *)address;
    const struct aether_queue_header *view = (const void *)channel_address;
    if (view->fast_tag != 0x5151 ||
        view->fast_capacity != AETHER_QUEUE_FAST_CAPACITY ||
        view->fast_sender_thread == 0 || view->fast_sender_program == 0 ||
        aether_channel_map((uint64_t)other) != AETHER_BUSY ||
        aether_queue_watch((uint64_t)watcher, (uint64_t)queue, 0) !=
            AETHER_BUSY)
        return -1;
    const volatile unsigned char *pages = (const void *)mapping;
    for (uint64_t offset = 0; offset < mapping->mapping_size; offset += 4096)
        (void)pages[offset];
    enum {
        FAST = AETHER_QUEUE_FAST_CAPACITY,
        LEGACY = 32,
        TOTAL = FAST + LEGACY
    };
    bool seen[TOTAL + 1] = {0};
    for (unsigned int index = 0; index < TOTAL; ++index) {
        struct aether_message message = {.cookie = index + 1,
                                         .control_length = 8};
        memcpy(message.control, &message.cookie, sizeof(message.cookie));
        if (aether_channel_send((uint64_t)channel, &message) != AETHER_OK)
            return -1;
    }
    struct aether_message extra = {.cookie = TOTAL + 1};
    if (aether_channel_send((uint64_t)channel, &extra) != AETHER_BUSY ||
        !aether_queue_pending(mapping) ||
        aether_queue_wait((uint64_t)queue, mapping, UINT64_MAX) != AETHER_OK)
        return -1;
    for (unsigned int count = 0; count < TOTAL; ++count) {
        struct aether_completion completion;
        aether_handle_t held = 1;
        if (aether_queue_receive((uint64_t)queue, mapping, &completion,
                                 &held) != AETHER_OK ||
            held != 0 || completion.cookie == 0 || completion.cookie > TOTAL ||
            seen[completion.cookie] || completion.control_length != 8 ||
            completion.sender_thread != view->fast_sender_thread ||
            completion.sender_program != view->fast_sender_program)
            return -1;
        uint64_t cookie;
        memcpy(&cookie, completion.control, sizeof(cookie));
        if (cookie != completion.cookie)
            return -1;
        seen[completion.cookie] = true;
    }
    if (aether_channel_close((uint64_t)channel) != AETHER_OK ||
        aether_channel_send((uint64_t)channel, &extra) != AETHER_CLOSED)
        return -1;
    size_t ring = view->fast_capacity * sizeof(struct aether_completion);
    ring = (ring + 4095) & ~(size_t)4095;
    if (aether_unmap(0, (uint64_t)channel_address, 3 * 4096 + ring) !=
            AETHER_OK ||
        aether_unmap(0, (uint64_t)address, mapping->mapping_size) != AETHER_OK)
        return -1;
    if (aether_destroy_handle((uint64_t)channel) != AETHER_OK ||
        aether_destroy_handle((uint64_t)other) != AETHER_OK ||
        aether_destroy_handle((uint64_t)watcher) != AETHER_OK ||
        aether_destroy_handle((uint64_t)queue) != AETHER_OK)
        return -1;
    puts(
        "bench: fast ring identity, backpressure fallback and fairness passed");
    fflush(stdout);
    return 0;
}

static uint32_t wait_gate;
static uint32_t wait_ready;

static void *wait_forever(void *unused) {
    (void)unused;
    (void)__atomic_fetch_add(&wait_ready, 1U, __ATOMIC_RELEASE);
    while (__atomic_load_n(&wait_gate, __ATOMIC_ACQUIRE) == 0) {
        int result = aether_futex_wait(&wait_gate, 0, UINT64_MAX);
        if (result != AETHER_OK && result != AETHER_BUSY)
            return (void *)1;
    }
    return NULL;
}

static int check_mixed_waits(void) {
    pthread_t workers[WAIT_WORKERS];
    for (unsigned int index = 0; index < WAIT_WORKERS; ++index)
        if (pthread_create(&workers[index], NULL, wait_forever, NULL) != 0)
            return -1;
    while (__atomic_load_n(&wait_ready, __ATOMIC_ACQUIRE) != WAIT_WORKERS)
        (void)sched_yield();
    uint32_t timer = 0;
    for (unsigned int index = 0; index < 4; ++index) {
        uint64_t deadline =
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(2000000);
        if (aether_futex_wait(&timer, 0, deadline) != AETHER_TIMED_OUT)
            return -1;
    }
    __atomic_store_n(&wait_gate, 1U, __ATOMIC_RELEASE);
    if (aether_futex_wake(&wait_gate, UINT32_MAX) < 0)
        return -1;
    for (unsigned int index = 0; index < WAIT_WORKERS; ++index) {
        void *result;
        if (pthread_join(workers[index], &result) != 0 || result != NULL)
            return -1;
    }
    printf("bench: mixed finite/infinite waits passed\n");
    fflush(stdout);
    return 0;
}

static int check_queue_waits(void) {
    struct aether_queue_wait waits[AETHER_WAIT_MAX_QUEUES];
    for (size_t index = 0; index < AETHER_WAIT_MAX_QUEUES; ++index) {
        int64_t queue = aether_queue_create(2);
        if (queue < 0)
            return -1;
        waits[index] = (struct aether_queue_wait){(uint64_t)queue, 0};
    }
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(2000000);
    if (aether_wait_queues(waits, AETHER_WAIT_MAX_QUEUES, deadline) !=
        AETHER_OK)
        return -1;
    int64_t alias =
        aether_duplicate_handle(waits[0].queue, 0, AETHER_RIGHT_READ);
    if (alias < 0)
        return -1;
    aether_handle_t last = waits[AETHER_WAIT_MAX_QUEUES - 1].queue;
    waits[AETHER_WAIT_MAX_QUEUES - 1].queue = (uint64_t)alias;
    if (aether_wait_queues(waits, AETHER_WAIT_MAX_QUEUES, 0) != AETHER_INVALID)
        return -1;
    waits[AETHER_WAIT_MAX_QUEUES - 1].queue = 0;
    if (aether_wait_queues(waits, AETHER_WAIT_MAX_QUEUES, 0) !=
        AETHER_BAD_HANDLE)
        return -1;
    waits[AETHER_WAIT_MAX_QUEUES - 1].queue = last;
    (void)aether_destroy_handle((uint64_t)alias);
    for (size_t index = 0; index < AETHER_WAIT_MAX_QUEUES; ++index)
        (void)aether_destroy_handle(waits[index].queue);
    printf("bench: queue wait limits, aliases and rollback passed\n");
    fflush(stdout);
    return 0;
}

#include "bench-arch.h"

static int bench_baseline(void) {
    double start = now_seconds();
    for (unsigned int index = 0; index < BASELINE_LOOPS; ++index)
        (void)getpid();
    double seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u getpid calls in %.3f s)\n",
           "getpid", seconds * 1000000.0 / (double)BASELINE_LOOPS,
           BASELINE_LOOPS, seconds);
    fflush(stdout);
    struct timespec moment;
    start = now_seconds();
    for (unsigned int index = 0; index < BASELINE_LOOPS; ++index)
        (void)clock_gettime(CLOCK_MONOTONIC, &moment);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u clock reads in %.3f s)\n", "clock",
           seconds * 1000000.0 / (double)BASELINE_LOOPS, BASELINE_LOOPS,
           seconds);
    fflush(stdout);
    start = now_seconds();
    for (unsigned int index = 0; index < BASELINE_LOOPS; ++index)
        (void)sched_yield();
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u yields in %.3f s)\n", "yield",
           seconds * 1000000.0 / (double)BASELINE_LOOPS, BASELINE_LOOPS,
           seconds);
    fflush(stdout);
    return bench_high_clock();
}

/* View-backed calls, then the smallest request the POSIX server answers. */
static int bench_server(void) {
    struct rlimit limit;
    volatile pid_t sink = 0;
    pid_t (*volatile getppid_call)(void) = getppid;
    pid_t (*volatile getpgid_call)(pid_t) = getpgid;
    double start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        sink += getppid_call();
    double seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call\n", "getppid-view",
           seconds * 1000000.0 / (double)SERVER_LOOPS);
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        sink += getpgid_call(0);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call\n", "getpgid-view",
           seconds * 1000000.0 / (double)SERVER_LOOPS);
    start = now_seconds();
    volatile pid_t target = 1;
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        sink += getpgid_call(target);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call\n", "getpgid-parent",
           seconds * 1000000.0 / (double)SERVER_LOOPS);
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        (void)getrlimit(RLIMIT_NOFILE, &limit);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/request  (%u server requests in %.3f s)\n",
           "server-bare", seconds * 1000000.0 / (double)SERVER_LOOPS,
           SERVER_LOOPS, seconds);
    fflush(stdout);

    int pipe_parts[2];
    if (pipe(pipe_parts) != 0) {
        printf("bench: pipe failed\n");
        fflush(stdout);
        return -1;
    }
    struct pollfd watch = {.fd = pipe_parts[0], .events = POLLIN, .revents = 0};
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
        watch.revents = 0;
        (void)poll(&watch, 1, 0);
    }
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/request  (%u pipe polls in %.3f s)\n",
           "poll-bare", seconds * 1000000.0 / (double)SERVER_LOOPS,
           SERVER_LOOPS, seconds);
    fflush(stdout);

    /* The same question once the ring is mapped here, which is the state a
     * program that polls before every read is in: the descriptor has been read
     * once, so the ring it moves its bytes through is this program's, and a
     * poll of it is a question that ring can answer. */
    unsigned char primed = 0;
    if (write(pipe_parts[1], &primed, 1) != 1 ||
        read(pipe_parts[0], &primed, 1) != 1) {
        printf("bench: the poll pipe was not primed\n");
        fflush(stdout);
        return -1;
    }
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
        watch.revents = 0;
        (void)poll(&watch, 1, 0);
    }
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/request  (%u pipe polls in %.3f s)\n",
           "poll-warm", seconds * 1000000.0 / (double)SERVER_LOOPS,
           SERVER_LOOPS, seconds);
    fflush(stdout);

    /* How precisely the kernel honours a timeout, which is the tick period made
     * visible: a waiting thread is woken by whatever expires its wait, and an
     * expiry is only ever noticed on a tick, so a one-millisecond poll comes
     * back somewhere inside the tick that follows it. */
    start = now_seconds();
    for (unsigned int index = 0; index < TIMEOUT_LOOPS; ++index) {
        watch.revents = 0;
        (void)poll(&watch, 1, 1);
    }
    seconds = now_seconds() - start;
    printf(
        "bench: %-12s %10.3f ms/call  (%u one-millisecond polls in %.3f s)\n",
        "poll-1ms", seconds * 1000.0 / (double)TIMEOUT_LOOPS, TIMEOUT_LOOPS,
        seconds);
    fflush(stdout);
    (void)close(pipe_parts[0]);
    (void)close(pipe_parts[1]);

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        printf("bench: serial socketpair failed\n");
        fflush(stdout);
        return -1;
    }
    unsigned char byte = LATENCY_BYTE;
    unsigned char held = 0;
    start = now_seconds();
    for (unsigned int index = 0; index < SMALL_WRITES; ++index) {
        if (write(pair[0], &byte, 1) != 1 || read(pair[1], &held, 1) != 1) {
            printf("bench: serial transfer failed at %u\n", index);
            fflush(stdout);
            return -1;
        }
    }
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/request  (%u serial bytes in %.3f s)\n",
           "serial-1b", seconds * 1000000.0 / (double)(SMALL_WRITES * 2),
           SMALL_WRITES * 2, seconds);
    fflush(stdout);
    (void)close(pair[0]);
    (void)close(pair[1]);
    return 0;
}

/* What the server does to every stream request twice: it is handed the client's
 * buffer as a capability, maps a window onto it to copy through, and gives the
 * window back. */
static int bench_mapping(void) {
    int64_t memory =
        aether_memory_create(BLOCK_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0) {
        printf("bench: memory_create failed\n");
        fflush(stdout);
        return -1;
    }
    static const size_t sizes[2] = {BLOCK_SIZE, 4096};
    static const char *names[2] = {"map-64k", "map-4k"};
    for (unsigned int which = 0; which < 2; ++which) {
        size_t size = sizes[which];
        double start = now_seconds();
        for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
            int64_t window =
                aether_map_any(0, (aether_handle_t)memory, 0, size,
                               AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (window < 0) {
                printf("bench: map_any failed\n");
                fflush(stdout);
                return -1;
            }
            (void)aether_unmap(0, (uint64_t)window, size);
        }
        double seconds = now_seconds() - start;
        printf("bench: %-12s %10.3f us/pair  (%u map and unmap in %.3f s)\n",
               names[which], seconds * 1000000.0 / (double)SERVER_LOOPS,
               SERVER_LOOPS, seconds);
        fflush(stdout);
    }
    /* The replacement for the pair above: what a server pays to move bytes out
     * of a buffer it was handed, now that it moves them through the kernel
     * instead of through a window. */
    int64_t other =
        aether_memory_create(BLOCK_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (other < 0) {
        printf("bench: memory_create failed\n");
        fflush(stdout);
        return -1;
    }
    static const size_t copies[2] = {1, BLOCK_SIZE};
    static const char *copy_names[2] = {"copy-1b", "copy-64k"};
    for (unsigned int which = 0; which < 2; ++which) {
        double start = now_seconds();
        for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
            if (aether_memory_copy((aether_handle_t)memory, 0,
                                   (aether_handle_t)other, 0,
                                   copies[which]) != AETHER_OK) {
                printf("bench: memory_copy failed\n");
                fflush(stdout);
                return -1;
            }
        }
        double seconds = now_seconds() - start;
        printf("bench: %-12s %10.3f us/copy  (%u copies in %.3f s)\n",
               copy_names[which], seconds * 1000000.0 / (double)SERVER_LOOPS,
               SERVER_LOOPS, seconds);
        fflush(stdout);
    }
    (void)aether_destroy_handle((aether_handle_t)other);
    (void)aether_destroy_handle((aether_handle_t)memory);

    int64_t queue = aether_queue_create(2);
    if (queue < 0) {
        printf("bench: queue_create failed\n");
        fflush(stdout);
        return -1;
    }
    int64_t address = aether_queue_map((aether_handle_t)queue, 0, 0);
    if (address < 0) {
        printf("bench: queue_map failed\n");
        fflush(stdout);
        return -1;
    }
    int64_t channel = aether_channel_create((aether_handle_t)queue);
    if (channel < 0) {
        printf("bench: channel_create failed\n");
        fflush(stdout);
        return -1;
    }
    memory = aether_memory_create(4096, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0) {
        printf("bench: memory_create failed\n");
        fflush(stdout);
        return -1;
    }
    const struct aether_queue_header *mapping =
        (const struct aether_queue_header *)address;
    double start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
        struct aether_message message = {.cookie = index + 1,
                                         .memory = (aether_handle_t)memory,
                                         .length = 4096,
                                         .rights = AETHER_RIGHT_MAP |
                                                   AETHER_RIGHT_READ};
        if (aether_channel_send((aether_handle_t)channel, &message) !=
            AETHER_OK) {
            printf("bench: capability send failed\n");
            fflush(stdout);
            return -1;
        }
        struct aether_completion completion;
        aether_handle_t claimed = 0;
        if (aether_queue_receive((aether_handle_t)queue, mapping, &completion,
                                 &claimed) != AETHER_OK) {
            printf("bench: capability drain failed\n");
            fflush(stdout);
            return -1;
        }
        if (claimed != 0)
            (void)aether_destroy_handle(claimed);
    }
    double seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/pair  (%u capability sends in %.3f s)\n",
           "cap-4k", seconds * 1000000.0 / (double)SERVER_LOOPS, SERVER_LOOPS,
           seconds);
    fflush(stdout);
    (void)aether_destroy_handle((aether_handle_t)memory);
    (void)aether_destroy_handle((aether_handle_t)channel);
    (void)aether_destroy_handle((aether_handle_t)queue);
    return 0;
}

static int bench_devices(void) {
    static uint8_t buffer[BLOCK_SIZE];
    int null_fd = open("/dev/null", O_WRONLY);
    if (null_fd < 0) {
        printf("bench: /dev/null could not be opened: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    double start = now_seconds();
    for (unsigned int index = 0; index < MAPPING_ROUNDS; ++index)
        (void)write(null_fd, buffer, sizeof(buffer));
    double seconds = now_seconds() - start;
    printf(
        "bench: %-12s %10.3f us/request  (%u writes of %u bytes in %.3f s)\n",
        "null-write", seconds * 1000000.0 / (double)MAPPING_ROUNDS,
        MAPPING_ROUNDS, (unsigned int)sizeof(buffer), seconds);
    fflush(stdout);

    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        (void)write(null_fd, buffer, 1);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/request  (%u writes of 1 byte in %.3f s)\n",
           "null-1b", seconds * 1000000.0 / (double)SERVER_LOOPS, SERVER_LOOPS,
           seconds);
    fflush(stdout);
    (void)close(null_fd);

    int zero_fd = open("/dev/zero", O_RDONLY);
    if (zero_fd < 0) {
        printf("bench: /dev/zero could not be opened: %s\n", strerror(errno));
        fflush(stdout);
        return -1;
    }
    start = now_seconds();
    for (unsigned int index = 0; index < MAPPING_ROUNDS; ++index)
        (void)read(zero_fd, buffer, sizeof(buffer));
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/request  (%u reads of %u bytes in %.3f s)\n",
           "zero-read", seconds * 1000000.0 / (double)MAPPING_ROUNDS,
           MAPPING_ROUNDS, (unsigned int)sizeof(buffer), seconds);
    fflush(stdout);
    (void)close(zero_fd);

    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
        int descriptor = open("/dev/null", O_WRONLY);
        if (descriptor >= 0)
            (void)close(descriptor);
    }
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/request  (%u opens and closes in %.3f s)\n",
           "null-open", seconds * 1000000.0 / (double)SERVER_LOOPS,
           SERVER_LOOPS, seconds);
    fflush(stdout);
    /* Opening and closing are two requests, and the pair costs more than two of
     * anything else this server answers, so they are timed apart. */
    int held[500];
    unsigned int held_count = 0;
    start = now_seconds();
    for (unsigned int index = 0; index < 500; ++index) {
        held[index] = open("/dev/null", O_WRONLY);
        if (held[index] < 0)
            break;
        ++held_count;
    }
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u opens in %.3f s)\n", "null-open-1",
           seconds * 1000000.0 / (double)held_count, held_count, seconds);
    fflush(stdout);
    start = now_seconds();
    for (unsigned int index = 0; index < held_count; ++index)
        (void)close(held[index]);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u closes in %.3f s)\n",
           "null-close-1", seconds * 1000000.0 / (double)held_count, held_count,
           seconds);
    fflush(stdout);
    /* The same path, resolved by the same walk, without a descriptor at the end
     * of it: what this costs beyond a request with no argument at all is what
     * the walk and the name cost. */
    struct stat null_stat;
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        (void)stat("/dev/null", &null_stat);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u stats in %.3f s)\n", "null-stat",
           seconds * 1000000.0 / (double)SERVER_LOOPS, SERVER_LOOPS, seconds);
    fflush(stdout);
    /* The same request with names of a different shape: `/` is one component
     * and the mount the walk starts from, `/dev` is two and the last is the
     * directory the file is in. */
    struct stat short_stat;
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        (void)stat("/", &short_stat);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u stats of / in %.3f s)\n",
           "stat-root", seconds * 1000000.0 / (double)SERVER_LOOPS,
           SERVER_LOOPS, seconds);
    fflush(stdout);
    start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
        (void)stat("/dev", &short_stat);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/call  (%u stats of /dev in %.3f s)\n",
           "stat-dev", seconds * 1000000.0 / (double)SERVER_LOOPS, SERVER_LOOPS,
           seconds);
    fflush(stdout);
    return 0;
}

/* What a request costs when the bytes are a disk's rather than the server's. */
#define DISK_NODE "/dev/vda"
#define DISK_SECTOR 512U
#define DISK_ROUNDS 400U
#define DISK_SHIFT 64U

static int bench_disk(void) {
    static uint8_t buffer[8192];
    int descriptor = open(DISK_NODE, O_RDWR);
    struct stat info;
    if (descriptor < 0 || fstat(descriptor, &info) != 0 ||
        info.st_size < 8 * 8192) {
        /* A machine booted without the disk is not a failed benchmark: the
         * lines about a device's bytes are one part of what this measures, and
         * the rest of it goes on. */
        if (descriptor >= 0)
            (void)close(descriptor);
        printf("bench: %-12s skipped (%s is not there)\n", "disk-read-4k",
               DISK_NODE);
        fflush(stdout);
        return 0;
    }
    /* How far the walk goes, in whole 8 KiB steps: the sectors a read touches
     * never run past the end of the device, which would be a shorter answer
     * rather than a slower one. */
    uint64_t steps = (uint64_t)info.st_size / 8192;
    uint64_t position = 0;
    double start = now_seconds();
    for (unsigned int index = 0; index < DISK_ROUNDS; ++index) {
        ssize_t got = pread(descriptor, buffer, 4096, (off_t)position);
        if (got != 4096) {
            printf("bench: a 4 KiB read of %s failed at %u (got %lld, %s)\n",
                   DISK_NODE, index, (long long)got, strerror(errno));
            fflush(stdout);
            (void)close(descriptor);
            return -1;
        }
        position = (position + 8192) % (steps * 8192);
    }
    double seconds = now_seconds() - start;
    printf(
        "bench: %-12s %10.3f us/request  (%u reads of 4096 bytes in %.3f s)\n",
        "disk-read-4k", seconds * 1000000.0 / (double)DISK_ROUNDS, DISK_ROUNDS,
        seconds);
    fflush(stdout);

    /* The smallest transfer the driver can be asked for, which is where the
     * part of the cost that is not the bytes shows. */
    position = 0;
    start = now_seconds();
    for (unsigned int index = 0; index < DISK_ROUNDS; ++index) {
        if (pread(descriptor, buffer, DISK_SECTOR, (off_t)position) !=
            (ssize_t)DISK_SECTOR) {
            printf("bench: a sector read of %s failed at %u\n", DISK_NODE,
                   index);
            fflush(stdout);
            (void)close(descriptor);
            return -1;
        }
        position = (position + 8192) % (steps * 8192);
    }
    seconds = now_seconds() - start;
    printf(
        "bench: %-12s %10.3f us/request  (%u reads of 512 bytes in %.3f s)\n",
        "disk-read-1s", seconds * 1000000.0 / (double)DISK_ROUNDS, DISK_ROUNDS,
        seconds);
    fflush(stdout);

    /* The same read, asked for 64 bytes into the sector: the bytes before it
     * are part of the transfer and belong to nobody, so the whole span has to
     * land somewhere the server can drop them from. */
    position = DISK_SHIFT;
    start = now_seconds();
    for (unsigned int index = 0; index < DISK_ROUNDS; ++index) {
        if (pread(descriptor, buffer, 4096, (off_t)position) != 4096) {
            printf("bench: an unaligned read of %s failed at %u\n", DISK_NODE,
                   index);
            fflush(stdout);
            (void)close(descriptor);
            return -1;
        }
        position = (position + 8192) % (steps * 8192) + DISK_SHIFT;
    }
    seconds = now_seconds() - start;
    printf(
        "bench: %-12s %10.3f us/request  (%u reads at +64 bytes in %.3f s)\n",
        "disk-read-off", seconds * 1000000.0 / (double)DISK_ROUNDS, DISK_ROUNDS,
        seconds);
    fflush(stdout);

    (void)close(descriptor);

    /* And the other direction, which is where the write path would be measured
     * -- except that it cannot be: a write to a raw block device fails on the
     * first byte, in the version of the server this line was written against
     * and in the one it was measured with, so a rate for it would be a rate for
     * a call that never happened. */
    static uint8_t payload[4096];
    memset(payload, 0x5a, sizeof(payload));
    int writing = open(DISK_NODE, O_RDWR);
    ssize_t wrote = writing < 0 ? -1 : write(writing, payload, sizeof(payload));
    if (writing >= 0)
        (void)close(writing);
    if (wrote != (ssize_t)sizeof(payload)) {
        printf("bench: %-12s not available (a write to %s was refused)\n",
               "disk-write-4k", DISK_NODE);
        fflush(stdout);
        return 0;
    }
    printf("bench: %-12s the first sector was written\n", "disk-write-4k");
    fflush(stdout);
    return 0;
}

/* The pair above is measured with a zero hint, so every call searches. */
static int bench_map_parts(void) {
    const uint32_t flags = AETHER_PROT_READ | AETHER_PROT_WRITE;
    int64_t page = aether_memory_create(4096, flags);
    if (page < 0) {
        printf("bench: memory_create failed\n");
        fflush(stdout);
        return -1;
    }
    size_t span = 4096 * SERVER_LOOPS;
    int64_t reserve = aether_memory_create(span, flags);
    if (reserve < 0) {
        printf("bench: memory_create failed\n");
        fflush(stdout);
        return -1;
    }
    int64_t borrowed =
        aether_map_any(0, (aether_handle_t)reserve, 0, span, flags);
    if (borrowed < 0) {
        printf("bench: reserving a run failed (ret %lld)\n",
               (long long)borrowed);
        fflush(stdout);
        return -1;
    }
    uint64_t base = (uint64_t)borrowed;
    (void)aether_unmap(0, base, span);
    (void)aether_destroy_handle((aether_handle_t)reserve);

    /* How the search packs. */
    int64_t first = aether_map_any(0, (aether_handle_t)page, 0, 4096, flags);
    int64_t second = aether_map_any(0, (aether_handle_t)page, 0, 4096, flags);
    printf("bench: two windows at %#llx and %#llx (gap %lld)\n",
           (unsigned long long)first, (unsigned long long)second,
           (long long)(second - first));
    fflush(stdout);
    if (first < 0 || second < 0)
        return -1;
    (void)aether_unmap(0, (uint64_t)first, 4096);
    (void)aether_unmap(0, (uint64_t)second, 4096);

    double start = now_seconds();
    for (unsigned int index = 0; index < SERVER_LOOPS; ++index) {
        if (aether_map_fixed(0, base, (aether_handle_t)page, 0, 4096, flags) !=
            AETHER_OK) {
            printf("bench: map_fixed failed at %u\n", index);
            fflush(stdout);
            return -1;
        }
        (void)aether_unmap(0, base, 4096);
    }
    double seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/pair  (%u map and unmap in %.3f s)\n",
           "map-fixed", seconds * 1000000.0 / (double)SERVER_LOOPS,
           SERVER_LOOPS, seconds);
    fflush(stdout);

    unsigned int mapped = 0;
    start = now_seconds();
    for (; mapped < SERVER_LOOPS; ++mapped) {
        if (aether_map_fixed(0, base + mapped * 4096, (aether_handle_t)page, 0,
                             4096, flags) != AETHER_OK)
            break;
    }
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/map   (%u maps in %.3f s)\n", "map-only",
           mapped ? seconds * 1000000.0 / (double)mapped : 0.0, mapped,
           seconds);
    fflush(stdout);

    start = now_seconds();
    for (unsigned int index = 0; index < mapped; ++index)
        (void)aether_unmap(0, base + index * 4096, 4096);
    seconds = now_seconds() - start;
    printf("bench: %-12s %10.3f us/unmap  (%u unmaps in %.3f s)\n",
           "unmap-only", mapped ? seconds * 1000000.0 / (double)mapped : 0.0,
           mapped, seconds);
    fflush(stdout);
    (void)aether_destroy_handle((aether_handle_t)page);
    return 0;
}

/* Whether the server is one serial resource. */
static int bench_server_parallel(void) {
    static const unsigned int clients[3] = {1, 2, 4};
    for (unsigned int which = 0; which < 3; ++which) {
        unsigned int count = clients[which];
        unsigned int total = SERVER_LOOPS * count;
        int gate[2];
        if (pipe(gate) != 0) {
            printf("bench: pipe failed\n");
            fflush(stdout);
            return -1;
        }
        pid_t kids[4];
        unsigned int forked = 0;
        for (; forked < count; ++forked) {
            pid_t child = fork();
            if (child == 0) {
                char token;
                (void)read(gate[0], &token, 1);
                struct rlimit limit;
                for (unsigned int turn = 0; turn < SERVER_LOOPS; ++turn)
                    (void)getrlimit(RLIMIT_NOFILE, &limit);
                _exit(0);
            }
            if (child < 0) {
                printf("bench: fork failed\n");
                fflush(stdout);
                return -1;
            }
            kids[forked] = child;
        }
        char token = 1;
        double start = now_seconds();
        for (unsigned int index = 0; index < count; ++index)
            (void)write(gate[1], &token, 1);
        for (unsigned int index = 0; index < count; ++index)
            (void)waitpid(kids[index], NULL, 0);
        double seconds = now_seconds() - start;
        printf("bench: %-12s %10.3f us/request  (%u requests from %u programs "
               "in %.3f s)\n",
               count == 1   ? "server-1x"
               : count == 2 ? "server-2x"
                            : "server-4x",
               seconds * 1000000.0 / (double)total, total, count, seconds);
        fflush(stdout);
        (void)close(gate[0]);
        (void)close(gate[1]);
    }
    return 0;
}

/* Whether the server's cost per request depends on how many programs exist. */
static int bench_server_crowd(void) {
    static const unsigned int crowds[3] = {0, 8, 32};
    int gate[2];
    if (pipe(gate) != 0) {
        printf("bench: pipe failed\n");
        fflush(stdout);
        return -1;
    }
    pid_t kids[32];
    unsigned int forked = 0;
    for (unsigned int which = 0; which < 3; ++which) {
        while (forked < crowds[which]) {
            pid_t child = fork();
            if (child == 0) {
                char token;
                (void)read(gate[0], &token, 1);
                _exit(0);
            }
            if (child < 0) {
                printf("bench: fork failed\n");
                fflush(stdout);
                return -1;
            }
            kids[forked++] = child;
        }
        struct rlimit limit;
        double start = now_seconds();
        for (unsigned int index = 0; index < SERVER_LOOPS; ++index)
            (void)getrlimit(RLIMIT_NOFILE, &limit);
        double seconds = now_seconds() - start;
        printf("bench: %-12s %10.3f us/request  (%u requests with %u programs "
               "parked in %.3f s)\n",
               crowds[which] == 0   ? "crowd-0"
               : crowds[which] == 8 ? "crowd-8"
                                    : "crowd-32",
               seconds * 1000000.0 / (double)SERVER_LOOPS, SERVER_LOOPS,
               crowds[which], seconds);
        fflush(stdout);
    }
    char token = 1;
    for (unsigned int index = 0; index < forked; ++index) {
        ssize_t written = write(gate[1], &token, 1);
        if (written != 1)
            printf("bench: gate write %u of %u answered %d (%s)\n", index,
                   forked, (int)written, strerror(errno));
    }
    /* Bounded: a child that never reads its byte is a child `waitpid` would
     * wait for for ever, and a run that reports it and carries on says more
     * than one that stops at the line it was printed on. */
    for (unsigned int index = 0; index < forked; ++index) {
        for (unsigned int attempt = 0; attempt < 2000; ++attempt) {
            if (waitpid(kids[index], NULL, WNOHANG) == kids[index])
                break;
            if (attempt + 1 == 2000)
                printf("bench: child %u (pid %d of %d) never exited\n", index,
                       (int)kids[index], forked);
            struct timespec pause = {.tv_sec = 0, .tv_nsec = 1000000};
            nanosleep(&pause, NULL);
        }
    }
    (void)close(gate[0]);
    (void)close(gate[1]);
    return 0;
}

/* What a parent pays to learn a child has gone: a child that exits at once and
 * the `waitpid` waiting for it, which is what a shell command is behind. */
static int bench_reap(void) {
    double total = 0.0;
    double worst = 0.0;
    unsigned int counted = 0;
    for (unsigned int index = 0; index < REAP_LOOPS; ++index) {
        pid_t child = fork();
        if (child == 0)
            _exit(0);
        if (child < 0) {
            printf("bench: fork failed for the reap measurement (%s)\n",
                   strerror(errno));
            fflush(stdout);
            return -1;
        }
        double start = now_seconds();
        int status = 0;
        if (waitpid(child, &status, 0) != child || status != 0) {
            printf("bench: the child of the reap measurement answered %d "
                   "status %d (%s)\n",
                   (int)child, status, strerror(errno));
            fflush(stdout);
            return -1;
        }
        double seconds = now_seconds() - start;
        total += seconds;
        if (seconds > worst)
            worst = seconds;
        ++counted;
    }
    printf("bench: %-12s %10.1f us/call  (mean of %u expired children; worst "
           "%.1f us)\n",
           "reap", total * 1000000.0 / (double)counted, counted,
           worst * 1000000.0);
    fflush(stdout);
    return 0;
}

int main(void) {
    struct aether_kernel_info memory;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &memory, sizeof(memory)) !=
        (int64_t)sizeof(memory))
        return 1;
    printf("bench: memory total=%llu KiB free=%llu KiB\n",
           (unsigned long long)memory.total_pages * memory.page_size / 1024,
           (unsigned long long)memory.available_pages * memory.page_size /
               1024);
    printf("bench: block size %u bytes\n", (unsigned int)BLOCK_SIZE);
    fflush(stdout);
    if (bench_baseline() != 0)
        return 1;
    if (bench_raw() != 0)
        return 1;
    if (bench_call() != 0)
        return 1;
    if (check_inline_ipc() != 0)
        return 1;
    if (check_fast_ipc() != 0)
        return 1;
    if (check_mixed_waits() != 0)
        return 1;
    if (check_queue_waits() != 0)
        return 1;
    if (bench_latency() != 0)
        return 1;
    if (bench_server() != 0)
        return 1;
    if (bench_server_parallel() != 0)
        return 1;
    if (bench_server_crowd() != 0)
        return 1;
    if (bench_reap() != 0)
        return 1;
    if (bench_devices() != 0)
        return 1;
    if (bench_disk() != 0)
        return 1;
    if (bench_mapping() != 0)
        return 1;
    if (bench_map_parts() != 0)
        return 1;
    if (bench_pipe() != 0)
        return 1;
    if (bench_socketpair() != 0)
        return 1;
    if (bench_named() != 0)
        return 1;
    printf("bench: done\n");
    fflush(stdout);
    return 0;
}
