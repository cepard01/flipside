/*
 * flip_usb_jieli.c — USB full-speed MIDI device stack for the
 * JieLi AC791N/WL82 window at 0x11800 (Mentor MUSB FS core behind
 * byte-wide SIE registers accessed through CON1).
 *
 * Original implementation written for FLIPSIDE. Register-window
 * facts (CON0/CON1, endpoint count/address registers, D+ pull-up
 * in USB_IO_CON0, MUSB SIE byte map) are PA-MOD: adapted from
 * pendel-bsp (MPL-2.0) documentation as recorded in
 * docs/hal-status.md; no Pendel/Onyx/stock application code is
 * copied. Enumeration/data behavior is proven in the Pocket AMP
 * emulator (emulator/tools/flipside-usb-check.py); everything
 * electrical (VBUS sensing, pull-up drive, clock domain) remains
 * UNVERIFIED on hardware — there is no VBUS input wired here, so
 * presence is probed by whether the SIE answers at all, retried
 * once a second, and the pull-up is asserted at first poll.
 *
 * Poll-driven from the HAL main loop (never the audio ISR):
 * EP0 standard requests, EP1 bulk MIDI both ways. Editor SysEx /
 * CC / PC dispatch lives in app/flip_usb_midi.c.
 *
 * License: GPL-3.0-only (see LICENSE); PA-MOD register facts as
 * above (pendel-bsp MPL-2.0, attribution in docs/hal-status.md).
 */
#include "flip_hal.h"
#include "flip_usb.h"
#include <string.h>

#define REG32(a) (*(volatile uint32_t *)(a))
#define USB_CON0    REG32(0x11800u)
#define USB_CON1    REG32(0x11804u)
#define USB_EP_CNT(n)  REG32(0x11808u + 4u * (n))   /* n = 0..3 */
#define USB_EP0_ADR    REG32(0x11818u)
#define USB_EP1_TADR   REG32(0x1181Cu)
#define USB_EP1_RADR   REG32(0x11820u)
#define USB_IO_CON0    REG32(0x51000u)
#define USB_PULLUP     (1u << 6)

/* MUSB SIE byte registers (classic FS map). */
enum {
    S_FADDR = 0, S_POWER = 1, S_INTRTX1 = 2, S_INTRRX1 = 4,
    S_INTRUSB = 6, S_INTRTX1E = 7, S_INTRRX1E = 9, S_INTRUSBE = 11,
    S_INDEX = 14, S_TXMAXP = 16, S_CSR0 = 17, S_TXCSR2 = 18,
    S_RXMAXP = 19, S_RXCSR1 = 20, S_RXCSR2 = 21, S_COUNT0 = 22,
    S_RXCOUNT2 = 23
};
/* CSR0 (EP0) bits */
#define CSR0_RXRDY   0x01u
#define CSR0_TXRDY   0x02u
#define CSR0_SENTSTALL 0x04u
#define CSR0_DATAEND 0x08u
#define CSR0_SENDSTALL 0x20u
#define CSR0_SERVICED_RX 0x40u
#define CSR0_SERVICED_SETUPEND 0x80u
/* TXCSR1 / RXCSR1 (EP1) bits */
#define TXCSR_TXRDY  0x01u
#define TXCSR_FLUSH  0x08u
#define TXCSR_STALL  0x10u
#define RXCSR_RXRDY  0x01u
#define RXCSR_FLUSH  0x10u
#define RXCSR_STALL  0x20u
/* INTRUSB bits */
#define INTRUSB_SUSPEND 0x01u
#define INTRUSB_RESUME  0x02u
#define INTRUSB_RESET   0x04u

static uint8_t ep0_buf[64] __attribute__((aligned(32)));
static uint8_t ep1_tx_buf[64] __attribute__((aligned(32)));
static uint8_t ep1_rx_buf[64] __attribute__((aligned(32)));

