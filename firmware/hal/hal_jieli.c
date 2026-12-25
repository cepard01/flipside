/*
 * hal_jieli.c — JieLi pi32v2 HAL implementation for Pocket AMP (AC791N / WL82)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * Hardware mappings (from RE notes and pendel-bsp):
 *   SoC: JieLi AC79 / WL82, pi32v2 32-bit CPU
 *   Flash: 1 MiB SPI NOR (Puya P25Q80, JEDEC 0x856014), 3-byte addressing
 *   Audio: ALNK0 I2S-like on Port A
 *     PA4 MCLK, PA5 SCLK, PA6 LRCK, PA7 DAT0 (out), PA8 DAT1 (in)
 *     24-bit samples, 44118 Hz, 64-frame half-buffers (128 words/half,
 *     LEN=128, matching stock; ISR runs 2x FLIP_BLOCK_SIZE per half)
 *     IRQ 11 (FM1_IRQ_ALNK0)
 *   Display: ST7789 240x240 RGB565, SPI1
 *     CS PB1, DC PB5, Backlight PA9 (active-low)
 *     MADCTL 0x60, RASET rows 40-279
 *   Controls: 6 buttons active-low, stock pin map: PH6=PUSH (knob),
 *     PH8=HOME, PH9=VOL-, PA0=VOL+, PA1=LEFT, PA3=RIGHT.
 *     FLIP_BTN_PARA is emulator-only; there is no PARA chip pin.
 *     Encoder PC0/PC1, Volume pot PA10 (SARADC ch2, confirmed vs stock),
 *     Battery PC10 (SARADC ch9, stock-traced; divider unknown)
 *   USB Device FS: MIDI EP1 bulk, UAC1 EP2 iso IN / EP3 iso OUT
 *   Watchdog: P33 (FM1_P3_WDT_CON=0x80, clear key 0x5A)
 *   System clock: 24 MHz crystal, stock ~360 MHz (PLL1 540 MHz * 2/3)
 *
 * License: GPL-3.0-only (see LICENSE)
 * BSP portions derived from pendel-bsp (MPL-2.0), marked PA-MOD
 */

#define FLIP_TARGET_JIELI 1
#include "flip_hal.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include "flip_app.h"
#include "flip_lcd_init.h"
#include "flip_usb.h"

/* ========================================================================
 *  JieLi pi32v2 register definitions (from pendel-bsp fm1_cc.h, fm1_gpio.h, etc.)
 * ======================================================================== */

#define REG32(a)        (*(volatile uint32_t *)(a))
#define REG16(a)        (*(volatile uint16_t *)(a))
#define REG8(a)         (*(volatile uint8_t *)(a))

/* GPIO port base addresses (FM1) */
/* GPIO: one 0x40 block per port at 0x50000 + p*0x40 (PA-MOD:
 * pendel-bsp fm1_gpio.h, MPL-2.0). An earlier 0x20-stride map here
 * addressed the wrong registers for every port except PA. */
#define FM1_PA          0x50000u
#define FM1_PB          0x50040u
#define FM1_PC          0x50080u
#define FM1_PH          0x501C0u

#define FM1_OUT         0x00u
#define FM1_IN          0x04u
#define FM1_DIR         0x08u
#define FM1_DIE         0x0Cu
#define FM1_PU          0x10u
#define FM1_PD          0x14u

#define FM1_PR(port, reg)   REG32((port) + (reg))

/* System / Clock */
#define FM1_SYS_CON     REG32(0x10000u)          /* PWR_CON also at 0x10000 */
#define FM1_CLK_CON0    REG32(0x10004u)
#define FM1_CLK_CON1    REG32(0x10008u)
#define FM1_CLK_CON2    REG32(0x1000Cu)
#define FM1_T4_CON      REG32(0x10800u)
#define FM1_T4_CNT      REG32(0x10804u)          /* TIMER4, 24 MHz free-running */
#define FM1_T4_PRD      REG32(0x10808u)

/* ALNK0 (audio link) */
#define PA_ALNK         0x12E00u
#define PA_ALNK_CON0    REG16(PA_ALNK + 0x00u)
#define PA_ALNK_CON1    REG16(PA_ALNK + 0x04u)
#define PA_ALNK_CON2    REG8(PA_ALNK + 0x08u)
#define PA_ALNK_CON3    REG8(PA_ALNK + 0x0Cu)
#define PA_ALNK_ADR0    REG32(PA_ALNK + 0x10u)
#define PA_ALNK_ADR1    REG32(PA_ALNK + 0x14u)
#define PA_ALNK_LEN     REG16(PA_ALNK + 0x20u)

#define PA_AUDIO_OUT    0x10u                    /* channel 0 (out) half done */
#define PA_AUDIO_IN     0x20u                    /* channel 1 (in) half done */

#define PA_IOMAP_CON5   REG32(0x51030u)

/* SPI1 (LCD) - actual base from SDK */
#define SPI1_BASE       0x11D00u
#define SPI1_CON_R      REG32(SPI1_BASE + 0x00u)
#define SPI1_BUF_R      REG32(SPI1_BASE + 0x08u)

/* SARADC: CON 0x13100 / RES 0x13104 (pendel-bsp fm1_adc.h).
 * NOTE: 0x13E00/0x13E04 are the P33 mailbox, not the ADC. */
#define SARADC_CON      REG32(0x13100u)
#define SARADC_RES      REG32(0x13104u)
#define FM1_WLA_CON0    REG32(0x11900u)
#define SARADC_CH_VOLUME 2u   /* PA10 */
#define SARADC_CH_BATTERY 9u  /* PC10, stock-traced (see SARADC note) */

/* Interrupts (from fm1_irq.h) */
#define FM1_VEC         ((volatile uint32_t *)0x01C7FE00u)
#define FM1_ICFG(n)     REG32(0x1EEF100u + 4u * ((n) >> 3))
#define FM1_ILAT_CLR    REG32(0x1EEF1A4u)
#define FM1_IRQ_ALNK0   11u
#define FM1_IRQ_TIMER1  5u   /* TIMER1: IRQ 4 + 1 (stock usr_timer) */
/* TIMER1 (stock key/ADC scan timer): CON 0x10500 (low nibble 9 =
 * 24 MHz crystal source, bits 4-7 prescaler, bit 15 pending,
 * write bit 14 to clear), CNT 0x10504, PRD 0x10508. Register
 * facts from the chip emulator's timer model, itself derived
 * from the stock firmware's 2 ms usr_timer tick; UNVERIFIED on
 * FLIPSIDE hardware like the rest of this HAL. */
#define FM1_T1_CON      REG32(0x10500u)
#define FM1_T1_CNT      REG32(0x10504u)
#define FM1_T1_PRD      REG32(0x10508u)

#define FM1_IRQ_OFF()   __asm__ volatile("cli" ::: "memory")
#define FM1_IRQ_ON()    __asm__ volatile("csync\n\tsti" ::: "memory")
#define FM1_CSYNC()     __asm__ volatile("csync" ::: "memory")

static inline uint32_t irq_save(void) { uint32_t v; __asm__ volatile("%0 = icfg" : "=r"(v)); FM1_IRQ_OFF(); return v; }
static inline void irq_restore(uint32_t v) { __asm__ volatile("icfg = %0" :: "r"(v) : "memory"); FM1_CSYNC(); }

/* Flash (SPI NOR) - from fm1_flash.h */
#define SFC_CON         REG32(0x40200u)
#define SFCENC_CON      REG8(0x40300u)
#define SFCENC_UNENC_H  REG32(0x40308u)
#define SFCENC_UNENC_L  REG32(0x4030Cu)
#define SPI0_CON        REG32(0x11C00u)
#define SPI0_BUF        REG32(0x11C08u)
#define IOMAP_CON0      REG32(0x5101Cu)
#define PORTD_OUT       REG32(0x500C0u)          /* PD0 = flash CS# */
#define PORTD_DIR       REG32(0x500C8u)
#define CACHE_CON       REG32(0x1EEE008u)

#define FM1_FLASH_XIP_BASE   0x02000000u
#define FM1_FLASH_XIP_SIZE   (1u * 1024u * 1024u)
#define FL_XIP(off)          (FM1_FLASH_XIP_BASE + (off))

/* P33 (power domain) - for watchdog */
#define FM1_P33_CON     REG32(0x13E08u)
#define FM1_P33_DAT     REG32(0x13E0Cu)
#define FM1_P3_WDT_CON  0x80u

static void fm1_wdt_arm(uint8_t t);
static void saradc_poll(void);
static void fm1_wdt_stop(void);

/* ========================================================================
 *  Audio double-buffer: 64-frame half (128 stereo int32 words), 2 halves.
 *  Stock trace (docs/stock-emulation-feasibility.md) and pendel-bsp
 *  (44118/64*2 IRQ/s) agree: ALNK LEN is in words per half = 128.
 *  The app/host contract stays FLIP_BLOCK_SIZE (32) frames; the ISR
 *  runs the callback twice per half, so emulator and chip see the
 *  same block geometry and only the DMA half (~1.45 ms) matches stock.
 * ======================================================================== */
