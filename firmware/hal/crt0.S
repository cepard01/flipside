/*
 * crt0.S — FLIPSIDE startup for JieLi pi32v2 (AC791N / WL82)
 * License: GPL-3.0-only (see LICENSE)
 *
 * PA-MOD: entry sequence and fatal-stub shape adapted from
 * pendel-bsp chip/crt0.S + chip/fm1_vec.S (MPL-2.0, Copyright (C)
 * 2026 Leo Kuroshita / Hügelton Instruments), with attribution.
 * FLIPSIDE changes: no second-core resume path, fault handler
 * records the vector and hangs for the watchdog instead of
 * reporting on LCD.
 *
 * Boot contract (UNVERIFIED on FLIPSIDE hardware): the SPL maps
 * app.bin at XIP 0x02000120 and jumps to its first byte with
 * r0 = boot-parameter block (0x01C7FE08, inside the vector table
 * flip_cstart is about to own). The SPL expects `goto +4; rts`
 * as the first instruction. Core state handed over is saved to
 * the debug STATUS area (0x01C07F00) before interrupts go off
 * and our stacks are installed.
 */
	.section .text.crt0,"ax",@progbits
	.globl _start
_start:
	goto 1f
	rts
1:	r1 = icfg
	r2 = psr
	cli
	r3 = 0x1C07F00		/* STATUS (debug area) */
	[r3 + 0x20] = r1	/* icfg as handed over */
	[r3 + 0x24] = r2	/* psr */
	[r3 + 0x28] = r0	/* boot-parameter pointer */
	r1 = sp
	[r3 + 0x2C] = r1
	r1 = ssp
	[r3 + 0x30] = r1
	sp = _ustack_top
	ssp = _sstack_top
	call flip_cstart
	goto .			/* flip_cstart never returns */

/*
 * Audio ISR entry: the vector must land here, not on the C
 * function. Interrupt entry sets reti to the interrupted pc and
 * the handler must save {psr, rets, reti} plus every register the
 * C code may clobber, then return with rti. Pointing the vector
 * at a plain C function returns with rts, the interrupt level
 * stays latched, and IRQ 11 fires exactly once (silent device,
 * found in the Pocket AMP emulator).
 */
	.globl flip_audio_isr_entry
flip_audio_isr_entry:
	[--sp] = {psr, rets, reti}
	[--sp] = {r15-r0}
	call flip_audio_isr_c
	{r15-r0} = [sp++]
	{psr, rets, reti} = [sp++]
	rti

/*
 * Panel-scan ISR entry (TIMER1, IRQ 5): same save/restore shape
 * as the audio entry. It preempts the audio ISR (priority 6
 * over 3), so the full register save is what makes that safe.
 */
	.globl flip_scan_isr_entry
flip_scan_isr_entry:
	[--sp] = {psr, rets, reti}
	[--sp] = {r15-r0}
	call flip_scan_isr_c
	{r15-r0} = [sp++]
	{psr, rets, reti} = [sp++]
	rti

/*
 * 128 fatal-vector stubs, 6 bytes each: VEC[n] points at
 * flip_fatal_stubs + 6*n. The call leaves rets = stub + 6, so
 * the common handler recovers n from the saved frame.
 */
	.section .text.fatal,"ax",@progbits
	.globl flip_fatal_stubs
	.balign 2
flip_fatal_stubs:
	.rept 128
	[--sp] = {rets}
	call flip_fatal_common
	.endr

	.section .text.fatal_common,"ax",@progbits
	.globl flip_fatal_common
flip_fatal_common:
	trigger
	[--sp] = {sp, ssp, usp, icfg, psr, rets, retx, rete, reti}
	[--sp] = {r15-r0}
	r0 = sp			/* frame: r0..r15, reti, rete, retx,
				 * rets(stub+6), psr, icfg, usp, ssp,
				 * sp, rets(orig) */
	call flip_fault_c
	cli
	goto .			/* hang; watchdog (armed in hal_init)
				 * resets the device, crash record
				 * survives in .noinit */
