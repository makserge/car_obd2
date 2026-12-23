#!/bin/sh
# INV-4 for the poller: no code in components/cn_poller references the HAL transmit function (cn_hal_t.can_tx),
# the TWAI API or any IDF header. Frames leave only through cn_can_tx_gate_submit (the gate) via ISO-TP.
# Usage: sh scripts/check_poller_tx.sh [dir]   (dir defaults to components/cn_poller; the self-test passes a copy)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DIR=${1:-$ROOT/components/cn_poller}
PAT='can_tx|(^|[^[:alnum:]_])(twai_|esp_|hal_can)|driver/|freertos'
# the gate function name itself is allowed; comment-only lines are skipped
bad=$(grep -rnE "$PAT" "$DIR" --include=*.c --include=*.h 2>/dev/null \
      | sed 's/cn_can_tx_gate_submit//g' | grep -E "$PAT" \
      | grep -vE "^[^:]*:[0-9]+: *(/\*|\*|//)")
if [ -n "$bad" ]; then echo "INV-4 FAIL (poller): forbidden reference in cn_poller:"; echo "$bad"; exit 1; fi
if ! grep -rq "cn_can_tx_gate_submit" "$DIR/src" 2>/dev/null; then echo "INV-4 FAIL (poller): gate path missing"; exit 1; fi
echo "INV-4 poller check ok (no HAL tx / TWAI / IDF reference in cn_poller; frames go through the gate)"
