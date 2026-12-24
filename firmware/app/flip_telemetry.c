/*
 * flip_telemetry.c — USB debug/telemetry protocol (block J).
 * Read-only by construction: this file contains no store to a
 * device address, no flash call and no reset path. Memory and
 * register reads go through allowlists (see flip_telemetry.h
 * and docs/telemetry.md for the excluded-register rationale).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_telemetry.h"
#include "flip_usb.h"
#include <string.h>

/* ---- state ---------------------------------------------------- */
static flip_tlm_log_entry_t log_ring[FLIP_TLM_LOG_CAP];
static uint32_t log_next_seq;   /* seq assigned to next entry */
static uint32_t log_dropped;
static uint16_t log_count;      /* entries currently held */
static uint32_t counters[FLIP_TLM_CTR_COUNT];
static flip_tlm_fault_t fault_rec;
static uint32_t (*clock_fn)(void);

typedef struct {
    uint32_t base, size;
    uint8_t kind;
    const uint8_t *host_ptr; /* NULL on chip: read real address */
} region_t;
static region_t regions[FLIP_TLM_REGION_MAX];
static uint8_t region_count;

/* Curated registers: read has no known side effect. Excluded
 * on purpose: SPI1_BUF/SPI0_BUF (FIFO pop), FM1_ILAT_CLR
 * (clear-on-write latch), SARADC_RES (conversion result),
 * P33 mailbox (0x13E00..), DBG block (0x1EEE240..), USB EP
 * ADR/CNT (DMA state, may latch on read — UNVERIFIED). */
typedef struct {
    uint32_t addr;
    uint8_t width;
    char name[FLIP_TLM_REG_NAME_LEN + 1u];
} reg_t;
/* Const table (rodata); host backings live in a separate BSS
 * array so the table costs no .data. */
static const reg_t regs[] = {
    { 0x10000u, 4, "SYS_CON" },
    { 0x10004u, 4, "CLK_CON0" },
    { 0x10008u, 4, "CLK_CON1" },
    { 0x1000Cu, 4, "CLK_CON2" },
    { 0x10800u, 4, "T4_CON" },
    { 0x10804u, 4, "T4_CNT" },
    { 0x10808u, 4, "T4_PRD" },
    { 0x11800u, 4, "USB_CON0" },
    { 0x11804u, 4, "USB_CON1" },
    { 0x11900u, 4, "WLA_CON0" },
    { 0x11D00u, 4, "SPI1_CON" },
    { 0x12E00u, 2, "ALNK_CON0" },
    { 0x12E10u, 4, "ALNK_ADR0" },
    { 0x12E14u, 4, "ALNK_ADR1" },
    { 0x12E20u, 2, "ALNK_LEN" },
    { 0x13100u, 4, "SARADC_CON" },
    { 0x40200u, 4, "SFC_CON" },
    { 0x50000u, 4, "PA_OUT" },
    { 0x50004u, 4, "PA_IN" },
    { 0x50040u, 4, "PB_OUT" },
    { 0x50044u, 4, "PB_IN" },
    { 0x50080u, 4, "PC_OUT" },
    { 0x50084u, 4, "PC_IN" },
    { 0x501C0u, 4, "PH_OUT" },
    { 0x501C4u, 4, "PH_IN" },
    { 0x51000u, 4, "USB_IO_CON0" },
    { 0x5101Cu, 4, "IOMAP_CON0" },
    { 0x1EEE008u, 4, "CACHE_CON" },
};
#define REG_COUNT ((uint8_t)(sizeof(regs) / sizeof(regs[0])))
static const uint8_t *reg_backing[sizeof(regs) / sizeof(regs[0])];

