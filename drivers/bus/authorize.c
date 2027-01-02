#include "bus.h"
#include <aether/bus-control.h>
#include <aether/password.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <aether/umalloc.h>

struct attempt {
    struct attempt *next;
    uint64_t retry_at;
    uint32_t uid;
};

static struct attempt *attempts;

void reap_attempts(uint64_t now) {
    for (struct attempt **link = &attempts; *link;) {
        struct attempt *attempt = *link;
        if (attempt->retry_at <= now) {
            *link = attempt->next;
            ufree(attempt);
        } else
            link = &attempt->next;
    }
}

static int policy(uint32_t uid, uint64_t device, uint8_t *salt, uint8_t *hash) {
    struct device_session tree = {0};
    struct tree_info info;
    const char path[] = "/etc/aether/driver-load.conf";
    int status = tree_connect(&tree, platform.boot->endpoint, "fs/root", 0);
    if (!status)
        status = tree_lookup(&tree, path, false, &info);
    int64_t snapshot = status ? status : tree_snapshot(&tree, info.id, &info);
    if (tree.channel)
        device_disconnect(&tree);
    if (snapshot < 0)
        return snapshot == AETHER_NOT_FOUND ? AETHER_DENIED : (int)snapshot;
    status = AETHER_DENIED;
    uint8_t *text = NULL;
    if ((info.mode & TREE_KIND) == TREE_REGULAR && !info.owner.uid &&
        !(info.mode & 0077U) && info.size && info.size <= SIZE_MAX) {
        text = umalloc((size_t)info.size);
        status = text ? aether_memory_read((aether_handle_t)snapshot, 0, text,
                                           (size_t)info.size)
                      : AETHER_NO_MEMORY;
    }
    (void)aether_destroy_handle((aether_handle_t)snapshot);
    if (status)
        goto out;
    struct aether_archive_entry file = {.data = text,
                                        .size = (size_t)info.size};
    struct uline line;
    size_t cursor = 0;
    while (!(status = uline_next(&file, &cursor, &line))) {
        uint64_t user, resource = BUS_VIRTUAL;
        bool valid =
            line.count == 4 && udecimal(line.words[0], &user) &&
            (uequal(line.words[1], "virtual") ||
             (udecimal(line.words[1], &resource) && resource < UINT32_MAX));
        bool match =
            valid && user == uid && resource == device &&
            aether_hex_decode(line.words[2], salt, AETHER_PASSWORD_SALT) &&
            aether_hex_decode(line.words[3], hash, AETHER_PASSWORD_HASH);
        aether_password_clear(line.text, strlen(line.text));
        uline_free(&line);
        if (match)
            goto out;
    }
    if (status == AETHER_NOT_FOUND)
        status = AETHER_DENIED;
out:
    if (text) {
        aether_password_clear(text, (size_t)info.size);
        ufree(text);
    }
    return status;
}

int authorize_load(struct device_peer *peer, uint64_t device, uint64_t size) {
    uint32_t uid = peer->identity.uid;
    if (!size)
        return uid ? AETHER_DENIED : AETHER_OK;
    if (size > UINT32_MAX || size > SIZE_MAX)
        return AETHER_INVALID;
    struct device_lane *lane = device_lane_find(peer->lanes, BUS_PASSWORD);
    if (!lane || size > lane->capacity)
        return AETHER_INVALID;
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    reap_attempts(now);
    for (struct attempt *attempt = attempts; attempt; attempt = attempt->next)
        if (attempt->uid == uid)
            return AETHER_BUSY;

    uint8_t salt[AETHER_PASSWORD_SALT], wanted[AETHER_PASSWORD_HASH];
    int status = policy(uid, device, salt, wanted);
    if (status)
        return status;
    void *shared = device_window(lane, 0, (size_t)size);
    uint8_t *password = shared ? umalloc((size_t)size) : NULL;
    if (!password)
        return shared ? AETHER_NO_MEMORY : AETHER_INVALID;
    struct attempt *attempt = umalloc(sizeof(*attempt));
    if (!attempt) {
        ufree(password);
        return AETHER_NO_MEMORY;
    }
    memcpy(password, shared, (size_t)size);
    uint8_t hash[AETHER_PASSWORD_HASH];
    status = aether_password_hash(password, (size_t)size, salt, hash);
    aether_password_clear(password, (size_t)size);
    ufree(password);
    if (!status && !aether_password_equal(hash, wanted))
        status = AETHER_DENIED;
    aether_password_clear(hash, sizeof(hash));
    aether_password_clear(wanted, sizeof(wanted));
    if (!status) {
        ufree(attempt);
        return AETHER_OK;
    }
    *attempt = (struct attempt){
        .next = attempts,
        .uid = uid,
        .retry_at = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(2000000000)};
    attempts = attempt;
    return status;
}