#define AUDIO_HALF_FRAMES  64u
#define AUDIO_HALF_WORDS   (AUDIO_HALF_FRAMES * 2u)  /* stereo int32 words */
_Static_assert(AUDIO_HALF_FRAMES % FLIP_BLOCK_SIZE == 0,
               "ALNK half must hold whole app blocks");
_Static_assert(AUDIO_HALF_WORDS == 128u,
               "ALNK LEN must match stock 128 words/half");

static int32_t audio_out_buf[2][AUDIO_HALF_WORDS];
static int32_t audio_in_buf[2][AUDIO_HALF_WORDS];

static flip_audio_cb_t audio_cb = NULL;
static void *audio_user_data = NULL;
static bool audio_running = false;



/* ========================================================================
 *  LCD / SPI1 helpers
 * ======================================================================== */

/* PA-MOD: SPI1 register protocol adapted from pendel-bsp
 * pa_lcd_hw.h (MPL-2.0), verified on a Pocket AMP unit there
 * (2026-11-01): SPI1 CON 0x11D00, BAUD 0x11D04, BUF 0x11D08,
 * ADR 0x11D0C, CNT 0x11D10; CS PB1, D/C PB5, PB6 out, PB7 in,
 * PA9 backlight on = low, IOMAP left at reset. Command = BUF write,
 * data = DMA from RAM (ADR/CNT), done = CON bit15, clear bit14.
 * Define FLIP_LCD_BITBANG for the old GPIO bit-bang fallback
 * (PB3=SCK, PB2=MOSI, pins UNVERIFIED). */
#define SPI1_BAUD_R     REG32(SPI1_BASE + 0x04u)
#define SPI1_ADR_R      REG32(SPI1_BASE + 0x0Cu)
#define SPI1_CNT_R      REG32(SPI1_BASE + 0x10u)

static uint32_t lcd_timeouts __attribute__((unused));

static void spi1_init(void)
{
    /* CS PB1, D/C PB5, PB6 outputs; PB7 input (bus side) */
    FM1_PR(FM1_PB, FM1_OUT) |= (1u << 1);
    FM1_PR(FM1_PB, FM1_OUT) &= ~((1u << 5) | (1u << 6));
    FM1_PR(FM1_PB, FM1_DIR) &= ~((1u << 1) | (1u << 5) | (1u << 6));
    FM1_PR(FM1_PB, FM1_DIR) |= (1u << 7);

    /* PA9 backlight, on = low */
    FM1_PR(FM1_PA, FM1_OUT) &= ~(1u << 9);
    FM1_PR(FM1_PA, FM1_DIR) &= ~(1u << 9);

#ifndef FLIP_LCD_BITBANG
    SPI1_CON_R = 0x4021u;   /* SPI1 master (bsp value) */
    SPI1_BAUD_R = 1u;       /* clock = lsb / (BAUD + 1) */
#endif
}

static inline void spi1_cs_low(void)  { FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 1); }
static inline void spi1_cs_high(void) { FM1_PR(FM1_PB, FM1_OUT) |=  (1u << 1); }
static inline void spi1_dc_cmd(void)  { FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 5); }
static inline void spi1_dc_data(void) { FM1_PR(FM1_PB, FM1_OUT) |=  (1u << 5); }

#ifdef FLIP_LCD_BITBANG
static void spi1_write_byte(uint8_t b)
{
    for (int i = 7; i >= 0; i--) {
        FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 3);
        if (b & (1u << i)) FM1_PR(FM1_PB, FM1_OUT) |= (1u << 2);
        else FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 2);
        FM1_PR(FM1_PB, FM1_OUT) |= (1u << 3);
    }
}
#else
static void spi1_wait(void)
{
    uint32_t n;
    for (n = 0; n < 4000000u && !(SPI1_CON_R & 0x8000u); n++) { }
    if (n == 4000000u) lcd_timeouts++;
    SPI1_CON_R |= 0x4000u;
}
#endif

static void lcd_write_cmd(uint8_t cmd)
{
    spi1_dc_cmd();
    spi1_cs_low();
#ifdef FLIP_LCD_BITBANG
    spi1_write_byte(cmd);
#else
    SPI1_CON_R |= 0x4000u;
    SPI1_BUF_R = cmd;
    spi1_wait();
#endif
    spi1_cs_high();
}

static void lcd_write_data(const uint8_t *data, uint32_t len)
{
    if (len == 0) return;
#ifndef FLIP_LCD_BITBANG
    /* DMA source must be RAM, not XIP .rodata: stage small args. */
    static uint8_t lcd_arg_ram[32];
    if (len <= sizeof(lcd_arg_ram)) {
        for (uint32_t i = 0; i < len; i++) lcd_arg_ram[i] = data[i];
        data = lcd_arg_ram;
    }
#endif
    spi1_dc_data();
    spi1_cs_low();
#ifdef FLIP_LCD_BITBANG
    for (uint32_t i = 0; i < len; i++) spi1_write_byte(data[i]);
#else
    SPI1_CON_R |= 0x4000u;
    SPI1_ADR_R = (uint32_t)(uintptr_t)data;
    SPI1_CNT_R = len;
    spi1_wait();
#endif
    spi1_cs_high();
}

/* Staging for DMA: RGB565 must go out high byte first, so pixels
 * are byte-swapped into RAM before each transfer. Four rows per
 * transfer (1920 B, ~0.5 ms on the wire at BAUD 1) instead of one:
 * a full frame drops from 240 DMA setups/waits to 60, while the
 * USB-audio poll below still runs well inside its 1 ms deadline. */
#define LCD_STAGE_ROWS 4u
static uint8_t lcd_row[LCD_STAGE_ROWS * 240u * 2u]
    __attribute__((aligned(4)));

static void lcd_write_pixels(const flip_color_t *pixels, uint32_t count,
                             uint16_t row_width)
{
    uint32_t stage = LCD_STAGE_ROWS * (uint32_t)row_width;
    while (count > 0) {
        uint32_t chunk = count > stage ? stage : count;
        /* Swap two pixels per word when alignment allows (the
         * framebuffer is 4-aligned and rows are even): each 16-bit
         * half is byte-swapped in place, halves keep their order,
         * so the byte stream is identical to the scalar loop. */
        uint32_t i = 0;
        if (((uintptr_t)pixels & 3u) == 0) {
            const uint32_t *src = (const uint32_t *)(const void *)pixels;
            uint32_t *dst = (uint32_t *)(void *)lcd_row;
            for (; i + 2u <= chunk; i += 2u) {
                uint32_t v = src[i / 2u];
                dst[i / 2u] = ((v & 0x00FF00FFu) << 8) |
                              ((v >> 8) & 0x00FF00FFu);
            }
        }
        for (; i < chunk; i++) {
            lcd_row[2u * i] = (uint8_t)(pixels[i] >> 8);
            lcd_row[2u * i + 1u] = (uint8_t)(pixels[i] & 0xFFu);
        }
        lcd_write_data(lcd_row, chunk * 2u);
        pixels += chunk;
        count -= chunk;
        /* Isochronous USB audio has a 1 ms frame deadline and
         * no retry, but a full-frame blit blocks the main loop
         * far longer than that: while either direction streams,
         * service the device stack between LCD chunks so EP2/EP3
         * packets keep moving. The poll is bounded (a few SIE
         * round trips) and a no-op cost when not streaming is
         * just the two flag reads. Audio ISR preempts as usual. */
        if (flip_usb_audio_capture_streaming() ||
            flip_usb_audio_playback_streaming())
            flip_hal_usb_poll();
    }
}

/* LCD init table lives in flip_lcd_init.h as host-testable data:
 * stock-proven entries (CASET/RASET/MADCTL/COLMOD/INVON) are
 * pinned by the host test; gamma/porch/power stay UNVERIFIED. */

static void lcd_delay_ms(uint32_t ms)
{
    uint32_t t0 = FM1_T4_CNT;
    while (FM1_T4_CNT - t0 < ms * 24000u) { }
}

static void flip_lcd_init_sequence(void)
{
    /* Wrapper per pendel-bsp pa caller: 50 ms, SWRESET, 150 ms, table.
     * Table itself UNVERIFIED (see docs/hal-status.md). */
    lcd_delay_ms(50);
    lcd_write_cmd(0x01);
    lcd_delay_ms(150);
    for (size_t i = 0; i < sizeof(flip_lcd_init_seq) / sizeof(flip_lcd_init_seq[0]); i++) {
        if (flip_lcd_init_seq[i].cmd == FLIP_LCD_DELAY_CMD) {
            /* Delay special command */
            lcd_delay_ms(flip_lcd_init_seq[i].len);
        } else {
            lcd_write_cmd(flip_lcd_init_seq[i].cmd);
            if (flip_lcd_init_seq[i].len > 0) {
                lcd_write_data(flip_lcd_init_seq[i].data, flip_lcd_init_seq[i].len);
            }
        }
    }
    /* Display on (0x29) sent after first frame per pa_lcd_init.h comment */
    lcd_write_cmd(0x29);
}

