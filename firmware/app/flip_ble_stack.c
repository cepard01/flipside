/*
 * flip_ble_stack.c — portable BLE LL / L2CAP / SMP layer
 * (see flip_ble_stack.h for scope: no radio, no LL scheduling,
 * no encryption engine, crypto only via caller callbacks).
 *
 * Original implementation from the public specification facts:
 * PDU formats and field ranges (Vol. 6 Part B), L2CAP fixed
 * channels and LE signaling (Vol. 3 Part A), SMP opcodes,
 * feature exchange and legacy pairing procedure (Vol. 3
 * Part H).
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_stack.h"
#include <stddef.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}
static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

/* ================= connection parameters ================= */

bool flip_ble_conn_params_valid(const flip_ble_conn_params_t *p)
{
    if (p == NULL)
        return false;
    if (p->interval < 6u || p->interval > 3200u)
        return false;
    if (p->latency > 499u)
        return false;
    if (p->timeout < 10u || p->timeout > 3200u)
        return false;
    /* Timeout (10 ms units) must exceed (1+latency)*interval*2
     * (interval in 1.25 ms units): timeout*10 > (1+lat)*int*2.5
     * i.e. timeout*4 > (1+lat)*interval. */
    return (uint32_t)p->timeout * 4u
        > (uint32_t)(1u + p->latency) * (uint32_t)p->interval;
}

bool flip_ble_conn_param_range_valid(
    const flip_ble_conn_param_range_t *r)
{
    if (r == NULL)
        return false;
    if (r->interval_min < 6u || r->interval_max > 3200u
        || r->interval_min > r->interval_max)
        return false;
    if (r->latency > 499u)
        return false;
    if (r->timeout < 10u || r->timeout > 3200u)
        return false;
    /* The timeout rule must hold even at the longest interval
     * the central may pick from the range. */
    return (uint32_t)r->timeout * 4u
        > (uint32_t)(1u + r->latency) * (uint32_t)r->interval_max;
}

/* ================= CRC-24 and whitening ================= */

uint32_t flip_ble_crc24(const uint8_t *data, uint16_t len,
                        uint32_t init)
{
    uint32_t crc = init & 0xFFFFFFu;
    if (data == NULL)
        return crc;
    for (uint16_t i = 0; i < len; i++) {
        uint8_t byte = data[i];
        for (int bit = 0; bit < 8; bit++) {
            /* Data enters LSB first; the register shifts left
             * and the polynomial x^24+x^10+x^9+x^6+x^4+x^3+x+1
             * (lower terms 0x00065B) is XORed in whenever the
             * bit leaving the top differs from the data bit. */
            uint32_t fb = ((crc >> 23) & 1u)
                ^ (uint32_t)(byte & 1u);
            crc = (crc << 1) & 0xFFFFFFu;
            if (fb != 0u)
                crc ^= 0x00065Bu;
            byte = (uint8_t)(byte >> 1);
        }
    }
    return crc;
}

int flip_ble_crc24_append(const uint8_t *pdu, uint16_t len,
                          uint32_t init, uint8_t *out, uint16_t cap)
{
    if (pdu == NULL || out == NULL)
        return FLIP_BLE_ERR_ARG;
    if (cap < (uint16_t)(len + 3u))
        return FLIP_BLE_ERR_TOO_LONG;
    uint32_t crc = flip_ble_crc24(pdu, len, init);
    memmove(out, pdu, len);
    out[len] = (uint8_t)(crc >> 16); /* MSB octet first */
    out[len + 1u] = (uint8_t)(crc >> 8);
    out[len + 2u] = (uint8_t)crc;
    return (int)(len + 3u);
}

bool flip_ble_crc24_verify(const uint8_t *pdu_with_crc,
                           uint16_t len, uint32_t init)
{
    if (pdu_with_crc == NULL || len < 3u)
        return false;
    uint32_t want = flip_ble_crc24(pdu_with_crc,
                                   (uint16_t)(len - 3u), init);
    uint32_t got = ((uint32_t)pdu_with_crc[len - 3u] << 16)
        | ((uint32_t)pdu_with_crc[len - 2u] << 8)
        | (uint32_t)pdu_with_crc[len - 1u];
    return want == got;
}

/* Whitening LFSR state (see flip_ble_whiten). One step
 * returns the next whitening octet. */
static uint8_t whiten_next(uint8_t *lfsr)
{
    uint8_t out = 0;
    for (int bit = 0; bit < 8; bit++) {
        uint8_t out_bit = (uint8_t)(*lfsr & 1u);
        if (out_bit != 0u)
            out = (uint8_t)(out | (uint8_t)(1u << bit));
        *lfsr = (uint8_t)(*lfsr >> 1);
        if (out_bit != 0u)
            *lfsr = (uint8_t)(*lfsr ^ 0x44u);
    }
    return out;
}

int flip_ble_whiten(uint8_t *data, uint16_t len, uint8_t channel)
{
    if (data == NULL || channel > 39u)
        return FLIP_BLE_ERR_ARG;
    /* 7-bit LFSR, polynomial x^7+x^4+1. Register positions
     * 0..6: position 0 starts at 1, positions 1..6 hold the
     * channel index MSB..LSB. Each step outputs position 6,
     * shifts every position one place up (6 wraps to 0) and
     * XORs the output into the new position 4. Stored here
     * with position 0 as bit 6 and position 6 as bit 0, so
     * the seed is 0x40|channel, the output is bit 0, the
     * shift is rightward and the feedback mask is bits 6+2. */
    uint8_t lfsr = (uint8_t)(0x40u | channel);
    for (uint16_t i = 0; i < len; i++)
        data[i] = (uint8_t)(data[i] ^ whiten_next(&lfsr));
    return FLIP_BLE_OK;
}

uint8_t flip_ble_preamble(uint32_t access_address)
{
    return (access_address & 1u) != 0u ? 0x55u : 0xAAu;
}

int flip_ble_air_encode(uint32_t access_address, uint32_t crc_init,
                        uint8_t channel, const uint8_t *pdu,
                        uint16_t pdu_len, uint8_t *out,
                        uint16_t cap)
{
    if (pdu == NULL || out == NULL || channel > 39u)
        return FLIP_BLE_ERR_ARG;
    if (cap < (uint16_t)(pdu_len + 8u)) /* preamble+AA+CRC */
        return FLIP_BLE_ERR_TOO_LONG;
    out[0] = flip_ble_preamble(access_address);
    for (int i = 0; i < 4; i++)
        out[1 + i] = (uint8_t)(access_address >> (8 * i));
    int n = flip_ble_crc24_append(pdu, pdu_len, crc_init, out + 5,
                                  (uint16_t)(cap - 5u));
    if (n < 0)
        return n;
    (void)flip_ble_whiten(out + 5, (uint16_t)n, channel);
    return (int)(5 + n);
}

int flip_ble_air_decode(uint32_t access_address, uint32_t crc_init,
                        uint8_t channel, const uint8_t *air,
                        uint16_t air_len, uint8_t *out,
                        uint16_t cap)
{
    if (air == NULL || out == NULL || channel > 39u)
        return FLIP_BLE_ERR_ARG;
    if (air_len < 8u) /* preamble + AA + CRC, empty PDU */
        return FLIP_BLE_ERR_MALFORMED;
    if (air[0] != flip_ble_preamble(access_address))
        return FLIP_BLE_ERR_MALFORMED;
    for (int i = 0; i < 4; i++) {
        if (air[1 + i] != (uint8_t)(access_address >> (8 * i)))
            return FLIP_BLE_ERR_MALFORMED;
    }
    uint16_t body = (uint16_t)(air_len - 5u); /* PDU + CRC */
    if (cap < (uint16_t)(body - 3u))
        return FLIP_BLE_ERR_TOO_LONG;
    /* Stream-de-whiten: store the PDU octets, keep the CRC
     * octets aside, then verify. No staging buffer needed,
     * so cap only has to hold the PDU itself. */
    uint8_t lfsr = (uint8_t)(0x40u | channel);
    uint8_t crc_bytes[3];
    for (uint16_t i = 0; i < body; i++) {
        uint8_t byte = (uint8_t)(air[5u + i]
                                 ^ whiten_next(&lfsr));
        if (i < (uint16_t)(body - 3u))
            out[i] = byte;
        else
            crc_bytes[i - (uint16_t)(body - 3u)] = byte;
    }
    uint32_t want = flip_ble_crc24(out, (uint16_t)(body - 3u),
                                   crc_init);
    uint32_t got = ((uint32_t)crc_bytes[0] << 16)
        | ((uint32_t)crc_bytes[1] << 8) | (uint32_t)crc_bytes[2];
    if (want != got)
        return FLIP_BLE_ERR_CRC;
    return (int)(body - 3u);
}

/* ================= advertising PDUs ================= */

/* Payload length rules per type; -1 = invalid type. min/max
 * bound the payload (address + data). */
static bool adv_payload_len_ok(uint8_t type, uint8_t len)
{
    switch (type) {
    case FLIP_BLE_ADV_IND:
    case FLIP_BLE_ADV_NONCONN_IND:
    case FLIP_BLE_ADV_SCAN_IND:
    case FLIP_BLE_SCAN_RSP:
        return len >= 6u && len <= FLIP_BLE_ADV_PAYLOAD_MAX;
    case FLIP_BLE_ADV_DIRECT_IND:
    case FLIP_BLE_SCAN_REQ:
        return len == 12u;
    case FLIP_BLE_CONNECT_IND:
        return len == 34u;
    default:
        return false;
    }
}

