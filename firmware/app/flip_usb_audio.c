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
static uint8_t capture_mode; /* FLIP_USB_CAPTURE_* */
static uint32_t capture_frac; /* 44.1 pattern accumulator (x10) */
static uint8_t capture_fmt, playback_fmt; /* FLIP_USB_AUDIO_FMT_* */
/* 48k resampler state (USB poll side only, never ISR):
 * capture reads the 44118 Hz ring at a fractional position
 * advancing 44118/48000 per output frame; playback converts
 * 48000 Hz packets down by the inverse ratio. Cubic
 * (Catmull-Rom) interpolation, phase in Q16 samples. */
static uint32_t capture_phase; /* Q16 offset into ring from tail */
static int16_t capture_prev[2]; /* frame before ring tail */
static uint32_t playback_phase; /* Q16 offset into packet stream */
static int16_t playback_hist[8][2]; /* leftover input frames */
static uint32_t playback_hist_len;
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
    capture_mode = FLIP_USB_CAPTURE_WET;
    capture_frac = 0;
    capture_fmt = playback_fmt = FLIP_USB_AUDIO_FMT_44K16;
    capture_phase = playback_phase = 0;
    playback_hist_len = 0;
    memset(playback_hist, 0, sizeof(playback_hist));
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

void flip_usb_audio_set_format(bool capture, uint8_t fmt)
{
    if (fmt > FLIP_USB_AUDIO_FMT_48K24) return;
    if (capture) { capture_fmt = fmt; capture_phase = 0; }
    else {
        playback_fmt = fmt; playback_phase = 0;
        playback_hist_len = 0;
        memset(playback_hist, 0, sizeof(playback_hist));
    }
}
uint8_t flip_usb_audio_format(bool capture)
{
    return capture ? capture_fmt : playback_fmt;
}
/* Catmull-Rom cubic through p0..p3 at frac Q16 0..65535. */
static int16_t cubic16(int32_t p0, int32_t p1, int32_t p2,
                       int32_t p3, uint32_t frac_q16)
{
    int64_t t = frac_q16; /* Q16 */
    int64_t t2 = (t * t) >> 16, t3 = (t2 * t) >> 16;
    int64_t v = (2 * (int64_t)p1) * 65536 + /* not <<: neg shift is UB */
        (-(int64_t)p0 + p2) * t +
        (2 * (int64_t)p0 - 5 * (int64_t)p1 + 4 * (int64_t)p2 - p3) * t2 +
        (-(int64_t)p0 + 3 * (int64_t)p1 - 3 * (int64_t)p2 + p3) * t3;
    v >>= 17; /* /2 for the 0.5 factor, Q16 -> int */
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}
bool flip_usb_audio_capture_streaming(void) { return capture_on; }
bool flip_usb_audio_playback_streaming(void) { return playback_on; }

void flip_usb_audio_set_capture_mode(uint8_t mode)
{
    if (mode <= FLIP_USB_CAPTURE_SPLIT) capture_mode = mode;
}
uint8_t flip_usb_audio_capture_mode(void) { return capture_mode; }

void flip_usb_audio_capture_push2(const int16_t *wet_l,
                                  const int16_t *wet_r,
                                  const int16_t *dry_l,
                                  const int16_t *dry_r,
                                  uint32_t nframes)
{
    if (!capture_on || nframes == 0) return;
    if (capture_mode == FLIP_USB_CAPTURE_WET) {
        if (!wet_l || !wet_r) return;
        uint32_t took = ring_push(&capture_ring, wet_l, wet_r,
                                  nframes);
        stats.capture_overrun_frames += nframes - took;
        return;
    }
    /* DRY / SPLIT: build the frame pair per sample; a NULL
     * side is silence, never stale ring data. */
    uint32_t space = RING_FRAMES - ring_used(&capture_ring);
    uint32_t take = nframes < space ? nframes : space;
    for (uint32_t i = 0; i < take; i++) {
        uint32_t at = (capture_ring.head + i) & RING_MASK;
        if (capture_mode == FLIP_USB_CAPTURE_DRY) {
            capture_ring.frame[at][0] = dry_l ? dry_l[i] : 0;
            capture_ring.frame[at][1] = dry_r ? dry_r[i] : 0;
        } else { /* SPLIT: L wet, R dry (mono dry from L) */
            capture_ring.frame[at][0] = wet_l ? wet_l[i] : 0;
            capture_ring.frame[at][1] = dry_l ? dry_l[i] : 0;
        }
    }
    capture_ring.head += take;
    stats.capture_overrun_frames += nframes - take;
}

