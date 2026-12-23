/*
 * flip_proto.c — Editor protocol framing/parser (base).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_proto.h"
#include <string.h>
uint16_t flip_proto_crc16(const uint8_t *data, uint32_t len)
{
    if (!data) return 0;
    uint16_t crc = 0xFFFF;
    for (uint32_t i = 0; i < len; i++) {
        crc = (uint16_t)(crc ^ ((uint16_t)data[i] << 8));
        for (int b = 0; b < 8; b++)
            crc = (uint16_t)((crc & 0x8000) ? ((crc << 1) ^ 0x1021)
                                            : (crc << 1));
    }
    return crc;
}
void flip_proto_init(flip_proto_parser_t *p)
{
    if (p) memset(p, 0, sizeof(*p));
}
enum { ST_IDLE, ST_F, ST_S, ST_VER, ST_CMD, ST_LEN_LO, ST_LEN_HI,
       ST_PAYLOAD, ST_CRC_LO, ST_CRC_HI, ST_END };
bool flip_proto_feed(flip_proto_parser_t *p, uint8_t byte,
                     flip_proto_msg_t *out)
{
    if (!p || !out) return false;
    switch (p->state) {
    case ST_IDLE: if (byte == 0xF0) p->state = ST_F; break;
    case ST_F: p->state = (byte == 'F') ? ST_S : ST_IDLE; break;
    case ST_S: p->state = (byte == 'S') ? ST_VER : ST_IDLE; break;
    case ST_VER:
        if (byte != FLIP_PROTO_VERSION) { p->frames_bad++; p->state = ST_IDLE; }
        else p->state = ST_CMD;
        break;
    case ST_CMD: p->cmd = byte; p->state = ST_LEN_LO; break;
    case ST_LEN_LO: p->len = byte; p->state = ST_LEN_HI; break;
    case ST_LEN_HI:
        p->len = (uint16_t)(p->len | ((uint16_t)byte << 8));
        if (p->len > FLIP_PROTO_MAX_PAYLOAD) {
            p->frames_bad++; p->state = ST_IDLE;
        } else {
            p->pos = 0;
            p->state = p->len ? ST_PAYLOAD : ST_CRC_LO;
        }
        break;
    case ST_PAYLOAD:
        p->payload[p->pos++] = byte;
        if (p->pos >= p->len) p->state = ST_CRC_LO;
        break;
    case ST_CRC_LO: p->crc_rx = byte; p->state = ST_CRC_HI; break;
    case ST_CRC_HI:
        p->crc_rx = (uint16_t)(p->crc_rx | ((uint16_t)byte << 8));
        p->state = ST_END;
        break;
    case ST_END: {
        p->state = ST_IDLE;
        if (byte != 0xF7) { p->frames_bad++; break; }
        uint8_t hdr[4] = { FLIP_PROTO_VERSION, p->cmd,
                           (uint8_t)p->len, (uint8_t)(p->len >> 8) };
        uint16_t crc = flip_proto_crc16(hdr, 4);
        /* continue CRC over payload without a second buffer copy */
        for (uint16_t i = 0; i < p->len; i++) {
            crc = (uint16_t)(crc ^ ((uint16_t)p->payload[i] << 8));
            for (int b = 0; b < 8; b++)
                crc = (uint16_t)((crc & 0x8000) ? ((crc << 1) ^ 0x1021)
                                                : (crc << 1));
        }
        if (crc != p->crc_rx) { p->frames_bad++; break; }
        out->cmd = p->cmd; out->len = p->len;
        memcpy(out->payload, p->payload, p->len);
        p->frames_ok++;
        return true;
    }
    default: p->state = ST_IDLE; break;
    }
    return false;
}
uint16_t flip_proto_pack7(const uint8_t *src, uint16_t len,
                          uint8_t *dst, uint16_t cap)
{
    if (!src || !dst) return 0;
    uint16_t pos = 0;
    for (uint16_t i = 0; i < len; i += 7) {
        uint16_t n = (uint16_t)(len - i);
        if (n > 7) n = 7;
        if (pos + 1 + n > cap) return 0;
        uint8_t hdr = 0;
        for (uint16_t j = 0; j < n; j++)
            if (src[i + j] & 0x80u) hdr |= (uint8_t)(1u << j);
        dst[pos++] = hdr;
        for (uint16_t j = 0; j < n; j++)
            dst[pos++] = (uint8_t)(src[i + j] & 0x7Fu);
    }
    return pos;
}
uint16_t flip_proto_unpack7(const uint8_t *src, uint16_t len,
                            uint8_t *dst, uint16_t cap)
{
    if (!src || !dst) return 0;
    uint16_t pos = 0, i = 0;
    while (i < len) {
        uint8_t hdr = src[i++];
        if (hdr & 0x80u) return 0;
        uint16_t n = (uint16_t)(len - i);
        if (n > 7) n = 7;
        if (pos + n > cap) return 0;
        for (uint16_t j = 0; j < n; j++) {
            uint8_t b = src[i + j];
            if (b & 0x80u) return 0;
            dst[pos++] = (uint8_t)(b | ((hdr & (1u << j)) ? 0x80u : 0u));
        }
        i = (uint16_t)(i + n);
    }
    return pos;
}
int flip_proto_encode(uint8_t cmd, const uint8_t *payload, uint16_t len,
                      uint8_t *out, uint32_t out_cap)
{
    if (!out || len > FLIP_PROTO_MAX_PAYLOAD || (len && !payload)) return -1;
    uint32_t need = 7u + len + 2u + 1u;
    if (out_cap < need) return -1;
    uint32_t pos = 0;
    out[pos++] = 0xF0; out[pos++] = 'F'; out[pos++] = 'S';
    out[pos++] = FLIP_PROTO_VERSION; out[pos++] = cmd;
    out[pos++] = (uint8_t)len; out[pos++] = (uint8_t)(len >> 8);
    if (len) memcpy(out + pos, payload, len);
    pos += len;
    uint16_t crc = flip_proto_crc16(out + 3, 4u + len);
    out[pos++] = (uint8_t)crc; out[pos++] = (uint8_t)(crc >> 8);
    out[pos++] = 0xF7;
    return (int)pos;
}
