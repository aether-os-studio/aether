#include <aether/boot.h>
#include <aether/input-server.h>
#include <aether/syscall.h>

int aether_main(const struct aether_bootstrap *boot) {
    const struct aether_input_device description = {
        .name = "inputgone's device", .bustype = 0x19, .keybits = {1}};
    int status = input_add(&description);
    if (status)
        return status;
    status = input_start(boot->endpoint, "input/0");
    while (!status && !input_server.peers) {
        status = device_server_poll(&input_server);
        if (!status && !input_server.peers)
            status = device_server_wait(&input_server, AETHER_WAIT_FOREVER);
    }
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(2000000000);
    while (!status &&
           (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline) {
        status = device_server_poll(&input_server);
        if (!status)
            status = device_server_wait(&input_server, deadline);
    }
    device_server_close(&input_server);
    input_remove(0);
    return status;
}
