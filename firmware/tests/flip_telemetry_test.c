/*
 * flip_telemetry_test.c — offline tests for the telemetry/debug
 * protocol (block J): log ring wrap/dropped accounting,
 * counters (incl. merged USB stats), allowlisted RAM reads
 * (boundary/crossing/overlap rejection), curated register
 * reads (side-effect registers refused), fault record, wire
 * formats through flip_tlm_handle, and a full USB-MIDI SysEx
 * round trip through the real flip_usb_midi transport.
 * App MIDI/editor handlers are stubbed here; the editor stub
 * forwards telemetry commands to the real handler, exactly
 * like flip_app_editor_handle does.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_telemetry.h"
#include "flip_usb.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

/* ---- app stubs (link surface of flip_usb_midi.c) ------------- */
void flip_app_midi_cc(uint8_t cc, uint8_t value);
void flip_app_midi_realtime(uint8_t byte, uint32_t now_ms);
uint32_t flip_hal_ms(void);
void flip_app_midi_pc(uint8_t program);
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity);
void flip_app_midi_note_from(uint8_t source, bool on,
                             uint8_t note, uint8_t velocity);
void flip_app_midi_pitch_bend(int16_t bend);
int flip_app_editor_handle(const flip_proto_msg_t *msg,
                           uint8_t *resp_cmd, uint8_t *out,
                           uint32_t out_cap);
void flip_app_midi_cc(uint8_t cc, uint8_t value) { (void)cc; (void)value; }
void flip_app_midi_realtime(uint8_t byte, uint32_t now_ms)
{ (void)byte; (void)now_ms; }
uint32_t flip_hal_ms(void) { return 0; }
void flip_app_midi_pc(uint8_t program) { (void)program; }
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity)
{
    (void)on; (void)note; (void)velocity;
}
void flip_app_midi_note_from(uint8_t source, bool on,
                             uint8_t note, uint8_t velocity)
{
    (void)source; (void)on; (void)note; (void)velocity;
}
void flip_app_midi_pitch_bend(int16_t bend) { (void)bend; }
int flip_app_editor_handle(const flip_proto_msg_t *msg,
                           uint8_t *resp_cmd, uint8_t *out,
                           uint32_t out_cap)
{
    if (msg->cmd >= FLIP_CMD_TLM_INFO &&
        msg->cmd <= FLIP_CMD_TLM_REGION_LIST)
        return flip_tlm_handle(msg, resp_cmd, out, out_cap);
    *resp_cmd = FLIP_CMD_ERROR;
    out[0] = msg->cmd;
    return 1;
}

static uint32_t fake_ms;
static uint32_t fake_clock(void) { return fake_ms; }

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* Call the handler directly; returns payload len. */
static int call(uint8_t cmd, const uint8_t *payload, uint16_t len,
                uint8_t *resp_cmd, uint8_t *out, uint32_t cap)
{
    flip_proto_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.cmd = cmd;
    msg.len = len;
    if (len) memcpy(msg.payload, payload, len);
    return flip_tlm_handle(&msg, resp_cmd, out, cap);
}

static uint8_t ram_fixture[512];
static uint8_t reg_fixture[4] = { 0x78, 0x56, 0x34, 0x12 };

