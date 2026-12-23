/* Ed25519 verification (RFC 8032), verify-only subset.
 *
 * LICENCE NOTE: the field and group arithmetic below follows TweetNaCl 20140427 by Daniel J. Bernstein, Wesley Janssen,
 * Tanja Lange, Peter Schwabe, Matthew Dempsky and Sjaak Smetsers, which its authors placed in the PUBLIC DOMAIN
 * (https://tweetnacl.cr.yp.to/). This file is a verify-only re-implementation in that structure for this project, NOT a
 * byte-identical copy: the curve constants (D, 2D, base point X/Y, sqrt(-1)) were regenerated from their definitions,
 * shifts of negative values were replaced by multiplications (no undefined behaviour under UBSan), explicit casts were
 * added for -Wconversion, the S < L check of RFC 8032 5.1.7 was added (TweetNaCl omits it), the strict encoding rules
 * were added (2026-11-19 review M1, TweetNaCl omits them too): A and R must be canonical (y < p), x = 0 with the sign bit set
 * is refused, a public key of small order (the 8 torsion points, any encoding) and an R of small order are refused, so the
 * "S = 0, small-order R" universal forgery against a weak public key does not verify. SHA-512 is the streaming
 * cn_sha2.c. Checked against RFC 8032 section 7.1 test vectors, the Python reference in tools/ota_sign.py and OpenSSL 3
 * (test/ota/test_ota.c, scripts/test_ota.sh). This file, as modified here, is offered under the same public-domain terms;
 * the rest of the project is Apache-2.0. */
#include "cn_ed25519.h"

#include <string.h>

#include "cn_sha2.h"

typedef int64_t gf[16];

static const gf gf0 = { 0 };
static const gf gf1 = { 1 };
static const gf D = { 0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                      0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203 };
static const gf D2 = { 0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                       0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406 };
static const gf X = { 0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                      0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169 };
static const gf Y = { 0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                      0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666 };
static const gf I = { 0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                      0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83 };
/* group order L, little-endian bytes */
static const int64_t Lb[32] = { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10 };

static void set25519(gf r, const gf a)
{
    for (int i = 0; i < 16; i++) {
        r[i] = a[i];
    }
}

static void car25519(gf o)
{
    for (int i = 0; i < 16; i++) {
        o[i] += 65536;
        int64_t c = o[i] >> 16;                          /* arithmetic shift (implementation-defined, not UB) */
        if (i < 15) {
            o[i + 1] += c - 1;
        } else {
            o[0] += 38 * (c - 1);
        }
        o[i] -= c * 65536;
    }
}

static void sel25519(gf p, gf q, int b)
{
    int64_t c = ~((int64_t)b - 1);
    for (int i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack25519(uint8_t *o, const gf n)
{
    gf m, t;
    set25519(t, n);
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (uint8_t)(t[i] & 0xff);
        o[2 * i + 1] = (uint8_t)((t[i] >> 8) & 0xff);
    }
}

static int bytes_neq32(const uint8_t *a, const uint8_t *b)
{
    unsigned d = 0;
    for (int i = 0; i < 32; i++) {
        d |= (unsigned)(a[i] ^ b[i]);
    }
    return d != 0u;
}

static int neq25519(const gf a, const gf b)
{
    uint8_t c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return bytes_neq32(c, d);
}

static uint8_t par25519(const gf a)
{
    uint8_t d[32];
    pack25519(d, a);
    return (uint8_t)(d[0] & 1u);
}

static void unpack25519(gf o, const uint8_t *n)
{
    for (int i = 0; i < 16; i++) {
        o[i] = (int64_t)n[2 * i] + (int64_t)n[2 * i + 1] * 256;
    }
    o[15] &= 0x7fff;
}

static void fA(gf o, const gf a, const gf b)
{
    for (int i = 0; i < 16; i++) {
        o[i] = a[i] + b[i];
    }
}

static void fZ(gf o, const gf a, const gf b)
{
    for (int i = 0; i < 16; i++) {
        o[i] = a[i] - b[i];
    }
}

static void fM(gf o, const gf a, const gf b)
{
    int64_t t[31];
    for (int i = 0; i < 31; i++) {
        t[i] = 0;
    }
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 16; j++) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (int i = 0; i < 15; i++) {
        t[i] += 38 * t[i + 16];
    }
    for (int i = 0; i < 16; i++) {
        o[i] = t[i];
    }
    car25519(o);
    car25519(o);
}

static void fS(gf o, const gf a)
{
    fM(o, a, a);
}

static void inv25519(gf o, const gf in)
{
    gf c;
    set25519(c, in);
    for (int a = 253; a >= 0; a--) {
        fS(c, c);
        if (a != 2 && a != 4) {
            fM(c, c, in);
        }
    }
    set25519(o, c);
}

