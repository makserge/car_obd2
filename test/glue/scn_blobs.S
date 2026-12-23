/* SPDX-License-Identifier: Apache-2.0
 * Host glue tests (mock build): the scenario CSVs as the symbols that ESP-IDF EMBED_TXTFILES creates (with the trailing NUL).
 * Assembled with -Wa,-I<repo>/protocol/scenarios (scripts/test_glue.sh). */
    .section .rodata
    .global _binary_s01_parked_asleep_csv_start
    .global _binary_s01_parked_asleep_csv_end
_binary_s01_parked_asleep_csv_start:
    .incbin "s01_parked_asleep.csv"
    .byte 0
_binary_s01_parked_asleep_csv_end:
    .global _binary_s02_wake_up_csv_start
    .global _binary_s02_wake_up_csv_end
_binary_s02_wake_up_csv_start:
    .incbin "s02_wake_up.csv"
    .byte 0
_binary_s02_wake_up_csv_end:
    .global _binary_s03_driving_100_csv_start
    .global _binary_s03_driving_100_csv_end
_binary_s03_driving_100_csv_start:
    .incbin "s03_driving_100.csv"
    .byte 0
_binary_s03_driving_100_csv_end:
    .global _binary_s04_dc_fast_120kw_csv_start
    .global _binary_s04_dc_fast_120kw_csv_end
_binary_s04_dc_fast_120kw_csv_start:
    .incbin "s04_dc_fast_120kw.csv"
    .byte 0
_binary_s04_dc_fast_120kw_csv_end:
    .global _binary_s05_ac_11kw_csv_start
    .global _binary_s05_ac_11kw_csv_end
_binary_s05_ac_11kw_csv_start:
    .incbin "s05_ac_11kw.csv"
    .byte 0
_binary_s05_ac_11kw_csv_end:
    .global _binary_s06_cold_battery_csv_start
    .global _binary_s06_cold_battery_csv_end
_binary_s06_cold_battery_csv_start:
    .incbin "s06_cold_battery.csv"
    .byte 0
_binary_s06_cold_battery_csv_end:
    .global _binary_s07_low_12v_csv_start
    .global _binary_s07_low_12v_csv_end
_binary_s07_low_12v_csv_start:
    .incbin "s07_low_12v.csv"
    .byte 0
_binary_s07_low_12v_csv_end:
    .global _binary_s08_ble_link_loss_csv_start
    .global _binary_s08_ble_link_loss_csv_end
_binary_s08_ble_link_loss_csv_start:
    .incbin "s08_ble_link_loss.csv"
    .byte 0
_binary_s08_ble_link_loss_csv_end:
    .global _binary_s09_adapter_fault_csv_start
    .global _binary_s09_adapter_fault_csv_end
_binary_s09_adapter_fault_csv_start:
    .incbin "s09_adapter_fault.csv"
    .byte 0
_binary_s09_adapter_fault_csv_end:
    .global _binary_s10_lock_and_sleep_csv_start
    .global _binary_s10_lock_and_sleep_csv_end
_binary_s10_lock_and_sleep_csv_start:
    .incbin "s10_lock_and_sleep.csv"
    .byte 0
_binary_s10_lock_and_sleep_csv_end:
    .global _binary_s11_ecu_silent_csv_start
    .global _binary_s11_ecu_silent_csv_end
_binary_s11_ecu_silent_csv_start:
    .incbin "s11_ecu_silent.csv"
    .byte 0
_binary_s11_ecu_silent_csv_end:
    .section .note.GNU-stack,"",@progbits