/* ========================================================================
 *  Flash (SPI NOR) - adapted from fm1_flash.h (PA-MOD)
 *
 *  RAMTEXT RULE: fl_enter() turns XIP off (SFC_CON = 0), so from that
 *  instruction until fl_exit() restores it, NOTHING may execute or be
 *  read from flash: no XIP code, no .rodata, no libc. The four
 *  fl_*_ram entry points therefore live in .ram_text (copied to SRAM
 *  at 0x01C00000 by flip_cstart before any flash call), every helper
 *  they use is always_inline into them, and they touch only registers,
 *  immediates and RAM buffers. tools/check_ramtext.py enforces this
 *  on the cross ELF: the fl_*_ram symbols must sit inside .ram_text
 *  and their disassembly must not call/branch into the XIP window.
 *  Callers (XIP wrappers below) stage program data into RAM first,
 *  because a source buffer may itself live in XIP (.rodata).
 *  IRQs are off for the whole operation, so audio ISRs (XIP) cannot
 *  fire mid-erase; a 4 KiB erase can block audio for its duration
 *  (bounded by the 500 ms wait-ready timeout). UNVERIFIED on
 *  hardware; flashing remains blocked (docs/flash-safety.md).
 * ======================================================================== */

#define FL_RAMTEXT __attribute__((section(".ram_text"), noinline, used))
#define FL_INLINE  static inline __attribute__((always_inline))
/* XIP (0x02xxxxxx) -> RAMTEXT (0x01C0xxxx) is beyond the 23-bit
 * direct-call range (link fails: R_PI32V2_LONG_JUMP_23M2 truncated),
 * so RAM code is called through a pointer the compiler cannot fold
 * back into a direct call. PA-MOD: pendel-bsp fm1_flash.h FL_FAR
 * (MPL-2.0). */
static inline void *fl_far(void *p) { void *volatile q = p; return q; }
#define FL_FAR(fn) ((__typeof__(&fn))fl_far((void *)&fn))

#define FLASH_SECTOR_SIZE  4096u
#define FLASH_PAGE_SIZE    256u

typedef struct { uint32_t sfc_con, spi_con; } fl_saved_t;

FL_INLINE void fl_csync(void) { FM1_CSYNC(); }
FL_INLINE void fl_cache_idle(void) { while (!(CACHE_CON & 0x4000u)) ; }

FL_INLINE void fl_delay(uint32_t n) { volatile uint32_t i = n; while (i--) ; }

FL_INLINE void fl_cs(int high)
{
    PORTD_DIR &= ~1u;
    if (high) PORTD_OUT |= 1u; else PORTD_OUT &= ~1u;
    fl_delay(10);
}

FL_INLINE int fl_spi_wait(void)
{
    uint32_t n = 50000000u;
    fl_csync();
    while (!(SPI0_CON & 0x8000u))
        if (--n == 0) break;
    SPI0_CON |= 0x4000u;
    return n ? 0 : -1;
}

FL_INLINE void fl_tx(uint8_t b)
{
    SPI0_CON |= 8u; SPI0_CON &= ~0x1000u;
    SPI0_BUF = b; fl_spi_wait();
    SPI0_CON &= ~8u;
}

FL_INLINE uint8_t fl_rx(void)
{
    uint8_t v;
    SPI0_CON |= 8u; SPI0_CON |= 0x1000u;
    SPI0_BUF = 0xFFu; fl_spi_wait();
    v = (uint8_t)SPI0_BUF;
    SPI0_CON &= ~8u;
    return v;
}

FL_INLINE void fl_addr(uint32_t a) { fl_tx((uint8_t)(a >> 16)); fl_tx((uint8_t)(a >> 8)); fl_tx((uint8_t)a); }
FL_INLINE uint8_t fl_rdsr(uint8_t cmd) { uint8_t v; fl_cs(0); fl_tx(cmd); v = fl_rx(); fl_cs(1); return v; }
FL_INLINE void fl_wren(void) { fl_cs(0); fl_tx(0x06); fl_cs(1); }

FL_INLINE int fl_enter(fl_saved_t *s)
{
    uint32_t mode;
    /* Check access - simplified for flipside */
    fl_cache_idle();
    s->sfc_con = SFC_CON;
    s->spi_con = SPI0_CON;
    mode = (s->sfc_con >> 8) & 0xFu;
    if (mode == 6u || mode == 7u)
        return -1;
    fl_csync();
    while ((int32_t)SFC_CON < 0) ;                /* SFC idle */
    SFC_CON = 0;                                  /* XIP OFF from here on */
    IOMAP_CON0 &= ~0x20u;                         /* pins -> SPI0 / GPIO */
    SPI0_CON = 0;
    SPI0_CON = 0x1029u;                           /* SDK default */
    fl_csync();
    return 0;
}

FL_INLINE void fl_exit(const fl_saved_t *s)
{
    SPI0_CON = s->spi_con;
    IOMAP_CON0 |= 0x20u;
    fl_csync();
    while ((int32_t)SFC_CON < 0) ;
    SFC_CON = s->sfc_con;                         /* XIP back on */
    fl_csync();
}

FL_INLINE void fl_inval(uint32_t off, uint32_t len)
{
    uint32_t a, e;
    if (off >= FM1_FLASH_XIP_SIZE) return;
    if (len > FM1_FLASH_XIP_SIZE - off) len = FM1_FLASH_XIP_SIZE - off;
    a = FL_XIP(off) & ~31u; e = FL_XIP(off) + len;
    fl_cache_idle();
    for (; a < e; a += 32u) {
        fl_csync();
        __asm__ volatile("flushinv [%0]" :: "r"(a) : "memory");
        fl_csync();
        fl_cache_idle();
    }
}

FL_INLINE int fl_wait_ready(uint32_t max_us, uint32_t *took_us)
{
    uint32_t t0 = FM1_T4_CNT, dt;
    for (;;) {
        dt = (FM1_T4_CNT - t0) / 24u;
        if (!(fl_rdsr(0x05) & 1u)) { *took_us = dt; return 0; }
        if (dt > max_us) { *took_us = dt; return -4; }
    }
}

FL_INLINE void fl_reset_busy(void) __attribute__((unused));
FL_INLINE void fl_reset_busy(void)
{
    uint32_t t0;
    volatile uint8_t cmd = 0x66;
    for (;;) {
        fl_cs(0); fl_tx(cmd); fl_cs(1);
        if (cmd == 0x99) break;
        cmd = 0x99;
    }
    t0 = FM1_T4_CNT;
    while (FM1_T4_CNT - t0 < 24u * 20000u) ;
    REG32(0x10000u) |= 1u << 4;
    for (;;) ;
}



/* ---- entry points: IRQs OFF, args/buffers in RAM ---- */

FL_RAMTEXT
static int fl_jedec_ram(void)
{
    fl_saved_t s; uint32_t id;
    if (fl_enter(&s)) return 0;
    fl_cs(0); fl_tx(0x9F);
    id = (uint32_t)fl_rx() << 16; id |= (uint32_t)fl_rx() << 8; id |= fl_rx();
    fl_cs(1);
    fl_exit(&s);
    return id;
}

FL_RAMTEXT
static int fl_erase4k_ram(uint32_t off, uint32_t *took_us)
{
    fl_saved_t s; int rc;
    if ((off & 0xFFFu))
        return -2;
    if (!took_us) return -3;
    { int erc = fl_enter(&s); if (erc) return erc; }
    fl_wren();
    if (!(fl_rdsr(0x05) & 2u)) rc = -3;           /* WEL did not set */
    else {
        fl_cs(0); fl_tx(0x20); fl_addr(off); fl_cs(1);
        fl_inval(off, 4096u);
        rc = fl_wait_ready(500000u, took_us);
    }
    fl_exit(&s);
    return rc;
}

FL_RAMTEXT
static int fl_prog_ram(uint32_t off, const uint8_t *src, uint32_t n, uint32_t *took_us)
{
    fl_saved_t s; int rc; uint32_t i;
    if (n == 0 || n > 256u || ((off & 0xFFu) + n) > 256u) return -2;    /* one page, no wrap */
    if (!src || !took_us) return -3;
    { int erc = fl_enter(&s); if (erc) return erc; }
    fl_wren();
    if (!(fl_rdsr(0x05) & 2u)) rc = -3;
    else {
        fl_cs(0); fl_tx(0x02); fl_addr(off);
        for (i = 0; i < n; i++) fl_tx(src[i]);
        fl_cs(1);
        fl_inval(off, n);
        rc = fl_wait_ready(50000u, took_us);
    }
    fl_exit(&s);
    return rc;
}

