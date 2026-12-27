#include <linux/device.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct lcompat_resource {
    struct lcompat_resource *next;
    void (*release)(void *);
    void *data;
};

int devm_add_action_or_reset(struct device *dev, void (*action)(void *),
                             void *data) {
    struct lcompat_resource *entry = umalloc(sizeof(*entry));
    if (!entry) {
        action(data);
        return -ENOMEM;
    }
    *entry = (struct lcompat_resource){dev->resources, action, data};
    dev->resources = entry;
    return 0;
}

void *devm_kzalloc(struct device *dev, size_t size, unsigned int flags) {
    (void)flags;
    void *data = ucalloc(1, size);
    if (data && devm_add_action_or_reset(dev, ufree, data))
        return NULL;
    return data;
}

void lcompat_device_release(struct device *dev) {
    while (dev->resources) {
        struct lcompat_resource *entry = dev->resources;
        dev->resources = entry->next;
        entry->release(entry->data);
        ufree(entry);
    }
    dev->driver_data = NULL;
}

void lcompat_log(const struct device *dev, enum aether_log_level level,
                 const char *format, ...) {
    va_list args;
    va_start(args, format);
    int length = uvsnprintf(NULL, 0, format, args);
    va_end(args);
    if (length < 0)
        return;
    size_t prefix = strlen(dev->name);
    if (prefix > SIZE_MAX - (size_t)length - 3)
        return;
    char *message = umalloc(prefix + 3 + (size_t)length);
    if (!message)
        return;
    memcpy(message, dev->name, prefix);
    memcpy(message + prefix, ": ", 2);
    va_start(args, format);
    uvsnprintf(message + prefix + 2, (size_t)length + 1, format, args);
    va_end(args);
    (void)aether_log_print(level, message, prefix + 2 + (size_t)length);
    ufree(message);
}
