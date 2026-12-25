/*
 * flip_bt_coexist.c — BT music + BLE editor coexistence
 * scheduler and ducking mixer. See flip_bt_coexist.h for the
 * scheduling contract, the cost model, and the honest scope
 * (no classic-BT transport, decoder not spec-exact, radio HAL
 * UNVERIFIED; proven subset is concurrent scheduling/buffering/
 * resampling/ducking in loopback).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_bt_coexist.h"
#include <stddef.h>
#include <string.h>

/* Ring at/above this level lets the editor run even while a
 * decode is pending (the pending decode is waiting on ring
 * space anyway, so the editor is not delaying music). */
#define RING_HIGH_WATERMARK (FLIP_BT_COEXIST_RING_FRAMES * 3u / 4u)

uint32_t flip_bt_coexist_decode_cost(uint16_t samples,
                                     uint8_t channels)
{
    /* ~36 MAC/sample/channel synthesis + allocation/dequant. */
    return (uint32_t)samples * (uint32_t)channels * 40u;
}

uint32_t flip_bt_coexist_gatt_cost(uint16_t pdu_len)
{
    /* ATT parse + BLE-MIDI decode + editor handler, modelled
     * linear in PDU size with a fixed dispatch cost. A handler
     * that does flash writes (preset save) costs far more; such
     * commands must stay out of the music-critical path or be
     * budgeted separately at integration time. */
    return 200u + 8u * (uint32_t)pdu_len;
}

void flip_bt_coexist_init(flip_bt_coexist_t *st,
                          flip_ble_gatt_t *gatt)
{
    if (!st)
        return;
    memset(st, 0, sizeof(*st));
    flip_a2dp_sbc_rx_init(&st->a2dp_rx);
    flip_sbc_decoder_reset(&st->decoder);
    st->gatt = gatt;
    st->music_gain_q15 = 23170;  /* -3 dB */
    st->duck_gain_q15 = 8192;    /* -12 dB relative */
    st->duck_threshold = 2000;
    st->applied_gain_q15 = st->music_gain_q15;
}

void flip_bt_coexist_set_music_gain(flip_bt_coexist_t *st,
                                    uint16_t gain_q15)
{
    if (!st)
        return;
    if (gain_q15 > 32768u)
        gain_q15 = 32768;
    st->music_gain_q15 = gain_q15;
    if (!st->primed)
        st->applied_gain_q15 = gain_q15;
}

void flip_bt_coexist_set_duck(flip_bt_coexist_t *st,
                              uint16_t threshold,
                              uint16_t duck_gain_q15)
{
    if (!st)
        return;
    if (duck_gain_q15 > 32768u)
        duck_gain_q15 = 32768;
    st->duck_threshold = threshold;
    st->duck_gain_q15 = duck_gain_q15;
}

/* A2DP frame callback: copy the validated frame into the
 * encoded queue. Decode is tick()'s job, never the feed path's,
 * so packet arrival bursts cannot blow the audio deadline. */
static void queue_frame_cb(void *ctx, const flip_a2dp_frame_t *frame)
{
    flip_bt_coexist_t *st = (flip_bt_coexist_t *)ctx;
    if (frame->frame_len > FLIP_BT_COEXIST_FRAME_MAX) {
        st->stats.frames_too_large++;
        return;
    }
    if (st->frame_count == FLIP_BT_COEXIST_FRAME_QUEUE) {
        /* Drop the oldest encoded frame: for a backing track,
         * bounded latency beats completeness, and the decoder
         * resynchronises on the next frame boundary. */
        st->frame_tail = (uint8_t)((st->frame_tail + 1u)
                                   % FLIP_BT_COEXIST_FRAME_QUEUE);
        st->frame_count--;
        st->stats.frames_dropped++;
    }
    memcpy(st->frame_bytes[st->frame_head], frame->frame,
           frame->frame_len);
    st->frame_len[st->frame_head] = frame->frame_len;
    st->frame_head = (uint8_t)((st->frame_head + 1u)
                               % FLIP_BT_COEXIST_FRAME_QUEUE);
    st->frame_count++;
    st->stats.frames_queued++;
}

