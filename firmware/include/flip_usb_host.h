#ifndef FLIP_USB_HOST_H
#define FLIP_USB_HOST_H
/*
 * flip_usb_host.h — USB OTG/host model (portable, host-testable;
 * block H). Research summary in docs/usb-host.md.
 *
 * What is known: the AC791N USB block is a Mentor MUSB core
 * behind JieLi's register window (device stack in
 * hal/flip_usb_jieli.c, proven in the chip emulator), and the
 * Pendel BSP contains a USB host mode that is explicitly
 * beta/experimental, opt-in, forced off in its loaders, and
 * still needing physical testing (reverse-engineering notes
 * 01, sections 9-10). What is NOT known for this board:
 *
 *   - the ID pin: whether the connector exposes it, and
 *     whether anything can read it (OTG role detection);
 *   - VBUS drive: whether the board can source 5 V to a
 *     downstream device at all, and at what current (the
 *     device stack has no VBUS sense wired; our own device
 *     descriptor advertises bus-powered 100 mA);
 *   - the host-mode SIE register map: the JieLi window
 *     remaps the classic MUSB byte map (INTRUSB sits at
 *     index 6 here, not 0x0A), so classic host registers
 *     (DEVCTL, TXTYPE/RXTYPE, host CSR bits) cannot be
 *     assumed at their textbook offsets;
 *   - pull-downs, charge-pump/OTG PHY bits, clock domain.
 *
 * So this module is the complete portable half -- role
 * gating on explicit hardware facts, descriptor parsing,
 * enumeration sequencing, MIDI bulk data path, error and
 * disconnect handling -- with enablement refused until every
 * fact is supplied as known. The default facts are all
 * unknown, so the shipped firmware stays a USB device and
 * the CONNECT screen reports the host role as GATED. A
 * virtual bus (callbacks) stands in for the SIE in tests;
 * the chip HAL would implement the same callbacks once the
 * register facts are traced in the emulator or on hardware.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Hardware facts that must all be known before host mode may
 * be requested. Zeroed = unknown = refused. */
typedef struct {
    bool id_pin_known;      /* ID pin readable on this board */
    bool id_grounded;       /* ...and currently grounded (host) */
    bool vbus_drive_known;  /* 5 V source capability measured */
    bool vbus_drive_ok;     /* ...and it can drive VBUS */
    uint16_t vbus_budget_ma; /* downstream current budget */
    bool host_regs_known;   /* host SIE register map traced */
} flip_usb_host_facts_t;

/* Why host mode is refused (bitmask in the status). */
enum {
    FLIP_USB_HOST_BLOCK_NONE        = 0,
    FLIP_USB_HOST_BLOCK_ID_UNKNOWN  = 1u << 0,
    FLIP_USB_HOST_BLOCK_ID_FLOATING = 1u << 1,
    FLIP_USB_HOST_BLOCK_VBUS_UNKNOWN = 1u << 2,
    FLIP_USB_HOST_BLOCK_VBUS_NONE   = 1u << 3,
    FLIP_USB_HOST_BLOCK_REGS_UNKNOWN = 1u << 4,
    FLIP_USB_HOST_BLOCK_POWER       = 1u << 5 /* device wants
                                                 more than the
                                                 VBUS budget */
};

typedef enum {
    FLIP_USB_ROLE_DEVICE = 0, /* shipped behaviour */
    FLIP_USB_ROLE_HOST_ENUMERATING,
    FLIP_USB_ROLE_HOST_READY,
    FLIP_USB_ROLE_HOST_ERROR    /* disconnect/stall: release
                                   returns to DEVICE */
} flip_usb_role_t;

/* Parsed device plan from device+configuration descriptors. */
typedef struct {
    uint16_t vid, pid;
    uint8_t ep0_max_packet;
    uint8_t config_value;
    uint8_t interface_count;
    uint16_t max_power_ma;    /* bMaxPower * 2 */
    bool self_powered;
    int8_t midi_interface;    /* -1 = none */
    uint8_t midi_bulk_in;     /* endpoint address, 0 = none */
    uint8_t midi_bulk_out;
    uint16_t midi_in_max_packet;
    uint16_t midi_out_max_packet;
    bool has_hid;
    bool has_mass_storage;
    bool has_audio;
} flip_usb_host_plan_t;

