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
COMMON_CFLAGS := -std=c11 -Wall -Wextra -Wpedantic -Wshadow \
                 -I$(INCDIR) -I$(APPDIR) -I$(DSPDIR)

# ---------- Host (emulator) build ----------
HOST_CFLAGS  := $(COMMON_CFLAGS) -O2 -g -DFLIP_HOST_SIM -D_POSIX_C_SOURCE=199309L
# ALSA is optional: detected at build time, graceful no-audio fallback.
HAVE_ALSA := $(shell test -f /usr/include/alsa/asoundlib.h && echo 1)
ifeq ($(HAVE_ALSA),1)
  HOST_CFLAGS  += -DFLIP_HAVE_ALSA
  HOST_LDFLAGS := -lX11 -lasound -lm
else
  HOST_LDFLAGS := -lX11 -lm
endif

HOST_SRCS := \
	$(APPDIR)/flip_app.c \
	$(DSPDIR)/flip_dsp.c \
	$(DSPDIR)/flip_fx.c \
	$(DSPDIR)/flip_morph.c \
	$(EMUDIR)/flip_emu.c

HOST_OBJS := $(patsubst %.c,$(BUILDDIR)/host/%.o,$(HOST_SRCS))
HOST_BIN  := $(BUILDDIR)/flipside_emu

# ---------- Cross (pi32v2) build ----------
# JieLi toolchain path — adjust or set JIELI_ROOT env var
JIELI_ROOT ?= $(shell echo $$JIELI_ROOT)
ifeq ($(JIELI_ROOT),)
  JIELI_ROOT := /opt/jieli/common
endif

PI32_CC   := $(JIELI_ROOT)/bin/clang
PI32_LD   := $(JIELI_ROOT)/bin/pi32v2-ld
PI32_OC   := $(JIELI_ROOT)/bin/llvm-objcopy

PI32_CFLAGS := $(COMMON_CFLAGS) -Os -ffreestanding -fno-builtin \
               -target pi32v2 -mcpu=r3 \
               -isystem $(JIELI_ROOT)/include \
               -I$(INCDIR) -I$(APPDIR) -I$(DSPDIR) \
               -DFLIP_CHIP_JIELI

PI32_LDFLAGS := -T app.ld -nostdlib -lc -lm -lcompiler_rt

CROSS_SRCS := \
	$(APPDIR)/flip_app.c \
	$(DSPDIR)/flip_dsp.c \
	$(DSPDIR)/flip_fx.c \
	$(DSPDIR)/flip_morph.c

CROSS_OBJS := $(patsubst %.c,$(BUILDDIR)/cross/%.o,$(CROSS_SRCS))
CROSS_ELF  := $(BUILDDIR)/flipside.elf
CROSS_BIN  := $(BUILDDIR)/flipside.bin

.PHONY: all emu cross clean run help test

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

$(CROSS_BIN): $(CROSS_ELF)
	$(PI32_OC) -O binary $< $@
	@echo "=== cross binary built: $@ ==="

$(CROSS_ELF): $(CROSS_OBJS) app.ld
	@$(MKDIR) $(dir $@)
	$(PI32_CC) $(PI32_CFLAGS) -o $@ $(CROSS_OBJS) $(PI32_LDFLAGS)
	@echo "=== cross elf built: $@ ==="

$(BUILDDIR)/cross/%.o: %.c
	@$(MKDIR) $(dir $@)
	$(PI32_CC) $(PI32_CFLAGS) -c $< -o $@

# ---------- Offline test (no X11/ALSA needed) ----------
TEST_BIN := $(BUILDDIR)/flip_test
TEST_SRCS := $(APPDIR)/flip_app.c $(DSPDIR)/flip_dsp.c $(DSPDIR)/flip_fx.c \
             $(DSPDIR)/flip_morph.c \
             tests/flip_test.c

$(TEST_BIN): $(TEST_SRCS)
	@$(MKDIR) $(dir $@)
	$(CC) $(HOST_CFLAGS) -o $@ $(TEST_SRCS) -lm

test: $(TEST_BIN)
	./$(TEST_BIN)
	python3 tools/test_make_fwsc.py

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
