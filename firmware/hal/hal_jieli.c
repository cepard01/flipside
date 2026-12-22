/*
 * hal_jieli.c — JieLi pi32v2 HAL implementation for Pocket AMP (AC791N / WL82)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * Hardware mappings (from RE notes and pendel-bsp):
 *   SoC: JieLi AC79 / WL82, pi32v2 32-bit CPU
 *   Flash: 1 MiB SPI NOR (Puya P25Q80, JEDEC 0x856014), 3-byte addressing
 *   Audio: ALNK0 I2S-like on Port A
 *     PA4 MCLK, PA5 SCLK, PA6 LRCK, PA7 DAT0 (out), PA8 DAT1 (in)
 *     24-bit samples, 44118 Hz, 32-frame half-buffers (64 frames double-buffered)
 *     IRQ 11 (FM1_IRQ_ALNK0)
 *   Display: ST7789 240x240 RGB565, SPI1
 *     CS PB1, DC PB5, Backlight PA9 (active-low)
 *     MADCTL 0x60, RASET rows 40-279
 *   Controls: 6 buttons (PH6, PH8, PH9, PA0, PA1, PA3 active-low)
 *     Encoder PC0/PC1, Volume pot PA10 (SARADC ch2), Battery PC10 (SARADC ch9)
 *   USB Device FS: MIDI EP1, CDC EP2/3, UAC EP4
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

/* ========================================================================
 *  JieLi pi32v2 register definitions (from pendel-bsp fm1_cc.h, fm1_gpio.h, etc.)
 * ======================================================================== */

#define REG32(a)        (*(volatile uint32_t *)(a))
#define REG16(a)        (*(volatile uint16_t *)(a))
#define REG8(a)         (*(volatile uint8_t *)(a))

/* GPIO port base addresses (FM1) */
#define FM1_PA          0x50000u
#define FM1_PB          0x50020u
#define FM1_PC          0x50040u
#define FM1_PH          0x500E0u

#define FM1_OUT         0x00u
#define FM1_DIR         0x04u
#define FM1_DIE         0x08u
#define FM1_PU          0x0Cu
#define FM1_PD          0x10u
#define FM1_IN          0x14u

#define FM1_PR(port, reg)   REG32((port) + (reg))

/* System / Clock */
#define FM1_SYS_CON     REG32(0x10000u)          /* PWR_CON also at 0x10000 */
#define FM1_CLK_CON0    REG32(0x10004u)
#define FM1_CLK_CON1    REG32(0x10008u)
#define FM1_CLK_CON2    REG32(0x1000Cu)
#define FM1_T4_CNT      REG32(0x10804u)          /* TIMER4, 24 MHz free-running */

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

/* SARADC */
#define SARADC_CON      REG32(0x13E00u)
#define SARADC_DAT      REG32(0x13E04u)

/* Interrupts (from fm1_irq.h) */
#define FM1_VEC         ((volatile uint32_t *)0x01C7FE00u)
#define FM1_ICFG(n)     REG32(0x1EEF100u + 4u * ((n) >> 3))
#define FM1_ILAT_CLR    REG32(0x1EEF1A4u)
#define FM1_IRQ_ALNK0   11u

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

/* ========================================================================
 *  Audio double-buffer (32-frame half, 2 halves = 64 frames, stereo int32)
 * ======================================================================== */
#define AUDIO_HALF_FRAMES  32u
#define AUDIO_BUF_WORDS    (AUDIO_HALF_FRAMES * 2u * 2u)  /* stereo int32 per half */

static int32_t audio_out_buf[2][AUDIO_BUF_WORDS / 2];
static int32_t audio_in_buf[2][AUDIO_BUF_WORDS / 2];

static flip_audio_cb_t audio_cb = NULL;
static void *audio_user_data = NULL;
static bool audio_running = false;



/* ========================================================================
 *  LCD / SPI1 helpers
 * ======================================================================== */