int flip_ble_adv_encode(uint8_t type, bool tx_add, bool rx_add,
                        const uint8_t *payload, uint8_t payload_len,
                        uint8_t *out, uint16_t cap)
{
    if (payload == NULL || out == NULL)
        return FLIP_BLE_ERR_ARG;
    if (!adv_payload_len_ok(type, payload_len))
        return FLIP_BLE_ERR_MALFORMED;
    if (cap < (uint16_t)(payload_len + 2u))
        return FLIP_BLE_ERR_TOO_LONG;
    out[0] = (uint8_t)(type | (tx_add ? 0x40u : 0u)
                       | (rx_add ? 0x80u : 0u));
    out[1] = payload_len;
    memcpy(out + 2, payload, payload_len);
    return (int)(payload_len + 2u);
}

int flip_ble_adv_decode(const uint8_t *pdu, uint16_t len,
                        flip_ble_adv_pdu_t *out)
{
    if (pdu == NULL || out == NULL)
        return FLIP_BLE_ERR_ARG;
    if (len < 2u)
        return FLIP_BLE_ERR_MALFORMED;
    uint8_t type = (uint8_t)(pdu[0] & 0x0Fu);
    uint8_t payload_len = pdu[1];
    if (!adv_payload_len_ok(type, payload_len))
        return FLIP_BLE_ERR_MALFORMED;
    if (len != (uint16_t)(payload_len + 2u))
        return FLIP_BLE_ERR_MALFORMED;
    memset(out, 0, sizeof(*out));
    out->type = type;
    out->ch_sel = (pdu[0] & 0x20u) != 0u;
    out->tx_add = (pdu[0] & 0x40u) != 0u;
    out->rx_add = (pdu[0] & 0x80u) != 0u;
    out->payload_len = payload_len;
    memcpy(out->payload, pdu + 2, payload_len);
    return FLIP_BLE_OK;
}

bool flip_ble_ad_data_valid(const uint8_t *ad, uint8_t len)
{
    if (len == 0u)
        return true;
    if (ad == NULL)
        return false;
    uint16_t pos = 0;
    while (pos < len) {
        uint8_t field_len = ad[pos]; /* type + data octets */
        if (field_len == 0u)
            return false; /* a zero length does not tile */
        if ((uint16_t)(pos + 1u + field_len) > len)
            return false;
        pos = (uint16_t)(pos + 1u + field_len);
    }
    return pos == len;
}

int flip_ble_ad_append(uint8_t *out, uint16_t cap, uint16_t *pos,
                       uint8_t ad_type, const uint8_t *data,
                       uint8_t data_len)
{
    if (out == NULL || pos == NULL
        || (data == NULL && data_len != 0u))
        return FLIP_BLE_ERR_ARG;
    uint16_t need = (uint16_t)(data_len + 2u);
    if ((uint16_t)(*pos + need) > cap)
        return FLIP_BLE_ERR_TOO_LONG;
    out[*pos] = (uint8_t)(data_len + 1u);
    out[*pos + 1u] = ad_type;
    if (data_len != 0u)
        memcpy(out + *pos + 2u, data, data_len);
    *pos = (uint16_t)(*pos + need);
    return FLIP_BLE_OK;
}

int flip_ble_adv_build_ind(uint8_t type, const flip_ble_addr_t *adv,
                           const uint8_t *ad_data, uint8_t ad_len,
                           uint8_t *out, uint16_t cap)
{
    if (adv == NULL || out == NULL
        || (ad_data == NULL && ad_len != 0u))
        return FLIP_BLE_ERR_ARG;
    if (type != FLIP_BLE_ADV_IND && type != FLIP_BLE_ADV_NONCONN_IND
        && type != FLIP_BLE_ADV_SCAN_IND && type != FLIP_BLE_SCAN_RSP)
        return FLIP_BLE_ERR_ARG;
    if (ad_len > FLIP_BLE_ADV_DATA_MAX
        || !flip_ble_ad_data_valid(ad_data, ad_len))
        return FLIP_BLE_ERR_MALFORMED;
    uint8_t payload[FLIP_BLE_ADV_PAYLOAD_MAX];
    memcpy(payload, adv->bytes, FLIP_BLE_ADDR_LEN);
    if (ad_len != 0u)
        memcpy(payload + FLIP_BLE_ADDR_LEN, ad_data, ad_len);
    return flip_ble_adv_encode(type, adv->random, false, payload,
                               (uint8_t)(FLIP_BLE_ADDR_LEN + ad_len),
                               out, cap);
}

int flip_ble_adv_build_scan_req(const flip_ble_addr_t *scan,
                                const flip_ble_addr_t *adv,
                                uint8_t *out, uint16_t cap)
{
    if (scan == NULL || adv == NULL || out == NULL)
        return FLIP_BLE_ERR_ARG;
    uint8_t payload[12];
    memcpy(payload, scan->bytes, FLIP_BLE_ADDR_LEN);
    memcpy(payload + 6, adv->bytes, FLIP_BLE_ADDR_LEN);
    return flip_ble_adv_encode(FLIP_BLE_SCAN_REQ, scan->random,
                               adv->random, payload, 12, out, cap);
}

int flip_ble_adv_build_direct_ind(const flip_ble_addr_t *adv,
                                  const flip_ble_addr_t *target,
                                  uint8_t *out, uint16_t cap)
{
    if (adv == NULL || target == NULL || out == NULL)
        return FLIP_BLE_ERR_ARG;
    uint8_t payload[12];
    memcpy(payload, adv->bytes, FLIP_BLE_ADDR_LEN);
    memcpy(payload + 6, target->bytes, FLIP_BLE_ADDR_LEN);
    return flip_ble_adv_encode(FLIP_BLE_ADV_DIRECT_IND, adv->random,
                               target->random, payload, 12, out, cap);
}

/* ================= CONNECT_IND ================= */

uint8_t flip_ble_channel_map_count(const uint8_t channel_map[5])
{
    if (channel_map == NULL)
        return 0;
    uint8_t count = 0;
    for (int ch = 0; ch < 37; ch++) {
        if ((channel_map[ch / 8] & (uint8_t)(1u << (ch % 8))) != 0u)
            count = (uint8_t)(count + 1u);
    }
    return count;
}

bool flip_ble_ll_data_valid(const flip_ble_ll_data_t *d)
{
    if (d == NULL)
        return false;
    if (d->crc_init > 0xFFFFFFu)
        return false;
    if (d->win_size < 1u || d->win_size > d->params.interval)
        return false;
    /* Window offset must fall inside the connection interval. */
    if (d->win_offset >= d->params.interval)
        return false;
    if (!flip_ble_conn_params_valid(&d->params))
        return false;
    if (flip_ble_channel_map_count(d->channel_map) < 2u)
        return false;
    /* Bits above channel 36 in the last octet are reserved. */
    if ((d->channel_map[4] & 0xE0u) != 0u)
        return false;
    if (d->hop < 5u || d->hop > 16u)
        return false;
    if (d->sca > 7u)
        return false;
    return true;
}

int flip_ble_connect_ind_build(const flip_ble_addr_t *init,
                               const flip_ble_addr_t *adv,
                               const flip_ble_ll_data_t *ll,
                               uint8_t *out, uint16_t cap)
{
    if (init == NULL || adv == NULL || ll == NULL || out == NULL)
        return FLIP_BLE_ERR_ARG;
    if (!flip_ble_ll_data_valid(ll))
        return FLIP_BLE_ERR_MALFORMED;
    uint8_t payload[34];
    memcpy(payload, init->bytes, FLIP_BLE_ADDR_LEN);
    memcpy(payload + 6, adv->bytes, FLIP_BLE_ADDR_LEN);
    uint8_t *d = payload + 12; /* LLData, 22 octets */
    for (int i = 0; i < 4; i++)
        d[i] = (uint8_t)(ll->access_address >> (8 * i));
    d[4] = (uint8_t)ll->crc_init; /* LSB octet first */
    d[5] = (uint8_t)(ll->crc_init >> 8);
    d[6] = (uint8_t)(ll->crc_init >> 16);
    d[7] = ll->win_size;
    wr16(d + 8, ll->win_offset);
    wr16(d + 10, ll->params.interval);
    wr16(d + 12, ll->params.latency);
    wr16(d + 14, ll->params.timeout);
    memcpy(d + 16, ll->channel_map, 5);
    d[21] = (uint8_t)(ll->hop | (uint8_t)(ll->sca << 5));
    int n = flip_ble_adv_encode(FLIP_BLE_CONNECT_IND, init->random,
                                adv->random, payload, 34, out, cap);
    if (n > 0 && ll->ch_sel)
        out[0] = (uint8_t)(out[0] | 0x20u); /* ChSel: CSA#2 */
    return n;
}

