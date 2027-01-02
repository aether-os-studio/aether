#ifndef BUS_H
#define BUS_H
#include <aether/config.h>
#include <aether/ambus.h>
#include <aether/ddi.h>
#include <aether/device-server.h>

/* Firmware/platform resources, PCI functions and their individual BARs.
 * A function's resources share the same slot and bridge ancestry. */
struct node {
    struct node *next, *parent;
    struct aether_device_info info;
    uint32_t secondary;
    char slot[sizeof("ffff:ff:ff.f")];
    char alias[sizeof("pci:v00000000d00000000sv00000000sd00000000bc00sc00i00")];
    char type[sizeof("virtio:4294967295")];
};

struct grant {
    struct grant *next;
    struct node *node;
    bool ancestor;
};

struct instance {
    struct instance *next;
    aether_handle_t child;
    uint64_t program, parent;
    struct binding *binding;
    struct grant *grants;
    const char *argument;
    bool eligible, tried, loaded;
    char name[AMBUS_NAME_SIZE];
};

struct dependency {
    struct dependency *next;
    struct binding *provider;
};

struct pattern {
    struct pattern *next;
    char text[];
};

/* Bindings are ordered by their dependencies. A shared driver keeps
 * primary, a per-parent driver gets one independent instance per match. */
struct binding {
    struct binding *next, *previous;
    struct uline line;
    struct pattern *filters;
    struct dependency *needs;
    size_t path;
    bool admin, archive, wanted, ordered, pending, per_parent;
    uint64_t revision;
    struct instance primary, *parents;
};

struct platform {
    const struct aether_bootstrap *boot;
    struct aether_archive archive;
    struct device_server ddi;
    struct device_server control;
    struct node *nodes;
    struct binding *bindings, *last;
    bool dtb;
};

extern struct platform platform;
extern const struct device_ops ddi_ops;
extern const struct device_ops bus_control_ops;

int enumerate_platform(void);
int load_bindings(const char *path);
int activate(const char *name);
int grant_hardware(struct instance *instance, struct node *node);
struct instance *bus_owner(uint64_t program);
struct instance *loaded_owner(uint64_t program);
void reap_loaded(void);
void forget_driver(uint64_t program);
int authorize_load(struct device_peer *peer, uint64_t device, uint64_t size);
void reap_attempts(uint64_t now);
bool provides(struct binding *b, const char *name);
bool accepts(struct binding *b, const char *name);
bool matches_alias(struct binding *b, const char *alias);
struct binding *exact_provider(const char *name);
int report_alias(uint64_t program, const char *name, const char *alias);
void published(const char *name, uint64_t program, bool present);
void reap(void);
void ddi_notify(void);
void bus_log(const char *message, const char *name, int64_t code);
#endif
