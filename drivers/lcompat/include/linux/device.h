#pragma once
#include <linux/kernel.h>
#include <aether/syscall.h>

struct lcompat_resource;
struct device {
    const char *name;
    void *driver_data;
    struct lcompat_resource *resources;
};

static inline void *dev_get_drvdata(const struct device *dev) {
    return dev->driver_data;
}
static inline void dev_set_drvdata(struct device *dev, void *data) {
    dev->driver_data = data;
}

#define GFP_KERNEL 0
void *devm_kzalloc(struct device *dev, size_t size, unsigned int flags);
int devm_add_action_or_reset(struct device *dev, void (*action)(void *),
                             void *data);
void lcompat_device_release(struct device *dev);
void lcompat_log(const struct device *dev, enum aether_log_level level,
                 const char *format, ...) __attribute__((format(printf, 3, 4)));
#define dev_err(dev, ...) lcompat_log(dev, AETHER_LOG_ERROR, __VA_ARGS__)
#define dev_warn(dev, ...) lcompat_log(dev, AETHER_LOG_WARN, __VA_ARGS__)
#define dev_info(dev, ...) lcompat_log(dev, AETHER_LOG_INFO, __VA_ARGS__)