int flip_ble_connect_ind_parse(const uint8_t *pdu, uint16_t len,
                               flip_ble_addr_t *init,
                               flip_ble_addr_t *adv,
                               flip_ble_ll_data_t *ll)
{
    if (init == NULL || adv == NULL || ll == NULL)
        return FLIP_BLE_ERR_ARG;
    flip_ble_adv_pdu_t dec;
    int rc = flip_ble_adv_decode(pdu, len, &dec);
    if (rc != FLIP_BLE_OK)
        return rc;
    if (dec.type != FLIP_BLE_CONNECT_IND)
        return FLIP_BLE_ERR_MALFORMED;
    memcpy(init->bytes, dec.payload, FLIP_BLE_ADDR_LEN);
    init->random = dec.tx_add;
    memcpy(adv->bytes, dec.payload + 6, FLIP_BLE_ADDR_LEN);
    adv->random = dec.rx_add;
    const uint8_t *d = dec.payload + 12;
    memset(ll, 0, sizeof(*ll));
    for (int i = 0; i < 4; i++)
        ll->access_address |= (uint32_t)d[i] << (8 * i);
    ll->crc_init = (uint32_t)d[4] | ((uint32_t)d[5] << 8)
        | ((uint32_t)d[6] << 16);
    ll->win_size = d[7];
    ll->win_offset = rd16(d + 8);
    ll->params.interval = rd16(d + 10);
    ll->params.latency = rd16(d + 12);
    ll->params.timeout = rd16(d + 14);
    memcpy(ll->channel_map, d + 16, 5);
    ll->hop = (uint8_t)(d[21] & 0x1Fu);
    ll->sca = (uint8_t)(d[21] >> 5);
    ll->ch_sel = dec.ch_sel;
    if (!flip_ble_ll_data_valid(ll))
        return FLIP_BLE_ERR_MALFORMED;
    return FLIP_BLE_OK;
}

/* ================= data channel PDUs ================= */

int flip_ble_data_pdu_encode(uint8_t llid, bool nesn, bool sn,
                             bool md, const uint8_t *payload,
                             uint16_t payload_len, uint8_t *out,
                             uint16_t cap)
{
    if (out == NULL || (payload == NULL && payload_len != 0u))
        return FLIP_BLE_ERR_ARG;
    if (llid == FLIP_BLE_LLID_RESERVED || llid > 3u)
        return FLIP_BLE_ERR_ARG;
    if (payload_len > 255u)
        return FLIP_BLE_ERR_TOO_LONG;
    if (cap < (uint16_t)(payload_len + 2u))
        return FLIP_BLE_ERR_TOO_LONG;
    out[0] = (uint8_t)(llid | (nesn ? 0x04u : 0u)
                       | (sn ? 0x08u : 0u) | (md ? 0x10u : 0u));
    out[1] = (uint8_t)payload_len;
    if (payload_len != 0u)
        memcpy(out + 2, payload, payload_len);
    return (int)(payload_len + 2u);
}

int flip_ble_data_pdu_decode(const uint8_t *pdu, uint16_t len,
                             flip_ble_data_pdu_t *out)
{
    if (pdu == NULL || out == NULL)
        return FLIP_BLE_ERR_ARG;
    if (len < 2u)
        return FLIP_BLE_ERR_MALFORMED;
    memset(out, 0, sizeof(*out));
    out->llid = (uint8_t)(pdu[0] & 0x03u);
    out->nesn = (pdu[0] & 0x04u) != 0u;
    out->sn = (pdu[0] & 0x08u) != 0u;
    out->md = (pdu[0] & 0x10u) != 0u;
    out->cp = (pdu[0] & 0x20u) != 0u;
    if (out->llid == FLIP_BLE_LLID_RESERVED)
        return FLIP_BLE_ERR_MALFORMED;
    uint16_t payload_len = pdu[1];
    uint16_t header = 2u;
    if (out->cp) {
        if (len < 3u || payload_len < 1u)
            return FLIP_BLE_ERR_MALFORMED;
        out->cte_info = pdu[2];
        header = 3u;
        payload_len = (uint16_t)(payload_len - 1u);
    }
    if (len != (uint16_t)(header + payload_len))
        return FLIP_BLE_ERR_MALFORMED;
    out->payload = pdu + header;
    out->payload_len = payload_len;
    return FLIP_BLE_OK;
}

/* ================= stack core ================= */

static void emit_event(flip_ble_stack_t *st, flip_ble_event_t *ev)
{
    if (st->cfg.event != NULL)
        st->cfg.event(st->cfg.event_ctx, ev);
}

void flip_ble_stack_init(flip_ble_stack_t *st,
                         const flip_ble_stack_config_t *cfg)
{
    if (st == NULL)
        return;
    memset(st, 0, sizeof(*st));
    if (cfg != NULL)
        st->cfg = *cfg;
    if (st->cfg.max_enc_key_size == 0u
        || st->cfg.max_enc_key_size > 16u)
        st->cfg.max_enc_key_size = 16u;
    if (st->cfg.max_enc_key_size < 7u)
        st->cfg.max_enc_key_size = 7u;
    if (st->cfg.ll_payload_max == 0u)
        st->cfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MIN;
    if (st->cfg.ll_payload_max < FLIP_BLE_LL_PAYLOAD_MIN)
        st->cfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MIN;
    if (st->cfg.ll_payload_max > FLIP_BLE_LL_PAYLOAD_MAX)
        st->cfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MAX;
    if (st->cfg.io_cap > FLIP_BLE_IO_KEYBOARD_DISPLAY)
        st->cfg.io_cap = FLIP_BLE_IO_NO_INPUT_NO_OUTPUT;
    st->cfg.initiator_key_dist &= 0x0Fu;
    st->cfg.responder_key_dist &= 0x0Fu;
    st->sig_next_id = 1u;
    st->smp_state = FLIP_BLE_SMP_IDLE;
}

void flip_ble_stack_set_local_address(flip_ble_stack_t *st,
                                      const flip_ble_addr_t *addr)
{
    if (st == NULL || addr == NULL)
        return;
    st->local_addr = *addr;
    st->have_local_addr = true;
}

static void reset_connection_state(flip_ble_stack_t *st)
{
    st->rx_active = false;
    st->rx_cid = 0;
    st->rx_total = 0;
    st->rx_have = 0;
    st->sig_pending_id = 0;
    st->smp_state = FLIP_BLE_SMP_IDLE;
    st->smp_elapsed_ms = 0;
    st->negotiated_key_size = 0;
    st->negotiated_bonding = false;
    st->peer_sc = false;
    st->sc_active = false;
    st->sc_have_peer_random = false;
    st->sc_check_sent = false;
    memset(st->sc_priv, 0, sizeof(st->sc_priv));
    memset(st->sc_dhkey, 0, sizeof(st->sc_dhkey));
    memset(st->sc_mackey, 0, sizeof(st->sc_mackey));
    memset(st->sc_ltk, 0, sizeof(st->sc_ltk));
    st->have_peer_ltk = st->have_peer_irk = st->have_peer_csrk
        = st->have_peer_identity = st->have_peer_central_id
        = false;
    st->keys_sent = false;
}

void flip_ble_stack_connected(flip_ble_stack_t *st,
                              const flip_ble_addr_t *peer,
                              const flip_ble_conn_params_t *params)
{
    if (st == NULL)
        return;
    reset_connection_state(st);
    st->connected = true;
    if (peer != NULL) {
        st->peer_addr = *peer;
        st->have_peer_addr = true;
    } else {
        st->have_peer_addr = false;
    }
    if (params != NULL)
        st->conn_params = *params;
}

void flip_ble_stack_disconnected(flip_ble_stack_t *st)
{
    if (st == NULL)
        return;
    reset_connection_state(st);
    st->connected = false;
    st->have_peer_addr = false;
}

uint8_t flip_ble_stack_smp_state(const flip_ble_stack_t *st)
{
    return st == NULL ? (uint8_t)FLIP_BLE_SMP_IDLE : st->smp_state;
}

/* ================= L2CAP ================= */

int flip_ble_stack_tx_l2cap(flip_ble_stack_t *st, uint16_t cid,
                            const uint8_t *sdu, uint16_t len)
{
    if (st == NULL || (sdu == NULL && len != 0u))
        return FLIP_BLE_ERR_ARG;
    if (cid != FLIP_BLE_CID_ATT && cid != FLIP_BLE_CID_SIGNALING
        && cid != FLIP_BLE_CID_SMP)
        return FLIP_BLE_ERR_UNSUPPORTED;
    if (!st->connected)
        return FLIP_BLE_ERR_NOT_CONNECTED;
    if (len > FLIP_BLE_L2CAP_SDU_MAX)
        return FLIP_BLE_ERR_TOO_LONG;

    /* Fragment: first LL payload carries the 4-octet L2CAP
     * header plus as much SDU as fits; continuations carry
     * raw SDU octets. An SDU that fits in one fragment is a
     * single LLID_START PDU. */
    uint16_t sent = 0;
    bool first = true;
    do {
        uint8_t pdu[2 + FLIP_BLE_LL_PAYLOAD_MAX];
        uint16_t room = st->cfg.ll_payload_max;
        uint16_t chunk;
        uint8_t header[FLIP_BLE_L2CAP_HDR_LEN];
        if (first) {
            wr16(header, len);
            wr16(header + 2, cid);
            room = (uint16_t)(room - FLIP_BLE_L2CAP_HDR_LEN);
            chunk = (uint16_t)(len - sent);
            if (chunk > room)
                chunk = room;
            memcpy(pdu + 2, header, FLIP_BLE_L2CAP_HDR_LEN);
            if (chunk != 0u)
                memcpy(pdu + 2 + FLIP_BLE_L2CAP_HDR_LEN,
                       sdu + sent, chunk);
            int n = flip_ble_data_pdu_encode(
                FLIP_BLE_LLID_START, false, false, false, pdu + 2,
                (uint16_t)(FLIP_BLE_L2CAP_HDR_LEN + chunk), pdu,
                (uint16_t)sizeof(pdu));
            if (n < 0)
                return n;
            if (st->cfg.ll_tx != NULL)
                st->cfg.ll_tx(st->cfg.ll_tx_ctx, pdu, (uint16_t)n);
            st->stats.ll_tx_pdus++;
            st->stats.l2cap_fragments_tx++;
        } else {
            chunk = (uint16_t)(len - sent);
            if (chunk > room)
                chunk = room;
            int n = flip_ble_data_pdu_encode(
                FLIP_BLE_LLID_CONTINUATION, false, false, false,
                sdu + sent, chunk, pdu, (uint16_t)sizeof(pdu));
            if (n < 0)
                return n;
            if (st->cfg.ll_tx != NULL)
                st->cfg.ll_tx(st->cfg.ll_tx_ctx, pdu, (uint16_t)n);
            st->stats.ll_tx_pdus++;
            st->stats.l2cap_fragments_tx++;
        }
        sent = (uint16_t)(sent + chunk);
        first = false;
    } while (sent < len);
    st->stats.l2cap_tx_sdu++;
    return FLIP_BLE_OK;
}