static void pow2523(gf o, const gf in)
{
    gf c;
    set25519(c, in);
    for (int a = 250; a >= 0; a--) {
        fS(c, c);
        if (a != 1) {
            fM(c, c, in);
        }
    }
    set25519(o, c);
}

static void padd(gf p[4], gf q[4])
{
    gf a, b, c, d, t, e, f, g, h;
    fZ(a, p[1], p[0]);
    fZ(t, q[1], q[0]);
    fM(a, a, t);
    fA(b, p[0], p[1]);
    fA(t, q[0], q[1]);
    fM(b, b, t);
    fM(c, p[3], q[3]);
    fM(c, c, D2);
    fM(d, p[2], q[2]);
    fA(d, d, d);
    fZ(e, b, a);
    fZ(f, d, c);
    fA(g, d, c);
    fA(h, b, a);
    fM(p[0], e, f);
    fM(p[1], h, g);
    fM(p[2], g, f);
    fM(p[3], e, h);
}

static void cswap(gf p[4], gf q[4], uint8_t b)
{
    for (int i = 0; i < 4; i++) {
        sel25519(p[i], q[i], b);
    }
}

static void ppack(uint8_t *r, gf p[4])
{
    gf tx, ty, zi;
    inv25519(zi, p[2]);
    fM(tx, p[0], zi);
    fM(ty, p[1], zi);
    pack25519(r, ty);
    r[31] = (uint8_t)(r[31] ^ (uint8_t)(par25519(tx) << 7));
}

static void scalarmult(gf p[4], gf q[4], const uint8_t *s)
{
    set25519(p[0], gf0);
    set25519(p[1], gf1);
    set25519(p[2], gf1);
    set25519(p[3], gf0);
    for (int i = 255; i >= 0; --i) {
        uint8_t b = (uint8_t)((s[i / 8] >> (i & 7)) & 1);
        cswap(p, q, b);
        padd(q, p);
        padd(p, p);
        cswap(p, q, b);
    }
}

static void scalarbase(gf p[4], const uint8_t *s)
{
    gf q[4];
    set25519(q[0], X);
    set25519(q[1], Y);
    set25519(q[2], gf1);
    fM(q[3], X, Y);
    scalarmult(p, q, s);
}

