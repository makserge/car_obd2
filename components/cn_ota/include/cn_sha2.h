/* SPDX-License-Identifier: Apache-2.0
 * SHA-256 and SHA-512 (FIPS 180-4), streaming, portable C11, no allocation, no platform header.
 * Written for this project from the FIPS 180-4 description; the round constants were computed from their definition
 * (fractional parts of the cube / square roots of the first primes) and the code is checked against the FIPS / NIST
 * example vectors and against the host's sha256sum / Python hashlib in test/ota (test_ota.c). */
#ifndef CN_SHA2_H
#define CN_SHA2_H

#include <stddef.h>
#include <stdint.h>

#define CN_SHA256_LEN 32u
#define CN_SHA512_LEN 64u

typedef struct {
    uint32_t h[8];
    uint64_t len;                  /* bytes hashed so far */
    uint8_t buf[64];
    uint32_t n;                    /* bytes in buf */
} cn_sha256_t;

typedef struct {
    uint64_t h[8];
    uint64_t len;
    uint8_t buf[128];
    uint32_t n;
} cn_sha512_t;

void cn_sha256_init(cn_sha256_t *c);
void cn_sha256_update(cn_sha256_t *c, const void *data, size_t len);
void cn_sha256_final(cn_sha256_t *c, uint8_t out[CN_SHA256_LEN]);
void cn_sha256(const void *data, size_t len, uint8_t out[CN_SHA256_LEN]);

void cn_sha512_init(cn_sha512_t *c);
void cn_sha512_update(cn_sha512_t *c, const void *data, size_t len);
void cn_sha512_final(cn_sha512_t *c, uint8_t out[CN_SHA512_LEN]);

#endif
