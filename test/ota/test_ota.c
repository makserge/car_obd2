/* SPDX-License-Identifier: Apache-2.0
 * Host tests of the portable OTA core (components/cn_ota): crypto known answers, header parsing (negative cases and a
 * mutation fuzz), signature / key slots / rotation, anti-rollback, tx_enabled refusal, interlocks, chunk handling,
 * resume, timeouts, power loss at every flash byte against the bootloader model (sim_boot.c), rollback and self-test.
 * Vectors: test/ota/vectors/ (.hex files), written by tools/ota_sign.py with the PUBLIC TEST KEYS (never production keys).
 * Extra mode for the PC-tool round trip (scripts/test_ota.sh):  cn_ota_tests --pkg <package> <pubkey-hex> <key-id>
 * runs a package file through the full BEGIN / chunks / FINISH path and exits 0 only if it is accepted. */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cn_ed25519.h"
#include "cn_ota.h"
#include "cn_sha2.h"
#include "cn_test.h"
#include "sim_boot.h"

#ifndef CN_OTA_VEC_DIR
#define CN_OTA_VEC_DIR "test/ota/vectors"
#endif

/* ================================================================ helpers */

#define MAXPKG 12000u

static size_t load_hex(const char *name, uint8_t *out, size_t max)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", CN_OTA_VEC_DIR, name);
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return 0;
    }
    size_t n = 0;
    char line[256];
    while (fgets(line, sizeof line, f) != NULL) {
        if (line[0] == '#') {
            continue;
        }
        for (size_t i = 0; line[i] != '\0' && line[i + 1] != '\0'; i += 2) {
            if (line[i] == '\n' || line[i] == '\r') {
                break;
            }
            unsigned v;
            if (sscanf(&line[i], "%2x", &v) != 1 || n >= max) {
                fclose(f);
                return 0;
            }
            out[n++] = (uint8_t)v;
        }
    }
    fclose(f);
    return n;
}

static void hex2(const char *s, uint8_t *o, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        (void)sscanf(&s[2 * i], "%2x", &v);
        o[i] = (uint8_t)v;
    }
}

static cn_ota_key_t g_testkeys[2];
static bool g_keys_loaded;

static void load_keys(void)
{
    uint8_t b[66];
    if (load_hex("testkeys.hex", b, sizeof b) == 66u) {
        g_testkeys[0].key_id = b[0];
        memcpy(g_testkeys[0].pub, &b[1], 32);
        g_testkeys[1].key_id = b[33];
        memcpy(g_testkeys[1].pub, &b[34], 32);
        g_keys_loaded = true;
    }
}

typedef struct {
    uint8_t buf[MAXPKG];
    size_t len;
} pkg_t;

static pkg_t P;                      /* the current package */

static bool load_pkg(const char *name)
{
    P.len = load_hex(name, P.buf, sizeof P.buf);
    return P.len > CN_OTA_HDR_LEN + CN_OTA_SIG_LEN;
}

static const uint8_t *pkg_image(void)
{
    return &P.buf[CN_OTA_HDR_LEN];
}

static uint32_t pkg_image_len(void)
{
    return (uint32_t)(P.len - CN_OTA_HDR_LEN - CN_OTA_SIG_LEN);
}

/* round-3 L5: the device refuses a header whose MOCK flag differs from its own build. The host tests use packages of both
 * kinds with one setup, so by default the simulated build follows the loaded package; the mock-policy tests switch it off. */
static bool g_mock_auto = true;

static void begin_msg(uint8_t m[CN_OTA_BEGIN_LEN])
{
    m[0] = CN_OTA_OP_BEGIN;
    memcpy(&m[1], P.buf, CN_OTA_HDR_LEN);
    memcpy(&m[1 + CN_OTA_HDR_LEN], &P.buf[P.len - CN_OTA_SIG_LEN], CN_OTA_SIG_LEN);
}

/* notification recorder */
#define NREC 64
static struct {
    uint8_t b[NREC][40];
    size_t n[NREC];
    int cnt;
} R;

static void rec_notify(void *ctx, const uint8_t *b, size_t n)
{
    (void)ctx;
    int i = R.cnt % NREC;
    memcpy(R.b[i], b, n > 40u ? 40u : n);
    R.n[i] = n;
    R.cnt++;
}

static const uint8_t *last_n(void)
{
    return R.cnt > 0 ? R.b[(R.cnt - 1) % NREC] : NULL;
}

static uint16_t u16at(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t u32at(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* last RESP: err (0xFFFF if the last notification is not a RESP) */
static uint16_t resp_err(void)
{
    const uint8_t *b = last_n();
    return (b != NULL && b[0] == CN_OTA_N_RESP) ? u16at(&b[2]) : 0xFFFFu;
}

/* fake flash writer with call counters (no bootloader model) */
static struct {
    int begin, write, finish, activate, abort;
    int fail_begin, fail_write_at, fail_finish, fail_activate;
    uint8_t img[MAXPKG];
    uint32_t len;
} F;

static int ff_begin(void *c, uint32_t n)
{
    (void)c;
    (void)n;
    F.begin++;
    F.len = 0;
    return F.fail_begin ? -1 : 0;
}

static int ff_write(void *c, uint32_t off, const uint8_t *d, size_t n)
{
    (void)c;
    F.write++;
    if (F.fail_write_at > 0 && F.write == F.fail_write_at) {
        return -1;
    }
    if (off != F.len || off + n > sizeof F.img) {
        return -1;
    }
    memcpy(&F.img[off], d, n);
    F.len += (uint32_t)n;
    return 0;
}

static int ff_finish(void *c)
{
    (void)c;
    F.finish++;
    return F.fail_finish ? -1 : 0;
}

static int ff_activate(void *c)
{
    (void)c;
    F.activate++;
    return F.fail_activate ? -1 : 0;
}

static void ff_abort(void *c)
{
    (void)c;
    F.abort++;
}

static cn_ota_t O;
static cn_ota_env_t E;
static uint32_t T;                   /* clock */
static const uint16_t MTU = 247;

static cn_ota_env_t env_good(void)
{
    cn_ota_env_t e;
    memset(&e, 0, sizeof e);
    e.link_connected = true;
    e.link_secure = true;
    e.core_asleep = true;
    e.bus_quiet_ms = 120000;
    e.v12_valid = true;
    e.v12_mv = 12400;
    return e;
}

static void setup_keys(const cn_ota_key_t *keys, uint32_t running, uint32_t min, cn_ota_flash_t fl)
{
    memset(&R, 0, sizeof R);
    cn_ota_cfg_t c;
    memset(&c, 0, sizeof c);
    c.keys = keys;
    c.board_id = CN_OTA_BOARD_WICAN_S3_V300;
    c.running_version = running;
    c.min_version = min;
    c.mock_build = g_mock_auto && P.len > 28u && (P.buf[24] & CN_OTA_FLAG_MOCK) != 0u;
    c.flash = fl;
    c.notify = rec_notify;
    cn_ota_init(&O, &c);
    E = env_good();
    T = 1000;
}

static cn_ota_flash_t fake_flash(void)
{
    memset(&F, 0, sizeof F);
    cn_ota_flash_t f = { NULL, ff_begin, ff_write, ff_finish, ff_activate, ff_abort };
    return f;
}

static void setup(uint32_t running, uint32_t min)
{
    if (!g_keys_loaded) {
        load_keys();
    }
    setup_keys(g_testkeys, running, min, fake_flash());
    cn_ota_open_window(&O, T, CN_OTA_WINDOW_MS);
}

static void ctl1(uint8_t op)
{
    uint8_t b = op;
    cn_ota_on_control(&O, &b, 1, &E, MTU, T);
}

static uint16_t do_begin(void)
{
    uint8_t m[CN_OTA_BEGIN_LEN];
    begin_msg(m);
    if (g_mock_auto) {
        O.cfg.mock_build = (m[1 + 24] & CN_OTA_FLAG_MOCK) != 0u;
    }
    cn_ota_on_control(&O, m, sizeof m, &E, MTU, T);
    return resp_err();
}

static void chunk(uint16_t seq, uint32_t off, const uint8_t *d, size_t n, bool bad_crc)
{
    uint8_t b[CN_OTA_CHUNK_PREFIX + 300];
    b[0] = (uint8_t)seq;
    b[1] = (uint8_t)(seq >> 8);
    for (int i = 0; i < 4; i++) {
        b[2 + i] = (uint8_t)(off >> (8 * i));
    }
    uint32_t c = cn_ota_crc32(d, n) ^ (bad_crc ? 1u : 0u);
    for (int i = 0; i < 4; i++) {
        b[6 + i] = (uint8_t)(c >> (8 * i));
    }
    memcpy(&b[CN_OTA_CHUNK_PREFIX], d, n);
    cn_ota_on_data(&O, b, CN_OTA_CHUNK_PREFIX + n, &E, T);
}

/* streams the image from O.next_offset in chunks of cs bytes (optionally a modified image) */
static void stream(const uint8_t *img, uint32_t len, uint32_t cs)
{
    while (O.state == CN_OTA_ST_RECEIVING && O.next_offset < len) {
        uint32_t n = len - O.next_offset < cs ? len - O.next_offset : cs;
        chunk(O.next_seq, O.next_offset, &img[O.next_offset], n, false);
        T += 5;
    }
}

static int count_type(uint8_t type)
{
    int c = 0;
    for (int i = 0; i < R.cnt && i < NREC; i++) {
        if (R.b[i][0] == type) {
            c++;
        }
    }
    return c;
}

/* ================================================================ crypto */

static void t_sha256_vectors(void)
{
    uint8_t h[32], x[32];
    cn_sha256("", 0, h);
    hex2("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", x, 32);
    CN_ASSERT(memcmp(h, x, 32) == 0);
    cn_sha256("abc", 3, h);
    hex2("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", x, 32);
    CN_ASSERT(memcmp(h, x, 32) == 0);
    const char *m2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    cn_sha256(m2, strlen(m2), h);
    hex2("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", x, 32);
    CN_ASSERT(memcmp(h, x, 32) == 0);
    /* streaming in odd pieces equals one shot */
    static uint8_t big[3000];
    for (unsigned i = 0; i < sizeof big; i++) {
        big[i] = (uint8_t)(i * 13u + 5u);
    }
    uint8_t one[32], two[32];
    cn_sha256(big, sizeof big, one);
    cn_sha256_t c;
    cn_sha256_init(&c);
    size_t off = 0, step = 1;
    while (off < sizeof big) {
        size_t n = sizeof big - off < step ? sizeof big - off : step;
        cn_sha256_update(&c, &big[off], n);
        off += n;
        step = step * 3u % 97u + 1u;
    }
    cn_sha256_final(&c, two);
    CN_ASSERT(memcmp(one, two, 32) == 0);
}

static void t_sha256_million_a(void)
{
    uint8_t blk[1000], h[32], x[32];
    memset(blk, 'a', sizeof blk);
    cn_sha256_t c;
    cn_sha256_init(&c);
    for (int i = 0; i < 1000; i++) {
        cn_sha256_update(&c, blk, sizeof blk);
    }
    cn_sha256_final(&c, h);
    hex2("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", x, 32);
    CN_ASSERT(memcmp(h, x, 32) == 0);
}

static void t_sha512_vectors(void)
{
    uint8_t h[64], x[64];
    cn_sha512_t c;
    cn_sha512_init(&c);
    cn_sha512_update(&c, "abc", 3);
    cn_sha512_final(&c, h);
    hex2("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd"
         "454d4423643ce80e2a9ac94fa54ca49f", x, 64);
    CN_ASSERT(memcmp(h, x, 64) == 0);
    cn_sha512_init(&c);
    cn_sha512_final(&c, h);
    hex2("cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2877eec2f"
         "63b931bd47417a81a538327af927da3e", x, 64);
    CN_ASSERT(memcmp(h, x, 64) == 0);
}

static void t_crc32(void)
{
    CN_ASSERT_EQ(cn_ota_crc32((const uint8_t *)"123456789", 9), 0xCBF43926u);
    CN_ASSERT_EQ(cn_ota_crc32(NULL, 0), 0u);
}

static uint8_t RFC1_PK[32], RFC1_SIG[64];

static void rfc1(void)
{
    hex2("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", RFC1_PK, 32);
    hex2("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f05"
         "95bbe24655141438e7a100b", RFC1_SIG, 64);
}

static void t_ed25519_rfc8032(void)
{
    rfc1();
    CN_ASSERT(cn_ed25519_verify(RFC1_SIG, NULL, 0, RFC1_PK));
    uint8_t m = 0x72;
    CN_ASSERT(!cn_ed25519_verify(RFC1_SIG, &m, 1, RFC1_PK));             /* other message */
    for (int i = 0; i < 64; i += 7) {                                      /* any flipped signature bit */
        uint8_t s[64];
        memcpy(s, RFC1_SIG, 64);
        s[i] ^= (uint8_t)(1u << (i % 8));
        CN_ASSERT(!cn_ed25519_verify(s, NULL, 0, RFC1_PK));
    }
    uint8_t pk[32];
    memcpy(pk, RFC1_PK, 32);
    pk[3] ^= 0x10;
    CN_ASSERT(!cn_ed25519_verify(RFC1_SIG, NULL, 0, pk));
    CN_ASSERT(!cn_ed25519_verify(NULL, NULL, 0, RFC1_PK));
}

/* RFC 8032 section 7.1 tests 2, 3 and "SHA(abc)" (test 1 is above; the 1023-byte test 1024 message is not reproduced here,
 * the OpenSSL cross-check vectors cover long messages). Public keys and signatures as published in the RFC; regenerated
 * with tools/ota_sign.py and OpenSSL 3 from the RFC seeds, all three agree. */
static void t_ed25519_rfc8032_more(void)
{
    static const char *const V[][3] = {
        { "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
          "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
          "72" },
        { "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
          "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
          "af82" },
        { "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
          "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b58909351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704",
          "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f" },
    };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) {
        uint8_t pk[32], sig[64], m[64];
        size_t n = strlen(V[i][2]) / 2u;
        hex2(V[i][0], pk, 32);
        hex2(V[i][1], sig, 64);
        hex2(V[i][2], m, n);
        CN_ASSERT(cn_ed25519_pubkey_ok(pk));
        CN_ASSERT(cn_ed25519_verify(sig, m, n, pk));
        m[n - 1u] ^= 0x01u;
        CN_ASSERT(!cn_ed25519_verify(sig, m, n, pk));
        m[n - 1u] ^= 0x01u;
        sig[63] ^= 0x01u;
        CN_ASSERT(!cn_ed25519_verify(sig, m, n, pk));
    }
}

static void t_ed25519_s_not_canonical(void)
{
    rfc1();
    /* S + L is the same scalar mod L: valid in TweetNaCl, refused here (RFC 8032 5.1.7) */
    static const uint8_t L[32] = { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9,
                                   0xde, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10 };
    uint8_t s[64];
    memcpy(s, RFC1_SIG, 64);
    unsigned carry = 0;
    for (int i = 0; i < 32; i++) {
        unsigned v = (unsigned)s[32 + i] + L[i] + carry;
        s[32 + i] = (uint8_t)v;
        carry = v >> 8;
    }
    CN_ASSERT(!cn_ed25519_verify(s, NULL, 0, RFC1_PK));
    memcpy(&s[32], L, 32);
    CN_ASSERT(!cn_ed25519_verify(s, NULL, 0, RFC1_PK));
}

static void t_ed25519_bad_point(void)
{
    rfc1();
    uint8_t pk[32];
    /* y = 2 is not on the curve (x^2 has no root): decoding must fail, never "verify" */
    memset(pk, 0, 32);
    pk[0] = 2;
    CN_ASSERT(!cn_ed25519_verify(RFC1_SIG, NULL, 0, pk));
    memset(pk, 0xFF, 32);
    CN_ASSERT(!cn_ed25519_verify(RFC1_SIG, NULL, 0, pk));
}

/* ================================================================ header */

static void t_contract_vector_parse(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    CN_ASSERT_EQ(P.len, 256);
    cn_ota_hdr_t h;
    CN_ASSERT(cn_ota_hdr_parse(P.buf, P.len, &h));
    CN_ASSERT(memcmp(P.buf, "CNOTAHDR", 8) == 0);
    CN_ASSERT_EQ(h.format_version, 1);
    CN_ASSERT_EQ(h.header_len, 128);
    CN_ASSERT_EQ(h.board_id, 1);
    CN_ASSERT_EQ(h.fw_version, 2);
    CN_ASSERT_EQ(h.image_len, 64);
    CN_ASSERT_EQ(h.flags, 0);
    CN_ASSERT_EQ(h.key_id, 0xF1);
    CN_ASSERT_EQ(h.sig_alg, 1);
    CN_ASSERT(strcmp(h.version_str, "0.2.0-test") == 0);
    uint8_t d[32];
    cn_sha256(pkg_image(), pkg_image_len(), d);
    CN_ASSERT(memcmp(d, h.sha256, 32) == 0);
    CN_ASSERT_EQ(cn_ota_hdr_check(&h, P.buf, 1, 1, 0), CN_OTA_OK);
    CN_ASSERT(g_keys_loaded || (load_keys(), g_keys_loaded));
    CN_ASSERT_EQ(cn_ota_sig_check(g_testkeys, 2, P.buf, &P.buf[P.len - 64]), CN_OTA_OK);
    cn_ota_fwinfo_t fi;
    CN_ASSERT(cn_ota_fwinfo_parse(pkg_image(), pkg_image_len(), &fi));
    CN_ASSERT_EQ(fi.board_id, 1);
    CN_ASSERT_EQ(fi.fw_version, 2);
    CN_ASSERT(strcmp(fi.version_str, "0.2.0-test") == 0);
    CN_ASSERT_EQ(cn_ota_crc32(pkg_image(), 64), cn_ota_crc32(pkg_image(), 64));
}

static uint16_t check_mut(void (*mut)(uint8_t *h))
{
    uint8_t raw[CN_OTA_HDR_LEN];
    memcpy(raw, P.buf, sizeof raw);
    mut(raw);
    cn_ota_hdr_t h;
    (void)cn_ota_hdr_parse(raw, sizeof raw, &h);
    return cn_ota_hdr_check(&h, raw, 1, 1, 0);
}

static void m_magic(uint8_t *h) { h[0] = 'X'; }
static void m_fmt(uint8_t *h) { h[8] = 2; }
static void m_hlen(uint8_t *h) { h[10] = 127; }
static void m_alg(uint8_t *h) { h[29] = 2; }
static void m_board(uint8_t *h) { h[12] = 2; }
static void m_len0(uint8_t *h) { memset(&h[20], 0, 4); }
static void m_len63(uint8_t *h) { h[20] = 63; h[21] = 0; h[22] = 0; h[23] = 0; }
static void m_lenbig(uint8_t *h) { h[20] = 1; h[21] = 0; h[22] = 0x10; h[23] = 0; }   /* 0x100001 */
static void m_lenmax(uint8_t *h) { memset(&h[20], 0xFF, 4); }
static void m_flag(uint8_t *h) { h[24] = 0x04; }
static void m_flaghi(uint8_t *h) { h[27] = 0x80; }
static void m_rsv0(uint8_t *h) { h[30] = 1; }
static void m_rsv(uint8_t *h) { h[127] = 1; }
static void m_vempty(uint8_t *h) { memset(&h[64], 0, 32); }
static void m_vctrl(uint8_t *h) { h[65] = 0x07; }
static void m_vnonul(uint8_t *h) { memset(&h[64], 'A', 32); }
static void m_vtail(uint8_t *h) { h[90] = 'Z'; }
static void m_tx(uint8_t *h) { h[24] = 0x01; }
static void m_txmock(uint8_t *h) { h[24] = 0x03; }

static void t_header_negative(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    CN_ASSERT_EQ(check_mut(m_magic), CN_OTA_ERR_HDR_MAGIC);
    CN_ASSERT_EQ(check_mut(m_fmt), CN_OTA_ERR_HDR_FORMAT);
    CN_ASSERT_EQ(check_mut(m_hlen), CN_OTA_ERR_HDR_FORMAT);
    CN_ASSERT_EQ(check_mut(m_alg), CN_OTA_ERR_HDR_FORMAT);
    CN_ASSERT_EQ(check_mut(m_board), CN_OTA_ERR_HDR_BOARD);
    CN_ASSERT_EQ(check_mut(m_len0), CN_OTA_ERR_HDR_SIZE);
    CN_ASSERT_EQ(check_mut(m_len63), CN_OTA_ERR_HDR_SIZE);
    CN_ASSERT_EQ(check_mut(m_lenbig), CN_OTA_ERR_HDR_SIZE);
    CN_ASSERT_EQ(check_mut(m_lenmax), CN_OTA_ERR_HDR_SIZE);
    CN_ASSERT_EQ(check_mut(m_flag), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_flaghi), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_rsv0), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_rsv), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_vempty), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_vctrl), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_vnonul), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_vtail), CN_OTA_ERR_HDR_FIELDS);
    CN_ASSERT_EQ(check_mut(m_tx), CN_OTA_ERR_TX_ENABLED);
    CN_ASSERT_EQ(check_mut(m_txmock), CN_OTA_ERR_TX_ENABLED);
}

