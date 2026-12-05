#pragma once
#include <linux/device.h>
#include <uapi/linux/watchdog.h>

#define WATCHDOG_NOWAYOUT 0
enum {
    WDOG_ACTIVE,
    WDOG_NO_WAY_OUT,
    WDOG_STOP_ON_REBOOT,
    WDOG_STOP_ON_UNREGISTER
};

struct watchdog_device;
struct watchdog_ops {
    void *owner;
    int (*start)(struct watchdog_device *);
    int (*stop)(struct watchdog_device *);
    int (*ping)(struct watchdog_device *);
    int (*set_timeout)(struct watchdog_device *, unsigned int);
};
struct watchdog_device {
    const struct watchdog_info *info;
    const struct watchdog_ops *ops;
    unsigned int timeout, min_timeout, max_timeout, bootstatus;
    unsigned long status;
};

static inline void watchdog_set_nowayout(struct watchdog_device *wdd, bool on) {
    if (on)
        wdd->status |= BIT(WDOG_NO_WAY_OUT);
}
static inline void watchdog_stop_on_reboot(struct watchdog_device *wdd) {
    wdd->status |= BIT(WDOG_STOP_ON_REBOOT);
}
static inline void watchdog_stop_on_unregister(struct watchdog_device *wdd) {
    wdd->status |= BIT(WDOG_STOP_ON_UNREGISTER);
}
int watchdog_init_timeout(struct watchdog_device *wdd, unsigned int timeout,
                          struct device *parent);
int watchdog_register_device(struct watchdog_device *wdd);
void watchdog_unregister_device(struct watchdog_device *wdd);
