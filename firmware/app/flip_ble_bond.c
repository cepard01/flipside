/*
 * flip_ble_bond.c — BLE bonding persistence in journal slot
 * 124. See flip_ble_bond.h for layout and honest scope.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_bond.h"
#include "flip_ble_crypto.h" /* flip_ble_ah for RPA resolution */
#include <string.h>

#define HDR_SIZE 32u  /* magic..local identity, padded */
#define ENTRY_SIZE 112u
#define CRC_OFF (HDR_SIZE + FLIP_BLE_BOND_MAX * ENTRY_SIZE)

_Static_assert(CRC_OFF + 4u <= FLIP_BLE_BOND_RECORD_SIZE,
               "bond record must fit the journal payload");
_Static_assert(FLIP_BLE_BOND_SLOT < FLIP_BANK_SLOTS,
               "bond slot inside the bank");

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

void flip_ble_bond_store_init(flip_ble_bond_store_t *store)
{
    if (store != NULL)
        memset(store, 0, sizeof(*store));
}

static void entry_serialize(const flip_ble_bond_entry_t *e,
                            uint8_t *o)
{
    memset(o, 0, ENTRY_SIZE);
    o[0] = e->flags;
    o[1] = e->enc_key_size;
    o[2] = e->identity.random ? 1u : 0u;
    memcpy(o + 3, e->identity.bytes, 6);
    memcpy(o + 9, e->ltk, 16);
    put16(o + 25, e->ediv);
    memcpy(o + 27, e->rand, 8);
    memcpy(o + 35, e->peer_ltk, 16);
    put16(o + 51, e->peer_ediv);
    memcpy(o + 53, e->peer_rand, 8);
    memcpy(o + 61, e->peer_irk, 16);
    memcpy(o + 77, e->peer_csrk, 16);
    memcpy(o + 93, e->local_csrk, 16);
    put32(o + 108, e->last_used);
}

void flip_ble_bond_serialize(const flip_ble_bond_store_t *store,
                             uint8_t out[FLIP_BLE_BOND_RECORD_SIZE])
{
    memset(out, 0, FLIP_BLE_BOND_RECORD_SIZE);
    if (store == NULL)
        return;
    memcpy(out, "FLBD", 4);
    out[4] = 1; /* version */
    out[5] = store->count <= FLIP_BLE_BOND_MAX
                 ? store->count : FLIP_BLE_BOND_MAX;
    out[6] = store->have_local_irk ? 1u : 0u;
    memcpy(out + 8, store->local_irk, 16);
    out[24] = store->local_identity.random ? 1u : 0u;
    memcpy(out + 25, store->local_identity.bytes, 6);
    for (uint8_t i = 0; i < out[5]; i++) {
        uint8_t *o = out + HDR_SIZE + i * ENTRY_SIZE;
        const flip_ble_bond_entry_t *e = &store->entries[i];
        entry_serialize(e, o);
    }
    put32(out + CRC_OFF, flip_crc32(out, CRC_OFF));
}

static bool entry_parse(flip_ble_bond_entry_t *e, const uint8_t *o)
{
    memset(e, 0, sizeof(*e));
    e->flags = o[0];
    e->enc_key_size = o[1];
    if (e->enc_key_size < 7u || e->enc_key_size > 16u)
        return false;
    if (o[2] > 1u)
        return false;
    e->identity.random = o[2] != 0u;
    memcpy(e->identity.bytes, o + 3, 6);
    memcpy(e->ltk, o + 9, 16);
    e->ediv = get16(o + 25);
    memcpy(e->rand, o + 27, 8);
    memcpy(e->peer_ltk, o + 35, 16);
    e->peer_ediv = get16(o + 51);
    memcpy(e->peer_rand, o + 53, 8);
    memcpy(e->peer_irk, o + 61, 16);
    memcpy(e->peer_csrk, o + 77, 16);
    memcpy(e->local_csrk, o + 93, 16);
    e->last_used = get32(o + 108);
    return true;
}

