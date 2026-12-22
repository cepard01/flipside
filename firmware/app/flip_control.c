/*
 * flip_control.c — Control-plane event model (base).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_control.h"
#include <string.h>

void flip_control_init(flip_control_t *c)
{
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->debounce_ms = 20;
    c->long_press_ms = 500;
    c->expr_min = 0;
    c->expr_max = 4095;
}
static void push(flip_control_t *c, uint8_t type, uint8_t id,
                 int32_t value, uint32_t now_ms)
{
    if (c->count >= FLIP_CONTROL_QUEUE) { c->dropped++; return; }
    flip_event_t *e = &c->queue[c->tail];
    e->type = type; e->id = id; e->value = value; e->time_ms = now_ms;
    c->tail = (uint8_t)((c->tail + 1) % FLIP_CONTROL_QUEUE);
    c->count++;
}
void flip_control_button(flip_control_t *c, uint8_t id, bool pressed,
                         uint32_t now_ms)
{
    if (!c || id >= FLIP_CONTROL_BUTTONS) return;
    /* bool from untrusted transport: normalize via comparison */
    pressed = pressed != false;
    if (pressed != c->btn[id].raw) {
        c->btn[id].raw = pressed;
        c->btn[id].raw_since_ms = now_ms;
    }
    if (c->btn[id].raw != c->btn[id].stable &&
        now_ms - c->btn[id].raw_since_ms >= c->debounce_ms) {
        c->btn[id].stable = c->btn[id].raw;
        if (c->btn[id].stable) {
            c->btn[id].pressed_since_ms = now_ms;
            c->btn[id].long_fired = false;
            push(c, FLIP_EV_PRESS, id, 1, now_ms);
        } else {
            push(c, FLIP_EV_RELEASE, id, 0, now_ms);
        }
    }
    if (c->btn[id].stable && !c->btn[id].long_fired &&
        now_ms - c->btn[id].pressed_since_ms >= c->long_press_ms) {
        c->btn[id].long_fired = true;
        push(c, FLIP_EV_LONG_PRESS, id, 1, now_ms);
    }
}
void flip_control_encoder(flip_control_t *c, int32_t delta, uint32_t now_ms)
{
    if (!c || delta == 0) return;
    if (delta > 1000) delta = 1000;
    if (delta < -1000) delta = -1000;
    push(c, FLIP_EV_ENCODER, 0, delta, now_ms);
}
void flip_control_expression(flip_control_t *c, uint16_t raw, uint32_t now_ms)
{
    if (!c) return;
    int32_t span = (int32_t)c->expr_max - (int32_t)c->expr_min;
    if (span <= 0) return;
    int32_t v = ((int32_t)raw - (int32_t)c->expr_min) * 1000 / span;
    if (v < 0) v = 0;
    if (v > 1000) v = 1000;
    c->expr_smooth += (v - c->expr_smooth) / 4;  /* light smoothing */
    push(c, FLIP_EV_EXPRESSION, 0, c->expr_smooth, now_ms);
}
void flip_control_midi_cc(flip_control_t *c, uint8_t cc, uint8_t value,
                          uint32_t now_ms)
{
    if (!c || cc > 127 || value > 127) return;
    push(c, FLIP_EV_MIDI_CC, cc, value, now_ms);
}
void flip_control_midi_pc(flip_control_t *c, uint8_t program, uint32_t now_ms)
{
    if (!c || program > 127) return;
    push(c, FLIP_EV_MIDI_PC, program, program, now_ms);
}
bool flip_control_poll(flip_control_t *c, flip_event_t *out)
{
    if (!c || !out || c->count == 0) return false;
    *out = c->queue[c->head];
    c->head = (uint8_t)((c->head + 1) % FLIP_CONTROL_QUEUE);
    c->count--;
    return true;
}
