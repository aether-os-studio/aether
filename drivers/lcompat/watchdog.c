#include <lcompat/driver.h>
#include <linux/watchdog.h>
#include <aether/format.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/umalloc.h>
#include <cdev-server.h>

struct watchdog_node {
    struct watchdog_node *next;
    struct watchdog_device *wdd;
    struct cdev_file *file;
    uint32_t minor;
    bool magic_close, pinged;
};
static struct watchdog_node *nodes;
static struct ulock lock = ULOCK_INITIALIZER;

static bool valid_timeout(const struct watchdog_device *wdd,
                          unsigned int value) {
    return value && value >= wdd->min_timeout &&
           (!wdd->max_timeout || value <= wdd->max_timeout);
}

int watchdog_init_timeout(struct watchdog_device *wdd, unsigned int timeout,
                          struct device *parent) {
    (void)parent;
    if (!timeout)
        return 0;
    if (!valid_timeout(wdd, timeout))
        return -EINVAL;
    wdd->timeout = timeout;
    return 0;
}

static int start(struct watchdog_device *wdd) {
    if (test_bit(WDOG_ACTIVE, &wdd->status))
        return 0;
    int result = wdd->ops->start(wdd);
    if (!result)
        wdd->status |= BIT(WDOG_ACTIVE);
    return result;
}

static int stop(struct watchdog_device *wdd) {
    if (!test_bit(WDOG_ACTIVE, &wdd->status))
        return 0;
    if (test_bit(WDOG_NO_WAY_OUT, &wdd->status))
        return -EBUSY;
    int result = wdd->ops->stop(wdd);
    if (!result)
        wdd->status &= ~BIT(WDOG_ACTIVE);
    return result > 0 ? -EIO : result;
}

static int ping(struct watchdog_node *node) {
    struct watchdog_device *wdd = node->wdd;
    if (!test_bit(WDOG_ACTIVE, &wdd->status))
        return 0;
    int result = wdd->ops->ping ? wdd->ops->ping(wdd) : wdd->ops->start(wdd);
    if (!result)
        node->pinged = true;
    return result;
}

int watchdog_register_device(struct watchdog_device *wdd) {
    if (!wdd || !wdd->info || !wdd->ops || !wdd->ops->start || !wdd->ops->stop)
        return -EINVAL;
    struct watchdog_node *node = ucalloc(1, sizeof(*node));
    if (!node)
        return -ENOMEM;
    ulock_lock(&lock);
    struct watchdog_node **slot = &nodes;
    int result = 0;
    for (struct watchdog_node *n = nodes; n; n = n->next) {
        if (n->wdd == wdd) {
            result = -EBUSY;
            break;
        }
        if (n->minor == node->minor) {
            if (node->minor == UINT32_MAX) {
                result = -ENOSPC;
                break;
            }
            ++node->minor;
            slot = &n->next;
        }
    }
    if (!result) {
        node->next = *slot;
        node->wdd = wdd;
        *slot = node;
    }
    ulock_unlock(&lock);
    if (result)
        ufree(node);
    return result;
}

void watchdog_unregister_device(struct watchdog_device *wdd) {
    ulock_lock(&lock);
    struct watchdog_node **slot = &nodes;
    while (*slot && (*slot)->wdd != wdd)
        slot = &(*slot)->next;
    if (*slot) {
        struct watchdog_node *node = *slot;
        *slot = node->next;
        if (test_bit(WDOG_STOP_ON_UNREGISTER, &wdd->status))
            (void)stop(wdd);
        /* An existing file outlives removal but cannot reach the driver. */
        node->wdd = NULL;
        if (node->file)
            cdev_file_ready(node->file, AETHER_CDEV_HANGUP,
                            AETHER_CDEV_WRITABLE);
        else
            ufree(node);
    }
    ulock_unlock(&lock);
}

static int list_nodes(void *context, struct aether_cdev_node **out,
                      size_t *count) {
    const struct lcompat_watchdog_service *service = context;
    ulock_lock(&lock);
    size_t n = 0;
    for (struct watchdog_node *node = nodes; node; node = node->next)
        ++n;
    struct aether_cdev_node *list = n ? ucalloc(n, sizeof(*list)) : NULL;
    if (n && !list) {
        ulock_unlock(&lock);
        return AETHER_NO_MEMORY;
    }
    size_t i = 0;
    for (struct watchdog_node *node = nodes; node; node = node->next) {
        struct aether_cdev_node *entry = &list[i++];
        int length = usnprintf(entry->name, sizeof(entry->name), "%s%u",
                               service->node_prefix, node->minor);
        if (length < 0 || (size_t)length >= sizeof(entry->name)) {
            ulock_unlock(&lock);
            ufree(list);
            return AETHER_LIMIT;
        }
        entry->minor = node->minor;
        entry->major = service->major;
        entry->mode = 0600;
    }
    ulock_unlock(&lock);
    *out = list;
    *count = n;
    return AETHER_OK;
}