bool flip_ble_bond_parse(flip_ble_bond_store_t *store,
                         const uint8_t in[FLIP_BLE_BOND_RECORD_SIZE])
{
    if (store == NULL || in == NULL)
        return false;
    flip_ble_bond_store_init(store);
    if (memcmp(in, "FLBD", 4) != 0 || in[4] != 1u)
        return false;
    if (in[5] > FLIP_BLE_BOND_MAX || in[6] > 1u || in[24] > 1u)
        return false;
    if (flip_crc32(in, CRC_OFF) != get32(in + CRC_OFF))
        return false;
    store->have_local_irk = in[6] != 0u;
    memcpy(store->local_irk, in + 8, 16);
    store->local_identity.random = in[24] != 0u;
    memcpy(store->local_identity.bytes, in + 25, 6);
    store->count = in[5];
    for (uint8_t i = 0; i < store->count; i++) {
        if (!entry_parse(&store->entries[i],
                         in + HDR_SIZE + i * ENTRY_SIZE)) {
            flip_ble_bond_store_init(store);
            return false;
        }
        if (store->entries[i].last_used >= store->next_counter)
            store->next_counter = store->entries[i].last_used + 1u;
        for (uint8_t j = 0; j < i; j++) {
            const flip_ble_bond_entry_t *a = &store->entries[i];
            const flip_ble_bond_entry_t *b = &store->entries[j];
            if (a->identity.random == b->identity.random
                && memcmp(a->identity.bytes, b->identity.bytes,
                          6) == 0) {
                flip_ble_bond_store_init(store);
                return false; /* duplicate identity: corrupt */
            }
        }
    }
    return true;
}

int flip_ble_bond_load(flip_ble_bond_store_t *store,
                       flip_bank_t *bank,
                       uint8_t scratch[FLIP_BLE_BOND_RECORD_SIZE])
{
    if (store == NULL || bank == NULL || scratch == NULL)
        return -1;
    flip_ble_bond_store_init(store);
    if (flip_bank_read(bank, FLIP_BLE_BOND_SLOT, scratch,
                       FLIP_BLE_BOND_RECORD_SIZE)
        != (int)FLIP_BLE_BOND_RECORD_SIZE)
        return 1; /* absent: pair again */
    return flip_ble_bond_parse(store, scratch) ? 0 : 1;
}

int flip_ble_bond_save(const flip_ble_bond_store_t *store,
                       flip_bank_t *bank,
                       uint8_t scratch[FLIP_BLE_BOND_RECORD_SIZE])
{
    if (store == NULL || bank == NULL || scratch == NULL)
        return -1;
    flip_ble_bond_serialize(store, scratch);
    return flip_bank_write(bank, FLIP_BLE_BOND_SLOT, scratch,
                           FLIP_BLE_BOND_RECORD_SIZE);
}

static bool same_identity(const flip_ble_addr_t *a,
                          const flip_ble_addr_t *b)
{
    return a->random == b->random
        && memcmp(a->bytes, b->bytes, 6) == 0;
}

flip_ble_bond_entry_t *flip_ble_bond_find(
    flip_ble_bond_store_t *store, const flip_ble_addr_t *identity)
{
    if (store == NULL || identity == NULL)
        return NULL;
    for (uint8_t i = 0; i < store->count; i++)
        if (same_identity(&store->entries[i].identity, identity))
            return &store->entries[i];
    return NULL;
}

void flip_ble_bond_touch(flip_ble_bond_store_t *store,
                         flip_ble_bond_entry_t *entry)
{
    if (store != NULL && entry != NULL)
        entry->last_used = store->next_counter++;
}