int flip_ble_stack_tx_att(flip_ble_stack_t *st, const uint8_t *pdu,
                          uint16_t len)
{
    return flip_ble_stack_tx_l2cap(st, FLIP_BLE_CID_ATT, pdu, len);
}

/* Forward declarations for the fixed-channel handlers. */
static void signaling_rx(flip_ble_stack_t *st, const uint8_t *sdu,
                         uint16_t len);
static void smp_rx(flip_ble_stack_t *st, const uint8_t *sdu,
                   uint16_t len);

static void l2cap_dispatch(flip_ble_stack_t *st, uint16_t cid,
                           const uint8_t *sdu, uint16_t len)
{
    st->stats.l2cap_rx_sdu++;
    switch (cid) {
    case FLIP_BLE_CID_ATT:
        if (st->cfg.att_rx != NULL)
            st->cfg.att_rx(st->cfg.att_rx_ctx, sdu, len);
        break;
    case FLIP_BLE_CID_SIGNALING:
        signaling_rx(st, sdu, len);
        break;
    case FLIP_BLE_CID_SMP:
        smp_rx(st, sdu, len);
        break;
    default:
        st->stats.l2cap_dropped++;
        break;
    }
}

int flip_ble_stack_rx_ll_pdu(flip_ble_stack_t *st,
                             const uint8_t *pdu, uint16_t len)
{
    if (st == NULL || pdu == NULL)
        return FLIP_BLE_ERR_ARG;
    if (!st->connected)
        return FLIP_BLE_ERR_NOT_CONNECTED;
    flip_ble_data_pdu_t dec;
    if (flip_ble_data_pdu_decode(pdu, len, &dec) != FLIP_BLE_OK) {
        st->stats.malformed++;
        return FLIP_BLE_ERR_MALFORMED;
    }
    st->stats.ll_rx_pdus++;

    if (dec.llid == FLIP_BLE_LLID_CONTROL) {
        /* Reported, not executed: LL control procedures need
         * the radio scheduler and (for encryption) AES-CCM,
         * neither of which this layer fakes. */
        st->stats.ll_control_rx++;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_CONTROL;
        ev.opcode = dec.payload_len != 0u ? dec.payload[0] : 0xFFu;
        emit_event(st, &ev);
        return FLIP_BLE_OK;
    }

    if (dec.llid == FLIP_BLE_LLID_START) {
        /* A new start abandons any partial reassembly: on one
         * LL connection fragments of two SDUs never interleave,
         * so a partial SDU here means the peer gave up on it. */
        if (dec.payload_len < FLIP_BLE_L2CAP_HDR_LEN) {
            st->rx_active = false;
            st->stats.l2cap_dropped++;
            st->stats.malformed++;
            return FLIP_BLE_ERR_MALFORMED;
        }
        uint16_t total = rd16(dec.payload);
        uint16_t cid = rd16(dec.payload + 2);
        uint16_t have = (uint16_t)(dec.payload_len
                                   - FLIP_BLE_L2CAP_HDR_LEN);
        if (total > FLIP_BLE_L2CAP_SDU_MAX || have > total) {
            st->rx_active = false;
            st->stats.l2cap_dropped++;
            return FLIP_BLE_ERR_MALFORMED;
        }
        if (have == total) {
            st->rx_active = false;
            l2cap_dispatch(st, cid,
                           dec.payload + FLIP_BLE_L2CAP_HDR_LEN,
                           total);
            return FLIP_BLE_OK;
        }
        st->rx_active = true;
        st->rx_cid = cid;
        st->rx_total = total;
        st->rx_have = have;
        memcpy(st->rx_buf, dec.payload + FLIP_BLE_L2CAP_HDR_LEN,
               have);
        return FLIP_BLE_OK;
    }

    /* Continuation fragment (or an empty PDU, which carries
     * no L2CAP data and is simply acknowledged by the HAL). */
    if (dec.payload_len == 0u)
        return FLIP_BLE_OK;
    if (!st->rx_active) {
        st->stats.l2cap_dropped++;
        return FLIP_BLE_ERR_MALFORMED;
    }
    if ((uint16_t)(st->rx_have + dec.payload_len) > st->rx_total) {
        st->rx_active = false;
        st->stats.l2cap_dropped++;
        return FLIP_BLE_ERR_MALFORMED;
    }
    memcpy(st->rx_buf + st->rx_have, dec.payload,
           dec.payload_len);
    st->rx_have = (uint16_t)(st->rx_have + dec.payload_len);
    if (st->rx_have == st->rx_total) {
        uint16_t cid = st->rx_cid;
        uint16_t total = st->rx_total;
        st->rx_active = false;
        l2cap_dispatch(st, cid, st->rx_buf, total);
    }
    return FLIP_BLE_OK;
}

/* ================= L2CAP signaling (LE) ================= */

/* Command codes: 0x01 Command Reject, 0x12 Connection
 * Parameter Update Request, 0x13 its Response. Reject
 * reasons: 0x0000 command not understood, 0x0001 signaling
 * MTU exceeded, 0x0002 invalid CID in request. */
enum {
    SIG_COMMAND_REJECT = 0x01,
    SIG_CONN_PARAM_UPDATE_REQ = 0x12,
    SIG_CONN_PARAM_UPDATE_RSP = 0x13,
    SIG_REJECT_NOT_UNDERSTOOD = 0x0000,
    SIG_REJECT_MTU_EXCEEDED = 0x0001,
    SIG_REJECT_INVALID_CID = 0x0002
};

static void signaling_send_reject(flip_ble_stack_t *st,
                                  uint8_t identifier,
                                  uint16_t reason,
                                  const uint8_t *data,
                                  uint16_t data_len)
{
    uint8_t sdu[4 + 2 + 4];
    sdu[0] = SIG_COMMAND_REJECT;
    sdu[1] = identifier;
    wr16(sdu + 2, (uint16_t)(2u + data_len));
    wr16(sdu + 4, reason);
    if (data_len != 0u)
        memcpy(sdu + 6, data, data_len);
    if (flip_ble_stack_tx_l2cap(st, FLIP_BLE_CID_SIGNALING, sdu,
                                (uint16_t)(6u + data_len))
        == FLIP_BLE_OK)
        st->stats.signaling_rejects_sent++;
}

int flip_ble_stack_request_conn_params(
    flip_ble_stack_t *st, const flip_ble_conn_param_range_t *range)
{
    if (st == NULL || range == NULL)
        return FLIP_BLE_ERR_ARG;
    if (!flip_ble_conn_param_range_valid(range))
        return FLIP_BLE_ERR_MALFORMED;
    if (!st->connected)
        return FLIP_BLE_ERR_NOT_CONNECTED;
    if (st->sig_pending_id != 0u)
        return FLIP_BLE_ERR_STATE;
    uint8_t sdu[12];
    sdu[0] = SIG_CONN_PARAM_UPDATE_REQ;
    sdu[1] = st->sig_next_id;
    wr16(sdu + 2, 8);
    wr16(sdu + 4, range->interval_min);
    wr16(sdu + 6, range->interval_max);
    wr16(sdu + 8, range->latency);
    wr16(sdu + 10, range->timeout);
    /* Record the pending identifier before transmitting: a
     * fast peer (or a loopback HAL) may answer synchronously
     * inside the TX sink. */
    st->sig_pending_id = st->sig_next_id;
    int rc = flip_ble_stack_tx_l2cap(st, FLIP_BLE_CID_SIGNALING,
                                     sdu, sizeof(sdu));
    if (rc != FLIP_BLE_OK) {
        st->sig_pending_id = 0;
        return rc;
    }
    st->sig_next_id = (uint8_t)(st->sig_next_id + 1u);
    if (st->sig_next_id == 0u)
        st->sig_next_id = 1u;
    return FLIP_BLE_OK;
}