static void test_log_ring(void)
{
    flip_tlm_init();
    flip_tlm_set_clock(fake_clock);
    fake_ms = 1000;
    flip_tlm_log(FLIP_TLM_INFO, FLIP_TLM_EV_BOOT, 1);
    fake_ms = 1010;
    flip_tlm_log(FLIP_TLM_WARN, FLIP_TLM_EV_USER, -7);
    CHECK(flip_tlm_log_count() == 2, "log count");
    CHECK(flip_tlm_log_next_seq() == 3, "log next seq");
    flip_tlm_log_entry_t e[4];
    CHECK(flip_tlm_log_read(0, e, 4) == 2, "log read all");
    CHECK(e[0].seq == 1 && e[0].ms == 1000 &&
          e[0].code == FLIP_TLM_EV_BOOT && e[0].arg == 1,
          "log entry 1 fields");
    CHECK(e[1].arg == -7 && e[1].level == FLIP_TLM_WARN,
          "log entry 2 fields");
    CHECK(flip_tlm_log_read(2, e, 4) == 1 && e[0].seq == 2,
          "log read since");
    CHECK(flip_tlm_log_read(99, e, 4) == 0, "log read future");

    /* Wrap: fill past capacity, oldest overwritten + counted. */
    for (uint32_t i = 0; i < FLIP_TLM_LOG_CAP + 10; i++)
        flip_tlm_log_at(2000 + i, FLIP_TLM_DEBUG, FLIP_TLM_EV_USER,
                        (int32_t)i);
    CHECK(flip_tlm_log_count() == FLIP_TLM_LOG_CAP, "ring full");
    CHECK(flip_tlm_log_dropped() == 12, "dropped counted");
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_LOG_DROPPED) == 12,
          "dropped counter mirror");
    uint16_t n = flip_tlm_log_read(1, e, 4);
    CHECK(n == 4 && e[0].seq == 13, "gap visible after wrap");
    CHECK(flip_tlm_log_read(flip_tlm_log_next_seq() - 1, e, 4) == 1,
          "newest readable");
}

static void test_counters_and_info(void)
{
    flip_tlm_init();
    flip_tlm_set_clock(fake_clock);
    fake_ms = 4242;
    flip_tlm_counter_add(FLIP_TLM_CTR_AUDIO_BLOCKS, 5);
    flip_tlm_counter_add(FLIP_TLM_CTR_AUDIO_FRAMES, 160);
    flip_tlm_counter_add(200, 1); /* out of range: ignored */
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_AUDIO_BLOCKS) == 5,
          "counter add");
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_UPTIME_MS) == 4242,
          "uptime computed");
    CHECK(flip_tlm_counter_get(200) == 0, "counter oob");

    uint8_t out[256], rc = 0;
    int n = call(FLIP_CMD_TLM_INFO, NULL, 0, &rc, out, sizeof(out));
    CHECK(n == 21 && rc == FLIP_CMD_RESPONSE, "info len");
    CHECK(out[0] == FLIP_TLM_VERSION, "info version");
    CHECK(out[13] == FLIP_TLM_CTR_COUNT, "info counter count");
    CHECK(rd32(out + 17) == 4242, "info uptime");

    uint8_t start = 0;
    n = call(FLIP_CMD_TLM_COUNTERS, &start, 1, &rc, out, sizeof(out));
    CHECK(rc == FLIP_CMD_RESPONSE && out[0] == FLIP_TLM_CTR_COUNT &&
          out[2] == FLIP_TLM_CTR_COUNT, "counters all in one page");
    CHECK(out[3 + 5 * FLIP_TLM_CTR_AUDIO_BLOCKS] ==
          FLIP_TLM_CTR_AUDIO_BLOCKS &&
          rd32(out + 4 + 5 * FLIP_TLM_CTR_AUDIO_BLOCKS) == 5,
          "counters wire value");
    /* Merged USB stats start at zero and track the transport. */
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_USB_MIDI_RX) ==
          flip_usb_midi_stats()->rx_packets, "merged usb rx");
    start = FLIP_TLM_CTR_COUNT;
    n = call(FLIP_CMD_TLM_COUNTERS, &start, 1, &rc, out, sizeof(out));
    CHECK(rc == FLIP_CMD_ERROR && out[1] == FLIP_TLM_ERR_BAD_ARG,
          "counters start oob rejected");
}

