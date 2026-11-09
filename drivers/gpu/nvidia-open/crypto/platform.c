#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <base.h>
#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <library/cryptlib.h>
#include <library/malloclib.h>
#include <nvspdm_cryptlib_extensions.h>
#include <string.h>

/* RM supplies its own pools; these serve the library when linked alone. */
__attribute__((weak)) void *allocate_pool(size_t size) { return umalloc(size); }
__attribute__((weak)) void *allocate_zero_pool(size_t size) {
    return ucalloc(1, size);
}
__attribute__((weak)) void free_pool(void *pointer) { ufree(pointer); }

bool libspdm_check_crypto_backend(void) { return true; }

bool libspdm_random_bytes(uint8_t *output, size_t size) {
    if (output == NULL && size != 0)
        return false;
    size_t offset = 0;
    while (offset < size) {
        size_t count = size - offset;
        if (count > AETHER_INFO_RANDOM_MAX)
            count = AETHER_INFO_RANDOM_MAX;
        int64_t result = aether_get_kernel_info(AETHER_INFO_RANDOM, 0,
                                                output + offset, count);
        if (result <= 0 || (uint64_t)result > count) {
            mbedtls_platform_zeroize(output, size);
            return false;
        }
        offset += (size_t)result;
    }
    return true;
}

int libspdm_myrand(void *context, unsigned char *output, size_t size) {
    (void)context;
    return libspdm_random_bytes(output, size) ? 0 : -1;
}

int64_t nvidia_crypto_time(int64_t *output) {
    int64_t time = aether_clock(AETHER_CLOCK_REALTIME);
    time = time < 0 ? -1 : time / INT64_C(1000000000);
    if (output != NULL)
        *output = time;
    return time;
}

struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *time,
                                     struct tm *output) {
    /* X.509 years end at 9999; native realtime starts at the Unix epoch. */
    if (time == NULL || output == NULL || *time < 0 ||
        *time > INT64_C(253402300799))
        return NULL;
    int64_t days = *time / 86400;
    int64_t shifted = days + 719468;
    int64_t era = shifted / 146097;
    int64_t day = shifted - era * 146097;
    int64_t year = (day - day / 1460 + day / 36524 - day / 146096) / 365;
    int64_t year_day = day - (365 * year + year / 4 - year / 100);
    int64_t month = (5 * year_day + 2) / 153;
    int day_month = (int)(year_day - (153 * month + 2) / 5 + 1);
    month += month < 10 ? 3 : -9;
    year += era * 400 + (month <= 2);
    *output = (struct tm){.tm_year = (int)(year - 1900),
                          .tm_mon = (int)month - 1,
                          .tm_mday = day_month,
                          .tm_hour = (int)(*time / 3600 % 24),
                          .tm_min = (int)(*time / 60 % 60),
                          .tm_sec = (int)(*time % 60),
                          .tm_wday = (int)((days + 4) % 7)};
    static const unsigned int month_days[] = {0,   31,  59,  90,  120, 151,
                                              181, 212, 243, 273, 304, 334};
    output->tm_yday = (int)month_days[output->tm_mon] + day_month - 1;
    if (month > 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))
        ++output->tm_yday;
    return output;
}

bool libspdm_aead_gcm_prealloc(void **output) {
    if (output == NULL)
        return false;
    mbedtls_gcm_context *context = umalloc(sizeof(*context));
    *output = context;
    if (context == NULL)
        return false;
    mbedtls_gcm_init(context);
    return true;
}

void libspdm_aead_free(void *context) {
    if (context != NULL) {
        mbedtls_gcm_free(context);
        ufree(context);
    }
}

static bool valid_gcm(void *context, const uint8_t *key, size_t key_size,
                      const uint8_t *iv, size_t iv_size,
                      const uint8_t *additional, size_t additional_size,
                      const uint8_t *input, size_t size, const uint8_t *tag,
                      size_t tag_size, const uint8_t *output,
                      const size_t *output_size) {
    return context != NULL && key != NULL && iv != NULL && iv_size == 12 &&
           (key_size == 16 || key_size == 24 || key_size == 32) &&
           (additional_size == 0 || additional != NULL) &&
           (size == 0 || (input != NULL && output != NULL)) && tag != NULL &&
           tag_size >= 12 && tag_size <= 16 && output_size != NULL &&
           *output_size >= size;
}

bool libspdm_aead_aes_gcm_encrypt_prealloc(
    void *context, const uint8_t *key, size_t key_size, const uint8_t *iv,
    size_t iv_size, const uint8_t *additional, size_t additional_size,
    const uint8_t *input, size_t size, uint8_t *tag, size_t tag_size,
    uint8_t *output, size_t *output_size) {
    if (!valid_gcm(context, key, key_size, iv, iv_size, additional,
                   additional_size, input, size, tag, tag_size, output,
                   output_size) ||
        mbedtls_gcm_setkey(context, MBEDTLS_CIPHER_ID_AES, key,
                           (unsigned int)key_size * 8U) != 0 ||
        mbedtls_gcm_crypt_and_tag(context, MBEDTLS_GCM_ENCRYPT, size, iv,
                                  iv_size, additional, additional_size, input,
                                  output, tag_size, tag) != 0)
        return false;
    *output_size = size;
    return true;
}

bool libspdm_aead_aes_gcm_decrypt_prealloc(
    void *context, const uint8_t *key, size_t key_size, const uint8_t *iv,
    size_t iv_size, const uint8_t *additional, size_t additional_size,
    const uint8_t *input, size_t size, const uint8_t *tag, size_t tag_size,
    uint8_t *output, size_t *output_size) {
    if (!valid_gcm(context, key, key_size, iv, iv_size, additional,
                   additional_size, input, size, tag, tag_size, output,
                   output_size))
        return false;
    *output_size = 0;
    if (mbedtls_gcm_setkey(context, MBEDTLS_CIPHER_ID_AES, key,
                           (unsigned int)key_size * 8U) != 0 ||
        mbedtls_gcm_auth_decrypt(context, size, iv, iv_size, additional,
                                 additional_size, tag, tag_size, input,
                                 output) != 0)
        return false;
    *output_size = size;
    return true;
}

bool libspdm_encode_base64(const uint8_t *source, uint8_t *destination,
                           size_t size, size_t *capacity) {
    if (capacity == NULL || (source == NULL && size != 0))
        return false;
    size_t available = destination == NULL ? 0 : *capacity;
    return mbedtls_base64_encode(destination, available, capacity, source,
                                 size) == 0;
}

bool libspdm_decode_base64(const uint8_t *source, uint8_t *destination,
                           size_t size, size_t *capacity) {
    if (capacity == NULL || (source == NULL && size != 0))
        return false;
    size_t available = destination == NULL ? 0 : *capacity;
    return mbedtls_base64_decode(destination, available, capacity, source,
                                 size) == 0;
}
