//! USB0: the FM-1's full-speed device controller, and a host at the other end of the cable.
//!
//! The controller is a Mentor MUSB core (the classic FS byte map) behind JieLi's register
//! window at 0x11800 (Felucca's hal/fm1_usb.h is the reference, and its src/usb.c, which runs
//! on real FM-1s, the behaviour this follows):
//!   0x11800 CON0   bit 0 on, bit 2 SIE out of reset (USB_NRST), bits 3..5 set at attach,
//!                  bits 10/11 enable SOF/SIE interrupts, bit 12 write = clear SOF pending,
//!                  bits 13/14 SOF/SIE pending, bits 19.. endpoint
//!                  DMA off (cleared = on)
//!   0x11804 CON1   the SIE's registers, one byte at a time: write (r << 8) | v, or
//!                  (r << 8) | 0x4000 to read; bit 15 reads "done", the low byte the data
//!   0x11808 + 4n   EP_CNT(n), n = 0..3: bytes of the IN packet to send (written last)
//!   0x11818        EP0_ADR: EP0's buffer, both directions
//!   0x1181C + 8(n-1) / 0x11820 + 8(n-1)  EP n's IN (TADR) / OUT (RADR) buffer, n = 1..3
//!   0x11834 / 0x11838 / 0x1183C  EP4's count / IN / OUT buffer
//! and the D+ pull-up in USB_IO_CON0 (0x51000 bit 6): attached when it and CON0 bit 0 are set.
//! The endpoints move their packets straight to and from RAM (the buffers above).
//!
//! The SIE is in the USB clock domain, and every access is a round trip that takes time
//! (`sie_cycles`; an estimate, 1 µs by default, FM1_USB_SIE_NS sets it): firmwares poll the
//! done bit, so their USB code costs CPU here as on the chip. Without a cable the SIE does not
//! answer at all (as Felucca's usb.c notes: powered on without one, the SIE stays silent and
//! its driver gives up), which is what the emulator did before it had this model.
//!
//! The host (`--usb` in fm1-live, `Usb::cable`): every millisecond a frame (SOF, the frame
//! number), and in it the transactions of a full-speed host: after the pull-up, a bus reset,
//! then enumeration (device descriptor, SET_ADDRESS, the configuration and the string
//! descriptors the device advertises -- language, manufacturer, product, serial;
//! a stalled manufacturer/serial string is skipped, as a tolerant host does --
//! SET_CONFIGURATION), then a USB-MIDI device's bulk endpoints: one OUT packet a frame
//! from what the computer sends (`midi_send`), one IN poll a frame into what it receives
//! (`midi_take`). USB audio (`audio_record`, fm1-live FM1_USB_WAV): a USB Audio Class 1
//! device's audio streaming interface with an isochronous IN endpoint is recorded as a
//! computer's recording program does: SET_INTERFACE to the alternate setting that has the
//! endpoint, SET_CUR of its sampling frequency (when its class-specific endpoint descriptor has
//! the control and the format offers the rate asked for; refused, the device's own rate), then
//! one isochronous IN transaction a frame, the PCM into `audio`. An isochronous IN
//! endpoint (TXCSR2 bit 6) is never NAKed: with no packet queued it sends a zero-length one
//! and sets UnderRun (TXCSR1 bit 2), which the firmware clears with its next TXCSR1 write.
//! The device only answers at its own address (FADDR), so a firmware that gets SET_ADDRESS
//! wrong drops off as it would on a real bus.
//!
//! Class data probe (`data_probe`, `fm1-emu --usb-data`): after SET_CONFIGURATION the host
//! parses the captured configuration into interfaces/endpoints (reported verbatim in
//! `report_lines`) and exercises the class paths it understands, counting every outcome
//! honestly (ACK/NAK/STALL/no answer): USB-MIDI bulk OUT a note on/off and bulk IN polls
//! (the `midi_frame` above), USB Audio iso IN recording (above) and iso OUT playback
//! (SET_INTERFACE to each streaming alternate setting, then one packet a frame of a
//! 440 Hz sine at the format's rate/channels/sample size), and interrupt IN polls.
//! Bulk/interrupt endpoints of classes it does not understand (vendor etc.) are listed
//! but never poked with an invented payload. A device that NAKs or stalls is reported
//! as such; nothing here claims the firmware acted on the data beyond the handshake
//! and, for MIDI IN / audio IN, the bytes it sent back.
//!
//! Editor probe (`editor_probe`, `fm1-emu --usb-editor`): the surface a
//! preset-editor host actually uses, with standard requests only --
//! GET_CONFIGURATION / GET_INTERFACE / GET_STATUS, descriptor indexes
//! past the advertised ones, alternate-setting switching away and
//! back, CLEAR/SET_FEATURE(ENDPOINT_HALT) on the MIDI endpoints with
//! IN polls around them, a universal SysEx identity request and a
//! fragmented editor-size SysEx over bulk OUT, then
//! SET_CONFIGURATION 0 and back with a final MIDI note. Every outcome
//! (data hex, stall, timeout) is recorded in the report; a stall is
//! an observed firmware answer, not a probe failure. No vendor
//! request or payload is invented: what an editor would send beyond
//! standard MIDI is the firmware vendor's protocol, not guessed here.
//! The host can also suspend/resume/bus-reset on script
//! (`bus_action`, `--usb-bus`): suspend stops SOF and transactions
//! and pends the MUSB INTRUSB suspend bit (bit 0; resume bit 1 --
//! the classic MUSB map, UNVERIFIED on this JieLi window).
//!
//! SPDX-License-Identifier: MIT

use std::collections::VecDeque;

pub const USB_LO: u32 = 0x11800;
pub const USB_HI: u32 = 0x1183f;
/// USB_IO_CON0: the pads; bit 6 is the D+ pull-up (attach).
pub const USB_IO_CON0: u32 = 0x51000;

// SIE registers (MUSB FS byte map; usb.c's S_*)
const S_FADDR: u32 = 0;
const S_POWER: u32 = 1;
const S_INTRTX1: u32 = 2;
const S_INTRTX2: u32 = 3;
const S_INTRRX1: u32 = 4;
const S_INTRRX2: u32 = 5;
const S_INTRUSB: u32 = 6;
const S_INTRTX1E: u32 = 7;
const S_INTRTX2E: u32 = 8;
const S_INTRRX1E: u32 = 9;
const S_INTRRX2E: u32 = 10;
const S_INTRUSBE: u32 = 11;
const S_FRAME1: u32 = 12;
const S_FRAME2: u32 = 13;
const S_INDEX: u32 = 14;
const S_TXMAXP: u32 = 16;
const S_CSR0: u32 = 17; // = TXCSR1 for EP1..
const S_TXCSR2: u32 = 18;
const S_RXMAXP: u32 = 19;
const S_RXCSR1: u32 = 20;
const S_RXCSR2: u32 = 21;
const S_COUNT0: u32 = 22; // = RXCOUNT1 for EP1..
const S_RXCOUNT2: u32 = 23;

const NEP: usize = 5;
const SOFIE: u32 = 1 << 10;
const SIEIE: u32 = 1 << 11;
const CLR_SOF_PND: u32 = 1 << 12;
const SOF_PND: u32 = 1 << 13;
const SIE_PND: u32 = 1 << 14;

#[derive(Clone, Copy, Default, Debug)]
struct Ep {
    txmaxp: u8,
    rxmaxp: u8,
    txcsr2: u8,
    rxcsr2: u8,
    /// IN: a packet waits for the host (TxPktRdy).
    tx_rdy: bool,
    /// OUT: a packet waits for the firmware (RxPktRdy), its length.
    rx_rdy: bool,
    rx_count: u16,
    // EP0 only
    /// DataEnd written: the data stage is over (or there is none).
    data_end: bool,
    /// SendStall written: the next IN / OUT of this transfer is stalled.
    stall: bool,
    sent_stall: bool,
    setup_end: bool,
    /// Isochronous IN: an IN token found no packet queued (TXCSR1 bit 2).
    underrun: bool,
}

/// What the host gets back from a transaction.
#[derive(Debug, PartialEq)]
enum Reply {
    Data(Vec<u8>),
    Ack,
    Nak,
    Stall,
    /// Nobody answered (wrong address, no SIE).
    Silent,
}

/// A scripted host bus action (`fm1-emu --usb-bus`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UsbBusAction {
    Suspend,
    Resume,
    BusReset,
}

/// Where the controller's DMA reads and writes (the SoC's bus).
pub trait Dma {
    fn dma_read8(&mut self, addr: u32) -> u8;
    fn dma_write8(&mut self, addr: u32, v: u8);
}

#[derive(Clone, Copy, PartialEq, Debug, Default)]
enum Stage {
    #[default]
    Setup,
    DataIn,
    /// A control write's data (SET_CUR), then the status stage IN.
    DataOut,
    StatusOut,
    StatusIn,
}

#[derive(Clone, Debug, Default)]
struct Ctl {
    setup: [u8; 8],
    stage: Stage,
    got: Vec<u8>,
    want: usize,
    /// A control write's data.
    out: Vec<u8>,
    /// Frames this stage has been NAKed (a stuck device is given up on).
    naks: u32,
}

#[derive(Clone, Copy, PartialEq, Debug, Default)]
enum Step {
    #[default]
    DevDesc8,
    SetAddress,
    DevDesc,
    ConfHead,
    Conf,
    Lang,
    Product,
    Manufacturer,
    Serial,
    SetConfig,
}

#[derive(Clone, PartialEq, Debug, Default)]
enum HostState {
    /// No device on the bus (no pull-up).
    #[default]
    Detached,
    /// The pull-up came: the host waits before its bus reset (debounce), until this frame.
    Attached(u64),
    /// Bus reset done: enumeration from this frame on.
    Reset(u64),
    Enum(Step),
    Configured,
    /// Enumeration failed: the reason (the host waits for the device to go and come back).
    Failed(String),
}

/// The recording of a USB audio device: where it is in starting its stream.
#[derive(Clone, Copy, PartialEq, Debug, Default)]
enum AudioStep {
    /// Not asked for, or nothing to record (no audio streaming interface).
    #[default]
    Off,
    SetInterface,
    SetRate,
    Streaming,
}

/// One editor-probe step: a standard control request, a MIDI message
/// to send, an IN poll of an endpoint, or a settle wait in frames.
#[derive(Clone, Debug)]
enum EditorStep {
    Ctl([u8; 8], String),
    Midi(Vec<u8>, String),
    PollIn(u8, String),
    Wait(u64),
}

/// A USB audio device's stream as its configuration describes it: the audio streaming
/// interface's alternate setting with an isochronous IN endpoint, and its Type I format.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct AudioStream {
    pub interface: u8,
    pub alt: u8,
    pub ep: u8,
    pub max_packet: u16,
    pub channels: u8,
    /// Bytes per sample (bSubframeSize).
    pub sample_bytes: u8,
    /// The discrete rates, or a continuous range (`rate_range`, `rates` empty).
    pub rates: Vec<u32>,
    pub rate_range: Option<(u32, u32)>,
    /// Its class-specific endpoint descriptor has the sampling frequency control (SET_CUR).
    pub rate_control: bool,
}

impl AudioStream {
    /// Does the format offer `hz`?
    pub fn offers(&self, hz: u32) -> bool {
        self.rates.contains(&hz) || self.rate_range.is_some_and(|(lo, hi)| (lo..=hi).contains(&hz))
    }

    /// The rate it streams at unasked: its first (or its range's lowest).
    pub fn default_rate(&self) -> u32 {
        self.rates.first().copied().or(self.rate_range.map(|r| r.0)).unwrap_or(0)
    }
}

/// One endpoint of a configuration descriptor, as captured.
#[derive(Clone, Debug, PartialEq)]
pub struct EndpointInfo {
    pub addr: u8,
    /// bmAttributes transfer type: 0 control, 1 isochronous, 2 bulk, 3 interrupt.
    pub transfer: u8,
    pub max_packet: u16,
    pub interval: u8,
}

impl EndpointInfo {
    pub fn transfer_name(&self) -> &'static str {
        match self.transfer & 3 {
            0 => "control",
            1 => "isochronous",
            2 => "bulk",
            _ => "interrupt",
        }
    }
    pub fn dir_name(&self) -> &'static str {
        if self.addr & 0x80 != 0 { "in" } else { "out" }
    }
}

/// One interface (alternate setting) of a configuration descriptor.
#[derive(Clone, Debug, PartialEq)]
pub struct InterfaceInfo {
    pub number: u8,
    pub alt: u8,
    pub class: u8,
    pub subclass: u8,
    pub protocol: u8,
    pub endpoints: Vec<EndpointInfo>,
}

impl InterfaceInfo {
    /// A short class name for reports (the numbers stay authoritative).
    pub fn class_name(&self) -> &'static str {
        match (self.class, self.subclass) {
            (1, 1) => "audio-control",
            (1, 2) => "audio-streaming",
            (1, 3) => "midi-streaming",
            (2, _) => "cdc",
            (3, _) => "hid",
            (8, _) => "mass-storage",
            (10, _) => "cdc-data",
            (0xff, _) => "vendor",
            _ => "other",
        }
    }
}

/// Parse a configuration descriptor's interfaces and endpoints.
/// Malformed/truncated descriptors stop the parse (what was captured
/// before them is kept); class-specific descriptors are skipped.
pub fn parse_interfaces(conf: &[u8]) -> Vec<InterfaceInfo> {
    let mut out: Vec<InterfaceInfo> = Vec::new();
    let mut i = 0usize;
    while i + 2 <= conf.len() {
        let (len, ty) = (conf[i] as usize, conf[i + 1]);
        if len < 2 || i + len > conf.len() {
            break;
        }
        let d = &conf[i..i + len];
        match ty {
            4 if len >= 9 => out.push(InterfaceInfo {
                number: d[2], alt: d[3], class: d[5], subclass: d[6],
                protocol: d[7], endpoints: Vec::new(),
            }),
            5 if len >= 7 => {
                if let Some(iface) = out.last_mut() {
                    iface.endpoints.push(EndpointInfo {
                        addr: d[2], transfer: d[3] & 3,
                        max_packet: u16::from_le_bytes([d[4], d[5]]) & 0x7ff,
                        interval: d[6],
                    });
                }
            }
            _ => {}
        }
        i += len;
    }
    out
}

/// Something that happened on the bus, for the front end.
#[derive(Clone, Debug, PartialEq)]
pub enum UsbEvent {
    /// Enumerated and configured: the product string, vendor and product ids.
    Configured { product: String, vid: u16, pid: u16 },
    /// The device dropped off the bus (its pull-up went).
    Detached,
    /// Enumeration failed.
    Failed(String),
}

