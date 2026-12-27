#ifndef RAMFS_TREE_H
#define RAMFS_TREE_H
#include <aether/boot.h>
#include <aether/tree.h>

struct node {
    struct tree_info info;
    struct node *parent, *children, *next;
    uint64_t cookie;
    char *name;
    const uint8_t *source;
    aether_handle_t memory;
    bool resolving;
};

int mount_archive(const struct aether_bootstrap *boot);
int change_path(uint32_t method, char *path, uint64_t arg, struct node **out);
struct node *by_id(uint64_t id);
void reclaim_nodes(void);
int resize_node(struct node *node, uint64_t size);
int snapshot_node(struct node *node, struct device_cap *result);
int map_node(struct node *node, bool writable, struct device_cap *result);
#endif