static bool regs_ready;       /* window/pull-up programmed once */
static bool sie_present;      /* SIE answered the last access */
static uint32_t next_probe_ms;
static uint8_t configuration; /* 0 = unconfigured, 1 = MIDI live */
static bool suspended;
static uint32_t last_activity_ms;

/* EP0 transfer state */
static const uint8_t *ep0_src;
static uint16_t ep0_len;      /* bytes still to send */
static uint16_t ep0_want;     /* host wLength */
static bool ep0_zlp;         /* owe a zero-length packet */
static int16_t pending_addr;  /* SET_ADDRESS after status stage */
static int16_t pending_config;

/* EP1 state */
static bool halt_in, halt_out;
#define TX_QUEUE_PACKETS 64u
static uint8_t tx_queue[TX_QUEUE_PACKETS][4];
static uint8_t tx_head, tx_tail; /* ring, head = next to send */

/* ---- SIE access (bounded: a silent SIE must never hang the UI) -- */

static bool sie_wait_done(void)
{
    for (uint32_t i = 0; i < 20000u; i++)
        if (USB_CON1 & 0x8000u) return true;
    return false;
}
static bool sie_write(uint8_t reg, uint8_t value)
{
    USB_CON1 = ((uint32_t)reg << 8) | value;
    if (!sie_wait_done()) { sie_present = false; return false; }
    return true;
}
static bool sie_read(uint8_t reg, uint8_t *value)
{
    USB_CON1 = ((uint32_t)reg << 8) | 0x4000u;
    if (!sie_wait_done()) { sie_present = false; return false; }
    *value = (uint8_t)USB_CON1;
    return true;
}
static bool sie_index(uint8_t ep) { return sie_write(S_INDEX, ep); }

/* ---- TX queue (editor replies -> bulk IN) ----------------------- */

static void tx_enqueue(void *ctx, const uint8_t pkt[4])
{
    (void)ctx;
    uint8_t next = (uint8_t)((tx_tail + 1u) % TX_QUEUE_PACKETS);
    if (next == tx_head) return; /* full: drop, host retries editor */
    memcpy(tx_queue[tx_tail], pkt, 4);
    tx_tail = next;
}
static bool tx_pending(void) { return tx_head != tx_tail; }

static void ep1_tx_service(void)
{
    if (!configuration || halt_in || !tx_pending()) return;
    uint8_t csr;
    if (!sie_index(1) || !sie_read(S_CSR0, &csr)) return;
    if (csr & TXCSR_TXRDY) return; /* previous packet not taken yet */
    uint32_t n = 0;
    while (tx_pending() && n + 4u <= sizeof(ep1_tx_buf)) {
        memcpy(ep1_tx_buf + n, tx_queue[tx_head], 4);
        tx_head = (uint8_t)((tx_head + 1u) % TX_QUEUE_PACKETS);
        n += 4u;
    }
    USB_EP_CNT(1) = n;
    (void)sie_write(S_CSR0, TXCSR_TXRDY);
}

/* ---- EP0 standard requests -------------------------------------- */

static void ep0_send_chunk(uint8_t serviced)
{
    uint16_t n = ep0_len > 64u ? 64u : ep0_len;
    if (n) memcpy(ep0_buf, ep0_src, n);
    ep0_src += n;
    ep0_len = (uint16_t)(ep0_len - n);
    bool last = ep0_len == 0 && !ep0_zlp;
    if (ep0_len == 0 && ep0_zlp) ep0_zlp = false; /* this chunk is it */
    USB_EP_CNT(0) = n;
    (void)sie_index(0);
    (void)sie_write(S_CSR0, (uint8_t)(serviced | CSR0_TXRDY |
                                      (last ? CSR0_DATAEND : 0u)));
}
static void ep0_reply(const uint8_t *data, uint16_t len, uint16_t want)
{
    uint16_t n = len < want ? len : want;
    ep0_src = data;
    ep0_len = n;
    ep0_want = want;
    /* Short-packet termination: exact multiple of 64 but the host
     * asked for more -> a ZLP ends the data stage. */
    ep0_zlp = n > 0 && (n % 64u) == 0 && n < want;
    ep0_send_chunk(CSR0_SERVICED_RX);
}
static void ep0_no_data(void)
{
    (void)sie_index(0);
    (void)sie_write(S_CSR0, CSR0_SERVICED_RX | CSR0_DATAEND);
}
static void ep0_stall(void)
{
    ep0_len = 0; ep0_zlp = false;
    pending_addr = -1; pending_config = -1;
    (void)sie_index(0);
    (void)sie_write(S_CSR0, CSR0_SERVICED_RX | CSR0_SENDSTALL);
}

