/* SPDX-License-Identifier: Apache-2.0
 * The production OTA public-key table (two slots, OTA_DESIGN.md "Keys and rotation"). Defined in src/cn_ota_keys.c.
 * Host tests never link this table: they pass their own table of the PUBLIC TEST KEYS to cn_ota_init. */
#ifndef CN_OTA_KEYS_H
#define CN_OTA_KEYS_H

#include "cn_ota.h"

extern const cn_ota_key_t cn_ota_prod_keys[CN_OTA_KEY_SLOTS];

#endif
