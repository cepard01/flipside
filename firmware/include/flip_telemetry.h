#ifndef FLIP_TELEMETRY_H
#define FLIP_TELEMETRY_H
/*
 * flip_telemetry.h — USB debug/telemetry protocol (block J).
 *
 * Read-only observability over the existing editor transport
 * (USB-MIDI SysEx carrying flip_proto frames, 7-bit packed; the
 * same frames work over BLE-MIDI/UART). There is deliberately NO
 * write command: no memory write, no register write, no flash
 * access, no reset. Memory reads are confined to an allowlist of
 * regions and register reads to a curated table of registers
 * whose read has no known side effect (FIFO buffers, clear-on-
 * read latches and mailboxes are excluded by design; see
 * docs/telemetry.md).
 *
 * Contents: a bounded log ring (structured entries, no strings
 * in firmware), a fixed counter set (some merged live from the
 * USB-MIDI/UAC stats), region/register enumeration, chunked
 * RAM dump, and the last fault record (imported at boot from
 * the HAL .noinit crash record on chip).
 *
 * No heap, no unbounded work: every handler is O(payload).
 * flip_tlm_counter_add() is ISR-safe (single-word add);
 * flip_tlm_log() is main-loop only (single writer assumed).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_proto.h"
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_TLM_VERSION 1u
#define FLIP_TLM_LOG_CAP 64u          /* entries in the ring */
#define FLIP_TLM_MEM_CHUNK_MAX 128u   /* bytes per MEM_READ (fits the 144 B USB reply cap) */
#define FLIP_TLM_REGION_MAX 8u
#define FLIP_TLM_REG_NAME_LEN 12u

/* Log levels (wire values, append-only). */
enum {
    FLIP_TLM_DEBUG = 0, FLIP_TLM_INFO, FLIP_TLM_WARN,
    FLIP_TLM_ERROR, FLIP_TLM_FAULT
};
/* Log event codes (wire values, append-only; the host tool
 * tools/flip_telemetry.py mirrors the names). */
enum {
    FLIP_TLM_EV_BOOT = 1,        /* arg: preset bank open (0/1) */
    FLIP_TLM_EV_PRESET_LOAD,     /* arg: slot */
    FLIP_TLM_EV_BANK_UNAVAILABLE,
    FLIP_TLM_EV_FAULT_IMPORTED,  /* arg: crash count */
    FLIP_TLM_EV_USB_STATE,       /* arg: flip_usb_state_t */
    FLIP_TLM_EV_POWER_STATE,     /* arg: flip_power_state_t */
    FLIP_TLM_EV_EDITOR_ERROR,    /* arg: rejected cmd */
    FLIP_TLM_EV_USER = 0x4000    /* tests / future local events */
};
/* Counter ids (wire values, append-only). */
enum {
    FLIP_TLM_CTR_BOOTS = 0,
    FLIP_TLM_CTR_AUDIO_BLOCKS,
    FLIP_TLM_CTR_AUDIO_FRAMES,
    FLIP_TLM_CTR_PRESET_LOADS,
    FLIP_TLM_CTR_EDITOR_CMDS,
    FLIP_TLM_CTR_EDITOR_ERRORS,
    FLIP_TLM_CTR_TLM_REQUESTS,
    FLIP_TLM_CTR_TLM_REJECTED,
    FLIP_TLM_CTR_LOG_DROPPED,     /* mirror of the ring counter */
    FLIP_TLM_CTR_FAULTS,          /* imported crash count */
    FLIP_TLM_CTR_USB_MIDI_RX,     /* merged: flip_usb_midi_stats */
    FLIP_TLM_CTR_USB_MIDI_TX,
    FLIP_TLM_CTR_USB_SYSEX_BAD,
    FLIP_TLM_CTR_UAC_CAP_UNDERRUN,/* merged: flip_usb_audio_stats */
    FLIP_TLM_CTR_UAC_PLAY_OVERRUN,
    FLIP_TLM_CTR_UPTIME_MS,       /* computed at snapshot */
    FLIP_TLM_CTR_COUNT
};
/* Region kinds (wire values). */
enum {
    FLIP_TLM_REGION_RAM = 1, FLIP_TLM_REGION_XIP,
    FLIP_TLM_REGION_NOINIT, FLIP_TLM_REGION_STACK
};
/* Protocol error codes: FLIP_CMD_ERROR payload [cmd, code]. */
enum {
    FLIP_TLM_ERR_BAD_LEN = 1, FLIP_TLM_ERR_BAD_ARG,
    FLIP_TLM_ERR_NOT_ALLOWED,   /* outside allowlist / crosses end */
    FLIP_TLM_ERR_UNAVAILABLE,   /* no backing on this platform */
    FLIP_TLM_ERR_UNKNOWN_CMD
};

