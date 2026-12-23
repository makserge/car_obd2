/* SPDX-License-Identifier: Apache-2.0
 * Host model of the flash layout and of the ESP-IDF 2nd-stage bootloader slot choice with app rollback
 * (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE), for the power-loss tests of the OTA core.
 *
 * Modelled from the ESP-IDF documentation and the esp_ota_select_entry_t layout (ota_seq, seq_label, ota_state, crc,
 * written in that order; crc over ota_seq only): two otadata entries in two flash sectors, factory + ota_0 + ota_1.
 * Boot: the valid entry (crc ok) with the highest seq selects ota_[(seq-1) % 2]; state NEW -> PENDING_VERIFY and boot;
 * PENDING_VERIFY found at boot (the image never confirmed itself) -> ABORTED, roll back; ABORTED / INVALID skipped; an
 * unbootable image falls back; nothing usable -> factory. This is a MODEL, not the bootloader: on-target behaviour is a
 * bench item (BENCH_CHECKLIST.md "OTA"). Every flash byte written consumes the power budget; at 0 the power fails
 * (the write stops half-way and every later flash operation fails until sim_reboot). */
#ifndef SIM_BOOT_H
#define SIM_BOOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cn_ota.h"

#define SIM_SLOT_BYTES 8192u
#define SIM_FACTORY 2                        /* slot index of the factory app */

typedef enum { SIM_ST_NEW = 0, SIM_ST_PENDING = 1, SIM_ST_VALID = 2, SIM_ST_INVALID = 3, SIM_ST_ABORTED = 4,
               SIM_ST_UNDEFINED = 0x7FFFFFFF } sim_state_t;

typedef struct {
    uint8_t raw[12];                         /* seq u32 | state u32 | crc u32 (crc written LAST) */
} sim_otadata_t;

typedef struct {
    uint8_t data[SIM_SLOT_BYTES];
    uint32_t len;                            /* bytes written */
    uint32_t expect;                         /* image_len given to begin */
    bool complete;                           /* finish() validated a complete image */
    uint32_t version;                        /* version of the complete image (for the asserts) */
} sim_slot_t;

typedef struct {
    sim_slot_t slot[3];                      /* ota_0, ota_1, factory */
    sim_otadata_t od[2];
    int running;                             /* slot index booted */
    bool running_pending;                    /* the running image is PENDING_VERIFY */
    int write_slot;                          /* slot opened by begin, -1 none */
    long budget;                             /* flash bytes left before the power fails; < 0 = unlimited */
    bool dead;                               /* power failed */
    uint32_t pending_version;                /* version recorded for the image being written */
    unsigned n_writes, n_activate;
} sim_t;

void sim_init(sim_t *s, uint32_t factory_version);
cn_ota_flash_t sim_flash(sim_t *s);
/* power back on: run the bootloader model; returns the slot index booted (always a complete image) */
int sim_reboot(sim_t *s);
/* the running image confirms itself (esp_ota_mark_app_valid_cancel_rollback) */
void sim_mark_valid(sim_t *s);
/* the running image failed its self-test (esp_ota_mark_app_invalid_rollback_and_reboot): returns the new boot slot */
int sim_mark_invalid_and_reboot(sim_t *s);
uint32_t sim_running_version(const sim_t *s);

#endif