static void spi1_init(void)
{
    /* Configure SPI1 pins: PB1=CS, PB5=DC, PA9=BL (backlight) */
    /* PB1 output (CS), PB5 output (DC) */
    FM1_PR(FM1_PB, FM1_DIR) &= ~((1u << 1) | (1u << 5));
    FM1_PR(FM1_PB, FM1_DIE) |= ((1u << 1) | (1u << 5));
    FM1_PR(FM1_PB, FM1_OUT) |= (1u << 1);   /* CS high (inactive) */

    /* PA9 output (backlight, active-low) */
    FM1_PR(FM1_PA, FM1_DIR) &= ~(1u << 9);
    FM1_PR(FM1_PA, FM1_DIE) |= (1u << 9);
    FM1_PR(FM1_PA, FM1_OUT) |= (1u << 9);   /* backlight off initially */

    /* Configure SPI1 hardware registers */
    /* SPI1 on JieLi: need to check exact register map.
     * For LCD init, we'll use bit-banged SPI on PB1/PB5/PB3/PB2.
     * Framebuffer can use DMA later. */
}

static inline void spi1_cs_low(void)  { FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 1); }
static inline void spi1_cs_high(void) { FM1_PR(FM1_PB, FM1_OUT) |=  (1u << 1); }
static inline void spi1_dc_cmd(void)  { FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 5); }
static inline void spi1_dc_data(void) { FM1_PR(FM1_PB, FM1_OUT) |=  (1u << 5); }

static void spi1_write_byte(uint8_t b)
{
    /* Bit-bang SPI on PB3=SCK, PB2=MOSI (need to verify pins from SDK) */
    for (int i = 7; i >= 0; i--) {
        FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 3); /* SCK low */
        if (b & (1u << i)) FM1_PR(FM1_PB, FM1_OUT) |= (1u << 2);  /* MOSI */
        else FM1_PR(FM1_PB, FM1_OUT) &= ~(1u << 2);
        FM1_PR(FM1_PB, FM1_OUT) |= (1u << 3);  /* SCK high */
    }
}

static void lcd_write_cmd(uint8_t cmd)
{
    spi1_cs_low();
    spi1_dc_cmd();
    spi1_write_byte(cmd);
    spi1_cs_high();
}

static void lcd_write_data(const uint8_t *data, uint32_t len)
{
    spi1_cs_low();
    spi1_dc_data();
    for (uint32_t i = 0; i < len; i++) spi1_write_byte(data[i]);
    spi1_cs_high();
}

/* LCD init sequence from pa_lcd_init.h (PA-MOD: adapted for flipside HAL) */
static const struct {
    uint8_t cmd;
    uint8_t len;
    uint8_t data[14];
} lcd_init_seq[] = {
    { 0x28, 0, { 0 } },                                     /* display off */
    { 0x11, 0, { 0 } },                                     /* sleep out */
    { 0xFF, 120, { 0 } },                                   /* delay 120ms (cmd=0xFF special) */
    { 0x2A, 4, { 0x00, 0x00, 0x00, 0xEF } },                /* CASET: 0-239 */
    { 0x2B, 4, { 0x00, 0x28, 0x01, 0x17 } },                /* RASET: 40-279 (PA-MOD: verified offset) */
    { 0xB2, 5, { 0x0C, 0x0C, 0x0C, 0x00, 0x33 } },
    { 0x20, 0, { 0 } },                                     /* inversion off */
    { 0xB7, 1, { 0x56 } },
    { 0xBB, 1, { 0x18 } },
    { 0xC0, 1, { 0x2C } },
    { 0xC2, 1, { 0x01 } },
    { 0xC3, 1, { 0x1F } },
    { 0xC4, 1, { 0x20 } },
    { 0xC6, 1, { 0x0F } },
    { 0xD0, 2, { 0xA6, 0xA1 } },
    { 0xE0, 14, { 0xD0, 0x0D, 0x14, 0x0B, 0x0B, 0x07, 0x3A, 0x44, 0x50, 0x08, 0x13, 0x13, 0x2D, 0x32 } },
    { 0xE1, 14, { 0xD0, 0x0D, 0x14, 0x0B, 0x0B, 0x07, 0x3A, 0x44, 0x50, 0x08, 0x13, 0x13, 0x2D, 0x32 } },
    { 0x36, 1, { 0x60 } },                                  /* MADCTL: quarter turn */
    { 0x3A, 1, { 0x55 } },                                  /* RGB565 */
    { 0xE7, 1, { 0x00 } },
    { 0x51, 1, { 0xFF } },                                  /* brightness max */
    { 0x21, 0, { 0 } },                                     /* inversion on */
};

