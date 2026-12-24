# Makefile — Flipside firmware (open-source, M-VAVE / Donner Pocket AMP)
#
# Targets:
#   make            build and run the emulator (host)
#   make emu        build only the emulator
#   make clean      remove build artifacts
#   make cross      cross-compile for pi32v2 (requires JieLi toolchain)
#
# Host build uses the 1:1 hardware emulator (X11 + ALSA).
# Cross build targets the JieLi AC791N / pi32v2 chip.

CC      := cc
CXX     := c++
AR      := ar
RM      := rm -rf
MKDIR   := mkdir -p

# Directories
SRCDIR   := .
INCDIR   := include
APPDIR   := app
DSPDIR   := dsp
EMUDIR   := emu
TOOLDIR  := tools
BUILDDIR := build

# Flags common to host and cross
COMMON_CFLAGS := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion \
                 -Wno-sign-conversion -Wstrict-prototypes -Wmissing-prototypes \
                 -I$(INCDIR) -I$(APPDIR) -I$(DSPDIR)
# make WERROR=1 turns every warning into a build failure (CI gate).
ifeq ($(WERROR),1)
  COMMON_CFLAGS += -Werror
endif
# Version stamp: git hash when available, never a build timestamp
# (reproducible builds: same source -> same binary).
GIT_HASH := $(shell git -C .. rev-parse --short HEAD 2>/dev/null || echo unknown)
COMMON_CFLAGS += -DFLIP_GIT_HASH=\"$(GIT_HASH)\"

# ---------- Host (emulator) build ----------
HOST_CFLAGS  := $(COMMON_CFLAGS) -O2 -g -ffile-prefix-map=$(CURDIR)=. \
                -DFLIP_HOST_SIM -D_POSIX_C_SOURCE=199309L
# ALSA is optional: detected at build time, graceful no-audio fallback.
HAVE_ALSA := $(shell test -f /usr/include/alsa/asoundlib.h && echo 1)
ifeq ($(HAVE_ALSA),1)
  HOST_CFLAGS  += -DFLIP_HAVE_ALSA
  HOST_LDFLAGS := -lX11 -lasound -lm -pthread
else
  HOST_LDFLAGS := -lX11 -lm -pthread
endif

HOST_SRCS := \
	$(APPDIR)/flip_app.c \
	$(APPDIR)/flip_store.c \
	$(APPDIR)/flip_store_hal.c \
	$(APPDIR)/flip_bank.c \
	$(APPDIR)/flip_control.c \
	$(APPDIR)/flip_proto.c $(APPDIR)/flip_usb_midi.c \
	$(APPDIR)/flip_usb_audio.c $(APPDIR)/flip_battery.c \
	$(APPDIR)/flip_ble_midi.c $(APPDIR)/flip_bt_audio.c \
	$(APPDIR)/flip_ble_gatt.c $(APPDIR)/flip_ble_stack.c $(APPDIR)/flip_a2dp.c \
	$(DSPDIR)/flip_dsp.c \
	$(DSPDIR)/flip_fx.c \
	$(DSPDIR)/flip_param.c $(DSPDIR)/flip_tools.c $(DSPDIR)/flip_keys.c \
	$(EMUDIR)/flip_emu.c

HOST_OBJS := $(patsubst %.c,$(BUILDDIR)/host/%.o,$(HOST_SRCS))
HOST_BIN  := $(BUILDDIR)/flipside_emu

# ---------- Cross (pi32v2) build ----------
# JieLi toolchain root: the vendor tarball extracts to a directory
# containing common/ + pi32v2/ (+ pi32/, q32s/). Set JIELI_ROOT to
# that directory (e.g. /opt/jieli). For compatibility, pointing it at
# the common/ subdirectory also works.
JIELI_ROOT ?= $(shell echo $$JIELI_ROOT)
ifeq ($(JIELI_ROOT),)
  JIELI_ROOT := /opt/jieli
endif
ifeq ($(wildcard $(JIELI_ROOT)/pi32v2/bin/clang),)
  JIELI_TC := $(dir $(JIELI_ROOT:/=))
else
  JIELI_TC := $(JIELI_ROOT)
endif

# pi32v2/bin/clang is a symlink to common/bin/clang, but invoking it
# through pi32v2/bin makes the driver find the sibling pi32v2 ld.
PI32_CC   := $(JIELI_TC)/pi32v2/bin/clang
PI32_OC   := $(JIELI_TC)/pi32v2/bin/objcopy

