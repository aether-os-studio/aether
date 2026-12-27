#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <aether/umalloc.h>

#define CHECK(expr)                                                            \
    do {                                                                       \
        if (!(expr))                                                           \
            return __LINE__;                                                   \
    } while (0)

int aether_main(const struct aether_bootstrap *boot) {
    struct device_session a, b;
    struct tree_info info, other;
    CHECK(!tree_connect(&a, boot->endpoint, "fs/root", TREE_MUTATE));
    CHECK(!tree_connect(&b, boot->endpoint, "fs/root", 0));
    CHECK(!tree_lookup(&a, "/etc/aether/boot.conf", true, &info));
    CHECK(tree_map(&a, info.id, true) == AETHER_DENIED);
    int64_t image = tree_map(&a, info.id, false);
    CHECK(image > 0);
    char prefix[4];
    CHECK(
        !aether_memory_read((aether_handle_t)image, 0, prefix, sizeof(prefix)));
    CHECK(!memcmp(prefix, "bus ", sizeof(prefix)));
    CHECK(!aether_destroy_handle((aether_handle_t)image));
    CHECK(!tree_create(&a, "/tmp/data", TREE_REGULAR | 0644, &info));
    CHECK(!tree_resize(&a, info.id, AETHER_PAGE_SIZE + 1));
    int64_t first = tree_map(&a, info.id, true);
    CHECK(first > 0);
    CHECK(!tree_move(&a, info.id, "/tmp/renamed"));
    CHECK(!tree_lookup(&b, "/tmp", true, &other));
    uint64_t cursor = 0;
    char *name;
    CHECK(!tree_child(&b, other.id, &cursor, &name, &other));
    CHECK(!memcmp(name, "renamed", sizeof("renamed")));
    ufree(name);
    CHECK(!tree_lookup(&b, "/tmp/./renamed", true, &other));
    CHECK(other.id == info.id && other.size == AETHER_PAGE_SIZE + 1);
    int64_t second = tree_map(&b, info.id, false);
    CHECK(second > 0);
    int64_t x =
        aether_map_any(0, (aether_handle_t)first, AETHER_PAGE_SIZE,
                       AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    int64_t y = aether_map_any(0, (aether_handle_t)second, AETHER_PAGE_SIZE,
                               AETHER_PAGE_SIZE, AETHER_PROT_READ);
    CHECK(x > 0 && y > 0);
    *(volatile char *)(uintptr_t)x = 'x';
    CHECK(*(volatile char *)(uintptr_t)y == 'x');
    CHECK(!tree_remove(&a, "/tmp/renamed", false));
    CHECK(tree_lookup(&a, "/tmp/renamed", true, &other) == AETHER_NOT_FOUND);
    CHECK(*(volatile char *)(uintptr_t)y == 'x');
    CHECK(!aether_unmap(0, (uintptr_t)x, AETHER_PAGE_SIZE));
    CHECK(!aether_unmap(0, (uintptr_t)y, AETHER_PAGE_SIZE));
    CHECK(!aether_destroy_handle((aether_handle_t)first));
    CHECK(!aether_destroy_handle((aether_handle_t)second));
    device_disconnect(&a);
    device_disconnect(&b);
    static const char ok[] =
        "ramfs: archive, shared mapping, move and unlink passed";
    return aether_log_print(AETHER_LOG_INFO, ok, sizeof(ok) - 1);
}
