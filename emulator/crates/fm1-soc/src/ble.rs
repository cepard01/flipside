//! BLE / BT baseband model (original work for the Pocket AMP profile,
//! MIT, same license as the rest of this emulator; see `LICENSE`).
//!
//! What this models, and what it does not:
//!
//! * The register file the stock Pocket AMP firmware programs at boot
//!   (traced 2026-12-23 with `FM1_BLE_TRACE`, see POCKETAMP.md): the
//!   RF block (`0x14000..0x140ff`, stored, in `lib.rs`), the Wi-Fi
//!   MAC/BBP window (`0x30000..0x31fff`, stored except the BBP port
//!   `0x3101c` which reads idle), and the BT baseband window
//!   (`0x20000..0x2ffff`). Baseband words are stored so the firmware's
//!   read-modify-write sequences accumulate as they would on hardware
//!   (before this model they read 0 and every RMW lost the bits it had
//!   just set, e.g. the interrupt enables ended at `0x100` instead of
//!   `0x101`).
//! * The status/acknowledge semantics of the BLE engine words whose
//!   roles are known from the pendel-bsp register facts (MPL-2.0;
//!   facts only, no code copied): interrupt enable `0x28028` (bit n =
//!   event, bit 8+n = RX, per link), acknowledge `0x2802c`
//!   (write-1-to-clear, reads 0), pending `0x28030`, status `0x28038`
//!   (bit 1 busy, bit 7 flag acknowledged by writing bit 6), the
//!   second interrupt group `0x2804c`/`0x28050`, and the per-link
//!   column port `0x2801c`/`0x28020`/`0x28024`
//!   (command = column << 10 | link << 4 | op, op 5 = write, 2 = read).
//!   Event interrupts are IRQ 45, RX interrupts IRQ 29.
//! * A virtual peer (`PeerAction`, injected by the front end, e.g.
//!   `fm1-emu --ble-peer '2000:connect,2200:midi:903c64'`): a scripted
//!   connection event and RX packet delivery. UNVERIFIED semantics,
//!   chosen only from the register facts above: connect pends the
//!   event bit (IPND bit 0, IRQ 45) and the status flag; an RX packet
//!   pends IPND bit 8 (link 0's RX bit, IRQ 29) and the status flag,
//!   queues the payload in the model, and mirrors its length /
//!   sequence / bytes into spare link columns 17.. (the stock
//!   link-open writes columns 0..=16) so a firmware that reads the
//!   column port can see it; IACK bit 8 acknowledges and pops the
//!   queue (re-pending while packets remain). Above that raw queue
//!   the peer also speaks the two GATT-layer shapes a BLE-MIDI
//!   footswitch actually produces, still as model semantics only
//!   (UNVERIFIED against the stock stack, which has never been
//!   observed past its pend/ack ISR): an ATT MTU for the connection
//!   (`PeerAction::Mtu`, default 23, reset on disconnect -- the ATT
//!   default, not a stock measurement) and a characteristic write
//!   (`PeerAction::GattWrite`) fragmented into MTU-3-byte RX packets
//!   queued atomically (a write that does not fit the RX queue whole
//!   is dropped whole, never half-delivered). Firmware column writes
//!   while connected are logged (`tx_column_writes`): the only TX-side
//!   surface this model can observe without inventing a descriptor
//!   format. Where real hardware
//!   puts the payload (RX descriptors in the `.bd_base` RAM window,
//!   programmed at 0x200c0/0x20018/0x2001c/0x200e4/0x2fd40 in the
//!   stock trace) is NOT modeled: no connected-state trace exists,
//!   so inventing a descriptor format would corrupt firmware RAM on
//!   a guess. Instead every modeled-register access while connected
//!   or RX-pending is logged (`isr_accesses`, and `FM1_BLE_TRACE`
//!   shows them with emulated ms) so a stock run says what its ISR
//!   actually reads and acknowledges. Peer actions before
//!   advertising-ready are deferred until the link opens (cap 16);
//!   an RX packet while advertising implies the connection first.
//! * The bring-up state machine the stock firmware's traced sequence
//!   performs: RF enabled (`WL_BTEN` `0x14000` bit 0) -> baseband
//!   ready (BLE block enable `0x2fc80` bit 0 and engine control
//!   `0x28000` bit 0) -> advertising-ready (the firmware's final
//!   link-open column write, column 14 = `0x8000`, with the event
//!   interrupt enabled). In the advertising-ready state the engine
//!   raises a periodic event interrupt (pending bit 0, status flag)
//!   so the firmware's ISR path runs and must acknowledge it.
//!
//! Register/fact inventory, evidence grades and the open questions
//! (advertising payload, pairing, GATT handles, descriptor format,
//! TX path, central role): `emulator/docs/ble-radio.md`. Accesses
//! this model cannot interpret are counted, never silently dropped:
//! unknown column-port ops, columns past the modeled 32, peer RX
//! payloads truncated to the 251-byte LL ceiling, and RX-mirror
//! truncations (the diagnostic mirror holds 24 payload bytes).
//!
//! * A connection-event scheduling model (`ConnSchedule`): anchor
//!   timing, channel selection algorithm #1, slave-latency
//!   skipping and supervision timeout, mirroring the firmware's
//!   portable scheduler (`firmware/app/flip_ble_radio.c`) so the
//!   emulator and firmware agree on when events happen and on
//!   which channel. It is a model of the specification, not of
//!   the AC791N baseband: nothing here programs it into registers
//!   or claims the stock firmware's events follow it (the stock
//!   periodic event above stays as traced).
//!
//! UNVERIFIED: everything about the actual radio — advertising
//! interval and timing (the period here is a round 100 ms), channel
//! behaviour, real RX (IRQ 29 fires only from the virtual peer), the exact
//! meaning of column 14 bit 15, and any register semantics beyond
//! stored readback plus the status words above. This model proves
//! the firmware reaches its advertising setup and services engine
//! events deterministically; it does not prove anything is on air.

use std::collections::VecDeque;

/// BLE engine interrupt (event) and RX interrupt numbers.
pub const IRQ_BLE_EVENT: u8 = 45;
pub const IRQ_BLE_RX: u8 = 29;

/// Advertising event period in milliseconds (UNVERIFIED timing: a
/// round number in the usual BLE advertising range, chosen so the
/// stock ISR is exercised a few times in a scenario run).
pub const ADV_EVENT_MS: u64 = 100;

// Register addresses with modeled semantics (the rest of the baseband
// window is stored verbatim by the SoC).
pub const WL_BTEN: u32 = 0x14000;
pub const BLE_CON: u32 = 0x28000;
pub const BLE_COLCMD: u32 = 0x2801c;
pub const BLE_COLDATA: u32 = 0x28020;
pub const BLE_COLRES: u32 = 0x28024;
pub const BLE_IEN: u32 = 0x28028;
pub const BLE_IACK: u32 = 0x2802c;
pub const BLE_IPND: u32 = 0x28030;
pub const BLE_STAT: u32 = 0x28038;
pub const BLE_G2EN: u32 = 0x2804c;
pub const BLE_G2PND: u32 = 0x28050;
pub const BT_BLE_EN: u32 = 0x2fc80;
/// Self-clearing clock-compare arm: written 1, reads back done (0).
/// The capture word beside it (`0x20020`) reads 0: no clock model.
pub const BT_CLKN_ARM: u32 = 0x2001c;