static void signaling_rx(flip_ble_stack_t *st, const uint8_t *sdu,
                         uint16_t len)
{
    st->stats.signaling_rx++;
    if (len < 4u) {
        st->stats.malformed++;
        return;
    }
    uint8_t code = sdu[0];
    uint8_t identifier = sdu[1];
    if (identifier == 0u) { /* identifiers start at 1 */
        st->stats.malformed++;
        return;
    }
    uint16_t cmd_len = rd16(sdu + 2);
    if (cmd_len != (uint16_t)(len - 4u)) {
        st->stats.malformed++;
        if (identifier != 0u)
            signaling_send_reject(st, identifier,
                                  SIG_REJECT_NOT_UNDERSTOOD,
                                  NULL, 0);
        return;
    }
    if (len > FLIP_BLE_SIG_MTU && code != SIG_COMMAND_REJECT) {
        uint8_t mtu[2];
        wr16(mtu, FLIP_BLE_SIG_MTU);
        signaling_send_reject(st, identifier,
                              SIG_REJECT_MTU_EXCEEDED, mtu, 2);
        return;
    }

    switch (code) {
    case SIG_COMMAND_REJECT:
        /* Answer to a request of ours: surface it as a refused
         * conn-param update when it matches the pending one. */
        if (st->sig_pending_id != 0u
            && identifier == st->sig_pending_id) {
            st->sig_pending_id = 0;
            flip_ble_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = FLIP_BLE_EV_CONN_PARAM_RESULT;
            ev.accepted = false;
            ev.reason = cmd_len >= 2u
                ? (uint8_t)rd16(sdu + 4) : 0u;
            emit_event(st, &ev);
        }
        break;

    case SIG_CONN_PARAM_UPDATE_REQ: {
        if (cmd_len != 8u) {
            signaling_send_reject(st, identifier,
                                  SIG_REJECT_NOT_UNDERSTOOD,
                                  NULL, 0);
            break;
        }
        flip_ble_conn_param_range_t range;
        range.interval_min = rd16(sdu + 4);
        range.interval_max = rd16(sdu + 6);
        range.latency = rd16(sdu + 8);
        range.timeout = rd16(sdu + 10);
        bool accept = flip_ble_conn_param_range_valid(&range);
        if (accept && st->cfg.conn_param_decide != NULL)
            accept = st->cfg.conn_param_decide(
                st->cfg.conn_param_decide_ctx, &range);
        uint8_t rsp[6];
        rsp[0] = SIG_CONN_PARAM_UPDATE_RSP;
        rsp[1] = identifier;
        wr16(rsp + 2, 2);
        wr16(rsp + 4, (uint16_t)(accept ? 0u : 1u)); /* 0 accepted, 1 rejected */
        (void)flip_ble_stack_tx_l2cap(st, FLIP_BLE_CID_SIGNALING,
                                      rsp, sizeof(rsp));
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_CONN_PARAM_REQUEST;
        ev.range = range;
        ev.accepted = accept;
        emit_event(st, &ev);
        break;
    }

    case SIG_CONN_PARAM_UPDATE_RSP: {
        if (cmd_len != 2u) {
            st->stats.malformed++;
            break;
        }
        if (st->sig_pending_id == 0u
            || identifier != st->sig_pending_id) {
            st->stats.l2cap_dropped++; /* unsolicited response */
            break;
        }
        st->sig_pending_id = 0;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_CONN_PARAM_RESULT;
        ev.accepted = rd16(sdu + 4) == 0u;
        emit_event(st, &ev);
        break;
    }

    default:
        /* Includes LE credit-based connection commands: not
         * implemented, rejected honestly rather than ignored. */
        signaling_send_reject(st, identifier,
                              SIG_REJECT_NOT_UNDERSTOOD, NULL, 0);
        break;
    }
}

/* ================= SMP ================= */

/* SMP opcodes. */
enum {
    SMP_PAIRING_REQUEST = 0x01,
    SMP_PAIRING_RESPONSE = 0x02,
    SMP_PAIRING_CONFIRM = 0x03,
    SMP_PAIRING_RANDOM = 0x04,
    SMP_PAIRING_FAILED = 0x05,
    SMP_ENCRYPTION_INFO = 0x06,
    SMP_CENTRAL_ID = 0x07,
    SMP_IDENTITY_INFO = 0x08,
    SMP_IDENTITY_ADDR_INFO = 0x09,
    SMP_SIGNING_INFO = 0x0A,
    SMP_SECURITY_REQUEST = 0x0B,
    SMP_PAIRING_PUBLIC_KEY = 0x0C,
    SMP_PAIRING_DHKEY_CHECK = 0x0D,
    SMP_KEYPRESS = 0x0E
};

static bool sc_ready(const flip_ble_stack_t *st)
{
    return st->cfg.secure_connections
        && st->cfg.crypto.random != NULL
        && st->cfg.crypto.sc_keypair != NULL
        && st->cfg.crypto.sc_ecdh != NULL
        && st->cfg.crypto.sc_f4 != NULL
        && st->cfg.crypto.sc_f5 != NULL
        && st->cfg.crypto.sc_f6 != NULL;
}

static uint8_t our_auth_req(const flip_ble_stack_t *st)
{
    uint8_t auth = 0;
    if (st->cfg.bonding)
        auth = (uint8_t)(auth | 0x01u);
    if (st->cfg.mitm)
        auth = (uint8_t)(auth | FLIP_BLE_AUTH_MITM);
    /* The SC bit is set only when Secure Connections is
     * opted in and its callbacks exist; claiming it without
     * ECDH behind it would be a lie. */
    if (sc_ready(st))
        auth = (uint8_t)(auth | FLIP_BLE_AUTH_SC);
    return auth;
}

static bool crypto_ready(const flip_ble_stack_t *st)
{
    return st->cfg.crypto.random != NULL
        && ((st->cfg.crypto.confirm != NULL
             && st->cfg.crypto.stk != NULL)
            || sc_ready(st));
}

static int smp_send(flip_ble_stack_t *st, const uint8_t *pdu,
                    uint16_t len)
{
    int rc = flip_ble_stack_tx_l2cap(st, FLIP_BLE_CID_SMP, pdu, len);
    if (rc == FLIP_BLE_OK)
        st->stats.smp_tx++;
    return rc;
}

static void smp_event_failed(flip_ble_stack_t *st, uint8_t reason,
                             bool remote)
{
    flip_ble_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FLIP_BLE_EV_PAIRING_FAILED;
    ev.reason = reason;
    ev.remote = remote;
    ev.enc_key_size = st->negotiated_key_size;
    ev.bonding = st->negotiated_bonding;
    emit_event(st, &ev);
}

/* Abandon pairing locally, telling the peer why. */
static void smp_fail(flip_ble_stack_t *st, uint8_t reason)
{
    uint8_t pdu[2] = { SMP_PAIRING_FAILED, reason };
    st->smp_state = FLIP_BLE_SMP_IDLE;
    st->stats.pairing_failures++;
    (void)smp_send(st, pdu, sizeof(pdu));
    smp_event_failed(st, reason, false);
}

static bool io_can_input(uint8_t io)
{
    return io == FLIP_BLE_IO_KEYBOARD_ONLY
        || io == FLIP_BLE_IO_KEYBOARD_DISPLAY;
}
static bool io_can_display(uint8_t io)
{
    return io == FLIP_BLE_IO_DISPLAY_ONLY
        || io == FLIP_BLE_IO_DISPLAY_YES_NO
        || io == FLIP_BLE_IO_KEYBOARD_DISPLAY;
}

/* Legacy pairing method selection, reduced to the one method
 * implemented here: Just Works applies when MITM protection
 * is not requested, or when neither side can both show and
 * enter a passkey (a NoInputNoOutput device always lands
 * here). Anything else would need passkey entry, which this
 * layer refuses instead of faking. */
static bool legacy_just_works(uint8_t io_a, uint8_t io_b,
                              bool mitm_requested)
{
    if (!mitm_requested)
        return true;
    if (!io_can_input(io_a) && !io_can_input(io_b))
        return true;
    if (io_can_input(io_a) && (io_can_display(io_b)
                               || io_can_input(io_b)))
        return false;
    if (io_can_input(io_b) && (io_can_display(io_a)
                               || io_can_input(io_a)))
        return false;
    return true;
}

/* Validate a Pairing Request/Response feature PDU. On failure
 * returns the Pairing Failed reason to send, else 0 and fills
 * the negotiated values. */