/// What the host captured the last time the device enumerated: the descriptor
/// bytes exactly as the firmware served them (kept after a detach or a chip
/// reset, so a headless run can report them; cleared when the device attaches
/// again and a fresh enumeration starts).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Enumeration {
    /// The address SET_ADDRESS gave it (the host's choice, 9 here).
    pub address: u8,
    pub vid: u16,
    pub pid: u16,
    pub device: Vec<u8>,
    pub configuration: Vec<u8>,
    /// String descriptor 0 (the language ids), and the manufacturer, product
    /// and serial strings (empty when the device advertises none, or stalls).
    pub lang: Vec<u8>,
    pub manufacturer: Vec<u8>,
    pub product: Vec<u8>,
    pub serial: Vec<u8>,
    pub manufacturer_text: String,
    pub product_text: String,
    pub serial_text: String,
}

/// A string descriptor's text (UTF-16LE after the 2-byte header).
fn decode_string_desc(d: &[u8]) -> String {
    let units: Vec<u16> = d.get(2..).unwrap_or(&[]).chunks_exact(2)
        .map(|c| u16::from_le_bytes([c[0], c[1]])).collect();
    String::from_utf16_lossy(&units)
}

fn hex_bytes(d: &[u8]) -> String {
    d.iter().map(|b| format!("{b:02x}")).collect()
}

#[derive(Default)]
pub struct Usb {
    /// A cable to a host: without it the SIE never answers and nothing happens on the bus.
    pub cable: bool,
    /// CPU cycles per SIE round trip.
    pub sie_cycles: u64,
    regs: [u32; 16],
    con1: u32,
    sie_done_at: u64,
    sie_data: u8,
    // the SIE
    faddr: u8,
    power: u8,
    intrtx: u16,
    intrrx: u16,
    intrusb: u8,
    intrtxe: u16,
    intrrxe: u16,
    intrusbe: u8,
    frame: u16,
    index: u8,
    ep: [Ep; NEP],
    // the host
    host: HostState,
    frames: u64,
    addr: u8,
    ctl: Option<Ctl>,
    dev_desc: Vec<u8>,
    conf: Vec<u8>,
    lang: u16,
    lang_desc: Vec<u8>,
    product_desc: Vec<u8>,
    manufacturer_desc: Vec<u8>,
    serial_desc: Vec<u8>,
    product: String,
    manufacturer: String,
    serial: String,
    midi_in_ep: u8,
    midi_out_ep: u8,
    out_q: VecDeque<[u8; 4]>,
    in_q: VecDeque<[u8; 4]>,
    rx_sysex: Vec<u8>,
    /// SysEx reassembly for the report's midi_received decode
    /// (separate from rx_sysex, which midi_take owns: decoding
    /// each packet against a clone lost multi-packet SysEx).
    report_sysex: Vec<u8>,
    /// USB audio: the rate to record at (`audio_record`), the stream found, where it is.
    audio_want: Option<u32>,
    pub audio_stream: Option<AudioStream>,
    audio_step: AudioStep,
    /// The recording: interleaved 16-bit samples as the device sent them, at `audio_rate`.
    pub audio: Vec<i16>,
    pub audio_rate: u32,
    /// Isochronous IN transactions, and those that found no packet (zero-length).
    pub audio_packets: u64,
    pub audio_empty: u64,
    /// Of those, the ones where the device had nothing queued (UnderRun), not a queued empty one.
    pub audio_underruns: u64,
    pub events: Vec<UsbEvent>,
    /// FM1_USB_TRACE: the host's transactions on stderr.
    pub trace: bool,
    /// SIE accesses so far (CPU cost: times `sie_cycles`).
    pub sie_accesses: u64,
    /// Packets each way on the MIDI endpoints.
    pub out_packets: u64,
    pub in_packets: u64,
    /// Host MIDI packets dropped past the OUT queue's cap.
    pub midi_out_dropped: u64,
    /// Class data probe (`data_probe`): parsed interfaces, control
    /// steps still to run after SET_CONFIGURATION, and the counters
    /// the report prints. Counters are cumulative across a chip
    /// reset / re-enumeration (the probe re-runs each configure).
    probe: bool,
    pub interfaces: Vec<InterfaceInfo>,
    probe_steps: VecDeque<([u8; 8], Vec<u8>, String)>,
    probe_streaming: bool,
    probe_since: u64,
    probe_midi_stage: u8,
    pub probe_errors: Vec<String>,
    /// Complete MIDI messages the device sent the host (first 32).
    pub midi_received: Vec<Vec<u8>>,
    audio_out_stream: Option<AudioStream>,
    pub audio_out_packets: u64,
    pub audio_out_ack: u64,
    pub audio_out_nak: u64,
    pub audio_out_stall: u64,
    pub audio_out_bytes: u64,
    audio_out_phase: f64,
    audio_out_frac: f64,
    pub intr_polls: u64,
    pub intr_data: u64,
    pub intr_nak: u64,
    pub intr_stall: u64,
    /// Editor probe (`editor_probe`): steps queued for this
    /// configuration, when the current step started (frame), and the
    /// recorded outcomes (cumulative across re-enumeration, capped).
    editor: bool,
    editor_steps: VecDeque<EditorStep>,
    editor_step_since: u64,
    pub editor_results: Vec<String>,
    /// Host bus state: suspended (no SOF/transactions), and the
    /// scripted suspend/resume/reset counters for the report.
    suspended: bool,
    pub bus_suspends: u64,
    pub bus_resumes: u64,
    pub bus_resets: u64,
}

impl Usb {
    /// The cable in, to a host, with the CPU at `hz`.
    pub fn plug(&mut self, hz: u64) {
        let ns = std::env::var("FM1_USB_SIE_NS").ok().and_then(|v| v.parse::<u64>().ok()).unwrap_or(1000);
        self.cable = true;
        self.sie_cycles = (hz * ns / 1_000_000_000).max(1);
        self.trace = std::env::var_os("FM1_USB_TRACE").is_some();
    }

    /// After a chip reset (a fresh `Usb`, plugged again if `self` was): the recording goes on
    /// (what was asked for, the samples so far and their counts), and so does the host's
    /// capture of the enumeration before the reset (its events and descriptor bytes: the
    /// device may enumerate, reset, and not come back, and a report should still say so).
    pub fn keep_recording(&mut self, old: &mut Usb) {
        self.events = std::mem::take(&mut old.events);
        // the host's clock and counters run across the reset too (a trace's
        // frame numbers and the report's totals stay monotonic for the run)
        self.frames = old.frames;
        self.sie_accesses = old.sie_accesses;
        self.out_packets = old.out_packets;
        self.in_packets = old.in_packets;
        self.midi_out_dropped = old.midi_out_dropped;
        self.addr = old.addr;
        self.dev_desc = std::mem::take(&mut old.dev_desc);
        self.conf = std::mem::take(&mut old.conf);
        self.lang = old.lang;
        self.lang_desc = std::mem::take(&mut old.lang_desc);
        self.product_desc = std::mem::take(&mut old.product_desc);
        self.manufacturer_desc = std::mem::take(&mut old.manufacturer_desc);
        self.serial_desc = std::mem::take(&mut old.serial_desc);
        self.product = std::mem::take(&mut old.product);
        self.manufacturer = std::mem::take(&mut old.manufacturer);
        self.serial = std::mem::take(&mut old.serial);
        self.audio_want = old.audio_want;
        self.probe = old.probe;
        self.probe_errors = std::mem::take(&mut old.probe_errors);
        self.midi_received = std::mem::take(&mut old.midi_received);
        self.report_sysex = std::mem::take(&mut old.report_sysex);
        (self.audio_out_packets, self.audio_out_ack, self.audio_out_nak,
         self.audio_out_stall, self.audio_out_bytes) =
            (old.audio_out_packets, old.audio_out_ack, old.audio_out_nak,
             old.audio_out_stall, old.audio_out_bytes);
        (self.intr_polls, self.intr_data, self.intr_nak, self.intr_stall) =
            (old.intr_polls, old.intr_data, old.intr_nak, old.intr_stall);
        self.editor = old.editor;
        self.editor_results = std::mem::take(&mut old.editor_results);
        // the host's bus state is the host's: a chip reset under a
        // suspended bus stays suspended until the host resumes it
        self.suspended = old.suspended;
        (self.bus_suspends, self.bus_resumes, self.bus_resets) =
            (old.bus_suspends, old.bus_resumes, old.bus_resets);
        self.audio = std::mem::take(&mut old.audio);
        (self.audio_rate, self.audio_packets, self.audio_empty, self.audio_underruns) =
            (old.audio_rate, old.audio_packets, old.audio_empty, old.audio_underruns);
    }

    /// Record the device's USB audio (if it has any) at `rate` Hz, as a computer's recording
    /// program would, from when it is configured on.
    pub fn audio_record(&mut self, rate: u32) {
        self.audio_want = Some(rate);
    }

    /// Exercise the configured device's class data paths (see the
    /// module docs): MIDI bulk note on/off + IN polls, audio iso IN
    /// recording and iso OUT playback, interrupt IN polls, with
    /// ACK/NAK/STALL counted. Call before enumeration finishes (the
    /// front end plugs the cable, then this); re-runs on every
    /// SET_CONFIGURATION, counters cumulative.
    pub fn data_probe(&mut self) {
        self.probe = true;
        if self.audio_want.is_none() {
            self.audio_want = Some(44_100);
        }
    }

    pub fn probing(&self) -> bool {
        self.probe
    }

    /// Exercise the editor surface (see the module docs) after each
    /// SET_CONFIGURATION. Combines with `data_probe`: the editor
    /// steps wait for the data probe's control steps, then run
    /// alongside its streaming.
    pub fn editor_probe(&mut self) {
        self.editor = true;
    }

    pub fn editor_probing(&self) -> bool {
        self.editor
    }

    pub fn suspended(&self) -> bool {
        self.suspended
    }

    /// One scripted host bus action. Suspend/resume pend the MUSB
    /// INTRUSB bits (0 suspend, 1 resume; UNVERIFIED on this window)
    /// and stop/start SOF + transactions; a bus reset re-enumerates
    /// from address 0 (counters and captures cumulative).
    pub fn bus_action(&mut self, a: UsbBusAction) {
        match a {
            UsbBusAction::Suspend if !self.suspended => {
                self.suspended = true;
                self.bus_suspends += 1;
                self.intrusb |= 1;
                self.log(|| "bus suspend".into());
            }
            UsbBusAction::Resume if self.suspended => {
                self.suspended = false;
                self.bus_resumes += 1;
                self.intrusb |= 2;
                self.log(|| "bus resume".into());
            }
            UsbBusAction::BusReset => {
                self.suspended = false;
                self.bus_resets += 1;
                self.log(|| "bus reset (scripted)".into());
                self.bus_reset();
                self.addr = 0;
                self.ctl = None;
                self.probe_steps.clear();
                self.probe_streaming = false;
                self.editor_steps.clear();
                self.audio_step = AudioStep::Off;
                if self.host == HostState::Configured {
                    self.host = HostState::Reset(self.frames + 20);
                }
            }
            _ => {}
        }
    }

    fn con0(&self) -> u32 {
        self.regs[0]
    }

    fn sie_on(&self) -> bool {
        self.cable && self.con0() & 4 != 0
    }

    fn sie_pending(&self) -> bool {
        self.sie_on()
            && (self.intrtx & self.intrtxe != 0
                || self.intrrx & self.intrrxe != 0
                || self.intrusb & self.intrusbe != 0)
    }

    pub(crate) fn irq_lines(&self) -> (bool, bool) {
        let con = self.con0();
        (
            self.sie_on() && con & (SOF_PND | SOFIE) == (SOF_PND | SOFIE),
            con & SIEIE != 0 && self.sie_pending(),
        )
    }

    /// CON0's pending flags and CON1's done bit can change as USB runs.
    pub fn pure(&self, addr: u32) -> bool {
        !self.cable || !matches!(addr - USB_LO, 0 | 4)
    }

    pub fn read(&mut self, addr: u32, now: u64) -> u32 {
        let i = ((addr - USB_LO) / 4) as usize;
        match i {
            0 => self.con0() | if self.sie_pending() { SIE_PND } else { 0 },
            1 => {
                let done = self.sie_on() && now >= self.sie_done_at;
                (self.con1 & 0xff_7f00) | if done { 0x8000 | self.sie_data as u32 } else { 0 }
            }
            _ => self.regs[i],
        }
    }

    pub fn write(&mut self, addr: u32, v: u32, now: u64) {
        let i = ((addr - USB_LO) / 4) as usize;
        match i {
            0 => {
                let pend = if v & CLR_SOF_PND != 0 { 0 } else { self.con0() & SOF_PND };
                self.regs[0] = (v & !(CLR_SOF_PND | SOF_PND | SIE_PND)) | pend;
                if v & 4 == 0 {
                    self.sie_reset();
                }
            }
            1 => {
                self.con1 = v;
                if !self.sie_on() {
                    return;
                }
                self.sie_accesses += 1;
                let r = (v >> 8) & 0x3f;
                if v & 0x4000 != 0 {
                    self.sie_data = self.sie_read(r);
                } else {
                    self.sie_write(r, (v & 0xff) as u8);
                    self.sie_data = 0;
                }
                self.sie_done_at = now + self.sie_cycles;
            }
            _ => self.regs[i] = v,
        }
    }

    fn sie_reset(&mut self) {
        self.faddr = 0;
        self.power = 0;
        self.intrtx = 0;
        self.intrrx = 0;
        self.intrusb = 0;
        self.index = 0;
        self.ep = [Ep::default(); NEP];
    }

    /// Endpoint `n`'s DMA is on (CON0 bit 19 + n cleared).
    fn ep_dma(&self, n: usize) -> bool {
        self.con0() & (1 << (19 + n)) == 0
    }

    fn cnt(&self, n: usize) -> usize {
        (match n {
            0..=3 => self.regs[2 + n],
            _ => self.regs[13],
        } & 0x3ff) as usize
    }

    fn tadr(&self, n: usize) -> u32 {
        match n {
            0 => self.regs[6],
            1..=3 => self.regs[7 + 2 * (n - 1)],
            _ => self.regs[14],
        }
    }

    fn radr(&self, n: usize) -> u32 {
        match n {
            0 => self.regs[6],
            1..=3 => self.regs[8 + 2 * (n - 1)],
            _ => self.regs[15],
        }
    }