static void test_mem_regions(void)
{
    flip_tlm_init();
    for (uint32_t i = 0; i < sizeof(ram_fixture); i++)
        ram_fixture[i] = (uint8_t)(i * 7u + 1u);
    CHECK(flip_tlm_register_region(0x01C08000u, sizeof(ram_fixture),
                                   FLIP_TLM_REGION_RAM,
                                   ram_fixture) == 0,
          "register region");
    CHECK(flip_tlm_register_region(0x01C08100u, 16,
                                   FLIP_TLM_REGION_RAM,
                                   ram_fixture) < 0,
          "overlap rejected");
    CHECK(flip_tlm_register_region(0xFFFFFFF0u, 0x20,
                                   FLIP_TLM_REGION_RAM,
                                   ram_fixture) < 0,
          "wrap rejected");
    CHECK(flip_tlm_register_region(0x1000u, 0,
                                   FLIP_TLM_REGION_RAM,
                                   ram_fixture) < 0,
          "empty rejected");

    uint8_t buf[FLIP_TLM_MEM_CHUNK_MAX];
    CHECK(flip_tlm_mem_read(0x01C08000u, buf, 16) == 0 &&
          memcmp(buf, ram_fixture, 16) == 0, "mem read base");
    CHECK(flip_tlm_mem_read(0x01C08000u + 496, buf, 16) == 0,
          "mem read exact end");
    CHECK(flip_tlm_mem_read(0x01C08000u + 497, buf, 16) ==
          -FLIP_TLM_ERR_NOT_ALLOWED, "crossing end refused");
    CHECK(flip_tlm_mem_read(0x01C07FF0u, buf, 16) ==
          -FLIP_TLM_ERR_NOT_ALLOWED, "below region refused");
    CHECK(flip_tlm_mem_read(0x01C7FD50u, buf, 16) ==
          -FLIP_TLM_ERR_NOT_ALLOWED, "reserved boot area refused");
    CHECK(flip_tlm_mem_read(0x01C08000u, buf, 0) ==
          -FLIP_TLM_ERR_BAD_ARG, "zero len refused");
    /* The fixture is untouched: reads never write. */
    CHECK(ram_fixture[0] == 1 && ram_fixture[511] ==
          (uint8_t)(511u * 7u + 1u), "fixture unmodified");

    uint8_t out[256], rc = 0, req[6];
    wr32(req, 0x01C08010u);
    req[4] = 32; req[5] = 0;
    int n = call(FLIP_CMD_TLM_MEM_READ, req, 6, &rc, out, sizeof(out));
    CHECK(n == 38 && rc == FLIP_CMD_RESPONSE &&
          rd32(out) == 0x01C08010u &&
          memcmp(out + 6, ram_fixture + 16, 32) == 0,
          "mem_read wire");
    req[4] = 0; req[5] = 1; /* 256 > chunk max */
    n = call(FLIP_CMD_TLM_MEM_READ, req, 6, &rc, out, sizeof(out));
    CHECK(rc == FLIP_CMD_ERROR && out[1] == FLIP_TLM_ERR_BAD_ARG,
          "oversize chunk refused");
    /* Small out_cap (USB reply cap) bounds the chunk too. */
    req[4] = 128; req[5] = 0;
    n = call(FLIP_CMD_TLM_MEM_READ, req, 6, &rc, out, 100);
    CHECK(rc == FLIP_CMD_ERROR, "chunk bounded by out_cap");

    uint8_t start = 0;
    n = call(FLIP_CMD_TLM_REGION_LIST, &start, 1, &rc, out,
             sizeof(out));
    CHECK(n == 12 && out[0] == 1 && rd32(out + 3) == 0x01C08000u &&
          rd32(out + 7) == sizeof(ram_fixture) &&
          out[11] == FLIP_TLM_REGION_RAM, "region list wire");
}