flip_ble_bond_entry_t *flip_ble_bond_upsert(
    flip_ble_bond_store_t *store,
    const flip_ble_bond_entry_t *entry)
{
    if (store == NULL || entry == NULL)
        return NULL;
    flip_ble_bond_entry_t *slot = flip_ble_bond_find(
        store, &entry->identity);
    if (slot == NULL) {
        if (store->count < FLIP_BLE_BOND_MAX) {
            slot = &store->entries[store->count++];
            memset(slot, 0, sizeof(*slot));
        } else {
            slot = &store->entries[0];
            for (uint8_t i = 1; i < store->count; i++)
                if (store->entries[i].last_used < slot->last_used)
                    slot = &store->entries[i];
            memset(slot, 0, sizeof(*slot)); /* evict LRU */
        }
        *slot = *entry;
    } else {
        /* Merge: fields not flagged in the update keep their
         * stored values (partial key distribution). */
        uint8_t f = entry->flags;
        slot->flags = (uint8_t)(slot->flags | f);
        if (entry->enc_key_size >= 7u
            && entry->enc_key_size <= 16u)
            slot->enc_key_size = entry->enc_key_size;
        if ((f & FLIP_BLE_BOND_HAS_LTK) != 0u) {
            memcpy(slot->ltk, entry->ltk, 16);
            slot->ediv = entry->ediv;
            memcpy(slot->rand, entry->rand, 8);
        }
        if ((f & FLIP_BLE_BOND_HAS_PEER_LTK) != 0u) {
            memcpy(slot->peer_ltk, entry->peer_ltk, 16);
            slot->peer_ediv = entry->peer_ediv;
            memcpy(slot->peer_rand, entry->peer_rand, 8);
        }
        if ((f & FLIP_BLE_BOND_HAS_IRK) != 0u)
            memcpy(slot->peer_irk, entry->peer_irk, 16);
        if ((f & FLIP_BLE_BOND_HAS_CSRK) != 0u)
            memcpy(slot->peer_csrk, entry->peer_csrk, 16);
        if ((f & FLIP_BLE_BOND_HAS_LOCAL_CSRK) != 0u)
            memcpy(slot->local_csrk, entry->local_csrk, 16);
    }
    if (slot->enc_key_size < 7u || slot->enc_key_size > 16u)
        slot->enc_key_size = 16;
    flip_ble_bond_touch(store, slot);
    return slot;
}

flip_ble_bond_entry_t *flip_ble_bond_find_ediv(
    flip_ble_bond_store_t *store, uint16_t ediv,
    const uint8_t rand[8])
{
    if (store == NULL || rand == NULL)
        return NULL;
    static const uint8_t zero8[8] = { 0 };
    if (ediv == 0u && memcmp(rand, zero8, 8) == 0)
        return NULL; /* STK/SC case: not a legacy lookup */
    for (uint8_t i = 0; i < store->count; i++) {
        flip_ble_bond_entry_t *e = &store->entries[i];
        if ((e->flags & FLIP_BLE_BOND_HAS_LTK) != 0u
            && (e->flags & FLIP_BLE_BOND_SC) == 0u
            && e->ediv == ediv
            && memcmp(e->rand, rand, 8) == 0)
            return e;
    }
    return NULL;
}

flip_ble_bond_entry_t *flip_ble_bond_resolve_rpa(
    flip_ble_bond_store_t *store, const flip_ble_addr_t *rpa)
{
    if (store == NULL || rpa == NULL || !rpa->random)
        return NULL;
    /* RPA wire order: hash in bytes[0..2], prand in [3..5]
     * with the two most significant bits 01. */
    if ((rpa->bytes[5] & 0xC0u) != 0x40u)
        return NULL;
    for (uint8_t i = 0; i < store->count; i++) {
        flip_ble_bond_entry_t *e = &store->entries[i];
        if ((e->flags & FLIP_BLE_BOND_HAS_IRK) == 0u)
            continue;
        uint8_t hash[3];
        flip_ble_ah(e->peer_irk, rpa->bytes + 3, hash);
        if (memcmp(hash, rpa->bytes, 3) == 0)
            return e;
    }
    return NULL;
}

bool flip_ble_bond_remove(flip_ble_bond_store_t *store,
                          const flip_ble_addr_t *identity)
{
    flip_ble_bond_entry_t *e = flip_ble_bond_find(store, identity);
    if (e == NULL)
        return false;
    uint8_t idx = (uint8_t)(e - store->entries);
    for (uint8_t i = idx; i + 1u < store->count; i++)
        store->entries[i] = store->entries[i + 1u];
    store->count--;
    memset(&store->entries[store->count], 0,
           sizeof(store->entries[0]));
    return true;
}

void flip_ble_bond_clear(flip_ble_bond_store_t *store)
{
    if (store == NULL)
        return;
    /* Keep the local IRK/identity: clearing bonds must not
     * rotate our own identity keys. */
    uint8_t irk[16];
    flip_ble_addr_t identity = store->local_identity;
    bool have = store->have_local_irk;
    memcpy(irk, store->local_irk, 16);
    flip_ble_bond_store_init(store);
    store->have_local_irk = have;
    memcpy(store->local_irk, irk, 16);
    store->local_identity = identity;
}
