#!/bin/sh
# Self-test of check_poller_tx.sh: it must pass on the real tree and FAIL on injected violations.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=${TMPDIR:-/tmp}/cn_poller_tx_selftest.$$
trap 'rm -rf "$T"' EXIT
sh "$ROOT/scripts/check_poller_tx.sh" >/dev/null || { echo "selftest FAIL: clean tree rejected"; exit 1; }
n=0
for inj in 'p->hal->can_tx(p->hal->ctx, f, true);' 'twai_node_transmit(x, y, 0);' 'fsm->hal->can_tx = 0;' '#include "esp_log.h"' 'hal_can_tx(NULL, NULL, 0);'; do
    rm -rf "$T"; mkdir -p "$T"
    cp -r "$ROOT/components/cn_poller/." "$T/"
    printf 'void inj(void){ %s }\n' "$inj" > "$T/src/injected.c"
    if sh "$ROOT/scripts/check_poller_tx.sh" "$T" >/dev/null 2>&1; then echo "selftest FAIL: injected violation not caught: $inj"; exit 1; fi
    n=$((n+1))
done
rm -rf "$T"; mkdir -p "$T/src"
printf 'int x;\n' > "$T/src/a.c"
if sh "$ROOT/scripts/check_poller_tx.sh" "$T" >/dev/null 2>&1; then echo "selftest FAIL: tree without gate path accepted"; exit 1; fi
echo "poller tx checker selftest ok ($n injections caught)"