static uint8_t smp_check_features(flip_ble_stack_t *st,
                                  const uint8_t pdu[7])
{
    uint8_t io = pdu[1];
    uint8_t oob = pdu[2];
    uint8_t auth = pdu[3];
    uint8_t max_key = pdu[4];
    if (io > FLIP_BLE_IO_KEYBOARD_DISPLAY || oob > 1u
        || (auth & FLIP_BLE_AUTH_BONDING_MASK) > 1u
        || (auth & 0xC0u) != 0u)
        return FLIP_BLE_SMP_FAIL_INVALID_PARAMETERS;
    if (max_key < 7u)
        return FLIP_BLE_SMP_FAIL_ENCRYPTION_KEY_SIZE;
    if (max_key > 16u)
        return FLIP_BLE_SMP_FAIL_INVALID_PARAMETERS;
    st->peer_auth_req = auth;
    st->peer_sc = (auth & FLIP_BLE_AUTH_SC) != 0u;
    st->sc_active = st->peer_sc && sc_ready(st);
    if (st->cfg.require_sc && !st->peer_sc)
        return FLIP_BLE_SMP_FAIL_AUTH_REQUIREMENTS;
    if (st->cfg.require_sc && !st->sc_active)
        return FLIP_BLE_SMP_FAIL_PAIRING_NOT_SUPPORTED;
    if (oob != 0u)
        return FLIP_BLE_SMP_FAIL_OOB_NOT_AVAILABLE;
    bool mitm = st->cfg.mitm
        || (auth & FLIP_BLE_AUTH_MITM) != 0u;
    if (!legacy_just_works(st->cfg.io_cap, io, mitm))
        return FLIP_BLE_SMP_FAIL_AUTH_REQUIREMENTS;
    st->negotiated_key_size = max_key < st->cfg.max_enc_key_size
        ? max_key : st->cfg.max_enc_key_size;
    st->negotiated_bonding = st->cfg.bonding
        && (auth & FLIP_BLE_AUTH_BONDING_MASK) == 1u;
    return 0;
}

static void smp_build_features(const flip_ble_stack_t *st,
                               uint8_t opcode, uint8_t pdu[7])
{
    pdu[0] = opcode;
    pdu[1] = st->cfg.io_cap;
    pdu[2] = 0; /* no OOB data available */
    pdu[3] = our_auth_req(st);
    pdu[4] = st->cfg.max_enc_key_size;
    pdu[5] = st->cfg.initiator_key_dist;
    pdu[6] = st->cfg.responder_key_dist;
}

static bool smp_compute_confirm(flip_ble_stack_t *st,
                                const uint8_t rand[16],
                                uint8_t out[16])
{
    /* Just Works temporary key is all zeros. Initiator is the
     * central, responder the peripheral, whichever we are. */
    static const uint8_t tk[16] = { 0 };
    const flip_ble_addr_t *ia = st->cfg.central
        ? &st->local_addr : &st->peer_addr;
    const flip_ble_addr_t *ra = st->cfg.central
        ? &st->peer_addr : &st->local_addr;
    return st->cfg.crypto.confirm(st->cfg.crypto.ctx, tk, rand,
                                  st->pres, st->preq,
                                  ia->random ? 1u : 0u, ia->bytes,
                                  ra->random ? 1u : 0u, ra->bytes,
                                  out);
}

/* Generate our random, compute and send our confirm value. */
static bool smp_send_confirm(flip_ble_stack_t *st)
{
    if (!st->cfg.crypto.random(st->cfg.crypto.ctx, st->local_rand))
        return false;
    uint8_t pdu[17];
    pdu[0] = SMP_PAIRING_CONFIRM;
    if (!smp_compute_confirm(st, st->local_rand, pdu + 1))
        return false;
    return smp_send(st, pdu, sizeof(pdu)) == FLIP_BLE_OK;
}

static void smp_pairing_complete(flip_ble_stack_t *st,
                                 const uint8_t peer_rand[16])
{
    static const uint8_t tk[16] = { 0 };
    const uint8_t *srand = st->cfg.central ? peer_rand
                                           : st->local_rand;
    const uint8_t *mrand = st->cfg.central ? st->local_rand
                                           : peer_rand;
    flip_ble_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FLIP_BLE_EV_PAIRING_COMPLETE;
    ev.enc_key_size = st->negotiated_key_size;
    ev.bonding = st->negotiated_bonding;
    ev.authenticated = false; /* Just Works: no MITM, honestly */
    ev.secure_connections = false;
    if (!st->cfg.crypto.stk(st->cfg.crypto.ctx, tk, srand, mrand,
                            ev.stk)) {
        smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
        return;
    }
    ev.stk_valid = true;
    st->smp_state = FLIP_BLE_SMP_WAIT_ENCRYPTION;
    st->keys_sent = false;
    emit_event(st, &ev);
}

/* ---- LE Secure Connections (Just Works) ----
 * Phase order: public keys, f4 confirms committing each
 * random, random reveal + confirm verification, f5 MacKey/
 * LTK derivation, f6 DHKey checks. The private scalar is
 * drawn from the caller's RNG (two 16-octet draws) and
 * zeroed as soon as the DHKey exists. */
static bool sc_draw_priv(flip_ble_stack_t *st)
{
    for (int attempt = 0; attempt < 8; attempt++) {
        if (!st->cfg.crypto.random(st->cfg.crypto.ctx,
                                   st->sc_priv)
            || !st->cfg.crypto.random(st->cfg.crypto.ctx,
                                      st->sc_priv + 16))
            return false;
        if (st->cfg.crypto.sc_keypair(st->cfg.crypto.ctx,
                                      st->sc_priv, st->sc_pub))
            return true;
        /* Scalar outside [1, n-1]: draw fresh entropy, never
         * clamp the value into range. */
    }
    return false;
}

static bool sc_send_public_key(flip_ble_stack_t *st)
{
    if (!sc_draw_priv(st))
        return false;
    uint8_t pdu[65];
    pdu[0] = SMP_PAIRING_PUBLIC_KEY;
    memcpy(pdu + 1, st->sc_pub, 64);
    st->smp_state = FLIP_BLE_SMP_WAIT_PUBLIC_KEY;
    return smp_send(st, pdu, sizeof(pdu)) == FLIP_BLE_OK;
}

static void sc_addr7(const flip_ble_stack_t *st, bool initiator,
                     uint8_t out[7])
{
    const flip_ble_addr_t *a;
    if (initiator)
        a = st->cfg.central ? &st->local_addr : &st->peer_addr;
    else
        a = st->cfg.central ? &st->peer_addr : &st->local_addr;
    out[0] = a->random ? 1u : 0u;
    memcpy(out + 1, a->bytes, 6);
}

/* After both public keys: draw our random and commit it with
 * an f4 confirm over (our X, peer X, random, 0). */
static bool sc_send_confirm(flip_ble_stack_t *st)
{
    if (!st->cfg.crypto.random(st->cfg.crypto.ctx,
                               st->local_rand))
        return false;
    uint8_t pdu[17];
    pdu[0] = SMP_PAIRING_CONFIRM;
    if (!st->cfg.crypto.sc_f4(st->cfg.crypto.ctx, st->sc_pub,
                              st->sc_peer_pub, st->local_rand,
                              0u, pdu + 1))
        return false;
    st->smp_state = FLIP_BLE_SMP_WAIT_CONFIRM;
    return smp_send(st, pdu, sizeof(pdu)) == FLIP_BLE_OK;
}

/* Both randoms known and the peer confirm verified: derive
 * MacKey/LTK (f5) and send our DHKey check (f6). */
static bool sc_send_dhkey_check(flip_ble_stack_t *st)
{
    const uint8_t *na = st->cfg.central ? st->local_rand
                                        : st->sc_peer_random;
    const uint8_t *nb = st->cfg.central ? st->sc_peer_random
                                        : st->local_rand;
    uint8_t a1[7], a2[7];
    sc_addr7(st, true, a1);
    sc_addr7(st, false, a2);
    if (!st->cfg.crypto.sc_f5(st->cfg.crypto.ctx, st->sc_dhkey,
                              na, nb, a1, a2, st->sc_mackey,
                              st->sc_ltk))
        return false;
    /* Our check: initiator form for the central, responder
     * form (randoms and addresses swapped) for peripheral. */
    const uint8_t *feat = st->cfg.central ? st->preq : st->pres;
    uint8_t iocap[3] = { feat[3], feat[2], feat[1] };
    static const uint8_t r_zero[16] = { 0 }; /* Just Works */
    uint8_t pdu[17];
    pdu[0] = SMP_PAIRING_DHKEY_CHECK;
    bool ok = st->cfg.central
        ? st->cfg.crypto.sc_f6(st->cfg.crypto.ctx, st->sc_mackey,
                               na, nb, r_zero, iocap, a1, a2,
                               pdu + 1)
        : st->cfg.crypto.sc_f6(st->cfg.crypto.ctx, st->sc_mackey,
                               nb, na, r_zero, iocap, a2, a1,
                               pdu + 1);
    if (!ok)
        return false;
    st->sc_check_sent = true;
    st->smp_state = FLIP_BLE_SMP_WAIT_DHKEY_CHECK;
    return smp_send(st, pdu, sizeof(pdu)) == FLIP_BLE_OK;
}

static bool sc_verify_dhkey_check(flip_ble_stack_t *st,
                                  const uint8_t check[16])
{
    const uint8_t *na = st->cfg.central ? st->local_rand
                                        : st->sc_peer_random;
    const uint8_t *nb = st->cfg.central ? st->sc_peer_random
                                        : st->local_rand;
    uint8_t a1[7], a2[7], expected[16];
    sc_addr7(st, true, a1);
    sc_addr7(st, false, a2);
    const uint8_t *feat = st->cfg.central ? st->pres : st->preq;
    uint8_t iocap[3] = { feat[3], feat[2], feat[1] };
    static const uint8_t r_zero[16] = { 0 };
    bool ok = st->cfg.central
        ? st->cfg.crypto.sc_f6(st->cfg.crypto.ctx, st->sc_mackey,
                               nb, na, r_zero, iocap, a2, a1,
                               expected)
        : st->cfg.crypto.sc_f6(st->cfg.crypto.ctx, st->sc_mackey,
                               na, nb, r_zero, iocap, a1, a2,
                               expected);
    if (!ok)
        return false;
    uint8_t diff = 0;
    for (int i = 0; i < 16; i++)
        diff = (uint8_t)(diff
                         | (uint8_t)(expected[i] ^ check[i]));
    return diff == 0u;
}