    fn sie_read(&mut self, r: u32) -> u8 {
        let e = &self.ep[self.index as usize % NEP];
        match r {
            S_FADDR => self.faddr,
            // POWER bit 1 reads the suspend state (MUSB SuspendM;
            // UNVERIFIED on this window), the rest as written
            S_POWER => self.power | if self.suspended { 2 } else { 0 },
            // the interrupt flags clear when read
            S_INTRTX1 => {
                let v = self.intrtx as u8;
                self.intrtx &= 0xff00;
                v
            },
            S_INTRTX2 => {
                let v = (self.intrtx >> 8) as u8;
                self.intrtx &= 0xff;
                v
            }
            S_INTRRX1 => {
                let v = self.intrrx as u8;
                self.intrrx &= 0xff00;
                v
            },
            S_INTRRX2 => {
                let v = (self.intrrx >> 8) as u8;
                self.intrrx &= 0xff;
                v
            }
            S_INTRUSB => std::mem::take(&mut self.intrusb),
            S_INTRTX1E => self.intrtxe as u8,
            S_INTRTX2E => (self.intrtxe >> 8) as u8,
            S_INTRRX1E => self.intrrxe as u8,
            S_INTRRX2E => (self.intrrxe >> 8) as u8,
            S_INTRUSBE => self.intrusbe,
            S_FRAME1 => self.frame as u8,
            S_FRAME2 => (self.frame >> 8) as u8 & 7,
            S_INDEX => self.index,
            S_TXMAXP => e.txmaxp,
            S_CSR0 if self.index == 0 => {
                e.rx_rdy as u8 | (e.tx_rdy as u8) << 1 | (e.sent_stall as u8) << 2 | (e.setup_end as u8) << 4
            }
            S_CSR0 => e.tx_rdy as u8 | (e.underrun as u8) << 2 | (e.stall as u8) << 4 | (e.sent_stall as u8) << 5,
            S_TXCSR2 => e.txcsr2,
            S_RXMAXP => e.rxmaxp,
            S_RXCSR1 => e.rx_rdy as u8 | (e.stall as u8) << 5 | (e.sent_stall as u8) << 6,
            S_RXCSR2 => e.rxcsr2,
            S_COUNT0 => e.rx_count as u8,
            S_RXCOUNT2 => (e.rx_count >> 8) as u8,
            _ => 0,
        }
    }

    fn sie_write(&mut self, r: u32, v: u8) {
        let n = self.index as usize % NEP;
        match r {
            S_FADDR => self.faddr = v & 0x7f,
            S_POWER => self.power = v,
            S_INTRTX1E => self.intrtxe = (self.intrtxe & 0xff00) | v as u16,
            S_INTRTX2E => self.intrtxe = (self.intrtxe & 0xff) | (v as u16) << 8,
            S_INTRRX1E => self.intrrxe = (self.intrrxe & 0xff00) | v as u16,
            S_INTRRX2E => self.intrrxe = (self.intrrxe & 0xff) | (v as u16) << 8,
            S_INTRUSBE => self.intrusbe = v,
            S_INDEX => self.index = v & 0xf,
            S_TXMAXP => self.ep[n].txmaxp = v,
            S_CSR0 if n == 0 => {
                let e = &mut self.ep[0];
                if v & 0x40 != 0 {
                    e.rx_rdy = false; // ServicedRxPktRdy
                }
                if v & 0x80 != 0 {
                    e.setup_end = false; // ServicedSetupEnd
                }
                if v & 0x20 != 0 {
                    e.stall = true;
                }
                if v & 0x08 != 0 {
                    e.data_end = true;
                }
                if v & 0x02 != 0 {
                    e.tx_rdy = true;
                }
                if v & 0x04 == 0 {
                    e.sent_stall = false; // (written 0)
                }
            }
            S_CSR0 => {
                let e = &mut self.ep[n];
                if v & 0x08 != 0 {
                    e.tx_rdy = false; // FlushFIFO
                } else if v & 1 != 0 {
                    e.tx_rdy = true;
                }
                e.stall = v & 0x10 != 0;
                if v & 0x20 == 0 {
                    e.sent_stall = false;
                }
                if v & 0x04 == 0 {
                    e.underrun = false; // (written 0)
                }
            }
            S_TXCSR2 => self.ep[n].txcsr2 = v,
            S_RXMAXP => self.ep[n].rxmaxp = v,
            S_RXCSR1 => {
                let e = &mut self.ep[n];
                // FlushFIFO or RxPktRdy written 0: the packet is taken
                if v & 0x10 != 0 || v & 1 == 0 {
                    e.rx_rdy = false;
                }
                e.stall = v & 0x20 != 0;
                if v & 0x40 == 0 {
                    e.sent_stall = false;
                }
            }
            S_RXCSR2 => self.ep[n].rxcsr2 = v,
            _ => {}
        }
    }

    // ------------------------------------------------------------- the device's side ---

    fn answers(&self, addr: u8) -> bool {
        self.sie_on() && self.faddr == addr
    }

    fn bus_reset(&mut self) {
        self.sie_reset();
        self.intrusb |= 4;
    }

    fn dev_setup(&mut self, dma: &mut dyn Dma, addr: u8, pkt: &[u8; 8]) -> Reply {
        if !self.answers(addr) {
            return Reply::Silent;
        }
        let at = self.radr(0);
        for (i, &b) in pkt.iter().enumerate() {
            dma.dma_write8(at.wrapping_add(i as u32), b);
        }
        let e = &mut self.ep[0];
        if e.tx_rdy || e.rx_rdy {
            e.setup_end = true; // the transfer before was cut short
        }
        *e = Ep { setup_end: e.setup_end, ..Default::default() };
        e.rx_rdy = true;
        e.rx_count = 8;
        self.intrtx |= 1;
        Reply::Ack
    }

    fn dev_in(&mut self, dma: &mut dyn Dma, addr: u8, n: usize, status: bool) -> Reply {
        if !self.answers(addr) {
            return Reply::Silent;
        }
        if n == 0 {
            let e = &mut self.ep[0];
            if e.stall {
                e.stall = false;
                e.sent_stall = true;
                self.intrtx |= 1;
                return Reply::Stall;
            }
            if status {
                // the status stage of a transfer without data: once the firmware wrote DataEnd
                if e.data_end && !e.rx_rdy {
                    e.data_end = false;
                    self.intrtx |= 1;
                    return Reply::Data(Vec::new());
                }
                return Reply::Nak;
            }
            if !e.tx_rdy {
                return Reply::Nak;
            }
            let (at, len) = (self.tadr(0), self.cnt(0).min(64));
            let d = (0..len).map(|i| dma.dma_read8(at.wrapping_add(i as u32))).collect();
            self.ep[0].tx_rdy = false;
            self.intrtx |= 1;
            return Reply::Data(d);
        }
        if n >= NEP || !self.ep_dma(n) {
            return Reply::Nak;
        }
        let e = &mut self.ep[n];
        let iso = e.txcsr2 & 0x40 != 0;
        if e.stall && !iso {
            e.sent_stall = true;
            return Reply::Stall;
        }
        if !e.tx_rdy {
            if iso {
                e.underrun = true; // no handshake: a zero-length packet
                self.audio_underruns += 1;
                return Reply::Data(Vec::new());
            }
            return Reply::Nak;
        }
        // (a bulk packet is at most 64 bytes at full speed, an isochronous one 1023)
        let (at, len) = (self.tadr(n), self.cnt(n).min(if iso { 1023 } else { 64 }));
        let d = (0..len).map(|i| dma.dma_read8(at.wrapping_add(i as u32))).collect();
        self.ep[n].tx_rdy = false;
        self.intrtx |= 1 << n;
        Reply::Data(d)
    }

    /// A control write's data stage on EP0 (up to 64 bytes): into EP0's buffer, RxPktRdy, as
    /// a SETUP packet is.
    fn dev_ctl_out(&mut self, dma: &mut dyn Dma, addr: u8, data: &[u8]) -> Reply {
        if !self.answers(addr) {
            return Reply::Silent;
        }
        let e = &mut self.ep[0];
        if e.stall {
            e.stall = false;
            e.sent_stall = true;
            self.intrtx |= 1;
            return Reply::Stall;
        }
        if e.rx_rdy {
            return Reply::Nak; // the SETUP not serviced yet
        }
        let at = self.radr(0);
        for (i, &b) in data.iter().enumerate() {
            dma.dma_write8(at.wrapping_add(i as u32), b);
        }
        let e = &mut self.ep[0];
        e.rx_rdy = true;
        e.rx_count = data.len() as u16;
        self.intrtx |= 1;
        Reply::Ack
    }

    fn dev_out(&mut self, dma: &mut dyn Dma, addr: u8, n: usize, data: &[u8]) -> Reply {
        if !self.answers(addr) {
            return Reply::Silent;
        }
        if n == 0 {
            // the status stage after IN data (a zero-length packet)
            let e = &mut self.ep[0];
            if e.stall {
                e.stall = false;
                e.sent_stall = true;
                self.intrtx |= 1;
                return Reply::Stall;
            }
            if e.tx_rdy {
                return Reply::Nak;
            }
            e.data_end = false;
            self.intrtx |= 1;
            return Reply::Ack;
        }
        if n >= NEP || !self.ep_dma(n) {
            return Reply::Nak;
        }
        let e = &mut self.ep[n];
        if e.stall {
            e.sent_stall = true;
            return Reply::Stall;
        }
        if e.rx_rdy {
            return Reply::Nak;
        }
        let at = self.radr(n);
        for (i, &b) in data.iter().enumerate() {
            dma.dma_write8(at.wrapping_add(i as u32), b);
        }
        let e = &mut self.ep[n];
        e.rx_rdy = true;
        e.rx_count = data.len() as u16;
        self.intrrx |= 1 << n;
        Reply::Ack
    }

    // --------------------------------------------------------------------- the host ---

    /// Configured, and what it is called.
    pub fn product(&self) -> Option<&str> {
        (self.host == HostState::Configured).then_some(self.product.as_str())
    }

    /// On the bus, enumerated and configured right now.
    pub fn configured(&self) -> bool {
        self.host == HostState::Configured
    }

    /// The last enumeration's captured descriptors, once a device descriptor
    /// has arrived (configured or not; see `Enumeration`).
    pub fn enumeration(&self) -> Option<Enumeration> {
        if self.dev_desc.len() < 18 {
            return None;
        }
        Some(Enumeration {
            address: self.addr,
            vid: u16::from_le_bytes([self.dev_desc[8], self.dev_desc[9]]),
            pid: u16::from_le_bytes([self.dev_desc[10], self.dev_desc[11]]),
            device: self.dev_desc.clone(),
            configuration: self.conf.clone(),
            lang: self.lang_desc.clone(),
            manufacturer: self.manufacturer_desc.clone(),
            product: self.product_desc.clone(),
            serial: self.serial_desc.clone(),
            manufacturer_text: self.manufacturer.clone(),
            product_text: self.product.clone(),
            serial_text: self.serial.clone(),
        })
    }

    /// A stable, parseable report of the cable and the last enumeration, for a
    /// headless front end (`fm1-emu --usb` prints these verbatim). Descriptor
    /// lines carry the bytes exactly as the firmware served them, in hex.
    pub fn report_lines(&self) -> Vec<String> {
        let e = self.enumeration();
        let (vid, pid, addr) = e.as_ref().map_or((0, 0, 0), |e| (e.vid, e.pid, e.address));
        let mut out = vec![format!(
            "usb: cable={} configured={} address={} vid={vid:04x} pid={pid:04x} \
             product={:?} manufacturer={:?} serial={:?} sie_accesses={} \
             midi_out_packets={} midi_in_packets={}",
            self.cable, self.configured(), addr, self.product, self.manufacturer,
            self.serial, self.sie_accesses, self.out_packets, self.in_packets)];
        if let Some(e) = &e {
            for (name, d) in [("device", &e.device), ("configuration", &e.configuration),
                              ("string lang", &e.lang), ("string manufacturer", &e.manufacturer),
                              ("string product", &e.product), ("string serial", &e.serial)] {
                if !d.is_empty() {
                    out.push(format!("usb {name} descriptor ({} bytes): {}", d.len(), hex_bytes(d)));
                }
            }
        }
        for iface in &self.interfaces {
            let eps: Vec<String> = iface.endpoints.iter().map(|e| format!(
                "ep{:#04x} {} {} max{} int{}", e.addr, e.transfer_name(), e.dir_name(),
                e.max_packet, e.interval)).collect();
            out.push(format!(
                "usb interface {} alt {} class {:#04x}/{:#04x}/{:#04x} {} endpoints=[{}]",
                iface.number, iface.alt, iface.class, iface.subclass, iface.protocol,
                iface.class_name(), eps.join(", ")));
        }
        if self.probe || self.editor || self.out_packets > 0 || self.in_packets > 0 {
            let peak = self.audio.iter().map(|v| (*v as i32).abs()).max().unwrap_or(0);
            let clipped = self.audio.iter().filter(|v| (**v as i32).abs() >= 32767).count();
            let recv: Vec<String> = self.midi_received.iter().map(|m| hex_bytes(m)).collect();
            out.push(format!(
                "usb data probe={} midi_out_packets={} midi_out_dropped={} midi_in_packets={} midi_received=[{}] audio_in_packets={} audio_in_empty={} audio_in_underruns={} audio_rate={} audio_samples={} audio_peak={} audio_clipped={} audio_out_packets={} audio_out_ack={} audio_out_nak={} audio_out_stall={} audio_out_bytes={} intr_polls={} intr_data={} intr_nak={} intr_stall={} probe_errors=[{}]",
                self.probe, self.out_packets, self.midi_out_dropped, self.in_packets, recv.join(","),
                self.audio_packets, self.audio_empty, self.audio_underruns, self.audio_rate,
                self.audio.len(), peak, clipped, self.audio_out_packets, self.audio_out_ack,
                self.audio_out_nak, self.audio_out_stall, self.audio_out_bytes,
                self.intr_polls, self.intr_data, self.intr_nak, self.intr_stall,
                self.probe_errors.join("; ")));
        }
        if self.editor || !self.editor_results.is_empty() {
            out.push(format!("usb editor results=[{}]", self.editor_results.join("; ")));
        }
        if self.bus_suspends > 0 || self.bus_resumes > 0 || self.bus_resets > 0 || self.suspended {
            out.push(format!("usb bus suspended={} suspends={} resumes={} resets={}",
                             self.suspended, self.bus_suspends, self.bus_resumes, self.bus_resets));
        }
        if !self.events.is_empty() {
            let evs: Vec<String> = self.events.iter().map(|ev| format!("{ev:?}")).collect();
            out.push(format!("usb events: {}", evs.join("; ")));
        }
        out
    }

