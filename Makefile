# Host build and test (gcc/clang). Targets: test (default), sanitize, crosscheck, analyze, clean.
CC      ?= gcc
CFLAGS  ?= -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror
SAN     = -fsanitize=address,undefined -fno-omit-frame-pointer
ROOT    := $(CURDIR)
INC     = -Icomponents/safety_core/include -Icomponents/mock_can/include -Icomponents/hal_esp32s3/include -Icomponents/ble_gatt/include -Itest
SRC     = $(wildcard components/safety_core/src/*.c) $(wildcard components/mock_can/src/*.c)
TSRC    = $(wildcard test/*.c)
BIN     = build/cn_tests
DEFS    = -DCN_TEST_USE_STDIO -DCN_SRC_DIR=\"$(ROOT)/components/safety_core/src\"

.PHONY: test sanitize crosscheck analyze checks clean test-glue

test: $(BIN) checks
	./$(BIN)

$(BIN): $(SRC) $(TSRC) $(wildcard components/*/include/*.h) $(wildcard test/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) $(DEFS) $(INC) $(SRC) $(TSRC) -o $@

sanitize:
	@mkdir -p build
	$(CC) $(CFLAGS) $(SAN) $(DEFS) $(INC) $(SRC) $(TSRC) -o build/cn_tests_san
	./build/cn_tests_san
	sh scripts/test_glue.sh "" sanitize
	sh scripts/test_ota.sh "" sanitize
	sh scripts/test_web.sh "" sanitize

checks:
	sh scripts/selftest_checks.sh
	sh scripts/check_tx_callers.sh
	sh scripts/check_ble_deps.sh
	sh scripts/check_hal_tx.sh
	sh scripts/check_tx_tokens.sh
	sh scripts/check_pins.sh
	sh scripts/check_glue_invariants.sh
	sh scripts/selftest_glue_invariants.sh
	sh scripts/test_glue.sh
	sh scripts/selftest_glue_hold.sh
	sh scripts/check_elf_tx.sh
	sh scripts/test_ota.sh
	sh scripts/test_web.sh

crosscheck:
	sh scripts/crosscheck.sh

# MED-A: hal_esp32s3.c, ble_gatt.c and main.c host-compiled against test/fake_idf (mock, real, real_stby), behavioural tests
test-glue:
	sh scripts/test_glue.sh

analyze:
	sh scripts/crosscheck.sh analyzer

clean:
	rm -rf build

# codec component (cn_codec): own binary linked from cn_codec + harness only (INV-11)
.PHONY: test-codec
test-codec:
	sh scripts/test_codec.sh

# poller component (cn_poller): own binary, see test/poller/run.sh
.PHONY: test-ota
# OTA core (cn_ota) + PC signing tool round trip + OTA invariants (also part of `make test` / `make sanitize`)
test-ota:
	sh scripts/test_ota.sh

.PHONY: test-poller test-poller-sanitize
test-poller:
	sh test/poller/run.sh

test-poller-sanitize:
	sh test/poller/run.sh "" sanitize

# adapter web UI core (components/cn_web) + upload through the real cn_ota with a fake flash + web invariants (also part of `make test`)
.PHONY: test-web
test-web:
	sh scripts/test_web.sh