flip_a2dp_status_t flip_bt_coexist_feed_a2dp(flip_bt_coexist_t *st,
                                             const uint8_t *buf,
                                             uint16_t len)
{
    if (!st || !buf)
        return FLIP_A2DP_SHORT;
    st->stats.a2dp_packets++;
    return flip_a2dp_sbc_rx_packet(&st->a2dp_rx, buf, len,
                                   queue_frame_cb, st);
}

bool flip_bt_coexist_queue_gatt(flip_bt_coexist_t *st,
                                const uint8_t *pdu, uint16_t len)
{
    if (!st || !pdu || len == 0
        || len > FLIP_BLE_GATT_MTU_MAX
        || st->gatt_count == FLIP_BT_COEXIST_GATT_QUEUE) {
        if (st)
            st->stats.gatt_dropped++;
        return false;
    }
    memcpy(st->gatt_bytes[st->gatt_head], pdu, len);
    st->gatt_len[st->gatt_head] = len;
    st->gatt_head = (uint8_t)((st->gatt_head + 1u)
                              % FLIP_BT_COEXIST_GATT_QUEUE);
    st->gatt_count++;
    st->stats.gatt_queued++;
    return true;
}

/* Decode the oldest queued frame into the ring. Returns the
 * modelled units spent, or 0 when no frame is queued or the
 * ring cannot hold the frame yet (deferred, counted by caller
 * policy). The frame's own header is re-parsed for its cost /
 * format; it was already CRC-validated at feed time. */
static uint32_t decode_one(flip_bt_coexist_t *st, bool *deferred)
{
    *deferred = false;
    if (st->frame_count == 0)
        return 0;
    const uint8_t *frame = st->frame_bytes[st->frame_tail];
    uint16_t len = st->frame_len[st->frame_tail];
    flip_sbc_info_t info;
    if (flip_sbc_parse(frame, len, &info) != FLIP_SBC_OK) {
        /* Cannot happen for feed-validated frames; drop rather
         * than wedge the queue if it ever does. */
        st->frame_tail = (uint8_t)((st->frame_tail + 1u)
                                   % FLIP_BT_COEXIST_FRAME_QUEUE);
        st->frame_count--;
        st->stats.decode_rejected++;
        return flip_bt_coexist_gatt_cost(len);
    }
    if ((uint32_t)st->ring_count + info.samples
        > FLIP_BT_COEXIST_RING_FRAMES) {
        *deferred = true;
        return 0;
    }
    uint16_t frames_out = 0;
    flip_sbc_status_t status = flip_sbc_decode_frame(
        &st->decoder, frame, len, st->scratch, 128, &frames_out,
        &info);
    st->frame_tail = (uint8_t)((st->frame_tail + 1u)
                               % FLIP_BT_COEXIST_FRAME_QUEUE);
    st->frame_count--;
    uint32_t cost = flip_bt_coexist_decode_cost(info.samples,
                                                info.channels);
    if (status != FLIP_SBC_OK) {
        st->stats.decode_rejected++;
        return cost;
    }
    if (st->src_rate != 0
        && (info.sample_rate != st->src_rate
            || info.channels != st->src_channels)) {
        /* Format change mid-stream: flush stale PCM so the
         * resampler never interpolates across formats. */
        st->ring_head = st->ring_tail = st->ring_count = 0;
        st->phase_q16 = 0;
        st->prev_frame[0] = st->prev_frame[1] = 0;
        st->primed = false;
        st->stats.stream_resets++;
    }
    st->src_rate = info.sample_rate;
    st->src_channels = info.channels;
    for (uint16_t i = 0; i < frames_out; i++) {
        int16_t l = st->scratch[i * info.channels];
        int16_t r = info.channels == 2
                        ? st->scratch[i * info.channels + 1]
                        : l;
        st->ring[st->ring_head][0] = l;
        st->ring[st->ring_head][1] = r;
        st->ring_head = (uint16_t)((st->ring_head + 1u)
                                   % FLIP_BT_COEXIST_RING_FRAMES);
        st->ring_count++;
    }
    if (st->ring_count > st->stats.ring_high_water)
        st->stats.ring_high_water = st->ring_count;
    if (!st->primed
        && st->ring_count >= FLIP_BT_COEXIST_PRIME_FRAMES) {
        st->primed = true;
        st->stats.primes++;
    }
    st->stats.frames_decoded++;
    return cost;
}

