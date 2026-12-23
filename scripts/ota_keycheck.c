/* SPDX-License-Identifier: Apache-2.0
 * Host helper of scripts/check_ota.sh (rule OTA-4, 2026-11-19 review M1 / L2). Linked against the tree's own
 * components/cn_ota/src/{cn_ota_keys.c, cn_ota.c, cn_ed25519.c, cn_sha2.c}. Exit 0 only if
 *   1. every non-empty production key slot holds a public key that decodes canonically, is not all-zero and not of small
 *      order (cn_ed25519_pubkey_ok), and every empty slot (id 0) is all-zero;
 *   2. the verifier of this tree behaves: RFC 8032 test 1 verifies, a flipped bit / other message / S + L does not, the
 *      "S = 0, small-order R" forgery against each weak key never verifies, signatures whose first byte is a "magic" value
 *      do not verify, and cn_ota_sig_check returns CN_OTA_ERR_SIGNATURE for them.
 * Lint-level: it catches accidents and the bypasses the review tried, it is not a proof of the verifier. */
#include <stdio.h>
#include <string.h>

#include "cn_ed25519.h"
#include "cn_ota.h"
#include "cn_ota_keys.h"

static int fails;

static void bad(const char *what)
{
    printf("OTA FAIL: %s\n", what);
    fails++;
}

static void hex(const char *s, uint8_t *o, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        (void)sscanf(&s[2 * i], "%2x", &v);
        o[i] = (uint8_t)v;
    }
}

static const char *const WEAK[] = {
    "0000000000000000000000000000000000000000000000000000000000000000",
    "0100000000000000000000000000000000000000000000000000000000000000",
    "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
    "f0ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",   /* y = 3 + p: non-canonical, not small order */
};
static const char *const SMALL_R[] = {
    "0100000000000000000000000000000000000000000000000000000000000000",
    "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "0000000000000000000000000000000000000000000000000000000000000000",
    "0000000000000000000000000000000000000000000000000000000000000080",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
};

int main(void)
{
    /* 1. the production key table */
    for (unsigned i = 0; i < CN_OTA_KEY_SLOTS; i++) {
        const cn_ota_key_t *k = &cn_ota_prod_keys[i];
        uint8_t zero[32];
        memset(zero, 0, sizeof zero);
        bool all_zero = memcmp(k->pub, zero, 32) == 0;
        char m[160];
        if (k->key_id == 0u) {
            if (!all_zero) {
                snprintf(m, sizeof m, "key slot %u is empty (id 0) but holds key bytes", i);
                bad(m);
            }
        } else if (all_zero || !cn_ed25519_pubkey_ok(k->pub)) {
            snprintf(m, sizeof m, "key slot %u (id 0x%02x): the public key is all-zero, of small order or does not decode "
                     "canonically (a forged signature would verify against it)", i, (unsigned)k->key_id);
            bad(m);
        }
    }
    /* 2. the verifier of this tree */
    uint8_t pk[32], sig[64], s2[64];
    hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", pk, 32);
    hex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24"
        "655141438e7a100b", sig, 64);
    if (!cn_ed25519_verify(sig, NULL, 0, pk)) {
        bad("cn_ed25519_verify rejects RFC 8032 test 1");
    }
    memcpy(s2, sig, 64);
    s2[40] ^= 0x04u;
    if (cn_ed25519_verify(s2, NULL, 0, pk)) {
        bad("cn_ed25519_verify accepts a modified signature");
    }
    uint8_t one = 0x72;
    if (cn_ed25519_verify(sig, &one, 1, pk)) {
        bad("cn_ed25519_verify accepts another message");
    }
    for (size_t a = 0; a < sizeof WEAK / sizeof WEAK[0]; a++) {
        uint8_t w[32];
        hex(WEAK[a], w, 32);
        if (cn_ed25519_pubkey_ok(w)) {
            bad("cn_ed25519_pubkey_ok accepts a small-order / non-canonical key");
        }
        for (uint32_t c = 0; c < 16u; c++) {
            uint8_t msg[128];
            memset(msg, 0x41, sizeof msg);
            memcpy(msg, &c, sizeof c);
            for (size_t r = 0; r < sizeof SMALL_R / sizeof SMALL_R[0]; r++) {
                memset(s2, 0, sizeof s2);
                hex(SMALL_R[r], s2, 32);
                if (cn_ed25519_verify(s2, msg, sizeof msg, w)) {
                    bad("cn_ed25519_verify accepts the S = 0 forgery against a small-order key");
                    a = sizeof WEAK / sizeof WEAK[0] - 1u;
                    c = 16u;
                    break;
                }
            }
        }
    }
    /* magic-value signatures (any first byte, constant fill) against the RFC key and through cn_ota_sig_check */
    cn_ota_key_t tab[2];
    memset(tab, 0, sizeof tab);
    tab[0].key_id = 1;
    memcpy(tab[0].pub, pk, 32);
    uint8_t hdr[CN_OTA_HDR_LEN];
    for (unsigned i = 0; i < sizeof hdr; i++) {
        hdr[i] = (uint8_t)(i * 7u + 1u);
    }
    hdr[28] = 1;
    for (unsigned v = 0; v < 256u; v++) {
        for (unsigned i = 0; i < 64u; i++) {
            s2[i] = (uint8_t)(i == 0u ? v : (i * 13u + v) & 0xFFu);
        }
        s2[63] &= 0x0Fu;                                 /* S < L: reach the point arithmetic */
        if (cn_ed25519_verify(s2, hdr, sizeof hdr, pk)) {
            bad("cn_ed25519_verify accepts a constructed signature (magic first byte?)");
            break;
        }
        if (cn_ota_sig_check(tab, 2, hdr, s2) != CN_OTA_ERR_SIGNATURE) {
            bad("cn_ota_sig_check does not return CN_OTA_ERR_SIGNATURE for a wrong signature (magic first byte?)");
            break;
        }
        memset(s2, (int)v, 64);
        s2[63] &= 0x0Fu;
        if (cn_ota_sig_check(tab, 2, hdr, s2) != CN_OTA_ERR_SIGNATURE) {
            bad("cn_ota_sig_check does not return CN_OTA_ERR_SIGNATURE for a constant-fill signature");
            break;
        }
    }
    if (fails == 0) {
        printf("OTA key table and verifier behaviour ok\n");
    }
    return fails == 0 ? 0 : 1;
}