static void t_header_truncated(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    cn_ota_hdr_t h;
    for (size_t n = 0; n < CN_OTA_HDR_LEN; n++) {
        CN_ASSERT(!cn_ota_hdr_parse(P.buf, n, &h));
    }
    CN_ASSERT(!cn_ota_hdr_parse(NULL, 128, &h));
    /* every BEGIN length but 193 is malformed at ATT level, and the core answers BAD_LENGTH if called anyway */
    uint8_t m[CN_OTA_BEGIN_LEN + 1];
    begin_msg(m);
    m[CN_OTA_BEGIN_LEN] = 0;
    for (size_t n = 1; n <= CN_OTA_BEGIN_LEN + 1u; n++) {
        CN_ASSERT_EQ(cn_ota_ctl_wellformed(m, n), n == CN_OTA_BEGIN_LEN ? 0 : CN_OTA_ATT_MALFORMED);
    }
    CN_ASSERT_EQ(cn_ota_ctl_wellformed(m, 0), CN_OTA_ATT_MALFORMED);
    setup(1, 0);
    for (size_t n = 1; n < CN_OTA_BEGIN_LEN; n += 17) {
        cn_ota_on_control(&O, m, n, &E, MTU, T);
        CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BAD_LENGTH);
    }
    CN_ASSERT_EQ(F.begin, 0);
    /* MTU too small for BEGIN */
    cn_ota_on_control(&O, m, CN_OTA_BEGIN_LEN, &E, 185, T);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BAD_LENGTH);
    uint8_t bad[2] = { 0x09, 0 };
    CN_ASSERT_EQ(cn_ota_ctl_wellformed(bad, 1), CN_OTA_ATT_MALFORMED);
    cn_ota_on_control(&O, bad, 1, &E, MTU, T);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BAD_OPCODE);
    bad[0] = CN_OTA_OP_FINISH;
    CN_ASSERT_EQ(cn_ota_ctl_wellformed(bad, 2), CN_OTA_ATT_MALFORMED);
}

/* fuzz: 3000 random mutations of the 193-byte BEGIN (1..4 bytes each; about 1 in 8 also hits the signature, which costs a
 * full Ed25519 verification). None may open the flash. */
static void t_header_fuzz(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    setup(1, 0);
    uint8_t base[CN_OTA_BEGIN_LEN];
    begin_msg(base);
    uint32_t s = 0x12345678u;
    int opened = 0;
    for (int it = 0; it < 3000; it++) {
        uint8_t m[CN_OTA_BEGIN_LEN];
        memcpy(m, base, sizeof m);
        int k = 1 + (int)(s % 4u);
        bool changed = false;
        for (int j = 0; j < k; j++) {
            s = s * 1103515245u + 12345u;
            unsigned pos = ((s >> 4) & 7u) == 0u ? 1u + (s >> 8) % (CN_OTA_BEGIN_LEN - 1u) : 1u + (s >> 8) % CN_OTA_HDR_LEN;
            s = s * 1103515245u + 12345u;
            uint8_t v = (uint8_t)(s >> 16);
            if (m[pos] != v) {
                changed = true;
            }
            m[pos] = v;
        }
        if (!changed) {
            continue;
        }
        int before = F.begin;
        cn_ota_on_control(&O, m, sizeof m, &E, MTU, T);
        if (F.begin != before) {
            opened++;
            ctl1(CN_OTA_OP_ABORT);
        }
        CN_ASSERT(resp_err() != CN_OTA_OK);
    }
    CN_ASSERT_EQ(opened, 0);
    /* and the unmodified one still opens */
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    CN_ASSERT_EQ(F.begin, 1);
}

/* ================================================================ signature, keys */

static void t_sig_modified_header_every_byte(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    for (unsigned i = 0; i < CN_OTA_HDR_LEN; i++) {
        uint8_t h[CN_OTA_HDR_LEN];
        memcpy(h, P.buf, sizeof h);
        h[i] ^= 0x01;
        CN_ASSERT(cn_ota_sig_check(g_testkeys, 2, h, &P.buf[P.len - 64]) != CN_OTA_OK);
    }
    uint8_t s[64];
    memcpy(s, &P.buf[P.len - 64], 64);
    s[63] ^= 0x01;
    CN_ASSERT_EQ(cn_ota_sig_check(g_testkeys, 2, P.buf, s), CN_OTA_ERR_SIGNATURE);
}

static void t_sig_wrong_key_and_unknown_id(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));               /* signed by key 1 (0xF1) */
    cn_ota_key_t k[2];
    memset(k, 0, sizeof k);
    k[0].key_id = 0xF1;                                /* right id, wrong key bytes (key 2's) */
    memcpy(k[0].pub, g_testkeys[1].pub, 32);
    CN_ASSERT_EQ(cn_ota_sig_check(k, 2, P.buf, &P.buf[P.len - 64]), CN_OTA_ERR_SIGNATURE);
    k[0] = g_testkeys[1];                              /* only key 2 present */
    CN_ASSERT_EQ(cn_ota_sig_check(k, 2, P.buf, &P.buf[P.len - 64]), CN_OTA_ERR_KEY_UNKNOWN);
    /* id 0 never matches an empty slot */
    memset(k, 0, sizeof k);
    uint8_t h[CN_OTA_HDR_LEN];
    memcpy(h, P.buf, sizeof h);
    h[28] = 0;
    CN_ASSERT_EQ(cn_ota_sig_check(k, 2, h, &P.buf[P.len - 64]), CN_OTA_ERR_KEY_UNKNOWN);
}

static void t_sig_key_slot_rotation(void)
{
    /* stage 1: only key 1 -> tiny (key 1) ok, big (key 2) unknown */
    cn_ota_key_t only1[2] = { g_testkeys[0], { 0, { 0 } } };
    cn_ota_key_t both[2] = { g_testkeys[0], g_testkeys[1] };
    cn_ota_key_t only2[2] = { { 0, { 0 } }, g_testkeys[1] };
    uint8_t tiny[MAXPKG], big[MAXPKG];
    size_t nt = load_hex("tiny_v1.hex", tiny, sizeof tiny), nb = load_hex("big_k2_v7.hex", big, sizeof big);
    CN_ASSERT(nt > 0 && nb > 0);
    CN_ASSERT_EQ(cn_ota_sig_check(only1, 2, tiny, &tiny[nt - 64]), CN_OTA_OK);
    CN_ASSERT_EQ(cn_ota_sig_check(only1, 2, big, &big[nb - 64]), CN_OTA_ERR_KEY_UNKNOWN);
    /* stage 2: rotation firmware has both slots */
    CN_ASSERT_EQ(cn_ota_sig_check(both, 2, tiny, &tiny[nt - 64]), CN_OTA_OK);
    CN_ASSERT_EQ(cn_ota_sig_check(both, 2, big, &big[nb - 64]), CN_OTA_OK);
    /* stage 3: old key removed */
    CN_ASSERT_EQ(cn_ota_sig_check(only2, 2, tiny, &tiny[nt - 64]), CN_OTA_ERR_KEY_UNKNOWN);
    CN_ASSERT_EQ(cn_ota_sig_check(only2, 2, big, &big[nb - 64]), CN_OTA_OK);
    CN_ASSERT(cn_ota_keys_present(only2, 2));
    cn_ota_key_t none[2];
    memset(none, 0, sizeof none);
    CN_ASSERT(!cn_ota_keys_present(none, 2));
    CN_ASSERT(!cn_ota_keys_present(NULL, 2));
}

