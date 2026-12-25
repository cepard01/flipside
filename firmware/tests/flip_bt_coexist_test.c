/*
 * flip_bt_coexist_test.c — loopback proof for BT music + BLE
 * editor coexistence (flip_bt_coexist): A2DP/SBC packets and
 * ATT editor PDUs arrive at realistic cadences while 32-frame
 * guitar blocks are mixed, and the scheduler must keep music
 * primed, process every editor PDU, stay inside its modelled
 * work budget, and duck the music under loud guitar.
 *
 * Honest scope: SBC frames are the pinned ffmpeg vectors from
 * flip_test.c decoded by the experimental (not spec-exact)
 * pipeline, so this proves scheduling/buffering/ducking, not
 * audio correctness of real SBC streams, and there is no radio
 * here at all (AC791N RF is UNVERIFIED). Host bench numbers are
 * x86 sanity only, never chip cycle claims.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_bt_coexist.h"
#include "flip_app.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

/* ---- app handler stubs (GATT decoder dispatch targets) ---- */
static int stub_cc_count, stub_editor_count;
void flip_app_midi_cc(uint8_t cc, uint8_t value)
{
    (void)cc; (void)value;
    stub_cc_count++;
}
void flip_app_midi_pc(uint8_t program) { (void)program; }
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity)
{
    (void)on; (void)note; (void)velocity;
}
void flip_app_midi_note_from(uint8_t source, bool on,
                             uint8_t note, uint8_t velocity)
{ (void)source; flip_app_midi_note(on, note, velocity); }
void flip_app_midi_pitch_bend(int16_t bend) { (void)bend; }
void flip_app_midi_realtime(uint8_t b, uint32_t ms)
{ (void)b; (void)ms; }
uint32_t flip_hal_ms(void) { return 0; }
int flip_app_editor_handle(const flip_proto_msg_t *msg,
                           uint8_t *resp_cmd, uint8_t *out,
                           uint32_t out_cap)
{
    (void)msg;
    if (out_cap < 2)
        return -1;
    *resp_cmd = FLIP_CMD_RESPONSE;
    out[0] = 'O';
    out[1] = 'K';
    stub_editor_count++;
    return 2;
}

/* ---- ATT TX capture (editor replies as notifications) ---- */
static int cap_notifications;
static void cap_tx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    (void)ctx;
    if (len > 0 && pdu[0] == 0x1B)
        cap_notifications++;
}

/* ffmpeg SBC vectors (see flip_test.c for provenance):
 * stereo 44.1 kHz, 16 blocks, 8 subbands, bitpool 29, 70 B,
 * 128 samples/frame; mono bitpool 19, 46 B. */
static const uint8_t sbc_stereo[] = {
    0x9c,0xb9,0x1d,0x88,0xb5,0x43,0x23,0x22,0xb5,0x43,0x23,
    0x22,0x7f,0xb6,0xfe,0xdc,0x01,0xb7,0xf6,0xe0,0x8d,0xc0,
    0xb7,0x0d,0x8e,0x1a,0x39,0x8c,0xd3,0x13,0x62,0x04,0xc4,
    0x13,0x63,0x1e,0xc4,0x7a,0xb6,0xf5,0x5b,0xbd,0x37,0x78,
    0xdc,0xad,0xb9,0x56,0xda,0x4d,0xb4,0x36,0x83,0x6d,0x05,
    0xb2,0x9b,0x65,0x2d,0x93,0x9b,0x26,0x6c,0xe8,0xd9,0xcb,
    0x6b,0xc6,0xd7,0x9b};
static const uint8_t sbc_mono[] = {
    0x9c,0xb1,0x13,0x3d,0xb6,0x53,0x33,0x23,0x7f,0x76,0xb0,
    0x0e,0xd6,0x09,0xda,0xc4,0xc3,0x1a,0x39,0xb1,0xc0,0x72,
    0x3f,0x61,0xaf,0xc3,0xb5,0xd6,0x76,0xb3,0xce,0xd5,0x7d,
    0xda,0x94,0x3b,0x50,0x67,0x6a,0x04,0xed,0x47,0x5d,0xaa,
    0x83,0xb5};