static void lcd_init_sequence(void)
{
    for (size_t i = 0; i < sizeof(lcd_init_seq) / sizeof(lcd_init_seq[0]); i++) {
        if (lcd_init_seq[i].cmd == 0xFF) {
            /* Delay special command */
            for (volatile uint32_t d = 0; d < (uint32_t)lcd_init_seq[i].len * 24000; d++);
        } else {
            lcd_write_cmd(lcd_init_seq[i].cmd);
            if (lcd_init_seq[i].len > 0) {
                lcd_write_data(lcd_init_seq[i].data, lcd_init_seq[i].len);
            }
        }
    }
    /* Display on (0x29) sent after first frame per pa_lcd_init.h comment */
    lcd_write_cmd(0x29);
}

/* ========================================================================
 *  Flash (SPI NOR) - adapted from fm1_flash.h (PA-MOD)
 * ======================================================================== */

#define FLASH_SECTOR_SIZE  4096u
#define FLASH_PAGE_SIZE    256u

typedef struct { uint32_t sfc_con, spi_con; } fl_saved_t;

static inline void fl_csync(void) { FM1_CSYNC(); }
static inline void fl_cache_idle(void) { while (!(CACHE_CON & 0x4000u)) ; }

static inline void fl_delay(uint32_t n) { volatile uint32_t i = n; while (i--) ; }

static inline void fl_cs(int high)
{
    PORTD_DIR &= ~1u;
    if (high) PORTD_OUT |= 1u; else PORTD_OUT &= ~1u;
    fl_delay(10);
}

static inline int fl_spi_wait(void)
{
    uint32_t n = 50000000u;
    fl_csync();
    while (!(SPI0_CON & 0x8000u))
        if (--n == 0) break;
    SPI0_CON |= 0x4000u;
    return n ? 0 : -1;
}

static inline void fl_tx(uint8_t b)
{
    SPI0_CON |= 8u; SPI0_CON &= ~0x1000u;
    SPI0_BUF = b; fl_spi_wait();
    SPI0_CON &= ~8u;
}

static inline uint8_t fl_rx(void)
{
    uint8_t v;
    SPI0_CON |= 8u; SPI0_CON |= 0x1000u;
    SPI0_BUF = 0xFFu; fl_spi_wait();
    v = (uint8_t)SPI0_BUF;
    SPI0_CON &= ~8u;
    return v;
}

static inline void fl_addr(uint32_t a) { fl_tx((uint8_t)(a >> 16)); fl_tx((uint8_t)(a >> 8)); fl_tx((uint8_t)a); }
static inline uint8_t fl_rdsr(uint8_t cmd) { uint8_t v; fl_cs(0); fl_tx(cmd); v = fl_rx(); fl_cs(1); return v; }
static inline void fl_wren(void) { fl_cs(0); fl_tx(0x06); fl_cs(1); }

static inline int fl_enter(fl_saved_t *s)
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

static inline void fl_exit(const fl_saved_t *s)
{
    SPI0_CON = s->spi_con;
    IOMAP_CON0 |= 0x20u;
    fl_csync();
    while ((int32_t)SFC_CON < 0) ;
    SFC_CON = s->sfc_con;                         /* XIP back on */
    fl_csync();
}

static inline void fl_inval(uint32_t off, uint32_t len)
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

static inline int fl_wait_ready(uint32_t max_us, uint32_t *took_us)
{
    uint32_t t0 = FM1_T4_CNT, dt;
    for (;;) {
        dt = (FM1_T4_CNT - t0) / 24u;
        if (!(fl_rdsr(0x05) & 1u)) { *took_us = dt; return 0; }
        if (dt > max_us) { *took_us = dt; return -4; }
    }
}

static inline void fl_reset_busy(void)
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

static int fl_erase4k_ram(uint32_t off, uint32_t *took_us)
{
    fl_saved_t s; int rc;
    if ((off & 0xFFFu))
        return -2;
    if (!took_us) return -3;
    { int rc = fl_enter(&s); if (rc) return rc; }
    fl_wren();
    if (!(fl_rdsr(0x05) & 2u)) rc = -3;           /* WEL did not set */
    else {
        uint32_t issued = FM1_T4_CNT;
        fl_cs(0); fl_tx(0x20); fl_addr(off); fl_cs(1);
        fl_inval(off, 4096u);
        rc = fl_wait_ready(500000u, took_us);
    }
    fl_exit(&s);
    return rc;
}