static void sc_pairing_complete(flip_ble_stack_t *st)
{
    flip_ble_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FLIP_BLE_EV_PAIRING_COMPLETE;
    ev.enc_key_size = st->negotiated_key_size;
    ev.bonding = st->negotiated_bonding;
    ev.authenticated = false; /* Just Works: no MITM */
    ev.secure_connections = true;
    memcpy(ev.stk, st->sc_ltk, 16); /* LTK encrypts the link */
    ev.stk_valid = true;
    st->smp_state = FLIP_BLE_SMP_WAIT_ENCRYPTION;
    st->keys_sent = false;
    memset(st->sc_dhkey, 0, sizeof(st->sc_dhkey));
    memset(st->sc_mackey, 0, sizeof(st->sc_mackey));
    emit_event(st, &ev);
}

int flip_ble_stack_start_pairing(flip_ble_stack_t *st)
{
    if (st == NULL)
        return FLIP_BLE_ERR_ARG;
    if (!st->connected)
        return FLIP_BLE_ERR_NOT_CONNECTED;
    if (!st->cfg.central)
        return FLIP_BLE_ERR_STATE; /* peripheral asks instead */
    if (st->smp_state != FLIP_BLE_SMP_IDLE
        && st->smp_state != FLIP_BLE_SMP_DONE)
        return FLIP_BLE_ERR_STATE;
    if (!st->have_local_addr || !st->have_peer_addr)
        return FLIP_BLE_ERR_STATE; /* c1 needs both addresses */
    if (!crypto_ready(st)
        || (st->cfg.require_sc && !sc_ready(st)))
        return FLIP_BLE_ERR_UNSUPPORTED;
    smp_build_features(st, SMP_PAIRING_REQUEST, st->preq);
    memset(st->pres, 0, sizeof(st->pres));
    st->smp_elapsed_ms = 0;
    st->smp_state = FLIP_BLE_SMP_WAIT_RESPONSE;
    int rc = smp_send(st, st->preq, 7);
    if (rc != FLIP_BLE_OK)
        st->smp_state = FLIP_BLE_SMP_IDLE;
    return rc;
}

int flip_ble_stack_send_security_request(flip_ble_stack_t *st)
{
    if (st == NULL)
        return FLIP_BLE_ERR_ARG;
    if (!st->connected)
        return FLIP_BLE_ERR_NOT_CONNECTED;
    if (st->cfg.central)
        return FLIP_BLE_ERR_STATE; /* peripheral -> central only */
    uint8_t pdu[2];
    pdu[0] = SMP_SECURITY_REQUEST;
    pdu[1] = our_auth_req(st);
    if (st->cfg.require_sc)
        pdu[1] = (uint8_t)(pdu[1] | FLIP_BLE_AUTH_SC);
    return smp_send(st, pdu, sizeof(pdu));
}

/* Key-distribution bits for each side, from the Pairing
 * Response (the final feature exchange PDU). */
static uint8_t smp_our_key_dist(const flip_ble_stack_t *st)
{
    return st->cfg.central ? st->pres[5] : st->pres[6];
}
static uint8_t smp_peer_key_dist(const flip_ble_stack_t *st)
{
    return st->cfg.central ? st->pres[6] : st->pres[5];
}

static bool smp_peer_keys_complete(const flip_ble_stack_t *st)
{
    if (!st->negotiated_bonding)
        return true;
    uint8_t dist = smp_peer_key_dist(st);
    if (st->sc_active)
        dist = (uint8_t)(dist & ~FLIP_BLE_KEYDIST_ENC);
    if ((dist & FLIP_BLE_KEYDIST_ENC) != 0u
        && !(st->have_peer_ltk && st->have_peer_central_id))
        return false;
    if ((dist & FLIP_BLE_KEYDIST_ID) != 0u
        && !(st->have_peer_irk && st->have_peer_identity))
        return false;
    if ((dist & FLIP_BLE_KEYDIST_SIGN) != 0u
        && !st->have_peer_csrk)
        return false;
    return true;
}

static void smp_maybe_done(flip_ble_stack_t *st)
{
    if ((st->smp_state == FLIP_BLE_SMP_KEY_DISTRIBUTION
         || st->smp_state == FLIP_BLE_SMP_WAIT_ENCRYPTION)
        && st->keys_sent && smp_peer_keys_complete(st))
        st->smp_state = FLIP_BLE_SMP_DONE;
}

int flip_ble_stack_encryption_enabled(flip_ble_stack_t *st,
                                      bool encrypted,
                                      uint8_t key_size)
{
    if (st == NULL)
        return FLIP_BLE_ERR_ARG;
    if (st->smp_state != FLIP_BLE_SMP_WAIT_ENCRYPTION
        && st->smp_state != FLIP_BLE_SMP_KEY_DISTRIBUTION)
        return FLIP_BLE_ERR_STATE;
    if (!encrypted) {
        st->smp_state = FLIP_BLE_SMP_IDLE;
        st->stats.pairing_failures++;
        smp_event_failed(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED, false);
        return FLIP_BLE_OK;
    }
    if (key_size != 0u
        && (key_size < 7u || key_size > st->negotiated_key_size)) {
        smp_fail(st, FLIP_BLE_SMP_FAIL_ENCRYPTION_KEY_SIZE);
        return FLIP_BLE_OK;
    }
    st->smp_state = FLIP_BLE_SMP_KEY_DISTRIBUTION;
    if (st->keys_sent) {
        smp_maybe_done(st);
        return FLIP_BLE_OK;
    }
    /* Distribute our keys for the negotiated bits. Missing
     * material is a hard, honest failure: no invented keys. */
    uint8_t dist = st->negotiated_bonding ? smp_our_key_dist(st) : 0u;
    if (st->sc_active)
        dist = (uint8_t)(dist & ~FLIP_BLE_KEYDIST_ENC);
    uint8_t pdu[17];
    if ((dist & FLIP_BLE_KEYDIST_ENC) != 0u) {
        if (st->cfg.keys.ltk == NULL || st->cfg.keys.rand == NULL) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            return FLIP_BLE_OK;
        }
        pdu[0] = SMP_ENCRYPTION_INFO;
        memcpy(pdu + 1, st->cfg.keys.ltk, 16);
        (void)smp_send(st, pdu, 17);
        uint8_t id[11];
        id[0] = SMP_CENTRAL_ID;
        wr16(id + 1, st->cfg.keys.ediv);
        memcpy(id + 3, st->cfg.keys.rand, 8);
        (void)smp_send(st, id, sizeof(id));
    }
    if ((dist & FLIP_BLE_KEYDIST_ID) != 0u) {
        if (st->cfg.keys.irk == NULL
            || st->cfg.keys.identity == NULL) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            return FLIP_BLE_OK;
        }
        pdu[0] = SMP_IDENTITY_INFO;
        memcpy(pdu + 1, st->cfg.keys.irk, 16);
        (void)smp_send(st, pdu, 17);
        uint8_t id[8];
        id[0] = SMP_IDENTITY_ADDR_INFO;
        id[1] = st->cfg.keys.identity->random ? 1u : 0u;
        memcpy(id + 2, st->cfg.keys.identity->bytes, 6);
        (void)smp_send(st, id, sizeof(id));
    }
    if ((dist & FLIP_BLE_KEYDIST_SIGN) != 0u) {
        if (st->cfg.keys.csrk == NULL) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            return FLIP_BLE_OK;
        }
        pdu[0] = SMP_SIGNING_INFO;
        memcpy(pdu + 1, st->cfg.keys.csrk, 16);
        (void)smp_send(st, pdu, 17);
    }
    st->keys_sent = true;
    smp_maybe_done(st);
    return FLIP_BLE_OK;
}

void flip_ble_stack_tick(flip_ble_stack_t *st, uint32_t elapsed_ms)
{
    if (st == NULL)
        return;
    if (st->smp_state == FLIP_BLE_SMP_IDLE
        || st->smp_state == FLIP_BLE_SMP_DONE)
        return;
    st->smp_elapsed_ms += elapsed_ms;
    if (st->smp_elapsed_ms >= FLIP_BLE_SMP_TIMEOUT_MS) {
        st->smp_state = FLIP_BLE_SMP_IDLE;
        st->stats.pairing_failures++;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_PAIRING_TIMEOUT;
        emit_event(st, &ev);
    }
}