static void t_begin_no_keys(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    static const cn_ota_key_t none[2];
    setup_keys(none, 1, 0, fake_flash());
    cn_ota_open_window(&O, T, CN_OTA_WINDOW_MS);
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_NO_KEYS);
    CN_ASSERT_EQ(F.begin, 0);
}

static void t_begin_ok_and_info(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    setup(1, 0);
    uint8_t info[CN_OTA_INFO_LEN];
    cn_ota_info(&O, &E, T, info);
    CN_ASSERT_EQ(info[0], 1);
    CN_ASSERT_EQ(info[1] & CN_OTA_IF_WINDOW_OPEN, CN_OTA_IF_WINDOW_OPEN);
    CN_ASSERT_EQ(info[1] & CN_OTA_IF_KEYS, CN_OTA_IF_KEYS);
    CN_ASSERT_EQ(info[1] & CN_OTA_IF_INTERLOCK_OK, CN_OTA_IF_INTERLOCK_OK);
    CN_ASSERT_EQ(info[1] & CN_OTA_IF_SESSION, 0);
    CN_ASSERT_EQ(info[2], CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(u16at(&info[6]), CN_OTA_WINDOW_MS / 1000u);
    CN_ASSERT_EQ(u32at(&info[8]), 1);
    CN_ASSERT_EQ(u32at(&info[12]), 1);
    CN_ASSERT_EQ(info[24], 0xF1);
    CN_ASSERT_EQ(info[25], 0xF2);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    const uint8_t *r = last_n();
    CN_ASSERT_EQ(r[1], CN_OTA_OP_BEGIN);
    CN_ASSERT_EQ(r[4], CN_OTA_ST_RECEIVING);
    CN_ASSERT_EQ(u32at(&r[6]), 0);
    CN_ASSERT_EQ(u16at(&r[12]), CN_OTA_CHUNK_MAX);           /* MTU 247 */
    CN_ASSERT_EQ(u16at(&r[14]), CN_OTA_WINDOW_BYTES);
    CN_ASSERT_EQ(F.begin, 1);
    ctl1(CN_OTA_OP_STATUS);
    r = last_n();
    CN_ASSERT_EQ(r[0], CN_OTA_N_STATUS);
    CN_ASSERT_EQ(r[1 + 1] & CN_OTA_IF_SESSION, CN_OTA_IF_SESSION);
    CN_ASSERT_EQ(r[1 + 2], CN_OTA_ST_RECEIVING);
    CN_ASSERT_EQ(u16at(&r[1 + 26]), 0);                        /* next_seq (CONTRACT v2) */
    uint8_t c0[1] = { 0x5A };
    chunk(0, 0, c0, 0, false);                                 /* (empty payload: NAK, nothing accepted) */
    chunk(0, 0, pkg_image(), 10, false);
    ctl1(CN_OTA_OP_STATUS);
    CN_ASSERT_EQ(u32at(&last_n()[1 + 20]), 10);
    CN_ASSERT_EQ(u16at(&last_n()[1 + 26]), 1);
}

/* ================================================================ anti-rollback, tx */

static void t_anti_rollback(void)
{
    CN_ASSERT(cn_ota_version_allowed(2, 1, 0));
    CN_ASSERT(!cn_ota_version_allowed(2, 2, 0));       /* same version as running */
    CN_ASSERT(!cn_ota_version_allowed(2, 3, 0));       /* downgrade */
    CN_ASSERT(!cn_ota_version_allowed(2, 1, 2));       /* at the stored floor */
    CN_ASSERT(!cn_ota_version_allowed(2, 1, 5));
    CN_ASSERT(cn_ota_version_allowed(6, 1, 5));
    CN_ASSERT_EQ(cn_ota_min_after_confirm(5, 7), 7);
    CN_ASSERT_EQ(cn_ota_min_after_confirm(7, 5), 7);   /* never lowered (rollback to an older image) */
    CN_ASSERT(load_pkg("tiny_v1.hex"));                /* version 2 */
    setup(2, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_DOWNGRADE);
    setup(1, 2);
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_DOWNGRADE);
    setup(3, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_DOWNGRADE);
    CN_ASSERT_EQ(F.begin, 0);
    setup(1, 1);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
}

static void t_tx_enabled_refused(void)
{
    CN_ASSERT(load_pkg("tx_v9.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_TX_ENABLED);   /* before the signature, before flash */
    CN_ASSERT_EQ(F.begin, 0);
    /* the signature itself is valid: only the flag refuses it */
    CN_ASSERT_EQ(cn_ota_sig_check(g_testkeys, 2, P.buf, &P.buf[P.len - 64]), CN_OTA_OK);
}

static void full_transfer_expect_finish(const char *vec, uint16_t want)
{
    CN_ASSERT(load_pkg(vec));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    stream(pkg_image(), pkg_image_len(), 200);
    CN_ASSERT_EQ(O.next_offset, pkg_image_len());
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), want);
    if (want != CN_OTA_OK) {
        CN_ASSERT_EQ(F.activate, 0);
        CN_ASSERT_EQ(F.abort, 1);
        CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    }
}

static void t_fwinfo_txbuilt_refused(void)
{
    full_transfer_expect_finish("fwi_txbuilt_v6.hex", CN_OTA_ERR_FWINFO);
}

static void t_fwinfo_missing_dup_mismatch(void)
{
    full_transfer_expect_finish("fwi_none_v3.hex", CN_OTA_ERR_FWINFO);
    full_transfer_expect_finish("fwi_dup_v4.hex", CN_OTA_ERR_FWINFO);
    full_transfer_expect_finish("fwi_ver_v5.hex", CN_OTA_ERR_FWINFO);
}

/* ================================================================ interlocks */

static uint16_t begin_with(cn_ota_env_t e)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    setup(1, 0);
    E = e;
    return do_begin();
}

static void t_interlocks_begin(void)
{
    cn_ota_env_t e = env_good();
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.link_secure = false;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_LINK_NOT_SECURE);
    /* 2026-12-04: a quiet bus, a sleeping core and V12 < 13 V are NOT required; only the adapter's own gate / polling blocks */
    e = env_good(); e.bus_quiet_ms = 0;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.bus_rate_1s = 40;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.car_awake = true;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.core_asleep = false;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.v12_mv = 14700; e.car_awake = true; e.core_asleep = false; e.bus_rate_1s = 40; e.bus_quiet_ms = 0;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);             /* the ID.3 running: 14.7 V, busy bus, awake core */
    e = env_good(); e.v12_mv = 13000;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.gate_open = true;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_BUS_ACTIVE);
    e = env_good(); e.polling = true;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_BUS_ACTIVE);
    e = env_good(); e.v12_mv = 14700; e.polling = true;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_BUS_ACTIVE);
    e = env_good(); e.v12_mv = CN_OTA_V12_MIN_MV - 1u;    /* floor = 12.0 V, the core's undervoltage level */
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
    e = env_good(); e.v12_mv = 11999;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
    e = env_good(); e.v12_mv = 12000;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.v12_mv = 12060;                     /* the ID.3 asleep (12.06 V) */
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.v12_mv = 12300;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.v12_mv = 5000;                    /* no car battery: bench */
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.v12_valid = false; e.v12_mv = 0;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    CN_ASSERT_EQ(F.begin, 1);                           /* only the last successful one in this setup */
}

static void t_ota_off_by_default(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    if (!g_keys_loaded) {
        load_keys();
    }
    setup_keys(g_testkeys, 1, 0, fake_flash());         /* no window opened */
    CN_ASSERT_EQ(O.state, CN_OTA_ST_DISABLED);
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_WINDOW_CLOSED);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_WINDOW_CLOSED);
    ctl1(CN_OTA_OP_ABORT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_WINDOW_CLOSED);
    ctl1(CN_OTA_OP_STATUS);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_STATUS);
    CN_ASSERT_EQ(last_n()[2] & CN_OTA_IF_WINDOW_OPEN, 0);
    CN_ASSERT_EQ(last_n()[2] & CN_OTA_IF_INTERLOCK_OK, 0);
    CN_ASSERT_EQ(F.begin, 0);
    uint8_t d[20] = { 0 };
    cn_ota_on_data(&O, d, sizeof d, &E, T);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_NAK);
    CN_ASSERT_EQ(F.write, 0);
}

static void t_window_from_boot(void)
{
    CN_ASSERT(cn_ota_window_from_boot(true, 2, false));
    CN_ASSERT(!cn_ota_window_from_boot(true, 1, false));
    CN_ASSERT(!cn_ota_window_from_boot(true, 0, true));        /* third cycle = re-pair gesture, not OTA */
    CN_ASSERT(!cn_ota_window_from_boot(true, 3, false));
    CN_ASSERT(!cn_ota_window_from_boot(false, 2, false));      /* sw / wdt / brownout / deep-sleep wake */
}

static void t_window_expiry_and_close_reasons(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    setup(1, 0);
    T += CN_OTA_WINDOW_MS - 1u;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(O.window_open);
    T += 1;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(!O.window_open);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_DISABLED);
    /* the adapter itself transmitting (gate open / polling) closes an idle window at once */
    setup(1, 0);
    E.gate_open = true;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(!O.window_open);
    setup(1, 0);
    E.polling = true;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(!O.window_open);
    CN_ASSERT_EQ(O.last_err, CN_OTA_ERR_BUS_ACTIVE);
    /* 2026-12-04: the car awake, foreign traffic, 14.1 V, a low V12 do NOT close the window (only gate / polling does) */
    setup(1, 0);
    E.car_awake = true; E.core_asleep = false; E.bus_rate_1s = 40; E.bus_quiet_ms = 0; E.v12_mv = 14100;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(O.window_open);
    setup(1, 0);
    E.v12_mv = 11000;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(O.window_open);
    /* foreign frames do not close it */
    setup(1, 0);
    E.bus_rate_1s = 1;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(O.window_open);
    /* zero-length window never opens */
    setup_keys(g_testkeys, 1, 0, fake_flash());
    cn_ota_open_window(&O, T, 0);
    CN_ASSERT(!O.window_open);
}

static void session_started(const char *vec)
{
    CN_ASSERT(load_pkg(vec));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    stream(pkg_image(), 1000, 200);                         /* part of it */
    CN_ASSERT_EQ(O.next_offset, 1000);
}

static void t_session_aborted_by_bus_activity(void)
{
    session_started("big_k2_v7.hex");
    E.polling = true;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_DISABLED);             /* window closed too */
    CN_ASSERT_EQ(F.abort, 1);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_EVENT);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_BUS_ACTIVE);
    /* also when the activity shows up between two ticks, at the next chunk */
    session_started("big_k2_v7.hex");
    E.gate_open = true;
    stream(pkg_image(), pkg_image_len(), 200);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(F.abort, 1);
    session_started("big_k2_v7.hex");
    E.v12_mv = 11990;                                      /* below 12.0 V: the session ends */
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_V12_LOW);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT_EQ(F.abort, 1);
    /* 2026-12-04: the car waking up (13.6 V, traffic, core awake) does NOT end a session */
    session_started("big_k2_v7.hex");
    E.v12_mv = 13600; E.car_awake = true; E.core_asleep = false; E.bus_rate_1s = 40; E.bus_quiet_ms = 0;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
    CN_ASSERT_EQ(F.abort, 0);
    E.v12_mv = 12000;                                      /* exactly 12.0 V is still fine */
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
}

static void t_second_session_refused(void)
{
    session_started("big_k2_v7.hex");
    uint8_t keep[MAXPKG];
    memcpy(keep, P.buf, P.len);
    size_t keepn = P.len;
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_BUSY);
    CN_ASSERT_EQ(F.begin, 1);
    CN_ASSERT_EQ(O.next_offset, 1000);                     /* the running session is untouched */
    /* ABORT, then the other package may start */
    ctl1(CN_OTA_OP_ABORT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(F.abort, 1);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(O.last_err, CN_OTA_ERR_ABORTED);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    CN_ASSERT_EQ(F.begin, 2);
    (void)keep;
    (void)keepn;
}

/* ================================================================ chunks */

static void t_full_transfer_acks_finish_reboot(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    stream(pkg_image(), pkg_image_len(), CN_OTA_CHUNK_MAX);
    CN_ASSERT_EQ(O.next_offset, 5064);
    CN_ASSERT_EQ(count_type(CN_OTA_N_ACK), 2);              /* crossing 4096, and the end */
    CN_ASSERT_EQ(count_type(CN_OTA_N_NAK), 0);
    CN_ASSERT_EQ(u32at(&last_n()[2]), 5064);
    CN_ASSERT(memcmp(F.img, pkg_image(), 5064) == 0);
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BAD_STATE);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
    CN_ASSERT_EQ(F.finish, 1);
    CN_ASSERT_EQ(F.activate, 1);
    CN_ASSERT_EQ(F.abort, 0);
    ctl1(CN_OTA_OP_ABORT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BAD_STATE);        /* already activated */
    CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + 10000u));
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS - 1u));
    CN_ASSERT(cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
    CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS + 1u));
    /* window close in READY keeps the activated image */
    cn_ota_close_window(&O, CN_OTA_ERR_WINDOW_CLOSED);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
}