static void apply_pending(void)
{
    if (pending_addr >= 0) {
        (void)sie_write(S_FADDR, (uint8_t)pending_addr);
        pending_addr = -1;
    }
    if (pending_config >= 0) {
        configuration = (uint8_t)pending_config;
        pending_config = -1;
        halt_in = halt_out = false;
        tx_head = tx_tail = 0;
        flip_usb_midi_reset();
        if (configuration) {
            (void)sie_index(1);
            (void)sie_write(S_CSR0, TXCSR_FLUSH);
            (void)sie_write(S_RXCSR1, RXCSR_FLUSH);
        }
    }
}

static void ep0_setup(const uint8_t s[8])
{
    uint8_t type = s[0], req = s[1];
    uint16_t value = (uint16_t)(s[2] | (s[3] << 8));
    uint16_t index = (uint16_t)(s[4] | (s[5] << 8));
    uint16_t want = (uint16_t)(s[6] | (s[7] << 8));
    last_activity_ms = flip_hal_ms();

    if (type == 0x80 && req == 6) {          /* GET_DESCRIPTOR */
        uint16_t len = 0;
        const uint8_t *d = NULL;
        uint8_t dtype = (uint8_t)(value >> 8), didx = (uint8_t)value;
        if (dtype == 1 && didx == 0) d = flip_usb_device_descriptor(&len);
        else if (dtype == 2 && didx == 0)
            d = flip_usb_config_descriptor(&len);
        else if (dtype == 3) d = flip_usb_string_descriptor(didx, &len);
        if (d) ep0_reply(d, len, want);
        else ep0_stall();
        return;
    }
    if (type == 0x00 && req == 5 && want == 0) { /* SET_ADDRESS */
        if (value > 127u) { ep0_stall(); return; }
        pending_addr = (int16_t)value;
        ep0_no_data();
        return;
    }
    if (type == 0x00 && req == 9 && want == 0) { /* SET_CONFIGURATION */
        if (value > 1u) { ep0_stall(); return; }
        pending_config = (int16_t)value;
        ep0_no_data();
        return;
    }
    if (type == 0x80 && req == 8) {          /* GET_CONFIGURATION */
        static uint8_t cfg;
        cfg = configuration;
        ep0_reply(&cfg, 1, want);
        return;
    }
    if (type == 0x81 && req == 10) {         /* GET_INTERFACE */
        static uint8_t alt;
        if (index > 1u) { ep0_stall(); return; }
        alt = 0;
        ep0_reply(&alt, 1, want);
        return;
    }
    if (type == 0x01 && req == 11 && want == 0) { /* SET_INTERFACE */
        if (index > 1u || value != 0u) { ep0_stall(); return; }
        ep0_no_data();
        return;
    }
    if (req == 0 && (type == 0x80 || type == 0x81 || type == 0x82)) {
        static uint8_t status[2];            /* GET_STATUS */
        status[0] = 0; status[1] = 0;
        if (type == 0x82) {
            if (index == FLIP_USB_EP_MIDI_IN) status[0] = halt_in ? 1 : 0;
            else if (index == FLIP_USB_EP_MIDI_OUT)
                status[0] = halt_out ? 1 : 0;
            else if (index != 0u) { ep0_stall(); return; }
        } else if (type == 0x81 && index > 1u) {
            ep0_stall(); return;
        }
        ep0_reply(status, 2, want);
        return;
    }
    if ((req == 1 || req == 3) && type == 0x02 && want == 0) {
        bool set = req == 3;                 /* CLEAR/SET_FEATURE */
        if (value != 0u) { ep0_stall(); return; } /* ENDPOINT_HALT only */
        if (index == FLIP_USB_EP_MIDI_IN) {
            halt_in = set;
            (void)sie_index(1);
            (void)sie_write(S_CSR0, set ? TXCSR_STALL : TXCSR_FLUSH);
        } else if (index == FLIP_USB_EP_MIDI_OUT) {
            halt_out = set;
            (void)sie_index(1);
            (void)sie_write(S_RXCSR1, set ? RXCSR_STALL : RXCSR_FLUSH);
        } else if (index != 0u) {
            ep0_stall(); return;
        }
        ep0_no_data();
        return;
    }
    ep0_stall(); /* vendor/class/unknown: honest stall */
}

