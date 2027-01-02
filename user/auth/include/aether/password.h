#ifndef AETHER_PASSWORD_H
#define AETHER_PASSWORD_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define AETHER_PASSWORD_SALT 16U
#define AETHER_PASSWORD_HASH 32U

int aether_password_hash(const void *password, size_t length, const uint8_t *salt,
                         uint8_t *hash);
bool aether_password_equal(const uint8_t *left, const uint8_t *right);
void aether_password_clear(void *data, size_t length);
bool aether_hex_decode(const char *text, uint8_t *out, size_t size);
void aether_hex_encode(const uint8_t *data, char *out, size_t size);

#endif