/// How far the firmware has brought the BLE engine up.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum BleState {
    #[default]
    Off,
    /// `WL_BTEN` bit 0 set: RF/BT domain powered.
    RfEnabled,
    /// BLE block + engine control enabled, link not yet opened.
    BasebandReady,
    /// Link-open column sequence done with the event IRQ enabled:
    /// the firmware believes it is advertising; periodic event
    /// interrupts run from here.
    AdvertisingReady,
    /// A virtual peer connected (`PeerAction::Connect`); periodic
    /// events continue as connection events (UNVERIFIED timing).
    Connected,
}

/// One scripted virtual-peer action (see the module docs; every
/// register semantic here is UNVERIFIED beyond the pendel-bsp facts).
#[derive(Clone, Debug, PartialEq)]
pub enum PeerAction {
    Connect,
    Disconnect,
    /// One raw RX payload (link-layer data as the model queues it).
    Rx(Vec<u8>),
    /// The connection's ATT MTU (23..=517; outside that, dropped).
    /// Applies to later `GattWrite` fragmentation; reset to the ATT
    /// default 23 on disconnect (UNVERIFIED for the stock stack).
    Mtu(u16),
    /// One GATT characteristic write value, fragmented into
    /// MTU-3-byte RX packets (see the module docs).
    GattWrite(Vec<u8>),
}

/// The ATT default MTU, and the largest ATT MTU (a write value is
/// MTU-3 bytes: opcode + handle). Spec constants, not stock facts.
pub const ATT_MTU_DEFAULT: u16 = 23;
pub const ATT_MTU_MAX: u16 = 517;
/// RX packets the peer queue holds before drops are counted.
const RX_QUEUE_MAX: usize = 64;

/// What a peer action did.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PeerOutcome {
    Applied,
    /// Advertising not ready yet: queued until the link opens.
    Deferred,
    /// Empty/oversize-deferred payload, disconnect with no peer, ...
    Dropped,
}

/// Connection parameters for the scheduling model, in wire units
/// (interval 1.25 ms, latency in events, timeout 10 ms) plus the
/// channel map/hop from CONNECT_IND. Specification facts; whether
/// the AC791N baseband is programmed this way is UNVERIFIED.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ConnParams {
    pub interval: u16,
    pub latency: u16,
    pub timeout: u16,
    pub channel_map: [u8; 5],
    pub hop: u8,
}

impl ConnParams {
    /// Spec ranges, including timeout > 2*(1+latency)*interval.
    pub fn valid(&self) -> bool {
        (6..=3200).contains(&self.interval)
            && self.latency <= 499
            && (10..=3200).contains(&self.timeout)
            && (5..=16).contains(&self.hop)
            && self.used_channels() >= 2
            && (self.timeout as u32) * 8
                > 2 * (1 + self.latency as u32) * self.interval as u32
    }
    pub fn used_channels(&self) -> u32 {
        // Only channels 0..=36 exist; mask the spare top bits.
        let mut map = self.channel_map;
        map[4] &= 0x1f;
        map.iter().map(|b| b.count_ones()).sum()
    }
    pub fn interval_us(&self) -> u64 {
        self.interval as u64 * 1250
    }
    pub fn timeout_us(&self) -> u64 {
        self.timeout as u64 * 10_000
    }
}

/// One due connection event from `ConnSchedule::due_events`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ConnEvent {
    pub index: u64,
    pub anchor_us: u64,
    pub channel: u8,
    /// Peripheral skipped this event under slave latency.
    pub skipped_latency: bool,
    /// Supervision timeout expired at this event; the schedule
    /// is disconnected from here on.
    pub supervision_timeout: bool,
}

/// Connection-event scheduler (model): anchors, CSA#1 channel
/// hopping, slave-latency skipping, supervision timeout. Mirrors
/// `flip_ble_radio` in the firmware; time is supplied by the
/// caller in microseconds, never read from a clock.
#[derive(Clone, Debug)]
pub struct ConnSchedule {
    params: ConnParams,
    anchor_us: u64,
    unmapped: u8,
    index: u64,
    latency_skipped: u16,
    last_rx_us: u64,
    connected: bool,
}

impl ConnSchedule {
    pub fn new(params: ConnParams, first_anchor_us: u64, now_us: u64) -> Self {
        ConnSchedule {
            params,
            anchor_us: first_anchor_us,
            unmapped: 0,
            index: 0,
            latency_skipped: 0,
            last_rx_us: now_us,
            connected: true,
        }
    }
    pub fn params(&self) -> ConnParams {
        self.params
    }
    pub fn connected(&self) -> bool {
        self.connected
    }
    pub fn next_anchor_us(&self) -> u64 {
        self.anchor_us
    }
    /// Record a valid peer PDU (resets supervision).
    pub fn note_rx(&mut self, now_us: u64) {
        self.last_rx_us = now_us;
    }
    fn next_channel(&mut self) -> u8 {
        let next = ((self.unmapped as u16 + self.params.hop as u16) % 37) as u8;
        self.unmapped = next;
        if self.params.channel_map[(next >> 3) as usize] & (1 << (next & 7)) != 0 {
            return next;
        }
        let used = self.params.used_channels().max(1);
        let mut index = next as u32 % used;
        for ch in 0..37u8 {
            if self.params.channel_map[(ch >> 3) as usize] & (1 << (ch & 7)) == 0 {
                continue;
            }
            if index == 0 {
                return ch;
            }
            index -= 1;
        }
        next
    }
    /// Every event due at `now_us` (bounded at 1000). The first
    /// event is never latency-skipped; later events skip while
    /// the peripheral has nothing to send, up to the latency.
    /// A supervision expiry is reported once, as the last event.
    pub fn due_events(&mut self, now_us: u64, peripheral_has_data: bool) -> Vec<ConnEvent> {
        let mut out = Vec::new();
        while self.connected && self.anchor_us <= now_us && out.len() < 1000 {
            let anchor = self.anchor_us;
            let channel = self.next_channel();
            self.index += 1;
            self.anchor_us += self.params.interval_us();
            if self.index > 1
                && anchor.saturating_sub(self.last_rx_us) > self.params.timeout_us()
            {
                self.connected = false;
                out.push(ConnEvent {
                    index: self.index,
                    anchor_us: anchor,
                    channel,
                    skipped_latency: false,
                    supervision_timeout: true,
                });
                break;
            }
            let skipped = self.index > 1
                && !peripheral_has_data
                && self.latency_skipped < self.params.latency;
            if skipped {
                self.latency_skipped += 1;
            } else {
                self.latency_skipped = 0;
            }
            out.push(ConnEvent {
                index: self.index,
                anchor_us: anchor,
                channel,
                skipped_latency: skipped,
                supervision_timeout: false,
            });
        }
        out
    }
}

/// A BLE-MIDI packet for one MIDI message: header + timestamp bytes
/// (both timestamp fields zero) then the message, as a BLE-MIDI peer
/// (e.g. a footswitch) would send it above GATT. The baseband model
/// queues it as an RX payload; nothing here claims the stock stack
/// parses it without the connection/GATT state real hardware has.
pub fn ble_midi_packet(msg: &[u8]) -> Vec<u8> {
    let mut v = vec![0x80, 0x80];
    v.extend_from_slice(msg);
    v
}