void flip_usb_audio_capture_push(const int16_t *l, const int16_t *r,
                                 uint32_t nframes)
{
    flip_usb_audio_capture_push2(l, r, NULL, NULL, nframes);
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
    if (capture_fmt == FLIP_USB_AUDIO_FMT_48K24) {
        /* 48 frames/ms, 24-bit container (int16 << 8).
         * Consumes 48 * 44118/48000 = 44.118 ring frames. */
        uint32_t avail = ring_used(&capture_ring);
        for (uint32_t i = 0; i < 48; i++) {
            uint32_t pos = capture_phase >> 16;
            uint32_t frac = capture_phase & 0xFFFFu;
            int16_t outv[2] = { 0, 0 };
            if (pos + 2 < avail) {
                for (int c = 0; c < 2; c++) {
                    int32_t p0 = pos ? capture_ring.frame[
                        (capture_ring.tail + pos - 1) & RING_MASK][c]
                                     : capture_prev[c];
                    int32_t p1 = capture_ring.frame[
                        (capture_ring.tail + pos) & RING_MASK][c];
                    int32_t p2 = capture_ring.frame[
                        (capture_ring.tail + pos + 1) & RING_MASK][c];
                    int32_t p3 = capture_ring.frame[
                        (capture_ring.tail + pos + 2) & RING_MASK][c];
                    outv[c] = cubic16(p0, p1, p2, p3, frac);
                }
            } else {
                stats.capture_underrun_frames++;
            }
            for (int c = 0; c < 2; c++) {
                uint32_t v = (uint32_t)(int32_t)outv[c] << 8;
                buf[i * 6u + c * 3u] = (uint8_t)v;
                buf[i * 6u + c * 3u + 1u] = (uint8_t)(v >> 8);
                buf[i * 6u + c * 3u + 2u] = (uint8_t)(v >> 16);
            }
            capture_phase += (44118u << 16) / 48000u;
        }
        uint32_t consumed = capture_phase >> 16;
        if (consumed > avail) consumed = avail;
        if (consumed > 0) {
            capture_prev[0] = capture_ring.frame[
                (capture_ring.tail + consumed - 1) & RING_MASK][0];
            capture_prev[1] = capture_ring.frame[
                (capture_ring.tail + consumed - 1) & RING_MASK][1];
        }
        capture_ring.tail += consumed;
        capture_phase -= consumed << 16;
        stats.capture_packets++;
        return 288;
    }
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
    if (playback_fmt == FLIP_USB_AUDIO_FMT_48K24) {
        /* 24-bit container packets at 48 kHz -> 44118 Hz ring.
         * Bad lengths dropped whole, never partially played. */
        if (!buf || len == 0 || (len % 6u) != 0 ||
            len > FLIP_USB_AUDIO_MAX_PACKET) {
            stats.playback_bad_packets++;
            return;
        }
        uint32_t frames = len / 6u;
        /* Decode to stack staging: leftover frames from the
         * previous packet first (phase is relative to them),
         * then this packet (max 48 + 8 frames). */
        int16_t in[56][2];
        uint32_t base = playback_hist_len;
        for (uint32_t i = 0; i < base; i++) {
            in[i][0] = playback_hist[i][0];
            in[i][1] = playback_hist[i][1];
        }
        frames += base;
        for (uint32_t i = base; i < frames; i++)
            for (int c = 0; c < 2; c++) {
                const uint8_t *b = buf + (i - base) * 6u + c * 3u;
                int32_t v = (int32_t)(b[0] | (b[1] << 8) |
                                      (b[2] << 16));
                if (v & 0x800000) v -= 0x1000000;
                in[i][c] = (int16_t)(v >> 8);
            }
        uint32_t space = RING_FRAMES - ring_used(&playback_ring);
        uint32_t produced = 0;
        /* Output positions step 48000/44118 input frames. */
        while (1) {
            uint32_t pos = playback_phase >> 16;
            if (pos + 2 >= frames) break;
            if (produced >= space) {
                stats.playback_overrun_frames++;
                break;
            }
            uint32_t frac = playback_phase & 0xFFFFu;
            uint32_t at = (playback_ring.head + produced) & RING_MASK;
            for (int c = 0; c < 2; c++) {
                int32_t p0 = pos ? in[pos - 1][c] : in[0][c];
                playback_ring.frame[at][c] = cubic16(
                    p0, in[pos][c], in[pos + 1][c], in[pos + 2][c],
                    frac);
            }
            produced++;
            playback_phase += (48000u << 16) / 44118u;
        }
        playback_ring.head += produced;
        /* Carry phase/history across packets: positions are
         * packet-relative, so rebase by the frames consumed
         * and keep the last frames for the cubic stencil. */
        uint32_t consumed = playback_phase >> 16;
        if (consumed > frames) consumed = frames;
        playback_phase -= consumed << 16;
        /* Keep unconsumed tail (<=8 by construction: the loop
         * stops with pos+2 >= frames) for the next packet. */
        playback_hist_len = frames - consumed;
        if (playback_hist_len > 8) playback_hist_len = 8;
        for (uint32_t k = 0; k < playback_hist_len; k++) {
            playback_hist[k][0] = in[consumed + k][0];
            playback_hist[k][1] = in[consumed + k][1];
        }
        stats.playback_packets++;
        return;
    }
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