FL_RAMTEXT
static int fl_read_ram(uint32_t off, uint8_t *dst, uint32_t n)
{
    fl_saved_t s; uint32_t i;
    if (!dst) return -3;
    { int erc = fl_enter(&s); if (erc) return erc; }
    fl_cs(0); fl_tx(0x0B); fl_addr(off); fl_tx(0xFF);
    for (i = 0; i < n; i++) dst[i] = fl_rx();
    fl_cs(1);
    fl_exit(&s);
    return 0;
}

/* ---- XIP side wrappers (normal .text) ---- */

static uint32_t fl_jedec(void)
{
    uint32_t f = irq_save(), id = FL_FAR(fl_jedec_ram)();
    irq_restore(f);
    return id;
}

static int fl_erase4k(uint32_t off, uint32_t *took_us)
{
    uint32_t f = irq_save();
    int rc = FL_FAR(fl_erase4k_ram)(off, took_us);
    irq_restore(f);
    return rc;
}

/* Program-data staging: src may be .rodata in XIP, unreadable while
 * XIP is off, so each page chunk is copied to RAM (XIP still on)
 * before entering the RAMTEXT driver. Single-threaded, IRQs off
 * inside; flip_flash_write is not reentrant. */
static uint8_t fl_stage[FLASH_PAGE_SIZE];

static int fl_write(uint32_t off, const uint8_t *src, uint32_t n)
{
    uint32_t took;
    if (!n) return 0;
    if (!src) return -3;
    while (n) {
        uint32_t chunk = 256u - (off & 0xFFu), f;
        int rc;
        if (chunk > n) chunk = n;
        memcpy(fl_stage, src, chunk);
        f = irq_save();
        rc = FL_FAR(fl_prog_ram)(off, fl_stage, chunk, &took);
        irq_restore(f);
        if (rc) return rc;
        off += chunk; src += chunk; n -= chunk;
    }
    return 0;
}

static int fl_read(uint32_t off, uint8_t *dst_ram, uint32_t n)
{
    if (!n) return 0;
    if (!dst_ram) return -3;
    /* dst must be RAM: writes to the XIP window while XIP is off
     * would go nowhere (or fault). Reject instead of corrupting. */
    if ((uint32_t)(uintptr_t)dst_ram >= FM1_FLASH_XIP_BASE &&
        (uint32_t)(uintptr_t)dst_ram < FM1_FLASH_XIP_BASE + FM1_FLASH_XIP_SIZE)
        return -3;
    while (n) {
        uint32_t chunk = n > 256u ? 256u : n, f = irq_save();
        int rc = FL_FAR(fl_read_ram)(off, dst_ram, chunk);
        irq_restore(f);
        if (rc) return rc;
        off += chunk; dst_ram += chunk; n -= chunk;
    }
    return 0;
}



/* ========================================================================
 *  HAL Implementation
 * ======================================================================== */

static bool hal_initialized = false;
/* TIMER4 epoch extension: the raw 24 MHz counter wraps every
 * ~179 s (2^32 ticks). t4_ticks accumulates unsigned raw deltas,
 * sampled every flip_hal_run iteration and on every ms/us read,
 * so callers see a monotonic clock whose only wrap is the
 * documented 2^32 ms/us one. Correct as long as sampling happens
 * at least once per 179 s wrap period (the run loop spins far
 * faster). Seeded once at first init, never rewound by
 * deinit/re-init. UNVERIFIED on hardware (TIMER4 rate/source). */
static uint64_t t4_ticks = 0;
static uint32_t t4_last = 0;
static bool t4_started = false;
static uint64_t t4_now_ticks(void)
{
    uint32_t now = FM1_T4_CNT;
    if (!t4_started) return 0;
    t4_ticks += (uint32_t)(now - t4_last);
    t4_last = now;
    return t4_ticks;
}
/* Panel scan: encoder PC0/PC1 quadrature + the six buttons,
 * sampled every 1 ms by the TIMER1 interrupt (flip_scan_isr_c,
 * priority above the audio ISR so a long DSP half cannot starve
 * it), with flip_hal_run as a fallback sampler under irq_save
 * before the timer starts. Sampling only between main-loop
 * renders lost whole detents and short taps: a render blocks
 * the loop ~100-300 ms (LCD DMA + drawing, audio ISR
 * preempting), far longer than a quadrature state, so the
 * contacts were back at rest by the next poll and the SCENE
 * encoder never moved morph in the chip emulator
 * (emulator/tools/morph-check.py). Sampling in the audio ISR
 * was not enough either: measured ISR entry gaps of 5-9 ms
 * while the DSP half overran its 1.45 ms budget in the
 * emulator. The stock firmware scans its panel from this same
 * timer (2 ms usr_timer); 1 ms here keeps a 2 ms quadrature
 * state from aliasing.
 *
 * Encoder transitions accumulate in encoder_quad and emit one
 * step per full detent (4 states), matching the stock decoder
 * (scripted enc0:+3 moved the stock selection 3 rows) and the
 * host emulator's one-detent-one-step contract; a reversal
 * cancels the partial detent instead of emitting a spurious
 * step. Buttons debounce over 3 stable samples (~3 ms, past a
 * contact-bounce train) and press edges latch in button_edges
 * until the main loop reads them, so a tap that starts and
 * ends between renders still registers exactly once.
 * encoder_delta/button_edges are written by the scan ISR and
 * read-and-cleared by the main loop under irq_save. */
static volatile int32_t encoder_delta = 0;
static int32_t encoder_quad = 0;
static uint32_t encoder_last_pc = 3u; /* contacts open, pulled up */
static volatile uint32_t button_state = 0;
static volatile uint32_t button_edges = 0;
static uint32_t button_candidate = 0;
static uint32_t button_stable = 0;
static void panel_sample(void)
{
    static const int8_t lut[16] = {0, -1, 1, 0, 1, 0, 0, -1,
                                   -1, 0, 0, 1, 0, 1, -1, 0};
    uint32_t pc = FM1_PR(FM1_PC, FM1_IN) & 3u;
    if (pc != encoder_last_pc) {
        encoder_quad += lut[(encoder_last_pc << 2) | pc];
        encoder_last_pc = pc;
        while (encoder_quad >= 4) {
            encoder_quad -= 4;
            encoder_delta++;
        }
        while (encoder_quad <= -4) {
            encoder_quad += 4;
            encoder_delta--;
        }
    }
    /* Stock pin map (active-low, inverted here): PH6=PUSH,
     * PH8=HOME, PH9=MINUS, PA0=PLUS, PA1=LEFT, PA3=RIGHT.
     * FLIP_BTN_PARA has no chip pin and is never reported. */
    uint32_t a = ~FM1_PR(FM1_PA, FM1_IN);
    uint32_t h = ~FM1_PR(FM1_PH, FM1_IN);
    uint32_t raw = 0;
    if (h & (1u << 6)) raw |= FLIP_BTN_PUSH;
    if (h & (1u << 8)) raw |= FLIP_BTN_HOME;
    if (h & (1u << 9)) raw |= FLIP_BTN_MINUS;
    if (a & (1u << 0)) raw |= FLIP_BTN_PLUS;
    if (a & (1u << 1)) raw |= FLIP_BTN_LEFT;
    if (a & (1u << 3)) raw |= FLIP_BTN_RIGHT;
    if (raw != button_candidate) {
        button_candidate = raw;
        button_stable = 0;
    } else if (button_stable < 3u && ++button_stable == 3u) {
        button_edges |= raw & ~button_state;
        button_state = raw;
    }
}
void flip_scan_isr_c(void);
void flip_scan_isr_entry(void); /* hal/crt0.S: save/restore + rti */
void flip_scan_isr_c(void)
{
    FM1_T1_CON |= 1u << 14; /* clear TIMER1 pending */
    panel_sample();
}
static uint32_t adc_values[4] = {2048, 2048, 2048, 2048};