/* ---- little-endian helpers ------------------------------------ */
static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- init / clock --------------------------------------------- */
void flip_tlm_init(void)
{
    memset(log_ring, 0, sizeof(log_ring));
    memset(counters, 0, sizeof(counters));
    memset(&fault_rec, 0, sizeof(fault_rec));
    memset(regions, 0, sizeof(regions));
    region_count = 0;
    log_next_seq = 1;
    log_dropped = 0;
    log_count = 0;
    clock_fn = NULL;
    memset(reg_backing, 0, sizeof(reg_backing));
#ifdef FLIP_CHIP_JIELI
    /* SRAM map per docs/memory-map.md. The reserved boot area
     * (0x01C7FD50.., boot info/mailbox/vectors) is excluded. */
    (void)flip_tlm_register_region(0x01C00000u, 0x8000u,
                                   FLIP_TLM_REGION_RAM, NULL);
    (void)flip_tlm_register_region(0x01C08000u, 72u * 1024u,
                                   FLIP_TLM_REGION_RAM, NULL);
    (void)flip_tlm_register_region(0x01C1A000u, 0x59F00u,
                                   FLIP_TLM_REGION_RAM, NULL);
    (void)flip_tlm_register_region(0x01C73F00u,
                                   0x01C7C000u - 0x01C73F00u,
                                   FLIP_TLM_REGION_STACK, NULL);
    (void)flip_tlm_register_region(0x01C7C000u, 0x3D50u,
                                   FLIP_TLM_REGION_NOINIT, NULL);
    (void)flip_tlm_register_region(0x02000120u, 0xA0000u,
                                   FLIP_TLM_REGION_XIP, NULL);
#endif
}

void flip_tlm_set_clock(uint32_t (*ms_fn)(void)) { clock_fn = ms_fn; }
uint32_t flip_tlm_now_ms(void) { return clock_fn ? clock_fn() : 0; }

/* ---- log ring -------------------------------------------------- */
void flip_tlm_log_at(uint32_t ms, uint8_t level, uint16_t code,
                     int32_t arg)
{
    flip_tlm_log_entry_t *e =
        &log_ring[(log_next_seq - 1u) % FLIP_TLM_LOG_CAP];
    if (log_count == FLIP_TLM_LOG_CAP) log_dropped++;
    else log_count++;
    e->seq = log_next_seq++;
    e->ms = ms;
    e->level = level;
    e->code = code;
    e->arg = arg;
}
void flip_tlm_log(uint8_t level, uint16_t code, int32_t arg)
{
    flip_tlm_log_at(flip_tlm_now_ms(), level, code, arg);
}
uint32_t flip_tlm_log_next_seq(void) { return log_next_seq; }
uint32_t flip_tlm_log_dropped(void) { return log_dropped; }
uint16_t flip_tlm_log_count(void) { return log_count; }

uint16_t flip_tlm_log_read(uint32_t since_seq,
                           flip_tlm_log_entry_t *out, uint16_t max)
{
    if (!out || max == 0 || log_count == 0) return 0;
    uint32_t oldest = log_next_seq - log_count;
    uint32_t start = since_seq > oldest ? since_seq : oldest;
    uint16_t n = 0;
    for (uint32_t seq = start; seq < log_next_seq && n < max; seq++)
        out[n++] = log_ring[(seq - 1u) % FLIP_TLM_LOG_CAP];
    return n;
}

/* ---- counters -------------------------------------------------- */
void flip_tlm_counter_add(uint8_t id, uint32_t delta)
{
    if (id < FLIP_TLM_CTR_COUNT) counters[id] += delta;
}
uint32_t flip_tlm_counter_get(uint8_t id)
{
    if (id >= FLIP_TLM_CTR_COUNT) return 0;
    switch (id) {
    case FLIP_TLM_CTR_LOG_DROPPED: return log_dropped;
    case FLIP_TLM_CTR_UPTIME_MS: return flip_tlm_now_ms();
    case FLIP_TLM_CTR_USB_MIDI_RX:
        return flip_usb_midi_stats()->rx_packets;
    case FLIP_TLM_CTR_USB_MIDI_TX:
        return flip_usb_midi_stats()->tx_packets;
    case FLIP_TLM_CTR_USB_SYSEX_BAD:
        return flip_usb_midi_stats()->sysex_bad;
    case FLIP_TLM_CTR_UAC_CAP_UNDERRUN:
        return flip_usb_audio_stats()->capture_underrun_frames;
    case FLIP_TLM_CTR_UAC_PLAY_OVERRUN:
        return flip_usb_audio_stats()->playback_overrun_frames;
    default: return counters[id];
    }
}