impl BleState {
    pub fn name(self) -> &'static str {
        match self {
            BleState::Off => "off",
            BleState::RfEnabled => "rf-enabled",
            BleState::BasebandReady => "baseband-ready",
            BleState::AdvertisingReady => "advertising-ready",
            BleState::Connected => "connected",
        }
    }
}

/// Links the column port addresses (link field is 2 bits at [5:4] in
/// the traced writes; the stock firmware uses link 0 only).
const LINKS: usize = 4;
/// Columns per link the model keeps (the stock firmware writes
/// columns 0..=16; a few spare).
const COLUMNS: usize = 32;

#[derive(Clone, Debug)]
pub struct Ble {
    state: BleState,
    /// `WL_BTEN` bit 0, `BT_BLE_EN` bit 0, `BLE_CON` bit 0 as written.
    rf_on: bool,
    block_on: bool,
    engine_on: bool,
    ien: u32,
    ipnd: u32,
    g2en: u32,
    g2pnd: u32,
    /// Status flag (STAT bit 7), set by an engine event, acknowledged
    /// by writing STAT bit 6.
    stat_flag: bool,
    col_data: u32,
    col_res: u32,
    columns: [[u16; COLUMNS]; LINKS],
    /// Advertising events raised so far (a run statistic; the stock
    /// firmware acks each one through IACK).
    pub events: u64,
    /// The state first reached advertising-ready at this emulated ms
    /// (None: never). Set by the SoC, which owns the clock.
    pub advertising_since_ms: Option<u64>,
    /// Virtual peer: connected, RX payloads waiting for IACK bit 8,
    /// and peer actions deferred until advertising-ready.
    peer_connected: bool,
    /// Queued RX payloads with their 1-based sequence numbers (the
    /// mirror's column 19 is the head packet's own sequence).
    rx_queue: VecDeque<(u64, Vec<u8>)>,
    deferred: VecDeque<PeerAction>,
    /// The connection's ATT MTU (peer-layer state, not a register).
    mtu: u16,
    /// Connection-event scheduling model, when a front end has
    /// supplied connection parameters (model state, not a
    /// register; the stock periodic event is unaffected).
    conn: Option<ConnSchedule>,
    /// Peer run statistics for the front-end report.
    pub peer_connects: u64,
    pub peer_disconnects: u64,
    pub rx_packets: u64,
    pub rx_bytes: u64,
    pub rx_acked: u64,
    pub peer_dropped: u64,
    pub gatt_writes: u64,
    pub gatt_fragments: u64,
    /// Column-port commands with an op other than 2 (read) / 5
    /// (write): dropped, but counted (no semantics invented).
    pub column_unknown_ops: u64,
    /// Column-port commands naming a column >= 32 (the modeled
    /// file; the stock firmware uses 0..=16): dropped, counted.
    pub column_out_of_range: u64,
    /// Peer RX payloads truncated to the 251-byte LL ceiling.
    pub rx_truncated: u64,
    /// Head RX packets longer than the 24-byte diagnostic mirror.
    pub mirror_truncated: u64,
    /// Firmware column writes (link, column, value) while a peer was
    /// connected, first 64: the observable TX-side surface (the stock
    /// firmware has never been seen to write one; if it starts, this
    /// is the evidence, not a claimed TX format).
    pub tx_column_writes: Vec<(u8, u8, u16)>,
    /// Modeled-register accesses while connected or RX-pending:
    /// (is_write, addr, value), first 96. What the firmware's ISR
    /// actually touches after a peer event (UNVERIFIED semantics;
    /// this log is the evidence for the next fidelity step).
    pub isr_accesses: Vec<(bool, u32, u32)>,
}

impl Default for Ble {
    fn default() -> Self {
        Ble {
            state: BleState::Off,
            rf_on: false,
            block_on: false,
            engine_on: false,
            ien: 0,
            ipnd: 0,
            g2en: 0,
            g2pnd: 0,
            stat_flag: false,
            col_data: 0,
            col_res: 0,
            columns: [[0; COLUMNS]; LINKS],
            events: 0,
            advertising_since_ms: None,
            peer_connected: false,
            rx_queue: VecDeque::new(),
            deferred: VecDeque::new(),
            mtu: ATT_MTU_DEFAULT,
            conn: None,
            peer_connects: 0,
            peer_disconnects: 0,
            rx_packets: 0,
            rx_bytes: 0,
            rx_acked: 0,
            peer_dropped: 0,
            gatt_writes: 0,
            gatt_fragments: 0,
            column_unknown_ops: 0,
            column_out_of_range: 0,
            rx_truncated: 0,
            mirror_truncated: 0,
            tx_column_writes: Vec::new(),
            isr_accesses: Vec::new(),
        }
    }
}

impl Ble {
    pub fn state(&self) -> BleState {
        self.state
    }

    /// A chip reset: the engine as at power-on, so a post-reset boot
    /// must reach advertising-ready again on its own
    /// (`advertising_since_ms` is the current boot's). The run
    /// statistics and the ISR access log are the host's, not the
    /// chip's -- like the USB recording, they survive the reset, so a
    /// firmware that resets after a peer session still reports it.
    pub fn chip_reset(&mut self) {
        let keep = (self.events, self.peer_connects, self.peer_disconnects,
                    self.rx_packets, self.rx_bytes, self.rx_acked,
                    self.peer_dropped, self.gatt_writes, self.gatt_fragments,
                    self.column_unknown_ops, self.column_out_of_range,
                    self.rx_truncated, self.mirror_truncated,
                    std::mem::take(&mut self.tx_column_writes),
                    std::mem::take(&mut self.isr_accesses));
        *self = Ble::default();
        (self.events, self.peer_connects, self.peer_disconnects,
         self.rx_packets, self.rx_bytes, self.rx_acked,
         self.peer_dropped, self.gatt_writes, self.gatt_fragments,
         self.column_unknown_ops, self.column_out_of_range,
         self.rx_truncated, self.mirror_truncated,
         self.tx_column_writes, self.isr_accesses) = keep;
    }

    fn refresh_state(&mut self) {
        if !self.rf_on {
            // RF domain off before advertising: scripted peer actions
            // deferred for a link that never opened do not survive it
            self.deferred.clear();
        }
        // AdvertisingReady is latched by the column write; the lower
        // states follow the enable bits both ways.
        if matches!(self.state, BleState::AdvertisingReady | BleState::Connected) {
            if !(self.rf_on && self.block_on && self.engine_on) {
                self.state = BleState::Off;
                self.peer_connected = false;
                self.mtu = ATT_MTU_DEFAULT;
                self.rx_queue.clear();
                // power-down leaves nothing pending or scripted behind:
                // no IRQ line asserted, no deferred peer action landing
                // on a later bring-up (model invariant; the register
                // semantics past this stay UNVERIFIED)
                self.ipnd = 0;
                self.stat_flag = false;
                self.deferred.clear();
                self.clear_mirror();
                self.refresh_state();
            }
            return;
        }
        self.state = if self.rf_on && self.block_on && self.engine_on {
            BleState::BasebandReady
        } else if self.rf_on {
            BleState::RfEnabled
        } else {
            BleState::Off
        };
    }