/* ---- Audio ISR ---- */
void flip_audio_isr_c(void);
void flip_audio_isr_entry(void); /* hal/crt0.S: save/restore + rti */
void flip_audio_isr_c(void)
{
    uint8_t pending = PA_ALNK_CON2;
    uint32_t half;

    if (pending & PA_AUDIO_IN) {
        PA_ALNK_CON2 |= 1u << 1;
        half = ((PA_ALNK_CON0 >> 13) & 1u) ^ 1u;
    }

    if (pending & PA_AUDIO_OUT) {
        PA_ALNK_CON2 |= 1u << 0;
        half = ((PA_ALNK_CON0 >> 12) & 1u) ^ 1u;
        /* UAC isochronous service (EP3 take / EP2 queue) before
         * the DSP blocks: the 1 ms iso deadline cannot wait for
         * main-loop bursts between ISR halves. No-op unless a
         * host is streaming; see flip_usb_jieli.c. */
        {
            void flip_usb_jieli_audio_service(void);
            flip_usb_jieli_audio_service();
        }
        if (audio_cb) {
            /* One 64-frame DMA half = whole FLIP_BLOCK_SIZE blocks,
             * the same contract the emulator pumps. */
            for (uint32_t base = 0; base < AUDIO_HALF_FRAMES;
                 base += FLIP_BLOCK_SIZE) {
                int16_t in_l[FLIP_BLOCK_SIZE];
                int16_t in_r[FLIP_BLOCK_SIZE];
                int16_t out_l[FLIP_BLOCK_SIZE];
                int16_t out_r[FLIP_BLOCK_SIZE];

                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                    uint32_t f = base + i;
                    in_l[i] = flip_alnk_rx_to_q15(
                        (uint32_t)audio_in_buf[half][f * 2]);
                    in_r[i] = flip_alnk_rx_to_q15(
                        (uint32_t)audio_in_buf[half][f * 2 + 1]);
                }

                audio_cb(in_l, in_r, out_l, out_r, FLIP_BLOCK_SIZE,
                         audio_user_data);
                /* Iso service between/after the DSP blocks too:
                 * one service per 64-frame half is 689 Hz against
                 * the 1 kHz iso frame rate, so frames whose SOF
                 * lands mid-half wait for the main loop and some
                 * expire empty (measured ~14% in the emulator).
                 * Servicing after each 32-frame block spaces the
                 * checks by the DSP block time (~0.5 ms), inside
                 * every 1 ms frame. Bounded: two endpoint checks
                 * plus at most one packet copy each way; no-op
                 * unless streaming. */
                {
                    void flip_usb_jieli_audio_service(void);
                    flip_usb_jieli_audio_service();
                }

                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                    uint32_t f = base + i;
                    audio_out_buf[half][f * 2] =
                        flip_alnk_q15_to_tx(out_l[i]);
                    audio_out_buf[half][f * 2 + 1] =
                        flip_alnk_q15_to_tx(out_r[i]);
                }
            }
        }
    }
}

/* ---- Init / Deinit ---- */

int flip_hal_init(void)
{
    if (hal_initialized) return 0;

    /* TIMER4 free-running 24 MHz: do not assume the SPL left it
     * running (found by booting in the Pocket AMP emulator: the LCD
     * delay spun forever on a stopped counter). Same setup the
     * stock-derived bench code uses: source 2, enable, clear pend. */
    if ((FM1_T4_CON & 0xFu) != ((2u << 2) | 1u)) {
        FM1_T4_CON = 0;
        FM1_T4_PRD = 0xFFFFFFFFu;
        FM1_T4_CNT = 0;
        FM1_T4_CON = (2u << 2) | 1u | (1u << 14);
    }

    /* GPIO: Buttons */
    FM1_PR(FM1_PA, FM1_DIR) |= (1u << 0) | (1u << 1) | (1u << 3);
    FM1_PR(FM1_PA, FM1_DIE) |= (1u << 0) | (1u << 1) | (1u << 3);
    FM1_PR(FM1_PA, FM1_PU)  |= (1u << 0) | (1u << 1) | (1u << 3);
    FM1_PR(FM1_PH, FM1_DIR) |= (1u << 6) | (1u << 8) | (1u << 9);
    FM1_PR(FM1_PH, FM1_DIE) |= (1u << 6) | (1u << 8) | (1u << 9);
    FM1_PR(FM1_PH, FM1_PU)  |= (1u << 6) | (1u << 8) | (1u << 9);

    /* Encoder: PC0, PC1 */
    FM1_PR(FM1_PC, FM1_DIR) |= (1u << 0) | (1u << 1);
    FM1_PR(FM1_PC, FM1_DIE) |= (1u << 0) | (1u << 1);
    FM1_PR(FM1_PC, FM1_PU)  |= (1u << 0) | (1u << 1);
    encoder_last_pc = FM1_PR(FM1_PC, FM1_IN) & 3u;
    encoder_quad = 0;

    /* ADC pins: analog inputs, digital input and pulls OFF */
    FM1_PR(FM1_PA, FM1_DIR) |= (1u << 10);
    FM1_PR(FM1_PA, FM1_DIE) &= ~(1u << 10);
    FM1_PR(FM1_PA, FM1_PU)  &= ~(1u << 10);
    FM1_PR(FM1_PA, FM1_PD)  &= ~(1u << 10);
    FM1_PR(FM1_PC, FM1_DIR) |= (1u << 10);
    FM1_PR(FM1_PC, FM1_DIE) &= ~(1u << 10);
    FM1_PR(FM1_PC, FM1_PU)  &= ~(1u << 10);
    FM1_PR(FM1_PC, FM1_PD)  &= ~(1u << 10);

    /* Initialize SPI1 for LCD */
    spi1_init();
    flip_lcd_init_sequence();

    /* Zero audio buffers */
    for (int h = 0; h < 2; h++) {
        for (uint32_t i = 0; i < AUDIO_HALF_WORDS; i++) {
            audio_out_buf[h][i] = 0;
            audio_in_buf[h][i] = 0;
        }
    }

    /* PC5..PC9 outputs at the stock levels: PC OUT 0x1C0 (PC6/PC7/PC8
     * high, PC5/PC9 low) in the stock trace. pendel-bsp drives all
     * five high as UNVERIFIED "enables" (probably button LEDs);
     * driving undocumented enables high on faith is exactly what the
     * stock comparison refuted for PC5/PC9, so default to stock.
     * FLIP_PC5_PC9_HIGH restores the all-high variant for a bench
     * test once hardware + backup exist; never the default. */
    for (int b = 5; b <= 9; b++) {
        FM1_PR(FM1_PC, FM1_DIE) |= (1u << b);
        FM1_PR(FM1_PC, FM1_DIR) &= ~(1u << b);
    }
    FM1_PR(FM1_PC, FM1_OUT) =
        (FM1_PR(FM1_PC, FM1_OUT) & ~(0x1Fu << 5)) | (0x7u << 6);
#ifdef FLIP_PC5_PC9_HIGH
    FM1_PR(FM1_PC, FM1_OUT) |= (1u << 5) | (1u << 9);
#endif

    /* PA2 low during link start */
    FM1_PR(FM1_PA, FM1_DIR) &= ~(1u << 2);
    FM1_PR(FM1_PA, FM1_DIE) |= (1u << 2);
    FM1_PR(FM1_PA, FM1_OUT) &= ~(1u << 2);

    /* IOMAP: ALNK0 on port A */
    PA_IOMAP_CON5 = (PA_IOMAP_CON5 & ~0xC0u) | 0x40u;

    /* ALNK0 configuration */
    PA_ALNK_CON0 = 0;
    PA_ALNK_CON1 = 0;
    PA_ALNK_CON2 = 0;
    PA_ALNK_CON3 = 0;

    PA_ALNK_CON3 |= 3u;
    FM1_PR(FM1_PA, FM1_DIR) &= ~(1u << 4);  FM1_PR(FM1_PA, FM1_DIE) |= (1u << 4);  FM1_PR(FM1_PA, FM1_OUT) |= (1u << 4);
    FM1_PR(FM1_PA, FM1_DIR) &= ~(1u << 6);  FM1_PR(FM1_PA, FM1_DIE) |= (1u << 6);  FM1_PR(FM1_PA, FM1_OUT) |= (1u << 6);
    FM1_PR(FM1_PA, FM1_DIR) &= ~(1u << 5);  FM1_PR(FM1_PA, FM1_DIE) |= (1u << 5);  FM1_PR(FM1_PA, FM1_OUT) |= (1u << 5);
    FM1_PR(FM1_PA, FM1_DIR) |= (1u << 8);    FM1_PR(FM1_PA, FM1_DIE) |= (1u << 8);
    FM1_PR(FM1_PA, FM1_DIR) &= ~(1u << 7);  FM1_PR(FM1_PA, FM1_DIE) |= (1u << 7);  FM1_PR(FM1_PA, FM1_OUT) |= (1u << 7);

    PA_ALNK_CON0 |= 0x100u;
    PA_ALNK_CON0 |= 0x80u;
    PA_ALNK_CON0 &= ~0x40u;
    PA_ALNK_LEN = AUDIO_HALF_WORDS;  /* words/half, stock = 128 */
    PA_ALNK_CON0 &= ~0x400u;
    PA_ALNK_CON0 &= ~0x200u;
    FM1_CLK_CON2 &= 0xFFFFF0FFu;
    PA_ALNK_CON3 &= ~0x1Cu;
    PA_ALNK_CON3 = (uint8_t)((PA_ALNK_CON3 & 0x1Fu) | 0x80u);

    PA_ALNK_ADR1 = (uint32_t)(uintptr_t)audio_in_buf;
    PA_ALNK_CON1 |= 0x10u | 0x80u | 0x40u;
    PA_ALNK_ADR0 = (uint32_t)(uintptr_t)audio_out_buf;
    PA_ALNK_CON1 |= 0x1u;
    PA_ALNK_CON1 &= ~0x8u;
    PA_ALNK_CON1 |= 0x4u;
    PA_ALNK_CON2 = 0x0Fu;

    /* Attach ISR */
    FM1_VEC[FM1_IRQ_ALNK0] = (uint32_t)(uintptr_t)flip_audio_isr_entry;
    /* ICFG packs 8 sources per word, one nibble each: IRQ 11 is
     * nibble 3 of word 1. Writing the low nibble enabled IRQ 8
     * instead and the ALNK interrupt never fired (silent device,
     * found in the Pocket AMP emulator). */
    FM1_ICFG(FM1_IRQ_ALNK0) =
        (FM1_ICFG(FM1_IRQ_ALNK0) & ~(0xFu << ((FM1_IRQ_ALNK0 & 7u) * 4u))) |
        ((((3u & 7u) << 1) | 1u) << ((FM1_IRQ_ALNK0 & 7u) * 4u));

    /* Enable ALNK0 */
    PA_ALNK_CON0 |= 0x800u;

    for (volatile uint32_t d = 0; d < 5 * 24000; d++);
    FM1_PR(FM1_PA, FM1_OUT) |= (1u << 2);

    /* Panel scan on TIMER1, 1 ms (PRD 24000 at the 24 MHz
     * crystal, prescaler 1), priority 6: above the audio ISR
     * (3) so a DSP half that overruns cannot starve the scan,
     * below the fault level. Interrupts go live in
     * flip_audio_start (icfg master/global enables); until then
     * flip_hal_run's fallback sampler covers the panel. */
    FM1_VEC[FM1_IRQ_TIMER1] = (uint32_t)(uintptr_t)flip_scan_isr_entry;
    FM1_ICFG(FM1_IRQ_TIMER1) =
        (FM1_ICFG(FM1_IRQ_TIMER1) &
         ~(0xFu << ((FM1_IRQ_TIMER1 & 7u) * 4u))) |
        ((((6u & 7u) << 1) | 1u) << ((FM1_IRQ_TIMER1 & 7u) * 4u));
    FM1_T1_CON = 0;
    FM1_T1_PRD = 24000u;
    FM1_T1_CNT = 0;
    FM1_T1_CON = 9u; /* crystal source + on, prescaler 1 */

    /* Watchdog */
    fm1_wdt_arm(0xAu);

    if (!t4_started) {
        t4_last = FM1_T4_CNT;
        t4_ticks = t4_last;
        t4_started = true;
    }
    hal_initialized = true;

    flip_log("hal: JieLi HAL initialized (JEDEC 0x%06X)\n", fl_jedec());
    return 0;
}

