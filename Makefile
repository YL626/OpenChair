CC := gcc

WARNFLAGS := -std=c23 -Wall -Wextra -Werror -pedantic
CFLAGS_COMMON := $(WARNFLAGS) -Iinclude -MMD -MP
CFLAGS_PLAIN := $(CFLAGS_COMMON) -O0 -g
CFLAGS_ASAN := $(CFLAGS_COMMON) -O1 -g -fsanitize=address,undefined \
	-fno-sanitize-recover=undefined -fno-omit-frame-pointer
LDFLAGS_ASAN := -fsanitize=address,undefined

BUILD := build
SRC := src
TEST := tests

# src/ui (S8 display/input model) is part of the library; its objects share the
# flat build trees, so ui file names must not collide with src/*.c names.
LIB_SRC := $(filter-out $(SRC)/main.c,$(wildcard $(SRC)/*.c)) $(wildcard $(SRC)/ui/*.c)
LIB_NAMES := $(notdir $(LIB_SRC:.c=.o))
ifneq ($(words $(LIB_NAMES)),$(words $(sort $(LIB_NAMES))))
$(error duplicate object name between src/ and src/ui/)
endif

# Plain (uninstrumented) and ASan/UBSan builds live in separate trees and are never mixed.
PLAIN := $(BUILD)/plain
ASAN := $(BUILD)/asan

PLAIN_LIB_OBJ := $(addprefix $(PLAIN)/,$(LIB_NAMES))
ASAN_LIB_OBJ := $(addprefix $(ASAN)/,$(LIB_NAMES))

# oc_store tests (docs/oc_store_tests.md). Run by test/asan/memcheck, and on
# their own by test-store/asan-store/memcheck-store.
STORE_TESTS := test_store test_store_faults test_store_kill
# oc_spawn tests (S4 slice 1); rules and seams are with test-spawn below.
SPAWN_TESTS := test_spawn test_spawn_faults
# __read_chk: the -O1 ASan tree gets _FORTIFY_SOURCE by default, turning read() into __read_chk.
SPAWN_WRAP := -Wl,--wrap=fork,--wrap=waitpid,--wrap=read,--wrap=__read_chk,--wrap=dup2,--wrap=oc_fd_sys_close_range,--wrap=execv,--wrap=kill,--wrap=_exit
# oc_spawn has no timeout by design, so a regression could hang: bound each run.
SPAWN_TIMEOUT := 120
# oc_fallback_log test (S4 slice 2): fault seams for its file syscalls; rules with test-flog below.
FLOG_WRAP := -Wl,--wrap=write,--wrap=fdatasync,--wrap=fsync,--wrap=openat,--wrap=renameat,--wrap=fstat,--wrap=pread,--wrap=__pread_chk
# Fault-injection seam: the faults binary routes oc_store's write/sync calls
# through __wrap_* functions in tests/test_store_faults.c.
STORE_WRAP := -Wl,--wrap=write,--wrap=pwrite,--wrap=writev,--wrap=pwritev,--wrap=fsync,--wrap=fdatasync
# Deadline multipliers for the multiprocess suites (loose waits, never tight assertions).
ASAN_SCALE := 3
VALGRIND_SCALE := 8
ASAN_ENV := ASAN_OPTIONS=detect_leaks=1:abort_on_error=0 \
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1

.PHONY: all test asan memcheck run soakcheck release test-soaktools soak-smoke clean test-store asan-store memcheck-store \
	test-roles asan-roles test-multiproc asan-multiproc memcheck-multiproc \
	test-stress asan-stress test-live asan-live probe-light memcheck-live test-capture asan-capture memcheck-capture test-m3a asan-m3a memcheck-m3a
.DEFAULT_GOAL := all

all: $(PLAIN)/openchair

test: $(PLAIN)/test_smoke $(PLAIN)/test_sample $(PLAIN)/test_light $(PLAIN)/test_i2c_linux \
		$(PLAIN)/test_ipc_msg $(PLAIN)/test_ipc $(PLAIN)/test_hub_seq $(PLAIN)/test_hub \
		$(PLAIN)/test_backoff $(PLAIN)/test_role_args $(PLAIN)/test_multiproc \
		$(PLAIN)/test_capture_fmt $(PLAIN)/test_capture $(PLAIN)/test_capture_faults \
		$(PLAIN)/test_distance $(PLAIN)/test_position $(PLAIN)/test_reader_backend $(PLAIN)/test_multiproc_live \
		$(PLAIN)/distance_probe $(PLAIN)/light_probe $(PLAIN)/openchair \
		$(addprefix $(PLAIN)/,$(SPAWN_TESTS)) $(PLAIN)/test_fallback_log $(PLAIN)/test_ctl_msg $(PLAIN)/test_ctl_chan $(PLAIN)/test_recovery $(PLAIN)/test_ctl_child $(PLAIN)/test_supervisor test-store test-optic test-fusion test-diag test-ui test-lathist
	./$(PLAIN)/test_smoke
	./$(PLAIN)/test_sample
	./$(PLAIN)/test_light
	./$(PLAIN)/test_i2c_linux
	./$(PLAIN)/test_ipc_msg
	./$(PLAIN)/test_ipc
	./$(PLAIN)/test_hub_seq
	./$(PLAIN)/test_hub
	./$(PLAIN)/test_backoff
	./$(PLAIN)/test_role_args
	./$(PLAIN)/test_multiproc
	./$(PLAIN)/test_capture_fmt
	./$(PLAIN)/test_capture
	./$(PLAIN)/test_capture_faults
	./$(PLAIN)/test_distance
	./$(PLAIN)/test_position
	./$(PLAIN)/test_reader_backend
	timeout $(MP_TIMEOUT) ./$(PLAIN)/test_multiproc_live
	timeout $(SPAWN_TIMEOUT) ./$(PLAIN)/test_spawn
	timeout $(SPAWN_TIMEOUT) ./$(PLAIN)/test_spawn_faults
	timeout $(SPAWN_TIMEOUT) ./$(PLAIN)/test_fallback_log
	./$(PLAIN)/test_ctl_msg
	./$(PLAIN)/test_ctl_chan
	./$(PLAIN)/test_recovery
	timeout $(MP_TIMEOUT) ./$(PLAIN)/test_ctl_child
	timeout $(MP_TIMEOUT) ./$(PLAIN)/test_supervisor

asan: $(ASAN)/test_smoke $(ASAN)/test_sample $(ASAN)/test_light $(ASAN)/test_i2c_linux \
		$(ASAN)/test_ipc_msg $(ASAN)/test_ipc $(ASAN)/test_hub_seq $(ASAN)/test_hub \
		$(ASAN)/test_backoff $(ASAN)/test_role_args $(ASAN)/test_multiproc \
		$(ASAN)/test_capture_fmt $(ASAN)/test_capture $(ASAN)/test_capture_faults \
		$(ASAN)/test_distance $(ASAN)/test_position $(ASAN)/test_reader_backend $(ASAN)/test_multiproc_live \
		$(ASAN)/openchair $(addprefix $(ASAN)/,$(SPAWN_TESTS)) $(ASAN)/test_fallback_log $(ASAN)/test_ctl_msg $(ASAN)/test_ctl_chan $(ASAN)/test_recovery $(ASAN)/test_ctl_child $(ASAN)/test_supervisor asan-store asan-optic asan-fusion asan-diag asan-ui asan-lathist
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=0 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
		./$(ASAN)/test_smoke
	$(ASAN_ENV) ./$(ASAN)/test_sample
	$(ASAN_ENV) ./$(ASAN)/test_light
	$(ASAN_ENV) ./$(ASAN)/test_i2c_linux
	$(ASAN_ENV) ./$(ASAN)/test_ipc_msg
	$(ASAN_ENV) ./$(ASAN)/test_ipc
	$(ASAN_ENV) ./$(ASAN)/test_hub_seq
	$(ASAN_ENV) ./$(ASAN)/test_hub
	$(ASAN_ENV) ./$(ASAN)/test_backoff
	$(ASAN_ENV) ./$(ASAN)/test_role_args
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) ./$(ASAN)/test_multiproc
	$(ASAN_ENV) ./$(ASAN)/test_capture_fmt
	$(ASAN_ENV) ./$(ASAN)/test_capture
	$(ASAN_ENV) ./$(ASAN)/test_capture_faults
	$(ASAN_ENV) ./$(ASAN)/test_distance
	$(ASAN_ENV) ./$(ASAN)/test_position
	$(ASAN_ENV) ./$(ASAN)/test_reader_backend
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$(ASAN)/test_multiproc_live
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(SPAWN_TIMEOUT) ./$(ASAN)/test_spawn
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(SPAWN_TIMEOUT) ./$(ASAN)/test_spawn_faults
	$(ASAN_ENV) timeout $(SPAWN_TIMEOUT) ./$(ASAN)/test_fallback_log
	$(ASAN_ENV) ./$(ASAN)/test_ctl_msg
	$(ASAN_ENV) ./$(ASAN)/test_ctl_chan
	$(ASAN_ENV) ./$(ASAN)/test_recovery
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$(ASAN)/test_ctl_child
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(ASAN_SUP_TIMEOUT) ./$(ASAN)/test_supervisor



memcheck: $(PLAIN)/test_smoke $(PLAIN)/openchair memcheck-store memcheck-optic memcheck-fusion memcheck-diag memcheck-ui memcheck-lathist
	@command -v valgrind >/dev/null || { echo "memcheck: valgrind not installed" >&2; exit 1; }
	valgrind --error-exitcode=1 --leak-check=full --errors-for-leak-kinds=definite,possible \
		--trace-children=yes --log-file=$(BUILD)/valgrind-%p.log ./$(PLAIN)/test_smoke
	@echo "memcheck: no errors; logs in $(BUILD)/valgrind-*.log"

test-store: $(addprefix $(PLAIN)/,$(STORE_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-store: $(addprefix $(ASAN)/,$(STORE_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

# Valgrind errors exit 99 so they are reported separately from test failures.
memcheck-store: $(addprefix $(PLAIN)/,$(STORE_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-store: valgrind not installed" >&2; exit 1; }
	@verr=0; tfail=0; for t in $^; do \
		valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
			--log-file=$(BUILD)/valgrind-store-%p.log ./$$t; st=$$?; \
		if [ $$st -eq 99 ]; then verr=1; elif [ $$st -ne 0 ]; then tfail=1; fi; \
	done; \
	echo "memcheck-store: valgrind errors: $$verr, test failures: $$tfail; logs in $(BUILD)/valgrind-store-*.log"; \
	[ $$verr -eq 0 ] && [ $$tfail -eq 0 ]

# S5 optical analysis tests (pure logic, deterministic SYNTHETIC samples only;
# no hardware, sockets or files). Also run by test, asan and memcheck.
.PHONY: test-optic asan-optic memcheck-optic
OPTIC_TESTS := test_pulse test_flash
$(addprefix $(PLAIN)/,$(OPTIC_TESTS)) $(addprefix $(ASAN)/,$(OPTIC_TESTS)): $(TEST)/optic_synth.h

test-optic: $(addprefix $(PLAIN)/,$(OPTIC_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-optic: $(addprefix $(ASAN)/,$(OPTIC_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-optic: $(addprefix $(PLAIN)/,$(OPTIC_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-optic: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

# S6.1 fusion core tests (pure logic, deterministic SYNTHETIC samples only;
# no hardware, sockets or files). Also run by test, asan and memcheck.
.PHONY: test-fusion asan-fusion memcheck-fusion
$(PLAIN)/test_fusion $(ASAN)/test_fusion: $(TEST)/optic_synth.h

test-fusion: $(PLAIN)/test_fusion
	./$<

asan-fusion: $(ASAN)/test_fusion
	$(ASAN_ENV) ./$<

memcheck-fusion: $(PLAIN)/test_fusion
	@command -v valgrind >/dev/null || { echo "memcheck-fusion: valgrind not installed" >&2; exit 1; }
	valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible ./$<

# S10.3 (#39) bounded latency histogram (pure logic). Also run by test, asan and memcheck.
# The evaluation tools (tools/eval, Python, host-side only) have their own target.
.PHONY: test-lathist asan-lathist memcheck-lathist test-evaltools
test-lathist: $(PLAIN)/test_lathist
	./$<

asan-lathist: $(ASAN)/test_lathist
	$(ASAN_ENV) ./$<

memcheck-lathist: $(PLAIN)/test_lathist
	@command -v valgrind >/dev/null || { echo "memcheck-lathist: valgrind not installed" >&2; exit 1; }
	valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible ./$<

test-evaltools:
	python3 -I -m unittest discover -s tools/eval/tests -t tools/eval -v

# S10.5 (#39): single-process THREADED comparison baseline for Mechanism E.
# EXPERIMENT ONLY: bench/ is outside src/, so LIB_SRC never includes it and the
# openchair executable is unchanged. Same compiler flags as the plain build
# (CFLAGS_PLAIN, as `make release`). tools/eval/BASELINE.md has the method.
.PHONY: baseline test-baseline asan-baseline tsan-baseline memcheck-baseline baseline-compare
BASELINE_DIR := bench/baseline
BASELINE_SRC := $(BASELINE_DIR)/oc_baseline.c $(BASELINE_DIR)/oc_bq.c
TSAN := $(BUILD)/tsan
CFLAGS_TSAN := $(CFLAGS_COMMON) -O1 -g -fsanitize=thread -fno-omit-frame-pointer
TSAN_LIB_OBJ := $(addprefix $(TSAN)/,$(LIB_NAMES))
BASELINE_TEST := python3 -I -m unittest discover -s $(BASELINE_DIR) -p 'test_baseline*.py' -v

baseline: $(PLAIN)/oc_baseline

$(PLAIN)/oc_baseline: $(BASELINE_SRC) $(BASELINE_DIR)/oc_bq.h $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -I$(BASELINE_DIR) $(BASELINE_SRC) $(PLAIN_LIB_OBJ) -pthread -o $@

$(PLAIN)/test_bq: $(BASELINE_DIR)/test_bq.c $(BASELINE_DIR)/oc_bq.c $(BASELINE_DIR)/oc_bq.h | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -I$(BASELINE_DIR) $(BASELINE_DIR)/test_bq.c $(BASELINE_DIR)/oc_bq.c -pthread -o $@

$(ASAN)/oc_baseline: $(BASELINE_SRC) $(BASELINE_DIR)/oc_bq.h $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -I$(BASELINE_DIR) $(BASELINE_SRC) $(ASAN_LIB_OBJ) -pthread -o $@

$(ASAN)/test_bq: $(BASELINE_DIR)/test_bq.c $(BASELINE_DIR)/oc_bq.c $(BASELINE_DIR)/oc_bq.h | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -I$(BASELINE_DIR) $(BASELINE_DIR)/test_bq.c $(BASELINE_DIR)/oc_bq.c -pthread -o $@

$(TSAN):
	mkdir -p $@

$(TSAN)/%.o: $(SRC)/%.c | $(TSAN)
	$(CC) $(CFLAGS_TSAN) -c $< -o $@

$(TSAN)/%.o: $(SRC)/ui/%.c | $(TSAN)
	$(CC) $(CFLAGS_TSAN) -c $< -o $@

$(TSAN)/oc_baseline: $(BASELINE_SRC) $(BASELINE_DIR)/oc_bq.h $(TSAN_LIB_OBJ) | $(TSAN)
	$(CC) $(CFLAGS_TSAN) -fsanitize=thread -I$(BASELINE_DIR) $(BASELINE_SRC) $(TSAN_LIB_OBJ) -pthread -o $@

$(TSAN)/test_bq: $(BASELINE_DIR)/test_bq.c $(BASELINE_DIR)/oc_bq.c $(BASELINE_DIR)/oc_bq.h | $(TSAN)
	$(CC) $(CFLAGS_TSAN) -fsanitize=thread -I$(BASELINE_DIR) $(BASELINE_DIR)/test_bq.c $(BASELINE_DIR)/oc_bq.c -pthread -o $@

test-baseline: $(PLAIN)/test_bq $(PLAIN)/oc_baseline
	./$(PLAIN)/test_bq
	OC_BASELINE_BIN=$(abspath $(PLAIN)/oc_baseline) $(BASELINE_TEST)

asan-baseline: $(ASAN)/test_bq $(ASAN)/oc_baseline
	$(ASAN_ENV) ./$(ASAN)/test_bq
	$(ASAN_ENV) OC_BASELINE_BIN=$(abspath $(ASAN)/oc_baseline) OC_BASELINE_SCALE=$(ASAN_SCALE) $(BASELINE_TEST)

tsan-baseline: $(TSAN)/test_bq $(TSAN)/oc_baseline
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 ./$(TSAN)/test_bq
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 OC_BASELINE_BIN=$(abspath $(TSAN)/oc_baseline) \
		OC_BASELINE_SCALE=$(ASAN_SCALE) $(BASELINE_TEST)

memcheck-baseline: $(PLAIN)/test_bq $(PLAIN)/oc_baseline
	@command -v valgrind >/dev/null || { echo "memcheck-baseline: valgrind not installed" >&2; exit 1; }
	valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible ./$(PLAIN)/test_bq
	OC_BASELINE_BIN=$(abspath $(PLAIN)/oc_baseline) OC_BASELINE_VALGRIND=1 OC_BASELINE_SCALE=$(VALGRIND_SCALE) \
		$(BASELINE_TEST)

# Short host comparison demonstration (SIMULATED; minutes, not the final campaign).
baseline-compare: $(PLAIN)/oc_baseline $(PLAIN)/openchair
	@test -n "$(OUT)" || { echo "usage: make baseline-compare OUT=<new dir>" >&2; exit 2; }
	python3 tools/eval/baseline_compare.py --mp-exe $(abspath $(PLAIN)/openchair) \
		--bl-exe $(abspath $(PLAIN)/oc_baseline) --out $(abspath $(OUT))

# S10.6 (#41): diagnostic-accuracy evaluation harness. EVALUATION TOOLING ONLY:
# bench/accuracy is outside src/, so openchair is unchanged. The C driver feeds
# SIMULATED streams (tests/optic_synth.h) through the production oc_dsess with
# default thresholds; ground truth comes from bench/accuracy/accuracy.py, never
# from the decoder. Method: bench/accuracy/ACCURACY.md.
.PHONY: accuracy test-accuracy asan-accuracy memcheck-accuracy accuracy-eval
ACC_DIR := bench/accuracy
ACC_TEST := python3 -I -m unittest discover -s $(ACC_DIR) -p 'test_accuracy*.py' -v
ACC_SEED ?= 370

accuracy: $(PLAIN)/oc_accuracy

$(PLAIN)/oc_accuracy: $(ACC_DIR)/oc_accuracy.c $(TEST)/optic_synth.h $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -I$(TEST) $(ACC_DIR)/oc_accuracy.c $(PLAIN_LIB_OBJ) -o $@

$(ASAN)/oc_accuracy: $(ACC_DIR)/oc_accuracy.c $(TEST)/optic_synth.h $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -I$(TEST) $(ACC_DIR)/oc_accuracy.c $(ASAN_LIB_OBJ) -o $@

test-accuracy: $(PLAIN)/oc_accuracy
	OC_ACCURACY_BIN=$(abspath $(PLAIN)/oc_accuracy) $(ACC_TEST)

asan-accuracy: $(ASAN)/oc_accuracy
	$(ASAN_ENV) OC_ACCURACY_BIN=$(abspath $(ASAN)/oc_accuracy) $(ACC_TEST)

memcheck-accuracy: $(PLAIN)/oc_accuracy
	@command -v valgrind >/dev/null || { echo "memcheck-accuracy: valgrind not installed" >&2; exit 1; }
	OC_ACCURACY_BIN=$(abspath $(PLAIN)/oc_accuracy) OC_ACCURACY_VALGRIND=1 $(ACC_TEST)

# Full seeded host evaluation into a NEW directory (seconds; SIMULATED only).
accuracy-eval: $(PLAIN)/oc_accuracy
	@test -n "$(OUT)" || { echo "usage: make accuracy-eval OUT=<new dir> [ACC_SEED=370]" >&2; exit 2; }
	python3 -I $(ACC_DIR)/accuracy.py run --exe $(abspath $(PLAIN)/oc_accuracy) --seed $(ACC_SEED) \
		--out $(abspath $(OUT))

# S7 controller registry, diagnostic decision, result codec, result storage over a real
# oc_store in a temporary directory, and the in-hub lifecycle (SYNTHETIC fixtures and the
# shipped registry; no hardware). Also run by test, asan and memcheck.
.PHONY: test-diag asan-diag memcheck-diag
DIAG_TESTS := test_ctrl test_diag test_diag_fmt test_diag_store test_dsess
$(PLAIN)/test_dsess $(ASAN)/test_dsess: $(TEST)/optic_synth.h

test-diag: $(addprefix $(PLAIN)/,$(DIAG_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-diag: $(addprefix $(ASAN)/,$(DIAG_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-diag: $(addprefix $(PLAIN)/,$(DIAG_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-diag: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

# S8 display model, debounced input and list navigation, and the S9.1 UI state
# machine oc_app (host-only: memory/text display backends, SIMULATED button
# levels, real oc_dsess/oc_diag_manual behind a fake hub; no GPIO, no PiTFT).
# Also run by test, asan and memcheck.
.PHONY: test-ui asan-ui memcheck-ui
UI_TESTS := test_disp test_input test_ui_list test_app test_hub_ui test_pitft

test-ui: $(addprefix $(PLAIN)/,$(UI_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-ui: $(addprefix $(ASAN)/,$(UI_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-ui: $(addprefix $(PLAIN)/,$(UI_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-ui: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

# S9.2 host-only measurement: start-up history scan over a full evidence stream,
# store reopen, forced-sync append. Same flags as openchair. Not a test; not Pi evidence.
.PHONY: bench-hist
bench-hist: $(PLAIN)/bench_hist
	./$<

$(PLAIN)/bench_hist: $(TEST)/bench_hist.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) $< $(PLAIN_LIB_OBJ) -o $@

# S9.2 UI in the real hub (--ui cli; keys on stdin, SCREEN lines on stdout) with
# SIMULATED readers; one --input live hub without readers. Dedicated suite, not
# part of `make test`. Valgrind relaxes timing-dependent outcomes.
.PHONY: test-ui-mp asan-ui-mp memcheck-ui-mp
test-ui-mp: $(PLAIN)/test_multiproc_ui
	timeout $(MP_TIMEOUT) ./$<

asan-ui-mp: $(ASAN)/test_multiproc_ui
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

memcheck-ui-mp: $(PLAIN)/test_multiproc_ui $(PLAIN)/openchair
	@command -v valgrind >/dev/null || { echo "memcheck-ui-mp: valgrind not installed" >&2; exit 1; }
	rm -f $(BUILD)/valgrind-uimp-*.log
	OC_TEST_UNDER_VALGRIND=1 OC_TEST_TIME_SCALE=$(VALGRIND_SCALE) timeout $$(( $(MP_TIMEOUT) * 4 )) \
		valgrind --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
		--trace-children=yes --child-silent-after-fork=no --log-file=$(BUILD)/valgrind-uimp-%p.log \
		./$(PLAIN)/test_multiproc_ui
	@echo "memcheck-ui-mp: no errors; logs in $(BUILD)/valgrind-uimp-*.log"

# S6.2 position-gated capture through the real hub (three processes, SIMULATED,
# SYNTHETIC test profile; not hardware or controller evidence). Dedicated suite,
# not part of `make test`. Valgrind relaxes timing-dependent outcomes.
.PHONY: test-fusion-mp asan-fusion-mp memcheck-fusion-mp
test-fusion-mp: $(PLAIN)/test_multiproc_fusion
	timeout $(MP_TIMEOUT) ./$<

asan-fusion-mp: $(ASAN)/test_multiproc_fusion
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

memcheck-fusion-mp: $(PLAIN)/test_multiproc_fusion $(PLAIN)/openchair
	@command -v valgrind >/dev/null || { echo "memcheck-fusion-mp: valgrind not installed" >&2; exit 1; }
	rm -f $(BUILD)/valgrind-fusmp-*.log
	OC_TEST_UNDER_VALGRIND=1 OC_TEST_TIME_SCALE=$(VALGRIND_SCALE) timeout $$(( $(MP_TIMEOUT) * 4 )) \
		valgrind --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
		--trace-children=yes --child-silent-after-fork=no --log-file=$(BUILD)/valgrind-fusmp-%p.log \
		./$(PLAIN)/test_multiproc_fusion
	@echo "memcheck-fusion-mp: no errors; logs in $(BUILD)/valgrind-fusmp-*.log"

# oc_sample codec tests (no hardware, no storage dependency).
.PHONY: test-sample asan-sample memcheck-sample

test-sample: $(PLAIN)/test_sample
	./$<

asan-sample: $(ASAN)/test_sample
	$(ASAN_ENV) ./$<

memcheck-sample: $(PLAIN)/test_sample
	@command -v valgrind >/dev/null || { echo "memcheck-sample: valgrind not installed" >&2; exit 1; }
	valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible ./$<

# ADS1115 light reader tests (SIMULATED I2C only; no hardware. Sources use enum oc_origin from oc_store.h and
# every test links all of src/, so oc_store must compile).
# test_i2c_linux wraps ioctl to script I2C_FUNCS / I2C_RDWR.
.PHONY: test-light asan-light memcheck-light
$(PLAIN)/test_i2c_linux $(ASAN)/test_i2c_linux: LDWRAP := -Wl,--wrap=ioctl
LIGHT_TESTS := test_light test_i2c_linux

test-light: $(addprefix $(PLAIN)/,$(LIGHT_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-light: $(addprefix $(ASAN)/,$(LIGHT_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-light: $(addprefix $(PLAIN)/,$(LIGHT_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-light: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

# IPC tests: control-message codec (pure) and the AF_UNIX SOCK_SEQPACKET
# transport over REAL sockets in a private tmp dir. Sensor data is SIMULATED;
# no hardware. test_ipc wraps connect/send/recvmsg as fault-injection seams
# (default mode: call the real function).
.PHONY: test-ipc asan-ipc memcheck-ipc
$(PLAIN)/test_ipc $(ASAN)/test_ipc: LDWRAP := -Wl,--wrap=connect,--wrap=send,--wrap=recvmsg
IPC_TESTS := test_ipc_msg test_ipc

test-ipc: $(addprefix $(PLAIN)/,$(IPC_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-ipc: $(addprefix $(ASAN)/,$(IPC_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-ipc: $(addprefix $(PLAIN)/,$(IPC_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-ipc: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

# Hub receiver tests: pure sequence tracker, and the hub over REAL AF_UNIX
# SOCK_SEQPACKET sockets with SIMULATED samples (no hardware). test_hub wraps
# send() to inject one ACK send failure (default: call the real send).
.PHONY: test-hub asan-hub memcheck-hub
$(PLAIN)/test_hub $(ASAN)/test_hub: LDWRAP := -Wl,--wrap=send
HUB_TESTS := test_hub_seq test_hub

test-hub: $(addprefix $(PLAIN)/,$(HUB_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-hub: $(addprefix $(ASAN)/,$(HUB_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-hub: $(addprefix $(PLAIN)/,$(HUB_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-hub: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

# S3C role units (backoff, simulated source, option parsing) and the multiprocess
# suites. Every sample is SIMULATED. The CORE suite is part of `make test` / `make asan`;
# the STRESS suite (descriptor exhaustion, same-instance respawn) is separate and
# heavier. timeout(1) is the outer hard limit on top of the suites' own deadlines.
ROLE_TESTS := test_backoff test_role_args test_reader_backend
MP_TIMEOUT := 300
# Stage 2C: ASan test_supervisor alone took 322 s on the host (2026-12-07,
# evidence integration-stage2c/14) after the Stage 2B cases; a hang guard, not an assertion.
ASAN_SUP_TIMEOUT := 900

test-roles: $(addprefix $(PLAIN)/,$(ROLE_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-roles: $(addprefix $(ASAN)/,$(ROLE_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

test-multiproc: $(PLAIN)/test_multiproc
	timeout $(MP_TIMEOUT) ./$<

asan-multiproc: $(ASAN)/test_multiproc
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

test-stress: $(PLAIN)/test_multiproc_stress
	timeout $(MP_TIMEOUT) ./$<

asan-stress: $(ASAN)/test_multiproc_stress
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

# M3-B input-mode scenarios (real processes; no hardware is read, see the test header).
test-live: $(PLAIN)/test_multiproc_live
	timeout $(MP_TIMEOUT) ./$<

asan-live: $(ASAN)/test_multiproc_live
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

memcheck-live: $(PLAIN)/test_multiproc_live $(PLAIN)/openchair
	@command -v valgrind >/dev/null || { echo "memcheck-live: valgrind not installed" >&2; exit 1; }
	rm -f $(BUILD)/valgrind-live-*.log
	OC_TEST_UNDER_VALGRIND=1 OC_TEST_TIME_SCALE=$(VALGRIND_SCALE) timeout $$(( $(MP_TIMEOUT) * 4 )) \
		valgrind --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
		--trace-children=yes --child-silent-after-fork=no --log-file=$(BUILD)/valgrind-live-%p.log \
		./$(PLAIN)/test_multiproc_live
	@echo "memcheck-live: no errors; logs in $(BUILD)/valgrind-live-*.log"

# Valgrind: role units, then the core multiprocess suite with every exec'd child
# traced (per-pid logs in build/valgrind-mp-*.log). Instrumentation-sensitive
# assertions (CPU time, exact descriptor counts) are skipped via
# OC_TEST_UNDER_VALGRIND; deadlines are scaled by VALGRIND_SCALE.
memcheck-multiproc: $(addprefix $(PLAIN)/,$(ROLE_TESTS)) $(PLAIN)/test_multiproc $(PLAIN)/openchair
	@command -v valgrind >/dev/null || { echo "memcheck-multiproc: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $(addprefix $(PLAIN)/,$(ROLE_TESTS)); do valgrind -q --error-exitcode=99 \
		--leak-check=full --errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; \
	[ $$rc -eq 0 ] || exit $$rc
	rm -f $(BUILD)/valgrind-mp-*.log
	OC_TEST_UNDER_VALGRIND=1 OC_TEST_TIME_SCALE=$(VALGRIND_SCALE) timeout $$(( $(MP_TIMEOUT) * 4 )) \
		valgrind --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
		--trace-children=yes --child-silent-after-fork=no --log-file=$(BUILD)/valgrind-mp-%p.log \
		./$(PLAIN)/test_multiproc
	@echo "memcheck-multiproc: no errors; logs in $(BUILD)/valgrind-mp-*.log"

# M3-A: hub-to-oc_store integration (SIMULATED samples; software-only, NOT M3 evidence).
# Units/in-process (capture format, capture over a real oc_store, injected storage
# failures) are part of `make test` / `make asan`. The multiprocess suite (real hub
# with capture + two reader processes, EFBIG, hub SIGKILL recovery) is dedicated:
# test-m3a / asan-m3a / memcheck-m3a. The capture directory is persistent evidence
# and is kept on failure; only directories the harness created are ever deleted.
CAPTURE_TESTS := test_capture_fmt test_capture test_capture_faults

test-capture: $(addprefix $(PLAIN)/,$(CAPTURE_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-capture: $(addprefix $(ASAN)/,$(CAPTURE_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-capture: $(addprefix $(PLAIN)/,$(CAPTURE_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-capture: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

test-m3a: $(PLAIN)/test_multiproc_capture
	timeout $(MP_TIMEOUT) ./$<

asan-m3a: $(ASAN)/test_multiproc_capture
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

# CPU time and exact descriptor counts are skipped under Valgrind; deadlines are scaled.
# Per-pid logs for the test and every exec'd child: build/valgrind-m3a-*.log.
memcheck-m3a: $(PLAIN)/test_multiproc_capture $(PLAIN)/openchair
	@command -v valgrind >/dev/null || { echo "memcheck-m3a: valgrind not installed" >&2; exit 1; }
	rm -f $(BUILD)/valgrind-m3a-*.log
	OC_TEST_UNDER_VALGRIND=1 OC_TEST_TIME_SCALE=$(VALGRIND_SCALE) timeout $$(( $(MP_TIMEOUT) * 4 )) \
		valgrind --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
		--trace-children=yes --child-silent-after-fork=no --log-file=$(BUILD)/valgrind-m3a-%p.log \
		./$(PLAIN)/test_multiproc_capture
	@echo "memcheck-m3a: no errors; logs in $(BUILD)/valgrind-m3a-*.log"

# VL6180X distance reader tests (SIMULATED I2C only; no hardware).
.PHONY: test-distance asan-distance memcheck-distance

test-distance: $(PLAIN)/test_distance
	./$<

asan-distance: $(ASAN)/test_distance
	$(ASAN_ENV) ./$<

memcheck-distance: $(PLAIN)/test_distance
	@command -v valgrind >/dev/null || { echo "memcheck-distance: valgrind not installed" >&2; exit 1; }
	valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible ./$<

# Placement/stability gate tests (pure computation; SIMULATED samples).
.PHONY: test-position asan-position memcheck-position

test-position: $(PLAIN)/test_position
	./$<

asan-position: $(ASAN)/test_position
	$(ASAN_ENV) ./$<

memcheck-position: $(PLAIN)/test_position
	@command -v valgrind >/dev/null || { echo "memcheck-position: valgrind not installed" >&2; exit 1; }
	valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible ./$<

# Live VL6180X probe (docs/vl6180x.md). Builds anywhere; reads hardware only
# on a Pi: ./build/plain/distance_probe /dev/i2c-1 50 100
.PHONY: probe
probe: $(PLAIN)/distance_probe

$(PLAIN)/distance_probe: tools/distance_probe.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) $< $(PLAIN_LIB_OBJ) -o $@

# Live ADS1115 / ALS-PT19 probe (docs/light_probe.md). Builds anywhere; reads hardware only
# on a Pi: ./build/plain/light_probe /dev/i2c-1 200 20
probe-light: $(PLAIN)/light_probe

$(PLAIN)/light_probe: tools/light_probe.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) $< $(PLAIN_LIB_OBJ) -o $@

# Stage 2C PiTFT bring-up (docs/stage2c_pi.md): framebuffer metadata, a test screen
# through oc_fbdev, debounced presses through oc_gpio_btn. Builds anywhere; touches
# hardware only on the Pi. Not a test.
.PHONY: probe-pitft
probe-pitft: $(PLAIN)/pitft_probe

$(PLAIN)/pitft_probe: tools/pitft_probe.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) $< $(PLAIN_LIB_OBJ) -o $@

# S4 slice 1: oc_spawn (fork/exec with the control channel on fd 3) over REAL
# fork/exec of tests/spawn_helper, which reports its post-exec descriptors and
# signal state over fd 3. No hardware. test_spawn_faults wraps fork, waitpid and
# the close_range wrapper (src/oc_fd_sys.c) to force failure and fallback paths.
# The helper is a fixture, built uninstrumented and shared by both trees so that
# sanitizer runtimes cannot add descriptors to what it reports. Valgrind does not
# trace the exec'd helper (it would add its own descriptors).
.PHONY: test-spawn asan-spawn memcheck-spawn

test-spawn: $(addprefix $(PLAIN)/,$(SPAWN_TESTS))
	@rc=0; for t in $^; do timeout $(SPAWN_TIMEOUT) ./$$t || rc=1; done; exit $$rc

asan-spawn: $(addprefix $(ASAN)/,$(SPAWN_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(SPAWN_TIMEOUT) ./$$t || rc=1; done; exit $$rc

memcheck-spawn: $(addprefix $(PLAIN)/,$(SPAWN_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-spawn: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do OC_TEST_UNDER_VALGRIND=1 OC_TEST_TIME_SCALE=$(VALGRIND_SCALE) \
		timeout $$(( $(SPAWN_TIMEOUT) * 4 )) valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
		./$$t || rc=1; done; exit $$rc

$(PLAIN)/test_spawn_faults $(ASAN)/test_spawn_faults: LDWRAP := $(SPAWN_WRAP)

$(PLAIN)/spawn_helper: $(TEST)/spawn_helper.c | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) $< -o $@

$(PLAIN)/test_spawn $(PLAIN)/test_spawn_faults: $(PLAIN)/test_%: $(TEST)/test_%.c $(TEST)/test_util.h $(PLAIN)/spawn_helper $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -DSPAWN_HELPER='"./$(PLAIN)/spawn_helper"' $< $(PLAIN_LIB_OBJ) \
		$(LDWRAP) -o $@

$(ASAN)/test_spawn $(ASAN)/test_spawn_faults: $(ASAN)/test_%: $(TEST)/test_%.c $(TEST)/test_util.h $(PLAIN)/spawn_helper $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -DSPAWN_HELPER='"./$(PLAIN)/spawn_helper"' $< $(ASAN_LIB_OBJ) \
		$(LDWRAP) -o $@

# S4 slice 2: oc_fallback_log over a real temporary directory, deterministic
# injected clocks, link-time seams for write/fdatasync/fsync/openat/renameat
# (pass-through unless armed) and a real RLIMIT_FSIZE failure. No hardware.
.PHONY: test-flog asan-flog memcheck-flog
$(PLAIN)/test_fallback_log $(ASAN)/test_fallback_log: LDWRAP := $(FLOG_WRAP)

test-flog: $(PLAIN)/test_fallback_log
	timeout $(SPAWN_TIMEOUT) ./$<

asan-flog: $(ASAN)/test_fallback_log
	$(ASAN_ENV) timeout $(SPAWN_TIMEOUT) ./$<

memcheck-flog: $(PLAIN)/test_fallback_log
	@command -v valgrind >/dev/null || { echo "memcheck-flog: valgrind not installed" >&2; exit 1; }
	timeout $$(( $(SPAWN_TIMEOUT) * 4 )) valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$<

# S4 slice 3: supervisor <-> child control-message codec (pure; one scenario
# uses a real SOCK_SEQPACKET socketpair to check the MSG_TRUNC receive rule).
.PHONY: test-ctl asan-ctl memcheck-ctl
# S4 slice 4A adds the control-channel transport (test_ctl_chan, real
# socketpairs plus pass-through recvmsg/ioctl/send seams).
CTL_TESTS := test_ctl_msg test_ctl_chan
test-ctl: $(addprefix $(PLAIN)/,$(CTL_TESTS))
	@rc=0; for t in $^; do ./$$t || rc=1; done; exit $$rc

asan-ctl: $(addprefix $(ASAN)/,$(CTL_TESTS))
	@rc=0; for t in $^; do $(ASAN_ENV) ./$$t || rc=1; done; exit $$rc

memcheck-ctl: $(addprefix $(PLAIN)/,$(CTL_TESTS))
	@command -v valgrind >/dev/null || { echo "memcheck-ctl: valgrind not installed" >&2; exit 1; }
	@rc=0; for t in $^; do valgrind -q --error-exitcode=99 --leak-check=full \
		--errors-for-leak-kinds=definite,possible ./$$t || rc=1; done; exit $$rc

# S4 slice 5A: the recovery policy (pure, deterministic timestamps).
.PHONY: test-recovery asan-recovery memcheck-recovery
test-recovery: $(PLAIN)/test_recovery
	./$<

asan-recovery: $(ASAN)/test_recovery
	$(ASAN_ENV) ./$<

memcheck-recovery: $(PLAIN)/test_recovery
	@command -v valgrind >/dev/null || { echo "memcheck-recovery: valgrind not installed" >&2; exit 1; }
	valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible ./$<

# S4 slice 4B: real supervised hub/reader processes driven over fd 3.
.PHONY: test-ctl-child asan-ctl-child
test-ctl-child: $(PLAIN)/test_ctl_child
	timeout $(MP_TIMEOUT) ./$<

asan-ctl-child: $(ASAN)/test_ctl_child
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

# S4 slices 4C/4D: the supervisor role end to end (real processes; the fake
# child misbehaves for one role and execs the real openchair for the others).
.PHONY: test-supervisor asan-supervisor memcheck-supervisor
test-supervisor: $(PLAIN)/test_supervisor
	timeout $(MP_TIMEOUT) ./$<

asan-supervisor: $(ASAN)/test_supervisor
	$(ASAN_ENV) OC_TEST_TIME_SCALE=$(ASAN_SCALE) timeout $(MP_TIMEOUT) ./$<

# Valgrind traces the supervisor and every child it execs (per-pid logs).
memcheck-supervisor: $(PLAIN)/test_supervisor $(PLAIN)/openchair $(PLAIN)/openchair_killseam $(PLAIN)/ctl_fake_child
	@command -v valgrind >/dev/null || { echo "memcheck-supervisor: valgrind not installed" >&2; exit 1; }
	rm -f $(BUILD)/valgrind-sup-*.log
	OC_TEST_UNDER_VALGRIND=1 OC_TEST_TIME_SCALE=$(VALGRIND_SCALE) timeout $$(( $(MP_TIMEOUT) * 6 )) \
		valgrind --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,possible \
		--trace-children=yes --trace-children-skip='*/test_supervisor' --log-file=$(BUILD)/valgrind-sup-%p.log \
		./$(PLAIN)/test_supervisor
	@! grep -l "ERROR SUMMARY: [1-9]" $(BUILD)/valgrind-sup-*.log || { echo "memcheck-supervisor: errors (see logs above)" >&2; exit 1; }
	@echo "memcheck-supervisor: no errors; logs in $(BUILD)/valgrind-sup-*.log"

$(PLAIN)/ctl_fake_child: $(TEST)/ctl_fake_child.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) $< $(PLAIN_LIB_OBJ) -o $@

# S4.5B: openchair_killseam is openchair plus tests/sup_kill_seam.c with
# kill() and execv() wrapped (delayed-termination and delayed-spawn tests only;
# never installed or deployed).
$(PLAIN)/openchair_killseam: $(PLAIN)/main.o $(TEST)/sup_kill_seam.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -Wl,--wrap=kill,--wrap=execv $(PLAIN)/main.o $(TEST)/sup_kill_seam.c $(PLAIN_LIB_OBJ) -o $@

$(ASAN)/openchair_killseam: $(ASAN)/main.o $(TEST)/sup_kill_seam.c $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -Wl,--wrap=kill,--wrap=execv $(ASAN)/main.o $(TEST)/sup_kill_seam.c $(ASAN_LIB_OBJ) -o $@

$(PLAIN)/test_supervisor: $(TEST)/test_supervisor.c $(PLAIN)/openchair $(PLAIN)/openchair_killseam $(PLAIN)/ctl_fake_child $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -DOPENCHAIR_BIN='"./$(PLAIN)/openchair"' -DKILLSEAM_BIN='"./$(PLAIN)/openchair_killseam"' -DFAKE_CHILD_BIN='"./$(PLAIN)/ctl_fake_child"' $< $(PLAIN_LIB_OBJ) -o $@

$(ASAN)/test_supervisor: $(TEST)/test_supervisor.c $(ASAN)/openchair $(ASAN)/openchair_killseam $(PLAIN)/ctl_fake_child $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -DOPENCHAIR_BIN='"./$(ASAN)/openchair"' -DKILLSEAM_BIN='"./$(ASAN)/openchair_killseam"' -DFAKE_CHILD_BIN='"./$(PLAIN)/ctl_fake_child"' $< $(ASAN_LIB_OBJ) -o $@

$(PLAIN)/test_ctl_chan $(ASAN)/test_ctl_chan: LDWRAP := -Wl,--wrap=recvmsg,--wrap=ioctl,--wrap=send

run:
	@echo "NOT AVAILABLE: no application exists yet (only a scaffold CLI)." >&2; exit 1

# S10.4 (#43): offline soak verdict over a run directory written by tools/soak/ocsoak.py.
# Reads RUN/meta and RUN/raw only; writes RUN/derived. A SIMULATED or rehearsal run can
# never produce a graded pass.
soakcheck:
	@test -n "$(RUN)" || { echo "usage: make soakcheck RUN=<run directory>" >&2; exit 2; }
	python3 tools/soak/soak_verdict.py "$(RUN)"

# S10.4: reproducible deployed binary. Builds from scratch in its own tree
# (build/release/plain/openchair, the tested CFLAGS_PLAIN configuration; the
# development trees are untouched) and writes BUILDINFO next to it: commit, dirty
# flag, compiler, flags, binary hash.
RELEASE_TREE := $(BUILD)/release
release:
	@rm -rf $(RELEASE_TREE)
	@before=$$(sh tools/soak/buildinfo.sh --state) && \
	$(MAKE) --no-print-directory BUILD=$(RELEASE_TREE) all && \
	sh tools/soak/buildinfo.sh $(RELEASE_TREE)/plain/openchair "$(CC)" "$(CFLAGS_PLAIN)" "$$before" \
		> $(RELEASE_TREE)/plain/BUILDINFO.tmp && \
	mv $(RELEASE_TREE)/plain/BUILDINFO.tmp $(RELEASE_TREE)/plain/BUILDINFO && \
	cat $(RELEASE_TREE)/plain/BUILDINFO

# S10.4 soak tooling: deterministic unit tests, and a short SIMULATED process-level
# smoke test (about 3 minutes; runner kill and resume, concurrent-launch refusal).
test-soaktools:
	python3 -m unittest discover -s tools/soak/tests -t tools/soak -v

soak-smoke: $(PLAIN)/openchair
	python3 tools/soak/smoke.py --exe $(abspath $(PLAIN)/openchair)

clean:
	rm -rf $(BUILD)

# --- plain build ---
$(PLAIN)/%.o: $(SRC)/%.c | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -c $< -o $@

$(PLAIN)/%.o: $(SRC)/ui/%.c | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -c $< -o $@

$(PLAIN)/openchair: $(PLAIN)/main.o $(PLAIN_LIB_OBJ)
	$(CC) $^ -o $@

# S3C multiprocess suites exec the real openchair binary (OPENCHAIR_BIN) and
# are given the openchair target as a prerequisite so it is always current.
$(PLAIN)/test_multiproc $(PLAIN)/test_multiproc_stress $(PLAIN)/test_multiproc_capture $(PLAIN)/test_multiproc_live $(PLAIN)/test_multiproc_fusion $(PLAIN)/test_multiproc_ui $(PLAIN)/test_ctl_child: $(PLAIN)/test_%: $(TEST)/test_%.c $(TEST)/mp_harness.h $(PLAIN)/openchair $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -DOPENCHAIR_BIN='"./$(PLAIN)/openchair"' $< $(PLAIN_LIB_OBJ) -o $@

$(PLAIN)/test_smoke: $(TEST)/test_smoke.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) -DOPENCHAIR_BIN='"./$(PLAIN)/openchair"' $< $(PLAIN_LIB_OBJ) -o $@

