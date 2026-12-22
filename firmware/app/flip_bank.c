/*
 * flip_bank.c — Append-only preset journal with two-half GC.
 * See flip_bank.h for layout and atomicity argument.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_bank.h"
#include <string.h>

#define HDR_SIZE 16u
#define IO_CHUNK 128u

static uint32_t half_base(const flip_bank_t *b, int half)
{
    return b->region_base + (uint32_t)half * b->half_sectors *
           FLIP_STORE_SECTOR;
}
static uint32_t data_size(const flip_bank_t *b)
{
    return (b->half_sectors - 1u) * FLIP_STORE_SECTOR;
}
static int program(flip_bank_t *b, uint32_t addr, const uint8_t *data,
                   uint32_t len)
{
    while (len > 0) {
        if (b->fault_after == 0) return -2;
        uint32_t chunk = len;
        if (b->fault_after != UINT32_MAX && chunk > b->fault_after)
            chunk = b->fault_after;
        if (b->backend.program(b->backend.ctx, addr, data, chunk) != 0)
            return -2;
        if (b->fault_after != UINT32_MAX) b->fault_after -= chunk;
        addr += chunk; data += chunk; len -= chunk;
    }
    return 0;
}
static int read_at(const flip_bank_t *b, uint32_t addr, uint8_t *buf,
                   uint32_t len)
{
    return b->backend.read(b->backend.ctx, addr, buf, len);
}
static uint32_t crc_chunked(const flip_bank_t *b, uint32_t addr,
                            uint32_t len, bool *ok)
{
    uint32_t state = 0xFFFFFFFFu, done = 0;
    *ok = true;
    while (done < len) {
        uint8_t buf[IO_CHUNK];
        uint32_t chunk = len - done;
        if (chunk > IO_CHUNK) chunk = IO_CHUNK;
        if (read_at(b, addr + done, buf, chunk) != 0) {
            *ok = false; return 0;
        }
        for (uint32_t i = 0; i < chunk; i++) {
            state ^= buf[i];
            for (int bit = 0; bit < 8; bit++)
                state = (state >> 1) ^
                        (0xEDB88320u & (uint32_t)-(int32_t)(state & 1u));
        }
        done += chunk;
    }
    return state ^ 0xFFFFFFFFu;
}
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
/* Header sector: "FLBH" | u32 generation | u32 crc32(first 8) |
 * commit byte at 12 programmed last. */