    /// One MIDI message from the computer (a complete one, SysEx included) to the device.
    pub fn midi_send(&mut self, msg: &[u8]) {
        // bounded: a host script flooding a device that never reads
        // its bulk OUT endpoint must not grow the queue without end
        for p in usb_midi_packets(msg) {
            if self.out_q.len() >= 4096 {
                self.midi_out_dropped += 1;
            } else {
                self.out_q.push_back(p);
            }
        }
    }

    /// Bytes waiting to go to the device.
    pub fn midi_pending(&self) -> usize {
        self.out_q.len()
    }

    /// What the device sent the computer: complete MIDI messages.
    pub fn midi_take(&mut self) -> Vec<Vec<u8>> {
        let mut out = Vec::new();
        while let Some(p) = self.in_q.pop_front() {
            midi_from_packet(&p, &mut self.rx_sysex, &mut out);
        }
        out
    }

    fn log(&self, s: impl FnOnce() -> String) {
        if self.trace {
            eprintln!("usb {:6}: {}", self.frames, s());
        }
    }

    fn fail(&mut self, why: String) {
        self.log(|| format!("enumeration failed: {why}"));
        self.events.push(UsbEvent::Failed(why.clone()));
        self.host = HostState::Failed(why);
        self.ctl = None;
    }

    /// One millisecond on the bus. `pullup`: USB_IO_CON0 bit 6.
    pub fn frame(&mut self, dma: &mut dyn Dma, pullup: bool) {
        self.frames += 1;
        let present = self.cable && pullup && self.con0() & 1 != 0;
        if !present {
            if self.host != HostState::Detached {
                self.log(|| "device gone".into());
                if !matches!(self.host, HostState::Attached(_)) {
                    self.events.push(UsbEvent::Detached);
                }
                self.host = HostState::Detached;
                self.ctl = None;
                self.out_q.clear();
                self.audio_step = AudioStep::Off;
                self.probe_steps.clear();
                self.probe_streaming = false;
                self.probe_midi_stage = 0;
                self.editor_steps.clear();
            }
            return;
        }
        if self.suspended {
            // no SOF, no transactions: the frame number stands still
            // and nothing pends until the host resumes (or the device
            // drops its pull-up, handled above)
            return;
        }
        // SOF: the frame number, and the pending bit
        self.frame = (self.frame + 1) & 0x7ff;
        self.regs[0] |= SOF_PND;
        match self.host.clone() {
            HostState::Detached => {
                self.log(|| "pull-up: device attached".into());
                // a fresh enumeration: the previous capture no longer describes this device
                self.dev_desc.clear();
                self.conf.clear();
                self.lang_desc.clear();
                self.product_desc.clear();
                self.manufacturer_desc.clear();
                self.serial_desc.clear();
                self.product.clear();
                self.manufacturer.clear();
                self.serial.clear();
                self.host = HostState::Attached(self.frames + 100);
            }
            HostState::Attached(at) if self.frames >= at => {
                self.log(|| "bus reset".into());
                self.bus_reset();
                self.addr = 0;
                self.host = HostState::Reset(self.frames + 20);
            }
            HostState::Reset(at) if self.frames >= at => {
                self.host = HostState::Enum(Step::DevDesc8);
                self.start_step(Step::DevDesc8);
            }
            HostState::Enum(step) => self.enumerate(dma, step),
            HostState::Configured => {
                self.probe_frame(dma);
                self.editor_frame(dma);
                self.midi_frame(dma);
                self.audio_frame(dma);
            }
            _ => {}
        }
    }

    fn start_step(&mut self, step: Step) {
        let (req, wv, wi, len): (u16, u16, u16, u16) = match step {
            Step::DevDesc8 => (0x8006, 0x0100, 0, 64),
            Step::SetAddress => (0x0005, 9, 0, 0),
            Step::DevDesc => (0x8006, 0x0100, 0, 18),
            Step::ConfHead => (0x8006, 0x0200, 0, 9),
            Step::Conf => (0x8006, 0x0200, 0, u16::from_le_bytes([self.conf[2], self.conf[3]])),
            Step::Lang => (0x8006, 0x0300, 0, 255),
            Step::Product => (0x8006, 0x0300 | self.dev_desc[15] as u16, self.lang, 255),
            Step::Manufacturer => (0x8006, 0x0300 | self.dev_desc[14] as u16, self.lang, 255),
            Step::Serial => (0x8006, 0x0300 | self.dev_desc[16] as u16, self.lang, 255),
            Step::SetConfig => (0x0009, self.conf[5] as u16, 0, 0),
        };
        let s = [(req >> 8) as u8, req as u8, wv as u8, (wv >> 8) as u8, wi as u8, (wi >> 8) as u8, len as u8, (len >> 8) as u8];
        self.ctl = Some(Ctl { setup: s, want: len as usize, ..Default::default() });
    }

    /// Control transfer transactions for this frame; Some(data) when the transfer is done.
    fn control(&mut self, dma: &mut dyn Dma) -> Result<Option<Vec<u8>>, String> {
        let addr = self.addr;
        for _ in 0..8 {
            let Some(mut c) = self.ctl.take() else { return Ok(None) };
            let reply = match c.stage {
                Stage::Setup => self.dev_setup(dma, addr, &c.setup),
                Stage::DataIn => self.dev_in(dma, addr, 0, false),
                Stage::DataOut => {
                    let d = c.out.clone();
                    self.dev_ctl_out(dma, addr, &d)
                }
                Stage::StatusOut => self.dev_out(dma, addr, 0, &[]),
                Stage::StatusIn => self.dev_in(dma, addr, 0, true),
            };
            let req = u16::from_be_bytes([c.setup[0], c.setup[1]]);
            match reply {
                Reply::Nak | Reply::Silent => {
                    c.naks += 1;
                    if c.naks > 5000 {
                        return Err(format!("request {req:04x}: no answer in {:?} for 5 s{}", c.stage,
                                           if reply == Reply::Silent { " (not at its address)" } else { "" }));
                    }
                    self.ctl = Some(c);
                    return Ok(None);
                }
                Reply::Stall => return Err(format!("request {req:04x} stalled in {:?}", c.stage)),
                Reply::Ack => {
                    c.naks = 0;
                    c.stage = match c.stage {
                        Stage::Setup if c.want == 0 => Stage::StatusIn,
                        Stage::Setup if c.setup[0] & 0x80 == 0 => Stage::DataOut,
                        Stage::Setup => Stage::DataIn,
                        Stage::DataOut => Stage::StatusIn,
                        Stage::StatusOut => {
                            self.log(|| format!("{req:04x} done: {} bytes", c.got.len()));
                            return Ok(Some(c.got));
                        }
                        s => s,
                    };
                    self.ctl = Some(c);
                }
                Reply::Data(d) => {
                    c.naks = 0;
                    if c.stage == Stage::StatusIn {
                        self.log(|| format!("{req:04x} done"));
                        return Ok(Some(c.got));
                    }
                    let short = d.len() < 64;
                    c.got.extend_from_slice(&d);
                    if short || c.got.len() >= c.want {
                        c.got.truncate(c.want);
                        c.stage = Stage::StatusOut;
                    }
                    self.ctl = Some(c);
                }
            }
        }
        Ok(None)
    }

    /// The string step after `done` that the device advertises, or SET_CONFIGURATION:
    /// product (iProduct), then manufacturer (iManufacturer), then serial (iSerialNumber).
    fn next_string(&self, done: Option<Step>) -> Step {
        let order = [(Step::Product, 15usize), (Step::Manufacturer, 14), (Step::Serial, 16)];
        let from = order.iter().position(|(s, _)| Some(*s) == done).map_or(0, |i| i + 1);
        order[from..].iter().find(|(_, i)| self.dev_desc.get(*i).copied().unwrap_or(0) != 0)
            .map_or(Step::SetConfig, |(s, _)| *s)
    }

    fn enumerate(&mut self, dma: &mut dyn Dma, step: Step) {
        let got = match self.control(dma) {
            Ok(Some(d)) => d,
            Ok(None) => return,
            // a manufacturer/serial string the firmware stalls (or never answers) is
            // skipped, not fatal: the descriptors that matter already arrived
            Err(e) if matches!(step, Step::Manufacturer | Step::Serial) => {
                self.log(|| format!("{step:?} string skipped: {e}"));
                Vec::new()
            }
            Err(e) => return self.fail(e),
        };
        if !got.is_empty() {
            self.log(|| format!("{step:?}: {} bytes {}", got.len(), hex_bytes(&got)));
        }
        let next = match step {
            Step::DevDesc8 => {
                if got.len() < 8 || got[1] != 1 {
                    return self.fail(format!("device descriptor: {got:02x?}"));
                }
                Step::SetAddress
            }
            Step::SetAddress => {
                self.addr = 9;
                Step::DevDesc
            }
            Step::DevDesc => {
                if got.len() < 18 {
                    return self.fail(format!("device descriptor: {} bytes", got.len()));
                }
                self.dev_desc = got;
                Step::ConfHead
            }
            Step::ConfHead => {
                if got.len() < 9 || got[1] != 2 {
                    return self.fail(format!("configuration descriptor: {got:02x?}"));
                }
                self.conf = got;
                Step::Conf
            }
            Step::Conf => {
                // (wTotalLength is the device's word: under 9, or another type, is not one)
                if got.len() < 9 || got[1] != 2 {
                    return self.fail(format!("configuration descriptor: {got:02x?}"));
                }
                self.conf = got;
                if self.next_string(None) == Step::SetConfig {
                    Step::SetConfig
                } else {
                    Step::Lang
                }
            }
            Step::Lang => {
                self.lang = if got.len() >= 4 { u16::from_le_bytes([got[2], got[3]]) } else { 0x0409 };
                self.lang_desc = got;
                self.next_string(None)
            }
            Step::Product => {
                self.product = decode_string_desc(&got);
                self.product_desc = got;
                self.next_string(Some(Step::Product))
            }
            Step::Manufacturer => {
                self.manufacturer = decode_string_desc(&got);
                self.manufacturer_desc = got;
                self.next_string(Some(Step::Manufacturer))
            }
            Step::Serial => {
                self.serial = decode_string_desc(&got);
                self.serial_desc = got;
                Step::SetConfig
            }
            Step::SetConfig => {
                self.find_midi();
                self.audio_stream = find_audio(&self.conf);
                self.audio_out_stream = find_audio_out(&self.conf);
                self.interfaces = parse_interfaces(&self.conf);
                self.audio_step = AudioStep::Off;
                let vid = u16::from_le_bytes([self.dev_desc[8], self.dev_desc[9]]);
                let pid = u16::from_le_bytes([self.dev_desc[10], self.dev_desc[11]]);
                self.log(|| format!("configured: \"{}\" {vid:04x}:{pid:04x} manufacturer \"{}\" serial \"{}\", MIDI OUT ep {} IN ep {}",
                                    self.product, self.manufacturer, self.serial, self.midi_out_ep, self.midi_in_ep & 0xf));
                self.events.push(UsbEvent::Configured { product: self.product.clone(), vid, pid });
                self.host = HostState::Configured;
                self.ctl = None;
                if self.probe {
                    self.probe_setup();
                }
                if self.editor {
                    self.editor_setup();
                }
                if !self.probe {
                    if let (Some(_), Some(a)) = (self.audio_want, &self.audio_stream) {
                        self.log(|| format!("audio: IF {} alt {} ep {:#04x}, {} ch x {} B, {:?} Hz", a.interface, a.alt, a.ep,
                                            a.channels, a.sample_bytes, a.rates));
                        self.audio_step = AudioStep::SetInterface;
                        self.audio_control(AudioStep::SetInterface);
                    }
                }
                return;
            }
        };
        self.host = HostState::Enum(next);
        self.start_step(next);
    }

    /// The bulk endpoints of the configuration's MIDI streaming interface (audio class,
    /// subclass 3).
    fn find_midi(&mut self) {
        let (mut i, mut midi) = (0usize, false);
        self.midi_in_ep = 0;
        self.midi_out_ep = 0;
        while i + 2 <= self.conf.len() {
            let (len, ty) = (self.conf[i] as usize, self.conf[i + 1]);
            if len < 2 {
                break;
            }
            match ty {
                4 if i + 7 <= self.conf.len() => midi = self.conf[i + 5] == 1 && self.conf[i + 6] == 3,
                5 if midi && i + 4 <= self.conf.len() && self.conf[i + 3] & 3 == 2 => {
                    let ep = self.conf[i + 2];
                    if ep & 0x80 != 0 && self.midi_in_ep == 0 {
                        self.midi_in_ep = ep;
                    } else if ep & 0x80 == 0 && self.midi_out_ep == 0 {
                        self.midi_out_ep = ep;
                    }
                }
                _ => {}
            }
            i += len;
        }
    }

    fn midi_frame(&mut self, dma: &mut dyn Dma) {
        let addr = self.addr;
        if self.midi_out_ep != 0 && !self.out_q.is_empty() {
            let n = self.out_q.len().min(16);
            let data: Vec<u8> = self.out_q.iter().take(n).flatten().copied().collect();
            if self.dev_out(dma, addr, (self.midi_out_ep & 0xf) as usize, &data) == Reply::Ack {
                self.out_q.drain(..n);
                self.out_packets += 1;
                self.log(|| format!("OUT {data:02x?}"));
            }
        }
        if self.midi_in_ep != 0 {
            if let Reply::Data(d) = self.dev_in(dma, addr, (self.midi_in_ep & 0xf) as usize, false) {
                self.in_packets += 1;
                self.log(|| format!("IN {d:02x?}"));
                for p in d.chunks_exact(4) {
                    self.in_q.push_back([p[0], p[1], p[2], p[3]]);
                    let mut msgs = Vec::new();
                    // decode for the report with its own reassembly
                    // state; in_q stays the front end's to drain via
                    // midi_take (which decodes again, independently)
                    let mut sx = std::mem::take(&mut self.report_sysex);
                    midi_from_packet(&[p[0], p[1], p[2], p[3]], &mut sx, &mut msgs);
                    self.report_sysex = sx;
                    for m in msgs {
                        if self.midi_received.len() < 32 {
                            self.midi_received.push(m);
                        }
                    }
                }
            }
        }
    }
}

impl Usb {