typedef struct {
    uint32_t seq;      /* monotonic from 1, never reused */
    uint32_t ms;       /* clock at log time (wraps like HAL ms) */
    uint8_t level;
    uint16_t code;
    int32_t arg;
} flip_tlm_log_entry_t;

typedef struct {
    bool valid;
    uint32_t count;    /* total faults recorded (crash count) */
    uint32_t vec;      /* fatal vector index */
    uint32_t rets;     /* interrupted return address */
    uint32_t psr, icfg, usp, ssp, sp;
    uint32_t regs[16]; /* r0..r15 at fault */
    uint32_t uptime_ms;/* clock when imported/captured */
    uint8_t preset_slot;
} flip_tlm_fault_t;

typedef struct {
    uint32_t base, size;
    uint8_t kind;      /* FLIP_TLM_REGION_* */
} flip_tlm_region_info_t;

typedef struct {
    uint32_t addr;
    uint8_t width;     /* 1, 2 or 4 bytes */
    char name[FLIP_TLM_REG_NAME_LEN + 1u];
} flip_tlm_reg_info_t;

/* Reset log/counters/fault and (on chip) install the default
 * SRAM/XIP region allowlist. Registered host regions/backings
 * are cleared too: re-register after init. */
void flip_tlm_init(void);
/* Clock source for log timestamps/uptime (flip_hal_ms in the
 * app). NULL clock reads 0. */
void flip_tlm_set_clock(uint32_t (*ms_fn)(void));
uint32_t flip_tlm_now_ms(void);

void flip_tlm_log(uint8_t level, uint16_t code, int32_t arg);
void flip_tlm_log_at(uint32_t ms, uint8_t level, uint16_t code,
                     int32_t arg);
uint32_t flip_tlm_log_next_seq(void);  /* seq the next entry gets */
uint32_t flip_tlm_log_dropped(void);   /* entries overwritten */
uint16_t flip_tlm_log_count(void);     /* entries currently held */
/* Copy up to max entries with seq >= since_seq (oldest first;
 * since_seq 0 = oldest held). Returns entries copied. A gap
 * between since_seq and the first returned seq means entries
 * were overwritten (see dropped). */
uint16_t flip_tlm_log_read(uint32_t since_seq,
                           flip_tlm_log_entry_t *out, uint16_t max);

void flip_tlm_counter_add(uint8_t id, uint32_t delta);
uint32_t flip_tlm_counter_get(uint8_t id); /* merged/computed too */

void flip_tlm_fault_capture(const flip_tlm_fault_t *fault);
const flip_tlm_fault_t *flip_tlm_fault(void);

/* Host/test backing: expose a buffer as a readable region at a
 * synthetic address. Rejects wrap, empty and overlapping
 * regions. On chip the defaults from flip_tlm_init apply and
 * host_ptr must be NULL (reads go to the real address). */
int flip_tlm_register_region(uint32_t base, uint32_t size,
                             uint8_t kind, const uint8_t *host_ptr);
uint8_t flip_tlm_region_count(void);
bool flip_tlm_region_info(uint8_t idx, flip_tlm_region_info_t *out);
/* Read len bytes at addr into dst. 0 ok; <0 = -(error code).
 * The whole range must lie inside ONE allowlisted region. */
int flip_tlm_mem_read(uint32_t addr, uint8_t *dst, uint16_t len);

uint8_t flip_tlm_reg_count(void);
bool flip_tlm_reg_info(uint8_t idx, flip_tlm_reg_info_t *out);
/* Host/test backing for one curated register address. */
int flip_tlm_reg_set_backing(uint32_t addr, const uint8_t *host_ptr);
/* Read one curated register by exact address. 0 ok (width and
 * zero-extended value set); <0 = -(error code). Any address not
 * in the curated table is NOT_ALLOWED, even inside a region. */
int flip_tlm_reg_read(uint32_t addr, uint8_t *width, uint32_t *value);

/* Protocol handler for FLIP_CMD_TLM_* (0x60..0x67), same
 * contract as flip_app_editor_handle: writes the response
 * payload, sets *resp_cmd (RESPONSE/ERROR), returns payload
 * length or -1 on NULL/undersized output. Wire formats are
 * documented in docs/telemetry.md. */
int flip_tlm_handle(const flip_proto_msg_t *msg, uint8_t *resp_cmd,
                    uint8_t *out, uint32_t out_cap);

#ifdef __cplusplus
}
#endif
#endif