/* Build an RTP/A2DP packet carrying n copies of one SBC frame. */
static uint16_t make_a2dp_packet(uint8_t *out, uint16_t seq,
                                 uint32_t ts, const uint8_t *frame,
                                 uint16_t frame_len, uint8_t n)
{
    out[0] = 0x80;
    out[1] = 0x60;
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)seq;
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)ts;
    out[8] = 0x11; out[9] = 0x22; out[10] = 0x33; out[11] = 0x44;
    out[12] = n;  /* media payload header: frame count */
    for (uint8_t i = 0; i < n; i++)
        memcpy(out + 13 + (size_t)i * frame_len, frame, frame_len);
    return (uint16_t)(13u + (uint32_t)n * frame_len);
}

/* Editor PING as an ATT Write Command PDU (BLE-MIDI SysEx),
 * same wire construction as flip_ble_gatt_a2dp_test.c. */
static uint16_t make_ping_pdu(uint8_t *pdu)
{
    uint8_t body[6] = {1, FLIP_CMD_PING, 0, 0, 0, 0};
    uint16_t crc = flip_proto_crc16(body, 4);
    body[4] = (uint8_t)crc;
    body[5] = (uint8_t)(crc >> 8);
    uint8_t wire[16];
    int wn = 0;
    wire[wn++] = 0xF0; wire[wn++] = 'F'; wire[wn++] = 'S';
    uint8_t hdr = 0;
    for (int i = 0; i < 6; i++)
        if (body[i] & 0x80)
            hdr = (uint8_t)(hdr | (1u << i));
    wire[wn++] = hdr;
    for (int i = 0; i < 6; i++)
        wire[wn++] = (uint8_t)(body[i] & 0x7F);
    wire[wn++] = 0xF7;
    pdu[0] = 0x52; pdu[1] = 0x08; pdu[2] = 0x00;
    pdu[3] = 0x80; pdu[4] = 0x80;
    memcpy(pdu + 5, wire, (size_t)wn - 1);
    pdu[5 + wn - 1] = 0x80;
    pdu[5 + wn] = 0xF7;
    return (uint16_t)(wn + 6);
}

