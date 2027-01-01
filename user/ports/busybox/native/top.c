#include "command.h"

struct sample {
    struct sample *next;
    struct aether_program_sample row;
    uint64_t delta;
};

static void release(struct sample *list) {
    while (list) {
        struct sample *next = list->next;
        ufree(list);
        list = next;
    }
}

static int sample(struct sample **list, const struct sample *previous) {
    uint64_t cursor = 0;
    struct aether_program_sample row;
    int status;
    struct sample **end = list;
    while (!(status = aether_program_next(cursor, &row))) {
        cursor = row.info.identifier;
        while (previous && previous->row.info.identifier < cursor)
            previous = previous->next;
        struct sample *item = umalloc(sizeof(*item));
        if (!item)
            return AETHER_NO_MEMORY;
        *item = (struct sample){.row = row};
        if (previous && previous->row.info.identifier == cursor &&
            row.runtime_ns >= previous->row.runtime_ns)
            item->delta = row.runtime_ns - previous->row.runtime_ns;
        *end = item;
        end = &item->next;
    }
    return status == AETHER_NOT_FOUND ? AETHER_OK : status;
}

int command(int argc, const char *const *argv) {
    uint64_t iterations = 0, delay = 1;
    bool batch = false;
    for (int i = 1; i < argc; ++i) {
        const char *option = argv[i];
        if (uequal(option, "-b"))
            batch = true;
        else if (uequal(option, "-n") && i + 1 < argc &&
                 number(argv[++i], &iterations) && iterations)
            continue;
        else if (uequal(option, "-d") && i + 1 < argc &&
                 number(argv[++i], &delay) && delay &&
                 delay <= INT64_MAX / 1000000000)
            continue;
        else
            return error("usage: top [-b] [-n COUNT] [-d SECONDS]",
                         AETHER_INVALID);
    }

    struct sample *previous = NULL;
    uint64_t last = 0;
    int status = AETHER_OK;
    for (uint64_t iteration = 0;
         !status && (!iterations || iteration < iterations); ++iteration) {
        struct sample *current = NULL;
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        status = sample(&current, previous);
        struct aether_kernel_info info;
        if (!status && aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info,
                                              sizeof(info)) == sizeof(info))
            status = print("%sMemory: %llu/%llu pages free\n",
                           batch ? "" : "\033[H\033[J",
                           (unsigned long long)info.available_pages,
                           (unsigned long long)info.total_pages);
        if (!status)
            status = print("PID\tTHREADS\tSTATE\tCPU(%%)\n");
        uint64_t resolution = (now - last) / 1000;
        for (struct sample *item = current; item && !status;
             item = item->next) {
            uint64_t tenths = resolution ? item->delta / resolution : 0;
            status =
                print("%llu\t%llu\t%u\t%llu.%llu\n",
                      (unsigned long long)item->row.info.identifier,
                      (unsigned long long)item->row.info.members,
                      item->row.info.state, (unsigned long long)(tenths / 10),
                      (unsigned long long)(tenths % 10));
        }
        release(previous);
        previous = current;
        last = now;
        if (!status && (!iterations || iteration + 1 < iterations)) {
            uint64_t deadline = now + delay * UINT64_C(1000000000);
            status = aether_wait_programs(NULL, 0, NULL, 0, deadline);
            if (status == AETHER_TIMED_OUT)
                status = AETHER_OK;
        }
    }
    release(previous);
    return status;
}