static bool header_valid(const flip_bank_t *b, int half, uint32_t *gen)
{
    uint8_t h[HDR_SIZE];
    if (read_at(b, half_base(b, half), h, HDR_SIZE) != 0) return false;
    if (memcmp(h, "FLBH", 4) != 0 || h[12] != 0x00) return false;
    if (flip_crc32(h, 8) != get32(h + 8)) return false;
    *gen = get32(h + 4);
    return *gen != 0;
}
static int write_header(flip_bank_t *b, int half, uint32_t gen)
{
    uint8_t h[HDR_SIZE];
    memset(h, 0xFF, sizeof(h));
    memcpy(h, "FLBH", 4);
    put32(h + 4, gen);
    put32(h + 8, flip_crc32(h, 8));
    if (program(b, half_base(b, half), h, 12) != 0) return -2;
    uint8_t commit = 0x00;
    return program(b, half_base(b, half) + 12u, &commit, 1);
}
static int erase_half(flip_bank_t *b, int half)
{
    for (uint32_t i = 0; i < b->half_sectors; i++) {
        if (b->backend.erase_sector(b->backend.ctx,
                half_base(b, half) + i * FLIP_STORE_SECTOR) != 0)
            return -2;
        b->stat_erases++;
    }
    return 0;
}
/* Scan active half: build slot index, next_seq, append offset. */
static void scan(flip_bank_t *b)
{
    for (int i = 0; i < FLIP_BANK_SLOTS; i++) b->slot_off[i] = UINT32_MAX;
    memset(b->slot_seq, 0, sizeof(b->slot_seq));
    b->next_seq = 1;
    uint32_t base = half_base(b, b->active_half) + FLIP_STORE_SECTOR;
    uint32_t off = 0;
    while (off + HDR_SIZE <= data_size(b)) {
        uint8_t h[HDR_SIZE];
        if (read_at(b, base + off, h, HDR_SIZE) != 0) break;
        bool erased = true;
        for (int i = 0; i < (int)HDR_SIZE; i++)
            if (h[i] != 0xFF) erased = false;
        if (erased) break;                    /* append point */
        uint16_t slot = (uint16_t)(h[8] | (h[9] << 8));
        uint16_t len = (uint16_t)(h[10] | (h[11] << 8));
        if (memcmp(h, "FLBK", 4) != 0 || slot >= FLIP_BANK_SLOTS ||
            len != FLIP_PRESET_SERIAL_SIZE) {
            /* Torn/garbage header: waste to next sector, keep going. */
            off = (off / FLIP_STORE_SECTOR + 1u) * FLIP_STORE_SECTOR;
            continue;
        }
        uint32_t seq = get32(h + 4);
        uint8_t commit = 0xFF;
        bool ok = false;
        uint32_t crc = crc_chunked(b, base + off + HDR_SIZE, len, &ok);
        if (read_at(b, base + off + HDR_SIZE + len, &commit, 1) == 0 &&
            commit == 0x00 && ok && crc == get32(h + 12) &&
            seq >= b->slot_seq[slot]) {
            b->slot_seq[slot] = seq;
            b->slot_off[slot] = off;
        }
        if (seq >= b->next_seq) b->next_seq = seq + 1;
        off += FLIP_BANK_RECORD_SIZE;
    }
    b->append_off = off;
}
int flip_bank_format(flip_bank_t *b)
{
    if (!b || !b->backend.erase_sector) return -1;
    if (erase_half(b, 0) != 0 || erase_half(b, 1) != 0) return -2;
    b->active_half = 0;
    b->generation = 1;
    if (write_header(b, 0, 1) != 0) return -2;
    scan(b);
    return 0;
}
int flip_bank_init(flip_bank_t *b, const flip_store_backend_t *backend,
                   uint32_t flash_size, uint32_t region_base,
                   uint32_t half_sectors)
{
    if (!b || !backend || !backend->read || !backend->program ||
        !backend->erase_sector) return -1;
    if (half_sectors < FLIP_BANK_MIN_HALF_SECTORS) return -1;
    uint32_t need = 2u * half_sectors * FLIP_STORE_SECTOR;
    if (region_base % FLIP_STORE_SECTOR != 0 ||
        region_base > flash_size || need > flash_size - region_base)
        return -1;
    memset(b, 0, sizeof(*b));
    b->backend = *backend;
    b->region_base = region_base;
    b->half_sectors = half_sectors;
    b->fault_after = UINT32_MAX;
    uint32_t g0 = 0, g1 = 0;
    bool v0 = header_valid(b, 0, &g0), v1 = header_valid(b, 1, &g1);
    if (!v0 && !v1) {
        /* Blank region formats; corrupt region is the caller's call. */
        uint8_t probe[16];
        bool blank = true;
        for (int half = 0; half < 2 && blank; half++) {
            if (read_at(b, half_base(b, half), probe, sizeof(probe)) != 0)
                return -1;
            for (size_t i = 0; i < sizeof(probe); i++)
                if (probe[i] != 0xFF) blank = false;
        }
        if (!blank) return -2;
        return flip_bank_format(b);
    }
    if (v0 && (!v1 || g0 >= g1)) {
        b->active_half = 0; b->generation = g0;
    } else {
        b->active_half = 1; b->generation = g1;
    }
    scan(b);
    return 0;
}
static int append_record(flip_bank_t *b, int half, uint32_t off,
                         uint8_t slot, const uint8_t *payload)
{
    uint32_t addr = half_base(b, half) + FLIP_STORE_SECTOR + off;
    uint8_t h[HDR_SIZE];
    memcpy(h, "FLBK", 4);
    put32(h + 4, b->next_seq);
    h[8] = slot; h[9] = 0;
    h[10] = (uint8_t)FLIP_PRESET_SERIAL_SIZE;
    h[11] = (uint8_t)(FLIP_PRESET_SERIAL_SIZE >> 8);
    put32(h + 12, flip_crc32(payload, FLIP_PRESET_SERIAL_SIZE));
    if (program(b, addr, h, HDR_SIZE) != 0) return -2;
    if (program(b, addr + HDR_SIZE, payload,
                FLIP_PRESET_SERIAL_SIZE) != 0) return -2;
    uint8_t commit = 0x00;
    if (program(b, addr + HDR_SIZE + FLIP_PRESET_SERIAL_SIZE,
                &commit, 1) != 0) return -2;
    b->next_seq++;
    b->stat_appends++;
    return 0;
}
/* Copy live records (except except_slot) to the other half and
 * commit it as generation+1. Old half stays valid until commit. */