void flip_usb_jieli_stop(void); /* hal/flip_usb_jieli.c */
void flip_hal_deinit(void)
{
    if (!hal_initialized) return;
    FM1_T1_CON = 0; /* panel scan off */
    flip_usb_jieli_stop();
    flip_audio_stop();
    fm1_wdt_stop();
    hal_initialized = false;
}

int flip_hal_run(void)
{
    uint32_t iter = 0;
    while (1) {
        flip_hal_wdt_feed();
        (void)t4_now_ticks(); /* keep the TIMER4 epoch current */
        if ((iter++ & 0x3FFu) == 0) saradc_poll();

        /* Fallback panel sampler (the TIMER1 scan ISR is the
         * real 1 ms cadence): irq_save keeps it atomic against
         * the scan ISR's panel_sample. */
        {
            uint32_t f = irq_save();
            panel_sample();
            irq_restore(f);
        }

        /* USB device service (poll-driven, main-loop context):
         * one poll per iteration, plus a bounded 1 ms-step window
         * while enumeration/replies are in flight, so a control
         * transfer completes in milliseconds instead of one step
         * per ~150 ms UI render. Audio ISR preempts throughout. */
        flip_hal_usb_poll();
        if (flip_hal_usb_needs_service()) {
            uint32_t start = flip_hal_ms();
            while (flip_hal_usb_needs_service() &&
                   (uint32_t)(flip_hal_ms() - start) < 25u) {
                /* 1 ms cadence, streaming or not. The audio ISR
                 * services EP2/EP3 after every DSP block, so
                 * the iso deadline no longer depends on this
                 * loop; polling continuously here only held
                 * the SIE busy flag against the ISR service
                 * and burned the CPU the DSP needed (measured
                 * in the emulator: ~14% empty iso frames with
                 * continuous poll + once-per-half ISR service,
                 * ~7% with per-block ISR service alone, 0 empty
                 * and 7419/7419 playback acked with both). */
                {
                    uint32_t t = flip_hal_ms();
                    while (flip_hal_ms() == t) flip_hal_wdt_feed();
                }
                flip_hal_usb_poll();
            }
        }

        if (flip_app_main_iter() < 0) break;
    }
    return 0;
}

/* ---- Audio ---- */

int flip_audio_setup(flip_audio_cb_t cb, void *user_data, uint32_t sample_rate, uint32_t block_size)
{
    if (sample_rate != FLIP_SAMPLE_RATE || block_size != FLIP_BLOCK_SIZE || !cb) return -1;
    if (audio_running) return -1;
    audio_cb = cb;
    audio_user_data = user_data;
    return 0;
}

int flip_audio_start(void)
{
    if (!audio_cb) return -1;
    if (audio_running) return -1;
    audio_running = true;
    FM1_ILAT_CLR = 0xFFu;
    /* icfg bit 8 is the software master enable and bit 9 the
     * global enable sti sets; both must be on or no interrupt is
     * ever taken (the SPL handover leaves bit 8 clear for us;
     * found silent in the Pocket AMP emulator). */
    uint32_t icfg;
    __asm__ volatile("%0 = icfg" : "=r"(icfg));
    irq_restore(icfg | 0x300u);
    FM1_IRQ_ON();
    return 0;
}

void flip_audio_stop(void)
{
    if (!audio_running) return;
    audio_running = false;
    PA_ALNK_CON0 &= ~0x800u;
    __asm__ volatile("cli" ::: "memory");
}

uint32_t flip_hal_read_volume_pct(void)
{
    return adc_values[2] * 1000 / 4095;
}

/* ---- Input ---- */

uint32_t flip_hal_read_buttons(void)
{
    /* Held state plus any press edges latched since the last
     * read (a tap between renders registers once, then the
     * next read shows the release). */
    uint32_t f = irq_save();
    uint32_t v = button_state | button_edges;
    button_edges = 0;
    irq_restore(f);
    return v;
}

int32_t flip_hal_read_encoder_delta(void)
{
    uint32_t f = irq_save();
    int32_t d = encoder_delta;
    encoder_delta = 0;
    irq_restore(f);
    return d;
}

uint32_t flip_hal_read_adc(uint32_t channel)
{
    if (channel >= 4) return 0;
    return adc_values[channel];
}

/* ---- Display ---- */

int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const flip_color_t *pixels)
{
    if (!pixels && (w > 0 && h > 0)) return -1;
    if (x >= FLIP_LCD_WIDTH || y >= FLIP_LCD_HEIGHT) return 0;
    if (x + w > FLIP_LCD_WIDTH) w = FLIP_LCD_WIDTH - x;
    if (y + h > FLIP_LCD_HEIGHT) h = FLIP_LCD_HEIGHT - y;
    if (w == 0 || h == 0) return 0;

    uint8_t caset[4], raset[4];
    flip_lcd_window_bytes(x, y, w, h, caset, raset);
    lcd_write_cmd(0x2A);
    lcd_write_data(caset, 4);
    lcd_write_cmd(0x2B);
    lcd_write_data(raset, 4);

    lcd_write_cmd(0x2C);
    lcd_write_pixels(pixels, (uint32_t)w * h, w);
    return 0;
}

int flip_lcd_clear(flip_color_t color)
{
    uint8_t caset[4], raset[4];
    flip_lcd_window_bytes(0, 0, FLIP_LCD_WIDTH, FLIP_LCD_HEIGHT,
                          caset, raset);
    lcd_write_cmd(0x2A);
    lcd_write_data(caset, 4);
    lcd_write_cmd(0x2B);
    lcd_write_data(raset, 4);
    lcd_write_cmd(0x2C);
    for (uint32_t i = 0; i < 240; i++) {
        lcd_row[2u * i] = (uint8_t)(color >> 8);
        lcd_row[2u * i + 1u] = (uint8_t)(color & 0xFFu);
    }
    for (uint32_t row = 0; row < 240; row++)
        lcd_write_data(lcd_row, 240u * 2u);
    return 0;
}


int flip_lcd_backlight(uint32_t pct)
{
    if (pct > 100u) return -1;
    /* PA9 backlight, on = low (PA-MOD, spi1_init above). No
     * PWM/brightness control is traced for this pin, so the
     * honest chip behaviour is on/off: 0 = off, anything else
     * = on. Dim levels from the power model therefore read as
     * "on" on hardware until a brightness path is verified;
     * sleep blanking (0) is real. */
    if (pct == 0)
        FM1_PR(FM1_PA, FM1_OUT) |= (1u << 9);
    else
        FM1_PR(FM1_PA, FM1_OUT) &= ~(1u << 9);
    return 0;
}