    /// A write to one of the modeled words. Returns true when the
    /// word is modeled here (the SoC must not also store it); false
    /// leaves the SoC's stored-register behaviour in charge.
    pub fn write(&mut self, addr: u32, value: u32) -> bool {
        self.log_isr(true, addr, value);
        match addr {
            WL_BTEN => {
                self.rf_on = value & 1 != 0;
                self.refresh_state();
                false // stored readback too (the firmware RMWs it)
            }
            BT_BLE_EN => {
                self.block_on = value & 1 != 0;
                self.refresh_state();
                false
            }
            BLE_CON => {
                self.engine_on = value & 1 != 0;
                self.refresh_state();
                false
            }
            BLE_COLDATA => {
                self.col_data = value;
                true
            }
            BLE_COLCMD => {
                let op = value & 0xf;
                let link = ((value >> 4) & 0x3) as usize;
                let col = ((value >> 10) & 0x3f) as usize;
                if col >= COLUMNS {
                    self.column_out_of_range += 1;
                } else {
                    match op {
                        5 => {
                            self.columns[link][col] = self.col_data as u16;
                            if self.peer_connected && self.tx_column_writes.len() < 64 {
                                self.tx_column_writes
                                    .push((link as u8, col as u8, self.col_data as u16));
                            }
                            // The stock link-open ends with column 14
                            // bit 15 set (after clearing it) once the
                            // event interrupt is enabled: that is the
                            // advertising-ready transition.
                            if col == 14
                                && self.col_data & 0x8000 != 0
                                && self.state == BleState::BasebandReady
                                && self.ien & 1 != 0
                            {
                                self.state = BleState::AdvertisingReady;
                                // peer actions scripted before the
                                // link opened land now, in order
                                let deferred: Vec<_> = self.deferred.drain(..).collect();
                                for a in deferred {
                                    self.peer_action(a);
                                }
                            }
                        }
                        2 => self.col_res = self.columns[link][col] as u32,
                        _ => self.column_unknown_ops += 1,
                    }
                }
                true
            }
            BLE_IEN => {
                self.ien = value;
                true
            }
            BLE_IACK => {
                // Write-1-to-clear, for both the event (bit n) and RX
                // (bit 8+n) pendings. Acking RX pops one queued peer
                // packet and re-pends while more remain (UNVERIFIED).
                let rx_ack = value & 0x100 != 0 && self.ipnd & 0x100 != 0;
                self.ipnd &= !value;
                if rx_ack {
                    self.rx_queue.pop_front();
                    self.rx_acked += 1;
                    match self.rx_queue.front().cloned() {
                        Some((seq, next)) => {
                            self.ipnd |= 0x100;
                            self.mirror_rx(seq, &next);
                        }
                        None => self.clear_mirror(),
                    }
                }
                true
            }
            BLE_STAT => {
                if value & 0x40 != 0 {
                    self.stat_flag = false;
                }
                true
            }
            BLE_G2EN => {
                // Bit n enables the second group; bit 8+n acknowledges
                // its pending (the enable bits themselves are stored).
                self.g2pnd &= !(value >> 8);
                self.g2en = value & 0xff;
                true
            }
            BLE_IPND | BLE_G2PND | BLE_COLRES | BT_CLKN_ARM => true, // status: writes dropped
            _ => false,
        }
    }

    fn log_isr(&mut self, is_write: bool, addr: u32, value: u32) {
        // RX-pending accesses always (the evidence that matters);
        // plain connection-event accesses only the first few, so the
        // periodic events do not flood the log before an RX lands
        if (self.ipnd & 0x100 != 0
            || (self.peer_connected && self.isr_accesses.len() < 16))
            && matches!(addr, BLE_CON | BLE_COLCMD | BLE_COLDATA | BLE_COLRES | BLE_IEN
                | BLE_IACK | BLE_IPND | BLE_STAT | BLE_G2EN | BLE_G2PND)
            && self.isr_accesses.len() < 96
        {
            self.isr_accesses.push((is_write, addr, value));
        }
    }

    /// A read of one of the modeled words; None = stored readback.
    pub fn read(&mut self, addr: u32) -> Option<u32> {
        let v = match addr {
            BLE_COLDATA => Some(self.col_data),
            BLE_COLRES => Some(self.col_res),
            BLE_IEN => Some(self.ien),
            BLE_IACK => Some(0),
            BLE_IPND => Some(self.ipnd),
            // Busy (bit 1) reads idle: column writes complete at once
            // in this model, as the stock firmware's single STAT read
            // after its column burst expects.
            BLE_STAT => Some(if self.stat_flag { 0x80 } else { 0 }),
            BLE_G2EN => Some(self.g2en),
            BLE_G2PND => Some(self.g2pnd),
            BT_CLKN_ARM => Some(0),
            _ => None,
        };
        if let Some(v) = v {
            self.log_isr(false, addr, v);
        }
        v
    }

    /// One advertising engine event is due: pend the event interrupt
    /// (link 0) and raise the status flag. No-op outside
    /// advertising-ready, so a firmware that never opens a link (or
    /// powers the engine down) sees no spurious interrupts.
    pub fn on_event(&mut self) {
        if !matches!(self.state, BleState::AdvertisingReady | BleState::Connected) {
            return;
        }
        self.ipnd |= 1;
        self.stat_flag = true;
        self.events += 1;
    }

    /// The interrupt lines as (event IRQ 45, RX IRQ 29): pending and
    /// enabled. RX pends only from a virtual peer packet.
    pub fn irq_lines(&self) -> (bool, bool) {
        (self.ipnd & self.ien & 0xff != 0, self.ipnd & self.ien & 0xff00 != 0)
    }

    /// Mirror the head RX packet into spare link-0 columns
    /// 17=len, 18=1 (present), 19=sequence, 20..=bytes packed LE.
    /// UNVERIFIED: a diagnostic exposure, not a hardware claim.
    fn mirror_rx(&mut self, seq: u64, pkt: &[u8]) {
        if pkt.len() > (COLUMNS - 20) * 2 {
            // columns 20..31 hold 24 bytes; column 17 still reports
            // the true length, so the truncation is visible, counted
            self.mirror_truncated += 1;
        }
        // clear first: a shorter packet after a longer one must not
        // leave the previous packet's tail readable in the mirror
        self.clear_mirror();
        self.columns[0][17] = pkt.len() as u16;
        self.columns[0][18] = 1;
        self.columns[0][19] = seq as u16;
        for (i, pair) in pkt.chunks(2).enumerate() {
            if 20 + i >= COLUMNS {
                break;
            }
            self.columns[0][20 + i] =
                pair[0] as u16 | (*pair.get(1).unwrap_or(&0) as u16) << 8;
        }
    }

    /// The RX mirror back to "nothing present" (columns 17..).
    fn clear_mirror(&mut self) {
        for c in &mut self.columns[0][17..] {
            *c = 0;
        }
    }

    /// Queue one RX packet (the caller checked the cap): sequence,
    /// mirror if it becomes the head, RX pending + status flag.
    fn queue_rx(&mut self, pkt: Vec<u8>) {
        if !self.peer_connected {
            self.peer_action(PeerAction::Connect);
        }
        self.rx_packets += 1;
        self.rx_bytes += pkt.len() as u64;
        let head = self.rx_queue.is_empty();
        self.rx_queue.push_back((self.rx_packets, pkt));
        if head {
            let (seq, pkt) = self.rx_queue.front().unwrap().clone();
            self.mirror_rx(seq, &pkt);
        }
        self.ipnd |= 0x100; // link 0 RX, IRQ 29
        self.stat_flag = true;
    }

