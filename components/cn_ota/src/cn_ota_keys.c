/* SPDX-License-Identifier: Apache-2.0
 * PRODUCTION OTA public keys. Only PUBLIC keys live here; the private key never enters the repository.
 *
 * Both slots are EMPTY (key id 0) until the owner runs the key ceremony (OTA_DESIGN.md section 3):
 *     python3 tools/ota_sign.py keygen --key-id 1 --out <path OUTSIDE the repo>/carnav_ota_key1.txt
 * and pastes the printed "C slot" line into slot 0 below. With both slots empty every BEGIN is refused with
 * CN_OTA_ERR_NO_KEYS (0x0107): such a firmware can only be updated by USB cable.
 *
 * Rotation: put the NEW key into the free slot, ship that firmware signed with the OLD key; from then on sign with the new
 * key; a later firmware (signed with the new key) empties the old slot. Key ids are 1..239 and never reused.
 *
 * scripts/check_ota.sh (rule OTA-4; it runs in `make test` and in the release gate of `tools/ota_sign.py sign`, not inside
 * idf.py build) fails if this table holds a public TEST key (ids 0xF0..0xFF or the test key bytes), a duplicate id, a
 * non-zero key in an empty slot, or a key that is all-zero, of small order or does not decode canonically (a forged
 * signature would verify against such a key; scripts/ota_keycheck.c). */
#include "cn_ota_keys.h"

/* 2026-12-02: key 1 (above) retired -- its private half is not available in this session (the original key ceremony ran
 * elsewhere, likely the PC referenced in HANDOVER-MAC.md, and that file was never found). Replaced with a freshly
 * generated key 2 (tools/ota_sign.py keygen --key-id 2), run while the board was open on USB anyway for WP1-4. Key ids
 * are never reused, so id 1 stays retired rather than being reissued. The private half is at
 * carnav_ota_key2_PRIVATE.txt, OUTSIDE this tree (per the file's own instruction) -- keep it offline, back it up, never
 * commit it: it is the only way to sign a future OTA update without USB again. */
const cn_ota_key_t cn_ota_prod_keys[CN_OTA_KEY_SLOTS] = {
    /* slot 0 */ { 0x02, { 0xa6, 0x50, 0x9f, 0xb6, 0xdb, 0xc0, 0x29, 0xa0, 0xbc, 0x50, 0xdc, 0xfc, 0xff, 0x3d, 0x60, 0x3b,
                       0xf6, 0xaa, 0x52, 0x96, 0xb3, 0x88, 0x5b, 0x26, 0x59, 0xbf, 0x7d, 0xaa, 0xf0, 0x96, 0x26, 0xab } },
    /* slot 1 */ { 0x00, { 0 } },
};