    /// Queue the editor probe's steps for a fresh configuration
    /// (module docs): standard requests, alt switching, endpoint
    /// halt, SysEx over bulk OUT, SET_CONFIGURATION 0 and back.
    fn editor_setup(&mut self) {
        self.editor_steps.clear();
        let ctl = |steps: &mut VecDeque<EditorStep>, setup: [u8; 8], label: String| {
            steps.push_back(EditorStep::Ctl(setup, label));
        };
        let st = &mut self.editor_steps;
        ctl(st, [0x80, 0x08, 0, 0, 0, 0, 1, 0], "get_configuration".into());
        let mut ifs: Vec<u8> = Vec::new();
        for i in &self.interfaces {
            if !ifs.contains(&i.number) {
                ifs.push(i.number);
            }
        }
        for n in &ifs {
            ctl(st, [0x81, 0x0a, 0, 0, *n, 0, 1, 0], format!("get_interface{n}"));
        }
        ctl(st, [0x80, 0x00, 0, 0, 0, 0, 2, 0], "get_status_device".into());
        if let Some(midi) = self.interfaces.iter().find(|i| i.class == 1 && i.subclass == 3) {
            ctl(st, [0x81, 0x00, 0, 0, midi.number, 0, 2, 0],
                format!("get_status_interface{}", midi.number));
        }
        for ep in [self.midi_in_ep, self.midi_out_ep] {
            if ep != 0 {
                ctl(st, [0x82, 0x00, 0, 0, ep, 0, 2, 0], format!("get_status_ep{ep:#04x}"));
            }
        }
        // descriptor indexes the device did not advertise: a stall
        // is the spec answer, data would be a firmware surprise
        ctl(st, [0x80, 0x06, 0x01, 0x02, 0, 0, 9, 0], "get_descriptor_config1".into());
        ctl(st, [0x80, 0x06, 0x7f, 0x03, 0x09, 0x04, 255, 0], "get_descriptor_string7f".into());
        ctl(st, [0x80, 0x06, 0x00, 0x01, 0, 0, 18, 0], "get_descriptor_device_again".into());
        // alternate-setting switching on each streaming interface:
        // away from the chosen alt, read it back, restore, read back
        let mut seen: Vec<u8> = Vec::new();
        for a in [self.audio_stream.clone(), self.audio_out_stream.clone()].into_iter().flatten() {
            if seen.contains(&a.interface) {
                continue;
            }
            seen.push(a.interface);
            let chosen = if self.probe { a.alt } else { 0 };
            let other = if chosen == a.alt { 0 } else { a.alt };
            ctl(st, [0x01, 0x0b, other, 0, a.interface, 0, 0, 0],
                format!("set_interface{}_alt{other}", a.interface));
            ctl(st, [0x81, 0x0a, 0, 0, a.interface, 0, 1, 0],
                format!("get_interface{}_after_alt{other}", a.interface));
            ctl(st, [0x01, 0x0b, chosen, 0, a.interface, 0, 0, 0],
                format!("set_interface{}_alt{chosen}_restore", a.interface));
            ctl(st, [0x81, 0x0a, 0, 0, a.interface, 0, 1, 0],
                format!("get_interface{}_restored", a.interface));
        }
        // endpoint halt on the MIDI IN: clear, set, poll (stall is
        // the halted answer), clear, poll again
        if self.midi_in_ep != 0 {
            let ep = self.midi_in_ep;
            ctl(st, [0x02, 0x01, 0, 0, ep, 0, 0, 0], format!("clear_halt_ep{ep:#04x}"));
            ctl(st, [0x02, 0x03, 0, 0, ep, 0, 0, 0], format!("set_halt_ep{ep:#04x}"));
            st.push_back(EditorStep::PollIn(ep, format!("poll_halted_ep{ep:#04x}")));
            ctl(st, [0x02, 0x01, 0, 0, ep, 0, 0, 0], format!("clear_halt_ep{ep:#04x}_again"));
            st.push_back(EditorStep::PollIn(ep, format!("poll_cleared_ep{ep:#04x}")));
        }
        if self.midi_out_ep != 0 {
            let ep = self.midi_out_ep;
            ctl(st, [0x02, 0x01, 0, 0, ep, 0, 0, 0], format!("clear_halt_ep{ep:#04x}"));
        }
        // editor-like MIDI: universal identity request, program
        // change + CC, and a 200-byte SysEx (fragmented over bulk)
        st.push_back(EditorStep::Midi(vec![0xf0, 0x7e, 0x7f, 0x06, 0x01, 0xf7],
                                      "sysex_identity_request".into()));
        st.push_back(EditorStep::Wait(50));
        st.push_back(EditorStep::Midi(vec![0xc0, 4], "program_change".into()));
        st.push_back(EditorStep::Midi(vec![0xb0, 7, 100], "control_change".into()));
        let mut dump = vec![0xf0, 0x00, 0x20, 0x00];
        dump.extend((0..195u8).map(|i| i & 0x7f));
        dump.push(0xf7);
        st.push_back(EditorStep::Midi(dump, "sysex_200b".into()));
        st.push_back(EditorStep::Wait(50));
        // deconfigure and back, then prove the MIDI path again
        let conf_value = self.conf.get(5).copied().unwrap_or(1);
        ctl(st, [0x00, 0x09, 0, 0, 0, 0, 0, 0], "set_configuration_0".into());
        ctl(st, [0x80, 0x08, 0, 0, 0, 0, 1, 0], "get_configuration_deconfigured".into());
        ctl(st, [0x00, 0x09, conf_value, 0, 0, 0, 0, 0],
            format!("set_configuration_{conf_value}_restore"));
        ctl(st, [0x80, 0x08, 0, 0, 0, 0, 1, 0], "get_configuration_restored".into());
        st.push_back(EditorStep::Midi(vec![0x90, 60, 100], "note_after_reconfigure".into()));
        st.push_back(EditorStep::Wait(20));
        st.push_back(EditorStep::Midi(vec![0x80, 60, 0], "note_off_after_reconfigure".into()));
        self.editor_step_since = self.frames;
        self.log(|| format!("editor: {} steps queued", self.editor_steps.len()));
    }

    fn editor_record(&mut self, label: &str, outcome: String) {
        self.log(|| format!("editor: {label} = {outcome}"));
        if self.editor_results.len() < 64 {
            self.editor_results.push(format!("{label}={outcome}"));
        }
    }

    /// The editor probe's part of a configured frame: one step at a
    /// time, waiting for the data probe's control steps first. A
    /// step that NAKs for 300 frames is recorded as a timeout and
    /// abandoned (the next SETUP resets EP0); a stall is recorded
    /// as the firmware's answer.
    fn editor_frame(&mut self, dma: &mut dyn Dma) {
        if !self.editor || self.editor_steps.is_empty() || !self.probe_steps.is_empty() {
            return;
        }
        match self.editor_steps.front().cloned() {
            Some(EditorStep::Wait(n)) => {
                if self.frames - self.editor_step_since >= n {
                    self.editor_steps.pop_front();
                    self.editor_step_since = self.frames;
                }
            }
            Some(EditorStep::Midi(msg, label)) => {
                self.midi_send(&msg);
                self.editor_record(&label, format!("sent{}b", msg.len()));
                self.editor_steps.pop_front();
                self.editor_step_since = self.frames;
            }
            Some(EditorStep::PollIn(ep, label)) => {
                let outcome = match self.dev_in(dma, self.addr, (ep & 0xf) as usize, false) {
                    Reply::Data(d) => format!("data:{}", hex_bytes(&d)),
                    Reply::Ack => "ack".into(),
                    Reply::Nak => "nak".into(),
                    Reply::Stall => "stall".into(),
                    Reply::Silent => "silent".into(),
                };
                self.editor_record(&label, outcome);
                self.editor_steps.pop_front();
                self.editor_step_since = self.frames;
            }
            Some(EditorStep::Ctl(setup, label)) => {
                if self.ctl.is_none() {
                    let want = u16::from_le_bytes([setup[6], setup[7]]) as usize;
                    self.ctl = Some(Ctl { setup, want, ..Default::default() });
                    self.editor_step_since = self.frames;
                }
                match self.control(dma) {
                    Ok(Some(d)) => {
                        let outcome = if d.is_empty() { "ok".into() }
                                      else { format!("ok:{}", hex_bytes(&d)) };
                        self.editor_record(&label, outcome);
                        self.editor_steps.pop_front();
                        self.editor_step_since = self.frames;
                    }
                    Ok(None) => {
                        if self.frames - self.editor_step_since > 300 {
                            self.ctl = None;
                            self.editor_record(&label, "timeout".into());
                            self.editor_steps.pop_front();
                            self.editor_step_since = self.frames;
                        }
                    }
                    Err(e) => {
                        self.ctl = None;
                        let outcome = if e.contains("stalled") { "stall".into() } else { e };
                        self.editor_record(&label, outcome);
                        self.editor_steps.pop_front();
                        self.editor_step_since = self.frames;
                    }
                }
            }
            None => {}
        }
    }

    /// Queue the probe's control steps for a fresh configuration:
    /// SET_INTERFACE to each audio streaming alternate setting (IN
    /// recording and OUT playback), SET_CUR where the IN endpoint
    /// offers the rate control and the wanted rate.
    fn probe_setup(&mut self) {
        self.probe_steps.clear();
        self.probe_streaming = false;
        self.probe_midi_stage = 0;
        self.probe_since = self.frames;
        let mut seen = Vec::new();
        for a in [self.audio_stream.clone(), self.audio_out_stream.clone()].into_iter().flatten() {
            if seen.contains(&(a.interface, a.alt)) {
                continue;
            }
            seen.push((a.interface, a.alt));
            self.probe_steps.push_back((
                [0x01, 0x0b, a.alt, 0, a.interface, 0, 0, 0], Vec::new(),
                format!("SET_INTERFACE if{} alt{}", a.interface, a.alt)));
        }
        if let (Some(rate), Some(a)) = (self.audio_want, self.audio_stream.clone()) {
            if a.rate_control && a.offers(rate) {
                self.probe_steps.push_back((
                    [0x22, 0x01, 0x00, 0x01, a.ep, 0, 3, 0],
                    rate.to_le_bytes()[..3].to_vec(),
                    format!("SET_CUR ep{:#04x} {rate}Hz", a.ep)));
            }
        }
        self.log(|| format!("probe: {} control steps, midi out ep {} in ep {:#04x}, \
                             audio in {:?}, audio out {:?}",
                            self.probe_steps.len(), self.midi_out_ep, self.midi_in_ep,
                            self.audio_stream.as_ref().map(|a| a.ep),
                            self.audio_out_stream.as_ref().map(|a| a.ep)));
        self.probe_next_step();
    }

    fn probe_next_step(&mut self) {
        if let Some((setup, out, _)) = self.probe_steps.front() {
            self.ctl = Some(Ctl { setup: *setup, want: out.len(), out: out.clone(), ..Default::default() });
        }
    }

    /// The probe's part of a configured frame: run its control steps
    /// (a stall/no-answer is recorded, not fatal), then stream audio
    /// OUT, poll interrupt IN endpoints, and send the MIDI note
    /// on/off on a fixed timeline (settle 20 frames, off at +220).
    fn probe_frame(&mut self, dma: &mut dyn Dma) {
        if !self.probe {
            return;
        }
        if !self.probe_steps.is_empty() {
            match self.control(dma) {
                Ok(None) => return,
                Ok(Some(_)) => {
                    let (_, _, label) = self.probe_steps.pop_front().unwrap();
                    self.log(|| format!("probe: {label} ok"));
                }
                Err(e) => {
                    let (_, _, label) = self.probe_steps.pop_front().unwrap();
                    self.log(|| format!("probe: {label}: {e}"));
                    if self.probe_errors.len() < 16 {
                        self.probe_errors.push(format!("{label}: {e}"));
                    }
                    self.ctl = None;
                }
            }
            if !self.probe_steps.is_empty() {
                self.probe_next_step();
                return;
            }
            // streaming starts now (audio IN via audio_frame)
            self.probe_streaming = true;
            self.probe_since = self.frames;
            if self.audio_stream.is_some() {
                let rate = self.audio_want.unwrap_or(44_100);
                let a = self.audio_stream.clone().unwrap();
                self.audio_rate = if a.offers(rate) { rate } else { a.default_rate() };
                self.audio_step = AudioStep::Streaming;
            }
            return;
        }
        if !self.probe_streaming {
            // no control steps were needed
            self.probe_streaming = true;
            self.probe_since = self.frames;
            if self.audio_stream.is_some() && self.audio_step == AudioStep::Off {
                let a = self.audio_stream.clone().unwrap();
                self.audio_rate = a.default_rate();
                self.audio_step = AudioStep::Streaming;
            }
        }
        let t = self.frames - self.probe_since;
        if self.midi_out_ep != 0 {
            if self.probe_midi_stage == 0 && t >= 20 {
                self.midi_send(&[0x90, 60, 100]);
                self.probe_midi_stage = 1;
            } else if self.probe_midi_stage == 1 && t >= 220 {
                self.midi_send(&[0x80, 60, 0]);
                self.probe_midi_stage = 2;
            }
        }
        self.audio_out_frame(dma);
        // interrupt IN endpoints of any class: poll, count, keep no
        // payload (a HID report etc. is the firmware's to define)
        let intr: Vec<u8> = self.interfaces.iter()
            .flat_map(|i| &i.endpoints)
            .filter(|e| e.transfer == 3 && e.addr & 0x80 != 0)
            .map(|e| e.addr).collect();
        for ep in intr {
            self.intr_polls += 1;
            match self.dev_in(dma, self.addr, (ep & 0xf) as usize, false) {
                Reply::Data(d) if !d.is_empty() => self.intr_data += 1,
                Reply::Stall => self.intr_stall += 1,
                _ => self.intr_nak += 1,
            }
        }
    }