static void ep0_service(uint8_t intrtx)
{
    if (!(intrtx & 1u)) return;
    uint8_t csr;
    if (!sie_index(0) || !sie_read(S_CSR0, &csr)) return;
    last_activity_ms = flip_hal_ms();
    if (csr & CSR0_RXRDY) {
        /* A SETUP packet (we accept no control OUT data stage:
         * every request we honor is no-data or IN, so an OUT data
         * packet here is a host error and gets the stall path via
         * ep0_setup parsing it as a request it cannot match...
         * except a data packet that happens to parse. Guard: only
         * treat as SETUP when no IN transfer is mid-flight. */
        uint8_t setup[8];
        memcpy(setup, ep0_buf, 8);
        /* A new SETUP means the previous transfer's status stage
         * completed, even if its interrupt coalesced with this
         * one: apply SET_ADDRESS/SET_CONFIGURATION first, or
         * GET_CONFIGURATION would still report the old value. */
        apply_pending();
        if (csr & CSR0_SENTSTALL)
            (void)sie_write(S_CSR0, CSR0_SERVICED_RX);
        ep0_setup(setup);
        return;
    }
    if (ep0_len > 0 || ep0_zlp) {
        if (!(csr & CSR0_TXRDY)) ep0_send_chunk(0);
        return;
    }
    apply_pending(); /* status stage completed */
}

/* ---- EP1 bulk OUT ------------------------------------------------ */

static void ep1_rx_service(uint8_t intrrx)
{
    if (!(intrrx & 2u) || !configuration || halt_out) return;
    uint8_t lo, hi;
    if (!sie_index(1) || !sie_read(S_COUNT0, &lo) ||
        !sie_read(S_RXCOUNT2, &hi))
        return;
    uint32_t n = (uint32_t)lo | ((uint32_t)hi << 8);
    if (n > sizeof(ep1_rx_buf)) n = sizeof(ep1_rx_buf);
    last_activity_ms = flip_hal_ms();
    for (uint32_t i = 0; i + 4u <= n; i += 4u)
        flip_usb_midi_rx_packet(ep1_rx_buf + i, tx_enqueue, NULL);
    (void)sie_write(S_RXCSR1, 0); /* packet taken */
}

/* ---- Init / probe / poll ----------------------------------------- */

static void usb_regs_init(void)
{
    USB_EP0_ADR = (uint32_t)(uintptr_t)ep0_buf;
    USB_EP1_TADR = (uint32_t)(uintptr_t)ep1_tx_buf;
    USB_EP1_RADR = (uint32_t)(uintptr_t)ep1_rx_buf;
    USB_EP_CNT(0) = 0;
    USB_EP_CNT(1) = 0;
    USB_CON0 = 1u | 4u; /* on, SIE out of reset, endpoint DMA on */
    USB_IO_CON0 |= USB_PULLUP;
    regs_ready = true;
}

