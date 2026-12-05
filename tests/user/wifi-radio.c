#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <lcompat/net.h>
#include <lkl_host.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;
static void stop(int signo) {
    (void)signo;
    stopping = 1;
}

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "--unprivileged")) {
        if (setuid(65534) != 0)
            return 1;
        execvp(argv[2], &argv[2]);
        return 1;
    }
    if (signal(SIGTERM, stop) == SIG_ERR || lkl_init(&lkl_host_ops) ||
        lkl_start_kernel("quiet mac80211_hwsim.radios=%u",
                         argc == 2 && !strcmp(argv[1], "--pair") ? 2U : 1U))
        return 1;
    struct lcompat_net *net = NULL;
    (void)lkl_sys_mkdir("/sys", 0755);
    int r = (int)lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (!r)
        r = lcompat_net_start(true, &net);
    while (!r && !stopping)
        usleep(10000);
    lcompat_net_stop(net);
    lkl_sys_halt();
    lkl_cleanup();
    return r != 0;
}
