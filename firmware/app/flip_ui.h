#ifndef FLIP_UI_H
#define FLIP_UI_H

/*
 * flip_ui.h - UI foundation (stage 0 of the faithful mockup plan,
 * docs/ui-foundation.md): exact design tokens of the approved
 * flipside-ui-mockup at 240x240 and the bitmap-font types.
 *
 * Tokens are the mockup CSS values verbatim (1cqw = 2.4px):
 *   --lcd #0a0d0f  --panel #141a1f  --lcd-line #2e3942 (C: one tone up)
 *   --lcd-ink #f0f3f4  --lcd-dim #8b969e  --lcd-faint #5c686f
 *   --cyan #35c4dc (selection)  --teal #2fbf9b (active)
 *   --amber #e8a33d (warning/rec/clip)  track #1d262e
 *   footer/toast bg #171e24, block off edge #2a343c,
 *   icon off #454f57. No red, no orange, no green: color only
 *   ever means state.
 * Type scale (px @240): 9/10/11/12/14/16/20/28/48/56 (variant C:
 * min 9px, gamma-boosted 2bpp levels, no letter-spacing <=10px,
 * faint never used for small text - dim instead; small text uses
 * the 500/400 tables - 600 read too thick on device, Pedro
 * 2026-12-23 - visibility comes from the gamma),
 * Archivo 400/500/600 + IBM Plex Mono 400/500, 2bpp bitmaps
 * generated offline (tools/gen_fonts.py -> app/flip_fonts.h).
 * Spacing: 2/4/6/8/12/16, screen padding 8 top / 12 sides.
 *
 * License: GPL-3.0-only (font bitmaps: SIL OFL 1.1, see
 * flip_fonts.h header).
 */

#include <stdint.h>
#include <stddef.h>

#define UI_RGB(r, g, b) \
    ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))

enum {
    UI_COL_BG     = UI_RGB(0x0a, 0x0d, 0x0f), /* --lcd */
    UI_COL_PANEL  = UI_RGB(0x14, 0x1a, 0x1f), /* --panel */
    UI_COL_LINE   = UI_RGB(0x2e, 0x39, 0x42), /* --lcd-line */
    UI_COL_INK    = UI_RGB(0xf0, 0xf3, 0xf4), /* --lcd-ink */
    UI_COL_DIM    = UI_RGB(0x8b, 0x96, 0x9e), /* --lcd-dim */
    UI_COL_FAINT  = UI_RGB(0x5c, 0x68, 0x6f), /* --lcd-faint */
    UI_COL_CYAN   = UI_RGB(0x35, 0xc4, 0xdc), /* selection */
    UI_COL_TEAL   = UI_RGB(0x2f, 0xbf, 0x9b), /* active */
    UI_COL_AMBER  = UI_RGB(0xe8, 0xa3, 0x3d), /* warning */
    UI_COL_TRACK  = UI_RGB(0x1d, 0x26, 0x2e), /* bar track */
    UI_COL_FOOTER = UI_RGB(0x17, 0x1e, 0x24), /* hint pill bg */
    UI_COL_EDGE   = UI_RGB(0x2a, 0x34, 0x3c), /* block off edge */
    UI_COL_ICONOFF = UI_RGB(0x55, 0x61, 0x6b) /* status icon off */
};

/* One 2bpp glyph: advance/bearing in px, yoff relative to the
 * baseline (negative above it), bits offset into the font blob. */
typedef struct {
    int8_t adv;
    uint8_t w, h;
    int8_t xoff, yoff;
    uint32_t off;
} ui_glyph_t;

typedef struct {
    uint8_t size;      /* em px at 240 */
    uint8_t ascent, descent;
    uint16_t nglyphs;
    const char *big_map; /* NULL: full charset; else subset chars */
    const ui_glyph_t *glyphs;
    const uint8_t *bits;
} ui_font_t;

#endif /* FLIP_UI_H */