static void t_chunk_gap_dup_seq_crc_len(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    const uint8_t *im = pkg_image();
    chunk(0, 0, im, 100, false);
    CN_ASSERT_EQ(O.next_offset, 100);
    /* gap: offset 200 while 100 is expected */
    chunk(2, 200, &im[200], 100, false);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_NAK);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_GAP);
    CN_ASSERT_EQ(u32at(&last_n()[4]), 100);
    CN_ASSERT_EQ(u16at(&last_n()[8]), 1);
    /* duplicate: silently dropped */
    int before = R.cnt;
    chunk(0, 0, im, 100, false);
    CN_ASSERT_EQ(R.cnt, before);
    CN_ASSERT_EQ(O.next_offset, 100);
    CN_ASSERT_EQ(O.n_dup, 1);
    /* wrong seq at the right offset (after the hold-off) */
    T += CN_OTA_NAK_HOLDOFF_MS;
    chunk(7, 100, &im[100], 100, false);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_SEQ);
    T += CN_OTA_NAK_HOLDOFF_MS;
    chunk(1, 100, &im[100], 100, true);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_CRC);
    CN_ASSERT_EQ(O.next_offset, 100);
    T += CN_OTA_NAK_HOLDOFF_MS;
    uint8_t shortw[10] = { 0 };
    cn_ota_on_data(&O, shortw, sizeof shortw, &E, T);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_LEN);
    T += CN_OTA_NAK_HOLDOFF_MS;
    chunk(1, 100, &im[100], CN_OTA_CHUNK_MAX + 1u, false);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_LEN);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);            /* none of these is fatal */
    /* the right chunk continues */
    chunk(1, 100, &im[100], 100, false);
    CN_ASSERT_EQ(O.next_offset, 200);
    stream(im, pkg_image_len(), 150);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT(memcmp(F.img, im, pkg_image_len()) == 0);
}

static void t_chunk_out_of_order_window(void)
{
    /* a phone that sends a whole window with one chunk lost: NAK once, then resends from the expected offset */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    const uint8_t *im = pkg_image();
    uint32_t cs = 200;
    for (uint32_t k = 0; k < 10; k++) {
        if (k == 3) {
            continue;                                      /* lost */
        }
        chunk((uint16_t)k, k * cs, &im[k * cs], cs, false);
    }
    CN_ASSERT_EQ(O.next_offset, 600);
    CN_ASSERT_EQ(count_type(CN_OTA_N_NAK), 1);             /* hold-off: one NAK for the burst */
    stream(im, pkg_image_len(), cs);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    /* reverse order: everything but the first is a gap until the first arrives */
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    for (int k = 4; k >= 0; k--) {
        chunk((uint16_t)k, (uint32_t)k * cs, &im[(uint32_t)k * cs], cs, false);
    }
    CN_ASSERT_EQ(O.next_offset, 200);
    T += CN_OTA_NAK_HOLDOFF_MS;
    stream(im, pkg_image_len(), cs);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
}

static void t_nak_holdoff(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    const uint8_t *im = pkg_image();
    chunk(5, 1000, &im[1000], 100, false);
    chunk(6, 1100, &im[1100], 100, false);
    CN_ASSERT_EQ(count_type(CN_OTA_N_NAK), 1);
    T += CN_OTA_NAK_HOLDOFF_MS - 1u;
    chunk(6, 1100, &im[1100], 100, false);
    CN_ASSERT_EQ(count_type(CN_OTA_N_NAK), 1);
    T += 1;
    chunk(6, 1100, &im[1100], 100, false);
    CN_ASSERT_EQ(count_type(CN_OTA_N_NAK), 2);
}

static void t_chunk_oversize_fatal(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    uint8_t d[100];
    memset(d, 0, sizeof d);
    chunk(0, 0, d, 65, false);                             /* image is 64 bytes */
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_EVENT);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_OVERSIZE);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(F.abort, 1);
    CN_ASSERT_EQ(F.write, 0);
    /* offset overflow: 0xFFFFFFF0 + 100 must not wrap */
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    chunk(0, 0xFFFFFFF0u, d, 100, false);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_OVERSIZE);
}

static void t_modified_image_hash(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    uint8_t img[MAXPKG];
    memcpy(img, pkg_image(), pkg_image_len());
    img[4000] ^= 0x40;                                      /* chunk CRC is computed over the modified bytes */
    stream(img, pkg_image_len(), 200);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_HASH);
    CN_ASSERT_EQ(F.finish, 0);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT_EQ(F.abort, 1);
}

static void t_finish_early_and_flash_errors(void)
{
    session_started("big_k2_v7.hex");
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_INCOMPLETE);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);             /* kept */
    /* flash write failure */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    F.fail_write_at = 3;
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    stream(pkg_image(), pkg_image_len(), 200);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_FLASH);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    /* flash open failure */
    setup(1, 0);
    F.fail_begin = 1;
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_FLASH);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    /* image validation (esp_ota_end) failure, and boot switch failure */
    setup(1, 0);
    F.fail_finish = 1;
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    stream(pkg_image(), pkg_image_len(), 200);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_FLASH);
    CN_ASSERT_EQ(F.activate, 0);
    setup(1, 0);
    F.fail_activate = 1;
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    stream(pkg_image(), pkg_image_len(), 200);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_FLASH);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
}

static void t_resume_after_disconnect(void)
{
    session_started("big_k2_v7.hex");
    E.link_secure = false;
    E.link_connected = false;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_PAUSED);
    CN_ASSERT_EQ(F.abort, 0);
    T += 20000;                                             /* reconnect 20 s later */
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_PAUSED);
    E = env_good();
    uint8_t d[20] = { 0 };
    cn_ota_on_data(&O, d, sizeof d, &E, T);                 /* data before the resume BEGIN */
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_BAD_STATE);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
    CN_ASSERT_EQ(u32at(&last_n()[6]), 1000);                /* resume offset */
    CN_ASSERT_EQ(u16at(&last_n()[10]), 5);                  /* 5 chunks of 200 */
    CN_ASSERT_EQ(F.begin, 1);                               /* no new flash session, signature not re-run */
    CN_ASSERT_EQ(O.n_resumes, 1);
    stream(pkg_image(), pkg_image_len(), 200);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT(memcmp(F.img, pkg_image(), pkg_image_len()) == 0);
}

static void t_resume_rules(void)
{
    /* resume needs the window and the interlocks */
    session_started("big_k2_v7.hex");
    E.link_secure = false;
    cn_ota_tick(&O, &E, T);
    E = env_good();
    E.polling = true;                                       /* only the adapter's own transmitting blocks (2026-12-04) */
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_PAUSED);
    /* a modified signature is a different BEGIN: BUSY, not a resume */
    E = env_good();
    uint8_t m[CN_OTA_BEGIN_LEN];
    begin_msg(m);
    m[CN_OTA_BEGIN_LEN - 1] ^= 1;
    cn_ota_on_control(&O, m, sizeof m, &E, MTU, T);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BUSY);
    /* idle timeout while paused */
    T += CN_OTA_IDLE_MS;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(O.last_err, CN_OTA_ERR_TIMEOUT_IDLE);
    CN_ASSERT_EQ(F.abort, 1);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);                    /* fresh session from 0 */
    CN_ASSERT_EQ(u32at(&last_n()[6]), 0);
    CN_ASSERT_EQ(F.begin, 2);
}

static void t_timeouts(void)
{
    session_started("big_k2_v7.hex");
    T = O.last_activity_ms + CN_OTA_IDLE_MS - 1u;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
    T += 1;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_TIMEOUT_IDLE);
    /* total: a trickle of chunks keeps it out of the idle timeout, the total still ends it */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    uint32_t start = T;
    while ((uint32_t)(T - start) < CN_OTA_SESSION_MAX_MS + 1000u && O.state == CN_OTA_ST_RECEIVING) {
        if (O.next_offset + 1u < pkg_image_len()) {
            chunk(O.next_seq, O.next_offset, &pkg_image()[O.next_offset], 1, false);
        }
        T += 1000;
        cn_ota_tick(&O, &E, T);
    }
    CN_ASSERT_EQ(O.last_err, CN_OTA_ERR_TIMEOUT_TOTAL);
    CN_ASSERT((uint32_t)(T - start) >= CN_OTA_SESSION_MAX_MS);
    CN_ASSERT_EQ(F.activate, 0);
}

static void t_window_closes_during_session(void)
{
    session_started("big_k2_v7.hex");
    T += CN_OTA_WINDOW_MS;
    stream(pkg_image(), pkg_image_len(), 200);              /* chunks after expiry, before the next tick */
    CN_ASSERT_EQ(O.state, CN_OTA_ST_DISABLED);
    CN_ASSERT_EQ(O.next_offset, 0);
    CN_ASSERT_EQ(F.abort, 1);
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_DISABLED);
    CN_ASSERT_EQ(F.activate, 0);
}

/* ================================================================ power loss + bootloader model */

static sim_t S;

/* one complete update attempt against the sim, power failing after `budget` flash bytes (-1 = never) */
static void sim_update(long budget)
{
    if (!g_keys_loaded) {
        load_keys();
    }
    setup_keys(g_testkeys, sim_running_version(&S), 0, sim_flash(&S));
    cn_ota_open_window(&O, T, CN_OTA_WINDOW_MS);
    S.budget = budget;
    if (do_begin() != CN_OTA_OK) {
        return;
    }
    stream(pkg_image(), pkg_image_len(), CN_OTA_CHUNK_MAX);
    if (O.state == CN_OTA_ST_RECEIVING) {
        ctl1(CN_OTA_OP_FINISH);
    }
}

static void t_power_loss_every_byte(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));                   /* version 7, 5064 bytes */
    /* total flash bytes of an uninterrupted update */
    sim_init(&S, 1);
    sim_update(-1);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
    long total = 0;
    {
        sim_t ref;
        sim_init(&ref, 1);
        S = ref;
        S.budget = 1L << 30;
        sim_update(1L << 30);
        total = (1L << 30) - S.budget;
    }
    CN_ASSERT(total > 5064);
    int news = 0, olds = 0;
    /* every budget in the first and last 300 flash bytes (BEGIN, first chunks, last chunks, FINISH, the otadata write),
     * and in between every chunk boundary (234 bytes) -1/0/+1 and every 97th byte */
    int runs = 0;
    for (long n = 0; n <= total + 2; n++) {
        long r = n % (long)CN_OTA_CHUNK_MAX;
        if (!(n < 300 || n > total - 300 || r <= 1 || r == (long)CN_OTA_CHUNK_MAX - 1 || n % 97 == 0)) {
            continue;
        }
        runs++;
        sim_init(&S, 1);
        sim_update(n);
        bool activated = O.state == CN_OTA_ST_READY;
        int slot = sim_reboot(&S);
        CN_ASSERT(S.slot[slot].complete);                    /* always a complete image */
        uint32_t v = sim_running_version(&S);
        CN_ASSERT(v == 1u || v == 7u);
        if (v == 7u) {
            news++;
            CN_ASSERT(activated || n >= total);
            CN_ASSERT(S.running_pending);                    /* on trial: rollback armed */
            /* a reset before the self-test confirmed it rolls back to the old image */
            int s2 = sim_reboot(&S);
            CN_ASSERT(S.slot[s2].complete);
            CN_ASSERT_EQ(sim_running_version(&S), 1);
        } else {
            olds++;
            CN_ASSERT_EQ(slot, SIM_FACTORY);
        }
    }
    CN_ASSERT(news >= 1);
    CN_ASSERT(olds >= 300);
    CN_ASSERT(runs >= 600);
}

static void t_power_loss_during_confirm_and_rollback(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    for (long n = 0; n <= 14; n++) {
        sim_init(&S, 1);
        sim_update(-1);
        CN_ASSERT_EQ(sim_reboot(&S), 0);
        CN_ASSERT(S.running_pending);
        S.budget = n;                                        /* power fails while the image confirms itself */
        sim_mark_valid(&S);
        int slot = sim_reboot(&S);
        CN_ASSERT(S.slot[slot].complete);
        uint32_t v = sim_running_version(&S);
        CN_ASSERT(v == 1u || v == 7u);
        if (n >= 13) {
            CN_ASSERT_EQ(v, 7);                              /* the confirmation completed */
            CN_ASSERT(!S.running_pending);
        }
    }
}

static void t_rollback_after_failed_selftest(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    sim_init(&S, 1);
    sim_update(-1);
    CN_ASSERT_EQ(sim_reboot(&S), 0);
    CN_ASSERT_EQ(sim_running_version(&S), 7);
    cn_ota_selftest_in_t in = { 90000, true, 900, true, 1u, false, false, 60000, true, true };   /* a CAN TX attempt */
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_FAIL);
    int slot = sim_mark_invalid_and_reboot(&S);
    CN_ASSERT_EQ(slot, SIM_FACTORY);
    CN_ASSERT_EQ(sim_running_version(&S), 1);
    /* the slot that failed stays refused on every later boot */
    CN_ASSERT_EQ(sim_reboot(&S), SIM_FACTORY);
}

static void t_confirm_then_second_update_uses_other_slot(void)
{
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    sim_init(&S, 1);
    sim_update(-1);
    CN_ASSERT_EQ(sim_reboot(&S), 0);
    sim_mark_valid(&S);
    CN_ASSERT_EQ(sim_reboot(&S), 0);                         /* confirmed: stays */
    CN_ASSERT(!S.running_pending);
    /* a second update (same package is a downgrade now) */
    sim_update(-1);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_DOWNGRADE);
    /* the running slot is never the write target: an interrupted update leaves ota_0 bootable */
    CN_ASSERT(load_pkg("tiny_v1.hex"));                      /* version 2 < 7: also refused */
    sim_update(-1);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_DOWNGRADE);
    CN_ASSERT_EQ(S.n_activate, 1);
    CN_ASSERT_EQ(sim_reboot(&S), 0);
}

