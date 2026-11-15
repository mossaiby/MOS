/* Password hashing for MOS: SHA-256 (FIPS 180-4), HMAC-SHA256 (RFC 2104) and
 * PBKDF2-HMAC-SHA256 (RFC 8018). crypt() understands
 *     $pbkdf2-sha256$ITERATIONS$SALT_HEX$HASH_HEX
 * (the format written by tools/mkshadow.py and passwd). Standalone C: also built for
 * the host unit tests. */
#include "../include/mos/crypt.h" /* relative: also compiled by the host tests */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void compress(mos_sha256_ctx* s, const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void mos_sha256_init(mos_sha256_ctx* s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->fill = 0;
}

void mos_sha256_update(mos_sha256_ctx* s, const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    s->len += n;
    while (n) {
        size_t k = 64 - s->fill < n ? 64 - s->fill : n;
        memcpy(s->buf + s->fill, p, k);
        s->fill += (uint32_t)k;
        p += k;
        n -= k;
        if (s->fill == 64) {
            compress(s, s->buf);
            s->fill = 0;
        }
    }
}

void mos_sha256_final(mos_sha256_ctx* s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80;
    mos_sha256_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->fill != 56) mos_sha256_update(s, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
    mos_sha256_update(s, len, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->h[i];
    }
}

void mos_sha256(const void* data, size_t n, uint8_t out[32]) {
    mos_sha256_ctx s;
    mos_sha256_init(&s);
    mos_sha256_update(&s, data, n);
    mos_sha256_final(&s, out);
}

void mos_hmac_sha256(const void* key, size_t klen, const void* msg, size_t mlen, uint8_t out[32]) {
    uint8_t k[64], ipad[64], opad[64], inner[32];
    memset(k, 0, sizeof k);
    if (klen > 64) mos_sha256(key, klen, k);
    else memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5c;
    }
    mos_sha256_ctx s;
    mos_sha256_init(&s);
    mos_sha256_update(&s, ipad, 64);
    mos_sha256_update(&s, msg, mlen);
    mos_sha256_final(&s, inner);
    mos_sha256_init(&s);
    mos_sha256_update(&s, opad, 64);
    mos_sha256_update(&s, inner, 32);
    mos_sha256_final(&s, out);
}

void mos_pbkdf2_sha256(const void* pw, size_t pwlen, const void* salt, size_t slen, uint32_t iterations,
                       uint8_t* out, size_t outlen) {
    /* the HMAC key state is the same for every block: precompute the padded key once */
    uint8_t msg[64 + 4];
    size_t sl = slen > 64 ? 64 : slen;
    memcpy(msg, salt, sl);
    for (uint32_t block = 1; outlen; block++) {
        msg[sl] = (uint8_t)(block >> 24);
        msg[sl + 1] = (uint8_t)(block >> 16);
        msg[sl + 2] = (uint8_t)(block >> 8);
        msg[sl + 3] = (uint8_t)block;
        uint8_t u[32], t[32];
        mos_hmac_sha256(pw, pwlen, msg, sl + 4, u);
        memcpy(t, u, 32);
        for (uint32_t i = 1; i < iterations; i++) {
            mos_hmac_sha256(pw, pwlen, u, 32, u);
            for (int k = 0; k < 32; k++) t[k] ^= u[k];
        }
        size_t n = outlen < 32 ? outlen : 32;
        memcpy(out, t, n);
        out += n;
        outlen -= n;
    }
}

static int unhex(const char* s, size_t n, uint8_t* out) {
    for (size_t i = 0; i < n; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[2 * i + k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return -1;
            v = v * 16 + d;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

static void hex(const uint8_t* p, size_t n, char* out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[p[i] >> 4];
        out[2 * i + 1] = digits[p[i] & 15];
    }
    out[2 * n] = 0;
}

#define PREFIX "$pbkdf2-sha256$"

char* crypt(const char* key, const char* setting) {
    static char result[160];
    if (strncmp(setting, PREFIX, strlen(PREFIX))) return 0;
    const char* p = setting + strlen(PREFIX);
    char* end;
    unsigned long iter = strtoul(p, &end, 10);
    if (*end != '$' || iter == 0 || iter > 10000000) return 0;
    const char* salt_hex = end + 1;
    const char* dollar = strchr(salt_hex, '$');
    size_t hl = dollar ? (size_t)(dollar - salt_hex) : strlen(salt_hex);
    if (hl % 2 || hl / 2 > 64 || hl == 0) return 0;
    uint8_t salt[64], dk[32];
    if (unhex(salt_hex, hl / 2, salt)) return 0;
    mos_pbkdf2_sha256(key, strlen(key), salt, hl / 2, (uint32_t)iter, dk, sizeof dk);
    char dkh[65];
    hex(dk, 32, dkh);
    snprintf(result, sizeof result, PREFIX "%lu$%.*s$%s", iter, (int)hl, salt_hex, dkh);
    return result;
}

/* Constant-time comparison of a password against a stored hash. */
int mos_crypt_check(const char* password, const char* stored) {
    if (!stored || !*stored) return 0;
    const char* h = crypt(password, stored);
    if (!h || strlen(h) != strlen(stored)) return 0;
    unsigned diff = 0;
    for (size_t i = 0; h[i]; i++) diff |= (unsigned)(h[i] ^ stored[i]);
    return diff == 0;
}

char* mos_crypt_new(const char* password, const uint8_t salt[16]) {
    char setting[64];
    char sh[33];
    hex(salt, 16, sh);
    snprintf(setting, sizeof setting, PREFIX "%u$%s$", (unsigned)MOS_CRYPT_ITERATIONS, sh);
    return crypt(password, setting);
}
