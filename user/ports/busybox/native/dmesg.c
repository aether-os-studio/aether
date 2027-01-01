#include "command.h"
#include <aether/kmsg.h>

int command(int argc, const char *const *argv) {
    bool raw = argc == 2 && uequal(argv[1], "-r");
    if (argc != 1 && !raw)
        return error("usage: dmesg [-r]", AETHER_INVALID);
    uint64_t sequence = 0;
    struct aether_kmsg *message = umalloc(sizeof(*message));
    if (!message)
        return AETHER_NO_MEMORY;
    struct bytes snapshot = {0};
    int status;
    while (!(status = aether_kmsg_next(&sequence, message))) {
        const char *text = raw ? message->record : message->text;
        size_t length = message->length;
        if (raw)
            length += (size_t)(message->text - message->record) +
                      message->continuation;
        status = append(&snapshot, text, length);
        if (status)
            break;
    }
    ufree(message);
    if (status == AETHER_BUSY)
        status = aether_output_write(&output, snapshot.data, snapshot.size);
    ufree(snapshot.data);
    return status;
}