static void test_regs(void)
{
    flip_tlm_init();
    CHECK(flip_tlm_reg_count() >= 20, "curated reg table present");
    flip_tlm_reg_info_t info;
    bool saw_t4 = false, saw_fifo = false;
    for (uint8_t i = 0; i < flip_tlm_reg_count(); i++) {
        CHECK(flip_tlm_reg_info(i, &info), "reg info");
        if (info.addr == 0x10804u) saw_t4 = true;
        if (info.addr == 0x11D08u || info.addr == 0x1EEF1A4u ||
            info.addr == 0x13104u)
            saw_fifo = true; /* SPI1_BUF / ILAT_CLR / SARADC_RES */
    }
    CHECK(saw_t4, "T4_CNT curated");
    CHECK(!saw_fifo, "side-effect regs excluded");

    uint8_t width = 0;
    uint32_t value = 0;
    CHECK(flip_tlm_reg_read(0x10804u, &width, &value) ==
          -FLIP_TLM_ERR_UNAVAILABLE, "no backing on host");
    CHECK(flip_tlm_reg_set_backing(0x10804u, reg_fixture) == 0,
          "set backing");
    CHECK(flip_tlm_reg_read(0x10804u, &width, &value) == 0 &&
          width == 4 && value == 0x12345678u, "reg read value");
    CHECK(flip_tlm_reg_read(0x11D08u, &width, &value) ==
          -FLIP_TLM_ERR_NOT_ALLOWED, "FIFO buf refused");
    CHECK(flip_tlm_reg_read(0x10805u, &width, &value) ==
          -FLIP_TLM_ERR_NOT_ALLOWED, "unaligned neighbour refused");
    CHECK(flip_tlm_reg_set_backing(0x11D08u, reg_fixture) ==
          -FLIP_TLM_ERR_NOT_ALLOWED, "backing for unlisted refused");

    uint8_t out[256], rc = 0, req[4];
    wr32(req, 0x10804u);
    int n = call(FLIP_CMD_TLM_REG_READ, req, 4, &rc, out, sizeof(out));
    CHECK(n == 9 && out[4] == 4 && rd32(out + 5) == 0x12345678u,
          "reg_read wire");
    uint8_t start = 0;
    n = call(FLIP_CMD_TLM_REG_LIST, &start, 1, &rc, out, 144);
    CHECK(rc == FLIP_CMD_RESPONSE && out[0] == flip_tlm_reg_count() &&
          out[2] == 8, "reg list paged by out_cap");
    CHECK(memcmp(out + 8, "SYS_CON", 7) == 0, "reg list name");
}

static void test_fault_and_errors(void)
{
    flip_tlm_init();
    uint8_t out[256], rc = 0;
    int n = call(FLIP_CMD_TLM_FAULT, NULL, 0, &rc, out, sizeof(out));
    CHECK(n == 102 && out[0] == 0, "fault empty");

    flip_tlm_fault_t f;
    memset(&f, 0, sizeof(f));
    f.count = 3; f.vec = 1; f.rets = 0x02001234u; f.psr = 0x55;
    f.sp = 0x01C79F00u;
    for (uint8_t i = 0; i < 16; i++) f.regs[i] = 0xA000u + i;
    f.preset_slot = 7;
    flip_tlm_fault_capture(&f);
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_FAULTS) == 3,
          "fault counter");
    n = call(FLIP_CMD_TLM_FAULT, NULL, 0, &rc, out, sizeof(out));
    CHECK(out[0] == 1 && rd32(out + 1) == 3 && rd32(out + 9) ==
          0x02001234u && rd32(out + 33) == 0xA000u &&
          rd32(out + 33 + 60) == 0xA00Fu && out[101] == 7,
          "fault wire");

    /* Bad lengths / unknown cmd: error payload [cmd, code],
     * rejected counter moves, nothing crashes. */
    uint32_t before =
        flip_tlm_counter_get(FLIP_TLM_CTR_TLM_REJECTED);
    uint8_t one = 0;
    n = call(FLIP_CMD_TLM_INFO, &one, 1, &rc, out, sizeof(out));
    CHECK(rc == FLIP_CMD_ERROR && out[0] == FLIP_CMD_TLM_INFO &&
          out[1] == FLIP_TLM_ERR_BAD_LEN, "bad len error");
    n = call(0x68, NULL, 0, &rc, out, sizeof(out));
    CHECK(rc == FLIP_CMD_ERROR &&
          out[1] == FLIP_TLM_ERR_UNKNOWN_CMD, "unknown cmd error");
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_TLM_REJECTED) ==
          before + 2, "rejected counted");
    CHECK(call(FLIP_CMD_TLM_INFO, NULL, 0, &rc, out, 4) == -1,
          "undersized out refused");
}

/* ---- USB-MIDI SysEx end to end -------------------------------- */
static uint8_t tx_bytes[1024];
static uint16_t tx_len;
static void tx_sink(void *ctx, const uint8_t pkt[4])
{
    (void)ctx;
    uint8_t cin = (uint8_t)(pkt[0] & 0x0Fu);
    uint8_t n = cin == 0x04 ? 3 : (uint8_t)(cin - 0x04);
    for (uint8_t i = 0; i < n && tx_len < sizeof(tx_bytes); i++)
        tx_bytes[tx_len++] = pkt[1 + i];
}