static void t_selftest_eval(void)
{
    /* 2026-11-19 review M3: at least 60 s, and BLE must be really up (host synced AND advertising >= 30 s or a secure link
     * seen), not just "ble_gatt_start returned OK" */
    CN_ASSERT(CN_OTA_SELFTEST_MIN_MS >= 60000u && CN_OTA_SELFTEST_DEADLINE_MS > CN_OTA_SELFTEST_MIN_MS);
    cn_ota_selftest_in_t in = { 0, true, 0, true, 0, false, false, CN_OTA_SELFTEST_ADV_MS, false, true };
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_WAIT);
    in.uptime_ms = CN_OTA_SELFTEST_MIN_MS - 1u;
    in.owner_loops = CN_OTA_SELFTEST_MIN_LOOPS;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_WAIT);
    in.uptime_ms = CN_OTA_SELFTEST_MIN_MS;
    in.owner_loops = CN_OTA_SELFTEST_MIN_LOOPS - 1u;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_WAIT);
    in.owner_loops = CN_OTA_SELFTEST_MIN_LOOPS;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_PASS);
    in.ota_service_ok = false;                               /* v3.1: OTA service not registered / Info unreadable */
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_WAIT);
    in.ota_service_ok = true;
    in.ble_adv_ms = CN_OTA_SELFTEST_ADV_MS - 1u;             /* advertising too short, no secure link yet */
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_WAIT);
    in.ble_secure_seen = true;                               /* the bonded phone connected securely */
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_PASS);
    in.ble_adv_ms = 0;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_PASS);
    in.ble_synced = false;                                   /* init returned OK but the host never synced */
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_WAIT);
    in.ble_adv_ms = 100000;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_WAIT);
    in.uptime_ms = CN_OTA_SELFTEST_DEADLINE_MS;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_FAIL);
    in.ble_synced = true;
    in.core_init_ok = false;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_FAIL);
    in.core_init_ok = true;
    in.uptime_ms = 70000;
    in.tx_built = true;                                      /* WP3: every image can transmit now; no longer gates PASS/FAIL (cn_ota.h) */
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_PASS);
    in.tx_built = false;
    in.can_normal_mode_seen = true;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_FAIL);
    in.can_normal_mode_seen = false;
    in.can_tx_attempts = 1;
    CN_ASSERT_EQ(cn_ota_selftest_eval(&in), CN_OTA_SELFTEST_FAIL);
    CN_ASSERT_EQ(cn_ota_selftest_eval(NULL), CN_OTA_SELFTEST_FAIL);
}

static void t_fwinfo_magic_not_in_core(void)
{
    /* the core keeps the magic inverted, so its own code can never be mistaken for a second fw-info record */
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    cn_ota_fwinfo_t fi;
    uint8_t rec[64];
    memcpy(rec, pkg_image(), 64);
    CN_ASSERT(cn_ota_fwinfo_parse(rec, 64, &fi));
    rec[15] ^= 1;
    CN_ASSERT(!cn_ota_fwinfo_parse(rec, 64, &fi));
    CN_ASSERT(!cn_ota_fwinfo_parse(rec, 63, &fi));
}

/* ================================================================ 2026-11-19 review: regression tests (CONTRACT v3) */

/* ---- M1: small-order / non-canonical public keys must never verify (reviewer's crypto.c, made permanent) */

static const char *const SMALL_A[] = {
    "0000000000000000000000000000000000000000000000000000000000000000",   /* y = 0, order 4 */
    "0000000000000000000000000000000000000000000000000000000000000080",   /* y = 0, other sign */
    "0100000000000000000000000000000000000000000000000000000000000000",   /* identity */
    "0100000000000000000000000000000000000000000000000000000000000080",   /* identity, x = 0 with sign bit */
    "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",   /* y = -1, order 2 */
    "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",   /* y = p (non-canonical 0) */
    "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",   /* y = p + 1 (non-canonical identity) */
    "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",   /* same, sign bit */
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",   /* order 8 */
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc85",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac03fa",
};
static const char *const SMALL_R[] = {
    "0100000000000000000000000000000000000000000000000000000000000000",
    "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "0000000000000000000000000000000000000000000000000000000000000080",
    "0000000000000000000000000000000000000000000000000000000000000000",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc85",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac03fa",
    "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
};
#define N_SMALL_A (sizeof SMALL_A / sizeof SMALL_A[0])
#define N_SMALL_R (sizeof SMALL_R / sizeof SMALL_R[0])

static void t_ed25519_small_order_keys_refused(void)
{
    /* the universal forgery of a small-order key: R small-order, S = 0. With the v2 verifier the reviewer found a
     * forged 128-byte message for each of the first four weak keys within 512 tries; none may verify now. */
    int accepted = 0;
    for (size_t ai = 0; ai < N_SMALL_A; ai++) {
        uint8_t pub[32];
        hex2(SMALL_A[ai], pub, 32);
        CN_ASSERT(!cn_ed25519_pubkey_ok(pub));
        for (uint32_t ctr = 0; ctr < 64u; ctr++) {
            uint8_t msg[128];
            memset(msg, 0x41, sizeof msg);
            memcpy(msg, &ctr, sizeof ctr);
            for (size_t ri = 0; ri < N_SMALL_R; ri++) {
                uint8_t sig[64];
                memset(sig, 0, sizeof sig);
                hex2(SMALL_R[ri], sig, 32);
                if (cn_ed25519_verify(sig, msg, sizeof msg, pub)) {
                    accepted++;
                }
            }
        }
    }
    CN_ASSERT_EQ(accepted, 0);
    /* non-canonical encodings (y + p) of points that are NOT of small order: only the y < p rule refuses them (y = 3, 18;
     * the canonical encodings of the same points decode). The "x = 0 with the sign bit" rule has no such witness: the only
     * points with x = 0 are the identity and the order-2 point, which the small-order rule refuses anyway. */
    static const char *const NONCANON[][2] = {
        { "0300000000000000000000000000000000000000000000000000000000000000",
          "f0ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f" },
        { "1200000000000000000000000000000000000000000000000000000000000080",
          "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff" },
    };
    for (size_t i = 0; i < sizeof NONCANON / sizeof NONCANON[0]; i++) {
        uint8_t c[32], nc[32];
        hex2(NONCANON[i][0], c, 32);
        hex2(NONCANON[i][1], nc, 32);
        CN_ASSERT(cn_ed25519_pubkey_ok(c));
        CN_ASSERT(!cn_ed25519_pubkey_ok(nc));
    }
    /* real keys decode */
    rfc1();
    CN_ASSERT(cn_ed25519_pubkey_ok(RFC1_PK));
    CN_ASSERT(cn_ed25519_pubkey_ok(g_testkeys[0].pub));
    CN_ASSERT(cn_ed25519_pubkey_ok(g_testkeys[1].pub));
    CN_ASSERT(!cn_ed25519_pubkey_ok(NULL));
    /* a valid signature with a small-order R substituted never verifies, nor S = 0 with a real key */
    for (size_t ri = 0; ri < N_SMALL_R; ri++) {
        uint8_t s[64];
        memcpy(s, RFC1_SIG, 64);
        hex2(SMALL_R[ri], s, 32);
        CN_ASSERT(!cn_ed25519_verify(s, NULL, 0, RFC1_PK));
        memset(&s[32], 0, 32);
        CN_ASSERT(!cn_ed25519_verify(s, NULL, 0, RFC1_PK));
    }
    /* end to end: a production table holding a weak key (id 1) refuses a forged BEGIN before flash is touched */
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    for (size_t ai = 0; ai < N_SMALL_A; ai++) {
        cn_ota_key_t weak[2];
        memset(weak, 0, sizeof weak);
        weak[0].key_id = 0xF1;                               /* the id the vector header names */
        hex2(SMALL_A[ai], weak[0].pub, 32);
        setup_keys(weak, 1, 0, fake_flash());
        cn_ota_open_window(&O, T, CN_OTA_WINDOW_MS);
        for (size_t ri = 0; ri < N_SMALL_R; ri++) {
            uint8_t m[CN_OTA_BEGIN_LEN];
            begin_msg(m);
            memset(&m[1 + CN_OTA_HDR_LEN], 0, CN_OTA_SIG_LEN);
            hex2(SMALL_R[ri], &m[1 + CN_OTA_HDR_LEN], 32);
            cn_ota_on_control(&O, m, sizeof m, &E, MTU, T);
            CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_SIGNATURE);
        }
        CN_ASSERT_EQ(F.begin, 0);
    }
}

/* ---- M1 / crypto: independent cross-check vectors (Python hashlib, OpenSSL 3), test/ota/gen_xcheck.py */

static void xc_msg(uint32_t n, uint8_t *out)
{
    uint32_t x = n * 2654435761u + 1u;
    if (x == 0u) {
        x = 1u;
    }
    for (uint32_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        out[i] = (uint8_t)(x & 0xFFu);
    }
}

static uint32_t xc_rand_state = 12345u;
static uint32_t xc_rand(void)
{
    xc_rand_state = xc_rand_state * 1103515245u + 12345u;
    return xc_rand_state >> 8;
}

static void t_crypto_xcheck_vectors(void)
{
    static const uint8_t Lb[32] = { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9,
                                    0xde, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10 };
    char path[512];
    snprintf(path, sizeof path, "%s/%s", CN_OTA_VEC_DIR, "xcheck_openssl.txt");
    FILE *f = fopen(path, "r");
    CN_ASSERT(f != NULL);
    if (f == NULL) {
        return;
    }
    static char line[140000];
    static uint8_t m[70000];
    int nh = 0, ne = 0, bad = 0;
    while (fgets(line, sizeof line, f) != NULL) {
        if (line[0] == 'H') {
            unsigned len = 0;
            char h256[65], h512[129];
            if (sscanf(line, "H %u %64s %128s", &len, h256, h512) != 3 || len > sizeof m) {
                bad++;
                continue;
            }
            xc_msg(len, m);
            uint8_t want[64], got[64];
            hex2(h256, want, 32);
            for (int rep = 0; rep < 12; rep++) {             /* one shot, then random splits */
                cn_sha256_t c;
                cn_sha256_init(&c);
                uint32_t o = 0;
                while (o < len) {
                    uint32_t k = rep == 0 ? len : 1u + xc_rand() % (rep < 5 ? 3u : 130u);
                    if (k > len - o) {
                        k = len - o;
                    }
                    cn_sha256_update(&c, &m[o], k);
                    o += k;
                }
                cn_sha256_final(&c, got);
                bad += memcmp(got, want, 32) != 0;
            }
            hex2(h512, want, 64);
            for (int rep = 0; rep < 6; rep++) {
                cn_sha512_t c;
                cn_sha512_init(&c);
                uint32_t o = 0;
                while (o < len) {
                    uint32_t k = rep == 0 ? len : 1u + xc_rand() % 200u;
                    if (k > len - o) {
                        k = len - o;
                    }
                    cn_sha512_update(&c, &m[o], k);
                    o += k;
                }
                cn_sha512_final(&c, got);
                bad += memcmp(got, want, 64) != 0;
            }
            nh++;
        } else if (line[0] == 'E') {
            char *pk = strtok(&line[2], " \n"), *ms = strtok(NULL, " \n"), *sg = strtok(NULL, " \n");
            if (pk == NULL || ms == NULL || sg == NULL || strlen(pk) != 64u || strlen(sg) != 128u) {
                bad++;
                continue;
            }
            uint8_t pub[32], sig[64], s2[64];
            size_t n = strlen(ms) / 2u;
            hex2(pk, pub, 32);
            hex2(ms, m, n);
            hex2(sg, sig, 64);
            bad += !cn_ed25519_verify(sig, m, n, pub);          /* valid OpenSSL signature: accepted */
            bad += !cn_ed25519_pubkey_ok(pub);
            memcpy(s2, sig, 64);
            unsigned carry = 0;
            for (int i = 0; i < 32; i++) {                     /* S + L: same scalar, refused (RFC 8032 5.1.7) */
                unsigned v = (unsigned)s2[32 + i] + Lb[i] + carry;
                s2[32 + i] = (uint8_t)v;
                carry = v >> 8;
            }
            bad += cn_ed25519_verify(s2, m, n, pub);
            for (int bit = 0; bit < 512; bit += ne < 38 ? 7 : 61) {   /* every 7th bit for the first keys, sparser after (ASan time) */
                memcpy(s2, sig, 64);
                s2[bit / 8] ^= (uint8_t)(1u << (bit % 8));
                bad += cn_ed25519_verify(s2, m, n, pub);
            }
            m[0] ^= 1u;
            bad += cn_ed25519_verify(sig, m, n, pub);           /* other message */
            m[0] ^= 1u;
            uint8_t p2[32];
            memcpy(p2, pub, 32);
            p2[31] ^= 0x80u;                                    /* -A */
            bad += cn_ed25519_verify(sig, m, n, p2);
            ne++;
        }
    }
    fclose(f);
    CN_ASSERT_EQ(bad, 0);
    CN_ASSERT(nh >= 160);
    CN_ASSERT(ne >= 188);
}

/* ---- M6: chunk_max follows the MTU (reviewer's directed.c 1) */

static void t_chunk_max_follows_mtu(void)
{
    CN_ASSERT_EQ(cn_ota_chunk_max(247), 234);
    CN_ASSERT_EQ(cn_ota_chunk_max(517), 234);
    CN_ASSERT_EQ(cn_ota_chunk_max(196), 183);
    CN_ASSERT_EQ(cn_ota_chunk_max(23), 10);
    CN_ASSERT_EQ(cn_ota_chunk_max(13), 0);
    CN_ASSERT_EQ(cn_ota_chunk_max(0), 0);
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    uint8_t m[CN_OTA_BEGIN_LEN];
    begin_msg(m);
    cn_ota_on_control(&O, m, sizeof m, &E, 196, T);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(u16at(&last_n()[12]), 183);                 /* v2 said 234 here */
    CN_ASSERT_EQ(O.chunk_max, 183);
    chunk(0, 0, pkg_image(), 184, false);                    /* one byte too long for MTU 196 */
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_NAK);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_CHUNK_LEN);
    CN_ASSERT_EQ(O.next_offset, 0);
    CN_ASSERT_EQ(F.write, 0);
    chunk(0, 0, pkg_image(), 183, false);
    CN_ASSERT_EQ(O.next_offset, 183);
    stream(pkg_image(), pkg_image_len(), 183);
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(u16at(&last_n()[12]), 234);                 /* the FINISH came at MTU 247 */
    /* a resume BEGIN on a new connection recomputes it */
    session_started("big_k2_v7.hex");
    CN_ASSERT_EQ(O.chunk_max, 234);
    E.link_secure = false;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_PAUSED);
    E = env_good();
    begin_msg(m);
    cn_ota_on_control(&O, m, sizeof m, &E, 200, T);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(u16at(&last_n()[12]), 187);
    CN_ASSERT_EQ(O.chunk_max, 187);
    /* below 196 BEGIN is refused 0x0108 and the RESP still says what this MTU could carry */
    setup(1, 0);
    cn_ota_on_control(&O, m, sizeof m, &E, 23, T);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BAD_LENGTH);
    CN_ASSERT_EQ(u16at(&last_n()[12]), 10);
}