/* ---- fault ----------------------------------------------------- */
void flip_tlm_fault_capture(const flip_tlm_fault_t *fault)
{
    if (!fault) return;
    fault_rec = *fault;
    fault_rec.valid = true;
    counters[FLIP_TLM_CTR_FAULTS] = fault->count;
}
const flip_tlm_fault_t *flip_tlm_fault(void) { return &fault_rec; }

/* ---- regions / memory read ------------------------------------ */
int flip_tlm_register_region(uint32_t base, uint32_t size,
                             uint8_t kind, const uint8_t *host_ptr)
{
    if (size == 0 || base + size < base) return -FLIP_TLM_ERR_BAD_ARG;
    if (region_count >= FLIP_TLM_REGION_MAX)
        return -FLIP_TLM_ERR_UNAVAILABLE;
    for (uint8_t i = 0; i < region_count; i++) {
        uint32_t b = regions[i].base, e = b + regions[i].size;
        if (base < e && b < base + size)
            return -FLIP_TLM_ERR_BAD_ARG; /* overlap */
    }
    regions[region_count].base = base;
    regions[region_count].size = size;
    regions[region_count].kind = kind;
    regions[region_count].host_ptr = host_ptr;
    region_count++;
    return 0;
}
uint8_t flip_tlm_region_count(void) { return region_count; }
bool flip_tlm_region_info(uint8_t idx, flip_tlm_region_info_t *out)
{
    if (!out || idx >= region_count) return false;
    out->base = regions[idx].base;
    out->size = regions[idx].size;
    out->kind = regions[idx].kind;
    return true;
}

int flip_tlm_mem_read(uint32_t addr, uint8_t *dst, uint16_t len)
{
    if (!dst || len == 0 || len > FLIP_TLM_MEM_CHUNK_MAX)
        return -FLIP_TLM_ERR_BAD_ARG;
    for (uint8_t i = 0; i < region_count; i++) {
        uint32_t off = addr - regions[i].base;
        if (addr < regions[i].base || off >= regions[i].size)
            continue;
        if ((uint32_t)len > regions[i].size - off)
            return -FLIP_TLM_ERR_NOT_ALLOWED; /* crosses region end */
        if (regions[i].host_ptr) {
            memcpy(dst, regions[i].host_ptr + off, len);
        } else {
#ifdef FLIP_CHIP_JIELI
            const volatile uint8_t *src =
                (const volatile uint8_t *)(uintptr_t)addr;
            for (uint16_t j = 0; j < len; j++) dst[j] = src[j];
#else
            return -FLIP_TLM_ERR_UNAVAILABLE;
#endif
        }
        return 0;
    }
    return -FLIP_TLM_ERR_NOT_ALLOWED;
}

