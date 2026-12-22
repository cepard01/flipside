/*
 * flip_store.c — Atomic NOR record store (base).
 * Slot layout (one 4 KiB sector): header 16 B
 *   magic "FLST" | u32 seq | u16 id | u16 len | u32 crc32(payload)
 * payload, then commit byte 0x00 programmed LAST at offset 16+len
 * (erased state 0xFF = uncommitted). Sequence decides newest valid.
 * The core talks to a backend (RAM image, HAL flash, fault wrapper);
 * payload reads/CRC are chunked so no stack buffer exceeds 128 B.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_store.h"
#include "flip_param.h" /* flip_crc32 */
#include <string.h>

#define SLOT_HEADER 16u
#define IO_CHUNK 128u

static uint32_t slot_addr(const flip_store_t *s, uint8_t id, int slot)
{
    return s->region_base + ((uint32_t)id * 2u + (uint32_t)slot) *
           FLIP_STORE_SECTOR;
}
static int program(flip_store_t *s, uint32_t addr,
                   const uint8_t *data, uint32_t len)
{
    while (len > 0) {
        if (s->fault_after == 0) return -2; /* simulated power loss */
        uint32_t chunk = len;
        if (s->fault_after != UINT32_MAX && chunk > s->fault_after)
            chunk = s->fault_after; /* fault lands mid-write, byte-exact */
        if (s->backend.program(s->backend.ctx, addr, data, chunk) != 0)
            return -2;
        if (s->fault_after != UINT32_MAX) s->fault_after -= chunk;
        addr += chunk; data += chunk; len -= chunk;
    }
    return 0;
}
static int ram_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    flip_store_t *s = ctx;
    if (addr > s->flash_size || len > s->flash_size - addr) return -1;
    memcpy(buf, s->flash + addr, len);
    return 0;
}
static int ram_program(void *ctx, uint32_t addr, const uint8_t *buf,
                       uint32_t len)
{
    flip_store_t *s = ctx;
    if (addr > s->flash_size || len > s->flash_size - addr) return -1;
    for (uint32_t i = 0; i < len; i++)
        s->flash[addr + i] &= buf[i];      /* NOR: 1->0 only */
    return 0;
}
static int ram_erase(void *ctx, uint32_t addr)
{
    flip_store_t *s = ctx;
    if (addr % FLIP_STORE_SECTOR != 0 || addr > s->flash_size ||
        FLIP_STORE_SECTOR > s->flash_size - addr) return -1;
    memset(s->flash + addr, 0xFF, FLIP_STORE_SECTOR);
    return 0;
}
static int store_common_init(flip_store_t *s, uint32_t flash_size,
                             uint32_t region_base)
{
    uint32_t need = FLIP_STORE_MAX_RECORDS * 2u * FLIP_STORE_SECTOR;
    if (region_base > flash_size || need > flash_size - region_base)
        return -1;
    if (region_base % FLIP_STORE_SECTOR != 0) return -1;
    s->flash_size = flash_size;
    s->region_base = region_base; s->fault_after = UINT32_MAX;
    return 0;
}
int flip_store_init(flip_store_t *s, uint8_t *flash, uint32_t flash_size,
                    uint32_t region_base)
{
    if (!s || !flash) return -1;
    s->flash = flash;
    s->backend.read = ram_read;
    s->backend.program = ram_program;
    s->backend.erase_sector = ram_erase;
    s->backend.ctx = s;
    return store_common_init(s, flash_size, region_base);
}
int flip_store_init_backend(flip_store_t *s,
                            const flip_store_backend_t *backend,
                            uint32_t flash_size, uint32_t region_base)
{
    if (!s || !backend || !backend->read || !backend->program ||
        !backend->erase_sector) return -1;
    s->flash = NULL;
    s->backend = *backend;
    return store_common_init(s, flash_size, region_base);
}
typedef struct { bool valid; uint32_t seq; uint16_t len; } slot_info_t;
static slot_info_t inspect(const flip_store_t *s, uint8_t id, int slot)
{
    slot_info_t info = { false, 0, 0 };
    uint32_t addr = slot_addr(s, id, slot);
    uint8_t p[SLOT_HEADER];
    if (s->backend.read(s->backend.ctx, addr, p, SLOT_HEADER) != 0)
        return info;
    if (memcmp(p, "FLST", 4) != 0) return info;
    uint32_t seq = (uint32_t)p[4] | ((uint32_t)p[5] << 8) |
                   ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
    uint16_t rid = (uint16_t)(p[8] | (p[9] << 8));
    uint16_t len = (uint16_t)(p[10] | (p[11] << 8));
    uint32_t crc = (uint32_t)p[12] | ((uint32_t)p[13] << 8) |
                   ((uint32_t)p[14] << 16) | ((uint32_t)p[15] << 24);
    if (rid != id || len > FLIP_STORE_MAX_PAYLOAD) return info;
    uint8_t commit = 0xFF;
    if (s->backend.read(s->backend.ctx, addr + SLOT_HEADER + len,
                        &commit, 1) != 0 || commit != 0x00)
        return info; /* not committed */
    /* CRC over payload in chunks; flip_crc32 is one-shot, so fold
     * manually with the same polynomial via a running state. */
    uint32_t state = 0xFFFFFFFFu;
    uint32_t done = 0;
    while (done < len) {
        uint8_t buf[IO_CHUNK];
        uint32_t chunk = len - done;
        if (chunk > IO_CHUNK) chunk = IO_CHUNK;
        if (s->backend.read(s->backend.ctx, addr + SLOT_HEADER + done,
                            buf, chunk) != 0) return info;
        for (uint32_t i = 0; i < chunk; i++) {
            state ^= buf[i];
            for (int bit = 0; bit < 8; bit++)
                state = (state >> 1) ^
                        (0xEDB88320u & (uint32_t)-(int32_t)(state & 1u));
        }
        done += chunk;
    }
    if ((state ^ 0xFFFFFFFFu) != crc) return info;
    info.valid = true; info.seq = seq; info.len = len;
    return info;
}
int flip_store_write(flip_store_t *s, uint8_t id,
                     const uint8_t *payload, uint32_t len)
{
    if (!s || !payload || id >= FLIP_STORE_MAX_RECORDS ||
        len > FLIP_STORE_MAX_PAYLOAD) return -1;
    slot_info_t a = inspect(s, id, 0), b = inspect(s, id, 1);
    int target;
    uint32_t seq;
    if (a.valid && b.valid) {
        target = (a.seq > b.seq) ? 1 : 0;
        seq = (a.seq > b.seq ? a.seq : b.seq) + 1;
    } else if (a.valid) { target = 1; seq = a.seq + 1; }
    else if (b.valid) { target = 0; seq = b.seq + 1; }
    else { target = 0; seq = 1; }
    uint32_t addr = slot_addr(s, id, target);
    if (s->backend.erase_sector(s->backend.ctx, addr) != 0) return -2;
    uint8_t header[SLOT_HEADER];
    memcpy(header, "FLST", 4);
    header[4] = (uint8_t)seq; header[5] = (uint8_t)(seq >> 8);
    header[6] = (uint8_t)(seq >> 16); header[7] = (uint8_t)(seq >> 24);
    header[8] = id; header[9] = 0;
    header[10] = (uint8_t)len; header[11] = (uint8_t)(len >> 8);
    uint32_t crc = flip_crc32(payload, len);
    header[12] = (uint8_t)crc; header[13] = (uint8_t)(crc >> 8);
    header[14] = (uint8_t)(crc >> 16); header[15] = (uint8_t)(crc >> 24);
    if (program(s, addr, header, SLOT_HEADER) != 0) return -2;
    if (program(s, addr + SLOT_HEADER, payload, len) != 0) return -2;
    uint8_t commit = 0x00;                 /* commit marker last */
    if (program(s, addr + SLOT_HEADER + len, &commit, 1) != 0) return -2;
    return 0;
}
int flip_store_read(flip_store_t *s, uint8_t id,
                    uint8_t *out, uint32_t out_cap)
{
    if (!s || !out || id >= FLIP_STORE_MAX_RECORDS) return -1;
    slot_info_t a = inspect(s, id, 0), b = inspect(s, id, 1);
    int slot;
    slot_info_t info;
    if (a.valid && b.valid) {
        slot = (a.seq > b.seq) ? 0 : 1;
        info = (a.seq > b.seq) ? a : b;
    } else if (a.valid) { slot = 0; info = a; }
    else if (b.valid) { slot = 1; info = b; }
    else return -1;
    if (info.len > out_cap) return -1;
    uint32_t done = 0;
    while (done < info.len) {
        uint32_t chunk = info.len - done;
        if (chunk > IO_CHUNK) chunk = IO_CHUNK;
        if (s->backend.read(s->backend.ctx,
                            slot_addr(s, id, slot) + SLOT_HEADER + done,
                            out + done, chunk) != 0) return -1;
        done += chunk;
    }
    return info.len;
}
void flip_store_inject_fault(flip_store_t *s, uint32_t after_bytes)
{
    if (s) s->fault_after = after_bytes;
}