static int open_node(void *context, struct cdev_file *file, uint32_t minor,
                     uint32_t flags, void **private) {
    (void)context;
    (void)flags;
    ulock_lock(&lock);
    struct watchdog_node *node = nodes;
    while (node && node->minor != minor)
        node = node->next;
    int result = AETHER_NOT_FOUND;
    if (node) {
        result = AETHER_BUSY;
        if (!node->file) {
            result = start(node->wdd) ? AETHER_FAULT : AETHER_OK;
            if (result == AETHER_OK) {
                *private = node;
                node->file = file;
                node->magic_close = false;
                cdev_file_ready(file, AETHER_CDEV_WRITABLE, 0);
            }
        }
    }
    ulock_unlock(&lock);
    return result;
}

static int64_t write_node(void *private, struct cdev_file *file,
                          const void *buffer, size_t size) {
    (void)file;
    struct watchdog_node *node = private;
    ulock_lock(&lock);
    int result = -ENODEV;
    if (node->wdd) {
        result = 0;
        if (size) {
            node->magic_close = false;
            for (size_t i = 0; i < size; ++i)
                if (((const char *)buffer)[i] == 'V') {
                    node->magic_close = true;
                    break;
                }
            result = ping(node);
        }
    }
    ulock_unlock(&lock);
    return result ? result : (int64_t)size;
}

static int control(struct watchdog_node *node, uint64_t request, void *arg) {
    struct watchdog_device *wdd = node->wdd;
    if (!wdd)
        return -ENODEV;
    unsigned int *value = arg;
    switch (request) {
    case WDIOC_GETSUPPORT:
        memcpy(arg, wdd->info, sizeof(*wdd->info));
        return 0;
    case WDIOC_GETBOOTSTATUS:
        *value = wdd->bootstatus;
        return 0;
    case WDIOC_GETSTATUS:
        *value = wdd->bootstatus | (node->magic_close ? WDIOF_MAGICCLOSE : 0U) |
                 (node->pinged ? WDIOF_KEEPALIVEPING : 0U);
        node->pinged = false;
        return 0;
    case WDIOC_SETOPTIONS: {
        unsigned int options = *value;
        int result = 0;
        if (options & WDIOS_DISABLECARD)
            result = stop(wdd);
        if (!result && (options & WDIOS_ENABLECARD))
            result = start(wdd);
        return result;
    }
    case WDIOC_KEEPALIVE:
        return wdd->info->options & WDIOF_KEEPALIVEPING ? ping(node)
                                                        : -EOPNOTSUPP;
    case WDIOC_SETTIMEOUT: {
        if (!wdd->ops->set_timeout || !(wdd->info->options & WDIOF_SETTIMEOUT))
            return -EOPNOTSUPP;
        unsigned int timeout = *value;
        if (!valid_timeout(wdd, timeout))
            return -EINVAL;
        int result = wdd->ops->set_timeout(wdd, timeout);
        if (!result)
            result = ping(node);
        if (result)
            return result;
        /* The caller gets the effective hardware timeout. */
    }
        /* fall through */
    case WDIOC_GETTIMEOUT:
        *value = wdd->timeout;
        return 0;
    default:
        return -ENOTTY;
    }
}

static int64_t ioctl_node(void *private, struct cdev_file *file,
                          uint64_t request, void *arg, size_t size) {
    if (size != _IOC_SIZE(request))
        return -EINVAL;
    /* SETOPTIONS is encoded as read-only in Linux UAPI, but takes input. */
    if (request == WDIOC_SETOPTIONS &&
        cdev_copy_in(arg, cdev_ioctl_pointer(file), sizeof(int)) != AETHER_OK)
        return -EFAULT;
    ulock_lock(&lock);
    int result = control(private, request, arg);
    ulock_unlock(&lock);
    return result;
}

static void close_node(void *private, struct cdev_file *file) {
    (void)file;
    struct watchdog_node *node = private;
    ulock_lock(&lock);
    if (node->wdd) {
        if ((!node->magic_close &&
             (node->wdd->info->options & WDIOF_MAGICCLOSE)) ||
            stop(node->wdd))
            (void)ping(node);
        node->file = NULL;
    } else {
        ufree(node);
    }
    ulock_unlock(&lock);
}

int lcompat_watchdog_publish(aether_handle_t bus,
                             struct lcompat_watchdog_service *service) {
    static const struct cdev_ops ops = {.nodes = list_nodes,
                                        .open = open_node,
                                        .write = write_node,
                                        .ioctl = ioctl_node,
                                        .close = close_node};
    struct cdev_server *server;
    if (!service || !service->node_prefix || !*service->node_prefix)
        return AETHER_INVALID;
    return nodes
               ? cdev_server_start(&server, bus, service->major, &ops, service)
               : AETHER_NOT_FOUND;
}