PI32_CFLAGS := $(COMMON_CFLAGS) -Os -ffreestanding -fno-builtin \
               -target pi32v2 -mcpu=r3 \
               -isystem $(JIELI_TC)/pi32v2/include \
               -I$(INCDIR) -I$(APPDIR) -I$(DSPDIR) \
               -DFLIP_CHIP_JIELI

PI32_LDFLAGS := -Wl,-T,app.ld \
                -L$(JIELI_TC)/pi32v2/lib/r3 \
                -lc -lm -lcompiler_rt

CROSS_SRCS := \
	$(APPDIR)/flip_app.c \
	$(APPDIR)/flip_store.c \
	$(APPDIR)/flip_store_hal.c \
	$(APPDIR)/flip_bank.c \
	$(APPDIR)/flip_control.c \
	$(APPDIR)/flip_proto.c $(APPDIR)/flip_usb_midi.c \
	$(APPDIR)/flip_usb_audio.c $(APPDIR)/flip_battery.c \
	$(APPDIR)/flip_ble_midi.c $(APPDIR)/flip_bt_audio.c \
	$(APPDIR)/flip_ble_gatt.c $(APPDIR)/flip_ble_stack.c $(APPDIR)/flip_a2dp.c \
	$(DSPDIR)/flip_dsp.c \
	$(DSPDIR)/flip_fx.c \
	$(DSPDIR)/flip_param.c $(DSPDIR)/flip_tools.c $(DSPDIR)/flip_keys.c \
	hal/hal_jieli.c hal/flip_usb_jieli.c

CROSS_OBJS := $(patsubst %.c,$(BUILDDIR)/cross/%.o,$(CROSS_SRCS)) \
              $(BUILDDIR)/cross/hal/crt0.o
CROSS_ELF  := $(BUILDDIR)/flipside.elf
CROSS_BIN  := $(BUILDDIR)/flipside.bin

.PHONY: all emu cross clean run help test check test-sanitize coverage analyze invariants

all: emu

emu: $(HOST_BIN)

run: $(HOST_BIN)
	@echo "=== Running emulator (ESC to quit) ==="
	@./$(HOST_BIN)