    /// One frame of USB audio playback: a 440 Hz sine at the OUT
    /// stream's format (rate from the descriptor / wanted rate),
    /// one isochronous packet, handshake counted honestly.
    fn audio_out_frame(&mut self, dma: &mut dyn Dma) {
        let Some(a) = self.audio_out_stream.clone() else { return };
        let rate = if a.offers(self.audio_want.unwrap_or(44_100)) {
            self.audio_want.unwrap_or(44_100)
        } else {
            a.default_rate()
        };
        if rate == 0 || a.channels == 0 || a.sample_bytes == 0 {
            return;
        }
        self.audio_out_frac += rate as f64 / 1000.0;
        let frames = self.audio_out_frac.floor() as usize;
        self.audio_out_frac -= frames as f64;
        let frame_bytes = a.channels as usize * a.sample_bytes as usize;
        let mut data = Vec::with_capacity(frames * frame_bytes);
        for _ in 0..frames {
            let v = (self.audio_out_phase * std::f64::consts::TAU).sin() * 0.25;
            self.audio_out_phase = (self.audio_out_phase + 440.0 / rate as f64) % 1.0;
            for _ in 0..a.channels {
                match a.sample_bytes {
                    1 => data.push((v * 127.0 + 128.0) as u8),
                    2 => data.extend_from_slice(&((v * 32767.0) as i16).to_le_bytes()),
                    3 => {
                        let x = (v * 8_388_607.0) as i32;
                        data.extend_from_slice(&x.to_le_bytes()[..3]);
                    }
                    4 => data.extend_from_slice(&((v * 2_147_483_647.0) as i32).to_le_bytes()),
                    _ => {}
                }
            }
        }
        data.truncate(a.max_packet as usize);
        self.audio_out_packets += 1;
        match self.dev_out(dma, self.addr, (a.ep & 0xf) as usize, &data) {
            Reply::Ack => {
                self.audio_out_ack += 1;
                self.audio_out_bytes += data.len() as u64;
            }
            Reply::Stall => self.audio_out_stall += 1,
            _ => self.audio_out_nak += 1,
        }
    }

    /// Start the control transfer of one step of starting the stream.
    fn audio_control(&mut self, step: AudioStep) {
        let Some(a) = self.audio_stream.clone() else { return };
        let rate = self.audio_want.unwrap_or(44_100);
        let (s, out) = match step {
            // SET_INTERFACE (standard, to the interface): its alternate setting with the endpoint
            AudioStep::SetInterface => ([0x01, 0x0b, a.alt, 0, a.interface, 0, 0, 0], Vec::new()),
            // SET_CUR (class, to the endpoint) of SAMPLING_FREQ_CONTROL: 3 bytes, little endian
            AudioStep::SetRate => ([0x22, 0x01, 0x00, 0x01, a.ep, 0, 3, 0], rate.to_le_bytes()[..3].to_vec()),
            _ => return,
        };
        self.ctl = Some(Ctl { setup: s, want: out.len(), out, ..Default::default() });
    }

    /// The recording's part of a frame: the stream's start (control transfers), then one
    /// isochronous IN transaction a frame.
    fn audio_frame(&mut self, dma: &mut dyn Dma) {
        match self.audio_step {
            AudioStep::Off => {}
            AudioStep::SetInterface | AudioStep::SetRate => {
                let step = self.audio_step;
                match self.control(dma) {
                    Ok(None) => {}
                    Ok(Some(_)) => {
                        let rate = self.audio_want.unwrap_or(44_100);
                        let Some(a) = self.audio_stream.clone() else { return };
                        // SET_CUR only where the endpoint has the control and the format the rate;
                        // else the device's own rate
                        self.audio_step = if step == AudioStep::SetInterface && a.rate_control && a.offers(rate) {
                            AudioStep::SetRate
                        } else {
                            self.audio_rate = if step == AudioStep::SetRate { rate } else { a.default_rate() };
                            self.log(|| format!("audio: streaming at {} Hz", self.audio_rate));
                            AudioStep::Streaming
                        };
                        self.audio_control(self.audio_step);
                    }
                    Err(e) if step == AudioStep::SetRate => {
                        // (refused: the stream at the device's own rate)
                        self.ctl = None;
                        self.audio_rate = self.audio_stream.as_ref().map_or(0, |a| a.default_rate());
                        self.log(|| format!("audio: SET_CUR: {e}; streaming at {} Hz", self.audio_rate));
                        self.audio_step = AudioStep::Streaming;
                    }
                    Err(e) => {
                        self.log(|| format!("audio: {e}"));
                        self.ctl = None;
                        self.audio_step = AudioStep::Off;
                    }
                }
            }
            AudioStep::Streaming => {
                let Some(a) = self.audio_stream.clone() else { return };
                let addr = self.addr;
                if let Reply::Data(d) = self.dev_in(dma, addr, (a.ep & 0xf) as usize, false) {
                    self.audio_packets += 1;
                    if self.trace && matches!(self.audio_packets, 1 | 100 | 1000) {
                        self.log(|| format!("audio: packet {} {} B: {}", self.audio_packets, d.len(),
                                            hex_bytes(&d[..d.len().min(48)])));
                    }
                    if d.is_empty() {
                        self.audio_empty += 1;
                    }
                    let frame = (a.channels as usize * a.sample_bytes as usize).max(1);
                    let per_ms = self.audio_rate as usize / 1000;
                    if self.trace && !(per_ms.saturating_sub(2)..=per_ms + 2).contains(&(d.len() / frame)) {
                        self.log(|| format!("audio: a packet of {} frames ({} B, max {})", d.len() / frame, d.len(), a.max_packet));
                    }
                    self.audio.extend(pcm_to_i16(&d, a.sample_bytes));
                }
            }
        }
    }
}

/// The audio streaming interface (class 1, subclass 2) of a configuration: the first
/// alternate setting with an isochronous IN data endpoint (one its class-specific endpoint
/// descriptor follows: a synch endpoint has none) and no isochronous OUT one (a playback
/// interface), and the Type I format descriptor (CS_INTERFACE, FORMAT_TYPE) in it.
pub fn find_audio(conf: &[u8]) -> Option<AudioStream> {
    find_audio_dir(conf, true)
}

/// The audio streaming interface with an isochronous OUT data
/// endpoint (playback to the device), mirror of `find_audio`.
pub fn find_audio_out(conf: &[u8]) -> Option<AudioStream> {
    find_audio_dir(conf, false)
}

fn find_audio_dir(conf: &[u8], want_in: bool) -> Option<AudioStream> {
    let mut i = 0usize;
    // the setting being read, its endpoint waiting for its class-specific descriptor, an iso OUT
    let (mut cur, mut pending, mut out): (Option<AudioStream>, Option<(u8, u16, bool)>, bool) = (None, None, false);
    let done = |a: &Option<AudioStream>, out: bool| a.as_ref().is_some_and(|a| a.ep != 0 && !out);
    while i + 2 <= conf.len() {
        let (len, ty) = (conf[i] as usize, conf[i + 1]);
        if len < 2 || i + len > conf.len() {
            break;
        }
        let d = &conf[i..i + len];
        match ty {
            4 if len >= 9 => {
                if done(&cur, out) {
                    break; // the setting before had it all
                }
                cur = (d[5] == 1 && d[6] == 2).then(|| AudioStream { interface: d[2], alt: d[3], ..Default::default() });
                (pending, out) = (None, false);
            }
            0x24 if len >= 8 && d[2] == 2 && d[3] == 1 => {
                if let Some(a) = cur.as_mut() {
                    a.channels = d[4];
                    a.sample_bytes = d[5];
                    let n = d[7] as usize;
                    let at = |k: usize| u32::from(d[k]) | u32::from(d[k + 1]) << 8 | u32::from(d[k + 2]) << 16;
                    if n == 0 && len >= 14 {
                        a.rate_range = Some((at(8), at(11))); // a continuous range
                    } else {
                        a.rates = (0..n).filter(|k| 8 + 3 * k + 3 <= len).map(|k| at(8 + 3 * k)).collect();
                    }
                }
            }
            5 if len >= 7 && d[3] & 3 == 1 => {
                pending = None;
                let is_in = d[2] & 0x80 != 0;
                if cur.is_some() {
                    // wanted or not: the CS descriptor after it says
                    // whether it is a data endpoint (a synch/feedback
                    // endpoint has none and does not disqualify)
                    pending = Some((d[2], u16::from_le_bytes([d[4], d[5]]), is_in == want_in));
                }
            }
            0x25 if len >= 4 && d[2] == 1 => {
                // EP_GENERAL right after the endpoint: a data endpoint; bit 0, the rate's control
                match (cur.as_mut(), pending.take()) {
                    (Some(a), Some((ep, maxp, true))) if a.ep == 0 => {
                        (a.ep, a.max_packet, a.rate_control) = (ep, maxp, d[3] & 1 != 0);
                    }
                    (Some(_), Some((_, _, false))) => out = true, // other direction's data ep
                    _ => {}
                }
            }
            _ => pending = None,
        }
        i += len;
    }
    if done(&cur, out) { cur } else { None }
}

/// USB audio PCM (signed, little-endian, `sample_bytes` per sample)
/// to i16 samples. 24-bit drops its low byte (>> 8 of the 24-bit
/// value); anything else yields nothing.
pub fn pcm_to_i16(data: &[u8], sample_bytes: u8) -> Vec<i16> {
    match sample_bytes {
        1 => data.iter().map(|&b| (b as i16 - 128) << 8).collect(),
        2 => data.chunks_exact(2).map(|b| i16::from_le_bytes([b[0], b[1]])).collect(),
        3 => data.chunks_exact(3).map(|b| {
            // sign-extend the 24-bit value, then drop the low byte
            (i32::from_le_bytes([0, b[0], b[1], b[2]]) >> 16) as i16
        }).collect(),
        4 => data.chunks_exact(4)
            .map(|b| (i32::from_le_bytes([b[0], b[1], b[2], b[3]]) >> 16) as i16).collect(),
        _ => Vec::new(),
    }
}

/// A complete MIDI message as USB-MIDI event packets (cable 0).
pub fn usb_midi_packets(msg: &[u8]) -> Vec<[u8; 4]> {
    let mut out = Vec::new();
    let Some(&st) = msg.first() else { return out };
    if st == 0xf0 {
        let mut chunks = msg.chunks(3).peekable();
        while let Some(c) = chunks.next() {
            let end = chunks.peek().is_none() && c.last() == Some(&0xf7);
            let cin = if end { 4 + c.len() as u8 } else { 4 };
            out.push([cin, c[0], *c.get(1).unwrap_or(&0), *c.get(2).unwrap_or(&0)]);
        }
        return out;
    }
    let cin = match st {
        0x80..=0xef => st >> 4,
        0xf1 | 0xf3 => 2,
        0xf2 => 3,
        0xf6 | 0xf7 => 5,
        0xf8..=0xff => 0xf,
        _ => return out,
    };
    out.push([cin, st, *msg.get(1).unwrap_or(&0), *msg.get(2).unwrap_or(&0)]);
    out
}