static int gc(flip_bank_t *b, int except_slot)
{
    int target = b->active_half ^ 1;
    if (erase_half(b, target) != 0) return -2;
    uint32_t off = 0;
    uint32_t base = half_base(b, b->active_half) + FLIP_STORE_SECTOR;
    uint8_t payload[IO_CHUNK];
    for (int slot = 0; slot < FLIP_BANK_SLOTS; slot++) {
        if (slot == except_slot || b->slot_off[slot] == UINT32_MAX)
            continue;
        /* Stream payload through append in chunks via a staging
         * record: read whole preset into chunked program calls. */
        uint32_t src = base + b->slot_off[slot] + HDR_SIZE;
        uint32_t dst = half_base(b, target) + FLIP_STORE_SECTOR + off;
        uint8_t h[HDR_SIZE];
        memcpy(h, "FLBK", 4);
        put32(h + 4, b->next_seq);
        h[8] = (uint8_t)slot; h[9] = 0;
        h[10] = (uint8_t)FLIP_PRESET_SERIAL_SIZE;
        h[11] = (uint8_t)(FLIP_PRESET_SERIAL_SIZE >> 8);
        bool ok = false;
        put32(h + 12, crc_chunked(b, src, FLIP_PRESET_SERIAL_SIZE, &ok));
        if (!ok) return -2;
        if (program(b, dst, h, HDR_SIZE) != 0) return -2;
        uint32_t done = 0;
        while (done < FLIP_PRESET_SERIAL_SIZE) {
            uint32_t chunk = FLIP_PRESET_SERIAL_SIZE - done;
            if (chunk > IO_CHUNK) chunk = IO_CHUNK;
            if (read_at(b, src + done, payload, chunk) != 0) return -2;
            if (program(b, dst + HDR_SIZE + done, payload, chunk) != 0)
                return -2;
            done += chunk;
        }
        uint8_t commit = 0x00;
        if (program(b, dst + HDR_SIZE + FLIP_PRESET_SERIAL_SIZE,
                    &commit, 1) != 0) return -2;
        b->next_seq++;
        b->stat_appends++;
        off += FLIP_BANK_RECORD_SIZE;
    }
    if (write_header(b, target, b->generation + 1u) != 0) return -2;
    b->active_half = (uint8_t)target;
    b->generation++;
    b->stat_gcs++;
    scan(b);
    return 0;
}
int flip_bank_write(flip_bank_t *b, uint8_t slot,
                    const uint8_t *payload, uint32_t len)
{
    if (!b || !payload || slot >= FLIP_BANK_SLOTS ||
        len != FLIP_PRESET_SERIAL_SIZE) return -1;
    if (b->append_off + FLIP_BANK_RECORD_SIZE > data_size(b)) {
        if (gc(b, slot) != 0) return -2;
    }
    uint32_t off = b->append_off;
    if (append_record(b, b->active_half, off, slot, payload) != 0) {
        scan(b); /* resync index/append past the torn record */
        return -2;
    }
    b->slot_off[slot] = off;
    b->append_off = off + FLIP_BANK_RECORD_SIZE;
    return 0;
}
int flip_bank_read(flip_bank_t *b, uint8_t slot,
                   uint8_t *out, uint32_t out_cap)
{
    if (!b || !out || slot >= FLIP_BANK_SLOTS ||
        out_cap < FLIP_PRESET_SERIAL_SIZE) return -1;
    if (b->slot_off[slot] == UINT32_MAX) return -1;
    uint32_t addr = half_base(b, b->active_half) + FLIP_STORE_SECTOR +
                    b->slot_off[slot] + HDR_SIZE;
    uint32_t done = 0;
    while (done < FLIP_PRESET_SERIAL_SIZE) {
        uint32_t chunk = FLIP_PRESET_SERIAL_SIZE - done;
        if (chunk > IO_CHUNK) chunk = IO_CHUNK;
        if (read_at(b, addr + done, out + done, chunk) != 0) return -1;
        done += chunk;
    }
    return FLIP_PRESET_SERIAL_SIZE;
}
void flip_bank_inject_fault(flip_bank_t *b, uint32_t after_bytes)
{
    if (b) b->fault_after = after_bytes;
}