$(HOST_BIN): $(HOST_OBJS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -o $@ $(HOST_OBJS) $(HOST_LDFLAGS)
	@echo "=== emulator built: $@ ==="

$(BUILDDIR)/host/%.o: %.c
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

# ---------- Cross target ----------
cross: $(CROSS_BIN)

# Load image: .text (XIP) followed by .ram_text/.data load images at
# their LMAs; objcopy pads any alignment gap with zeros.
$(CROSS_BIN): $(CROSS_ELF)
	python3 tools/check_ramtext.py $< $(dir $(PI32_OC))
	$(PI32_OC) -O binary -j .text $< $@.text
	$(PI32_OC) -O binary -j .ram_text $< $@.ram_text
	$(PI32_OC) -O binary -j .data $< $@.data
	cat $@.text $@.ram_text $@.data > $@
	@test $$(wc -c < $@) -le 397312 || { echo "cross bin overlaps preset bank region [0x65000,0xA5000)"; exit 1; }
	rm -f $@.text $@.ram_text $@.data
	@echo "=== cross binary built: $@ ==="

$(CROSS_ELF): $(CROSS_OBJS) app.ld
	@$(MKDIR) $(dir $@)
	$(PI32_CC) $(PI32_CFLAGS) -o $@ $(CROSS_OBJS) $(PI32_LDFLAGS)
	@echo "=== cross elf built: $@ ==="

$(BUILDDIR)/cross/%.o: %.c
	@$(MKDIR) $(dir $@)
	$(PI32_CC) $(PI32_CFLAGS) -c $< -o $@

# DSP runs in the audio ISR with a 64-frame half-period budget;
# -Os codegen there overran it in the emulator. -O2 for dsp/ only.
$(BUILDDIR)/cross/dsp/%.o: dsp/%.c
	@$(MKDIR) $(dir $@)
	$(PI32_CC) $(PI32_CFLAGS) -O2 -c $< -o $@

$(BUILDDIR)/cross/hal/crt0.o: hal/crt0.S
	@$(MKDIR) $(dir $@)
	$(PI32_CC) $(PI32_CFLAGS) -c $< -o $@

# ---------- Offline test (no X11/ALSA needed) ----------
TEST_BIN := $(BUILDDIR)/flip_test
TEST_SRCS := $(APPDIR)/flip_app.c $(APPDIR)/flip_store.c \
             $(APPDIR)/flip_store_hal.c $(APPDIR)/flip_bank.c \
             $(APPDIR)/flip_control.c $(APPDIR)/flip_proto.c $(APPDIR)/flip_usb_midi.c \
             $(APPDIR)/flip_usb_audio.c $(APPDIR)/flip_battery.c \
	$(APPDIR)/flip_ble_midi.c $(APPDIR)/flip_bt_audio.c \
	$(APPDIR)/flip_ble_gatt.c $(APPDIR)/flip_ble_stack.c $(APPDIR)/flip_a2dp.c $(DSPDIR)/flip_dsp.c $(DSPDIR)/flip_fx.c \
             $(DSPDIR)/flip_param.c $(DSPDIR)/flip_tools.c $(DSPDIR)/flip_keys.c \
             tests/flip_test.c

$(TEST_BIN): $(TEST_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -o $@ $(TEST_SRCS) -lm

# BLE ATT/GATT server + A2DP/SBC unpacker: standalone, app MIDI/
# editor handlers stubbed in the test (decoder itself is real).
GATT_A2DP_BIN := $(BUILDDIR)/flip_ble_gatt_a2dp_test
GATT_A2DP_SRCS := $(APPDIR)/flip_ble_gatt.c $(APPDIR)/flip_ble_stack.c $(APPDIR)/flip_a2dp.c \
                  $(APPDIR)/flip_ble_midi.c $(APPDIR)/flip_bt_audio.c \
                  $(APPDIR)/flip_proto.c \
                  tests/flip_ble_gatt_a2dp_test.c
$(GATT_A2DP_BIN): $(GATT_A2DP_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -o $@ $(GATT_A2DP_SRCS) -lm

# Portable BLE LL/L2CAP/SMP stack: standalone loopback test.
BLE_STACK_BIN := $(BUILDDIR)/flip_ble_stack_test
BLE_STACK_SRCS := $(APPDIR)/flip_ble_stack.c tests/flip_ble_stack_test.c
$(BLE_STACK_BIN): $(BLE_STACK_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -o $@ $(BLE_STACK_SRCS) -lm
BLE_STACK_SAN_BIN := $(BUILDDIR)/flip_ble_stack_test_san
$(BLE_STACK_SAN_BIN): $(BLE_STACK_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -O1 -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $(BLE_STACK_SRCS) -lm

# HAL contract test: real emulator HAL (headless, no main), checking
# NOR/LCD/audio/init semantics portable code relies on. Needs X11
# headers/libs like the emulator build; runs without a display.
HAL_TEST_BIN := $(BUILDDIR)/flip_hal_test
HAL_TEST_SRCS := $(EMUDIR)/flip_emu.c tests/flip_hal_test.c

$(HAL_TEST_BIN): $(HAL_TEST_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -o $@ $(HAL_TEST_SRCS) \
	    $(HOST_LDFLAGS)

# Store-over-HAL integration: atomic records through the real
# emulator flash backend, power loss at every programmed byte.
STORE_HAL_BIN := $(BUILDDIR)/flip_store_hal_test
STORE_HAL_SRCS := $(EMUDIR)/flip_emu.c $(APPDIR)/flip_store.c \
                  $(APPDIR)/flip_store_hal.c $(APPDIR)/flip_bank.c \
                  $(DSPDIR)/flip_param.c $(DSPDIR)/flip_tools.c \
                  tests/flip_store_hal_test.c
$(STORE_HAL_BIN): $(STORE_HAL_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -o $@ $(STORE_HAL_SRCS) \
	    $(HOST_LDFLAGS)

# Scripted-input determinism: real app + emulator HAL, injected
# buttons/encoder, frame-hash identity across identical runs.
SCRIPT_BIN := $(BUILDDIR)/flip_scripted_input_test
SCRIPT_SRCS := $(HOST_SRCS) tests/flip_scripted_input_test.c
$(SCRIPT_BIN): $(SCRIPT_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN \
	    -UFLIP_GIT_HASH -DFLIP_GIT_HASH=\"test\" \
	    -o $@ $(SCRIPT_SRCS) $(HOST_LDFLAGS)

# Preset bank wired into the app: save/navigation/reboot/corruption/
# power-loss through the real emulator flash.
BANK_APP_BIN := $(BUILDDIR)/flip_bank_app_test
BANK_APP_SRCS := $(HOST_SRCS) tests/flip_bank_app_test.c
$(BANK_APP_BIN): $(BANK_APP_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -o $@ $(BANK_APP_SRCS) \
	    $(HOST_LDFLAGS)

# Panel-behavior parity vs the observed stock trace: equivalent
# semantics asserted, deliberate divergences pinned (parity-map.md).
PARITY_BIN := $(BUILDDIR)/flip_panel_parity_test
PARITY_SRCS := $(HOST_SRCS) tests/flip_panel_parity_test.c
$(PARITY_BIN): $(PARITY_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -o $@ $(PARITY_SRCS) \
	    $(HOST_LDFLAGS)

test: $(TEST_BIN) $(GATT_A2DP_BIN) $(BLE_STACK_BIN) $(HAL_TEST_BIN) $(STORE_HAL_BIN) $(SCRIPT_BIN) $(BANK_APP_BIN) $(PARITY_BIN) $(HOST_BIN)
	./$(TEST_BIN)
	./$(GATT_A2DP_BIN)
	./$(BLE_STACK_BIN)
	./$(HAL_TEST_BIN)
	./$(STORE_HAL_BIN)
	./$(SCRIPT_BIN)
	./$(BANK_APP_BIN)
	./$(PARITY_BIN)
	python3 tools/test_make_fwsc.py
	python3 tools/test_flash_plan.py
	@python3 -c "import wave,math,struct; w=wave.open('$(BUILDDIR)/di_test.wav','wb'); w.setnchannels(1); w.setsampwidth(2); w.setframerate(44100); w.writeframes(b''.join(struct.pack('<h',int(12000*math.sin(2*math.pi*110*i/44100)*math.exp(-i/22050))) for i in range(22050))); w.close()"
	./$(HOST_BIN) --di $(BUILDDIR)/di_test.wav --render $(BUILDDIR)/render1.wav --preset 1 > $(BUILDDIR)/render1.log
	./$(HOST_BIN) --di $(BUILDDIR)/di_test.wav --render $(BUILDDIR)/render2.wav --preset 1 > $(BUILDDIR)/render2.log
	cmp $(BUILDDIR)/render1.wav $(BUILDDIR)/render2.wav
	grep -q "hash" $(BUILDDIR)/render1.log && echo "ok: DI render deterministic (byte-identical)"
	./$(HOST_BIN) --headless --frames 90 --live-mock $(BUILDDIR)/di_test.wav --live-channel auto --live-gain 6 --live-meter 0.1 --preset 1 > $(BUILDDIR)/live_mock.log 2>&1; grep -q "LIVE pedalboard\|LIVE mock" $(BUILDDIR)/live_mock.log && grep -q "live meter" $(BUILDDIR)/live_mock.log && grep -q "live final" $(BUILDDIR)/live_mock.log && grep -q "live stats" $(BUILDDIR)/live_mock.log && echo "ok: live mock ring -> DSP + meter"

# Sanitizers: ASan+UBSan host test (memory safety / UB gate).
SAN_BIN := $(BUILDDIR)/flip_test_san
$(SAN_BIN): $(TEST_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -O1 -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $(TEST_SRCS) -lm
HAL_SAN_BIN := $(BUILDDIR)/flip_hal_test_san
$(HAL_SAN_BIN): $(HAL_TEST_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -O1 -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $(HAL_TEST_SRCS) $(HOST_LDFLAGS)
STORE_HAL_SAN_BIN := $(BUILDDIR)/flip_store_hal_test_san
$(STORE_HAL_SAN_BIN): $(STORE_HAL_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -O1 -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $(STORE_HAL_SRCS) $(HOST_LDFLAGS)
SCRIPT_SAN_BIN := $(BUILDDIR)/flip_scripted_input_test_san
$(SCRIPT_SAN_BIN): $(SCRIPT_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN \
	    -UFLIP_GIT_HASH -DFLIP_GIT_HASH=\"test\" \
	    -O1 -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $(SCRIPT_SRCS) $(HOST_LDFLAGS)
BANK_APP_SAN_BIN := $(BUILDDIR)/flip_bank_app_test_san
$(BANK_APP_SAN_BIN): $(BANK_APP_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -O1 -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $(BANK_APP_SRCS) $(HOST_LDFLAGS)
PARITY_SAN_BIN := $(BUILDDIR)/flip_panel_parity_test_san
$(PARITY_SAN_BIN): $(PARITY_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -O1 -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $(PARITY_SRCS) $(HOST_LDFLAGS)
test-sanitize: $(BLE_STACK_SAN_BIN) $(SAN_BIN) $(HAL_SAN_BIN) $(STORE_HAL_SAN_BIN) $(SCRIPT_SAN_BIN) $(BANK_APP_SAN_BIN) $(PARITY_SAN_BIN)
	./$(BLE_STACK_SAN_BIN)
	./$(SAN_BIN)
	./$(HAL_SAN_BIN)
	./$(STORE_HAL_SAN_BIN)
	./$(SCRIPT_SAN_BIN)
	./$(BANK_APP_SAN_BIN)
	./$(PARITY_SAN_BIN)

# Coverage (gcov): builds instrumented test, prints line coverage.
coverage: $(TEST_SRCS)
	@$(MKDIR) $(BUILDDIR)/cov
	$(CC) $(HOST_CFLAGS) -O0 --coverage -o $(BUILDDIR)/cov/flip_test \
	    $(TEST_SRCS) -lm
	cd $(BUILDDIR)/cov && ./flip_test > /dev/null && \
	    gcov -b flip_test-*.gcno 2>/dev/null | grep -A1 "File '" | head -40

# Static analysis: cppcheck when installed (CI), plus GCC -fanalyzer
# whenever the compiler supports it, so the gate never silently skips
# analysis on a plain GCC host. clang-tidy is the fallback when
# neither is available. Any analyzer finding fails the gate.
analyze:
	@ran=0; \
	if command -v cppcheck >/dev/null 2>&1; then \
	    cppcheck --enable=warning,performance,portability --error-exitcode=1 \
	        --suppress=missingIncludeSystem -I$(INCDIR) -I$(APPDIR) \
	        $(APPDIR) $(DSPDIR) $(EMUDIR) tests || exit 1; \
	    ran=1; \
	fi; \
	if echo 'int main(void){return 0;}' | \
	    $(CC) -fanalyzer -x c - -c -o /dev/null >/dev/null 2>&1; then \
	    echo "analyze: gcc -fanalyzer over portable + emu + tests"; \
	    for f in $(HOST_SRCS) tests/flip_test.c tests/flip_hal_test.c tests/flip_store_hal_test.c tests/flip_scripted_input_test.c tests/flip_bank_app_test.c tests/flip_panel_parity_test.c; do \
	        $(CC) $(HOST_CFLAGS) -DFLIP_EMU_NO_MAIN -fanalyzer -Werror \
	            -c $$f -o /dev/null || exit 1; \
	    done; \
	    ran=1; \
	elif command -v clang-tidy >/dev/null 2>&1; then \
	    clang-tidy $(APPDIR)/*.c $(DSPDIR)/*.c -- $(COMMON_CFLAGS) || exit 1; \
	    ran=1; \
	fi; \
	if [ $$ran -eq 0 ]; then \
	    echo "analyze: WARNING no cppcheck/clang-tidy/-fanalyzer, skipped"; \
	fi

# Mechanical base invariants: no heap/libm-in-audio-path in portable
# code, per-function stack budget, no unbounded dynamic stack,
# portable text/data/BSS size budgets, reproducible-build double-compile.
invariants:
	python3 tools/check_base.py

# One-command base gate: warnings-as-errors build + tests + sanitizers.
check:
	$(MAKE) clean
	$(MAKE) WERROR=1 emu
	$(MAKE) WERROR=1 test
	$(MAKE) WERROR=1 test-sanitize
	$(MAKE) invariants
	$(MAKE) analyze
	@echo "=== make check: BASE GATE PASSED ===" 

# ---------- Clean ----------
clean:
	$(RM) $(BUILDDIR)

help:
	@echo "Flipside firmware Makefile"
	@echo "  make        - build emulator (host) and run"
	@echo "  make emu    - build emulator only"
	@echo "  make run    - build and run emulator"
	@echo "  make cross  - cross-compile for pi32v2 (needs JieLi toolchain)"
	@echo "  make clean  - remove build artifacts"