/* ---- M2: FINISH re-checks the session interlocks before anything is finalised (reviewer's directed.c 2) */

static void finish_ready_to(const char *vec)
{
    CN_ASSERT(load_pkg(vec));
    setup(1, 0);
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    stream(pkg_image(), pkg_image_len(), CN_OTA_CHUNK_MAX);
    CN_ASSERT_EQ(O.next_offset, pkg_image_len());
}

static void finish_refused_with(cn_ota_env_t e, uint16_t want)
{
    finish_ready_to("big_k2_v7.hex");
    E = e;
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), want);
    CN_ASSERT_EQ(last_n()[4], CN_OTA_ST_RECEIVING);          /* session kept, nothing finalised */
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
    CN_ASSERT_EQ(F.finish, 0);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT_EQ(F.abort, 0);
    CN_ASSERT(O.flash_open);
}

static void finish_ok_with(cn_ota_env_t e)
{
    finish_ready_to("big_k2_v7.hex");
    E = e;
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
    CN_ASSERT_EQ(F.activate, 1);
}

static void t_finish_interlocked(void)
{
    /* 2026-12-04: the car running (14.2 V, 40 frames/s, core awake) does NOT refuse FINISH: only the adapter's own
     * transmitting (gate / polling) or a V12 below 12.0 V does */
    cn_ota_env_t e = env_good();
    e.car_awake = true; e.core_asleep = false; e.bus_quiet_ms = 0;
    e.bus_rate_1s = 40;
    e.v12_mv = 14200;
    finish_ok_with(e);
    e = env_good(); e.bus_rate_1s = CN_OTA_BUS_ACTIVE_FPS;
    finish_ok_with(e);
    e = env_good(); e.car_awake = true;
    finish_ok_with(e);
    e = env_good(); e.v12_mv = 13000;
    finish_ok_with(e);
    /* the reviewer's old case, new outcome: polling starts while the car runs: FINISH refused, the tick ends the session */
    e = env_good(); e.car_awake = true; e.bus_rate_1s = 40; e.v12_mv = 14200; e.polling = true;
    finish_refused_with(e, CN_OTA_ERR_BUS_ACTIVE);
    cn_ota_tick(&O, &E, T + 100u);                           /* section 7 at the next tick: session over, window shut */
    CN_ASSERT_EQ(O.state, CN_OTA_ST_DISABLED);
    CN_ASSERT(!O.window_open);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT_EQ(F.abort, 1);
    e = env_good(); e.gate_open = true;
    finish_refused_with(e, CN_OTA_ERR_BUS_ACTIVE);
    e = env_good(); e.polling = true;
    finish_refused_with(e, CN_OTA_ERR_BUS_ACTIVE);
    e = env_good(); e.v12_mv = CN_OTA_V12_MIN_MV - 1u;
    finish_refused_with(e, CN_OTA_ERR_V12_LOW);
    e = env_good(); e.car_seen = true; e.v12_valid = false;
    finish_refused_with(e, CN_OTA_ERR_V12_LOW);
    e = env_good(); e.car_seen = true; e.v12_mv = 4000;
    finish_refused_with(e, CN_OTA_ERR_V12_LOW);
    /* the window expired between two ticks */
    finish_ready_to("big_k2_v7.hex");
    T = O.window_end_ms;
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_WINDOW_CLOSED);
    CN_ASSERT_EQ(F.activate, 0);
    /* a transient condition: the refused FINISH can be repeated once it is gone (hash context intact) */
    e = env_good(); e.polling = true;
    finish_refused_with(e, CN_OTA_ERR_BUS_ACTIVE);
    E = env_good();
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
    CN_ASSERT_EQ(F.activate, 1);
    /* a bench without a car (no frame, no V12) is unaffected */
    finish_ready_to("big_k2_v7.hex");
    E.v12_valid = false;
    E.v12_mv = 0;
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
}

/* ---- M2: REBOOT needs READY, the window and the session interlocks; re-checked when it is executed */

static void ready_session(void)
{
    finish_ready_to("big_k2_v7.hex");
    ctl1(CN_OTA_OP_FINISH);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
}

static void t_reboot_interlocked(void)
{
    static const struct {
        int what;
        uint16_t want;
    } cases[] = { { 4, CN_OTA_ERR_V12_LOW }, { 5, CN_OTA_ERR_BUS_ACTIVE }, { 6, CN_OTA_ERR_BUS_ACTIVE },
                  { 7, CN_OTA_ERR_V12_LOW }, { 8, CN_OTA_ERR_BUS_ACTIVE } };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        ready_session();
        E = env_good();
        switch (cases[i].what) {
        case 4: E.car_seen = true; E.v12_valid = false; break;
        case 5: E.gate_open = true; break;
        case 7: E.v12_mv = 11999; break;
        case 8: E.v12_mv = 14200; E.polling = true; break;
        default: E.polling = true; break;
        }
        ctl1(CN_OTA_OP_REBOOT);
        CN_ASSERT_EQ(resp_err(), cases[i].want);
        CN_ASSERT_EQ(last_n()[4], CN_OTA_ST_READY);
        CN_ASSERT(!O.reboot_due);
        CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + 100000u));
    }
    /* 2026-12-04: REBOOT is accepted with the car awake, a busy bus and 14.2 V, and at 12.06 V */
    for (int what = 0; what < 4; what++) {
        ready_session();
        E = env_good();
        switch (what) {
        case 0: E.car_awake = true; E.core_asleep = false; break;
        case 1: E.bus_rate_1s = 40; E.bus_quiet_ms = 0; break;
        case 2: E.v12_mv = 14200; E.car_awake = true; E.bus_rate_1s = 40; break;
        default: E.v12_mv = 12060; break;
        }
        ctl1(CN_OTA_OP_REBOOT);
        CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
        CN_ASSERT(O.reboot_due);
        CN_ASSERT(cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));   /* and the restart is executed too */
    }
    /* window closed (expired or closed by the bus): READY stays, no restart on command */
    ready_session();
    cn_ota_close_window(&O, CN_OTA_ERR_WINDOW_CLOSED);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
    CN_ASSERT(cn_ota_activated(&O));
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_WINDOW_CLOSED);
    CN_ASSERT(!O.reboot_due);
    ready_session();
    T = O.window_end_ms + 5u;                                /* expired, no tick yet */
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_WINDOW_CLOSED);
    /* accepted, then the car wakes up before the delayed restart: cancelled with EVENT, READY stays */
    ready_session();
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    E.bus_rate_1s = 5;                                       /* foreign frames: no longer a reason (2026-12-04) */
    E.car_awake = true;
    E.polling = true;                                        /* the adapter itself starts transmitting: cancelled */
    CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_EVENT);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
    CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + 100000u));
    /* accepted and still safe at the due time: restart */
    ready_session();
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS - 1u));
    CN_ASSERT(cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
}

/* ---- L4: STATUS at a small MTU is answered RESP 0x0108, never silently dropped */

static void t_status_small_mtu(void)
{
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    setup(1, 0);
    O.last_err = CN_OTA_ERR_TIMEOUT_IDLE;
    uint8_t b = CN_OTA_OP_STATUS;
    cn_ota_on_control(&O, &b, 1, &E, 23, T);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_RESP);
    CN_ASSERT_EQ(R.n[(R.cnt - 1) % NREC], CN_OTA_RESP_LEN);
    CN_ASSERT(CN_OTA_RESP_LEN <= 20u && CN_OTA_ACK_LEN <= 20u && CN_OTA_NAK_LEN <= 20u && CN_OTA_EVENT_LEN <= 20u);
    CN_ASSERT_EQ(last_n()[1], CN_OTA_OP_STATUS);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_BAD_LENGTH);
    CN_ASSERT_EQ(O.last_err, CN_OTA_ERR_TIMEOUT_IDLE);       /* not an OTA error: last_err untouched */
    cn_ota_on_control(&O, &b, 1, &E, CN_OTA_STATUS_MIN_MTU - 1u, T);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_RESP);
    cn_ota_on_control(&O, &b, 1, &E, CN_OTA_STATUS_MIN_MTU, T);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_STATUS);
    CN_ASSERT_EQ(R.n[(R.cnt - 1) % NREC], CN_OTA_STATUS_LEN);
    CN_ASSERT_EQ(CN_OTA_STATUS_MIN_MTU, 32u);
}

/* ---- L1: once a car was seen, an invalid / < 6 V reading is not "no car" */

static void t_v12_car_seen(void)
{
    cn_ota_env_t e = env_good();
    e.car_seen = true;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);                 /* 12.4 V with a car */
    e.v12_valid = false; e.v12_mv = 0;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
    e = env_good(); e.car_seen = true; e.v12_mv = 5999;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
    e = env_good(); e.car_seen = true; e.v12_mv = CN_OTA_V12_MIN_MV - 1u;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
    e = env_good(); e.car_seen = true; e.v12_mv = 13000;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);                 /* no upper gate any more */
    e = env_good(); e.car_seen = true; e.v12_mv = CN_OTA_V12_MIN_MV;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.car_seen = true; e.v12_mv = 12060;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.v12_valid = false; e.v12_mv = 0;      /* bench: no car seen, no reading */
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e = env_good(); e.v12_mv = 3000;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    CN_ASSERT_EQ(cn_ota_interlock_session(true, &e), CN_OTA_OK);
    e.car_seen = true;
    CN_ASSERT_EQ(cn_ota_interlock_session(true, &e), CN_OTA_ERR_V12_LOW);
    /* during a session: the ADC fails after the car was seen: aborted with EVENT 0x0105 */
    session_started("big_k2_v7.hex");
    E.car_seen = true;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
    E.v12_valid = false;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(last_n()[0], CN_OTA_N_EVENT);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_V12_LOW);
    CN_ASSERT_EQ(F.activate, 0);
}

/* ---- M2: randomized state-machine fuzz (reviewer's fsm_fuzz.c, made permanent) with the safety invariants:
 * activation and an accepted / executed REBOOT never happen in an unsafe environment; flash is opened only for a header
 * with a valid signature; only the authentic image is ever activated, at most once; no chunk longer than the session's
 * chunk_max is written. "Unsafe" is restated here independently of cn_ota_interlock_session. */

static struct {
    uint8_t img[CN_OTA_SLOT_SIZE / 64u];
    int open, n_act, n_begin;
    uint32_t len, w;
    int bad;
} FZ;
static uint8_t g_fz_a[MAXPKG], g_fz_b[MAXPKG];

static int fz_begin(void *c, uint32_t n)
{
    (void)c;
    FZ.open = 1;
    FZ.len = n;
    FZ.w = 0;
    FZ.n_begin++;
    return 0;
}

static int fz_write(void *c, uint32_t off, const uint8_t *d, size_t n)
{
    (void)c;
    if (!FZ.open || off != FZ.w || off + n > FZ.len || off + n > sizeof FZ.img || n > O.chunk_max) {
        FZ.bad++;
        return -1;
    }
    memcpy(&FZ.img[off], d, n);
    FZ.w += (uint32_t)n;
    return 0;
}

static int fz_finish(void *c)
{
    (void)c;
    if (!FZ.open) {
        FZ.bad++;
    }
    FZ.open = 0;
    return 0;
}

static int fz_activate(void *c)
{
    (void)c;
    FZ.n_act++;
    return 0;
}

static void fz_abort(void *c)
{
    (void)c;
    FZ.open = 0;
}

static bool fz_unsafe(const cn_ota_t *o, const cn_ota_env_t *e, uint32_t now)
{
    bool win = o->window_open && (int32_t)(now - o->window_end_ms) < 0;
    bool blind = e->car_seen && (!e->v12_valid || e->v12_mv < 6000u);
    bool low = e->v12_valid && e->v12_mv >= 6000u && e->v12_mv < 12000u;    /* the core's undervoltage level (2026-12-04: no +200 mV margin) */
    /* 2026-12-04: V12 >= 13 V, the car awake, foreign traffic, a busy bus are no longer unsafe: only gate / polling */
    return !win || blind || low || e->gate_open || e->polling;
}

/* ---- second review M1 (v3.1): the OTA 12 V floor sits above the safety core's undervoltage sleep level (12.0 V), so a
 * session does not run into the core's 60 s undervoltage sleep and the new image's first boot does not hit rule T3
 * (quiet bus + V12 < 12.0 V = latch and sleep, which a pending image turns into a rollback). The 12.0 V core value is
 * restated here; main.c also checks it at compile time against CN_V_UV_SLEEP_MV. */
