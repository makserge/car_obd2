/* SPDX-License-Identifier: Apache-2.0
 * SHA-256 / SHA-512 (FIPS 180-4). See cn_sha2.h. */
#include "cn_sha2.h"

#include <string.h>

static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static const uint64_t K512[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull,
    0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull, 0x12835b0145706fbeull,
    0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull, 0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull, 0x983e5152ee66dfabull,
    0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull,
    0x53380d139d95b3dfull, 0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull, 0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull,
    0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull,
    0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull, 0xca273eceea26619cull,
    0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull,
    0x113f9804bef90daeull, 0x1b710b35131c471bull, 0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull,
};

static uint32_t ror32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static uint64_t ror64(uint64_t x, unsigned n)
{
    return (x >> n) | (x << (64u - n));
}

static void sha256_block(cn_sha256_t *c, const uint8_t *p)
{
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; i++) {
        w[i] = ((uint32_t)p[4u * i] << 24) | ((uint32_t)p[4u * i + 1u] << 16) | ((uint32_t)p[4u * i + 2u] << 8) |
               (uint32_t)p[4u * i + 3u];
    }
    for (unsigned i = 16; i < 64u; i++) {
        uint32_t s0 = ror32(w[i - 15u], 7) ^ ror32(w[i - 15u], 18) ^ (w[i - 15u] >> 3);
        uint32_t s1 = ror32(w[i - 2u], 17) ^ ror32(w[i - 2u], 19) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (unsigned i = 0; i < 64u; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void cn_sha256_init(cn_sha256_t *c)
{
    static const uint32_t H0[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
    memcpy(c->h, H0, sizeof H0);
    c->len = 0;
    c->n = 0;
}

void cn_sha256_update(cn_sha256_t *c, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    c->len += (uint64_t)len;
    while (len > 0u) {
        size_t take = 64u - c->n;
        if (take > len) {
            take = len;
        }
        memcpy(&c->buf[c->n], p, take);
        c->n += (uint32_t)take;
        p += take;
        len -= take;
        if (c->n == 64u) {
            sha256_block(c, c->buf);
            c->n = 0;
        }
    }
}

void cn_sha256_final(cn_sha256_t *c, uint8_t out[CN_SHA256_LEN])
{
    uint64_t bits = c->len * 8u;
    uint8_t pad = 0x80;
    uint64_t keep = c->len;
    cn_sha256_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->n != 56u) {
        cn_sha256_update(c, &z, 1);
    }
    uint8_t lb[8];
    for (unsigned i = 0; i < 8u; i++) {
        lb[i] = (uint8_t)(bits >> (56u - 8u * i));
    }
    cn_sha256_update(c, lb, 8);
    c->len = keep;
    for (unsigned i = 0; i < 8u; i++) {
        out[4u * i] = (uint8_t)(c->h[i] >> 24);
        out[4u * i + 1u] = (uint8_t)(c->h[i] >> 16);
        out[4u * i + 2u] = (uint8_t)(c->h[i] >> 8);
        out[4u * i + 3u] = (uint8_t)c->h[i];
    }
}

void cn_sha256(const void *data, size_t len, uint8_t out[CN_SHA256_LEN])
{
    cn_sha256_t c;
    cn_sha256_init(&c);
    cn_sha256_update(&c, data, len);
    cn_sha256_final(&c, out);
}

static void sha512_block(cn_sha512_t *c, const uint8_t *p)
{
    uint64_t w[80];
    for (unsigned i = 0; i < 16u; i++) {
        uint64_t v = 0;
        for (unsigned j = 0; j < 8u; j++) {
            v = (v << 8) | p[8u * i + j];
        }
        w[i] = v;
    }
    for (unsigned i = 16; i < 80u; i++) {
        uint64_t s0 = ror64(w[i - 15u], 1) ^ ror64(w[i - 15u], 8) ^ (w[i - 15u] >> 7);
        uint64_t s1 = ror64(w[i - 2u], 19) ^ ror64(w[i - 2u], 61) ^ (w[i - 2u] >> 6);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint64_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (unsigned i = 0; i < 80u; i++) {
        uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + S1 + ch + K512[i] + w[i];
        uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        uint64_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint64_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void cn_sha512_init(cn_sha512_t *c)
{
    static const uint64_t H0[8] = { 0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull,
                                    0xa54ff53a5f1d36f1ull, 0x510e527fade682d1ull, 0x9b05688c2b3e6c1full,
                                    0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull };
    memcpy(c->h, H0, sizeof H0);
    c->len = 0;
    c->n = 0;
}

void cn_sha512_update(cn_sha512_t *c, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    c->len += (uint64_t)len;
    while (len > 0u) {
        size_t take = 128u - c->n;
        if (take > len) {
            take = len;
        }
        memcpy(&c->buf[c->n], p, take);
        c->n += (uint32_t)take;
        p += take;
        len -= take;
        if (c->n == 128u) {
            sha512_block(c, c->buf);
            c->n = 0;
        }
    }
}

void cn_sha512_final(cn_sha512_t *c, uint8_t out[CN_SHA512_LEN])
{
    uint64_t bits = c->len * 8u;     /* messages here are far below 2^61 bytes: the high 64 length bits are zero */
    uint8_t pad = 0x80;
    cn_sha512_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->n != 112u) {
        cn_sha512_update(c, &z, 1);
    }
    uint8_t lb[16];
    memset(lb, 0, 8);
    for (unsigned i = 0; i < 8u; i++) {
        lb[8u + i] = (uint8_t)(bits >> (56u - 8u * i));
    }
    cn_sha512_update(c, lb, 16);
    for (unsigned i = 0; i < 8u; i++) {
        for (unsigned j = 0; j < 8u; j++) {
            out[8u * i + j] = (uint8_t)(c->h[i] >> (56u - 8u * j));
        }
    }
}
