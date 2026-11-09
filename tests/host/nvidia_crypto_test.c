#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/random.h>
#include <aether/syscall.h>
#include <base.h>
#include <library/cryptlib.h>
#include <nvspdm_cryptlib_extensions.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/rsa.h>

extern int libspdm_myrand(void *, unsigned char *, size_t);
extern int64_t nvidia_crypto_time(int64_t *);
static size_t allocations, attempts, fail_allocation;
static unsigned int random_calls, fail_random;
static bool fail_clock;
static int64_t clock_offset;

void *umalloc(size_t size) {
    if (++attempts == fail_allocation)
        return NULL;
    void *pointer = malloc(size);
    if (pointer != NULL)
        ++allocations;
    return pointer;
}

void *ucalloc(size_t count, size_t size) {
    if (count != 0 && size > SIZE_MAX / count)
        return NULL;
    void *pointer = umalloc(count * size);
    if (pointer != NULL)
        memset(pointer, 0, count * size);
    return pointer;
}

void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocations != 0);
        --allocations;
        free(pointer);
    }
}

void *libspdm_copy_mem(void *destination, size_t capacity, const void *source,
                       size_t size) {
    assert(size <= capacity);
    return memcpy(destination, source, size);
}

void *libspdm_zero_mem(void *pointer, size_t size) {
    return memset(pointer, 0, size);
}

bool libspdm_consttime_is_mem_equal(const void *left, const void *right,
                                    size_t size) {
    const unsigned char *a = left, *b = right;
    unsigned char difference = 0;
    for (size_t i = 0; i < size; ++i)
        difference |= a[i] ^ b[i];
    return difference == 0;
}

void libspdm_debug_assert(const char *file, size_t line, const char *text) {
    fprintf(stderr, "%s:%zu: %s\n", file, line, text);
    abort();
}

_Noreturn void aether_log_panic(const char *message, size_t size) {
    fprintf(stderr, "%.*s\n", (int)size, message);
    abort();
}

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *output,
                               size_t size) {
    assert(selector == AETHER_INFO_RANDOM && offset == 0 &&
           size <= AETHER_INFO_RANDOM_MAX);
    if (++random_calls == fail_random)
        return AETHER_BUSY;
    return getrandom(output, size, 0);
}

int64_t aether_clock(enum aether_clock which) {
    assert(which == AETHER_CLOCK_REALTIME);
    if (fail_clock)
        return AETHER_NOT_SUPPORTED;
    struct timespec now;
    assert(clock_gettime(CLOCK_REALTIME, &now) == 0);
    return now.tv_sec * INT64_C(1000000000) + now.tv_nsec + clock_offset;
}

static void expect_hex(const void *data, size_t size, const char *hex) {
    const unsigned char *bytes = data;
    assert(strlen(hex) == size * 2);
    for (size_t i = 0; i < size; ++i) {
        unsigned int expected;
        assert(sscanf(hex + i * 2, "%2x", &expected) == 1);
        assert(bytes[i] == expected);
    }
}

