#ifndef RAMFS_TREE_H
#define RAMFS_TREE_H
#include <aether/boot.h>
#include <aether/tree.h>
#include <aether/fs.h>

struct volume;

struct node {
    struct tree_info info;
    struct node *parent, *children, *next;
    uint64_t cookie;
    char *name;
    const uint8_t *source;
    aether_handle_t memory;
    uint64_t inode;
    struct volume *volume;
    struct node *mounted;
    char *target;
    bool resolving, scanned;
};

struct node *create_node(struct node *parent, const char *name, uint32_t mode);
void orphan_node(struct node *node);
int find_child(struct node *dir, const char *name, struct node **out);
int volume_open(struct node *root, aether_handle_t bus, const char *name);
bool volume_writable(const struct node *node);
int volume_flush(const struct node *node);
void volume_close(struct volume *volume);
int volume_space(const struct node *node, struct aether_fs_space *space);
const char *volume_name(const struct node *node);
uint64_t volume_id(const struct node *node);
int volume_child(struct node *dir, const char *name, struct node **out);
int volume_scan(struct node *dir);
int volume_load(struct node *node);
int volume_commit(struct node *node, uint64_t offset, uint64_t length);
int volume_create(struct node *node);
int volume_remove(struct node *node);
int volume_move(struct node *node, struct node *dir, const char *name);
int volume_resize(struct node *node, uint64_t size);
int volume_chmod(struct node *node, uint64_t mode);
int volume_chown(struct node *node, struct aether_identity owner);
int mount_volume(aether_handle_t bus, char *path, const char *name);
int unmount_volume(char *path);
int describe_mount(uint64_t after, char **path, const char **name,
                   uint64_t *id);
int make_symlink(char *path, const char *target, struct aether_identity who);
int make_symlink_at(char *path, const char *target, uint64_t directory,
                    struct aether_identity who);
int tree_space(const struct node *node, struct aether_fs_space *space);
int flush_tree(void);
int mount_root(const struct aether_bootstrap *boot);
int change_path(uint32_t method, char *path, uint64_t arg,
                struct aether_identity who, struct node **out);
int change_path_at(uint32_t method, char *path, uint64_t arg,
                   uint64_t directory, uint64_t flags,
                   struct aether_identity who, struct node **out);
int lookup_at(uint64_t directory, char *path, bool follow,
              struct aether_identity who, struct node **out);
bool tree_traverse(const struct node *node, struct aether_identity who);
struct node *by_id(uint64_t id);
void reclaim_nodes(void);
int resize_node(struct node *node, uint64_t size);
int snapshot_node(struct node *node, struct device_cap *result);
int map_node(struct node *node, bool writable, struct device_cap *result);
#endif
