/*
 * app.ld — Linker script for JieLi pi32v2 (Flipside firmware)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * Memory map mirrors the chip SRAM layout:
 *   XIP   0x02000120  (flash, execute in place)
 *   RAM   0x01C00000  (SRAM, .data/.bss/stack)
 *
 * License: GPL-3.0-only (see LICENSE)
 */

/* No OUTPUT_ARCH: pi32v2-ld rejects 'riscv' (verified 2026-12-22
 * with the vendor toolchain); the object format selects the arch. */
ENTRY(_start)

MEMORY
{
    xip   (rx)  : ORIGIN = 0x02000120, LENGTH = 0xA0000
    ram   (rwx) : ORIGIN = 0x01C00000, LENGTH = 0x80000
}

SECTIONS
{
    /* .text executes in place from flash (XIP) */
    .text : {
        _stext = .;
        KEEP(*(.isr_vector))
        *(.text*)
        *(.rodata*)
        _etext = .;
    } > xip

    /* .data and .bss live in SRAM, loaded from flash */
    .data : {
        _sdata = .;
        *(.data*)
        _edata = .;
    } > ram AT > xip

    .bss : {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        _ebss = .;
    } > ram

    /* Stack at top of RAM */
    _estack = ORIGIN(ram) + LENGTH(ram);
    _sstack = _estack - 0x1000;

    /DISCARD/ : {
        *(.ARM.attributes*)
        *(.eh_frame*)
        *(.note*)
    }
}
