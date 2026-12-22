#ifndef FLIP_STORE_H
#define FLIP_STORE_H
/*
 * flip_store.h — Storage base on simulated NOR flash.
 * Atomic record update with rollback: each logical record has two
 * physical slots (sectors); a write goes to the inactive slot with a
 * higher sequence number and a commit marker programmed last, so power
 * loss at any point leaves either the old or the new record readable,
 * never a torn one. CRC32 + version on every record. Corrupt slots are
 * skipped; both corrupt = factory fallback (caller decides).
 * This models the chip NOR semantics (1->0 program, sector erase) and
 * is the design the real HAL flash backend will follow. No real flash
 * is written by this code.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_STORE_SECTOR 4096u
#define FLIP_STORE_MAX_RECORDS 16
#define FLIP_STORE_MAX_PAYLOAD 1024

/* Flash backend: read/program/erase one sector. program() must
 * implement NOR 1->0 semantics and may reject writes crossing a
 * hardware page boundary (the HAL backend chunks at 256 B). All
 * return 0 on success, <0 on error; a program error mid-record is
 * treated exactly like power loss (old record stays readable). */
typedef struct {
    int (*read)(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len);
    int (*program)(void *ctx, uint32_t addr, const uint8_t *buf,
                   uint32_t len);
    int (*erase_sector)(void *ctx, uint32_t addr);
    void *ctx;
} flip_store_backend_t;

typedef struct {
    flip_store_backend_t backend;
    uint8_t *flash;          /* RAM-image backend state (init only) */
    uint32_t flash_size;
    uint32_t region_base;    /* user-data region start */
    uint32_t fault_after;    /* fault injection: bytes until power loss,
                                UINT32_MAX = no fault (tests only) */
} flip_store_t;

/* RAM NOR image backend (tests / simulated flash). */
int flip_store_init(flip_store_t *s, uint8_t *flash, uint32_t flash_size,
                    uint32_t region_base);
/* Caller backend (real HAL flash, fault wrappers, ...). flash_size
 * is the backend address space size used for bounds checks. */
int flip_store_init_backend(flip_store_t *s,
                            const flip_store_backend_t *backend,
                            uint32_t flash_size, uint32_t region_base);
/* HAL flash backend (flip_flash_*), page-chunked programming. */
int flip_store_init_hal(flip_store_t *s, uint32_t region_base);
/* Write payload as record id (0..15). Atomic vs power loss. 0 ok. */
int flip_store_write(flip_store_t *s, uint8_t id,
                     const uint8_t *payload, uint32_t len);
/* Read newest valid record. Returns payload len, -1 none/corrupt. */
int flip_store_read(flip_store_t *s, uint8_t id,
                    uint8_t *out, uint32_t out_cap);
/* Test hook: simulate power loss after N programmed bytes. */
void flip_store_inject_fault(flip_store_t *s, uint32_t after_bytes);
#ifdef __cplusplus
}
#endif
#endif
