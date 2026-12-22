/*
 * flip_store.c — Atomic NOR record store (base, simulated flash).
 * Slot layout (one 4 KiB sector): header 16 B
 *   magic "FLST" | u32 seq | u16 id | u16 len | u32 crc32(payload)
 * payload, then commit byte 0x00 programmed LAST at offset 16+len
 * (erased state 0xFF = uncommitted). Sequence decides newest valid.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_store.h"
#include "flip_param.h" /* flip_crc32 */
#include <string.h>

#define SLOT_HEADER 16u
static uint32_t slot_addr(const flip_store_t *s, uint8_t id, int slot)
{
    return s->region_base + ((uint32_t)id * 2u + (uint32_t)slot) *
           FLIP_STORE_SECTOR;
}
static int program(flip_store_t *s, uint32_t addr,
                   const uint8_t *data, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        if (s->fault_after == 0) return -2; /* simulated power loss */
        if (s->fault_after != UINT32_MAX) s->fault_after--;
        s->flash[addr + i] &= data[i];      /* NOR: 1->0 only */
    }
    return 0;
}
int flip_store_init(flip_store_t *s, uint8_t *flash, uint32_t flash_size,
                    uint32_t region_base)
{
    if (!s || !flash) return -1;
    uint32_t need = FLIP_STORE_MAX_RECORDS * 2u * FLIP_STORE_SECTOR;
    if (region_base > flash_size || need > flash_size - region_base)
        return -1;
    if (region_base % FLIP_STORE_SECTOR != 0) return -1;
    s->flash = flash; s->flash_size = flash_size;
    s->region_base = region_base; s->fault_after = UINT32_MAX;
    return 0;
}
typedef struct { bool valid; uint32_t seq; uint16_t len; } slot_info_t;
static slot_info_t inspect(const flip_store_t *s, uint8_t id, int slot)
{
    slot_info_t info = { false, 0, 0 };
    const uint8_t *p = s->flash + slot_addr(s, id, slot);
    if (memcmp(p, "FLST", 4) != 0) return info;
    uint32_t seq = (uint32_t)p[4] | ((uint32_t)p[5] << 8) |
                   ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
    uint16_t rid = (uint16_t)(p[8] | (p[9] << 8));
    uint16_t len = (uint16_t)(p[10] | (p[11] << 8));
    uint32_t crc = (uint32_t)p[12] | ((uint32_t)p[13] << 8) |
                   ((uint32_t)p[14] << 16) | ((uint32_t)p[15] << 24);
    if (rid != id || len > FLIP_STORE_MAX_PAYLOAD) return info;
    if (p[SLOT_HEADER + len] != 0x00) return info; /* not committed */
    if (flip_crc32(p + SLOT_HEADER, len) != crc) return info;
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
    memset(s->flash + addr, 0xFF, FLIP_STORE_SECTOR); /* sector erase */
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
    memcpy(out, s->flash + slot_addr(s, id, slot) + SLOT_HEADER, info.len);
    return info.len;
}
void flip_store_inject_fault(flip_store_t *s, uint32_t after_bytes)
{
    if (s) s->fault_after = after_bytes;
}