static void send_sysex(const uint8_t *data, uint16_t len)
{
    uint16_t pos = 0;
    while (len - pos > 3) {
        uint8_t pkt[4] = { 0x04, data[pos], data[pos + 1],
                           data[pos + 2] };
        flip_usb_midi_rx_packet(pkt, tx_sink, NULL);
        pos = (uint16_t)(pos + 3);
    }
    uint8_t rem = (uint8_t)(len - pos);
    uint8_t pkt[4] = { (uint8_t)(0x04 + rem), 0, 0, 0 };
    for (uint8_t i = 0; i < rem; i++) pkt[1 + i] = data[pos + i];
    flip_usb_midi_rx_packet(pkt, tx_sink, NULL);
}

static void test_sysex_roundtrip(void)
{
    flip_tlm_init();
    flip_usb_midi_reset();
    flip_tlm_log(FLIP_TLM_INFO, FLIP_TLM_EV_BOOT, 1);
    CHECK(flip_tlm_register_region(0x01C08000u, sizeof(ram_fixture),
                                   FLIP_TLM_REGION_RAM,
                                   ram_fixture) == 0,
          "sysex region");

    /* Build a TLM_MEM_READ editor frame, pack7 it into SysEx
     * exactly like the host tool, feed USB-MIDI packets. */
    uint8_t req[6];
    wr32(req, 0x01C08020u);
    req[4] = 16; req[5] = 0;
    uint8_t frame[64];
    int flen = flip_proto_encode(FLIP_CMD_TLM_MEM_READ, req, 6,
                                 frame, sizeof(frame));
    CHECK(flen > 0, "encode request");
    uint8_t wire[128];
    wire[0] = 0xF0; wire[1] = 'F'; wire[2] = 'S';
    uint16_t packed = flip_proto_pack7(frame + 3,
                                       (uint16_t)(flen - 4),
                                       wire + 3, sizeof(wire) - 4);
    CHECK(packed > 0, "pack7 request");
    wire[3 + packed] = 0xF7;
    tx_len = 0;
    send_sysex(wire, (uint16_t)(packed + 4));
    CHECK(tx_len > 4 && tx_bytes[0] == 0xF0 &&
          tx_bytes[tx_len - 1] == 0xF7, "sysex reply framed");

    /* Unpack + parse the reply like the host tool does. */
    uint8_t body[256];
    uint16_t blen = flip_proto_unpack7(tx_bytes + 3,
                                       (uint16_t)(tx_len - 4),
                                       body, sizeof(body));
    CHECK(blen > 0, "unpack7 reply");
    uint8_t full[300];
    full[0] = 0xF0; full[1] = 'F'; full[2] = 'S';
    memcpy(full + 3, body, blen);
    full[3 + blen] = 0xF7;
    flip_proto_parser_t parser;
    flip_proto_init(&parser);
    flip_proto_msg_t msg;
    bool ready = false;
    for (uint16_t i = 0; i < blen + 4; i++)
        ready = flip_proto_feed(&parser, full[i], &msg);
    CHECK(ready && msg.cmd == FLIP_CMD_RESPONSE && msg.len == 22,
          "reply is response");
    CHECK(rd32(msg.payload) == 0x01C08020u &&
          memcmp(msg.payload + 6, ram_fixture + 32, 16) == 0,
          "reply bytes match RAM");
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_USB_MIDI_RX) > 0,
          "merged rx moved");
    CHECK(flip_tlm_counter_get(FLIP_TLM_CTR_TLM_REQUESTS) == 1,
          "tlm request counted");
}

int main(void)
{
    test_log_ring();
    test_counters_and_info();
    test_mem_regions();
    test_regs();
    test_fault_and_errors();
    test_sysex_roundtrip();
    if (failures) {
        printf("flip_telemetry_test: %d FAILURES\n", failures);
        return 1;
    }
    printf("flip_telemetry_test: PASS\n");
    return 0;
}
