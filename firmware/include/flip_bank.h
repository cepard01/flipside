#ifndef FLIP_BANK_H
#define FLIP_BANK_H
/*
 * flip_bank.h — Preset bank storage base: 128 slots of serialized
 * presets (FLIP_PRESET_SERIAL_SIZE bytes) on NOR flash.
 *
 * Layout: two halves. Each half = 1 header sector + data sectors
 * holding an append-only journal of records
 *   magic "FLBK" | u32 seq | u16 slot | u16 len | u32 crc32 | payload
 *   | commit byte 0x00 programmed last.
 * Saving appends one record (no erase); the newest valid record per
 * slot wins. When the active half fills, garbage collection copies
 * the live records to the other half and commits its header
 * (generation+1) LAST, so power loss at any point — append or GC —
 * leaves either the old or the new bank fully readable.
 * Wear: one sector-erase round per GC, spread over both halves;
 * appends erase nothing. Stats count this session's operations.
 * No real flash is written except through the caller's backend.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_store.h" /* backend type */
#include "flip_param.h" /* FLIP_PRESET_SERIAL_SIZE */
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_BANK_SLOTS 128
#define FLIP_BANK_RECORD_SIZE 792u /* 16 header + 768 payload + commit, aligned */
/* Minimum sectors per half: live set + 25% journal headroom, so a
 * full bank still appends ~32 saves between GCs instead of erasing
 * on every save. Bigger halves wear less; size to the flash budget. */
#define FLIP_BANK_MIN_HALF_SECTORS \
    (1u + (FLIP_BANK_SLOTS * FLIP_BANK_RECORD_SIZE * 5u / 4u + \
           FLIP_STORE_SECTOR - 1u) / FLIP_STORE_SECTOR)

/* App bank region (flash offsets): the tail of the app area,
 * [0x65000, 0xA5000) = 2 halves x 32 sectors. The VM region
 * [0xA5000, 0xBD000) is only 96 KiB (OTA staging inside it) and
 * cannot hold a 128-slot journal; BTIF/OTP/USR/key_mac are
 * protected and never touched. The firmware load image must end
 * before 0x65000 (app.ld ASSERT + Makefile bin-size gate).
 * UNVERIFIED on hardware: a stock-style loader rewriting the whole
 * app area would erase presets, so the packager/loader must learn
 * to preserve this region before any real flash (flash-safety.md). */
#define FLIP_BANK_REGION_BASE 0x65000u
#define FLIP_BANK_HALF_SECTORS FLIP_BANK_MIN_HALF_SECTORS

typedef struct {
    flip_store_backend_t backend;
    uint32_t region_base;
    uint32_t half_sectors;
    uint8_t active_half;
    uint32_t generation;
    uint32_t next_seq;
    uint32_t append_off;                 /* within active half data */
    uint32_t slot_off[FLIP_BANK_SLOTS];  /* record offset or UINT32_MAX */
    uint32_t slot_seq[FLIP_BANK_SLOTS];  /* seq of indexed record */
    uint32_t fault_after;                /* tests only, as flip_store */
    uint32_t stat_appends;
    uint32_t stat_gcs;
    uint32_t stat_erases;
} flip_bank_t;

/* Open (or format a blank) bank. region = 2 * half_sectors sectors.
 * Returns 0 ok, -1 bad args/geometry, -2 both halves corrupt
 * (caller decides factory reset via flip_bank_format). */
int flip_bank_init(flip_bank_t *b, const flip_store_backend_t *backend,
                   uint32_t flash_size, uint32_t region_base,
                   uint32_t half_sectors);
/* Erase both halves and start empty at generation 1. */
int flip_bank_format(flip_bank_t *b);
/* Save serialized preset (len must be FLIP_PRESET_SERIAL_SIZE).
 * Atomic vs power loss. 0 ok, <0 error/fault. */
int flip_bank_write(flip_bank_t *b, uint8_t slot,
                    const uint8_t *payload, uint32_t len);
/* Read newest valid record. Returns len, -1 empty/corrupt. */
int flip_bank_read(flip_bank_t *b, uint8_t slot,
                   uint8_t *out, uint32_t out_cap);
void flip_bank_inject_fault(flip_bank_t *b, uint32_t after_bytes);
/* HAL flash backend (flip_flash_*), page-chunked programming,
 * same backend flip_store_init_hal uses. */
int flip_bank_init_hal(flip_bank_t *b, uint32_t region_base,
                       uint32_t half_sectors);
#ifdef __cplusplus
}
#endif
#endif