/* Virtual bus: what the chip HAL would implement over the
 * SIE. Return codes model the handshakes a host sees. */
typedef enum {
    FLIP_USB_BUS_OK = 0,
    FLIP_USB_BUS_NAK,        /* retryable */
    FLIP_USB_BUS_STALL,      /* fatal for this transfer */
    FLIP_USB_BUS_TIMEOUT,    /* no answer: treat as gone */
    FLIP_USB_BUS_DISCONNECT
} flip_usb_bus_result_t;

typedef struct {
    void *ctx;
    /* EP0 control transfer: setup packet, optional data stage
     * into/out of buf (direction from setup[0] bit 7). */
    flip_usb_bus_result_t (*control)(void *ctx,
                                     const uint8_t setup[8],
                                     uint8_t *buf, uint16_t len,
                                     uint16_t *actual);
    flip_usb_bus_result_t (*bulk_out)(void *ctx, uint8_t ep,
                                      const uint8_t *buf,
                                      uint16_t len);
    flip_usb_bus_result_t (*bulk_in)(void *ctx, uint8_t ep,
                                     uint8_t *buf, uint16_t cap,
                                     uint16_t *actual);
} flip_usb_host_bus_t;

typedef struct {
    flip_usb_role_t role;
    uint32_t blockers;        /* FLIP_USB_HOST_BLOCK_* */
    flip_usb_host_plan_t plan; /* valid in HOST_READY */
    uint32_t enumerations;
    uint32_t nak_retries;
    uint32_t stalls;
    uint32_t disconnects;
    uint32_t midi_rx_packets;
    uint32_t midi_tx_packets;
    uint32_t midi_bad_packets;
} flip_usb_host_status_t;

void flip_usb_host_reset(void);
/* Supply hardware facts (bring-up only; tests script them).
 * Changing facts while HOST_READY releases to DEVICE. */
void flip_usb_host_set_facts(const flip_usb_host_facts_t *facts);
/* Blockers for host mode under the current facts (0 = may
 * request). Pure query, no state change. */
uint32_t flip_usb_host_blockers(void);

/* Parse device (18 B) + configuration descriptors into a
 * plan. Robust against truncated/malformed descriptor
 * chains: every length is bounds-checked, the walk always
 * advances. 0 ok, <0 malformed (plan untouched). */
int flip_usb_host_parse(const uint8_t *device_desc, uint16_t device_len,
                        const uint8_t *config_desc, uint16_t config_len,
                        flip_usb_host_plan_t *plan);

/* Request host role and enumerate the attached device over
 * the virtual bus: device descriptor (8 B, then full),
 * SET_ADDRESS 1, configuration (head, then full into the
 * caller's buffer), parse, VBUS budget check against the
 * plan's max_power_ma, SET_CONFIGURATION. NAKs retry a
 * bounded number of times per step. Returns 0 in HOST_READY,
 * -1 refused by facts/budget (status.blockers says why),
 * -2 bus error (role HOST_ERROR; release to retry). */
int flip_usb_host_enumerate(const flip_usb_host_bus_t *bus,
                            uint8_t *config_buf, uint16_t config_cap);
/* Release host role back to DEVICE (also the error exit). */
void flip_usb_host_release(void);

/* MIDI data path (HOST_READY with a MIDI bulk pair only).
 * poll: one bulk IN packet, split into 4-byte USB-MIDI event
 * packets delivered to rx (the app feeds them to the same
 * handlers as device-mode MIDI). A length that is not a
 * multiple of 4 is counted bad and dropped whole. Returns
 * packets delivered, 0 on NAK/no data, <0 on bus error
 * (role becomes HOST_ERROR). send: one event packet bulk
 * OUT with bounded NAK retry; 0 ok, <0 error. */
typedef void (*flip_usb_host_midi_rx_fn)(void *ctx,
                                         const uint8_t pkt[4]);
int flip_usb_host_midi_poll(const flip_usb_host_bus_t *bus,
                            flip_usb_host_midi_rx_fn rx, void *rx_ctx);
int flip_usb_host_midi_send(const flip_usb_host_bus_t *bus,
                            const uint8_t pkt[4]);

const flip_usb_host_status_t *flip_usb_host_status(void);
const char *flip_usb_role_name(flip_usb_role_t role);

#ifdef __cplusplus
}
#endif
#endif
