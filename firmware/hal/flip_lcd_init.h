#ifndef FLIP_LCD_INIT_H
#define FLIP_LCD_INIT_H

/*
 * flip_lcd_init.h — ST7789-class panel init table + window encoding
 * as host-testable data.
 *
 * Provenance: table adapted from pendel-bsp pa_lcd_init.h
 * (MPL-2.0, PA-MOD); gamma/porch/power entries are UNVERIFIED —
 * no stock evidence covers them. What the stock SPI1 trace does
 * prove (docs/stock-emulation-feasibility.md, study-only facts):
 * CASET 0..239, RASET 40..279, MADCTL 0x60, COLMOD 0x55,
 * INVON, DISPON, D/C on PB5, CS on PB1. The host test pins
 * exactly those observed values in this table and in the window
 * encoder below; everything else stays marked UNVERIFIED.
 *
 * License: GPL-3.0-only (see LICENSE); PA-MOD parts MPL-2.0.
 */

#include <stdint.h>

#define FLIP_LCD_ROW_OFFSET 40u /* RASET starts at row 40 (stock) */
#define FLIP_LCD_DELAY_CMD 0xFFu /* table pseudo-command: delay len ms */

typedef struct {
    uint8_t cmd;
    uint8_t len;
    uint8_t data[14];
} flip_lcd_init_entry_t;

static const flip_lcd_init_entry_t flip_lcd_init_seq[] = {
    { 0x28, 0, { 0 } },                                     /* display off */
    { 0x11, 0, { 0 } },                                     /* sleep out */
    { FLIP_LCD_DELAY_CMD, 120, { 0 } },                     /* delay 120 ms */
    { 0x2A, 4, { 0x00, 0x00, 0x00, 0xEF } },                /* CASET: 0-239 (stock) */
    { 0x2B, 4, { 0x00, 0x28, 0x01, 0x17 } },                /* RASET: 40-279 (stock) */
    { 0xB2, 5, { 0x0C, 0x0C, 0x0C, 0x00, 0x33 } },          /* UNVERIFIED */
    { 0x20, 0, { 0 } },                                     /* inversion off (UNVERIFIED; INVON below is stock) */
    { 0xB7, 1, { 0x56 } },                                  /* UNVERIFIED */
    { 0xBB, 1, { 0x18 } },                                  /* UNVERIFIED */
    { 0xC0, 1, { 0x2C } },                                  /* UNVERIFIED */
    { 0xC2, 1, { 0x01 } },                                  /* UNVERIFIED */
    { 0xC3, 1, { 0x1F } },                                  /* UNVERIFIED */
    { 0xC4, 1, { 0x20 } },                                  /* UNVERIFIED */
    { 0xC6, 1, { 0x0F } },                                  /* UNVERIFIED */
    { 0xD0, 2, { 0xA6, 0xA1 } },                            /* UNVERIFIED */
    { 0xE0, 14, { 0xD0, 0x0D, 0x14, 0x0B, 0x0B, 0x07, 0x3A, 0x44, 0x50, 0x08, 0x13, 0x13, 0x2D, 0x32 } }, /* gamma UNVERIFIED */
    { 0xE1, 14, { 0xD0, 0x0D, 0x14, 0x0B, 0x0B, 0x07, 0x3A, 0x44, 0x50, 0x08, 0x13, 0x13, 0x2D, 0x32 } }, /* gamma UNVERIFIED */
    { 0x36, 1, { 0x60 } },                                  /* MADCTL 0x60 (stock) */
    { 0x3A, 1, { 0x55 } },                                  /* COLMOD RGB565 (stock) */
    { 0xE7, 1, { 0x00 } },                                  /* UNVERIFIED */
    { 0x51, 1, { 0xFF } },                                  /* brightness max (UNVERIFIED) */
    { 0x21, 0, { 0 } },                                     /* INVON (stock) */
    /* DISPON (0x29) is sent by the HAL after this table. */
};

#define FLIP_LCD_INIT_COUNT \
    (sizeof(flip_lcd_init_seq) / sizeof(flip_lcd_init_seq[0]))

/* Encode CASET/RASET argument bytes for a clipped 240x240 window.
 * Rows carry the +40 panel offset, so row ends reach 279 and
 * need the full 16-bit big-endian encoding (a uint8_t truncation
 * here was the bug this encoder replaces). Caller guarantees
 * x+w <= 240, y+h <= 240, w/h >= 1. */
static inline void flip_lcd_window_bytes(uint16_t x, uint16_t y,
                                         uint16_t w, uint16_t h,
                                         uint8_t caset[4],
                                         uint8_t raset[4])
{
    uint16_t x_end = (uint16_t)(x + w - 1u);
    uint16_t y_start = (uint16_t)(y + FLIP_LCD_ROW_OFFSET);
    uint16_t y_end = (uint16_t)(y + h - 1u + FLIP_LCD_ROW_OFFSET);
    caset[0] = (uint8_t)(x >> 8);
    caset[1] = (uint8_t)(x & 0xFFu);
    caset[2] = (uint8_t)(x_end >> 8);
    caset[3] = (uint8_t)(x_end & 0xFFu);
    raset[0] = (uint8_t)(y_start >> 8);
    raset[1] = (uint8_t)(y_start & 0xFFu);
    raset[2] = (uint8_t)(y_end >> 8);
    raset[3] = (uint8_t)(y_end & 0xFFu);
}

#endif /* FLIP_LCD_INIT_H */