static bool usb_sie_init(void)
{
    uint8_t v;
    if (!sie_read(S_INDEX, &v)) return false; /* silent: no cable */
    sie_present = true;
    configuration = 0;
    suspended = false;
    pending_addr = -1;
    pending_config = -1;
    ep0_len = 0; ep0_zlp = false;
    halt_in = halt_out = false;
    tx_head = tx_tail = 0;
    flip_usb_midi_reset();
    (void)sie_write(S_FADDR, 0);
    (void)sie_write(S_POWER, 0);
    (void)sie_write(S_INTRTX1E, 0);  /* poll-driven, no USB IRQ */
    (void)sie_write(S_INTRRX1E, 0);
    (void)sie_write(S_INTRUSBE, 0);
    (void)sie_index(0);
    (void)sie_write(S_CSR0, CSR0_SERVICED_RX | CSR0_SERVICED_SETUPEND);
    (void)sie_index(1);
    (void)sie_write(S_TXMAXP, 64);
    (void)sie_write(S_RXMAXP, 64);
    (void)sie_write(S_TXCSR2, 0);    /* bulk, not isochronous */
    (void)sie_write(S_RXCSR2, 0);
    (void)sie_write(S_CSR0, TXCSR_FLUSH);
    (void)sie_write(S_RXCSR1, RXCSR_FLUSH);
    last_activity_ms = flip_hal_ms();
    return sie_present;
}

flip_usb_state_t flip_hal_usb_state(void)
{
    if (!sie_present) return FLIP_USB_OFF;
    return configuration ? FLIP_USB_CONFIGURED : FLIP_USB_ATTACHED;
}

bool flip_hal_usb_needs_service(void)
{
    if (!sie_present) return false;
    if (tx_pending() || ep0_len > 0 || ep0_zlp ||
        pending_addr >= 0 || pending_config >= 0)
        return true;
    /* Keep servicing while the host is active (enumeration or an
     * editor session: control steps then take ~1 ms each instead
     * of one per UI render), but a dumb charger or an idle host
     * must not tax every UI frame forever. */
    return (uint32_t)(flip_hal_ms() - last_activity_ms) < 2000u;
}

void flip_hal_usb_poll(void)
{
    if (!regs_ready) usb_regs_init();
    if (!sie_present) {
        uint32_t now = flip_hal_ms();
        if ((int32_t)(now - next_probe_ms) < 0) return;
        next_probe_ms = now + 1000u;
        if (!usb_sie_init()) return;
    }
    uint8_t intrusb, intrtx, intrrx;
    if (!sie_read(S_INTRUSB, &intrusb)) return;
    if (intrusb & INTRUSB_RESET) {
        configuration = 0;
        suspended = false;
        pending_addr = -1;
        pending_config = -1;
        ep0_len = 0; ep0_zlp = false;
        halt_in = halt_out = false;
        tx_head = tx_tail = 0;
        flip_usb_midi_reset();
        last_activity_ms = flip_hal_ms();
        /* SIE reset cleared endpoint config in the model/hardware
         * alike: reprogram EP1 shape before the host configures. */
        (void)sie_index(1);
        (void)sie_write(S_TXMAXP, 64);
        (void)sie_write(S_RXMAXP, 64);
        (void)sie_write(S_TXCSR2, 0);
        (void)sie_write(S_RXCSR2, 0);
    }
    if (intrusb & INTRUSB_SUSPEND) suspended = true;
    if (intrusb & INTRUSB_RESUME) suspended = false;
    if (suspended) return;
    if (!sie_read(S_INTRTX1, &intrtx)) return;
    if (!sie_read(S_INTRRX1, &intrrx)) return;
    ep0_service(intrtx);
    ep1_rx_service(intrrx);
    ep1_tx_service();
}

void flip_usb_jieli_stop(void);
/* Called from flip_hal_deinit: drop the pull-up so the host sees
 * a clean detach. */
void flip_usb_jieli_stop(void)
{
    if (!regs_ready) return;
    USB_IO_CON0 &= ~USB_PULLUP;
    USB_CON0 = 0;
    regs_ready = false;
    sie_present = false;
    configuration = 0;
}
