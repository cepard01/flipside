#ifndef FLIP_BLE_BOND_H
#define FLIP_BLE_BOND_H
/*
 * flip_ble_bond.h — BLE bonding persistence (LTK/IRK/CSRK)
 * in one journal slot of the preset bank.
 *
 * Slot allocation: presets 0..79, NAM model A/B 80..91, spare 92..122,
 * user IR 123, BLE bonds
 * 124, footswitch 125, global EQ 126, setlist 127. The bond
 * record is deliberately NOT part of editor backup/restore:
 * key material never leaves the device through the editor
 * protocol.
 *
 * Record format inside the fixed 768-byte journal payload:
 *   "FLBD" | ver=1 | count | local_flags | reserved
 *   | local IRK[16] | local identity (type + addr[6])
 *   | 6 entries x 112 bytes | crc32 (over all before it)
 *   | zeros
 * Entry: flags | enc_key_size | identity type+addr[6] |
 *   LTK[16] | EDIV u16 LE | Rand[8] | peer LTK[16] |
 *   peer EDIV | peer Rand[8] | peer IRK[16] | peer CSRK[16] |
 *   local CSRK[16] | last-used counter u32 LE | reserved.
 * LTK is the key the peer uses to start encryption with us
 * (legacy: the LTK we distributed, identified by EDIV/Rand;
 * Secure Connections: the derived LTK, EDIV/Rand zero).
 * Peer LTK is the key we use as central (legacy distribution
 * from the peer). All keys wire order, as in SMP PDUs.
 *
 * Atomicity and wear are the journal's: saving appends one
 * record, power loss leaves old or new, never torn. A
 * corrupt/absent record loads as an empty store (pair again),
 * never as invented keys. Capacity is 6 bonds; upserting a
 * seventh evicts the least recently used. No heap; the
 * 768-byte record scratch is caller-provided so no function
 * here needs it on the stack.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_ble_stack.h"
#include "flip_bank.h"
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_BLE_BOND_SLOT 124u
#define FLIP_BLE_BOND_MAX 6u
#define FLIP_BLE_BOND_RECORD_SIZE FLIP_PRESET_SERIAL_SIZE

enum {
    FLIP_BLE_BOND_HAS_LTK = 0x01,      /* LTK/EDIV/Rand valid */
    FLIP_BLE_BOND_HAS_PEER_LTK = 0x02, /* peer LTK valid */
    FLIP_BLE_BOND_HAS_IRK = 0x04,      /* peer IRK valid */
    FLIP_BLE_BOND_HAS_CSRK = 0x08,     /* peer CSRK valid */
    FLIP_BLE_BOND_HAS_LOCAL_CSRK = 0x10,
    FLIP_BLE_BOND_SC = 0x20,           /* Secure Connections */
    FLIP_BLE_BOND_AUTHENTICATED = 0x40 /* MITM pairing */
};

typedef struct {
    uint8_t flags;
    uint8_t enc_key_size; /* 7..16 */
    flip_ble_addr_t identity;
    uint8_t ltk[16];
    uint16_t ediv;
    uint8_t rand[8];
    uint8_t peer_ltk[16];
    uint16_t peer_ediv;
    uint8_t peer_rand[8];
    uint8_t peer_irk[16];
    uint8_t peer_csrk[16];
    uint8_t local_csrk[16];
    uint32_t last_used; /* store counter at last upsert/use */
} flip_ble_bond_entry_t;

typedef struct {
    flip_ble_bond_entry_t entries[FLIP_BLE_BOND_MAX];
    uint8_t count;
    uint32_t next_counter;
    bool have_local_irk;
    uint8_t local_irk[16];
    flip_ble_addr_t local_identity;
} flip_ble_bond_store_t;

void flip_ble_bond_store_init(flip_ble_bond_store_t *store);

/* Serialize/parse the 768-byte journal payload. Parse
 * validates magic, version, count, key sizes, identity
 * types, duplicate identities and CRC; false leaves the
 * store empty. */
void flip_ble_bond_serialize(const flip_ble_bond_store_t *store,
                             uint8_t out[FLIP_BLE_BOND_RECORD_SIZE]);
bool flip_ble_bond_parse(flip_ble_bond_store_t *store,
                         const uint8_t in[FLIP_BLE_BOND_RECORD_SIZE]);

/* Load/save through the bank journal (slot 124). Load
 * returns 0 when a valid record was read, 1 when absent or
 * corrupt (store empty, pair again), <0 on bad args. Save
 * returns the bank result (0 ok). scratch is 768 bytes. */
int flip_ble_bond_load(flip_ble_bond_store_t *store,
                       flip_bank_t *bank,
                       uint8_t scratch[FLIP_BLE_BOND_RECORD_SIZE]);
int flip_ble_bond_save(const flip_ble_bond_store_t *store,
                       flip_bank_t *bank,
                       uint8_t scratch[FLIP_BLE_BOND_RECORD_SIZE]);

/* Insert or replace the bond for entry->identity (matched on
 * address + type), refreshing its last-used counter and
 * evicting the least recently used bond when full. Fields
 * whose HAS_* flag is clear in the new entry keep their old
 * values on replace, so partial key distribution updates
 * merge instead of erasing. Returns the stored entry. */
flip_ble_bond_entry_t *flip_ble_bond_upsert(
    flip_ble_bond_store_t *store,
    const flip_ble_bond_entry_t *entry);
flip_ble_bond_entry_t *flip_ble_bond_find(
    flip_ble_bond_store_t *store, const flip_ble_addr_t *identity);
/* Legacy reconnect lookup: the bond whose distributed LTK is
 * identified by this EDIV/Rand (LL_ENC_REQ). NULL when none;
 * an all-zero EDIV/Rand never matches a legacy bond. */
flip_ble_bond_entry_t *flip_ble_bond_find_ediv(
    flip_ble_bond_store_t *store, uint16_t ediv,
    const uint8_t rand[8]);
/* Resolve a resolvable private address against stored peer
 * IRKs (ah hash). NULL when no bond resolves it. */
flip_ble_bond_entry_t *flip_ble_bond_resolve_rpa(
    flip_ble_bond_store_t *store, const flip_ble_addr_t *rpa);
bool flip_ble_bond_remove(flip_ble_bond_store_t *store,
                          const flip_ble_addr_t *identity);
void flip_ble_bond_clear(flip_ble_bond_store_t *store);
/* Mark a bond used now (LRU refresh without rewriting keys). */
void flip_ble_bond_touch(flip_ble_bond_store_t *store,
                         flip_ble_bond_entry_t *entry);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BLE_BOND_H */