static void modL(uint8_t *r, int64_t x[64])
{
    int64_t carry;
    for (int i = 63; i >= 32; --i) {
        carry = 0;
        int j;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * Lb[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[j] += carry;
        x[i] = 0;
    }
    carry = 0;
    for (int j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * Lb[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; j++) {
        x[j] -= carry * Lb[j];
    }
    for (int i = 0; i < 32; i++) {
        x[i + 1] += x[i] >> 8;
        r[i] = (uint8_t)(x[i] & 255);
    }
}

static void reduce(uint8_t *r)
{
    int64_t x[64];
    for (int i = 0; i < 64; i++) {
        x[i] = (int64_t)r[i];
    }
    for (int i = 0; i < 64; i++) {
        r[i] = 0;
    }
    modL(r, x);
}

/* the 255-bit y of an encoding is < p = 2^255 - 19 (RFC 8032 5.1.3 step 1: a non-canonical y is a decoding failure) */
static bool y_canonical(const uint8_t p[32])
{
    if ((p[31] & 0x7Fu) != 0x7Fu) {
        return true;
    }
    for (int i = 30; i >= 1; i--) {
        if (p[i] != 0xFFu) {
            return true;
        }
    }
    return p[0] < 0xEDu;
}

/* canonical encodings of the 8 points of small order (identity, order 2, 4, 8), the blocklist libsodium also applies to R */
static const uint8_t k_small_order[8][32] = {
    { 0x01 },                                                                                    /* identity */
    { 0xEC, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
      0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F },  /* y = -1, order 2 */
    { 0x00 },                                                                                    /* y = 0, order 4 */
    { 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80 },
    { 0x26, 0xE8, 0x95, 0x8F, 0xC2, 0xB2, 0x27, 0xB0, 0x45, 0xC3, 0xF4, 0x89, 0xF2, 0xEF, 0x98, 0xF0,
      0xD5, 0xDF, 0xAC, 0x05, 0xD3, 0xC6, 0x33, 0x39, 0xB1, 0x38, 0x02, 0x88, 0x6D, 0x53, 0xFC, 0x05 },  /* order 8 */
    { 0x26, 0xE8, 0x95, 0x8F, 0xC2, 0xB2, 0x27, 0xB0, 0x45, 0xC3, 0xF4, 0x89, 0xF2, 0xEF, 0x98, 0xF0,
      0xD5, 0xDF, 0xAC, 0x05, 0xD3, 0xC6, 0x33, 0x39, 0xB1, 0x38, 0x02, 0x88, 0x6D, 0x53, 0xFC, 0x85 },
    { 0xC7, 0x17, 0x6A, 0x70, 0x3D, 0x4D, 0xD8, 0x4F, 0xBA, 0x3C, 0x0B, 0x76, 0x0D, 0x10, 0x67, 0x0F,
      0x2A, 0x20, 0x53, 0xFA, 0x2C, 0x39, 0xCC, 0xC6, 0x4E, 0xC7, 0xFD, 0x77, 0x92, 0xAC, 0x03, 0x7A },
    { 0xC7, 0x17, 0x6A, 0x70, 0x3D, 0x4D, 0xD8, 0x4F, 0xBA, 0x3C, 0x0B, 0x76, 0x0D, 0x10, 0x67, 0x0F,
      0x2A, 0x20, 0x53, 0xFA, 0x2C, 0x39, 0xCC, 0xC6, 0x4E, 0xC7, 0xFD, 0x77, 0x92, 0xAC, 0x03, 0xFA },
};

static bool small_order_encoding(const uint8_t p[32])
{
    for (unsigned i = 0; i < 8u; i++) {
        if (!bytes_neq32(p, k_small_order[i])) {
            return true;
        }
    }
    return false;
}

/* [8]P is the neutral element (X = 0, Y = Z): P has small order (cofactor 8) */
static bool point_small_order(gf p[4])
{
    gf q[4];
    for (int i = 0; i < 4; i++) {
        set25519(q[i], p[i]);
    }
    padd(q, q);
    padd(q, q);
    padd(q, q);
    return !neq25519(q[0], gf0) && !neq25519(q[1], q[2]);
}

/* decodes -A (the negated point), as TweetNaCl does, so the check is [S]B + [h](-A) == R */
static int unpackneg(gf r[4], const uint8_t p[32])
{
    gf t, chk, num, den, den2, den4, den6;
    set25519(r[2], gf1);
    unpack25519(r[1], p);
    fS(num, r[1]);
    fM(den, num, D);
    fZ(num, num, r[2]);
    fA(den, r[2], den);
    fS(den2, den);
    fS(den4, den2);
    fM(den6, den4, den2);
    fM(t, den6, num);
    fM(t, t, den);
    pow2523(t, t);
    fM(t, t, num);
    fM(t, t, den);
    fM(t, t, den);
    fM(r[0], t, den);
    fS(chk, r[0]);
    fM(chk, chk, den);
    if (neq25519(chk, num)) {
        fM(r[0], r[0], I);
    }
    fS(chk, r[0]);
    fM(chk, chk, den);
    if (neq25519(chk, num)) {
        return -1;
    }
    if (!neq25519(r[0], gf0) && (p[31] >> 7) != 0u) {
        return -1;                                        /* x = 0 with the sign bit set: RFC 8032 5.1.3 step 4 */
    }
    if (par25519(r[0]) == (p[31] >> 7)) {
        fZ(r[0], gf0, r[0]);
    }
    fM(r[3], r[0], r[1]);
    return 0;
}

/* S < L (little-endian compare), RFC 8032 5.1.7 */
static bool scalar_canonical(const uint8_t s[32])
{
    for (int i = 31; i >= 0; i--) {
        if ((int64_t)s[i] < Lb[i]) {
            return true;
        }
        if ((int64_t)s[i] > Lb[i]) {
            return false;
        }
    }
    return false;                                         /* S == L */
}

/* A decodes (canonically) to a point that is not of small order */
static bool pub_decode(gf q[4], const uint8_t pub[32])
{
    if (!y_canonical(pub) || unpackneg(q, pub) != 0) {
        return false;
    }
    return !point_small_order(q);
}

bool cn_ed25519_pubkey_ok(const uint8_t pub[CN_ED25519_PUB_LEN])
{
    gf q[4];
    return pub != NULL && pub_decode(q, pub);
}

bool cn_ed25519_verify(const uint8_t sig[CN_ED25519_SIG_LEN], const uint8_t *msg, size_t len,
                       const uint8_t pub[CN_ED25519_PUB_LEN])
{
    if (sig == NULL || pub == NULL || (msg == NULL && len != 0u)) {
        return false;
    }
    if (!scalar_canonical(&sig[32])) {
        return false;
    }
    if (!y_canonical(sig) || small_order_encoding(sig)) {
        return false;                                     /* R: canonical and not of small order */
    }
    gf p[4], q[4];
    if (!pub_decode(q, pub)) {
        return false;                                     /* A: canonical, on the curve, not of small order */
    }
    uint8_t h[64];
    cn_sha512_t hc;
    cn_sha512_init(&hc);
    cn_sha512_update(&hc, sig, 32);                       /* R */
    cn_sha512_update(&hc, pub, 32);                       /* A */
    if (len != 0u) {
        cn_sha512_update(&hc, msg, len);                  /* M */
    }
    cn_sha512_final(&hc, h);
    reduce(h);
    scalarmult(p, q, h);
    scalarbase(q, &sig[32]);
    padd(p, q);
    uint8_t t[32];
    ppack(t, p);
    return !bytes_neq32(sig, t);
}