static void gatt_connect_subscribe(flip_ble_gatt_t *srv)
{
    flip_ble_gatt_init(srv, cap_tx, NULL, NULL, 247);
    flip_ble_gatt_connect(srv);
    static const uint8_t mtu[] = {0x02, 247, 0};
    (void)flip_ble_gatt_rx_pdu(srv, mtu, sizeof(mtu));
    static const uint8_t cccd[] = {0x52, 0x09, 0x00, 0x01, 0x00};
    (void)flip_ble_gatt_rx_pdu(srv, cccd, sizeof(cccd));
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(void)
{
    printf("sizeof coexist=%zu ring=%zu decoder=%zu a2dp_rx=%zu "
           "frame_q=%zu gatt_q=%zu\n",
           sizeof(flip_bt_coexist_t),
           sizeof(((flip_bt_coexist_t *)0)->ring),
           sizeof(flip_sbc_decoder_t),
           sizeof(flip_a2dp_sbc_rx_t),
           sizeof(((flip_bt_coexist_t *)0)->frame_bytes),
           sizeof(((flip_bt_coexist_t *)0)->gatt_bytes));
    CHECK(sizeof(flip_bt_coexist_t) <= 16u * 1024u,
          "coexist state fits 16 KiB caller-owned budget");

    /* ============ concurrent timeline (~3 s) ============ */
    {
        static flip_bt_coexist_t st;
        flip_ble_gatt_t srv;
        gatt_connect_subscribe(&srv);
        flip_bt_coexist_init(&st, &srv);
        cap_notifications = 0;
        stub_editor_count = 0;
        stub_cc_count = 0;

        uint8_t pkt[13 + 5 * sizeof(sbc_stereo)];
        uint8_t ping[24];
        uint16_t ping_len = make_ping_pdu(ping);
        uint16_t seq = 0;
        uint32_t ts = 0;
        int pings_queued = 0;
        int ping_deadline = -1;
        int ping_latency_max = 0;
        double sumsq[3] = {0, 0, 0};
        long counts[3] = {0, 0, 0};

        const int blocks = 4200;  /* 32 frames each, ~3.04 s */
        for (int b = 0; b < blocks; b++) {
            /* A2DP: 5-frame packet every 20 blocks (14.5 ms),
             * plus one early lookahead packet to prime the
             * jitter ring. */
            if (b % 20 == 0 || b == 10) {
                uint16_t n = make_a2dp_packet(
                    pkt, seq++, ts, sbc_stereo,
                    (uint16_t)sizeof(sbc_stereo), 5);
                ts += 5u * 128u;
                CHECK(flip_bt_coexist_feed_a2dp(&st, pkt, n)
                          == FLIP_A2DP_OK,
                      "timeline a2dp packet accepted");
            }
            /* Editor: PING every 150 blocks, CC burst mid-way. */
            if (b % 150 == 75) {
                CHECK(flip_bt_coexist_queue_gatt(&st, ping,
                                                 ping_len),
                      "timeline ping queued");
                pings_queued++;
                ping_deadline = b;
            }
            if (b == 2000) {
                static const uint8_t cc[] = {
                    0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 21, 127};
                for (int i = 0; i < 4; i++)
                    CHECK(flip_bt_coexist_queue_gatt(
                              &st, cc, sizeof(cc)),
                          "timeline cc burst queued");
            }
            uint32_t before = st.stats.gatt_processed;
            (void)flip_bt_coexist_tick(
                &st, FLIP_BT_COEXIST_TICK_BUDGET);
            if (ping_deadline >= 0
                && st.stats.gatt_processed > before) {
                int lat = b - ping_deadline;
                if (lat > ping_latency_max)
                    ping_latency_max = lat;
                ping_deadline = -1;
            }
            /* Guitar: silent / loud / silent thirds. */
            int16_t gl[32], gr[32];
            int16_t guitar = (b >= 1400 && b < 2800)
                                 ? ((b & 1) ? 12000 : -12000)
                                 : 0;
            for (int i = 0; i < 32; i++)
                gl[i] = gr[i] = guitar;
            flip_bt_coexist_mix(&st, gl, gr, 32);
            int phase = (b >= 700 && b < 1400) ? 0
                        : (b >= 2100 && b < 2800) ? 1
                        : (b >= 3500) ? 2 : -1;
            if (phase >= 0) {
                for (int i = 0; i < 32; i++) {
                    double res = (double)gl[i] - guitar;
                    sumsq[phase] += res * res;
                    counts[phase]++;
                }
            }
        }
        const flip_bt_coexist_stats_t *s = &st.stats;
        double rms[3];
        for (int i = 0; i < 3; i++)
            rms[i] = sqrt(sumsq[i] / (double)counts[i]);
        printf("timeline: decoded=%u queued=%u underrun_ev=%u "
               "underrun_fr=%u ring_hw=%u max_tick=%u/%u "
               "gatt=%u/%u ping_lat_max=%d blk notif=%d "
               "rms unduck=%.0f duck=%.0f recover=%.0f\n",
               s->frames_decoded, s->frames_queued,
               s->underrun_events, s->underrun_frames,
               s->ring_high_water, s->max_tick_units,
               FLIP_BT_COEXIST_TICK_BUDGET, s->gatt_processed,
               s->gatt_queued, ping_latency_max,
               cap_notifications, rms[0], rms[1], rms[2]);
        CHECK(s->underrun_events == 0,
              "no music underrun during concurrent timeline");
        CHECK(s->frames_decoded == s->frames_queued
                  && s->frames_dropped == 0,
              "every queued SBC frame decoded, none dropped");
        CHECK(s->gatt_processed == s->gatt_queued,
              "every editor PDU processed");
        CHECK(stub_editor_count == pings_queued
                  && cap_notifications == pings_queued,
              "every editor PING answered by notification");
        CHECK(stub_cc_count == 4, "CC burst reached decoder");
        CHECK(ping_latency_max <= 5,
              "editor latency bounded under music load");
        CHECK(s->max_tick_units <= FLIP_BT_COEXIST_TICK_BUDGET,
              "modelled tick cost inside budget");
        CHECK(s->budget_overruns == 0, "no budget overruns");
        CHECK(rms[0] > 100.0, "music audible before ducking");
        CHECK(rms[1] < 0.5 * rms[0],
              "music ducks under loud guitar");
        CHECK(rms[2] > 0.6 * rms[0],
              "music recovers after guitar stops");
        /* Average modelled load: decode+gatt+mix per block. */
        double avg = (double)(s->decode_units + s->gatt_units
                              + s->mix_units)
                     / (double)blocks;
        printf("timeline avg modelled units/block=%.0f "
               "(budget %u)\n", avg, FLIP_BT_COEXIST_TICK_BUDGET);
        CHECK(avg < FLIP_BT_COEXIST_TICK_BUDGET / 4u,
              "average coexistence load under 25% of budget");
    }

    /* ============ priority: music before editor ============ */
    {
        static flip_bt_coexist_t st;
        flip_ble_gatt_t srv;
        gatt_connect_subscribe(&srv);
        flip_bt_coexist_init(&st, &srv);
        uint8_t pkt[13 + sizeof(sbc_stereo)];
        uint16_t n = make_a2dp_packet(pkt, 0, 0, sbc_stereo,
                                      (uint16_t)sizeof(sbc_stereo),
                                      1);
        static const uint8_t cc[] = {
            0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 21, 127};
        CHECK(flip_bt_coexist_queue_gatt(&st, cc, sizeof(cc)),
              "priority cc queued");
        CHECK(flip_bt_coexist_feed_a2dp(&st, pkt, n)
                  == FLIP_A2DP_OK,
              "priority frame fed");
        uint32_t budget = flip_bt_coexist_decode_cost(128, 2);
        (void)flip_bt_coexist_tick(&st, budget);
        CHECK(st.stats.frames_decoded == 1
                  && st.stats.gatt_processed == 0,
              "decode wins the whole budget, editor waits");
        (void)flip_bt_coexist_tick(&st, budget);
        CHECK(st.stats.gatt_processed == 1,
              "editor runs next tick (no starvation)");
    }

    /* ============ ring full: editor still runs ============ */
    {
        static flip_bt_coexist_t st;
        flip_ble_gatt_t srv;
        gatt_connect_subscribe(&srv);
        flip_bt_coexist_init(&st, &srv);
        uint8_t pkt[13 + 5 * sizeof(sbc_stereo)];
        for (int i = 0; i < 6; i++) {
            uint16_t n = make_a2dp_packet(
                pkt, (uint16_t)i, (uint32_t)i * 640u, sbc_stereo,
                (uint16_t)sizeof(sbc_stereo), 5);
            (void)flip_bt_coexist_feed_a2dp(&st, pkt, n);
            (void)flip_bt_coexist_tick(
                &st, FLIP_BT_COEXIST_TICK_BUDGET);
        }
        CHECK(flip_bt_coexist_ring_frames(&st)
                  > FLIP_BT_COEXIST_RING_FRAMES - 128u,
              "ring filled to near capacity");
        static const uint8_t cc[] = {
            0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 21, 127};
        CHECK(flip_bt_coexist_queue_gatt(&st, cc, sizeof(cc)),
              "ring-full cc queued");
        (void)flip_bt_coexist_tick(&st,
                                   FLIP_BT_COEXIST_TICK_BUDGET);
        CHECK(st.stats.decode_deferred > 0
                  && st.stats.gatt_processed == 1,
              "decode deferred on full ring, editor proceeds");
    }

    /* ============ bounded queues drop + count ============ */
    {
        static flip_bt_coexist_t st;
        flip_bt_coexist_init(&st, NULL);
        static const uint8_t cc[] = {
            0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 21, 127};
        for (int i = 0; i < 4; i++)
            CHECK(flip_bt_coexist_queue_gatt(&st, cc, sizeof(cc)),
                  "gatt queue accepts to capacity");
        CHECK(!flip_bt_coexist_queue_gatt(&st, cc, sizeof(cc))
                  && st.stats.gatt_dropped == 1,
              "gatt queue overflow drops newest + counts");
        uint8_t pkt[13 + 5 * sizeof(sbc_stereo)];
        for (int i = 0; i < 2; i++) {
            uint16_t n = make_a2dp_packet(
                pkt, (uint16_t)i, (uint32_t)i * 640u, sbc_stereo,
                (uint16_t)sizeof(sbc_stereo), 5);
            (void)flip_bt_coexist_feed_a2dp(&st, pkt, n);
        }
        CHECK(st.stats.frames_queued == 10
                  && st.stats.frames_dropped == 4,
              "frame queue overflow drops oldest + counts");
        /* Oversize-but-valid frame: dual channel, bitpool 100
         * -> 412 B frame, CRC-8 (poly 0x1D, init 0x0F, spec
         * facts from flip_bt_audio.h) computed here. */
        static uint8_t big[13 + 412];
        static uint8_t frame412[412];
        uint8_t *f = frame412;
        memset(f, 0, 412);
        f[0] = 0x9C;
        f[1] = 0xB5;  /* 44.1k, 16 blk, dual, loudness, 8 sb */
        f[2] = 100;
        uint8_t covered[10] = {0};
        covered[0] = f[1];
        covered[1] = f[2];  /* + 64 scale bits, all zero */
        uint8_t crc = 0x0F;
        for (int i = 0; i < 80; i++) {
            int bit = (covered[i >> 3] >> (7 - (i & 7))) & 1;
            int fb = ((crc >> 7) & 1) ^ bit;
            crc = (uint8_t)(crc << 1);
            if (fb)
                crc = (uint8_t)(crc ^ 0x1D);
        }
        f[3] = crc;
        uint16_t n = make_a2dp_packet(big, 9, 0, f, 412, 1);
        CHECK(flip_bt_coexist_feed_a2dp(&st, big, n)
                  == FLIP_A2DP_OK,
              "oversize valid frame packet accepted by A2DP");
        CHECK(st.stats.frames_too_large == 1,
              "oversize frame dropped + counted, not truncated");
    }

    /* ============ mono music duplicates to stereo ============ */
    {
        static flip_bt_coexist_t st;
        flip_bt_coexist_init(&st, NULL);
        uint8_t pkt[13 + 5 * sizeof(sbc_mono)];
        uint16_t n = make_a2dp_packet(pkt, 0, 0, sbc_mono,
                                      (uint16_t)sizeof(sbc_mono), 5);
        (void)flip_bt_coexist_feed_a2dp(&st, pkt, n);
        (void)flip_bt_coexist_tick(&st,
                                   FLIP_BT_COEXIST_TICK_BUDGET);
        CHECK(flip_bt_coexist_primed(&st), "mono stream primes");
        bool nonzero = false, equal = true;
        for (int b = 0; b < 10; b++) {
            int16_t gl[32] = {0}, gr[32] = {0};
            flip_bt_coexist_mix(&st, gl, gr, 32);
            for (int i = 0; i < 32; i++) {
                if (gl[i] != 0)
                    nonzero = true;
                if (gl[i] != gr[i])
                    equal = false;
            }
        }
        CHECK(nonzero && equal, "mono music in both channels");
    }

    /* ============ host bench (x86 sanity, not chip) ==== */
    {
        static flip_bt_coexist_t st;
        flip_ble_gatt_t srv;
        gatt_connect_subscribe(&srv);
        flip_bt_coexist_init(&st, &srv);
        uint8_t pkt[13 + sizeof(sbc_stereo)];
        uint16_t n = make_a2dp_packet(pkt, 0, 0, sbc_stereo,
                                      (uint16_t)sizeof(sbc_stereo),
                                      1);
        const int iters = 2000;
        double t0 = now_s();
        for (int i = 0; i < iters; i++) {
            /* Keep the ring drained so decode never defers. */
            st.ring_count = 0;
            st.ring_head = st.ring_tail = 0;
            (void)flip_bt_coexist_feed_a2dp(&st, pkt, n);
            (void)flip_bt_coexist_tick(
                &st, FLIP_BT_COEXIST_TICK_BUDGET);
        }
        double decode_us = (now_s() - t0) / iters * 1e6;
        static const uint8_t cc[] = {
            0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 21, 127};
        t0 = now_s();
        for (int i = 0; i < iters; i++) {
            (void)flip_bt_coexist_queue_gatt(&st, cc, sizeof(cc));
            (void)flip_bt_coexist_tick(
                &st, FLIP_BT_COEXIST_TICK_BUDGET);
        }
        double gatt_us = (now_s() - t0) / iters * 1e6;
        CHECK(st.stats.gatt_processed >= (uint32_t)iters,
              "gatt bench really dispatched every PDU");
        int16_t gl[32], gr[32];
        for (int i = 0; i < 32; i++)
            gl[i] = gr[i] = 8000;
        const int mix_iters = 20000;
        t0 = now_s();
        for (int i = 0; i < mix_iters; i++) {
            st.ring_count = 1024;  /* keep music available */
            st.primed = true;
            flip_bt_coexist_mix(&st, gl, gr, 32);
        }
        double mix_us = (now_s() - t0) / mix_iters * 1e6;
        printf("host bench: decode_frame=%.1f us (2.9 ms audio) "
               "gatt_pdu=%.2f us mix_block=%.2f us "
               "(0.725 ms period)\n",
               decode_us, gatt_us, mix_us);
        CHECK(decode_us < 725.0,
              "host decode of one frame inside one block period");
        CHECK(mix_us < 72.5,
              "host mix under 10% of block period");
    }

    if (failures) {
        printf("flip_bt_coexist_test: %d FAILURES\n", failures);
        return 1;
    }
    printf("flip_bt_coexist_test: all ok\n");
    return 0;
}