/* ---- registers ------------------------------------------------- */
uint8_t flip_tlm_reg_count(void) { return REG_COUNT; }
bool flip_tlm_reg_info(uint8_t idx, flip_tlm_reg_info_t *out)
{
    if (!out || idx >= REG_COUNT) return false;
    out->addr = regs[idx].addr;
    out->width = regs[idx].width;
    memcpy(out->name, regs[idx].name, sizeof(out->name));
    return true;
}
int flip_tlm_reg_set_backing(uint32_t addr, const uint8_t *host_ptr)
{
    for (uint8_t i = 0; i < REG_COUNT; i++) {
        if (regs[i].addr == addr) {
            reg_backing[i] = host_ptr;
            return 0;
        }
    }
    return -FLIP_TLM_ERR_NOT_ALLOWED;
}
int flip_tlm_reg_read(uint32_t addr, uint8_t *width, uint32_t *value)
{
    if (!width || !value) return -FLIP_TLM_ERR_BAD_ARG;
    for (uint8_t i = 0; i < REG_COUNT; i++) {
        if (regs[i].addr != addr) continue;
        uint32_t v = 0;
        if (reg_backing[i]) {
            for (uint8_t j = 0; j < regs[i].width; j++)
                v |= (uint32_t)reg_backing[i][j] << (8u * j);
        } else {
#ifdef FLIP_CHIP_JIELI
            /* Width-exact volatile read: a 16-bit register is
             * never read as 32 bits (neighbour may be a FIFO). */
            if (regs[i].width == 2)
                v = *(const volatile uint16_t *)(uintptr_t)addr;
            else if (regs[i].width == 1)
                v = *(const volatile uint8_t *)(uintptr_t)addr;
            else
                v = *(const volatile uint32_t *)(uintptr_t)addr;
#else
            return -FLIP_TLM_ERR_UNAVAILABLE;
#endif
        }
        *width = regs[i].width;
        *value = v;
        return 0;
    }
    return -FLIP_TLM_ERR_NOT_ALLOWED;
}

/* ---- protocol handler ------------------------------------------ */
static int tlm_error(const flip_proto_msg_t *msg, uint8_t *resp_cmd,
                     uint8_t *out, uint8_t code)
{
    counters[FLIP_TLM_CTR_TLM_REJECTED]++;
    *resp_cmd = FLIP_CMD_ERROR;
    out[0] = msg->cmd;
    out[1] = code;
    return 2;
}

