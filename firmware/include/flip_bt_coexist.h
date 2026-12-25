#ifndef FLIP_BT_COEXIST_H
#define FLIP_BT_COEXIST_H
/*
 * flip_bt_coexist.h — BT music (A2DP/SBC) + BLE editor (GATT)
 * coexistence scheduler and ducking mixer.
 *
 * Question this answers: can the Pocket AMP play a Bluetooth
 * backing track while the phone app edits presets over BLE,
 * without either starving the guitar path? This module is the
 * scheduling/mixing half of that answer, built only from pieces
 * already proven in this repo:
 *
 *   - A2DP media packets are validated/unpacked by flip_a2dp
 *     (RTP header, fragmentation, SBC frame boundary + CRC).
 *   - Validated SBC frames are decoded by flip_sbc_decode
 *     (experimental pipeline, FLIPSIDE conventions, NOT
 *     spec-exact — see flip_sbc_decode.h; real SBC streams will
 *     not reconstruct correctly through it yet).
 *   - Editor traffic is real ATT PDUs handed to the real
 *     flip_ble_gatt server (BLE-MIDI SysEx editor protocol).
 *
 * Scheduling contract (the coexistence proof):
 *   - The audio block path (flip_bt_coexist_mix, 32 frames at
 *     the native 44118 Hz = 0.725 ms) only pops a PCM ring,
 *     resamples linearly, applies a smoothed ducking gain and
 *     saturates. It never decodes SBC and never touches GATT,
 *     so its cost is bounded and independent of radio bursts.
 *   - flip_bt_coexist_tick() runs in the main loop with an
 *     explicit work-unit budget. Priority order inside a tick:
 *     (1) decode queued SBC frames while the ring has room,
 *     (2) process queued GATT PDUs with the leftover budget,
 *     and only when no decode is pending or the ring is at/above
 *     the high watermark — the editor can be delayed by music,
 *     music is never delayed by the editor. One SBC frame is
 *     always decoded if pending and the ring has room (progress
 *     guarantee), even if that alone exceeds the budget; the
 *     overrun is counted, never hidden.
 *   - Packet/PDU feed functions only validate + copy into
 *     bounded queues (drop + count on overflow), so a radio ISR
 *     or L2CAP callback calling them has bounded work too.
 *
 * Work units are a modelled cost, not measured pi32v2 cycles:
 * 1 unit ~ 1 fixed-point MAC-class operation. Decode cost is
 * samples*channels*40 (synthesis ~36 MAC/sample/channel, see
 * flip_sbc_synth.h, plus allocation/dequantisation amortised);
 * a GATT PDU costs 200 + 8*len; mixing costs 12/frame. The
 * default tick budget assumes the documented-but-UNVERIFIED
 * 360 MHz clock and caps coexistence at ~25% of one 0.725 ms
 * audio-block period, leaving the rest to guitar DSP/UI. See
 * docs/bt-music-coexistence.md for the arithmetic, the host
 * measurements, and the sensitivity table. Chip cycles remain
 * UNVERIFIED until measured on hardware/emulator cycle counts.
 *
 * Mixer: music gain (default -3 dB) ducks under the guitar.
 * A peak envelope follower on the guitar block (fast attack,
 * ~370 ms release) drives the target music gain down toward
 * duck_gain (default -12 dB relative) as the guitar rises above
 * the threshold; the applied gain is smoothed per block and
 * ramped per sample so ducking does not zipper. Music is
 * resampled from the SBC rate (44.1/48 kHz typical) to the
 * native 44118 Hz by linear interpolation — adequate for a
 * backing track, not claimed as hi-fi SRC. The ring must prime
 * to FLIP_BT_COEXIST_PRIME_FRAMES before music starts, and
 * re-prime after an underrun, so a jitter gap mutes cleanly
 * (counted) instead of chattering frame by frame.
 *
 * HONEST SCOPE / UNVERIFIED: there is still no classic-BT
 * (BR/EDR) transport, no AVDTP/SDP/L2CAP/AVRCP, and the
 * AC791N radio HAL refuses transmission (RF UNVERIFIED, see
 * flip_ble_app.h), so nothing here plays music from a real
 * phone today, and whether the stock firmware even receives
 * backing audio over classic A2DP vs BLE is UNVERIFIED (see
 * flip_bt_audio.h). The decoder is not spec-exact. What is
 * proven, by tests/flip_bt_coexist_test.c loopback, is the
 * concurrent scheduling, buffering, resampling and ducking of
 * the three workloads at realistic cadences with bounded
 * modelled cost and no underrun. This state is deliberately
 * NOT instantiated in flip_app yet: it is ~15 KiB caller-owned
 * and POOL headroom is ~19 KiB (docs/memory-map.md), so
 * spending it before a transport exists would be dead RAM.
 * Integration seam when a transport lands: feed A2DP packets
 * from the media L2CAP callback, queue ATT PDUs from the BLE
 * endpoint instead of dispatching inline, call tick() once per
 * main-loop pass with FLIP_BT_COEXIST_TICK_BUDGET, and call
 * mix() in flip_app_process_block right after the USB playback
 * mix (before master mute / pot trim, like the other backing
 * sources). No heap; all state lives in the caller's struct.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_a2dp.h"
#include "flip_sbc_decode.h"
#include "flip_ble_gatt.h"
#ifdef __cplusplus
extern "C" {
#endif

/* PCM ring: stereo int16 frames. 2048 frames = 8 KiB,
 * ~46 ms at 44.1 kHz of jitter absorption. Halving it saves
 * 4 KiB of POOL and halves the jitter window; the frame queue
 * below adds ~17 ms of encoded lookahead either way. */