static void smp_rx_key_distribution(flip_ble_stack_t *st,
                                    const uint8_t *sdu,
                                    uint16_t len)
{
    if (st->smp_state != FLIP_BLE_SMP_WAIT_ENCRYPTION
        && st->smp_state != FLIP_BLE_SMP_KEY_DISTRIBUTION
        && st->smp_state != FLIP_BLE_SMP_DONE) {
        /* Keys before encryption are not accepted. */
        st->stats.malformed++;
        return;
    }
    bool ok = true;
    switch (sdu[0]) {
    case SMP_ENCRYPTION_INFO:
        if (len != 17u) { ok = false; break; }
        memcpy(st->peer_ltk, sdu + 1, 16);
        st->have_peer_ltk = true;
        break;
    case SMP_CENTRAL_ID:
        if (len != 11u) { ok = false; break; }
        st->peer_ediv = rd16(sdu + 1);
        memcpy(st->peer_rand, sdu + 3, 8);
        st->have_peer_central_id = true;
        break;
    case SMP_IDENTITY_INFO:
        if (len != 17u) { ok = false; break; }
        memcpy(st->peer_irk, sdu + 1, 16);
        st->have_peer_irk = true;
        break;
    case SMP_IDENTITY_ADDR_INFO:
        if (len != 8u || sdu[1] > 1u) { ok = false; break; }
        st->peer_identity.random = sdu[1] != 0u;
        memcpy(st->peer_identity.bytes, sdu + 2, 6);
        st->have_peer_identity = true;
        break;
    case SMP_SIGNING_INFO:
        if (len != 17u) { ok = false; break; }
        memcpy(st->peer_csrk, sdu + 1, 16);
        st->have_peer_csrk = true;
        break;
    default:
        ok = false;
        break;
    }
    if (!ok) {
        st->stats.malformed++;
        return;
    }
    flip_ble_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FLIP_BLE_EV_KEYS_RECEIVED;
    ev.bonding = st->negotiated_bonding;
    emit_event(st, &ev);
    smp_maybe_done(st);
}

static void smp_rx(flip_ble_stack_t *st, const uint8_t *sdu,
                   uint16_t len)
{
    st->stats.smp_rx++;
    if (len == 0u || len > FLIP_BLE_SMP_MTU) {
        st->stats.malformed++;
        return;
    }
    uint8_t opcode = sdu[0];
    switch (opcode) {
    case SMP_PAIRING_REQUEST: {
        if (st->cfg.central || len != 7u) {
            smp_fail(st, len != 7u
                         ? FLIP_BLE_SMP_FAIL_INVALID_PARAMETERS
                         : FLIP_BLE_SMP_FAIL_COMMAND_NOT_SUPPORTED);
            break;
        }
        if (st->smp_state != FLIP_BLE_SMP_IDLE
            && st->smp_state != FLIP_BLE_SMP_DONE) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            break;
        }
        if (!st->have_local_addr || !st->have_peer_addr
            || !crypto_ready(st)) {
            /* No addresses for c1, or no real crypto: refuse
             * rather than fake a pairing. */
            smp_fail(st, FLIP_BLE_SMP_FAIL_PAIRING_NOT_SUPPORTED);
            break;
        }
        memcpy(st->preq, sdu, 7);
        uint8_t reason = smp_check_features(st, sdu);
        if (reason != 0u) {
            smp_fail(st, reason);
            break;
        }
        smp_build_features(st, SMP_PAIRING_RESPONSE, st->pres);
        st->smp_elapsed_ms = 0;
        st->keys_sent = false;
        st->smp_state = FLIP_BLE_SMP_WAIT_CONFIRM;
        (void)smp_send(st, st->pres, 7);
        if (st->sc_active && !sc_send_public_key(st))
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
        break;
    }

    case SMP_PAIRING_RESPONSE: {
        if (!st->cfg.central
            || st->smp_state != FLIP_BLE_SMP_WAIT_RESPONSE
            || len != 7u) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            break;
        }
        memcpy(st->pres, sdu, 7);
        uint8_t reason = smp_check_features(st, sdu);
        if (reason != 0u) {
            smp_fail(st, reason);
            break;
        }
        if (st->sc_active) {
            if (!sc_send_public_key(st))
                smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
        } else {
            st->smp_state = FLIP_BLE_SMP_WAIT_CONFIRM;
            if (!smp_send_confirm(st))
                smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
        }
        break;
    }

    case SMP_PAIRING_PUBLIC_KEY: {
        if (!st->sc_active
            || st->smp_state != FLIP_BLE_SMP_WAIT_PUBLIC_KEY
            || len != 65u) {
            smp_fail(st, st->sc_active
                         ? FLIP_BLE_SMP_FAIL_INVALID_PARAMETERS
                         : FLIP_BLE_SMP_FAIL_PAIRING_NOT_SUPPORTED);
            break;
        }
        memcpy(st->sc_peer_pub, sdu + 1, 64);
        bool ok = st->cfg.crypto.sc_ecdh(st->cfg.crypto.ctx,
                                         st->sc_priv,
                                         st->sc_peer_pub,
                                         st->sc_dhkey);
        memset(st->sc_priv, 0, sizeof(st->sc_priv));
        if (!ok || !sc_send_confirm(st))
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
        break;
    }

    case SMP_PAIRING_CONFIRM: {
        if (st->smp_state != FLIP_BLE_SMP_WAIT_CONFIRM
            || len != 17u) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            break;
        }
        memcpy(st->peer_confirm, sdu + 1, 16);
        if (st->sc_active && !st->cfg.central) {
            /* Our f4 confirm went out with the public-key
             * phase; wait for the central random reveal. */
            st->smp_state = FLIP_BLE_SMP_WAIT_RANDOM;
        } else if (st->cfg.central) {
            /* Central reveals its random next. */
            uint8_t pdu[17];
            pdu[0] = SMP_PAIRING_RANDOM;
            memcpy(pdu + 1, st->local_rand, 16);
            st->smp_state = FLIP_BLE_SMP_WAIT_RANDOM;
            (void)smp_send(st, pdu, sizeof(pdu));
        } else {
            /* Peripheral answers with its own confirm first;
             * its random stays secret until the central's
             * confirm verifies. */
            st->smp_state = FLIP_BLE_SMP_WAIT_RANDOM;
            if (!smp_send_confirm(st))
                smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
        }
        break;
    }

    case SMP_PAIRING_RANDOM: {
        if (st->smp_state != FLIP_BLE_SMP_WAIT_RANDOM
            || len != 17u) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            break;
        }
        uint8_t expected[16];
        bool computed = st->sc_active
            ? st->cfg.crypto.sc_f4(st->cfg.crypto.ctx,
                                   st->sc_peer_pub, st->sc_pub,
                                   sdu + 1, 0u, expected)
            : smp_compute_confirm(st, sdu + 1, expected);
        if (!computed) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
            break;
        }
        uint8_t diff = 0; /* constant-time compare */
        for (int i = 0; i < 16; i++)
            diff = (uint8_t)(diff
                             | (uint8_t)(expected[i]
                                         ^ st->peer_confirm[i]));
        if (diff != 0u) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_CONFIRM_VALUE);
            break;
        }
        if (!st->cfg.central) {
            uint8_t pdu[17];
            pdu[0] = SMP_PAIRING_RANDOM;
            memcpy(pdu + 1, st->local_rand, 16);
            (void)smp_send(st, pdu, sizeof(pdu));
        }
        if (st->sc_active) {
            memcpy(st->sc_peer_random, sdu + 1, 16);
            st->sc_have_peer_random = true;
            if (!sc_send_dhkey_check(st))
                smp_fail(st, FLIP_BLE_SMP_FAIL_UNSPECIFIED);
        } else {
            smp_pairing_complete(st, sdu + 1);
        }
        break;
    }

    case SMP_PAIRING_FAILED:
        if (len != 2u) {
            st->stats.malformed++;
            break;
        }
        if (st->smp_state != FLIP_BLE_SMP_IDLE) {
            st->smp_state = FLIP_BLE_SMP_IDLE;
            st->stats.pairing_failures++;
            smp_event_failed(st, sdu[1], true);
        }
        break;

    case SMP_SECURITY_REQUEST:
        if (len != 2u) {
            st->stats.malformed++;
            break;
        }
        if (!st->cfg.central) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_COMMAND_NOT_SUPPORTED);
            break;
        }
        st->peer_auth_req = sdu[1];
        st->peer_sc = (sdu[1] & FLIP_BLE_AUTH_SC) != 0u;
        {
            flip_ble_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = FLIP_BLE_EV_SECURITY_REQUEST;
            ev.auth_req = sdu[1];
            emit_event(st, &ev);
        }
        break;

    case SMP_PAIRING_DHKEY_CHECK: {
        if (!st->sc_active
            || st->smp_state != FLIP_BLE_SMP_WAIT_DHKEY_CHECK
            || len != 17u) {
            smp_fail(st, st->sc_active
                         ? FLIP_BLE_SMP_FAIL_INVALID_PARAMETERS
                         : FLIP_BLE_SMP_FAIL_PAIRING_NOT_SUPPORTED);
            break;
        }
        if (!sc_verify_dhkey_check(st, sdu + 1)) {
            smp_fail(st, FLIP_BLE_SMP_FAIL_DHKEY_CHECK);
            break;
        }
        sc_pairing_complete(st);
        break;
    }

    case SMP_KEYPRESS: {
        if (len != 2u) {
            st->stats.malformed++;
            break;
        }
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_KEYPRESS;
        ev.opcode = sdu[1];
        emit_event(st, &ev);
        break;
    }

    case SMP_ENCRYPTION_INFO:
    case SMP_CENTRAL_ID:
    case SMP_IDENTITY_INFO:
    case SMP_IDENTITY_ADDR_INFO:
    case SMP_SIGNING_INFO:
        smp_rx_key_distribution(st, sdu, len);
        break;

    default:
        smp_fail(st, FLIP_BLE_SMP_FAIL_COMMAND_NOT_SUPPORTED);
        break;
    }
}