static int fl_prog_ram(uint32_t off, const uint8_t *src, uint32_t n, uint32_t *took_us)
{
    fl_saved_t s; int rc; uint32_t i;
    if (n == 0 || n > 256u || ((off & 0xFFu) + n) > 256u) return -2;    /* one page, no wrap */
    if (!src || !took_us) return -3;
    { int rc = fl_enter(&s); if (rc) return rc; }
    fl_wren();
    if (!(fl_rdsr(0x05) & 2u)) rc = -3;
    else {
        uint32_t issued = FM1_T4_CNT;
        fl_cs(0); fl_tx(0x02); fl_addr(off);
        for (i = 0; i < n; i++) fl_tx(src[i]);
        fl_cs(1);
        fl_inval(off, n);
        rc = fl_wait_ready(50000u, took_us);
    }
    fl_exit(&s);
    return rc;
}

static int fl_read_ram(uint32_t off, uint8_t *dst, uint32_t n)
{
    fl_saved_t s; uint32_t i;
    if (!dst) return -3;
    { int rc = fl_enter(&s); if (rc) return rc; }
    fl_cs(0); fl_tx(0x0B); fl_addr(off); fl_tx(0xFF);
    for (i = 0; i < n; i++) dst[i] = fl_rx();
    fl_cs(1);
    fl_exit(&s);
    return 0;
}

/* ---- XIP side wrappers (normal .text) ---- */

static uint32_t fl_jedec(void)
{
    uint32_t f = irq_save(), id = fl_jedec_ram();
    irq_restore(f);
    return id;
}

static int fl_erase4k(uint32_t off, uint32_t *took_us)
{
    uint32_t f = irq_save();
    int rc = fl_erase4k_ram(off, took_us);
    irq_restore(f);
    return rc;
}

static int fl_write(uint32_t off, const uint8_t *src_ram, uint32_t n)
{
    uint32_t took, o, left;
    if (!n) return 0;
    if (!src_ram) return -3;
    for (o = off, left = n; left; ) {
        uint32_t chunk = 256u - (o & 0xFFu);
        if (chunk > left) chunk = left;
        o += chunk; left -= chunk;
    }
    while (n) {
        uint32_t chunk = 256u - (off & 0xFFu), f;
        int rc;
        if (chunk > n) chunk = n;
        f = irq_save();
        rc = fl_prog_ram(off, src_ram, chunk, &took);
        irq_restore(f);
        if (rc) return rc;
        off += chunk; src_ram += chunk; n -= chunk;
    }
    return 0;
}

static int fl_read(uint32_t off, uint8_t *dst_ram, uint32_t n)
{
    if (!n) return 0;
    if (!dst_ram) return -3;
    while (n) {
        uint32_t chunk = n > 256u ? 256u : n, f = irq_save();
        int rc = fl_read_ram(off, dst_ram, chunk);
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
static uint64_t boot_time_ns = 0;
static uint32_t button_state = 0;
static int32_t encoder_delta = 0;
static uint32_t adc_values[4] = {2048, 2048, 2048, 2048};

/* ---- Audio ISR ---- */
static void audio_isr(void)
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
        if (audio_cb && audio_user_data) {
            int16_t in_l[AUDIO_HALF_FRAMES];
            int16_t in_r[AUDIO_HALF_FRAMES];
            int16_t out_l[AUDIO_HALF_FRAMES];
            int16_t out_r[AUDIO_HALF_FRAMES];

            for (uint32_t i = 0; i < AUDIO_HALF_FRAMES; i++) {
                int32_t sample = audio_in_buf[half][i * 2];
                in_l[i] = (int16_t)((sample >> 9) & 0xFFFF);
                sample = audio_in_buf[half][i * 2 + 1];
                in_r[i] = (int16_t)((sample >> 9) & 0xFFFF);
            }

            audio_cb(in_l, in_r, out_l, out_r, AUDIO_HALF_FRAMES, audio_user_data);

            for (uint32_t i = 0; i < AUDIO_HALF_FRAMES; i++) {
                audio_out_buf[half][i * 2] = ((int32_t)out_l[i]) << 7;
                audio_out_buf[half][i * 2 + 1] = ((int32_t)out_r[i]) << 7;
            }
        }
    }
}

/* ---- Init / Deinit ---- */

