/* SHA-256, HMAC-SHA256, PBKDF2-HMAC-SHA256 and password hashing (libc/src/crypt.c). */
#ifndef _MOS_CRYPT_H
#define _MOS_CRYPT_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MOS_CRYPT_ITERATIONS 10000
typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    uint32_t fill;
} mos_sha256_ctx;
void mos_sha256_init(mos_sha256_ctx* s);
void mos_sha256_update(mos_sha256_ctx* s, const void* data, size_t n);
void mos_sha256_final(mos_sha256_ctx* s, uint8_t out[32]);
void mos_sha256(const void* data, size_t n, uint8_t out[32]);
void mos_hmac_sha256(const void* key, size_t klen, const void* msg, size_t mlen, uint8_t out[32]);
void mos_pbkdf2_sha256(const void* pw, size_t pwlen, const void* salt, size_t slen, uint32_t iterations,
                       uint8_t* out, size_t outlen);
/* "$pbkdf2-sha256$ITER$SALTHEX$HASHHEX" for key, using the parameters of setting (static buffer). */
char* crypt(const char* key, const char* setting);
int mos_crypt_check(const char* password, const char* stored);   /* 1 = match (constant time) */
char* mos_crypt_new(const char* password, const uint8_t salt[16]); /* new hash (static buffer) */
#ifdef __cplusplus
}
#endif
#endif