# --- ASan/UBSan build ---
$(ASAN)/%.o: $(SRC)/%.c | $(ASAN)
	$(CC) $(CFLAGS_ASAN) -c $< -o $@

$(ASAN)/%.o: $(SRC)/ui/%.c | $(ASAN)
	$(CC) $(CFLAGS_ASAN) -c $< -o $@

$(ASAN)/openchair: $(ASAN)/main.o $(ASAN_LIB_OBJ)
	$(CC) $(LDFLAGS_ASAN) $^ -o $@

$(ASAN)/test_smoke: $(TEST)/test_smoke.c $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -DOPENCHAIR_BIN='"./$(ASAN)/openchair"' $< $(ASAN_LIB_OBJ) -o $@

$(ASAN)/test_multiproc $(ASAN)/test_multiproc_stress $(ASAN)/test_multiproc_capture $(ASAN)/test_multiproc_live $(ASAN)/test_multiproc_fusion $(ASAN)/test_multiproc_ui $(ASAN)/test_ctl_child: $(ASAN)/test_%: $(TEST)/test_%.c $(TEST)/mp_harness.h $(ASAN)/openchair $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) -DOPENCHAIR_BIN='"./$(ASAN)/openchair"' $< $(ASAN_LIB_OBJ) -o $@

# --- oc_store test binaries (LDWRAP is set per target for fault injection) ---
$(PLAIN)/test_store_faults $(ASAN)/test_store_faults: LDWRAP := $(STORE_WRAP)
$(PLAIN)/test_capture_faults $(ASAN)/test_capture_faults: LDWRAP := $(STORE_WRAP)

$(PLAIN)/test_%: $(TEST)/test_%.c $(PLAIN_LIB_OBJ) | $(PLAIN)
	$(CC) $(CFLAGS_PLAIN) $< $(PLAIN_LIB_OBJ) $(LDWRAP) -o $@

$(ASAN)/test_%: $(TEST)/test_%.c $(ASAN_LIB_OBJ) | $(ASAN)
	$(CC) $(CFLAGS_ASAN) $(LDFLAGS_ASAN) $< $(ASAN_LIB_OBJ) $(LDWRAP) -o $@

$(PLAIN) $(ASAN):
	mkdir -p $@

-include $(wildcard $(PLAIN)/*.d $(ASAN)/*.d)