/// One USB-MIDI event packet into complete messages (`sysex` holds a SysEx under way).
pub fn midi_from_packet(p: &[u8; 4], sysex: &mut Vec<u8>, out: &mut Vec<Vec<u8>>) {
    let n = match p[0] & 0xf {
        0x4 => {
            // a device streaming SysEx-start packets forever must
            // not grow the reassembly buffer without bound: past
            // 64 KiB the message is dropped (a later end packet
            // then completes whatever followed, also bounded)
            if sysex.len() + 3 > 64 * 1024 {
                sysex.clear();
            } else {
                sysex.extend_from_slice(&p[1..4]);
            }
            return;
        }
        0x5 | 0xf => 1,
        0x2 | 0x6 | 0xc | 0xd => 2,
        0x3 | 0x7 | 0x8..=0xb | 0xe => 3,
        _ => return,
    };
    let cin = p[0] & 0xf;
    if (5..=7).contains(&cin) && (!sysex.is_empty() || p[1] == 0xf0) {
        sysex.extend_from_slice(&p[1..1 + (cin as usize - 4)]);
        out.push(std::mem::take(sysex));
        return;
    }
    out.push(p[1..1 + n].to_vec());
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn host_midi_and_device_sysex_queues_are_capped() {
        let mut u = Usb::default();
        for _ in 0..5000 {
            u.midi_send(&[0x90, 60, 100]);
        }
        assert_eq!(u.midi_pending(), 4096);
        assert_eq!(u.midi_out_dropped, 5000 - 4096);
        // endless SysEx-start packets: reassembly stays bounded
        let (mut sx, mut out) = (Vec::new(), Vec::new());
        for _ in 0..40_000 {
            midi_from_packet(&[0x04, 0xf0, 0x01, 0x02], &mut sx, &mut out);
            assert!(sx.len() <= 64 * 1024);
        }
        assert!(out.is_empty(), "no end packet, no message");
    }

    #[test]
    fn pcm_decodes_every_subframe_size() {
        assert_eq!(pcm_to_i16(&[0x80, 0xff, 0x00], 1), [0, 32512, -32768]);
        assert_eq!(pcm_to_i16(&[0x00, 0x80, 0xff, 0x7f], 2), [-32768, 32767]);
        // 24-bit: full-scale, -1, and a small negative (stock packet
        // bytes 1f 3a fe = -116161, i.e. -454 in i16, not clipped)
        assert_eq!(pcm_to_i16(&[0x00, 0x00, 0x80, 0xff, 0xff, 0x7f, 0x1f, 0x3a, 0xfe], 3),
                   [-32768, 32767, -454]);
        assert_eq!(pcm_to_i16(&[0, 0, 0, 0x80], 4), [-32768]);
        assert!(pcm_to_i16(&[1, 2, 3], 5).is_empty());
    }

    #[test]
    fn midi_packets_round_trip() {
        let msgs: Vec<Vec<u8>> = vec![
            vec![0x90, 60, 100],
            vec![0xc0, 4],
            vec![0xf0, 0x00, 0x32, 0x45, 0x00, 0x00, 0x00, 0x40, 0x7f, 0xf7],
            vec![0xf0, 0x22, 0x24, 0x35, 0x7f, 0xf7],
            vec![0xf0, 1, 0xf7],
            vec![0xf8],
        ];
        let mut sx = Vec::new();
        let mut out = Vec::new();
        for m in &msgs {
            for p in usb_midi_packets(m) {
                midi_from_packet(&p, &mut sx, &mut out);
            }
        }
        assert_eq!(out, msgs);
    }

    /// RAM for the endpoints' DMA.
    struct Ram(Vec<u8>);
    impl Dma for Ram {
        fn dma_read8(&mut self, addr: u32) -> u8 {
            self.0[addr as usize & 0xfff]
        }
        fn dma_write8(&mut self, addr: u32, v: u8) {
            self.0[addr as usize & 0xfff] = v;
        }
    }

    const EP0_BUF: u32 = 0x100;
    const EP1_TX: u32 = 0x200;
    const EP1_RX: u32 = 0x300;
    const EP4_TX: u32 = 0x400;
    const EP3_RX: u32 = 0x500;

    /// A USB-MIDI device's firmware that polls the SIE, as Felucca's usb.c does: EP0's
    /// requests from a descriptor table, then MIDI on EP1 both ways.
    struct Fw {
        t: u64,
        conf: Vec<u8>,
        addr: Option<u8>,
        got: Vec<u8>,
        /// USB audio: the alternate setting the host chose, SET_CUR's rate (its data stage
        /// pending), and the next frame's value; `feed` off: no packet queued.
        alt: u8,
        rate: u32,
        cur_data: bool,
        next: u16,
        feed: bool,
        /// SET_CUR stalled (a device with a fixed rate).
        refuse_cur: bool,
        /// The serial string stalled (a device that advertises one it does not serve).
        refuse_serial: bool,
        /// The rest of a descriptor longer than a packet (EP0 sends 64 bytes at a time).
        rest: Vec<u8>,
        /// Iso OUT (EP3) bytes the host played to the device.
        got_audio: Vec<u8>,
    }
    impl Fw {
        fn new(conf: Vec<u8>) -> Self {
            Fw { t: 0, conf, addr: None, got: Vec::new(), alt: 0, rate: 0, cur_data: false, next: 0, feed: true,
                 refuse_cur: false, refuse_serial: false, rest: Vec::new(), got_audio: Vec::new() }
        }
        fn w(&mut self, u: &mut Usb, r: u32, v: u8) {
            u.write(USB_LO + 4, r << 8 | v as u32, self.t);
            self.t += 10;
        }
        fn r(&mut self, u: &mut Usb, r: u32) -> u8 {
            u.write(USB_LO + 4, r << 8 | 0x4000, self.t);
            self.t += 10;
            let v = u.read(USB_LO + 4, self.t);
            assert!(v & 0x8000 != 0, "the SIE answers");
            v as u8
        }
        fn desc(&self, wv: u16) -> Vec<u8> {
            match wv {
                0x0100 => vec![18, 1, 0x10, 1, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0, 1, 1, 2, 3, 1],
                0x0200 => self.conf.clone(),
                0x0300 => vec![4, 3, 0x09, 0x04],
                0x0301 => vec![10, 3, b'A', 0, b'c', 0, b'm', 0, b'e', 0],
                0x0302 => vec![10, 3, b'T', 0, b'e', 0, b's', 0, b't', 0],
                0x0303 => vec![6, 3, b'4', 0, b'2', 0],
                _ => Vec::new(),
            }
        }
        /// After each frame: what the main loop does.
        fn poll(&mut self, u: &mut Usb, ram: &mut Ram) {
            let tx = self.r(u, S_INTRTX1);
            if tx & 1 != 0 {
                self.w(u, S_INDEX, 0);
                let csr = self.r(u, S_CSR0);
                if csr & 1 == 0 && !self.rest.is_empty() {
                    if csr & 2 == 0 {
                        // the packet before went: the next one
                        let d = std::mem::take(&mut self.rest);
                        self.ep0_in(u, ram, &d, 0);
                    }
                } else if csr & 1 == 0 {
                    if let Some(a) = self.addr.take() {
                        self.w(u, S_FADDR, a); // after SET_ADDRESS's status stage
                    }
                } else if self.cur_data {
                    // SET_CUR's data stage: 3 bytes, the rate
                    let n = self.r(u, S_COUNT0) as u32;
                    let d: Vec<u8> = (0..n).map(|i| ram.dma_read8(EP0_BUF + i)).collect();
                    self.rate = u32::from(d[0]) | u32::from(d[1]) << 8 | u32::from(d[2]) << 16;
                    self.cur_data = false;
                    self.w(u, S_CSR0, 0x40 | 0x08);
                } else {
                    let s: Vec<u8> = (0..8).map(|i| ram.dma_read8(EP0_BUF + i)).collect();
                    let (wv, wl) = (u16::from_le_bytes([s[2], s[3]]), u16::from_le_bytes([s[6], s[7]]) as usize);
                    match (s[0], s[1]) {
                        (0x80, 6) if self.refuse_serial && wv == 0x0303 => self.w(u, S_CSR0, 0x40 | 0x20),
                        (0x80, 6) => {
                            let d = self.desc(wv);
                            let n = d.len().min(wl);
                            self.ep0_in(u, ram, &d[..n], 0x40);
                        }
                        (0, 5) => {
                            self.addr = Some(s[2]);
                            self.w(u, S_CSR0, 0x40 | 0x08);
                        }
                        (0x01, 0x0b) => {
                            self.alt = s[2];
                            self.w(u, S_INDEX, 4);
                            self.w(u, S_TXCSR2, 0x40); // isochronous
                            self.w(u, S_INDEX, 0);
                            self.w(u, S_CSR0, 0x40 | 0x08);
                        }
                        // standard requests the editor probe makes
                        (0x80, 0x08) => self.ep0_in(u, ram, &[1], 0x40),
                        (0x81, 0x0a) => {
                            let alt = if s[4] == 2 { self.alt } else { 0 };
                            self.ep0_in(u, ram, &[alt], 0x40);
                        }
                        (0x80, 0x00) | (0x81, 0x00) | (0x82, 0x00) =>
                            self.ep0_in(u, ram, &[0, 0], 0x40),
                        (0x02, 0x01) => { // CLEAR_FEATURE(ENDPOINT_HALT) on EP1 IN
                            self.w(u, S_INDEX, 1);
                            self.w(u, S_CSR0, 0);
                            self.w(u, S_INDEX, 0);
                            self.w(u, S_CSR0, 0x40 | 0x08);
                        }
                        (0x02, 0x03) => { // SET_FEATURE(ENDPOINT_HALT)
                            self.w(u, S_INDEX, 1);
                            self.w(u, S_CSR0, 0x10);
                            self.w(u, S_INDEX, 0);
                            self.w(u, S_CSR0, 0x40 | 0x08);
                        }
                        (0x22, 0x01) if self.refuse_cur => self.w(u, S_CSR0, 0x40 | 0x20), // SendStall
                        (0x22, 0x01) => {
                            self.cur_data = true; // the data stage follows
                            self.w(u, S_CSR0, 0x40);
                        }
                        _ => self.w(u, S_CSR0, 0x40 | 0x08),
                    }
                }
            }
            let intrrx = self.r(u, S_INTRRX1);
            if intrrx & 2 != 0 {
                self.w(u, S_INDEX, 1);
                let n = self.r(u, S_COUNT0) as u32;
                self.got.extend((0..n).map(|i| ram.dma_read8(EP1_RX + i)));
                self.w(u, S_RXCSR1, 0);
            }
            if intrrx & 8 != 0 {
                // iso OUT playback on EP3: take the packet, re-arm
                self.w(u, S_INDEX, 3);
                let n = self.r(u, S_COUNT0) as u32
                    | (self.r(u, S_RXCOUNT2) as u32) << 8;
                self.got_audio.extend((0..n).map(|i| ram.dma_read8(EP3_RX + i)));
                self.w(u, S_RXCSR1, 0);
            }
            if self.alt == 1 && self.feed {
                // a packet of 44 stereo frames on EP4 once the last one went: L = R = a counter
                self.w(u, S_INDEX, 4);
                if self.r(u, S_CSR0) & 1 == 0 {
                    for k in 0..44u32 {
                        for c in 0..2u32 {
                            let v = self.next.to_le_bytes();
                            ram.dma_write8(EP4_TX + 4 * k + 2 * c, v[0]);
                            ram.dma_write8(EP4_TX + 4 * k + 2 * c + 1, v[1]);
                        }
                        self.next = self.next.wrapping_add(1);
                    }
                    u.write(USB_LO + 0x34, 176, self.t);
                    self.w(u, S_CSR0, 1);
                }
            }
        }
        /// IN data on EP0, 64 bytes at a time (the rest after the host has taken this packet):
        /// `serviced` 0x40 with the first packet (ServicedRxPktRdy of its SETUP).
        fn ep0_in(&mut self, u: &mut Usb, ram: &mut Ram, d: &[u8], serviced: u8) {
            let n = d.len().min(64);
            for (i, &b) in d[..n].iter().enumerate() {
                ram.dma_write8(EP0_BUF + i as u32, b);
            }
            u.write(USB_LO + 8, n as u32, self.t);
            self.rest = d[n..].to_vec();
            // (a packet of exactly 64 that ends it: the host's short-packet rule needs a ZLP; not here)
            let end = if self.rest.is_empty() { 0x08 } else { 0 };
            self.w(u, S_CSR0, serviced | end | 0x02);
        }

        /// One USB-MIDI packet to the computer on EP1.
        fn send(&mut self, u: &mut Usb, ram: &mut Ram, p: [u8; 4]) {
            for (i, &b) in p.iter().enumerate() {
                ram.dma_write8(EP1_TX + i as u32, b);
            }
            u.write(USB_LO + 0xc, 4, self.t);
            self.w(u, S_INDEX, 1);
            self.w(u, S_CSR0, 1);
        }
    }

    /// A configuration with a MIDI streaming interface, bulk OUT 1 and IN 0x81.
    fn midi_conf(total: u16) -> Vec<u8> {
        let mut c = vec![9, 2, total as u8, (total >> 8) as u8, 2, 1, 0, 0x80, 50];
        c.extend([9, 4, 0, 0, 0, 1, 1, 0, 0]);
        c.extend([9, 4, 1, 0, 2, 1, 3, 0, 0]);
        c.extend([9, 5, 0x01, 2, 64, 0, 0, 0, 0]);
        c.extend([9, 5, 0x81, 2, 64, 0, 0, 0, 0]);
        c
    }

    fn device(conf: Vec<u8>) -> (Usb, Fw, Ram) {
        let mut u = Usb { cable: true, sie_cycles: 1, ..Default::default() };
        u.write(USB_LO, 1 | 4, 0); // on, the SIE out of reset, every endpoint's DMA on
        u.write(USB_LO + 0x18, EP0_BUF, 0);
        u.write(USB_LO + 0x1c, EP1_TX, 0);
        u.write(USB_LO + 0x20, EP1_RX, 0);
        u.write(USB_LO + 0x38, EP4_TX, 0);
        u.write(USB_LO + 0x30, EP3_RX, 0); // EP3 OUT buffer
        (u, Fw::new(conf), Ram(vec![0; 0x1000]))
    }

    fn run(u: &mut Usb, fw: &mut Fw, ram: &mut Ram, frames: usize) {
        for _ in 0..frames {
            u.frame(ram, true);
            fw.poll(u, ram);
        }
    }

    /// Enumeration step by step (descriptors, SET_ADDRESS at its status stage, the product
    /// string, SET_CONFIGURATION), then MIDI both ways.
    #[test]
    fn a_polling_device_enumerates_and_talks_midi() {
        let (mut u, mut fw, mut ram) = device(midi_conf(45));
        run(&mut u, &mut fw, &mut ram, 200);
        assert_eq!(u.events, [UsbEvent::Configured { product: "Test".into(), vid: 0x1234, pid: 0x5678 }]);
        assert_eq!(u.product(), Some("Test"));
        assert_eq!(u.faddr, 9, "at the address the host gave");
        // the captured enumeration: descriptor bytes exactly as served, strings decoded
        let e = u.enumeration().expect("descriptors captured");
        assert_eq!((e.address, e.vid, e.pid), (9, 0x1234, 0x5678));
        assert_eq!(e.device, [18, 1, 0x10, 1, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0, 1, 1, 2, 3, 1]);
        assert_eq!(e.configuration, midi_conf(45));
        assert_eq!(e.lang, [4, 3, 0x09, 0x04]);
        assert_eq!((e.manufacturer_text.as_str(), e.product_text.as_str(), e.serial_text.as_str()),
                   ("Acme", "Test", "42"));
        assert_eq!(e.serial, [6, 3, b'4', 0, b'2', 0]);
        let report = u.report_lines().join("\n");
        assert!(report.contains("usb: cable=true configured=true address=9 vid=1234 pid=5678"), "{report}");
        assert!(report.contains("usb device descriptor (18 bytes): 120110010000004034127856000101020301"), "{report}");
        assert!(report.contains("usb string serial descriptor (6 bytes): 060334003200"), "{report}");

        u.midi_send(&[0x90, 60, 100]);
        run(&mut u, &mut fw, &mut ram, 2);
        assert_eq!(fw.got, [0x09, 0x90, 60, 100]);

        fw.send(&mut u, &mut ram, [0x08, 0x80, 60, 0]);
        run(&mut u, &mut fw, &mut ram, 2);
        assert_eq!(u.midi_take(), [vec![0x80, 60, 0]]);

        // the pull-up goes: off the bus
        u.frame(&mut ram, false);
        assert_eq!(u.events.last(), Some(&UsbEvent::Detached));
        assert_eq!(u.product(), None);
        assert!(!u.configured());
        assert!(u.enumeration().is_some(), "the capture outlives the detach (a headless report)");
    }

    /// MIDI's configuration and a USB audio streaming interface: IF 2, alt 0 without an
    /// endpoint, alt 1 with an isochronous IN endpoint 0x84 and a Type I format of 2 channels of
    /// 16 bits at 44100 or 48000 Hz.
    fn audio_conf() -> Vec<u8> {
        audio_conf_with(true, &[2, 0x44, 0xac, 0x00, 0x80, 0xbb, 0x00])
    }

    /// `audio_conf` with or without SET_CUR (the CS endpoint's bit 0), and the format's rates
    /// (bSamFreqType and its 3-byte rates; 0: a range, low and high).
    fn audio_conf_with(rate_control: bool, rates: &[u8]) -> Vec<u8> {
        let mut c = midi_conf(0);
        c[4] = 3;
        c.extend([9, 4, 2, 0, 0, 1, 2, 0, 0]);
        c.extend([9, 4, 2, 1, 1, 1, 2, 0, 0]);
        c.extend([7, 0x24, 1, 2, 1, 1, 0]);
        c.extend([(8 + rates.len() - 1) as u8, 0x24, 2, 1, 2, 2, 16]);
        c.extend(rates);
        c.extend([9, 5, 0x84, 0x05, 196, 0, 1, 0, 0]);
        c.extend([7, 0x25, 1, rate_control as u8, 0, 0, 0]);
        let n = c.len() as u16;
        c[2..4].copy_from_slice(&n.to_le_bytes());
        c
    }

    /// The host records a USB audio device: it finds the stream, chooses its alternate setting
    /// (SET_INTERFACE), asks for 48 kHz (SET_CUR with its data stage), then takes a packet a
    /// frame; a frame the device queued nothing for comes back empty, with UnderRun set.
    #[test]
    fn a_usb_audio_device_is_recorded() {
        assert_eq!(find_audio(&audio_conf()), Some(AudioStream { interface: 2, alt: 1, ep: 0x84, max_packet: 196,
                                                                channels: 2, sample_bytes: 2, rates: vec![44_100, 48_000],
                                                                rate_range: None, rate_control: true }));
        assert_eq!(find_audio(&midi_conf(45)), None);
        // a continuous range offers what lies in it
        let a = find_audio(&audio_conf_with(true, &[0, 0x40, 0x1f, 0x00, 0x80, 0xbb, 0x00])).unwrap();
        assert_eq!((a.rate_range, a.offers(44_100), a.offers(96_000), a.default_rate()), (Some((8_000, 48_000)), true, false, 8_000));
        // a playback interface: an iso OUT data endpoint and its iso IN feedback endpoint (no CS endpoint
        // descriptor after it) is no recording
        let mut p = midi_conf(0);
        p[4] = 3;
        p.extend([9, 4, 2, 0, 0, 1, 2, 0, 0]);
        p.extend([9, 4, 2, 1, 2, 1, 2, 0, 0]);
        p.extend([11, 0x24, 2, 1, 2, 2, 16, 1, 0x44, 0xac, 0x00]);
        p.extend([9, 5, 0x03, 0x05, 196, 0, 1, 0, 0x83]);
        p.extend([7, 0x25, 1, 1, 0, 0, 0]);
        p.extend([9, 5, 0x83, 0x11, 3, 0, 1, 1, 0]);
        let n = p.len() as u16;
        p[2..4].copy_from_slice(&n.to_le_bytes());
        assert_eq!(find_audio(&p), None);
        let (mut u, mut fw, mut ram) = device(audio_conf());
        u.audio_record(48_000);
        run(&mut u, &mut fw, &mut ram, 200);
        assert_eq!(u.product(), Some("Test"));
        assert_eq!((fw.alt, fw.rate, u.audio_rate), (1, 48_000, 48_000), "SET_INTERFACE, SET_CUR");
        let pkts = u.audio_packets;
        assert!(pkts > 10 && u.audio_empty == 0, "{pkts} packets, {} empty", u.audio_empty);
        let left: Vec<i16> = u.audio.iter().step_by(2).copied().collect();
        assert_eq!(left.len(), 44 * pkts as usize);
        assert!(left.windows(2).all(|w| w[1] == w[0].wrapping_add(1)), "every frame, in order");

        fw.feed = false; // nothing queued: an empty packet a frame, and UnderRun
        run(&mut u, &mut fw, &mut ram, 5);
        assert!(u.audio_empty >= 4 && u.audio_underruns == u.audio_empty, "{} empty", u.audio_empty);
        fw.w(&mut u, S_INDEX, 4);
        assert_eq!(fw.r(&mut u, S_CSR0) & 4, 4, "UnderRun");
        fw.w(&mut u, S_CSR0, 0);
        assert_eq!(fw.r(&mut u, S_CSR0) & 4, 0, "cleared by a write");

        // not asked for: no SET_INTERFACE, nothing recorded
        let (mut u, mut fw, mut ram) = device(audio_conf());
        run(&mut u, &mut fw, &mut ram, 200);
        assert_eq!((fw.alt, u.audio_packets), (0, 0));

        // no rate control on the endpoint: no SET_CUR, its own (first) rate
        let (mut u, mut fw, mut ram) = device(audio_conf_with(false, &[2, 0x44, 0xac, 0x00, 0x80, 0xbb, 0x00]));
        u.audio_record(48_000);
        run(&mut u, &mut fw, &mut ram, 200);
        assert_eq!((fw.alt, fw.rate, u.audio_rate), (1, 0, 44_100));
        assert!(u.audio_packets > 10);

        // SET_CUR stalled: the stream at the device's own rate all the same
        let (mut u, mut fw, mut ram) = device(audio_conf());
        fw.refuse_cur = true;
        u.audio_record(48_000);
        run(&mut u, &mut fw, &mut ram, 200);
        assert_eq!((fw.alt, fw.rate, u.audio_rate), (1, 0, 44_100));
        assert!(u.audio_packets > 10, "{} packets", u.audio_packets);

        // a chip reset: a fresh controller (plugged again), the recording kept
        let n = u.audio.len();
        let mut fresh = Usb { cable: true, sie_cycles: 1, ..Default::default() };
        fresh.keep_recording(&mut u);
        assert_eq!((fresh.audio.len(), fresh.audio_want, fresh.audio_rate), (n, Some(48_000), 44_100));
    }

    /// A serial string the firmware advertises but stalls is skipped: the
    /// device still configures, with an empty serial capture. And with no
    /// cable at all the report says so and captures nothing.
    #[test]
    fn a_stalled_serial_string_is_skipped() {
        let (mut u, mut fw, mut ram) = device(midi_conf(45));
        fw.refuse_serial = true;
        run(&mut u, &mut fw, &mut ram, 200);
        assert!(u.configured(), "events: {:?}", u.events);
        let e = u.enumeration().unwrap();
        assert_eq!((e.product_text.as_str(), e.serial_text.as_str(), e.serial.len()), ("Test", "", 0));

        let bare = Usb::default();
        assert!(bare.enumeration().is_none());
        assert!(bare.report_lines()[0].starts_with("usb: cable=false configured=false"), "{:?}", bare.report_lines());
    }

    /// Interfaces/endpoints parse out of a captured configuration
    /// (stock Pocket AMP shape: audio AC/AS-out/AS-in, MIDI AC/MS).
    #[test]
    fn interfaces_parse_from_a_configuration() {
        let mut c = audio_conf(); // MIDI IF0/1 + audio-in IF2
        c[4] = 4;
        c.extend([9, 4, 3, 0, 0, 1, 2, 0, 0]);
        c.extend([9, 4, 3, 1, 1, 1, 2, 0, 0]);
        c.extend([7, 0x24, 1, 2, 1, 1, 0]);
        c.extend([11, 0x24, 2, 1, 2, 3, 24, 1, 0x44, 0xac, 0x00]);
        c.extend([9, 5, 0x03, 0x05, 0x0e, 0x01, 1, 0, 0]);
        c.extend([7, 0x25, 1, 0, 0, 0, 0]);
        let n = c.len() as u16;
        c[2..4].copy_from_slice(&n.to_le_bytes());
        let ifs = parse_interfaces(&c);
        assert_eq!(ifs.len(), 6);
        assert_eq!(ifs[1].class_name(), "midi-streaming");
        assert_eq!(ifs[1].endpoints.len(), 2);
        assert_eq!((ifs[1].endpoints[0].addr, ifs[1].endpoints[0].transfer_name()),
                   (0x01, "bulk"));
        let out = find_audio_out(&c).expect("iso OUT stream");
        assert_eq!((out.interface, out.alt, out.ep, out.max_packet, out.channels,
                    out.sample_bytes, out.rates.clone()),
                   (3, 1, 0x03, 270, 2, 3, vec![44_100]));
        assert_eq!(find_audio(&c).map(|a| a.ep), Some(0x84), "IN stream still found");
        // truncated descriptor: parse stops, keeps what it had
        assert_eq!(parse_interfaces(&c[..20]).len(), 1);
    }

    /// The class data probe against the synthetic device: MIDI note
    /// on/off out the bulk endpoint, audio iso IN recorded, audio
    /// iso OUT played and consumed, counters in the report.
    #[test]
    fn data_probe_exercises_midi_and_audio() {
        let mut c = audio_conf();
        c[4] = 4;
        c.extend([9, 4, 3, 0, 0, 1, 2, 0, 0]);
        c.extend([9, 4, 3, 1, 1, 1, 2, 0, 0]);
        c.extend([7, 0x24, 1, 2, 1, 1, 0]);
        c.extend([11, 0x24, 2, 1, 2, 2, 16, 1, 0x44, 0xac, 0x00]);
        c.extend([9, 5, 0x03, 0x05, 196, 0, 1, 0, 0]);
        c.extend([7, 0x25, 1, 0, 0, 0, 0]);
        let n = c.len() as u16;
        c[2..4].copy_from_slice(&n.to_le_bytes());
        let (mut u, mut fw, mut ram) = device(c);
        u.data_probe();
        run(&mut u, &mut fw, &mut ram, 900);
        assert!(u.configured(), "events: {:?}", u.events);
        assert!(u.probe_errors.is_empty(), "{:?}", u.probe_errors);
        assert!(u.out_packets >= 2, "note on+off: {}", u.out_packets);
        assert!(fw.got.windows(4).any(|w| w == [0x09, 0x90, 60, 100]), "note on {:?}", fw.got);
        assert!(fw.got.windows(4).any(|w| w == [0x08, 0x80, 60, 0]), "note off");
        assert!(u.audio_packets > 50 && !u.audio.is_empty(),
                "audio in {} packets {} samples", u.audio_packets, u.audio.len());
        assert!(u.audio_out_ack > 50 && u.audio_out_bytes > 0,
                "audio out ack {} nak {} stall {}", u.audio_out_ack, u.audio_out_nak, u.audio_out_stall);
        assert!(!fw.got_audio.is_empty(), "device consumed playback bytes");
        let report = u.report_lines().join("\n");
        assert!(report.contains("usb interface 1 alt 0"), "{report}");
        assert!(report.contains("midi-streaming"), "{report}");
        assert!(report.contains("usb data probe=true"), "{report}");
    }


    /// The editor probe against the synthetic device: standard
    /// requests answered, alt switching read back, endpoint halt
    /// stalls the IN poll until cleared, SysEx reaches the bulk OUT
    /// endpoint fragmented, SET_CONFIGURATION 0 and back.
    #[test]
    fn editor_probe_exercises_the_standard_surface() {
        let (mut u, mut fw, mut ram) = device(audio_conf());
        u.editor_probe();
        run(&mut u, &mut fw, &mut ram, 900);
        assert!(u.configured(), "events: {:?}", u.events);
        let r = u.editor_results.join("; ");
        for want in ["get_configuration=ok:01", "get_interface2=ok:00",
                     "get_status_ep0x81=ok:0000", "set_interface2_alt1=ok",
                     "get_interface2_after_alt1=ok:01", "get_interface2_restored=ok:00",
                     "set_halt_ep0x81=ok", "poll_halted_ep0x81=stall",
                     "clear_halt_ep0x81_again=ok", "poll_cleared_ep0x81=nak",
                     "sysex_identity_request=sent6b", "sysex_200b=sent200b",
                     "set_configuration_0=ok", "get_configuration_deconfigured=ok:01",
                     "note_after_reconfigure=sent3b"] {
            assert!(r.contains(want), "missing {want} in {r}");
        }
        // the identity request and the SysEx head reached the device
        assert!(fw.got.windows(4).any(|w| w == [0x04, 0xf0, 0x7e, 0x7f]), "{:?}", &fw.got[..fw.got.len().min(64)]);
        assert!(u.report_lines().join("\n").contains("usb editor results=["));
    }

    /// Suspend stops SOF and transactions (queued MIDI waits),
    /// resume delivers it, a scripted bus reset re-enumerates.
    #[test]
    fn suspend_resume_and_scripted_bus_reset() {
        let (mut u, mut fw, mut ram) = device(midi_conf(45));
        run(&mut u, &mut fw, &mut ram, 200);
        assert!(u.configured());
        u.bus_action(UsbBusAction::Suspend);
        assert!(u.suspended());
        let frame = u.frame;
        u.midi_send(&[0x90, 60, 100]);
        run(&mut u, &mut fw, &mut ram, 50);
        assert_eq!(u.frame, frame, "no SOF while suspended");
        assert!(fw.got.is_empty(), "nothing delivered while suspended");
        u.bus_action(UsbBusAction::Suspend); // idempotent
        assert_eq!(u.bus_suspends, 1);
        u.bus_action(UsbBusAction::Resume);
        run(&mut u, &mut fw, &mut ram, 5);
        assert_eq!(fw.got, [0x09, 0x90, 60, 100], "queued MIDI delivered after resume");
        u.bus_action(UsbBusAction::BusReset);
        run(&mut u, &mut fw, &mut ram, 300);
        assert!(u.configured(), "re-enumerated: {:?}", u.events);
        assert_eq!(u.events.iter().filter(|e| matches!(e, UsbEvent::Configured { .. })).count(), 2);
        assert!(u.report_lines().join("\n").contains("usb bus suspended=false suspends=1 resumes=1 resets=1"));
    }

    #[test]
    fn random_configurations_parse_without_panicking() {
        // firmware-controlled bytes: any descriptor soup must parse
        // to something bounded, never panic or loop
        let mut state = 0x1357_9bdf_2468_ace0u64;
        let mut next = move || {
            state = state.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (state >> 33) as u8
        };
        for _ in 0..5_000 {
            let len = (next() as usize) % 300;
            let conf: Vec<u8> = (0..len).map(|_| next()).collect();
            let ifs = parse_interfaces(&conf);
            assert!(ifs.len() <= conf.len() / 2 + 1);
            for i in &ifs {
                assert!(i.endpoints.len() <= conf.len() / 2 + 1);
            }
        }
    }

    #[test]
    fn malformed_configurations_parse_without_panicking() {
        // empty, zero-length and 1-length descriptors: stop, keep nothing
        assert!(parse_interfaces(&[]).is_empty());
        assert!(parse_interfaces(&[0, 4, 0, 0]).is_empty());
        assert!(parse_interfaces(&[1, 4]).is_empty());
        // a descriptor claiming past the end stops the parse there
        let mut c = vec![9, 2, 0, 0, 1, 1, 0, 0x80, 50];
        c.extend([9, 4, 0, 0, 1, 1, 3, 0, 0]);
        c.extend([200, 5, 0x84, 2, 64, 0, 0]); // endpoint past the end
        let ifs = parse_interfaces(&c);
        assert_eq!(ifs.len(), 1);
        assert!(ifs[0].endpoints.is_empty(), "truncated endpoint not invented");
        // an endpoint before any interface is dropped, not attached
        let c = [7, 5, 0x84, 2, 64, 0, 0, 9, 4, 0, 0, 0, 3, 0, 0, 0];
        let ifs = parse_interfaces(&c);
        assert_eq!(ifs.len(), 1);
        assert!(ifs[0].endpoints.is_empty());
        assert_eq!(ifs[0].class_name(), "hid");
        // short interface/endpoint descriptors are skipped by length
        let c = [5, 4, 0, 0, 0, 5, 5, 0x84, 2, 64, 0];
        assert!(parse_interfaces(&c).is_empty());
    }

    /// A configuration whose wTotalLength is too short for one (or 0) fails the enumeration
    /// instead of reading past it.
    #[test]
    fn a_short_configuration_fails_the_enumeration() {
        for total in [0u16, 4, 8] {
            let (mut u, mut fw, mut ram) = device(midi_conf(total));
            run(&mut u, &mut fw, &mut ram, 200);
            assert!(matches!(u.events.as_slice(), [UsbEvent::Failed(_)]), "wTotalLength {total}: {:?}", u.events);
            assert_eq!(u.product(), None);
        }
    }
}