int flip_hal_init(void)
{
    if (hal_initialized) return 0;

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

    /* ADC pins */
    FM1_PR(FM1_PA, FM1_DIR) |= (1u << 10);
    FM1_PR(FM1_PA, FM1_DIE) |= (1u << 10);
    FM1_PR(FM1_PC, FM1_DIR) |= (1u << 10);
    FM1_PR(FM1_PC, FM1_DIE) |= (1u << 10);

    /* Initialize SPI1 for LCD */
    spi1_init();
    lcd_init_sequence();

    /* Zero audio buffers */
    for (int h = 0; h < 2; h++) {
        for (uint32_t i = 0; i < AUDIO_BUF_WORDS / 2; i++) {
            audio_out_buf[h][i] = 0;
            audio_in_buf[h][i] = 0;
        }
    }

    /* Power enables (PC5..PC9 high) */
    for (int b = 5; b <= 9; b++) {
        FM1_PR(FM1_PC, FM1_DIE) |= (1u << b);
        FM1_PR(FM1_PC, FM1_OUT) |= (1u << b);
        FM1_PR(FM1_PC, FM1_DIR) &= ~(1u << b);
    }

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
    PA_ALNK_LEN = AUDIO_HALF_FRAMES;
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
    FM1_VEC[FM1_IRQ_ALNK0] = (uint32_t)(uintptr_t)audio_isr;
    FM1_ICFG(FM1_IRQ_ALNK0) = (FM1_ICFG(FM1_IRQ_ALNK0) & ~0xFu) | ((((3 & 7) << 1) | 1u) << 0);

    /* Enable ALNK0 */
    PA_ALNK_CON0 |= 0x800u;

    for (volatile uint32_t d = 0; d < 5 * 24000; d++);
    FM1_PR(FM1_PA, FM1_OUT) |= (1u << 2);

    /* Watchdog */
    fm1_wdt_arm(0xAu);

    boot_time_ns = (uint64_t)FM1_T4_CNT;
    hal_initialized = true;

    flip_log("hal: JieLi HAL initialized (JEDEC 0x%06X)\n", fl_jedec());
    return 0;
}

void flip_hal_deinit(void)
{
    if (!hal_initialized) return;
    flip_audio_stop();
    fm1_wdt_stop();
    hal_initialized = false;
}

int flip_hal_run(void)
{
    while (1) {
        flip_hal_wdt_feed();

        uint32_t a = ~FM1_PR(FM1_PA, FM1_IN);
        uint32_t h = ~FM1_PR(FM1_PH, FM1_IN);
        button_state = ((h >> 6) & 1u) | ((h >> 7) & 2u) | ((h >> 7) & 4u) | ((a << 3) & 8u) | ((a << 3) & 16u) | ((a << 2) & 32u);

        static uint32_t last_pc = 0;
        uint32_t pc = FM1_PR(FM1_PC, FM1_IN) & 3u;
        if (pc != last_pc) {
            static const int8_t lut[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
            encoder_delta += lut[(last_pc << 2) | pc];
            last_pc = pc;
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
    __asm__ volatile("csync\n\tsti" ::: "memory");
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
    return button_state;
}

int32_t flip_hal_read_encoder_delta(void)
{
    int32_t d = encoder_delta;
    encoder_delta = 0;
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

    lcd_write_cmd(0x2A);
    uint8_t caset[4] = {0x00, x, 0x00, x + w - 1};
    lcd_write_data(caset, 4);

    lcd_write_cmd(0x2B);
    uint8_t raset[4] = {0x00, y + 40, 0x00, y + h - 1 + 40};
    lcd_write_data(raset, 4);

    lcd_write_cmd(0x2C);
    spi1_cs_low();
    spi1_dc_data();
    for (uint32_t i = 0; i < (uint32_t)w * h; i++) {
        uint16_t px = pixels[i];
        spi1_write_byte(px >> 8);
        spi1_write_byte(px & 0xFF);
    }
    spi1_cs_high();
    return 0;
}

int flip_lcd_clear(flip_color_t color)
{
    lcd_write_cmd(0x2A);
    uint8_t caset[4] = {0x00, 0, 0x00, 239};
    lcd_write_data(caset, 4);
    lcd_write_cmd(0x2B);
    uint8_t raset[4] = {0x00, 40, 0x01, 0x17};
    lcd_write_data(raset, 4);
    lcd_write_cmd(0x2C);
    spi1_cs_low();
    spi1_dc_data();
    uint8_t hi = color >> 8;
    uint8_t lo = color & 0xFF;
    for (uint32_t i = 0; i < 240 * 240; i++) {
        spi1_write_byte(hi);
        spi1_write_byte(lo);
    }
    spi1_cs_high();
    return 0;
}

