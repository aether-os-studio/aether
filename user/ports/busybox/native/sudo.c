#include "driver-load.h"
#include <aether/info.h>
#include <aether/password.h>

static int provision(const char *uid, const char *device,
                     struct bytes *password) {
    uint8_t salt[AETHER_PASSWORD_SALT], hash[AETHER_PASSWORD_HASH];
    int64_t count =
        aether_get_kernel_info(AETHER_INFO_RANDOM, 0, salt, sizeof(salt));
    if (count != sizeof(salt))
        return count < 0 ? (int)count : AETHER_FAULT;
    int status =
        aether_password_hash(password->data, password->size, salt, hash);
    if (!status) {
        char salt_hex[2 * sizeof(salt) + 1], hash_hex[2 * sizeof(hash) + 1];
        aether_hex_encode(salt, salt_hex, sizeof(salt));
        aether_hex_encode(hash, hash_hex, sizeof(hash));
        status = print("%s %s %s %s\n", uid, device, salt_hex, hash_hex);
        aether_password_clear(hash_hex, sizeof(hash_hex));
    }
    aether_password_clear(hash, sizeof(hash));
    return status;
}

int command(int argc, const char *const *argv) {
    int at = 1;
    bool stdin_password = at < argc && uequal(argv[at], "-S");
    if (stdin_password)
        ++at;
    bool hash = at < argc && uequal(argv[at], "-H");
    int left = argc - at;
    if (hash) {
        uint64_t uid, device;
        if (left != 3 || !number(argv[at + 1], &uid) || !uid ||
            uid >= AETHER_ID_UNCHANGED || !driver_index(argv[at + 2], &device))
            return error("usage: sudo [-S] -H UID DEVICE", AETHER_INVALID);
        struct aether_program_info info;
        int status = aether_program_info(AETHER_CURRENT_THREAD, &info);
        if (status || info.identity.uid)
            return error("credentials", status ? status : AETHER_DENIED);
    } else if (left < 2 || left > 3 || !uequal(argv[at], "drvload"))
        return error("usage: sudo [-S] drvload FILE [DEVICE]", AETHER_INVALID);
    struct bytes password = {0};
    int status = driver_password(stdin_password, &password);
    if (!status && hash)
        status = provision(argv[at + 1], argv[at + 2], &password);
    else if (!status)
        status = driver_load(left - 1, argv + at + 1, &password);
    else
        status = error("password", status);
    aether_password_clear(password.data, password.capacity);
    ufree(password.data);
    return status;
}