static void t_v12_floor_above_core_undervoltage(void)
{
    /* 2026-12-04: the floor IS the core's undervoltage level, no margin (the ID.3 asleep sits at 12.06 V) */
    CN_ASSERT_EQ(CN_OTA_V12_MIN_MV, 12000u);
    CN_ASSERT_EQ(CN_OTA_V12_ABORT_MV, 12000u);
    static const uint16_t mv[] = { 11800, 11999 };
    for (size_t i = 0; i < sizeof mv / sizeof mv[0]; i++) {
        cn_ota_env_t e = env_good();
        e.v12_mv = mv[i];
        CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
        /* FINISH refused (session kept), REBOOT refused (READY kept) */
        finish_ready_to("big_k2_v7.hex");
        E.v12_mv = mv[i];
        ctl1(CN_OTA_OP_FINISH);
        CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_V12_LOW);
        CN_ASSERT_EQ(F.activate, 0);
        E = env_good();
        ctl1(CN_OTA_OP_FINISH);
        CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
        E.v12_mv = mv[i];
        ctl1(CN_OTA_OP_REBOOT);
        CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_V12_LOW);
        CN_ASSERT(!O.reboot_due);
        E = env_good();
        ctl1(CN_OTA_OP_REBOOT);
        CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
        E.v12_mv = mv[i];                                     /* the battery sags in the 500 ms: cancelled */
        CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
        CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_V12_LOW);
    }
    /* 12.0 V exactly and 12.06 V (the ID.3 asleep) pass BEGIN, FINISH and REBOOT and the restart */
    static const uint16_t ok_mv[] = { 12000, 12060, 12199 };
    for (size_t i = 0; i < sizeof ok_mv / sizeof ok_mv[0]; i++) {
        cn_ota_env_t e = env_good();
        e.v12_mv = ok_mv[i];
        CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
        finish_ok_with(e);
        ctl1(CN_OTA_OP_REBOOT);
        CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
        CN_ASSERT(cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
    }
    /* during a session: 12.0 V and above keeps it, below 12.0 V (the core's undervoltage level) aborts it */
    session_started("big_k2_v7.hex");
    E.v12_mv = 12000;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
    E.v12_mv = 11999;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_V12_LOW);
    /* bench without a car battery is still allowed everywhere */
    cn_ota_env_t e = env_good();
    e.v12_mv = 5000;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_OK);
}

/* ---- 2026-12-04 (was round-3 L1): FINISH, REBOOT and the delayed restart no longer need a quiet bus or a sleeping core:
 * a busy bus, a recently seen frame, a core that is awake (or in FAULT) do not block them. Only the adapter's own
 * transmitting (gate open / polling) cancels them, plus V12 < 12.0 V. */
static void t_finish_reboot_do_not_need_quiet_bus_or_asleep_core(void)
{
    for (int variant = 0; variant < 3; variant++) {
        finish_ready_to("big_k2_v7.hex");                       /* all bytes streamed, FINISH not yet sent */
        cn_ota_env_t busy = env_good();
        if (variant == 0) {
            busy.bus_quiet_ms = 200;                             /* a frame 200 ms ago */
        } else if (variant == 1) {
            busy.core_asleep = false;                            /* e.g. FAULT / awake */
        } else {
            busy.bus_quiet_ms = 0; busy.core_asleep = false; busy.car_awake = true; busy.bus_rate_1s = 400;
        }
        E = busy;
        ctl1(CN_OTA_OP_FINISH);
        CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
        CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
        CN_ASSERT_EQ(F.activate, 1);
        ctl1(CN_OTA_OP_REBOOT);
        CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
        CN_ASSERT(O.reboot_due);
        CN_ASSERT(cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
    }
    /* the adapter starts polling in the 500 ms: the restart is cancelled */
    ready_session();
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    E.polling = true;
    CN_ASSERT(!cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
    cn_ota_env_t e = env_good();
    e.core_asleep = false; e.bus_quiet_ms = 0; e.car_awake = true; e.bus_rate_1s = 40; e.v12_mv = 14700;
    CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_OK);
    CN_ASSERT_EQ(cn_ota_interlock_session(true, &e), CN_OTA_OK);
    e.polling = true;
    CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_ERR_BUS_ACTIVE);
    e = env_good(); e.gate_open = true;
    CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_ERR_BUS_ACTIVE);
}

/* ---- 2026-12-04: the named cases of the design change (ID.3: refused at 13..15 V, refused at 12.3 V, 12.7 V accepted
 * but the restart refused) */
static void t_begin_allowed_while_car_awake_and_v12_high(void)
{
    for (uint16_t mv = 13000u; mv <= 15000u; mv = (uint16_t)(mv + 500u)) {
        cn_ota_env_t e = env_good();
        e.v12_mv = mv; e.car_awake = true; e.core_asleep = false; e.bus_rate_1s = 400; e.bus_quiet_ms = 0;
        CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
        CN_ASSERT_EQ(cn_ota_interlock_begin(true, &e), CN_OTA_OK);
        CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_OK);
        CN_ASSERT_EQ(cn_ota_interlock_session(true, &e), CN_OTA_OK);
        e.polling = true;                                    /* ... but never while the adapter itself transmits */
        CN_ASSERT_EQ(cn_ota_interlock_begin(true, &e), CN_OTA_ERR_BUS_ACTIVE);
        e.polling = false; e.gate_open = true;
        CN_ASSERT_EQ(cn_ota_interlock_begin(true, &e), CN_OTA_ERR_BUS_ACTIVE);
    }
    cn_ota_env_t e = env_good();
    e.link_secure = false; e.v12_mv = 14700;
    CN_ASSERT_EQ(cn_ota_interlock_begin(true, &e), CN_OTA_ERR_LINK_NOT_SECURE);   /* link rule unchanged */
    e.link_secure = true;
    CN_ASSERT_EQ(cn_ota_interlock_begin(false, &e), CN_OTA_ERR_WINDOW_CLOSED);
}

static void t_begin_allowed_at_12v06(void)
{
    cn_ota_env_t e = env_good();
    e.v12_mv = 12060;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e.v12_mv = 12000;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);                  /* exactly the floor */
    e.car_seen = true;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_OK);
    e.v12_mv = 11999;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
    e.v12_mv = 11000;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);
    e.v12_valid = false;
    CN_ASSERT_EQ(begin_with(e), CN_OTA_ERR_V12_LOW);         /* unusable after a car was seen */
}

static void t_commit_allowed_at_12v06(void)
{
    cn_ota_env_t e = env_good();
    e.v12_mv = 12060;
    CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_OK);
    e.v12_mv = 12000;
    CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_OK);
    e.v12_mv = 11999;
    CN_ASSERT_EQ(cn_ota_interlock_commit(true, &e), CN_OTA_ERR_V12_LOW);
    CN_ASSERT_EQ(cn_ota_interlock_session(true, &e), CN_OTA_ERR_V12_LOW);
    e.v12_mv = 12060;
    CN_ASSERT_EQ(cn_ota_interlock_commit(false, &e), CN_OTA_ERR_WINDOW_CLOSED);
    finish_ok_with(e);                                       /* the whole FINISH path at 12.06 V */
    ctl1(CN_OTA_OP_REBOOT);
    CN_ASSERT_EQ(resp_err(), CN_OTA_OK);
    CN_ASSERT(cn_ota_reboot_due(&O, &E, T + CN_OTA_REBOOT_DELAY_MS));
}

static void t_window_close_reason_only_bus_active(void)
{
    cn_ota_env_t e = env_good();
    e.car_awake = true; e.core_asleep = false; e.bus_rate_1s = 400; e.bus_quiet_ms = 0; e.v12_mv = 14700;
    CN_ASSERT_EQ(cn_ota_window_close_reason(&e), CN_OTA_OK);
    e.v12_mv = 11000;
    CN_ASSERT_EQ(cn_ota_window_close_reason(&e), CN_OTA_OK);
    e.polling = true;
    CN_ASSERT_EQ(cn_ota_window_close_reason(&e), CN_OTA_ERR_BUS_ACTIVE);
    e.polling = false; e.gate_open = true;
    CN_ASSERT_EQ(cn_ota_window_close_reason(&e), CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(cn_ota_window_close_reason(NULL), CN_OTA_ERR_BUS_ACTIVE);
    /* the open window survives an awake, busy, 14.7 V car ... */
    CN_ASSERT(load_pkg("tiny_v1.hex"));
    setup(1, 0);
    E = env_good();
    E.car_awake = true; E.core_asleep = false; E.bus_rate_1s = 400; E.bus_quiet_ms = 0; E.v12_mv = 14700;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(O.window_open);
    /* ... and closes when the adapter starts polling */
    E.polling = true;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT(!O.window_open);
    CN_ASSERT_EQ(O.last_err, CN_OTA_ERR_BUS_ACTIVE);
}

static void t_session_aborts_below_12v_and_on_polling(void)
{
    session_started("big_k2_v7.hex");
    E.v12_mv = 14700; E.car_awake = true; E.core_asleep = false; E.bus_rate_1s = 400; E.bus_quiet_ms = 0;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);              /* running car: the session continues */
    E.v12_mv = 12060;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_RECEIVING);
    E.v12_mv = 11999;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_V12_LOW);
    CN_ASSERT_EQ(F.abort, 1);
    session_started("big_k2_v7.hex");
    E.polling = true;
    cn_ota_tick(&O, &E, T);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_DISABLED);
    CN_ASSERT_EQ(u16at(&last_n()[2]), CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(F.abort, 1);
    CN_ASSERT_EQ(F.activate, 0);
}

/* ---- round-3 L5: mock images never reach a real device, real images never a mock device */
static void t_mock_and_real_images_are_refused_across(void)
{
    g_mock_auto = false;
    /* real device (mock_build false), mock image */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    O.cfg.mock_build = false;
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_MOCK_MISMATCH);
    CN_ASSERT_EQ(F.begin, 0);                                    /* the flash was never opened */
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    /* mock device, real image (the same content as a non-mock build, signed) */
    CN_ASSERT(load_pkg("real_k2_v7.hex"));
    setup(1, 0);
    O.cfg.mock_build = true;
    CN_ASSERT_EQ(do_begin(), CN_OTA_ERR_MOCK_MISMATCH);
    CN_ASSERT_EQ(F.begin, 0);
    /* matching builds work */
    O.cfg.mock_build = false;
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    CN_ASSERT_EQ(F.begin, 1);
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    O.cfg.mock_build = true;
    CN_ASSERT_EQ(do_begin(), CN_OTA_OK);
    CN_ASSERT_EQ(F.begin, 1);
    /* the mismatch is a header rule: it is also answered before a bad signature is even looked at */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    setup(1, 0);
    O.cfg.mock_build = false;
    uint8_t m[CN_OTA_BEGIN_LEN];
    begin_msg(m);
    m[CN_OTA_BEGIN_LEN - 1] ^= 1;
    cn_ota_on_control(&O, m, sizeof m, &E, MTU, T);
    CN_ASSERT_EQ(resp_err(), CN_OTA_ERR_MOCK_MISMATCH);
    CN_ASSERT_EQ(F.begin, 0);
    g_mock_auto = true;
}

static void fz_chunk(const uint8_t *img, uint32_t len, uint32_t off, uint16_t seq, int corrupt)
{
    uint8_t b[CN_OTA_CHUNK_PREFIX + CN_OTA_CHUNK_MAX];
    uint32_t n = 1u + xc_rand() % CN_OTA_CHUNK_MAX;
    if (off >= len) {
        off = len - 1u;
    }
    if (off + n > len) {
        n = len - off;
    }
    memcpy(&b[CN_OTA_CHUNK_PREFIX], &img[off], n);
    if (corrupt == 1) {
        b[CN_OTA_CHUNK_PREFIX + xc_rand() % n] ^= (uint8_t)(1u + xc_rand() % 255u);
    }
    b[0] = (uint8_t)seq;
    b[1] = (uint8_t)(seq >> 8);
    for (int i = 0; i < 4; i++) {
        b[2 + i] = (uint8_t)(off >> (8 * i));
    }
    uint32_t c = cn_ota_crc32(&b[CN_OTA_CHUNK_PREFIX], n) ^ (corrupt == 2 ? 1u : 0u);
    for (int i = 0; i < 4; i++) {
        b[6 + i] = (uint8_t)(c >> (8 * i));
    }
    cn_ota_on_data(&O, b, CN_OTA_CHUNK_PREFIX + n, &E, T);
}

static void fz_env(void)
{
    E = env_good();
    if (xc_rand() % 6u == 0u) {
        E.car_awake = (xc_rand() & 1u) != 0u;
        E.bus_rate_1s = (uint16_t)(xc_rand() % 3u);
        E.link_secure = (xc_rand() & 1u) != 0u;
        E.v12_mv = (uint16_t)(xc_rand() % 15000u);
        E.v12_valid = xc_rand() % 4u != 0u;
        E.car_seen = (xc_rand() & 1u) != 0u;
        E.gate_open = xc_rand() % 8u == 0u;
        E.polling = xc_rand() % 8u == 0u;
        E.core_asleep = xc_rand() % 5u != 0u;
        E.bus_quiet_ms = xc_rand() % 4u == 0u ? 100u : 120000u;
    }
}