uint32_t flip_bt_coexist_tick(flip_bt_coexist_t *st,
                              uint32_t budget_units)
{
    if (!st)
        return 0;
    st->stats.ticks++;
    uint32_t spent = 0;

    /* Priority 1: music decode. The first pending frame always
     * runs (progress); further frames only within budget. */
    bool deferred = false;
    while (st->frame_count > 0) {
        bool first = spent == 0;
        uint32_t cost = decode_one(st, &deferred);
        if (deferred) {
            st->stats.decode_deferred++;
            break;
        }
        if (cost == 0)
            break;
        spent += cost;
        st->stats.decode_units += cost;
        if (first && spent > budget_units)
            st->stats.budget_overruns++;
        if (spent >= budget_units)
            break;
    }

    /* Priority 2: editor, with leftover budget only, and never
     * ahead of a pending decode unless the ring is deep enough
     * that the decode is waiting on space, not on us. */
    bool music_waiting = st->frame_count > 0 && !deferred;
    if (st->gatt_count > 0
        && music_waiting
        && st->ring_count < RING_HIGH_WATERMARK) {
        st->stats.gatt_deferred++;
    } else {
        while (st->gatt_count > 0) {
            uint16_t len = st->gatt_len[st->gatt_tail];
            uint32_t cost = flip_bt_coexist_gatt_cost(len);
            if (spent + cost > budget_units)
                break;
            if (st->gatt)
                (void)flip_ble_gatt_rx_pdu(
                    st->gatt, st->gatt_bytes[st->gatt_tail], len);
            st->gatt_tail = (uint8_t)((st->gatt_tail + 1u)
                                      % FLIP_BT_COEXIST_GATT_QUEUE);
            st->gatt_count--;
            st->stats.gatt_processed++;
            spent += cost;
            st->stats.gatt_units += cost;
        }
        if (st->gatt_count > 0)
            st->stats.gatt_deferred++;
    }

    if (spent > st->stats.max_tick_units)
        st->stats.max_tick_units = spent;
    return spent;
}

static int16_t saturate(flip_bt_coexist_t *st, int32_t v)
{
    if (v > 32767) {
        st->stats.clipped_samples++;
        return 32767;
    }
    if (v < -32768) {
        st->stats.clipped_samples++;
        return -32768;
    }
    return (int16_t)v;
}

