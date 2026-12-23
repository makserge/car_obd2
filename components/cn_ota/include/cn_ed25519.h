/* SPDX-License-Identifier: Apache-2.0 (this file); the algorithm code in cn_ed25519.c follows TweetNaCl (public domain)
 * Ed25519 signature VERIFICATION only (RFC 8032, pure Ed25519, no pre-hash, no context). Portable C11, constant inputs
 * only (public key, message, signature), no secret data, so no constant-time requirement. No allocation, no platform header.
 * The device never signs: there is no private key and no signing code in the firmware. */
#ifndef CN_ED25519_H
#define CN_ED25519_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CN_ED25519_PUB_LEN 32u
#define CN_ED25519_SIG_LEN 64u

/* true only if sig is a valid Ed25519 signature of msg[0..len) by pub. Rejects S >= L (RFC 8032 5.1.7, malleability),
 * non-canonical encodings of A and R (y >= p, x = 0 with the sign bit), public keys that do not decode or have small
 * order (all-zero, identity, the order 2 / 4 / 8 points: they allow a universal forgery with S = 0), and R of small order. */
bool cn_ed25519_verify(const uint8_t sig[CN_ED25519_SIG_LEN], const uint8_t *msg, size_t len,
                       const uint8_t pub[CN_ED25519_PUB_LEN]);
/* the decode rules above for a public key alone (key-table check, scripts/check_ota.sh rule OTA-4) */
bool cn_ed25519_pubkey_ok(const uint8_t pub[CN_ED25519_PUB_LEN]);

#endif
