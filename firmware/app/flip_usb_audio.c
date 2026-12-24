/*
 * flip_usb_audio.c — UAC1 sample rings (portable half).
 *
 * Capture ring: audio path produces, USB poll consumes.
 * Playback ring: USB poll produces, audio path consumes.
 * Both are single-producer/single-consumer with monotonic
 * indices, so the chip audio ISR and the main-loop USB poll
 * never lock: the producer only writes head, the consumer only
 * writes tail, and a full ring drops incoming frames (counted)
 * rather than overwriting audio the consumer is about to read.
 *
 * Rate honesty: the descriptor rate is 44100 Hz, the chip audio
 * clock is FLIP_SAMPLE_RATE (44118 Hz). Capture packets follow
 * the exact 44.1 frames/ms pattern; the 18 frames/s surplus
 * slowly fills the capture ring until a block is dropped
 * (capture_overrun_frames), and playback runs the mirror image
 * (occasional silence frame, playback_underrun_frames). The
 * drift is accounted, not resampled away or hidden.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_usb.h"
#include <string.h>

/* 512 stereo frames (~11.6 ms) per direction: enough to ride
 * out a UI render between USB polls (the chip LCD blit polls
 * USB per row while streaming; see hal/hal_jieli.c), small
 * enough to keep monitoring latency in single-digit ms. */
#define RING_FRAMES 512u
#define RING_MASK (RING_FRAMES - 1u)

typedef struct {
    int16_t frame[RING_FRAMES][2];
    volatile uint32_t head; /* producer index (monotonic) */
    volatile uint32_t tail; /* consumer index (monotonic) */
} ring_t;

static ring_t capture_ring;
static ring_t playback_ring;
static bool capture_on, playback_on;
static uint32_t capture_frac; /* 44.1 pattern accumulator (x10) */
static flip_usb_audio_stats_t stats;

static uint32_t ring_used(const ring_t *r)
{
    return r->head - r->tail;
}

/* Producer side. Returns frames accepted. */
static uint32_t ring_push(ring_t *r, const int16_t *l,
                          const int16_t *rr, uint32_t n)
{
    uint32_t space = RING_FRAMES - ring_used(r);
    uint32_t take = n < space ? n : space;
    for (uint32_t i = 0; i < take; i++) {
        uint32_t at = (r->head + i) & RING_MASK;
        r->frame[at][0] = l[i];
        r->frame[at][1] = rr[i];
    }
    r->head += take; /* publish after the samples land */
    return take;
}

void flip_usb_audio_reset(void)
{
    capture_ring.head = capture_ring.tail = 0;
    playback_ring.head = playback_ring.tail = 0;
    capture_on = playback_on = false;
    capture_frac = 0;
    memset(&stats, 0, sizeof(stats));
}

void flip_usb_audio_set_streaming(bool capture, bool playback)
{
    if (capture != capture_on) {
        capture_on = capture;
        /* Restart clean: no stale audio, pattern from zero.
         * The consumer (USB poll) owns capture tail; the
         * producer (audio ISR) may be mid-push, so only the
         * tail/pattern are reset here and any frames the ISR
         * lands afterwards are fresh by construction. */
        capture_ring.tail = capture_ring.head;
        capture_frac = 0;
    }
    if (playback != playback_on) {
        playback_on = playback;
        /* Producer (USB poll) owns playback head; dropping the
         * queued frames is a tail move, which the consumer
         * (audio ISR) only ever advances itself — setting tail
         * to the current head can at worst make one ISR block
         * see an empty ring (silence), never corrupt samples. */
        playback_ring.tail = playback_ring.head;
    }
}

bool flip_usb_audio_capture_streaming(void) { return capture_on; }
bool flip_usb_audio_playback_streaming(void) { return playback_on; }

void flip_usb_audio_capture_push(const int16_t *l, const int16_t *r,
                                 uint32_t nframes)
{
    if (!capture_on || !l || !r || nframes == 0) return;
    uint32_t took = ring_push(&capture_ring, l, r, nframes);
    stats.capture_overrun_frames += nframes - took;
}

void flip_usb_audio_playback_mix(int16_t *l, int16_t *r,
                                 uint32_t nframes)
{
    if (!playback_on || !l || !r || nframes == 0) return;
    uint32_t avail = ring_used(&playback_ring);
    uint32_t take = nframes < avail ? nframes : avail;
    for (uint32_t i = 0; i < take; i++) {
        uint32_t at = (playback_ring.tail + i) & RING_MASK;
        int32_t ml = (int32_t)l[i] + playback_ring.frame[at][0];
        int32_t mr = (int32_t)r[i] + playback_ring.frame[at][1];
        l[i] = (int16_t)(ml > 32767 ? 32767 :
                         ml < -32768 ? -32768 : ml);
        r[i] = (int16_t)(mr > 32767 ? 32767 :
                         mr < -32768 ? -32768 : mr);
    }
    playback_ring.tail += take;
    stats.playback_underrun_frames += nframes - take;
}

uint16_t flip_usb_audio_capture_packet(uint8_t *buf, uint16_t cap)
{
    if (!capture_on || !buf ||
        cap < FLIP_USB_AUDIO_MAX_PACKET)
        return 0;
    /* 44.1 frames per 1 ms frame: nine 44s, one 45, ... */
    capture_frac += FLIP_USB_AUDIO_RATE / 100u; /* 441 per ms, x10 */
    uint32_t frames = capture_frac / 10u;
    capture_frac %= 10u;
    uint32_t avail = ring_used(&capture_ring);
    uint32_t take = frames < avail ? frames : avail;
    for (uint32_t i = 0; i < frames; i++) {
        int16_t sl = 0, sr = 0;
        if (i < take) {
            uint32_t at = (capture_ring.tail + i) & RING_MASK;
            sl = capture_ring.frame[at][0];
            sr = capture_ring.frame[at][1];
        }
        buf[i * 4u] = (uint8_t)sl;
        buf[i * 4u + 1u] = (uint8_t)((uint16_t)sl >> 8);
        buf[i * 4u + 2u] = (uint8_t)sr;
        buf[i * 4u + 3u] = (uint8_t)((uint16_t)sr >> 8);
    }
    capture_ring.tail += take;
    stats.capture_underrun_frames += frames - take;
    stats.capture_packets++;
    return (uint16_t)(frames * FLIP_USB_AUDIO_FRAME_BYTES);
}

void flip_usb_audio_playback_packet(const uint8_t *buf, uint16_t len)
{
    if (!playback_on) return;
    if (!buf || len == 0 ||
        (len % FLIP_USB_AUDIO_FRAME_BYTES) != 0 ||
        len > FLIP_USB_AUDIO_MAX_PACKET) {
        stats.playback_bad_packets++;
        return;
    }
    uint32_t frames = len / FLIP_USB_AUDIO_FRAME_BYTES;
    uint32_t space = RING_FRAMES - ring_used(&playback_ring);
    uint32_t take = frames < space ? frames : space;
    for (uint32_t i = 0; i < take; i++) {
        uint32_t at = (playback_ring.head + i) & RING_MASK;
        playback_ring.frame[at][0] = (int16_t)(
            (uint16_t)buf[i * 4u] |
            ((uint16_t)buf[i * 4u + 1u] << 8));
        playback_ring.frame[at][1] = (int16_t)(
            (uint16_t)buf[i * 4u + 2u] |
            ((uint16_t)buf[i * 4u + 3u] << 8));
    }
    playback_ring.head += take;
    stats.playback_overrun_frames += frames - take;
    stats.playback_packets++;
}

const flip_usb_audio_stats_t *flip_usb_audio_stats(void)
{
    return &stats;
}