static void t_fsm_fuzz_safety_invariants(void)
{
    size_t na = load_hex("tiny_v1.hex", g_fz_a, sizeof g_fz_a), nb = load_hex("big_k2_v7.hex", g_fz_b, sizeof g_fz_b);
    CN_ASSERT(na > 192u && nb > 192u);
    xc_rand_state = 42u;
    long ready = 0, unsafe_finish_tries = 0, unsafe_reboot_tries = 0;
    int fail_act_unsafe = 0, fail_reboot_unsafe = 0, fail_due_unsafe = 0, fail_auth = 0, fail_sig = 0, fail_twice = 0;
    for (int run = 0; run < 120; run++) {
        FZ.open = FZ.n_act = FZ.n_begin = 0;
        FZ.len = FZ.w = 0;
        cn_ota_cfg_t cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.keys = g_testkeys;
        cfg.board_id = 1;
        cfg.running_version = 1;
        cfg.flash = (cn_ota_flash_t){ NULL, fz_begin, fz_write, fz_finish, fz_activate, fz_abort };
        cfg.notify = rec_notify;
        cn_ota_init(&O, &cfg);
        E = env_good();
        cn_ota_open_window(&O, T, CN_OTA_WINDOW_MS);
        const uint8_t *Pk = NULL;
        size_t PN = 0;
        for (int step = 0; step < 500; step++) {
            uint32_t op = xc_rand() % 17u;
            const uint8_t *pk = (xc_rand() & 1u) != 0u ? g_fz_a : g_fz_b;
            size_t pn = pk == g_fz_a ? na : nb;
            uint8_t msg[CN_OTA_BEGIN_LEN];
            switch (op) {
            case 0:
            case 1: {
                msg[0] = CN_OTA_OP_BEGIN;
                memcpy(&msg[1], pk, 128);
                O.cfg.mock_build = (pk[24] & CN_OTA_FLAG_MOCK) != 0u;
                memcpy(&msg[129], &pk[pn - 64u], 64);
                if (op == 1u) {
                    msg[1u + xc_rand() % 192u] ^= (uint8_t)(1u << (xc_rand() % 8u));
                }
                int b0 = FZ.n_begin;
                cn_ota_on_control(&O, msg, sizeof msg, &E, (uint16_t)(196u + xc_rand() % 60u), T);
                if (FZ.n_begin != b0) {
                    if (cn_ota_sig_check(g_testkeys, 2, &msg[1], &msg[129]) != CN_OTA_OK) {
                        fail_sig++;
                    }
                    Pk = pk;
                    PN = pn;
                }
                break;
            }
            case 2: case 3: case 4: case 5:
                if (Pk != NULL) {
                    fz_chunk(&Pk[128], (uint32_t)(PN - 192u), O.next_offset, O.next_seq, 0);
                }
                break;
            case 6:
                if (Pk != NULL) {
                    fz_chunk(&Pk[128], (uint32_t)(PN - 192u), O.next_offset, O.next_seq, 1);   /* forged payload, valid CRC */
                }
                break;
            case 7:
                if (Pk != NULL) {
                    fz_chunk(&Pk[128], (uint32_t)(PN - 192u), xc_rand() % (uint32_t)(PN - 192u), (uint16_t)xc_rand(),
                             (int)(xc_rand() % 3u));
                }
                break;
            case 8: {
                int a0 = FZ.n_act;
                bool unsafe = fz_unsafe(&O, &E, T);
                unsafe_finish_tries += unsafe && O.state == CN_OTA_ST_RECEIVING;
                ctl1(CN_OTA_OP_FINISH);
                if (FZ.n_act != a0) {
                    ready++;
                    if (unsafe) {
                        fail_act_unsafe++;
                    }
                    if (Pk == NULL || memcmp(FZ.img, &Pk[128], PN - 192u) != 0 || O.hdr.image_len != PN - 192u ||
                        memcmp(O.begin_msg, Pk, 128) != 0) {
                        fail_auth++;
                    }
                }
                break;
            }
            case 9:
                ctl1(CN_OTA_OP_ABORT);
                break;
            case 10: {
                uint8_t f = (uint8_t)(xc_rand() % 7u);
                cn_ota_on_control(&O, &f, 1u + (size_t)(xc_rand() % 2u), &E, (uint16_t)(xc_rand() % 300u), T);
                break;
            }
            case 11:
                T += xc_rand() % 20000u;
                cn_ota_tick(&O, &E, T);
                break;
            case 12:
                fz_env();
                break;
            case 13:
                if (xc_rand() % 20u == 0u) {
                    cn_ota_open_window(&O, T, CN_OTA_WINDOW_MS);
                }
                break;
            case 14: {
                bool unsafe = fz_unsafe(&O, &E, T);
                bool was = O.reboot_due;
                unsafe_reboot_tries += unsafe && O.state == CN_OTA_ST_READY;
                ctl1(CN_OTA_OP_REBOOT);
                if (!was && O.reboot_due && unsafe) {
                    fail_reboot_unsafe++;
                }
                break;
            }
            case 15: {
                uint32_t t2 = T + xc_rand() % 1000u;
                bool unsafe = fz_unsafe(&O, &E, t2);
                if (cn_ota_reboot_due(&O, &E, t2) && unsafe) {
                    fail_due_unsafe++;
                }
                break;
            }
            default:
                T += 100;
                cn_ota_tick(&O, &E, T);
                break;
            }
            if (O.state == CN_OTA_ST_READY && FZ.n_act != 1) {
                fail_twice++;
            }
            if (FZ.n_act > 1) {
                fail_twice++;
            }
        }
    }
    CN_ASSERT_EQ(fail_act_unsafe, 0);
    CN_ASSERT_EQ(fail_reboot_unsafe, 0);
    CN_ASSERT_EQ(fail_due_unsafe, 0);
    CN_ASSERT_EQ(fail_auth, 0);
    CN_ASSERT_EQ(fail_sig, 0);
    CN_ASSERT_EQ(fail_twice, 0);
    CN_ASSERT_EQ(FZ.bad, 0);
    CN_ASSERT(ready > 0);                                    /* the fuzzer does reach READY ... */
    CN_ASSERT(unsafe_finish_tries > 0);                      /* ... and does try FINISH / REBOOT while unsafe */
    CN_ASSERT(unsafe_reboot_tries > 0);
}

/* second review (edge.c, made permanent): every non-canonical encoding y + p (y = 0..18, both sign bits), the 8 canonical
 * small-order encodings, and "-0" (identity with the sign bit) are refused; scanning y = 0..2999 with both sign bits, an
 * encoding is accepted exactly when the reference (tools/ota_sign.py pubkey_ok) accepts it: 2990 of 6000. */
static void t_ed25519_encoding_edges(void)
{
    for (unsigned a = 0; a < 19u; a++) {
        for (unsigned s = 0; s < 2u; s++) {
            uint8_t k[32];
            memset(k, 0xFF, 32);
            k[31] = (uint8_t)(0x7Fu | (s != 0u ? 0x80u : 0u));
            k[0] = (uint8_t)(0xEDu + a);
            CN_ASSERT(!cn_ed25519_pubkey_ok(k));
        }
    }
    for (size_t i = 0; i < N_SMALL_R; i++) {
        uint8_t k[32];
        hex2(SMALL_R[i], k, 32);
        CN_ASSERT(!cn_ed25519_pubkey_ok(k));
    }
    uint8_t mz[32] = { 1 };
    mz[31] = 0x80u;
    CN_ASSERT(!cn_ed25519_pubkey_ok(mz));
    unsigned acc = 0;
    for (unsigned y = 0; y < 3000u; y++) {
        for (unsigned s = 0; s < 2u; s++) {
            uint8_t k[32];
            memset(k, 0, sizeof k);
            k[0] = (uint8_t)(y & 0xFFu);
            k[1] = (uint8_t)(y >> 8);
            if (s != 0u) {
                k[31] = 0x80u;
            }
            acc += cn_ed25519_pubkey_ok(k) ? 1u : 0u;
        }
    }
    CN_ASSERT_EQ(acc, 2990u);
}

/* ================================================================ runner */

static const cn_test_case_t suite[] = {
    { "ota_sha256_vectors", t_sha256_vectors },
    { "ota_sha256_million_a", t_sha256_million_a },
    { "ota_sha512_vectors", t_sha512_vectors },
    { "ota_crc32", t_crc32 },
    { "ota_ed25519_rfc8032", t_ed25519_rfc8032 },
    { "ota_ed25519_s_not_canonical", t_ed25519_s_not_canonical },
    { "ota_ed25519_rfc8032_tests_2_3_sha_abc", t_ed25519_rfc8032_more },
    { "ota_ed25519_encoding_edges", t_ed25519_encoding_edges },
    { "ota_ed25519_bad_point", t_ed25519_bad_point },
    { "ota_contract_vector_parse", t_contract_vector_parse },
    { "ota_header_negative", t_header_negative },
    { "ota_header_truncated", t_header_truncated },
    { "ota_header_fuzz", t_header_fuzz },
    { "ota_sig_modified_header_every_byte", t_sig_modified_header_every_byte },
    { "ota_sig_wrong_key_and_unknown_id", t_sig_wrong_key_and_unknown_id },
    { "ota_sig_key_slot_rotation", t_sig_key_slot_rotation },
    { "ota_begin_no_keys", t_begin_no_keys },
    { "ota_begin_ok_and_info", t_begin_ok_and_info },
    { "ota_anti_rollback", t_anti_rollback },
    { "ota_tx_enabled_refused", t_tx_enabled_refused },
    { "ota_fwinfo_txbuilt_refused", t_fwinfo_txbuilt_refused },
    { "ota_fwinfo_missing_dup_mismatch", t_fwinfo_missing_dup_mismatch },
    { "ota_interlocks_begin", t_interlocks_begin },
    { "ota_off_by_default", t_ota_off_by_default },
    { "ota_window_from_boot", t_window_from_boot },
    { "ota_window_expiry_and_close_reasons", t_window_expiry_and_close_reasons },
    { "ota_session_aborted_by_bus_activity", t_session_aborted_by_bus_activity },
    { "ota_second_session_refused", t_second_session_refused },
    { "ota_full_transfer_acks_finish_reboot", t_full_transfer_acks_finish_reboot },
    { "ota_chunk_gap_dup_seq_crc_len", t_chunk_gap_dup_seq_crc_len },
    { "ota_chunk_out_of_order_window", t_chunk_out_of_order_window },
    { "ota_nak_holdoff", t_nak_holdoff },
    { "ota_chunk_oversize_fatal", t_chunk_oversize_fatal },
    { "ota_modified_image_hash", t_modified_image_hash },
    { "ota_finish_early_and_flash_errors", t_finish_early_and_flash_errors },
    { "ota_resume_after_disconnect", t_resume_after_disconnect },
    { "ota_resume_rules", t_resume_rules },
    { "ota_timeouts", t_timeouts },
    { "ota_window_closes_during_session", t_window_closes_during_session },
    { "ota_power_loss_every_byte", t_power_loss_every_byte },
    { "ota_power_loss_during_confirm", t_power_loss_during_confirm_and_rollback },
    { "ota_rollback_after_failed_selftest", t_rollback_after_failed_selftest },
    { "ota_confirm_then_second_update", t_confirm_then_second_update_uses_other_slot },
    { "ota_selftest_eval", t_selftest_eval },
    { "ota_fwinfo_magic_parse", t_fwinfo_magic_not_in_core },
    { "ota_ed25519_small_order_keys_refused", t_ed25519_small_order_keys_refused },
    { "ota_crypto_xcheck_vectors", t_crypto_xcheck_vectors },
    { "ota_chunk_max_follows_mtu", t_chunk_max_follows_mtu },
    { "ota_finish_interlocked", t_finish_interlocked },
    { "ota_reboot_interlocked", t_reboot_interlocked },
    { "ota_status_small_mtu", t_status_small_mtu },
    { "ota_v12_car_seen", t_v12_car_seen },
    { "ota_fsm_fuzz_safety_invariants", t_fsm_fuzz_safety_invariants },
    { "ota_v12_floor_above_core_undervoltage", t_v12_floor_above_core_undervoltage },
    { "ota_finish_reboot_do_not_need_quiet_bus_or_asleep_core", t_finish_reboot_do_not_need_quiet_bus_or_asleep_core },
    { "ota_begin_allowed_while_car_awake_and_v12_high", t_begin_allowed_while_car_awake_and_v12_high },
    { "ota_begin_allowed_at_12v06", t_begin_allowed_at_12v06 },
    { "ota_commit_allowed_at_12v06", t_commit_allowed_at_12v06 },
    { "ota_window_close_reason_only_bus_active", t_window_close_reason_only_bus_active },
    { "ota_session_aborts_below_12v_and_on_polling", t_session_aborts_below_12v_and_on_polling },
    { "ota_mock_and_real_images_are_refused_across", t_mock_and_real_images_are_refused_across },
};

/* PC-tool round trip: a package file + its public key through the full device path */
static int pkg_mode(const char *path, const char *pubhex, const char *kid)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return 2;
    }
    P.len = fread(P.buf, 1, sizeof P.buf, f);
    fclose(f);
    if (strlen(pubhex) != 64u) {
        return 2;
    }
    cn_ota_key_t k[2];
    memset(k, 0, sizeof k);
    k[0].key_id = (uint8_t)strtoul(kid, NULL, 0);
    hex2(pubhex, k[0].pub, 32);
    cn_ota_hdr_t h;
    if (!cn_ota_hdr_parse(P.buf, P.len, &h) || P.len != CN_OTA_HDR_LEN + h.image_len + CN_OTA_SIG_LEN) {
        printf("pkg: bad length\n");
        return 1;
    }
    setup_keys(k, h.fw_version - 1u, 0, fake_flash());
    O.cfg.board_id = h.board_id;
    cn_ota_open_window(&O, T, CN_OTA_WINDOW_MS);
    uint16_t e = do_begin();
    if (e != CN_OTA_OK) {
        printf("pkg: BEGIN refused 0x%04x\n", e);
        return 1;
    }
    stream(pkg_image(), pkg_image_len(), CN_OTA_CHUNK_MAX);
    ctl1(CN_OTA_OP_FINISH);
    e = resp_err();
    if (e != CN_OTA_OK || F.activate != 1) {
        printf("pkg: FINISH refused 0x%04x\n", e);
        return 1;
    }
    printf("pkg: accepted by the C core (board %u, version %u, %u bytes, key id 0x%02x)\n", (unsigned)h.board_id,
           (unsigned)h.fw_version, (unsigned)h.image_len, (unsigned)h.key_id);
    return 0;
}

static const char *volatile g_cur;

static void on_alarm(int s)
{
    (void)s;
    static const char m[] = "TIMEOUT in ota test: ";
    (void)!write(1, m, sizeof m - 1u);
    (void)!write(1, g_cur, strlen(g_cur));
    (void)!write(1, "\n", 1);
    _exit(3);
}

static void arm(const char *n)
{
    fflush(stdout);
    g_cur = n;
    (void)alarm(300);                          /* the cross-check vectors take about 100 s under ASan + UBSan */
}

static void disarm(void)
{
    (void)alarm(0);
}

static void out(const char *s)
{
    fputs(s, stdout);
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "--pkg") == 0) {
        return pkg_mode(argv[2], argv[3], argv[4]);
    }
    load_keys();
    if (!g_keys_loaded) {
        printf("cannot read %s/testkeys.hex\n", CN_OTA_VEC_DIR);
        return 2;
    }
    const cn_test_case_t *suites[] = { suite };
    size_t counts[] = { sizeof suite / sizeof suite[0] };
    signal(SIGALRM, on_alarm);
    cn_test_set_out(out);
    cn_test_set_watch(arm, disarm);
    return cn_test_run(suites, counts, 1, argc > 1 ? argv[1] : NULL) == 0 ? 0 : 1;
}
