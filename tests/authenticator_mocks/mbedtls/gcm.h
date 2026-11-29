#pragma once
#include <cstddef>
#include <cstdint>
constexpr int MBEDTLS_CIPHER_ID_AES = 1, MBEDTLS_GCM_ENCRYPT = 1;
struct mbedtls_gcm_context { uint8_t key[32]; };
void mbedtls_gcm_init(mbedtls_gcm_context *);
void mbedtls_gcm_free(mbedtls_gcm_context *);
int mbedtls_gcm_setkey(mbedtls_gcm_context *, int, const uint8_t *, unsigned);
int mbedtls_gcm_auth_decrypt(mbedtls_gcm_context *, size_t, const uint8_t *, size_t,
                             const uint8_t *, size_t, const uint8_t *, size_t, const uint8_t *, uint8_t *);
int mbedtls_gcm_crypt_and_tag(mbedtls_gcm_context *, int, size_t, const uint8_t *, size_t,
                              const uint8_t *, size_t, const uint8_t *, uint8_t *, size_t, uint8_t *);