static void hashes(void) {
    uint8_t hash[48], duplicate[32];
    assert(libspdm_sha256_hash_all("abc", 3, hash));
    expect_hex(
        hash, 32,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(libspdm_sha384_hash_all("abc", 3, hash));
    expect_hex(hash, 48,
               "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5be"
               "d8086072ba1e7cc2358baeca134c825a7");
    void *one = libspdm_sha256_new(), *two = libspdm_sha256_new();
    assert(one != NULL && two != NULL && libspdm_sha256_init(one));
    assert(libspdm_sha256_update(one, "a", 1));
    assert(libspdm_sha256_duplicate(one, two));
    assert(libspdm_sha256_update(one, "bc", 2));
    assert(libspdm_sha256_final(one, hash));
    assert(libspdm_sha256_update(two, "bc", 2));
    assert(libspdm_sha256_final(two, duplicate));
    assert(memcmp(hash, duplicate, 32) == 0);
    libspdm_sha256_free(one);
    libspdm_sha256_free(two);
    uint8_t key[22], salt[13], info[10], prk[32], expanded[42];
    memset(key, 0x0b, sizeof(key));
    for (size_t i = 0; i < sizeof(salt); ++i)
        salt[i] = (uint8_t)i;
    for (size_t i = 0; i < sizeof(info); ++i)
        info[i] = (uint8_t)(0xf0 + i);
    assert(libspdm_hkdf_sha256_extract(key, sizeof(key), salt, sizeof(salt),
                                       prk, sizeof(prk)));
    expect_hex(
        prk, 32,
        "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5");
    assert(libspdm_hkdf_sha256_expand(prk, sizeof(prk), info, sizeof(info),
                                      expanded, sizeof(expanded)));
    expect_hex(expanded, 42,
               "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5b"
               "f34007208d5b887185865");
    memset(key, 0x0b, 20);
    assert(libspdm_hmac_sha256_all("Hi There", 8, key, 20, hash));
    expect_hex(
        hash, 32,
        "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
}

static void gcm(void) {
    uint8_t key[32] = {0}, iv[12] = {0}, plain[16] = {0};
    uint8_t cipher[16], tag[16], output[16];
    size_t size = sizeof(cipher);
    void *context = NULL;
    assert(libspdm_aead_gcm_prealloc(&context) && context != NULL);
    assert(libspdm_aead_aes_gcm_encrypt_prealloc(
        context, key, 32, iv, 12, NULL, 0, plain, 16, tag, 16, cipher, &size));
    expect_hex(cipher, 16, "cea7403d4d606b6e074ec5d3baf39d18");
    expect_hex(tag, 16, "d0d1c8a799996bf0265b98b5d48ab919");
    size = sizeof(output);
    uint8_t generic_tag[16];
    assert(libspdm_aead_aes_gcm_encrypt(key, 32, iv, 12, NULL, 0, plain, 16,
                                        generic_tag, 16, output, &size));
    assert(size == 16 && memcmp(output, cipher, 16) == 0 &&
           memcmp(generic_tag, tag, 16) == 0);
    size = sizeof(output);
    assert(libspdm_aead_aes_gcm_decrypt_prealloc(
        context, key, 32, iv, 12, NULL, 0, cipher, 16, tag, 16, output, &size));
    assert(size == 16 && memcmp(output, plain, 16) == 0);
    tag[0] ^= 1;
    memset(output, 0x55, sizeof(output));
    assert(!libspdm_aead_aes_gcm_decrypt_prealloc(
        context, key, 32, iv, 12, NULL, 0, cipher, 16, tag, 16, output, &size));
    assert(size == 0);
    expect_hex(output, 16, "00000000000000000000000000000000");
    size = sizeof(output) - 1;
    assert(!libspdm_aead_aes_gcm_encrypt_prealloc(
        context, key, 32, iv, 12, NULL, 0, plain, 16, tag, 16, output, &size));
    size = sizeof(output);
    assert(!libspdm_aead_aes_gcm_encrypt_prealloc(
        context, key, 31, iv, 12, NULL, 0, plain, 16, tag, 16, output, &size));
    assert(!libspdm_aead_aes_gcm_encrypt_prealloc(
        context, key, 32, iv, 11, NULL, 0, plain, 16, tag, 16, output, &size));
    libspdm_aead_free(context);
    libspdm_aead_free(NULL);
    assert(!libspdm_aead_gcm_prealloc(NULL));
    fail_allocation = attempts + 1;
    assert(!libspdm_aead_gcm_prealloc(&context) && context == NULL);
    fail_allocation = attempts + 1;
    assert(libspdm_sha256_new() == NULL);
    fail_allocation = 0;
}

static void public_keys(void) {
    void *a = libspdm_ec_new_by_nid(LIBSPDM_CRYPTO_NID_SECP384R1);
    void *b = libspdm_ec_new_by_nid(LIBSPDM_CRYPTO_NID_SECP384R1);
    uint8_t ap[96], bp[96], ak[48], bk[48], signature[96], hash[48];
    size_t as = sizeof(ap), bs = sizeof(bp), aks = sizeof(ak), bks = sizeof(bk);
    assert(a != NULL && b != NULL);
    assert(libspdm_ec_generate_key(a, ap, &as) &&
           libspdm_ec_generate_key(b, bp, &bs));
    assert(as == 96 && bs == 96);
    assert(libspdm_ec_compute_key(a, bp, bs, ak, &aks));
    assert(libspdm_ec_compute_key(b, ap, as, bk, &bks));
    assert(aks == 48 && bks == 48 && memcmp(ak, bk, 48) == 0);
    assert(libspdm_sha384_hash_all("signed", 6, hash));
    size_t sig_size = sizeof(signature);
    assert(libspdm_ecdsa_sign(a, LIBSPDM_CRYPTO_NID_SHA384, hash, sizeof(hash),
                              signature, &sig_size));
    assert(sig_size == 96 &&
           libspdm_ecdsa_verify(a, LIBSPDM_CRYPTO_NID_SHA384, hash,
                                sizeof(hash), signature, sig_size));
    signature[0] ^= 1;
    assert(!libspdm_ecdsa_verify(a, LIBSPDM_CRYPTO_NID_SHA384, hash,
                                 sizeof(hash), signature, sig_size));
    assert(!libspdm_ecdsa_verify(a, LIBSPDM_CRYPTO_NID_SHA384, hash,
                                 sizeof(hash), signature, sig_size - 1));
    fail_random = random_calls + 1;
    assert(!libspdm_ecdsa_sign(a, LIBSPDM_CRYPTO_NID_SHA384, hash, sizeof(hash),
                               signature, &sig_size));
    fail_random = 0;
    libspdm_ec_free(a);
    libspdm_ec_free(b);
    void *rsa = libspdm_rsa_new();
    assert(rsa != NULL &&
           mbedtls_rsa_gen_key(rsa, libspdm_myrand, NULL, 3072, 65537) == 0);
    uint8_t rsig[384];
    sig_size = sizeof(rsig);
    assert(libspdm_rsa_pss_sign(rsa, LIBSPDM_CRYPTO_NID_SHA384, hash,
                                sizeof(hash), rsig, &sig_size));
    assert(libspdm_rsa_pss_verify(rsa, LIBSPDM_CRYPTO_NID_SHA384, hash,
                                  sizeof(hash), rsig, sig_size));
    rsig[0] ^= 1;
    assert(!libspdm_rsa_pss_verify(rsa, LIBSPDM_CRYPTO_NID_SHA384, hash,
                                   sizeof(hash), rsig, sig_size));
    libspdm_rsa_free(rsa);
}

static unsigned char *read_file(const char *name, size_t *size) {
    FILE *file = fopen(name, "rb");
    assert(file != NULL && fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    *size = (size_t)length;
    unsigned char *buffer = malloc(*size);
    assert(buffer != NULL && fread(buffer, 1, *size, file) == *size);
    assert(fclose(file) == 0);
    return buffer;
}

static void certificates(char **paths) {
    size_t root_size, leaf_size, public_size;
    unsigned char *root = read_file(paths[0], &root_size);
    unsigned char *leaf = read_file(paths[1], &leaf_size);
    unsigned char *public = read_file(paths[2], &public_size);
    assert(libspdm_x509_verify_cert(leaf, leaf_size, root, root_size));
    fail_clock = true;
    assert(!libspdm_x509_verify_cert(leaf, leaf_size, root, root_size));
    fail_clock = false;
    clock_offset = INT64_C(3) * 86400 * 1000000000;
    assert(!libspdm_x509_verify_cert(leaf, leaf_size, root, root_size));
    clock_offset = 0;
    void *key = NULL;
    assert(libspdm_ec_get_public_key_from_der(public, public_size, &key));
    libspdm_ec_free(key);
    assert(!libspdm_ec_get_public_key_from_der(public, public_size / 2, &key));
    leaf[leaf_size - 1] ^= 1;
    assert(!libspdm_x509_verify_cert(leaf, leaf_size, root, root_size));
    assert(!libspdm_x509_verify_cert(leaf, leaf_size / 2, root, root_size));
    free(root);
    free(leaf);
    free(public);
}

static void time_and_entropy(void) {
    for (int64_t time = 0; time <= INT64_C(253402300799);
         time += 86400 * 73 + 391) {
        struct tm actual, expected;
        time_t host = (time_t)time;
        assert(gmtime_r(&host, &expected) != NULL);
        assert(mbedtls_platform_gmtime_r(&time, &actual) == &actual);
        assert(actual.tm_year == expected.tm_year &&
               actual.tm_mon == expected.tm_mon &&
               actual.tm_mday == expected.tm_mday &&
               actual.tm_yday == expected.tm_yday &&
               actual.tm_wday == expected.tm_wday &&
               actual.tm_hour == expected.tm_hour &&
               actual.tm_min == expected.tm_min &&
               actual.tm_sec == expected.tm_sec);
    }
    int64_t time = -1;
    struct tm output;
    assert(mbedtls_platform_gmtime_r(&time, &output) == NULL);
    time = INT64_C(253402300800);
    assert(mbedtls_platform_gmtime_r(&time, &output) == NULL);
    assert(nvidia_crypto_time(&time) == time && time > 0);
    fail_clock = true;
    assert(nvidia_crypto_time(&time) == -1 && time == -1);
    fail_clock = false;
    uint8_t random[AETHER_INFO_RANDOM_MAX * 2 + 3];
    assert(libspdm_random_bytes(random, sizeof(random)));
    memset(random, 0x55, sizeof(random));
    fail_random = random_calls + 2;
    assert(!libspdm_random_bytes(random, sizeof(random)));
    for (size_t i = 0; i < sizeof(random); ++i)
        assert(random[i] == 0);
    fail_random = 0;
    assert(!libspdm_random_bytes(NULL, 1) && libspdm_random_bytes(NULL, 0));
    uint8_t encoded[5], decoded[3];
    size_t capacity = sizeof(encoded);
    assert(
        libspdm_encode_base64((const uint8_t *)"abc", encoded, 3, &capacity));
    assert(capacity == 4 && memcmp(encoded, "YWJj", 5) == 0);
    capacity = sizeof(decoded);
    assert(libspdm_decode_base64(encoded, decoded, 4, &capacity));
    assert(capacity == 3 && memcmp(decoded, "abc", 3) == 0);
    assert(
        !libspdm_decode_base64((const uint8_t *)"!!!!", decoded, 4, &capacity));
    capacity = 0;
    assert(!libspdm_encode_base64((const uint8_t *)"abc", NULL, 3, &capacity));
    assert(capacity == 5);
    assert(!libspdm_encode_base64(NULL, encoded, 1, &capacity));
    assert(!libspdm_decode_base64(encoded, decoded, 4, NULL));
}

int main(int argc, char **argv) {
    assert(argc == 4 && libspdm_check_crypto_backend());
    hashes();
    gcm();
    public_keys();
    certificates(argv + 1);
    time_and_entropy();
    assert(allocations == 0);
    puts("NVIDIA crypto: known vectors, authenticated decryption, ECDH, "
         "signatures, certificates and entropy failures passed");
    return 0;
}