int flip_tlm_handle(const flip_proto_msg_t *msg, uint8_t *resp_cmd,
                    uint8_t *out, uint32_t out_cap)
{
    if (!msg || !resp_cmd || !out || out_cap < 8) return -1;
    counters[FLIP_TLM_CTR_TLM_REQUESTS]++;
    *resp_cmd = FLIP_CMD_RESPONSE;
    const uint8_t *p = msg->payload;
    switch (msg->cmd) {
    case FLIP_CMD_TLM_INFO: {
        if (msg->len != 0)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        out[0] = (uint8_t)FLIP_TLM_VERSION;
        put_u16(out + 1, (uint16_t)FLIP_TLM_LOG_CAP);
        put_u16(out + 3, log_count);
        put_u32(out + 5, log_next_seq);
        put_u32(out + 9, log_dropped);
        out[13] = (uint8_t)FLIP_TLM_CTR_COUNT;
        out[14] = region_count;
        out[15] = REG_COUNT;
        out[16] = fault_rec.valid ? 1u : 0u;
        put_u32(out + 17, flip_tlm_now_ms());
        return 21;
    }
    case FLIP_CMD_TLM_LOG: {
        if (msg->len != 5)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        uint32_t since = get_u32(p);
        uint16_t want = p[4];
        uint16_t fit = (uint16_t)((out_cap - 9u) / 16u);
        if (want > fit) want = fit;
        flip_tlm_log_entry_t entries[15];
        if (want > 15) want = 15;
        uint16_t n = flip_tlm_log_read(since, entries, want);
        put_u32(out, log_next_seq);
        put_u32(out + 4, log_dropped);
        out[8] = (uint8_t)n;
        for (uint16_t i = 0; i < n; i++) {
            uint8_t *e = out + 9 + 16u * i;
            put_u32(e, entries[i].seq);
            put_u32(e + 4, entries[i].ms);
            e[8] = entries[i].level;
            put_u16(e + 9, entries[i].code);
            put_u32(e + 11, (uint32_t)entries[i].arg);
            e[15] = 0;
        }
        return 9 + 16 * (int)n;
    }
    case FLIP_CMD_TLM_COUNTERS: {
        if (msg->len != 1)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        uint8_t start = p[0];
        if (start >= FLIP_TLM_CTR_COUNT)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_ARG);
        uint8_t n = 0;
        while (start + n < FLIP_TLM_CTR_COUNT &&
               3u + 5u * (n + 1u) <= out_cap) {
            out[3 + 5u * n] = (uint8_t)(start + n);
            put_u32(out + 4 + 5u * n,
                    flip_tlm_counter_get((uint8_t)(start + n)));
            n++;
        }
        out[0] = (uint8_t)FLIP_TLM_CTR_COUNT;
        out[1] = start;
        out[2] = n;
        return 3 + 5 * (int)n;
    }
    case FLIP_CMD_TLM_MEM_READ: {
        if (msg->len != 6)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        uint32_t addr = get_u32(p);
        uint16_t len = get_u16(p + 4);
        if (len == 0 || len > FLIP_TLM_MEM_CHUNK_MAX ||
            6u + len > out_cap)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_ARG);
        int rc = flip_tlm_mem_read(addr, out + 6, len);
        if (rc != 0)
            return tlm_error(msg, resp_cmd, out, (uint8_t)(-rc));
        put_u32(out, addr);
        put_u16(out + 4, len);
        return 6 + (int)len;
    }
    case FLIP_CMD_TLM_REG_LIST: {
        if (msg->len != 1)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        uint8_t start = p[0];
        if (start >= REG_COUNT)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_ARG);
        uint8_t n = 0;
        while (start + n < REG_COUNT &&
               3u + 17u * (n + 1u) <= out_cap) {
            uint8_t *e = out + 3 + 17u * n;
            put_u32(e, regs[start + n].addr);
            e[4] = regs[start + n].width;
            memset(e + 5, 0, FLIP_TLM_REG_NAME_LEN);
            memcpy(e + 5, regs[start + n].name,
                   strlen(regs[start + n].name));
            n++;
        }
        out[0] = REG_COUNT;
        out[1] = start;
        out[2] = n;
        return 3 + 17 * (int)n;
    }
    case FLIP_CMD_TLM_REG_READ: {
        if (msg->len != 4)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        uint32_t addr = get_u32(p);
        uint8_t width = 0;
        uint32_t value = 0;
        int rc = flip_tlm_reg_read(addr, &width, &value);
        if (rc != 0)
            return tlm_error(msg, resp_cmd, out, (uint8_t)(-rc));
        put_u32(out, addr);
        out[4] = width;
        put_u32(out + 5, value);
        return 9;
    }
    case FLIP_CMD_TLM_FAULT: {
        if (msg->len != 0)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        out[0] = fault_rec.valid ? 1u : 0u;
        put_u32(out + 1, fault_rec.count);
        put_u32(out + 5, fault_rec.vec);
        put_u32(out + 9, fault_rec.rets);
        put_u32(out + 13, fault_rec.psr);
        put_u32(out + 17, fault_rec.icfg);
        put_u32(out + 21, fault_rec.usp);
        put_u32(out + 25, fault_rec.ssp);
        put_u32(out + 29, fault_rec.sp);
        for (uint8_t i = 0; i < 16; i++)
            put_u32(out + 33 + 4u * i, fault_rec.regs[i]);
        put_u32(out + 97, fault_rec.uptime_ms);
        out[101] = fault_rec.preset_slot;
        return 102;
    }
    case FLIP_CMD_TLM_REGION_LIST: {
        if (msg->len != 1)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_LEN);
        uint8_t start = p[0];
        if (start > region_count)
            return tlm_error(msg, resp_cmd, out, FLIP_TLM_ERR_BAD_ARG);
        uint8_t n = 0;
        while (start + n < region_count &&
               3u + 9u * (n + 1u) <= out_cap) {
            uint8_t *e = out + 3 + 9u * n;
            put_u32(e, regions[start + n].base);
            put_u32(e + 4, regions[start + n].size);
            e[8] = regions[start + n].kind;
            n++;
        }
        out[0] = region_count;
        out[1] = start;
        out[2] = n;
        return 3 + 9 * (int)n;
    }
    default:
        return tlm_error(msg, resp_cmd, out,
                         FLIP_TLM_ERR_UNKNOWN_CMD);
    }
}
