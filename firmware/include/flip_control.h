#ifndef FLIP_CONTROL_H
#define FLIP_CONTROL_H
/*
 * flip_control.h — Control-plane base: one event model for buttons,
 * encoder, footswitch (Chocolate), expression, MIDI and BLE/USB
 * transports. Bounded queue, debouncing, long-press detection.
 * No allocation; safe to feed from interrupt/transport context and
 * drain from the main loop. Audio path never touches this.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
    FLIP_EV_NONE = 0, FLIP_EV_PRESS, FLIP_EV_RELEASE, FLIP_EV_LONG_PRESS,
    FLIP_EV_ENCODER, FLIP_EV_EXPRESSION, FLIP_EV_MIDI_CC, FLIP_EV_MIDI_PC
};
typedef struct {
    uint8_t type;
    uint8_t id;        /* button/footswitch index or CC number */
    int32_t value;     /* encoder delta / expression permille / CC value */
    uint32_t time_ms;
} flip_event_t;

#define FLIP_CONTROL_QUEUE 32
#define FLIP_CONTROL_BUTTONS 8
typedef struct {
    flip_event_t queue[FLIP_CONTROL_QUEUE];
    uint8_t head, tail, count;
    uint32_t dropped;              /* overflow counter, never blocks */
    struct {
        bool stable, raw;
        uint32_t raw_since_ms;
        uint32_t pressed_since_ms;
        bool long_fired;
    } btn[FLIP_CONTROL_BUTTONS];
    uint32_t debounce_ms;          /* default 20 */
    uint32_t long_press_ms;        /* default 500 */
    uint16_t expr_min, expr_max;   /* expression calibration raw range */
    int32_t expr_smooth;           /* smoothed permille */
} flip_control_t;

void flip_control_init(flip_control_t *c);
/* Feed raw button level; call regularly with monotonic ms. */
void flip_control_button(flip_control_t *c, uint8_t id, bool pressed,
                         uint32_t now_ms);
void flip_control_encoder(flip_control_t *c, int32_t delta, uint32_t now_ms);
/* Expression raw ADC -> calibrated/smoothed permille event. */
void flip_control_expression(flip_control_t *c, uint16_t raw, uint32_t now_ms);
void flip_control_midi_cc(flip_control_t *c, uint8_t cc, uint8_t value,
                          uint32_t now_ms);
void flip_control_midi_pc(flip_control_t *c, uint8_t program, uint32_t now_ms);
/* Drain one event. Returns false when empty. */
bool flip_control_poll(flip_control_t *c, flip_event_t *out);
#ifdef __cplusplus
}
#endif
#endif