#define FLIP_BT_COEXIST_RING_FRAMES 2048u
/* Music starts (and restarts after underrun) only once this
 * much PCM is buffered: 512 frames ~ 11.6 ms. */
#define FLIP_BT_COEXIST_PRIME_FRAMES 512u
/* Encoded-frame queue between packet feed and decode tick.
 * Slot size covers spec-conforming A2DP SBC frames (joint/
 * stereo bitpool <= 53 -> <= 118 B; dual bitpool <= 31 ->
 * <= 136 B); a larger validated frame is dropped + counted,
 * never truncated. 6 slots ~ 17 ms at 128 samples/frame. */
#define FLIP_BT_COEXIST_FRAME_QUEUE 6u
#define FLIP_BT_COEXIST_FRAME_MAX 192u
/* ATT PDU queue between radio feed and editor tick. A full
 * queue drops the newest PDU + counts it: ATT procedures time
 * out and the central retries, which is the honest backpressure
 * for a sliced editor path. */
#define FLIP_BT_COEXIST_GATT_QUEUE 4u

/* Native output rate (flip_hal.h FLIP_SAMPLE_RATE). Duplicated
 * as a literal so this module does not pull the HAL contract
 * into the standalone test; keep in sync with flip_hal.h. */
#define FLIP_BT_COEXIST_NATIVE_RATE 44118u

/* Default per-tick work budget when tick() is called once per
 * 32-frame audio block: 360 MHz (UNVERIFIED) * 0.725 ms is
 * ~261k cycles; ~25% of that, rounded down. One stereo
 * 128-sample SBC frame decode models at 10240 units and is
 * needed every 4 blocks (~4% average); a max-size GATT PDU
 * models at 2176 units. See docs/bt-music-coexistence.md. */
#define FLIP_BT_COEXIST_TICK_BUDGET 60000u

typedef struct {
    uint32_t a2dp_packets;       /* packets handed to feed */
    uint32_t frames_queued;      /* validated SBC frames queued */
    uint32_t frames_dropped;     /* queue full: oldest dropped */
    uint32_t frames_too_large;   /* validated but > slot size */
    uint32_t frames_decoded;     /* SBC frames decoded to ring */
    uint32_t decode_rejected;    /* decoder refused a frame */
    uint32_t decode_deferred;    /* ticks decode waited on ring */
    uint32_t stream_resets;      /* rate/channel change flushes */
    uint32_t gatt_queued;
    uint32_t gatt_processed;     /* PDUs handed to GATT server */
    uint32_t gatt_dropped;       /* queue full / oversize */
    uint32_t gatt_deferred;      /* ticks GATT waited on music */
    uint32_t ticks;
    uint32_t budget_overruns;    /* progress decode > budget */
    uint32_t max_tick_units;     /* worst modelled tick cost */
    uint64_t decode_units;       /* modelled totals by class */
    uint64_t gatt_units;
    uint64_t mix_units;
    uint32_t mix_blocks;
    uint32_t underrun_frames;    /* output frames with no music */
    uint32_t underrun_events;    /* primed -> starved edges */
    uint32_t primes;             /* prime/re-prime completions */
    uint32_t ring_high_water;    /* max ring frames buffered */
    uint32_t clipped_samples;    /* mixer saturation hits */
} flip_bt_coexist_stats_t;