/* ---- Logging ----
 * No UART/USB-CDC console is brought up on chip yet, so logging is a
 * deliberate no-op (not fake output). Wire this to CDC once the USB
 * device stack exists; see docs/hal-status.md. */
void flip_log(const char *fmt, ...)
{
    (void)fmt;
}

void flip_log_hex(const uint8_t *data, uint32_t len)
{
    (void)data;
    (void)len;
}

/* ---- Startup (crt0 duties, called from hal/crt0.S) ----
 * PA-MOD: sequence adapted from pendel-bsp (MPL-2.0) fm1_irq_init +
 * hwtest fm1_cstart, with attribution. UNVERIFIED on FLIPSIDE
 * hardware: SPL handover, vector table ownership and the debug
 * STATUS area are taken from pendel-bsp documentation, not measured.
 * Clock/cache are deliberately NOT reprogrammed here: the SPL/stock
 * clock setup is inherited (flip_hal_clock_check only reads it back).
 * The watchdog is armed later by flip_hal_init, as before. */
extern uint32_t _sdata[], _edata[], _data_load[];
extern uint32_t _sbss[], _ebss[];
extern uint32_t _spool[], _epool[];
extern uint32_t _rt_start[], _rt_end[], _rt_load[];
extern const char flip_fatal_stubs[];

/* Crash record in .noinit: survives resets so the next boot (or a
 * debugger) can see which vector fired. Layout is ours. */
struct flip_crash {
    uint32_t magic;      /* 0x464C4950 'FLIP' once written */
    uint32_t count;
    uint32_t vec;
    uint32_t rets;       /* interrupted return address */
    uint32_t psr;
    /* Block J: full fatal frame for the telemetry fault dump.
     * Appended fields; the five above keep their offsets. */
    uint32_t icfg, usp, ssp, sp;
    uint32_t regs[16];   /* r0..r15 */
};
static struct flip_crash flip_crash
    __attribute__((section(".noinit"), used));

void flip_fault_c(const uint32_t *frame);
void flip_cstart(void);

void flip_fault_c(const uint32_t *frame)
{
    /* Frame (hal/crt0.S): r0..r15, reti, rete, retx, rets(stub+6),
     * psr, icfg, usp, ssp, sp, rets(orig). Vector = stub index. */
    flip_crash.magic = 0x464C4950u;
    flip_crash.count++;
    flip_crash.vec = (frame[19] - (uint32_t)(uintptr_t)flip_fatal_stubs) / 6u - 1u;
    flip_crash.rets = frame[25];
    flip_crash.psr = frame[20];
    flip_crash.icfg = frame[21];
    flip_crash.usp = frame[22];
    flip_crash.ssp = frame[23];
    flip_crash.sp = frame[24];
    for (uint32_t i = 0; i < 16u; i++) flip_crash.regs[i] = frame[i];
}

bool flip_hal_last_crash(flip_crash_info_t *out)
{
    if (!out || flip_crash.magic != 0x464C4950u ||
        flip_crash.count == 0 || flip_crash.count > 1000000u)
        return false;
    out->count = flip_crash.count;
    out->vec = flip_crash.vec;
    out->rets = flip_crash.rets;
    out->psr = flip_crash.psr;
    out->icfg = flip_crash.icfg;
    out->usp = flip_crash.usp;
    out->ssp = flip_crash.ssp;
    out->sp = flip_crash.sp;
    for (uint32_t i = 0; i < 16u; i++) out->regs[i] = flip_crash.regs[i];
    return true;
}

static void flip_irq_init(void)
{
    for (uint32_t i = 0; i < 32u; i++)
        REG32(0x1EEF100u + 4u * i) = 0;   /* every source off (CPU0) */
    FM1_ILAT_CLR = 0xFFu;
    REG32(0x1EEF0D4u) = 0xFFFFFFFFu;      /* EMU_MSG: clear causes */
    if (!(REG32(0x1EEE240u) & 1u))
        REG32(0x1EEE240u) = 0xE7u;        /* DBG_WR_EN unlock */
    REG32(0x1EEE248u) = 0xFFFFFFFFu;      /* DBG_MSG_CLR */
    for (uint32_t i = 0; i < 128u; i++)
        FM1_VEC[i] = (uint32_t)(uintptr_t)(flip_fatal_stubs + 6u * i);
    /* CPU exception (vector 1): enable, priority 7. */
    FM1_ICFG(1) = (FM1_ICFG(1) & ~0xF0u) | 0xF0u;
    /* Divide-by-zero trap off: the compiler may speculate a guarded
     * divide, and a trap would reset the device (pendel-bsp note). */
    REG32(0x1EEF0D0u) &= ~(1u << 2);      /* EMU_CON */
}

/* Chip audio path: the app DSP entry point has no user_data, so
 * adapt it to the HAL callback contract here. Registration lives
 * in flip_cstart (chip only); the host emulator registers its own
 * adapter, so flip_app_init must not do this. */
static void flip_chip_audio_cb(const int16_t *in_l, const int16_t *in_r,
                               int16_t *out_l, int16_t *out_r,
                               uint32_t nframes, void *user_data)
{
    (void)user_data;
    flip_app_process_block(in_l, in_r, out_l, out_r, nframes);
}

void flip_cstart(void)
{
    flip_irq_init();
    for (uint32_t *d = _sbss; d < _ebss; d++) *d = 0;
    for (uint32_t *d = _spool; d < _epool; d++) *d = 0;
    const uint32_t *s = _data_load;
    for (uint32_t *d = _sdata; d < _edata; d++) *d = *s++;
    s = _rt_load;
    for (uint32_t *d = _rt_start; d < _rt_end; d++) *d = *s++;

    if (flip_hal_init() != 0) {
        for (;;) { }
    }
    flip_app_init();
    /* Register and start audio before the UI loop: without this
     * the ALNK ISR runs with no callback and the device is silent
     * (found by booting the cross binary in the Pocket AMP
     * emulator). Setup/start failure is not fatal to the UI loop,
     * which stays up for diagnosis. */
    if (flip_audio_setup(flip_chip_audio_cb, NULL, FLIP_SAMPLE_RATE,
                         FLIP_BLOCK_SIZE) == 0)
        (void)flip_audio_start();
    (void)flip_hal_run();
    for (;;) { }
}

/* ---- Minimal snprintf ----
 * The vendor pi32v2 libc has no snprintf/vsnprintf (verified with nm
 * on lib/r3/libc.a, 2026-12-22). flip_app uses "%02u/%02u" and
 * "%s %d"; this original implementation covers %s %c %d %i %u %x %X
 * %% with optional 0-padding width. Returns chars that would be
 * written, always NUL-terminates when size > 0. */
static int flip_fmt_uint(char *out, size_t size, size_t pos,
                         uint32_t v, unsigned base, int upper,
                         int width, int zero_pad)
{
    char digits[10];
    int n = 0;
    if (v == 0) digits[n++] = '0';
    while (v != 0) {
        uint32_t d = v % base;
        digits[n++] = (char)(d < 10 ? '0' + (int)d
                                    : (upper ? 'A' : 'a') + (int)d - 10);
        v /= base;
    }
    for (int pad = width - n; pad > 0; pad--) {
        if (pos + 1 < size) out[pos] = zero_pad ? '0' : ' ';
        pos++;
    }
    while (n > 0) {
        if (pos + 1 < size) out[pos] = digits[--n];
        else n--;
        pos++;
    }
    return (int)pos;
}

int vsnprintf(char *out, size_t size, const char *fmt, va_list ap)
{
    size_t pos = 0;
    if (!fmt || (size > 0 && !out)) return -1;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            if (pos + 1 < size) out[pos] = *p;
            pos++;
            continue;
        }
        p++;
        if (*p == '%') {
            if (pos + 1 < size) out[pos] = '%';
            pos++;
            continue;
        }
        int zero_pad = 0;
        int width = 0;
        if (*p == '0') { zero_pad = 1; p++; }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p - '0');
            p++;
        }
        switch (*p) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = 0;
            while (s[len]) len++;
            for (int pad = width - len; pad > 0; pad--) {
                if (pos + 1 < size) out[pos] = ' ';
                pos++;
            }
            while (*s) {
                if (pos + 1 < size) out[pos] = *s;
                pos++;
                s++;
            }
            break;
        }
        case 'c': {
            int c = va_arg(ap, int);
            if (pos + 1 < size) out[pos] = (char)c;
            pos++;
            break;
        }
        case 'd':
        case 'i': {
            int32_t v = va_arg(ap, int);
            uint32_t uv;
            if (v < 0) {
                if (pos + 1 < size) out[pos] = '-';
                pos++;
                if (width > 0) width--;
                uv = (uint32_t)(-(v + 1)) + 1u;
            } else {
                uv = (uint32_t)v;
            }
            pos = (size_t)flip_fmt_uint(out, size, pos, uv, 10, 0,
                                        width, zero_pad);
            break;
        }
        case 'u':
            pos = (size_t)flip_fmt_uint(out, size, pos,
                                        va_arg(ap, unsigned), 10, 0,
                                        width, zero_pad);
            break;
        case 'x':
        case 'X':
            pos = (size_t)flip_fmt_uint(out, size, pos,
                                        va_arg(ap, unsigned), 16,
                                        *p == 'X', width, zero_pad);
            break;
        default:
            if (pos + 1 < size) out[pos] = '%';
            pos++;
            if (*p) {
                if (pos + 1 < size) out[pos] = *p;
                pos++;
            }
            break;
        }
        if (!*p) break;
    }
    if (size > 0) out[pos < size ? pos : size - 1] = '\0';
    return (int)pos;
}

