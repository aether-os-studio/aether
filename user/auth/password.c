#include <aether/password.h>
#include <aether/types.h>
#include <aether/umalloc.h>
#include <monocypher.h>

int aether_password_hash(const void *password, size_t length, const uint8_t *salt,
                         uint8_t *hash) {
    if (!length || length > UINT32_MAX)
        return AETHER_INVALID;
    crypto_argon2_config config = {.algorithm = CRYPTO_ARGON2_ID,
                                   .nb_blocks = 64U * 1024U,
                                   .nb_passes = 3, .nb_lanes = 1};
    size_t bytes = (size_t)config.nb_blocks * 1024;
    void *work = umalloc(bytes);
    if (!work)
        return AETHER_NO_MEMORY;
    crypto_argon2(hash, AETHER_PASSWORD_HASH, work, config,
                  (crypto_argon2_inputs){.pass = password, .salt = salt,
                                         .pass_size = (uint32_t)length,
                                         .salt_size = AETHER_PASSWORD_SALT},
                  crypto_argon2_no_extras);
    ufree(work);
    return AETHER_OK;
}

bool aether_password_equal(const uint8_t *left, const uint8_t *right) {
    return crypto_verify32(left, right) == 0;
}

void aether_password_clear(void *data, size_t length) {
    crypto_wipe(data, length);
}

static unsigned digit(char c) {
    if (c >= '0' && c <= '9')
        return (unsigned)(c - '0');
    if (c >= 'a' && c <= 'f')
        return (unsigned)(c - 'a' + 10);
    return 16U;
}

bool aether_hex_decode(const char *text, uint8_t *out, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        unsigned high = digit(*text++);
        if (high == 16U)
            return false;
        unsigned low = digit(*text++);
        if (low == 16U)
            return false;
        out[i] = (uint8_t)(high * 16U + low);
    }
    return !*text;
}

void aether_hex_encode(const uint8_t *data, char *out, size_t size) {
    const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        *out++ = digits[data[i] >> 4];
        *out++ = digits[data[i] & 15];
    }
    *out = 0;
}
