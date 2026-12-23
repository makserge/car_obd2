#!/bin/sh
# Self test of the INV-4 / INV-11 checks: they must PASS on the repo and FAIL on injected violations.
# Works on a scratch copy (never touches the repo components).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_selftest_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
new_tree() {
    rm -rf "$T/t"
    mkdir -p "$T/t/components" "$T/t/scripts"
    cp -r "$ROOT/components/safety_core" "$ROOT/components/mock_can" "$T/t/components/"
    cp "$ROOT/scripts/check_tx_callers.sh" "$ROOT/scripts/check_ble_deps.sh" "$T/t/scripts/"
}
expect() {   # expect <pass|fail> <script> <label>
    if sh "$T/t/scripts/$2" >"$T/out.txt" 2>&1; then rc=0; else rc=1; fi
    if [ "$1" = pass ] && [ $rc -ne 0 ]; then echo "SELFTEST FAIL: $3 should pass"; cat "$T/out.txt"; fail=1; fi
    if [ "$1" = fail ] && [ $rc -eq 0 ]; then echo "SELFTEST FAIL: $3 should have failed"; fail=1; fi
}
new_tree
expect pass check_tx_callers.sh "clean tree INV-4"
expect pass check_ble_deps.sh "clean tree INV-11"

new_tree; mkdir -p "$T/t/main"
printf '#include "cn_hal.h"\nvoid f(const cn_hal_t *h, const cn_can_frame_t *fr) { h->can_tx (h->ctx, fr, true); }\n' > "$T/t/main/main.c"
expect fail check_tx_callers.sh "can_tx call with a space in main"

new_tree; mkdir -p "$T/t/components/poller"
printf '#include "cn_hal.h"\nint g(const cn_hal_t *h, const cn_can_frame_t *fr) { int (*tx)(void *, const cn_can_frame_t *, bool) = h->can_tx; return tx(h->ctx, fr, true); }\n' > "$T/t/components/poller/p.c"
expect fail check_tx_callers.sh "can_tx alias in another component"

new_tree; mkdir -p "$T/t/components/other"
printf 'extern int twai_transmit(void *, int);\nint h(void) { return twai_transmit(0, 0); }\n' > "$T/t/components/other/t.c"
expect fail check_tx_callers.sh "direct twai_transmit"

new_tree; mkdir -p "$T/t/components/ble_fake/src"
printf '#include "cn_uds_gate.h"\nvoid b(cn_gate_t *g, const cn_can_frame_t *f) { (void)cn_can_tx_gate_submit(g, f); }\n' > "$T/t/components/ble_fake/src/b.c"
expect fail check_ble_deps.sh "ble component calling the gate"

new_tree; mkdir -p "$T/t/components/cn_codec/src"
printf 'int c(void *h) { return ((int (*)(void))0)() + (h == 0); }\n/* can_tx mentioned only in a comment is fine */\n' > "$T/t/components/cn_codec/src/c.c"
expect pass check_ble_deps.sh "codec with only a comment"
printf 'void c2(const void *h) { (void)h->can_tx; }\n' > "$T/t/components/cn_codec/src/c2.c"
expect fail check_ble_deps.sh "codec referencing can_tx"

new_tree; mkdir -p "$T/t/components/ble_fake"
printf 'idf_component_register(SRCS "x.c" REQUIRES safety_core)\n' > "$T/t/components/ble_fake/CMakeLists.txt"
expect fail check_ble_deps.sh "ble component requiring safety_core"
# round-3 M1: check_elf_tx.sh with an nm that ends its lines with CR LF (the Windows xtensa nm.exe seen from WSL). It passed
# vacuously before the CRs were stripped. Stand-in nm programs print fixed symbol tables; the "ELF" is any existing file.
mknm() {   # mknm <name> <line terminator printf escape> <symbol>
    printf '#!/bin/sh\nprintf "42010000 T app_main%s"\nprintf "3fc90000 D s_state%s"\nprintf "42010100 T %s%s"\n' "$2" "$2" "$3" "$2" > "$T/$1"
    chmod +x "$T/$1"
}
printf 'not really an ELF\n' > "$T/fake.elf"
elfcheck() {   # elfcheck <pass|fail> <nm stand-in> <label>
    if NM="$T/$2" sh "$ROOT/scripts/check_elf_tx.sh" --strict "$T/fake.elf" >"$T/out.txt" 2>&1; then rc=0; else rc=1; fi
    if [ "$1" = pass ] && [ $rc -ne 0 ]; then echo "SELFTEST FAIL: $3 should pass"; cat "$T/out.txt"; fail=1; fi
    if [ "$1" = fail ] && [ $rc -eq 0 ]; then echo "SELFTEST FAIL: $3 should have failed"; fail=1; fi
}
mknm nm_lf_clean.sh '\n' cn_ota_init
mknm nm_crlf_clean.sh '\r\n' cn_ota_init
mknm nm_lf_tx.sh '\n' twai_node_transmit
mknm nm_crlf_tx.sh '\r\n' twai_node_transmit
mknm nm_crlf_tx2.sh '\r\n' twai_transmit_v2
mknm nm_crlf_tx3.sh '\r\n' twai_node_transmit_foo
elfcheck pass nm_lf_clean.sh "check_elf_tx.sh with a clean LF nm"
elfcheck pass nm_crlf_clean.sh "check_elf_tx.sh with a clean CR LF nm"
elfcheck fail nm_lf_tx.sh "check_elf_tx.sh with an LF nm that lists twai_node_transmit"
elfcheck fail nm_crlf_tx.sh "check_elf_tx.sh with a CR LF nm that lists twai_node_transmit (round-3 M1)"
elfcheck fail nm_crlf_tx2.sh "check_elf_tx.sh with a CR LF nm that lists twai_transmit_v2"
elfcheck fail nm_crlf_tx3.sh "check_elf_tx.sh with a CR LF nm that lists twai_node_transmit_foo"
[ $fail -eq 0 ] && echo "checks self test ok (INV-4 / INV-11 checks do fail on violations, also with a CR LF nm)"
exit $fail