typedef struct {
    /* Transport/codec state (caller-owned, no heap). */
    flip_a2dp_sbc_rx_t a2dp_rx;
    flip_sbc_decoder_t decoder;
    flip_ble_gatt_t *gatt;       /* app-owned editor server */
    /* Encoded frame queue (ring of slots). */
    uint8_t frame_bytes[FLIP_BT_COEXIST_FRAME_QUEUE]
                       [FLIP_BT_COEXIST_FRAME_MAX];
    uint16_t frame_len[FLIP_BT_COEXIST_FRAME_QUEUE];
    uint8_t frame_head, frame_tail, frame_count;
    /* ATT PDU queue (ring of slots). */
    uint8_t gatt_bytes[FLIP_BT_COEXIST_GATT_QUEUE]
                      [FLIP_BLE_GATT_MTU_MAX];
    uint16_t gatt_len[FLIP_BT_COEXIST_GATT_QUEUE];
    uint8_t gatt_head, gatt_tail, gatt_count;
    /* PCM ring, stereo frames, plus decode scratch. */
    int16_t ring[FLIP_BT_COEXIST_RING_FRAMES][2];
    uint16_t ring_head, ring_tail, ring_count;
    int16_t scratch[128 * 2];    /* one max SBC frame, interleaved */
    /* Stream format (0 rate = nothing decoded yet). */
    uint32_t src_rate;
    uint8_t src_channels;
    bool primed;
    /* Linear resampler: Q16 phase between prev_frame and the
     * ring tail frame. */
    uint32_t phase_q16;
    int16_t prev_frame[2];
    /* Mixer configuration + ducking state. Gains are Q15
     * (32768 = unity); duck_gain is relative to music_gain. */
    uint16_t music_gain_q15;
    uint16_t duck_gain_q15;
    uint16_t duck_threshold;     /* guitar peak, int16 scale */
    uint16_t guitar_env;         /* peak envelope follower */
    uint16_t applied_gain_q15;   /* smoothed music gain */
    flip_bt_coexist_stats_t stats;
} flip_bt_coexist_t;

/* Initialise. gatt is the app-owned BLE editor server tick()
 * dispatches queued PDUs into; it may be NULL (PDUs are then
 * counted processed and dropped) for music-only use. Defaults:
 * music -3 dB, duck to -12 dB relative above a guitar peak of
 * 2000 (~-24 dBFS). */
void flip_bt_coexist_init(flip_bt_coexist_t *st,
                          flip_ble_gatt_t *gatt);

/* Mixer configuration; values clamp to Q15 unity. Setting the
 * music gain also snaps the applied gain when no music is
 * primed, so a level change before playback is not ramped. */
void flip_bt_coexist_set_music_gain(flip_bt_coexist_t *st,
                                    uint16_t gain_q15);
void flip_bt_coexist_set_duck(flip_bt_coexist_t *st,
                              uint16_t threshold,
                              uint16_t duck_gain_q15);

/* Feed one A2DP media packet (RTP + SBC payload header).
 * Validated frames are copied into the frame queue; decoding
 * is deferred to tick(). Returns the flip_a2dp status. Safe to
 * call from a packet callback: work is bounded by the packet
 * size and the queue copy. */
flip_a2dp_status_t flip_bt_coexist_feed_a2dp(flip_bt_coexist_t *st,
                                             const uint8_t *buf,
                                             uint16_t len);

/* Queue one inbound ATT PDU for the editor. Returns false
 * (counted) when the queue is full or the PDU exceeds the GATT
 * MTU ceiling; the caller/radio layer sees the backpressure. */
bool flip_bt_coexist_queue_gatt(flip_bt_coexist_t *st,
                                const uint8_t *pdu, uint16_t len);

/* Main-loop coexistence tick: decode first, editor second,
 * within budget_units of modelled work (see header). Returns
 * the modelled units actually spent. Call once per audio-block
 * period with FLIP_BT_COEXIST_TICK_BUDGET, or scale the budget
 * with the call period. */
uint32_t flip_bt_coexist_tick(flip_bt_coexist_t *st,
                              uint32_t budget_units);

/* Audio-block path: add ducked, resampled music into the
 * guitar block already in out_l/out_r (in place, saturating).
 * nframes is the native block size (32). NULL outputs are a
 * no-op. Before priming / after underrun this adds silence and
 * counts the starved frames; the guitar is never touched
 * except by the saturating music addition. */
void flip_bt_coexist_mix(flip_bt_coexist_t *st, int16_t *out_l,
                         int16_t *out_r, uint32_t nframes);

/* Modelled cost helpers (also used by the tests/doc). */
uint32_t flip_bt_coexist_decode_cost(uint16_t samples,
                                     uint8_t channels);
uint32_t flip_bt_coexist_gatt_cost(uint16_t pdu_len);

uint16_t flip_bt_coexist_ring_frames(const flip_bt_coexist_t *st);
bool flip_bt_coexist_primed(const flip_bt_coexist_t *st);
const flip_bt_coexist_stats_t *flip_bt_coexist_stats(
    const flip_bt_coexist_t *st);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BT_COEXIST_H */
