#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <lcompat/host-thread.h>
#include <lcompat/native.h>
#include <lcompat/net.h>
#include <lkl_host.h>

static int wait_for_removal(aether_handle_t bus) {
    int64_t queue = aether_queue_create(8);
    if (queue < 0)
        return (int)queue;
    int64_t address = aether_queue_map((aether_handle_t)queue, 0, 0);
    if (address < 0)
        return (int)address;
    const struct aether_queue_header *mapping =
        (const void *)(uintptr_t)address;
    int64_t channel = aether_channel_create((aether_handle_t)queue);
    if (channel < 0)
        return (int)channel;
    int result =
        ambus_register(bus, (aether_handle_t)channel, "test/wifi-remove", 0);
    if (result)
        return result;
    for (;;) {
        struct aether_queue_wait wait = {(aether_handle_t)queue,
                                         AETHER_QUEUE_WAIT_NEXT};
        result = aether_wait_queues(&wait, 1, AETHER_WAIT_FOREVER);
        if (result == AETHER_INTERRUPTED)
            continue;
        if (result)
            return result;
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result =
            aether_queue_receive(wait.queue, mapping, &completion, &capability);
        if (capability)
            (void)aether_destroy_handle(capability);
        if (result == AETHER_BUSY)
            continue;
        if (result)
            return result;
        if (completion.control_length == 0)
            return 0;
    }
}

int aether_main(const struct aether_bootstrap *boot) {
    aether_lkl_thread_init(boot);
    const char *const *argv = (const void *)(uintptr_t)boot->argv;
    const char *argument = boot->argument_count == 2 ? argv[1] : "";
    bool pair = strlen(argument) == sizeof("--pair") - 1 &&
                !memcmp(argument, "--pair", sizeof("--pair"));
    bool removable = strlen(argument) == sizeof("--removable") - 1 &&
                     !memcmp(argument, "--removable", sizeof("--removable"));
    if (lkl_init(&lkl_host_ops) ||
        lkl_start_kernel("quiet mac80211_hwsim.radios=%u", pair ? 2U : 1U))
        return 1;
    struct lcompat_net *net = NULL;
    (void)lkl_sys_mkdir("/sys", 0755);
    int result = (int)lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (!result)
        result = lcompat_net_start(boot->management, true, &net);
    if (result)
        return result;
    if (removable)
        return wait_for_removal(boot->endpoint);
    for (;;)
        lcompat_delay(UINT64_C(60000000000));
}