    /// One virtual-peer action. See the module docs for the
    /// (UNVERIFIED) register semantics.
    pub fn peer_action(&mut self, action: PeerAction) -> PeerOutcome {
        if !matches!(self.state, BleState::AdvertisingReady | BleState::Connected) {
            return match action {
                PeerAction::Disconnect => {
                    self.peer_dropped += 1;
                    PeerOutcome::Dropped
                }
                a if self.deferred.len() < 16 => {
                    self.deferred.push_back(a);
                    PeerOutcome::Deferred
                }
                _ => {
                    self.peer_dropped += 1;
                    PeerOutcome::Dropped
                }
            };
        }
        match action {
            PeerAction::Connect => {
                if !self.peer_connected {
                    self.peer_connected = true;
                    self.peer_connects += 1;
                    self.state = BleState::Connected;
                    self.ipnd |= 1; // connection event, IRQ 45
                    self.stat_flag = true;
                }
                PeerOutcome::Applied
            }
            PeerAction::Disconnect => {
                if !self.peer_connected {
                    self.peer_dropped += 1;
                    return PeerOutcome::Dropped;
                }
                self.peer_connected = false;
                self.peer_disconnects += 1;
                // the ATT MTU is per-connection: back to the default,
                // so a reconnect fragments as a fresh peer would
                self.mtu = ATT_MTU_DEFAULT;
                self.rx_queue.clear();
                self.clear_mirror();
                self.ipnd &= !0x100;
                self.state = BleState::AdvertisingReady;
                self.ipnd |= 1;
                self.stat_flag = true;
                PeerOutcome::Applied
            }
            PeerAction::Rx(mut pkt) => {
                if pkt.is_empty() {
                    self.peer_dropped += 1;
                    return PeerOutcome::Dropped;
                }
                if pkt.len() > 251 {
                    self.rx_truncated += 1;
                }
                pkt.truncate(251); // LL data payload ceiling
                if self.rx_queue.len() >= RX_QUEUE_MAX {
                    // the firmware is not acking: a peer flooding RX
                    // must not grow the queue without bound
                    self.peer_dropped += 1;
                    return PeerOutcome::Dropped;
                }
                self.queue_rx(pkt);
                PeerOutcome::Applied
            }
            PeerAction::Mtu(mtu) => {
                if !(ATT_MTU_DEFAULT..=ATT_MTU_MAX).contains(&mtu) {
                    self.peer_dropped += 1;
                    return PeerOutcome::Dropped;
                }
                if !self.peer_connected {
                    self.peer_action(PeerAction::Connect);
                }
                self.mtu = mtu;
                PeerOutcome::Applied
            }
            PeerAction::GattWrite(value) => {
                if value.is_empty() {
                    self.peer_dropped += 1;
                    return PeerOutcome::Dropped;
                }
                // fragment at the ATT write-value ceiling (MTU-3);
                // atomic against the queue cap: a value that does
                // not fit whole is dropped whole, so the firmware
                // never acks half a characteristic write
                let chunk = (self.mtu - 3) as usize;
                let frags = value.len().div_ceil(chunk);
                if self.rx_queue.len() + frags > RX_QUEUE_MAX {
                    self.peer_dropped += 1;
                    return PeerOutcome::Dropped;
                }
                self.gatt_writes += 1;
                self.gatt_fragments += frags as u64;
                for part in value.chunks(chunk) {
                    self.queue_rx(part.to_vec());
                }
                PeerOutcome::Applied
            }
        }
    }

    /// The connection's ATT MTU (peer-layer state).
    pub fn mtu(&self) -> u16 {
        self.mtu
    }

    pub fn peer_connected(&self) -> bool {
        self.peer_connected
    }

    pub fn rx_queued(&self) -> usize {
        self.rx_queue.len()
    }

    pub fn peer_deferred(&self) -> usize {
        self.deferred.len()
    }

    /// Install/replace the connection-event scheduling model.
    /// Returns false (and keeps the old schedule) for parameters
    /// outside the specification ranges.
    pub fn set_connection_schedule(
        &mut self,
        params: ConnParams,
        first_anchor_us: u64,
        now_us: u64,
    ) -> bool {
        if !params.valid() {
            return false;
        }
        self.conn = Some(ConnSchedule::new(params, first_anchor_us, now_us));
        true
    }

    pub fn connection_schedule(&mut self) -> Option<&mut ConnSchedule> {
        self.conn.as_mut()
    }

    /// One parseable peer report line for the front end.
    pub fn peer_report(&self) -> String {
        let isr: Vec<String> = self.isr_accesses.iter()
            .map(|(w, a, v)| format!("{}{a:#x}:{v:#x}", if *w { "W" } else { "R" }))
            .collect();
        let tx: Vec<String> = self.tx_column_writes.iter()
            .map(|(l, c, v)| format!("{l}:{c}={v:#x}")).collect();
        format!(
            "ble peer connected={} connects={} disconnects={} mtu={} rx_packets={} rx_bytes={} rx_acked={} rx_queued={} deferred={} dropped={} gatt_writes={} gatt_fragments={} col_unknown={} col_range={} rx_truncated={} mirror_truncated={} tx_columns=[{}] isr_accesses=[{}]",
            self.peer_connected, self.peer_connects, self.peer_disconnects, self.mtu,
            self.rx_packets, self.rx_bytes,
            self.rx_acked, self.rx_queued(), self.peer_deferred(), self.peer_dropped,
            self.gatt_writes, self.gatt_fragments,
            self.column_unknown_ops, self.column_out_of_range,
            self.rx_truncated, self.mirror_truncated,
            tx.join(","), isr.join(","))
    }

