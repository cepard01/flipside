/*
 * app.ld — Linker script for JieLi pi32v2 (FLIPSIDE firmware)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 * License: GPL-3.0-only (see LICENSE)
 *
 * Real AC791N/WL82 SRAM map, from repo evidence (docs/memory-map.md):
 * pendel-bsp examples/hwtest/app.ld (MPL-2.0) and the Pendel app layout
 * agree on the boundaries; BOARD_IO.md gives the DMA-usable SRAM span
 * [0x01C00000, 0x01C7FD50). Total SRAM is 512 KiB at 0x01C00000, but
 * it is NOT one free block:
 *   RAMTEXT 0x01C00000  24 KiB  code that runs while flash is busy
 *   (gap)   0x01C06000   8 KiB  unexplained in sources; left unused
 *           0x01C07F00         debug STATUS area (crt0 boot probe)
 *   RAM     0x01C08000  72 KiB  .data/.bss (interrupt-touched state)
 *   POOL    0x01C1A000 368 KiB  big zeroed buffers (.pool: fb, DSP)
 *   TRACE   0x01C73F00 256 B    reserved, survives resets
 *   stacks  0x01C74000..0x01C7C000, 256 B guard bands below each
 *   NOINIT  0x01C7C000  0x3D50  survives resets / UBOOT entry
 *   reserved 0x01C7FD50..       boot info, mailbox, vector table
 * XIP: app.bin offset 0 maps at 0x02000120 (SPL jumps to first byte).
 * App flash area is 0x4000..0xA5000, so XIP length stays 0xA0000.
 *
 * No OUTPUT_ARCH: pi32v2-ld rejects 'riscv' (verified 2026-12-22
 * with the vendor toolchain); the object format selects the arch.
 */
ENTRY(_start)

MEMORY
{
    xip     (rx)  : ORIGIN = 0x02000120, LENGTH = 0xA0000
    ramtext (rwx) : ORIGIN = 0x01C00000, LENGTH = 0x6000
    ram     (rwx) : ORIGIN = 0x01C08000, LENGTH = 72K
    pool    (rw)  : ORIGIN = 0x01C1A000, LENGTH = 0x59F00
    noinit  (rw)  : ORIGIN = 0x01C7C000, LENGTH = 0x3D50
}

SECTIONS
{
    /* .text executes in place from flash (XIP); crt0 first byte. */
    .text : {
        _stext = .;
        KEEP(*(.text.crt0))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
        _etext = .;
    } > xip

    /* Code copied to SRAM at boot (flash-busy safe): the SPI NOR
     * driver (fl_*_ram), which runs with XIP off. flip_cstart
     * copies it before flip_hal_init; tools/check_ramtext.py
     * verifies placement + no branches back into XIP. */
    .ram_text : {
        _rt_start = .;
        KEEP(*(.ram_text*))
        . = ALIGN(4);
        _rt_end = .;
    } > ramtext AT > xip
    _rt_load = LOADADDR(.ram_text);

    .data : {
        . = ALIGN(4);
        _sdata = .;
        *(.data*)
        *(.sdata*)
        . = ALIGN(4);
        _edata = .;
    } > ram AT > xip
    _data_load = LOADADDR(.data);

    .bss (NOLOAD) : {
        _sbss = .;
        *(.bss*)
        *(.sbss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > ram

    /* Big zero-initialised buffers, zeroed by flip_cstart. */
    .pool (NOLOAD) : {
        _spool = .;
        *(.pool*)
        . = ALIGN(4);
        _epool = .;
    } > pool

    .noinit (NOLOAD) : {
        *(.noinit*)
    } > noinit

    /* Stacks above TRACE, each with a 256 B guard band below it. */
    _guard0 = 0x01C74000; _ustack_lo = 0x01C74100; _ustack_top = 0x01C7A000;
    _guard1 = 0x01C7A000; _sstack_lo = 0x01C7A100; _sstack_top = 0x01C7C000;
    _estack = _ustack_top;

    /DISCARD/ : {
        *(.comment)
        *(.ARM.attributes*)
        *(.eh_frame*)
        *(.note*)
    }
}

/* Hard budget gates: overflow fails the link, never silently wraps
 * into the stacks or the reserved boot area. */
ASSERT(_ebss <= ORIGIN(ram) + LENGTH(ram), ".bss overflows RAM region")
ASSERT(_epool <= ORIGIN(pool) + LENGTH(pool), ".pool overflows POOL region")
ASSERT(_epool <= _guard0, ".pool reaches stack guard band")
ASSERT(_rt_end <= ORIGIN(ramtext) + LENGTH(ramtext), ".ram_text overflows RAMTEXT region")
ASSERT(LOADADDR(.ram_text) + SIZEOF(.ram_text) <= ORIGIN(xip) + LENGTH(xip),
       ".ram_text load image overflows XIP app area")
ASSERT(_etext <= ORIGIN(xip) + LENGTH(xip), ".text overflows XIP app area")
ASSERT(LOADADDR(.data) + SIZEOF(.data) <= ORIGIN(xip) + LENGTH(xip),
       ".data load image overflows XIP app area")
/* Preset bank carve-out: flash [0x65000, 0xA5000), i.e. load-image
 * offset 0x61000 (flip_bank.h). The image must never grow into it. */
ASSERT(LOADADDR(.data) + SIZEOF(.data) <= ORIGIN(xip) + 0x61000,
       "load image overlaps preset bank region")