int snprintf(char *out, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(out, size, fmt, ap);
    va_end(ap);
    return r;
}

/* ---- P33 mailbox + watchdog ----
 * PA-MOD: adapted from pendel-bsp fm1_sys.h (MPL-2.0, Leo Kuroshita /
 * Hügelton Instruments) for the flipside HAL. Register protocol:
 * CS via P33_CON bits 0/8, byte transfer via P33_DAT + CON bit4,
 * busy = CON bit1. UNVERIFIED on flipside hardware. */
static uint8_t p33_xfer(uint8_t b)
{
    uint32_t n = 100000u;
    FM1_P33_DAT = b;
    FM1_P33_CON |= 1u << 4;
    (void)FM1_P33_CON;
    while ((FM1_P33_CON & (1u << 1)) && --n) { }
    return (uint8_t)FM1_P33_DAT;
}

static void p33_cs(uint32_t a)
{
    if (a & 0x8000u) {
        FM1_P33_CON |= (1u << 0) | (1u << 8);
    } else {
        FM1_P33_CON &= ~(1u << 8);
        FM1_P33_CON |= 1u << 0;
    }
}

static void p33_op(uint32_t op, uint32_t a, uint8_t d)
{
    p33_cs(a);
    (void)p33_xfer((uint8_t)((op << 5) | ((a >> 8) & 3u)));
    (void)p33_xfer((uint8_t)a);
    (void)p33_xfer(d);
    FM1_P33_CON &= ~((1u << 0) | (1u << 8));
}

static void p33_write(uint32_t a, uint8_t d) { p33_op(0, a, d); }
static void p33_or(uint32_t a, uint8_t d)    { p33_op(1, a, d); }
static void p33_and(uint32_t a, uint8_t d)   { p33_op(2, a, d); }

#define P3_VLD_KEEP 0x17u

static void fm1_wdt_arm(uint8_t t)
{
    p33_write(FM1_P3_WDT_CON, 0);
    p33_and(P3_VLD_KEEP, (uint8_t)~0x40u);
    p33_write(FM1_P3_WDT_CON, (uint8_t)((t & 0x0Fu) | 0x40u));
    p33_or(FM1_P3_WDT_CON, 0x10u);
}

static void fm1_wdt_stop(void)
{
    p33_write(FM1_P3_WDT_CON, 0);
}

void flip_hal_wdt_feed(void)
{
    p33_or(FM1_P3_WDT_CON, 0x40u);
}

/* ---- Flash HAL entry points (bounds-checked wrappers) ---- */

int flip_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (len == 0) return 0;
    if (!buf) return -1;
    if (addr >= FM1_FLASH_XIP_SIZE || len > FM1_FLASH_XIP_SIZE - addr)
        return -1;
    return fl_read(addr, buf, len);
}

int flip_flash_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (len == 0) return 0;
    if (!buf) return -1;
    if (addr >= FM1_FLASH_XIP_SIZE || len > FM1_FLASH_XIP_SIZE - addr)
        return -1;
    /* NOR page rule: a single HAL write must not cross a 256 B page
     * (same contract as the emulator HAL, cycle 12). */
    if ((addr & 0xFFu) + len > 256u) return -1;
    /* Calibration fence: runtime writes only in the journal;
     * BTIF/OTP/USR/key_mac and head/app/VM are never written. */
    if (addr < FLIP_FLASH_WRITABLE_BASE ||
        addr + len > FLIP_FLASH_WRITABLE_END) return -1;
    return fl_write(addr, buf, len);
}

int flip_flash_erase_sector(uint32_t addr)
{
    uint32_t took = 0;
    if (addr >= FM1_FLASH_XIP_SIZE || (addr & 0xFFFu)) return -1;
    if (addr < FLIP_FLASH_WRITABLE_BASE ||
        addr + FLIP_FLASH_SECTOR > FLIP_FLASH_WRITABLE_END) return -1;
    return fl_erase4k(addr, &took);
}

uint32_t flip_hal_ms(void)
{
    /* Epoch-extended TIMER4 (see t4_now_ticks): the raw ~179 s
     * wrap never reaches callers; only the 2^32 ms wrap remains.
     * 0 before first init. UNVERIFIED clock source on hardware. */
    if (!t4_started) return 0;
    return (uint32_t)(t4_now_ticks() / 24000u);
}

/* ---- SARADC ----
 * PA-MOD: conversion sequence adapted from pendel-bsp fm1_adc.h
 * (MPL-2.0). CON bits: [2:0] clock divider (SDK: 6), bit3 set,
 * bit4 enable, bit6 start/clear, bit7 pending, [11:8] channel,
 * [15:12] start delay (SDK: 15). 10-bit result in RES[9:0].
 * Channels: volume pot PA10 = ch2 (CONFIRMED against stock: ch2
 * sweep moved the stock master-volume overlay, 2026-12-22 spike).
 * Battery PC10 = ch9 is stock-traced: stock firmware starts ch9
 * conversions at the pot rate (1690 vs ch2 1688 in 4 s, ch15=114),
 * and injecting adc9 from t=0 moves the stock icon on a measured
 * scale (red below 550, full at >=625, 10-bit; flip_battery.h).
 * The icon lags step changes by seconds, which is why an earlier
 * spike saw no change. The divider is still unknown, so
 * adc_values[3] feeds the stock-scale gauge, never a percent. */
static int32_t saradc_read(uint32_t ch)
{
    uint32_t con = 6u | 8u | (15u << 12);   /* SDK divider/delay */
    SARADC_CON = 0;
    if (FM1_WLA_CON0 & (1u << 14))
        FM1_WLA_CON0 &= ~(1u << 14);
    SARADC_CON = (con & 0xF00Fu) | 0x40u | ((ch & 0xFu) << 8);
    SARADC_CON |= 0x10u;
    SARADC_CON |= 0x40u;
    for (uint32_t t = 0; t < 20000u; t++) {
        if (SARADC_CON & 0x80u) {
            uint32_t v = SARADC_RES & 0x3FFu;
            SARADC_CON = 0x40u;
            SARADC_CON = 0;
            return (int32_t)v;
        }
    }
    SARADC_CON = 0x40u;
    SARADC_CON = 0;
    return -1;
}

/* Poll volume + battery into adc_values (scaled 10-bit -> 12-bit to
 * match flip_hal_read_volume_pct's /4095). adc_values[2] = volume
 * (ch2 confirmed), adc_values[3] = battery (ch9 stock-traced, see
 * above). Called from flip_hal_run's loop; a failed conversion
 * keeps the previous value. */
static void saradc_poll(void)
{
    int32_t v = saradc_read(SARADC_CH_VOLUME);
    if (v >= 0) adc_values[2] = (uint32_t)v << 2;
    v = saradc_read(SARADC_CH_BATTERY);
    if (v >= 0) adc_values[3] = (uint32_t)v << 2;
}

/* ---- Clock verification (read-only) ----
 * Stock clock per RE notes (fm1_clock.h): 24 MHz crystal, PLL1
 * 540 MHz, system 360 MHz (x2/3). Register values below are the
 * stock bootloader's. This only READS and reports mismatches; it
 * does not reprogram PLL/clock (that must run from RAM with IRQs
 * off and is UNVERIFIED here). Returns a bitmask of mismatches:
 * bit0 CLK_SYS_CON, bit1 PLL1_CON0, bit2 PLL1_CON1, bit3 HSB_CON,
 * bit4 CLK_MUX_CON bit8 clear. 0 = stock 360 MHz setup present. */
uint32_t flip_hal_clock_check(void)
{
    uint32_t bad = 0;
    if (REG32(0x10014u) != 6u) bad |= 1u << 0;
    if (REG32(0x119A8u) != 0x0940022Bu) bad |= 1u << 1;
    if (REG32(0x119ACu) != 0x0750310Cu) bad |= 1u << 2;
    if (REG32(0x10008u) != 0x00010200u) bad |= 1u << 3;
    if (!(REG32(0x1000Cu) & (1u << 8))) bad |= 1u << 4;
    return bad;
}

uint32_t flip_hal_us(void)
{
    if (!t4_started) return 0;
    return (uint32_t)(t4_now_ticks() / 24u);
}

void flip_hal_wdt_stop(void)
{
    fm1_wdt_stop();
}