    /// A column's stored value (tests / bring-up).
    pub fn column(&self, link: usize, col: usize) -> u16 {
        self.columns[link][col]
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The stock bring-up in miniature, in traced order.
    fn bring_up() -> Ble {
        let mut b = Ble::default();
        assert_eq!(b.state(), BleState::Off);
        b.write(WL_BTEN, 0x80);
        b.write(WL_BTEN, 0xc0080);
        assert_eq!(b.state(), BleState::Off, "bit 0 is the enable");
        b.write(WL_BTEN, 0xc0081);
        assert_eq!(b.state(), BleState::RfEnabled);
        b.write(BT_BLE_EN, 1);
        assert_eq!(b.state(), BleState::RfEnabled, "engine still off");
        b.write(BLE_CON, 1);
        assert_eq!(b.state(), BleState::BasebandReady);
        b
    }

    #[test]
    fn advertising_ready_needs_the_column_write_and_the_event_irq() {
        let mut b = bring_up();
        // Column 14 bit 15 without the event interrupt enabled: the
        // firmware is not ready to service the engine yet.
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::BasebandReady);
        // Enable event + RX (the stock RMW result, 0x101), clear then
        // set column 14 as the stock link-open does.
        b.write(BLE_IEN, 0x101);
        b.write(BLE_COLDATA, 0);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::BasebandReady);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::AdvertisingReady);
        assert_eq!(b.column(0, 14), 0x8000);
    }

    /// The stock link-open column burst, replayed verbatim
    /// (FM1_BLE_TRACE, stock package, 2026-12-23: identical 28
    /// writes at 1242 ms in peer and no-peer runs). Only the final
    /// write (column 14 = 0x8000, after clearing it) may flip the
    /// model to advertising-ready; the earlier column-14 value
    /// (0x0320), column 1 bit 15 and column 15 0xc000 must not.
    /// Column meanings beyond that stay UNVERIFIED -- this pins
    /// the traced sequence and the final column state, nothing
    /// about what the values mean on air.
    #[test]
    fn stock_link_open_column_burst_replayed_verbatim() {
        let mut b = bring_up();
        b.write(BLE_IEN, 0x101);
        let burst: [(u32, u32); 28] = [
            (0, 0), (1, 0), (2, 0), (3, 0), (4, 0), (5, 0), (6, 0),
            (7, 0), (8, 0), (9, 0), (10, 0), (11, 0), (12, 0),
            (13, 0), (14, 0), (15, 0), (16, 0), (14, 0x0320),
            (1, 0x8000), (15, 0xc000), (8, 0x41a5), (6, 0x2000),
            (2, 0), (7, 0), (0, 0), (14, 0), (0, 0), (14, 0x8000),
        ];
        for (i, (col, value)) in burst.iter().enumerate() {
            b.write(BLE_COLDATA, *value);
            b.write(BLE_COLCMD, col << 10 | 5);
            let want = if i + 1 == burst.len() {
                BleState::AdvertisingReady
            } else {
                BleState::BasebandReady
            };
            assert_eq!(b.state(), want, "after burst write {i} (col {col})");
        }
        let want_cols: [u16; 17] = [
            0, 0x8000, 0, 0, 0, 0, 0x2000, 0, 0x41a5, 0, 0, 0, 0, 0,
            0x8000, 0xc000, 0,
        ];
        for (col, want) in want_cols.iter().enumerate() {
            assert_eq!(b.column(0, col), *want, "final column {col}");
        }
        assert_eq!(b.column_unknown_ops, 0);
        assert_eq!(b.column_out_of_range, 0);
    }

    #[test]
    fn event_pends_until_acknowledged() {
        let mut b = bring_up();
        b.write(BLE_IEN, 0x101);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.irq_lines(), (false, false));
        b.on_event();
        assert_eq!(b.events, 1);
        assert_eq!(b.read(BLE_IPND), Some(1));
        assert_eq!(b.read(BLE_STAT), Some(0x80), "flag set, not busy");
        assert_eq!(b.irq_lines(), (true, false), "event IRQ 45, no RX");
        // Acknowledge: IACK write-1-to-clear, STAT bit 6 for the flag.
        b.write(BLE_IACK, 1);
        assert_eq!(b.read(BLE_IPND), Some(0));
        assert_eq!(b.irq_lines(), (false, false));
        assert_eq!(b.read(BLE_IACK), Some(0), "IACK reads 0");
        b.write(BLE_STAT, 0x40);
        assert_eq!(b.read(BLE_STAT), Some(0));
        // The next event pends again (periodic while advertising).
        b.on_event();
        assert_eq!(b.irq_lines(), (true, false));
    }

    #[test]
    fn no_events_before_advertising_or_after_power_down() {
        let mut b = bring_up();
        b.on_event();
        assert_eq!(b.events, 0);
        b.write(BLE_IEN, 1);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::AdvertisingReady);
        b.write(WL_BTEN, 0);
        assert_eq!(b.state(), BleState::Off);
        b.on_event();
        assert_eq!(b.events, 0, "powered down: no spurious events");
    }

    #[test]
    fn column_port_reads_back_what_was_written() {
        let mut b = bring_up();
        b.write(BLE_COLDATA, 0x41a5);
        b.write(BLE_COLCMD, 6 << 10 | 5);
        b.write(BLE_COLCMD, 6 << 10 | 2);
        assert_eq!(b.read(BLE_COLRES), Some(0x41a5));
        // Another link's columns are separate.
        b.write(BLE_COLCMD, 6 << 10 | 1 << 4 | 2);
        assert_eq!(b.read(BLE_COLRES), Some(0));
    }

    #[test]
    fn second_group_acknowledge_and_status_writes() {
        let mut b = bring_up();
        b.g2pnd = 0x1; // as if the second group had pended
        assert_eq!(b.read(BLE_G2PND), Some(1));
        b.write(BLE_G2EN, 0x101); // enable bit 0, ack bit 8
        assert_eq!(b.read(BLE_G2PND), Some(0));
        assert_eq!(b.read(BLE_G2EN), Some(1), "ack bits are not stored");
        // Status words ignore writes; the clock-compare arm self-clears.
        b.write(BLE_IPND, 0xffff);
        assert_eq!(b.read(BLE_IPND), Some(0));
        b.write(BT_CLKN_ARM, 1);
        assert_eq!(b.read(BT_CLKN_ARM), Some(0));
    }

    fn advertising() -> Ble {
        let mut b = bring_up();
        b.write(BLE_IEN, 0x101);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::AdvertisingReady);
        b
    }

    #[test]
    fn peer_connect_and_rx_pend_irq29_until_acked() {
        let mut b = advertising();
        assert_eq!(b.peer_action(PeerAction::Connect), PeerOutcome::Applied);
        assert_eq!(b.state(), BleState::Connected);
        assert_eq!(b.read(BLE_IPND), Some(1), "connection event bit");
        assert_eq!(b.irq_lines(), (true, false));
        b.write(BLE_IACK, 1);
        b.write(BLE_STAT, 0x40);
        // Two RX packets queue; IRQ 29 pends until both are acked.
        let note = ble_midi_packet(&[0x90, 60, 100]);
        assert_eq!(note, [0x80, 0x80, 0x90, 60, 100]);
        assert_eq!(b.peer_action(PeerAction::Rx(note.clone())), PeerOutcome::Applied);
        assert_eq!(b.peer_action(PeerAction::Rx(vec![0x01, 0x02])), PeerOutcome::Applied);
        assert_eq!(b.read(BLE_IPND), Some(0x100), "RX bit 8");
        assert_eq!(b.read(BLE_STAT), Some(0x80));
        assert_eq!(b.irq_lines(), (false, true), "IRQ 29, not 45");
        // Payload mirrored into spare columns 17.. (UNVERIFIED).
        assert_eq!(b.column(0, 17), note.len() as u16);
        assert_eq!(b.column(0, 20), 0x8080);
        b.write(BLE_IACK, 0x100);
        assert_eq!((b.rx_acked, b.rx_queued()), (1, 1));
        assert_eq!(b.read(BLE_IPND), Some(0x100), "second packet re-pends");
        assert_eq!(b.column(0, 17), 2, "mirror follows the queue head");
        b.write(BLE_IACK, 0x100);
        assert_eq!(b.irq_lines(), (false, false));
        // The ISR's modeled accesses were logged for the report.
        assert!(b.isr_accesses.iter().any(|&(w, a, v)| !w && a == BLE_IPND && v == 0x100));
        assert!(b.peer_report().contains("rx_packets=2"));
        // Periodic events continue while connected; disconnect returns
        // to advertising with an event pending.
        b.on_event();
        assert_eq!(b.events, 1);
        assert_eq!(b.peer_action(PeerAction::Disconnect), PeerOutcome::Applied);
        assert_eq!(b.state(), BleState::AdvertisingReady);
        assert!(!b.peer_connected());
    }

    #[test]
    fn peer_actions_defer_until_advertising_and_rx_implies_connect() {
        let mut b = bring_up();
        assert_eq!(b.peer_action(PeerAction::Rx(vec![0xaa])), PeerOutcome::Deferred);
        assert_eq!(b.irq_lines(), (false, false), "nothing pends early");
        b.write(BLE_IEN, 0x101);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::Connected, "deferred RX connected first");
        assert_eq!(b.irq_lines(), (true, true), "connect event + RX");
        assert_eq!(b.peer_action(PeerAction::Rx(vec![])), PeerOutcome::Dropped);
        // Power-down drops the peer; no spurious RX afterwards.
        b.write(WL_BTEN, 0);
        assert_eq!(b.state(), BleState::Off);
        assert!(!b.peer_connected());
        assert_eq!(b.rx_queued(), 0);
    }

    #[test]
    fn an_unacked_rx_flood_is_capped_and_counted() {
        let mut b = advertising();
        for _ in 0..64 {
            assert_eq!(b.peer_action(PeerAction::Rx(vec![0xaa])), PeerOutcome::Applied);
        }
        assert_eq!(b.peer_action(PeerAction::Rx(vec![0xaa])), PeerOutcome::Dropped);
        assert_eq!(b.rx_queued(), 64);
        assert_eq!(b.peer_dropped, 1);
    }

    #[test]
    fn peer_edge_cases_are_dropped_or_idempotent() {
        let mut b = advertising();
        // disconnect with no peer, and a second connect: dropped / no-op
        assert_eq!(b.peer_action(PeerAction::Disconnect), PeerOutcome::Dropped);
        assert_eq!(b.peer_action(PeerAction::Connect), PeerOutcome::Applied);
        assert_eq!(b.peer_action(PeerAction::Connect), PeerOutcome::Applied);
        assert_eq!(b.peer_connects, 1, "double connect counts once");
        // an oversize payload truncates to the LL ceiling, counted as sent
        assert_eq!(b.peer_action(PeerAction::Rx(vec![0x5a; 300])), PeerOutcome::Applied);
        assert_eq!(b.column(0, 17), 251);
        assert_eq!(b.rx_bytes, 251);
        // acking with nothing pending pops nothing
        b.write(BLE_IACK, 0x100);
        assert_eq!(b.rx_acked, 1);
        b.write(BLE_IACK, 0x100);
        assert_eq!(b.rx_acked, 1, "no packet, no ack");
        assert_eq!(b.column(0, 18), 0, "mirror cleared once the queue empties");
        // disconnect with a queued packet drops it and its pending bit
        b.peer_action(PeerAction::Rx(vec![1, 2, 3]));
        assert_eq!(b.read(BLE_IPND).unwrap() & 0x100, 0x100);
        assert_eq!(b.peer_action(PeerAction::Disconnect), PeerOutcome::Applied);
        assert_eq!((b.rx_queued(), b.column(0, 17)), (0, 0));
        assert_eq!(b.read(BLE_IPND).unwrap() & 0x100, 0);
    }

    #[test]
    fn rx_mirror_never_shows_the_previous_packets_tail() {
        let mut b = advertising();
        b.peer_action(PeerAction::Rx(vec![0xaa; 10]));
        b.peer_action(PeerAction::Rx(vec![0x11, 0x22]));
        assert_eq!(b.column(0, 19), 1, "head packet's own sequence");
        assert_eq!(b.column(0, 24), 0xaaaa);
        b.write(BLE_IACK, 0x100);
        assert_eq!(b.column(0, 17), 2);
        assert_eq!(b.column(0, 19), 2, "sequence follows the queue head");
        assert_eq!(b.column(0, 20), 0x2211);
        assert_eq!(b.column(0, 21), 0, "no stale tail past the short packet");
        assert_eq!(b.column(0, 24), 0);
    }

    #[test]
    fn deferred_peer_actions_are_capped_and_die_with_power_down() {
        let mut b = bring_up();
        for _ in 0..16 {
            assert_eq!(b.peer_action(PeerAction::Connect), PeerOutcome::Deferred);
        }
        assert_eq!(b.peer_action(PeerAction::Connect), PeerOutcome::Dropped, "cap 16");
        assert_eq!(b.peer_deferred(), 16);
        // power down and back up: the scripted actions must not land
        b.write(WL_BTEN, 0);
        assert_eq!(b.peer_deferred(), 0);
        b.write(WL_BTEN, 0xc0081);
        b.write(BLE_IEN, 0x101);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::AdvertisingReady, "not connected by stale script");
        assert_eq!(b.peer_connects, 0);
        // power-down with a pending RX leaves no IRQ line asserted
        b.peer_action(PeerAction::Rx(vec![9]));
        assert_eq!(b.irq_lines(), (true, true));
        b.write(WL_BTEN, 0);
        assert_eq!(b.irq_lines(), (false, false));
        assert_eq!(b.read(BLE_STAT), Some(0));
    }

    #[test]
    fn gatt_write_fragments_at_the_mtu_and_reassembles_by_ack_order() {
        let mut b = advertising();
        // default MTU 23: a 41-byte write value is 20+20+1
        let value: Vec<u8> = (0..41u8).collect();
        assert_eq!(b.peer_action(PeerAction::GattWrite(value.clone())), PeerOutcome::Applied);
        assert_eq!((b.gatt_writes, b.gatt_fragments, b.rx_queued()), (1, 3, 3));
        assert_eq!(b.column(0, 17), 20, "head fragment at MTU-3");
        let mut got = Vec::new();
        for want_len in [20u16, 20, 1] {
            assert_eq!(b.column(0, 17), want_len);
            for i in 0..want_len as usize {
                let w = b.column(0, 20 + i / 2);
                got.push(if i % 2 == 0 { w as u8 } else { (w >> 8) as u8 });
            }
            b.write(BLE_IACK, 0x100);
        }
        assert_eq!(got, value, "fragments in order are the write value");
        assert_eq!(b.rx_acked, 3);
        // an exact-boundary write is one fragment, not two
        assert_eq!(b.peer_action(PeerAction::GattWrite(vec![7; 20])), PeerOutcome::Applied);
        assert_eq!(b.rx_queued(), 1);
        b.write(BLE_IACK, 0x100);
        // a negotiated MTU widens the fragments; an out-of-range
        // MTU is dropped and the old one stands
        assert_eq!(b.peer_action(PeerAction::Mtu(100)), PeerOutcome::Applied);
        assert_eq!(b.mtu(), 100);
        assert_eq!(b.peer_action(PeerAction::Mtu(22)), PeerOutcome::Dropped);
        assert_eq!(b.peer_action(PeerAction::Mtu(518)), PeerOutcome::Dropped);
        assert_eq!(b.mtu(), 100);
        assert_eq!(b.peer_action(PeerAction::GattWrite(vec![9; 97])), PeerOutcome::Applied);
        assert_eq!(b.rx_queued(), 1, "97 bytes fit MTU 100 whole");
        // disconnect resets the MTU; reconnect fragments at 23 again
        assert_eq!(b.peer_action(PeerAction::Disconnect), PeerOutcome::Applied);
        assert_eq!((b.peer_disconnects, b.mtu()), (1, ATT_MTU_DEFAULT));
        assert_eq!(b.peer_action(PeerAction::GattWrite(vec![1; 21])), PeerOutcome::Applied);
        assert_eq!(b.rx_queued(), 2, "21 bytes at the default MTU: 20+1");
        assert_eq!(b.peer_connects, 2, "the write implied the reconnect");
    }

    #[test]
    fn a_gatt_write_that_does_not_fit_the_queue_is_dropped_whole() {
        let mut b = advertising();
        for _ in 0..63 {
            b.peer_action(PeerAction::Rx(vec![0xaa]));
        }
        // 2 fragments, 1 slot: nothing of it is queued
        assert_eq!(b.peer_action(PeerAction::GattWrite(vec![1; 21])), PeerOutcome::Dropped);
        assert_eq!((b.rx_queued(), b.gatt_writes), (63, 0));
        assert_eq!(b.peer_action(PeerAction::GattWrite(vec![])), PeerOutcome::Dropped);
        // deferred GATT/MTU actions land in script order at link-open
        let mut b = bring_up();
        assert_eq!(b.peer_action(PeerAction::Mtu(50)), PeerOutcome::Deferred);
        assert_eq!(b.peer_action(PeerAction::GattWrite(vec![2; 47])), PeerOutcome::Deferred);
        b.write(BLE_IEN, 0x101);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!((b.mtu(), b.rx_queued()), (50, 1), "MTU applied before the write");
    }

    #[test]
    fn column_writes_while_connected_are_the_tx_evidence_log() {
        let mut b = advertising();
        b.write(BLE_COLDATA, 0x1234);
        b.write(BLE_COLCMD, 3 << 10 | 5);
        assert!(b.tx_column_writes.is_empty(), "not connected: bring-up, not TX");
        b.peer_action(PeerAction::Connect);
        b.write(BLE_COLDATA, 0x5678);
        b.write(BLE_COLCMD, 3 << 10 | 1 << 4 | 5);
        assert_eq!(b.tx_column_writes, [(1, 3, 0x5678)]);
        assert!(b.peer_report().contains("tx_columns=[1:3=0x5678]"));
        assert!(b.peer_report().contains("mtu=23"));
    }

    #[test]
    fn uninterpretable_accesses_are_counted_not_silent() {
        let mut b = advertising();
        // unknown column op, and a column past the modeled file
        b.write(BLE_COLCMD, 3 << 10 | 7);
        b.write(BLE_COLCMD, 40 << 10 | 5);
        b.write(BLE_COLCMD, 63 << 10 | 2);
        assert_eq!((b.column_unknown_ops, b.column_out_of_range), (1, 2));
        assert_eq!(b.column(0, 3), 0, "unknown op wrote nothing");
        // oversize peer RX: truncated to 251, mirror holds 24 bytes,
        // column 17 still reports the true (truncated) length
        b.peer_action(PeerAction::Rx(vec![0x5a; 300]));
        assert_eq!((b.rx_truncated, b.mirror_truncated), (1, 1));
        assert_eq!(b.column(0, 17), 251);
        let report = b.peer_report();
        for field in ["col_unknown=1", "col_range=2", "rx_truncated=1",
                      "mirror_truncated=1"] {
            assert!(report.contains(field), "{field} in {report}");
        }
        // the counters are run statistics: they survive chip reset
        b.chip_reset();
        assert_eq!((b.column_unknown_ops, b.rx_truncated), (1, 1));
    }

    #[test]
    fn model_rules_that_are_not_hardware_claims() {
        // Pinned so a change is deliberate; each is a model rule with
        // no connected-state trace behind it (docs/ble-radio.md):
        // the second interrupt group never pends on its own, STAT
        // busy (bit 1) never reads set, clearing column 14 after
        // link-open does not leave advertising-ready, and masking
        // IEN drops the IRQ line while the pending bit remains.
        let mut b = advertising();
        b.on_event();
        b.peer_action(PeerAction::Rx(vec![1]));
        assert_eq!(b.read(BLE_G2PND), Some(0));
        assert_eq!(b.read(BLE_STAT).unwrap() & 0x02, 0, "never busy");
        b.write(BLE_COLDATA, 0);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        assert_eq!(b.state(), BleState::Connected, "latched (RX implied connect)");
        assert_eq!(b.irq_lines(), (true, true));
        b.write(BLE_IEN, 0);
        assert_eq!(b.irq_lines(), (false, false), "masked");
        assert_eq!(b.read(BLE_IPND), Some(0x101), "still pending");
    }

    #[test]
    fn chip_reset_returns_to_off() {
        let mut b = bring_up();
        b.write(BLE_IEN, 1);
        b.write(BLE_COLDATA, 0x8000);
        b.write(BLE_COLCMD, 14 << 10 | 5);
        b.on_event();
        b.peer_action(PeerAction::Rx(vec![1, 2]));
        b.chip_reset();
        assert_eq!(b.state(), BleState::Off);
        assert_eq!(b.read(BLE_IEN), Some(0));
        assert_eq!(b.irq_lines(), (false, false));
        assert_eq!(b.advertising_since_ms, None, "current boot has not advertised");
        // run statistics are the host's: they survive the reset
        assert_eq!((b.events, b.peer_connects, b.rx_packets, b.rx_bytes), (1, 1, 1, 2));
        assert!(!b.peer_connected());
        assert_eq!(b.rx_queued(), 0);
    }

    #[test]
    fn conn_schedule_channels_latency_supervision() {
        let params = ConnParams {
            interval: 24, // 30 ms
            latency: 2,
            timeout: 200, // 2 s
            channel_map: [0xff, 0xff, 0xff, 0xff, 0x1f],
            hop: 5,
        };
        assert!(params.valid());
        let mut sched = ConnSchedule::new(params, 30_000, 0);
        // CSA#1 full map, hop 5: 5,10,...,35,3; first event is
        // never latency-skipped, the next two skip while idle.
        let events = sched.due_events(90_000, false);
        assert_eq!(events.len(), 3);
        assert_eq!(
            events.iter().map(|e| e.channel).collect::<Vec<_>>(),
            vec![5, 10, 15]
        );
        assert_eq!(
            events.iter().map(|e| e.skipped_latency).collect::<Vec<_>>(),
            vec![false, true, true]
        );
        // Peripheral data ends the skipping.
        let events = sched.due_events(120_000, true);
        assert_eq!(events.len(), 1);
        assert!(!events[0].skipped_latency);
        assert_eq!(events[0].channel, 20);
        // Supervision: no RX for over 2 s disconnects, once.
        sched.note_rx(120_000);
        let events = sched.due_events(120_000 + 2_100_000, true);
        assert!(events.last().unwrap().supervision_timeout);
        assert!(!sched.connected());
        assert!(sched.due_events(9_999_999, true).is_empty());
        // Invalid parameters are refused by the Ble wrapper.
        let mut b = Ble::default();
        let bad = ConnParams { hop: 3, ..params };
        assert!(!b.set_connection_schedule(bad, 0, 0));
        assert!(b.connection_schedule().is_none());
        assert!(b.set_connection_schedule(params, 30_000, 0));
        assert!(b.connection_schedule().is_some());
    }
}