void flip_bt_coexist_mix(flip_bt_coexist_t *st, int16_t *out_l,
                         int16_t *out_r, uint32_t nframes)
{
    if (!st || !out_l || !out_r || nframes == 0)
        return;
    st->stats.mix_blocks++;
    st->stats.mix_units += (uint64_t)nframes * 12u;

    /* Ducking envelope from the guitar already in the block. */
    uint32_t peak = 0;
    for (uint32_t i = 0; i < nframes; i++) {
        int32_t l = out_l[i], r = out_r[i];
        uint32_t al = (uint32_t)(l < 0 ? -l : l);
        uint32_t ar = (uint32_t)(r < 0 ? -r : r);
        if (al > peak)
            peak = al;
        if (ar > peak)
            peak = ar;
    }
    if (peak > st->guitar_env)
        st->guitar_env = (uint16_t)(st->guitar_env
                                    + ((peak - st->guitar_env) >> 2));
    else
        st->guitar_env = (uint16_t)(st->guitar_env
                                    - (st->guitar_env >> 9));

    /* Target gain: full music gain at/below threshold, easing
     * toward music*duck as the envelope rises above it. */
    uint32_t target = st->music_gain_q15;
    if (st->guitar_env > st->duck_threshold
        && st->duck_threshold > 0) {
        uint32_t floor_gain = (uint32_t)st->music_gain_q15
                              * st->duck_gain_q15 / 32768u;
        uint32_t over = (uint32_t)st->duck_threshold * 32768u
                        / st->guitar_env;  /* Q15, < 32768 */
        target = floor_gain
                 + (uint32_t)(st->music_gain_q15 - floor_gain)
                       * over / 32768u;
    }
    uint32_t gain_from = st->applied_gain_q15;
    if (target < gain_from)
        st->applied_gain_q15 = (uint16_t)(
            gain_from - ((gain_from - target) >> 2));  /* attack */
    else
        st->applied_gain_q15 = (uint16_t)(
            gain_from + ((target - gain_from) >> 6));  /* release */
    uint32_t gain_to = st->applied_gain_q15;

    if (!st->primed || st->src_rate == 0) {
        st->stats.underrun_frames += nframes;
        return;
    }

    int32_t gain_step = ((int32_t)gain_to - (int32_t)gain_from)
                        / (int32_t)nframes;
    uint32_t step_q16 = (uint32_t)(((uint64_t)st->src_rate << 16)
                                   / FLIP_BT_COEXIST_NATIVE_RATE);
    for (uint32_t i = 0; i < nframes; i++) {
        if (st->ring_count == 0) {
            /* Starved mid-block: mute the rest, require a
             * re-prime so jitter does not chatter. */
            st->stats.underrun_frames += nframes - i;
            st->stats.underrun_events++;
            st->primed = false;
            st->phase_q16 = 0;
            st->prev_frame[0] = st->prev_frame[1] = 0;
            return;
        }
        const int16_t *cur = st->ring[st->ring_tail];
        uint32_t frac = st->phase_q16 & 0xFFFFu;
        int32_t ml = st->prev_frame[0]
                     + (int32_t)(((int32_t)cur[0]
                                  - st->prev_frame[0])
                                 * (int32_t)frac >> 16);
        int32_t mr = st->prev_frame[1]
                     + (int32_t)(((int32_t)cur[1]
                                  - st->prev_frame[1])
                                 * (int32_t)frac >> 16);
        uint32_t gain = (uint32_t)((int32_t)gain_from
                                   + gain_step * (int32_t)(i + 1u));
        out_l[i] = saturate(st, (int32_t)out_l[i]
                                    + (ml * (int32_t)gain >> 15));
        out_r[i] = saturate(st, (int32_t)out_r[i]
                                    + (mr * (int32_t)gain >> 15));
        st->phase_q16 += step_q16;
        while (st->phase_q16 >= 65536u && st->ring_count > 0) {
            st->prev_frame[0] = st->ring[st->ring_tail][0];
            st->prev_frame[1] = st->ring[st->ring_tail][1];
            st->ring_tail = (uint16_t)((st->ring_tail + 1u)
                                       % FLIP_BT_COEXIST_RING_FRAMES);
            st->ring_count--;
            st->phase_q16 -= 65536u;
        }
    }
}

uint16_t flip_bt_coexist_ring_frames(const flip_bt_coexist_t *st)
{
    return st ? st->ring_count : 0;
}

bool flip_bt_coexist_primed(const flip_bt_coexist_t *st)
{
    return st && st->primed;
}

const flip_bt_coexist_stats_t *flip_bt_coexist_stats(
    const flip_bt_coexist_t *st)
{
    return st ? &st->stats : NULL;
}
