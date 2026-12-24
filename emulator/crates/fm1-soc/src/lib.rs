//! FM-1 SoC: memory map + peripherals.
//!
//! Memory map (recon + Felucca HAL headers + corpus literals):
//!   0x0200_0000  XIP flash (app window) — code runs from here
//!   0x01c0_0000  data RAM (≥512 KiB; BOOT_STATE at 0x01C7FD80 observed)
//!   0x5000_0-    GPIO ports A..H (0x40 stride: OUT+0, DIR+8, DIE+C, PU+10, PD+14)
//!   0x5100_|     IOMAP
//!   0x1000_-0x1002  clock
//!   0x1080_0/0x1090_0  TIMER4/TIMER5 (periph.rs: their counts follow the cycle clock)
//!   0x11c0_0-    SPI0 = external NOR flash (model in spiflash.rs; CS = PD0)
//!   0x11d0_0-    SPI1 = LCD (ST7789-class 240×240, model in lcd.rs)
//!   0x1180_0-    USB
//!   0x1210_0-    UART1 (MIDI IN)
//!   0x1310_0-    ADC
//!   0x1eee000-   interrupt controller (0x1eee008 bit14 = ready, polled by the
//!                RAM early-init; the rest stored bits)
//!   0x1eee240    DBG_MSG debug box (console)
//!   0x01f0_0000  SRAM banks (256 KiB; cleared by the early init, config block at 0x1f28000)
//!   0x01c0xxxx 'negative' long-call targets are RAM-resident .data code
//!   (copied from flash 0x02084820 by the CRT), not a mask ROM
//!
//! Policy: unknown MMIO accesses are logged and return a benign default —
//! never silently swallowed. The access log is the reverse-engineering
//! roadmap.

use fm1_core::Bus;

pub mod ble;
pub mod script;
pub mod flaky;
pub mod hwdsp;
pub mod hweq;
pub mod hwsrc;
mod hwsrc_kernel;
pub mod fwsc;
mod lcd;
pub mod machine;
pub mod p33;
pub mod periph;
mod ram;
pub mod refill;
pub mod smk;
mod spiflash;
pub mod usb;

pub use ble::{Ble, BleState, ConnEvent, ConnParams, ConnSchedule, PeerAction, PeerOutcome};
pub use lcd::{write_bmp, Lcd};
pub use periph::{Action, Periph, CPU_HZ, VEC_BASE};
pub use ram::Ram;
pub use spiflash::{FlashPart, SpiFlash, FLASH_SIZE};

pub const XIP_BASE: u32 = 0x0200_0000;
pub const RAM_BASE: u32 = 0x01c0_0000;
pub const OVL_BASE: u32 = 0x0400_0000;
pub const SRAM2_BASE: u32 = 0x01f0_0000;
/// The stock V13 firmware's .bd_base: what the BT baseband's window register 0x2FC44 reads
/// before a firmware writes it (each stock image writes its own .bd_base there: V13 this,
/// the SMK-37's v016 0x01C09A18).
pub const BT_WINDOW_BASE: u32 = 0x01c0_9e7c;
/// The flash offset behind XIP 0x02000000 (the stock layout: the app area starts at 0x4000).
pub const XIP_FLASH_OFFSET: usize = 0x4000;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UnknownAccess {
    pub addr: u32,
    pub width: u8,
    pub is_write: bool,
    pub value: u32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Region {
    Xip,
    Ram,
    Ovl,
    Gpio,
    Iomap,
    Clk,
    Timer,
    Spi0,
    Spi1,
    Usb,
    Uart1,
    Adc,
    Ana,
    /// The power domain's register port (p33.rs).
    P33,
    Bt,
    Spi2,
    Crc,
    Rand,
    XipFlash,
    /// SFCENC: the SFC's decryption and its plain window.
    Sfcenc,
    /// SFC controller (0x40200: bit31 busy, [11:8] read mode; XIP enable).
    Sfc,
    /// Stored-only registers with no modeled side effect: the SFC /
    /// clock-divider / AES region around Sfc/Sfcenc (0x40000..0x41fff,
    /// 0x40400/0x40500 read by the stock clock table, AES at 0x41200),
    /// the P33 mailbox words (0x13e00..0x13e07) and two unidentified
    /// small SFR blocks (0x13400, 0x13600). Semantics UNVERIFIED.
    Stored,
    /// Pocket AMP PLL/PMU block (0x16a00..0x16a1f, beside the second
    /// USB PHY at 0x16800): stored, except the PMU status word 0x16a10
    /// whose bit 16 is the charging state, active low (0 = USB power
    /// present; UNVERIFIED on hardware). PocketAmp-scoped: the SMK-37
    /// keeps its USB PHY model over the whole 0x16800..0x16a1f range,
    /// the Pocket AMP maps the PHY part (0x16800..0x169ff) the same
    /// way and only this PMU tail differently, the FM-1 stays unknown.
    Pmu,
    /// RF/BLE block (0x14000..0x140ff) and the Wi-Fi MAC/BBP window
    /// (0x30000..0x31fff: 0x30f00/04 radio config, 0x31004 MAC, 0x3101c
    /// BBP port): stored, radio behavior not modeled. Exception: the
    /// BBP port 0x3101c reads 0 (idle status). Storing it verbatim
    /// (commit 5ce5c17) left the stock firmware waiting on the port
    /// and its LCD task never drew: 1 blank frame instead of 108+.
    /// Bisected 2026-12-23: RF-die SPI 0x14028/2c stored is harmless,
    /// 0x3101c stored alone reproduces the blank UI.
    Rf,
    Dbg,
    /// The CPU's guards (0x1EEE250..0x1EEE3FF: write limits, DBG_EN, PC limits): stored, and the PC
    /// limits watched (`Soc::pc_windows`)
    Guard,
    Irqc,
    /// Interrupt controller enable/priority words and software latch.
    Irqc2,
    /// ALNK0 I2S out.
    Alnk,
    /// JL_FFT, the FFT / vector unit (hwdsp.rs).
    HwDsp,
    /// JL_EQ and its RAM (hweq.rs).
    HwEq,
    /// JL_SRC, the sample-rate converter (hwsrc.rs).
    HwSrc,
    Sram2,
    Unknown,
}

/// The FM-1's flash cache as harbor's cache probe measured it on a real FM-1 (2026-10-24,
/// probes/cache.c): 32 KB (a 32 KB footprint hits, 64 KB misses), 64-byte lines (the cost doubles
/// with the stride up to 64), ~300 cycles a miss (1.29 us a load at a 64-byte stride). 4-way with LRU
/// is assumed (not measured). Shared by data reads from XIP and code fetched from XIP. Its costs
/// are in the strict clock's eighths of a cycle.
#[derive(Clone)]
pub struct XipCache {
    tags: [[u32; 4]; 128],
    age: [[u8; 4]; 128],
    pub misses: u64,
}

impl Default for XipCache {
    fn default() -> Self {
        XipCache { tags: [[u32::MAX; 4]; 128], age: [[0, 1, 2, 3]; 128], misses: 0 }
    }
}

impl XipCache {
    /// a miss, in the strict clock's ticks (eighths of a 240 MHz cycle): ~300 cycles
    pub const MISS_TICKS: u64 = 300 * 8;

    /// The line of addr is used: true when it was not in the cache (it is now, in the way least
    /// recently used)
    #[inline]
    pub fn access(&mut self, addr: u32) -> bool {
        let line = addr >> 6;
        let set = (line & 127) as usize;
        let (tags, age) = (&mut self.tags[set], &mut self.age[set]);
        let (way, miss) = match tags.iter().position(|&t| t == line) {
            Some(w) => (w, false),
            None => (age.iter().position(|&a| a == 3).unwrap_or(0), true),
        };
        if miss {
            tags[way] = line;
            self.misses += 1;
        }
        let was = age[way];
        for a in age.iter_mut() {
            if *a < was {
                *a += 1;
            }
        }
        age[way] = 0;
        miss
    }
}

/// Below this nothing answers: an access is bus-invalid (the guards' "NULL page")
const NULL_PAGE: u32 = 0x1000;
// The peripheral window, by table: `Soc::region` was a chain of some 30 compares with P33 near
// its end, and OberVave, ZP-12 and FM1-DOOM touch P33 tens of millions of times a second (a
// watchdog kick per round of their main loop; a quarter of FM1-DOOM's time was the chain).
const SFR_LO: u32 = 0x10000;
const SFR_HI: u32 = 0x14000;

/// The region of an address in the peripheral window (8-byte cells: every block there starts
/// and ends on one; `sfr_table_matches_ranges` checks it).
const fn sfr_region(a: u32) -> Region {
    match a {
        0x12e00..=0x12e3f => Region::Alnk,
        // clock/power block (PWR_CON, HSB/LSB dividers, RST_SRC at
        // 0x100c0, a further word at 0x10200) up to TIMER0: stored,
        // reset-cause bits UNVERIFIED
        0x10000..=0x103ff => Region::Clk,
        0x10400..=0x1091f => Region::Timer,
        0x11c00..=0x11c1f => Region::Spi0,
        0x11d00..=0x11d1f => Region::Spi1,
        0x11e00..=0x11e1f => Region::Spi2,
        0x11800..=0x1183f => Region::Usb,
        0x12100..=0x1212f => Region::Uart1,
        0x13100..=0x1311f => Region::Adc,
        0x13500..=0x1350f => Region::Crc,
        // unidentified small blocks beside SARADC/CRC/RAND (stock writes
        // 0x13400 = 0x6d once, 0x13600 |= 0x40 x4): stored, identity
        // UNVERIFIED
        0x13400..=0x1340f | 0x13600..=0x1360f => Region::Stored,
        0x13b00..=0x13b07 => Region::Rand,
        0x11900..=0x119ff => Region::Ana,
        // P33 mailbox words beside the P33 port (stock: 0x13e00 = 0x200c,
        // 0x13e04 |= 0x10): stored, not routed through the port
        0x13e00..=0x13e07 => Region::Stored,
        0x13e08..=0x13e0f => Region::P33,
        _ => Region::Unknown,
    }
}

static SFR_MAP: [Region; ((SFR_HI - SFR_LO) / 8) as usize] = {
    let mut t = [Region::Unknown; ((SFR_HI - SFR_LO) / 8) as usize];
    let mut i = 0;
    while i < t.len() {
        t[i] = sfr_region(SFR_LO + 8 * i as u32);
        i += 1;
    }
    t
};

/// A cheap hasher for register addresses (the SoC's register map): `std`'s SipHash cost the
/// SMK-37's stock firmware, which touches registers about a million times a second, a few
/// percent of its time.
#[derive(Default)]
pub struct AddrHasher(u64);

/// SFR words at aligned addresses below this live in `Soc::sfr_lo`.
const SFR_LO_END: u32 = 0x6_0000;
/// PLL0's two control words (JL_ANA), and what they read once a bootloader started it.
const PLL0_CON0: u32 = 0x119a0;
const PLL0_CON1: u32 = 0x119a4;
const PLL0_BOOT: (u32, u32) = (0x4540_0203, 0x3f50_3026);
/// The system-clock registers as M-VAVE's bootloader leaves them for the
/// 360 MHz setup (`Board::cpu_mhz`): CLK_SYS_CON source 6 = PLL1 * 2/3,
/// PLL1 540 MHz, HSB /2 + LSB /3, the mux on the PLL. Values from
/// pendel-bsp `fm1_clock.h` (read off FM-1 units; UNVERIFIED read back on a
/// Pocket AMP). Seeded on the Pocket AMP board only, before the run: a
/// firmware that checks the stock clock (FLIPSIDE's `flip_hal_clock_check`,
/// pendel-bsp's `fm1_clock_is_stock`) then sees it, instead of a zeroed
/// clock block no bootloader leaves. Register-only beyond that: writing
/// them does not move `Periph::hz` (the dividers stay unmodeled).
const CLK_BOOT: [(u32, u32); 5] = [
    (0x10014, 6),           // CLK_SYS_CON: PLL1 * 2/3
    (0x119a8, 0x0940_022b), // PLL1_CON0
    (0x119ac, 0x0750_310c), // PLL1_CON1
    (0x10008, 0x0001_0200), // CLK_HSB_CON: HSB /2, LSB /3 (bit 3, core 1, clear)
    (0x1000c, 0x1c1),       // CLK_MUX_CON: bit 8, system clock from the PLL mux
];

impl std::hash::Hasher for AddrHasher {
    fn finish(&self) -> u64 {
        self.0
    }
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.0 = (self.0 ^ b as u64).wrapping_mul(0x100_0000_01b3);
        }
    }
    fn write_u32(&mut self, v: u32) {
        self.0 = (v as u64).wrapping_mul(0x9e37_79b9_7f4a_7c15);
    }
}

/// What a core spins on (`Soc::waits`): the cores' hardware lock, or a byte lock at this address.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Wait {
    Lock,
    Byte(u32),
}

/// The board around the chip: the FM-1's panel, or the SMK-37's (SMK-37 Pro / Elite, MKE-P37
/// and Starrykey 37 Play share one: fm1-to-smk37 docs/01-hardware.md). Same chip, flash
/// layout, audio and update path; the panel's wiring differs (smk.rs).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Board {
    #[default]
    Fm1,
    Smk37,
    /// M-VAVE Pocket AMP (guitar amp, same AC791N): ALNK full duplex
    /// on channels 0 (TX) / 1 (RX) instead of the FM-1's TX channel 3.
    PocketAmp,
}

impl Board {
    /// The board a package is for, from its identity (`FM-1_015`, `SMK-37 Pro_016`, ...).
    /// The CPU clock the board's stock bootloader leaves running, in MHz: what
    /// `machine::Options::mhz` defaults to (`None`) for this board.
    ///
    /// Pocket AMP: 360. The chain of evidence is the FM-1's, same chip and
    /// M-VAVE loader: read off FM-1 units, PLL1 = 24 MHz / 12 * 270 = 540 MHz
    /// and the system clock 2/3 of it (pendel-bsp `fm1_clock.h`, MPL-2.0;
    /// FLIPSIDE's HAL clock check compares the same register values), and the
    /// app is entered at 360 MHz (docs/isa-notes.md, Boot). UNVERIFIED on a
    /// Pocket AMP unit itself: no loop-timing or register readback from that
    /// board is in either repo, so 360 there is the same-bootloader
    /// extrapolation, not a measurement.
    ///
    /// FM-1 / SMK-37 keep the upstream model's nominal 240: every FM-1
    /// timing calibration and pinned hash in this tree was taken at 240, and
    /// moving those boards is a separate, upstream-shaped decision.
    pub fn cpu_mhz(self) -> u64 {
        match self {
            Board::PocketAmp => 360,
            Board::Fm1 | Board::Smk37 => 240,
        }
    }

    pub fn of_identity(id: &str) -> Board {
        let u = id.to_ascii_uppercase();
        if u.starts_with("POCKET") {
            Board::PocketAmp
        } else if ["SMK", "MKE", "STARRYKEY"].iter().any(|p| u.starts_with(p)) {
            Board::Smk37
        } else {
            Board::Fm1
        }
    }
}

/// The SoC bus: XIP flash + data RAM + modeled peripherals + a logged stub.
pub struct Soc {
    pub board: Board,
    /// `Periph::hz` follows `Board::cpu_mhz` (no front end picked a clock:
    /// `machine::Options::mhz` was `None`), so `set_board` re-derives it.
    /// An explicitly picked clock stays, whatever board is wired after.
    clock_from_board: bool,
    /// The FM-1's flash part (its JEDEC id; `set_flash_part`): the stock Puya unless asked.
    pub flash_part: spiflash::FlashPart,
    /// The BT baseband's window base (0x2FC44), as the firmware set it.
    bt_window: u32,
    pub xip: Vec<u8>,
    pub ram: Ram,
    pub lcd: Lcd,
    /// SPI0 + the external NOR flash (1 MiB; `--flash` image loaded at 0).
    pub flash: SpiFlash,
    /// Console bytes written through DBG_MSG / UART-style debug boxes (the first `CONSOLE_MAX`).
    pub console: Vec<u8>,
    /// The guards' causes in DBG_MSG (bit 12 a PC outside its limits, 4 / 5 a read / write of
    /// unmapped space): set as a guard trips, cleared by DBG_MSG_CLR
    pub dbg_cause: u32,
    /// The PC limits were written: `machine::run_blocks` gives the core `pc_windows` again
    pub pc_guard_dirty: bool,
    /// The PC limits have raised their exception and not been re-armed: on an FM-1 a trip after
    /// the first sets DBG_MSG bit 12 but raises nothing until software writes DBG_CON (0x1EEE344)
    /// bit 18, as the SDK's `debug_msg_clear()` does (pi32v2-isa hw/fm1-2026-11-15-excprobe, groups 6 and 8 to 11: a fresh address, rewritten limits,
    /// windows opened and narrowed again, DBG_CON bit 17 alone: all quiet).
    pub pc_guard_spent: bool,
    /// EMU_MSG's causes (0x1EEF0D4, write 1 to clear): bit 0 a misaligned access (`strict_align`),
    /// bit 1 an illegal instruction (`Bus::illegal`)
    pub emu_cause: u32,
    /// The FM-1's LCD transfers take their time on the wire, as the SMK-37's (SPI1 at 60 MHz /
    /// (BAUD + 1): Felucca's and Dinghy's BAUD 4 is 12 MHz, a whole 240 x 240 frame ~77 ms). A
    /// firmware that waits for whole frames then gets that little done in between, as on an FM-1
    /// (FM-1 SID 2026-10-24: its tunes went silent on the device and played here, the transfers
    /// having finished at once). Off (the default): the FM-1's transfers finish at once, unless
    /// their interrupt is on. Set by the front end before the run (`lcd_timed_from_env`: fm1-live's
    /// and fm1-emu's FM1_STRICT / FM1_LCD_TIMED / FM1_LCD_INSTANT; fm1-web's `fm1_lcd_timed`).
    /// None: the board's default (`lcd_timed_now`).
    pub lcd_timed: Option<bool>,
    /// A 16- or 32-bit RAM access that is not aligned raises the CPU exception (EMU_MSG bit 0), as
    /// on an FM-1 (a probe, 2026-10-24: every misaligned load or store to RAM faulted; XIP reads
    /// across), and moves the aligned-down halfword or word, as an FM-1 does (pi32v2-isa hw/fm1-2026-11-15-excprobe, group 1; the chip
    /// takes the exception some 7 instructions later, here after the instruction). Only where
    /// loads and stores go through the bus: fm1-live's FM1_STRICT=1 runs without the JIT for it.
    pub strict_align: bool,
    /// The flash cache (FM1_STRICT): XIP reads and code fetched from XIP that miss it cost a line's
    /// fill (`XipCache`)
    pub xip_cache: Option<XipCache>,
    /// Core 1 is running: a flash cache miss stalls core 1, not the clock; its ticks gather in
    /// `core1_ticks` for `machine::Core1Bus` to take from core 1's budget, and what an instruction
    /// ran past a slice's end is `core1_debt`, owed from the next slice
    pub core1_charging: bool,
    pub core1_ticks: u64,
    pub core1_debt: u64,
    /// Core 1's time that was not run, in cycles: a run of it is 2^20 instructions at most
    /// (`machine::run_cpu1`), and what it was due beyond them, after cpu0's clock moved further
    /// in one go (an idle skip of more than 4.4 ms at 240 MHz), is dropped when the run used all
    /// 2^20. A run statistic, as `Periph::skipped`: a chip reset keeps it.
    pub core1_dropped: u64,
    /// FM1_TPROF: flash cache misses by (core << 32 | line address)
    pub miss_hist: Option<Box<std::collections::HashMap<u64, u64>>>,
    /// Overlay RAM (second bank, 0x04000000), written by the app CRT.
    pub ovl: Ram,
    /// SRAM banks at 0x01f00000 (cleared by the RAM early init).
    pub sram2: Ram,
    /// Reads so far of timer words the model does not know (`timer_read`): a read that counts,
    /// so a polling loop that makes one is not skipped (`pure_read`).
    pub ticks: u64,
    /// Timers, audio DMA, ADC, interrupt controller and the front panel.
    pub periph: Periph,
    /// Plain SFR words: the aligned ones below `SFR_LO_END` in an array (the GPIO and clock
    /// windows, written at every port write), the rest in the map.
    sfr_lo: Vec<u32>,
    sfr: std::collections::HashMap<u32, u32, std::hash::BuildHasherDefault<AddrHasher>>,
    /// Core 0 / 1 paused by the other (C0_CON / C1_CON bit 2 pulses, bit 3 resumes).
    paused: [bool; 2],
    /// The XIP window continues into the flash chip past the image (the stock layout, which
    /// the updater gives every firmware: April OS keeps its samples at flash 0x74000, read
    /// through XIP 0x02070000, and waits at boot until it finds them or a blank chip's 0xff).
    pub xip_flash: bool,
    /// The SFC decrypts the app area on the fly with the chip key (packages are installed
    /// scrambled): with a key (`sfc_boot`), what the window shows from the chip (a write, a
    /// restored flash file) is read through SFCENC: CON bit 0 decrypts, bit 1 leaves the plain
    /// window UNENC_L..=UNENC_H (XIP addresses) as stored. No key (a bare `--bin`): the chip as
    /// stored.
    sfc_key: Option<u16>,
    sfc_con: u32,
    sfc_unenc: (u32, u32),
    /// The window's 32-byte blocks that show the chip rather than the installed package: read
    /// again when the firmware sets SFCENC.
    sfc_from_flash: Vec<bool>,
    /// cpu0 released core 1: 0x10008 bit 3 (the stock firmware), or the first `|= 8` (run) on
    /// core 1's CON register 0x1EEE004 (M-VAVE's FM1 Open, after the newer AC79 SDK); latched
    /// until the runner starts cpu1, as firmwares hold the bit only while they wait for core 1
    /// to report in.
    pub cpu1_release: bool,
    /// core 1 was released once: a later run on 0x1EEE004 is the stock IPC's resume after a
    /// pause, not a release, and a later 0 -> 1 of 0x10008 bit 3 latches nothing (core 1 runs on).
    cpu1_released_once: bool,
    /// core 1 ran `idle`: it sleeps until an interrupt from its own bank is pending, as the
    /// chip's core does (`machine::run_cpu1` leaves it be meanwhile; before this its `idle`
    /// did nothing, and a core 1 that idles and feeds the watchdog each round, Bubba
    /// Machine's, cost as much as a busy one).
    pub cpu1_idle: bool,
    /// A fault on core 1 (an instruction it could not run: a jump into erased flash, COSMOS
    /// 0.23's package has its core 1 entry in a hole of 0xFF) stops that core alone and cpu0
    /// goes on, as the chip's would (felucca-bsp's `cpu2_fallback` is built for a core 1 that
    /// fails). Off, the default, the machine halts there as before: `run_cpu1`'s errors are
    /// mostly the emulator's own gaps (Decode, Unsupported, MissingSlot), which a halt shows
    /// and a surviving core 0 would hide. `--cpu1-survives` in the runners, `fm1_cpu1_survives`
    /// for a page.
    pub cpu1_survives: bool,
    /// core 1 stopped on a fault (`cpu1_survives`): held until a chip reset; the message says
    /// where.
    pub cpu1_fault: Option<String>,
    /// FM1_AUDIO_TRACE: log each audio half-buffer (debugging the DMA's pace).
    audio_trace: bool,
    /// The audio halves the firmware did not refill in time (`fm1_starved`, `fm1-live --bench`).
    pub refill: refill::Refill,
    /// The CRC-16 unit's register (0x13504).
    crc: u16,
    /// The random number generator's state (JL_RAND, 0x13B00: R64L / R64H).
    rand: u64,
    /// The cores' hardware lock (`lockset` / `lockclr`): which core holds it.
    lock_owner: Option<u32>,
    /// core 1 runs beside cpu0 (`machine::run_dual`): a core that finds a lock held then waits
    /// for the other (`waits`), which the runner hands the machine to. Not set by a runner
    /// that steps the cores itself (fm1-emu's), nor while cpu0 runs alone.
    pub cpu1_running: bool,
    /// What each core spins on, with `cpu1_running`: the hardware lock the other core holds
    /// (`lockset` denied) or a byte lock it found taken (`testset`). Set by the instruction,
    /// taken by the runner that acts on it (`machine::run_dual`, `run_cpu1`): the core's next
    /// try sets it again or not.
    pub waits: [Option<Wait>; 2],
    /// FM1_GPIO_TRACE: GPIO register writes by address (debugging port use).
    pub gpio_writes: Option<std::collections::BTreeMap<u32, u64>>,
    /// FM1_BLE_TRACE: log RF/BLE (Region::Rf), BT baseband (Region::Bt)
    /// and interrupt-enable (ICFG) accesses with the emulated time, to
    /// stderr. Bring-up aid for the BLE model (ble.rs); off by default,
    /// capped so a polling firmware cannot flood the log. The default
    /// (any value but "full") skips the three calibration-hot words
    /// (BBP port 0x3101c, RF-die SPI 0x14028/0x1402c: ~390k accesses in
    /// the stock boot's first second); "full" logs those too.
    ble_trace: u8,
    ble_trace_n: u64,
    unknown_log: Vec<UnknownAccess>,
    /// Every unknown access ever logged, including ones the capped
    /// log has since drained: the report's total is this, not the
    /// retained log's length.
    unknown_total: u64,
    /// `--flaky-core1`: core 1's RAM loads misread now and then (flaky.rs); None = a good unit.
    pub flaky_core1: Option<flaky::FlakyCore1>,
    /// The power domain's analog registers.
    pub p33: p33::P33,
    /// The FFT / vector unit (JL_FFT, 0x1EE0400; hwdsp.rs).
    pub hwdsp: hwdsp::HwDsp,
    /// The EQ (JL_EQ, 0x1E000, its RAM at 0x1E800; hweq.rs).
    pub hweq: hweq::HwEq,
    /// The sample-rate converter (JL_SRC, 0x14300; hwsrc.rs).
    pub hwsrc: hwsrc::HwSrc,
    /// USB0 and, with a cable (`usb_plug`), a host on the other end (usb.rs).
    pub usb: usb::Usb,
    /// The BLE / BT baseband engine model (ble.rs).
    pub ble: Ble,
    /// Exact skipping of cpu0's polling loops (`machine::run_blocks`).
    pub loop_skip: machine::LoopSkip,
    /// Chip resets so far (the watchdog's, PR_PWR's: p33.rs), and the cause of one to come
    /// (`RST_SRC`'s bit), which `machine::run_blocks` carries out.
    pub resets: u32,
    reset_req: Option<u8>,
    /// How the loader left the chip, taken as cpu0 starts: what a reset goes back to.
    boot: Option<Box<Boot>>,
}

/// The chip as the loader hands it to the app (`Soc::chip_reset`).
struct Boot {
    cpu: fm1_core::PlainState,
    sfr_lo: Vec<u32>,
    sfr: std::collections::HashMap<u32, u32, std::hash::BuildHasherDefault<AddrHasher>>,
    sfc: (u32, (u32, u32)),
    bt_window: u32,
    /// The SPL's boot parameters (r0 into RAM, `write_boot_info`): where, and the bytes.
    info: Option<(u32, Vec<u8>)>,
}

/// The most `Soc::console` keeps: a mebibyte, of what a firmware writes to DBG_MSG for as long as
/// it runs.
pub const CONSOLE_MAX: usize = 1 << 20;

impl Soc {
    /// After an erase or page program: the XIP window shows the flash chip, also where the
    /// window's contents come from the package (`xip`, the app area as installed). A booted
    /// package's window reaches flash 0x93000, and April OS writes its samples from 0x74000
    /// and reads them back through XIP.
    fn sync_xip(&mut self) {
        let Some((a, b)) = self.flash.changed.take() else { return };
        if !self.xip_flash {
            return;
        }
        if self.sfc_key.is_some() {
            // whole blocks, as the SFC decrypts them
            let mut blk = a.max(XIP_FLASH_OFFSET) & !31;
            while blk < b && blk - XIP_FLASH_OFFSET < self.xip.len() {
                let i = (blk - XIP_FLASH_OFFSET) / 32;
                if self.sfc_from_flash.len() <= i {
                    self.sfc_from_flash.resize(i + 1, false);
                }
                self.sfc_from_flash[i] = true;
                self.xip_block(blk);
                blk += 32;
            }
            return;
        }
        for o in a.max(XIP_FLASH_OFFSET)..b {
            match self.xip.get_mut(o - XIP_FLASH_OFFSET) {
                Some(x) => *x = self.flash.mem[o],
                None => break,
            }
        }
    }

    /// Flash offset `o` is read through the SFC's decryption: CON bit 0, outside the plain
    /// window when bit 1 sets one.
    fn sfc_scrambled(&self, o: usize) -> bool {
        let x = XIP_BASE + (o - XIP_FLASH_OFFSET) as u32;
        self.sfc_con & 1 != 0 && !(self.sfc_con & 2 != 0 && (self.sfc_unenc.0..=self.sfc_unenc.1).contains(&x))
    }

    /// The 32-byte block at flash offset `blk` into the XIP window, decrypted where the SFC
    /// decrypts (as fwsc::unscramble: the key mixed with the block's place in the app area).
    fn xip_block(&mut self, blk: usize) {
        let i = blk - XIP_FLASH_OFFSET;
        let n = 32.min(self.xip.len() - i).min(self.flash.mem.len() - blk);
        let mut b = [0u8; 32];
        b[..n].copy_from_slice(&self.flash.mem[blk..blk + n]);
        if let Some(key) = self.sfc_key.filter(|_| self.sfc_scrambled(blk)) {
            fwsc::unmask(&mut b[..n], key ^ (i >> 2) as u16);
        }
        self.xip[i..i + n].copy_from_slice(&b[..n]);
    }

    /// SFCENC changed: the blocks that show the chip, read through the new setting.
    fn sfc_reread(&mut self) {
        if self.sfc_key.is_none() {
            return;
        }
        for i in 0..self.sfc_from_flash.len() {
            if self.sfc_from_flash[i] {
                self.xip_block(XIP_FLASH_OFFSET + 32 * i);
            }
        }
    }

    /// A package boot: the chip key, and SFCENC as the loader leaves it for the installed
    /// package (decrypted up to flash `app_end`, the protected image's end, and as stored above:
    /// CON 3, UNENC_L there, UNENC_H 0x07FFFFFF). The firmware's own window replaces it
    /// (Felucca's fm1_flash.h: CON &= ~2, UNENC_L / _H, CON |= 2; stock 0x93000, FM1 Open
    /// 0x73000, April OS 0x64000); a `--flash` file restored after this reads the same way.
    pub fn sfc_boot(&mut self, key: u16, app_end: usize) {
        self.sfc_key = Some(key);
        // (an image that ends below the window's start: nothing decrypted, the window from its start)
        self.write32(0x4030c, XIP_BASE.wrapping_add(app_end.saturating_sub(XIP_FLASH_OFFSET) as u32));
        self.write32(0x40308, 0x07ff_ffff);
        self.write32(0x40300, 3);
    }

    /// A saved flash chip in place of the booted one (fm1-live --flash): each 4 KiB sector that
    /// differs goes to the chip and, as the firmware's own erases and programs do, through to
    /// the XIP window (whose installed copy would otherwise still show the package's bytes).
    pub fn restore_flash(&mut self, image: &[u8]) {
        let n = image.len().min(spiflash::FLASH_SIZE);
        for at in (0..n).step_by(4096) {
            let end = (at + 4096).min(n);
            if self.flash.mem[at..end] != image[at..end] {
                self.restore_sector(at, &image[at..end]);
            }
        }
    }

    /// `data` in place of what the chip holds from flash offset `at` (a saved sector: `restore_flash`,
    /// `machine::Machine::restore_sectors`): to the chip and through to the XIP window, all of it, also
    /// where a byte is the one the chip held (the window may still show the installed package's there).
    pub fn restore_sector(&mut self, at: usize, data: &[u8]) {
        self.flash.mem[at..at + data.len()].copy_from_slice(data);
        self.flash.changed = Some((at, at + data.len()));
        self.sync_xip();
        self.flash.revision = self.flash.revision.wrapping_add(1);
    }

    /// `ram_size` in bytes; `xip` = the app binary mapped at XIP_BASE.
    pub fn new(ram_size: usize, xip: Vec<u8>) -> Self {
        let mut soc = Self {
            board: Board::Fm1,
            clock_from_board: true,
            flash_part: spiflash::FlashPart::P25q80,
            bt_window: BT_WINDOW_BASE,
            xip,
            ram: Ram::new(ram_size),
            ovl: Ram::new(512 * 1024),
            sram2: Ram::new(256 * 1024),
            lcd: Lcd::new(),
            flash: SpiFlash::new(),
            console: Vec::new(),
            dbg_cause: 0,
            pc_guard_dirty: false,
            pc_guard_spent: false,
            emu_cause: 0,
            lcd_timed: None,
            strict_align: false,
            xip_cache: None,
            core1_charging: false,
            core1_ticks: 0,
            core1_debt: 0,
            core1_dropped: 0,
            miss_hist: None,
            ticks: 0,
            periph: Periph::default(),
            sfr_lo: vec![0; (SFR_LO_END / 4) as usize],
            sfr: Default::default(),
            paused: [false; 2],
            lock_owner: None,
            cpu1_running: false,
            waits: [None; 2],
            crc: 0,
            rand: 0x9e37_79b9_7f4a_7c15,
            cpu1_release: false,
            cpu1_released_once: false,
            cpu1_idle: false,
            cpu1_survives: false,
            cpu1_fault: None,
            audio_trace: std::env::var_os("FM1_AUDIO_TRACE").is_some(),
            refill: refill::Refill::default(),
            xip_flash: true,
            sfc_key: None,
            sfc_con: 0,
            sfc_unenc: (0, 0),
            sfc_from_flash: Vec::new(),
            gpio_writes: std::env::var("FM1_GPIO_TRACE").ok().map(|_| Default::default()),
            ble_trace: match std::env::var("FM1_BLE_TRACE").ok().as_deref() {
                None => 0,
                Some("full") => 2,
                Some(_) => 1,
            },
            ble_trace_n: 0,
            unknown_log: Vec::new(),
            unknown_total: 0,
            flaky_core1: None,
            p33: Default::default(),
            hwdsp: Default::default(),
            hweq: hweq::HwEq::new(),
            hwsrc: Default::default(),
            usb: Default::default(),
            ble: Ble::default(),
            // (FM1_TRACE: a trace shows every instruction as it runs, not a probe's)
            loop_skip: machine::LoopSkip::new(std::env::var_os("FM1_NO_LOOPSKIP").is_none() && std::env::var_os("FM1_TRACE").is_none()),
            resets: 0,
            reset_req: None,
            boot: None,
        };
        // PLL0 as the bootloader leaves it, M-VAVE's and m-bootloader's alike (read off FM-1s:
        // felucca-bsp chip/fm1_clock.h). The BSP's audio driver (AMB-1 1.3.2, CTL-1 1.0.3,
        // CHOPPAH 0.99, Polly 0.6.2) checks these before it starts ALNK0 and leaves the audio
        // off under any other clock. `take_boot` keeps them for a reset.
        soc.sfr_set(PLL0_CON0, PLL0_BOOT.0);
        soc.sfr_set(PLL0_CON1, PLL0_BOOT.1);
        // Both PC limit windows as an FM-1 starts them, 0..0x07FFFFFF (pi32v2-isa
        // hw/fm1-2026-11-15-excprobe, group 6, read from a RAM app the ROM started)
        // Core 1 as either loader hands it over, M-VAVE's and m-bootloader's alike: held in reset,
        // C1_CON (0x1EEE004) bit 1 set and bit 3 (run) clear. A firmware that checks the core is
        // held before it touches its stack (JamesOS 1.0: `(C1_CON & 0xA) == 2`, else it stops)
        // read 0 here and never started. `take_boot` keeps it for a reset.
        soc.sfr_set(0x1eee004, 2);
        soc.sfr_set(0x1eee380, 0x07ff_ffff);
        soc.sfr_set(0x1eee388, 0x07ff_ffff);
        soc
    }

    /// cpu0 starts (the runners call this before its first instruction): the chip as it is now
    /// is what a reset goes back to. A cpu0 that has already run is not at its start: nothing is
    /// taken, and a reset is then not carried out (`chip_reset`).
    pub fn take_boot(&mut self, cpu: &fm1_core::Cpu) {
        if self.boot.is_some() || cpu.insn_count != 0 {
            return;
        }
        // (a cpu that has not run has nothing in flight)
        let Some(state) = cpu.plain_state() else { return };
        const INFO: u32 = 24 + 32; // (write_boot_info's block)
        let r0 = cpu.regs[0];
        let info = r0.checked_sub(RAM_BASE).filter(|&o| (o + INFO) as usize <= self.ram.len()).map(|_| {
            (r0, (0..INFO).map(|i| self.ram.read8(r0 - RAM_BASE + i)).collect())
        });
        self.boot = Some(Box::new(Boot { cpu: state, sfr_lo: self.sfr_lo.clone(), sfr: self.sfr.clone(), sfc: (self.sfc_con, self.sfc_unenc), bt_window: self.bt_window, info }));
    }

    /// Is a chip reset due (the watchdog ran out, or the firmware asked through PR_PWR)?
    #[inline]
    pub fn reset_due(&self) -> bool {
        self.reset_req.is_some()
    }

    /// The reset that is due: cpu0 back where the loader started it, the chip's registers as
    /// the loader left them, core 1 held (the runner drops it: `resets` counts up), the boot
    /// parameters written again, the cause in P33's `RST_SRC`, the HW DSP, EQ and SRC units'
    /// registers as at power-on. What is not the chip's stays:
    /// RAM (a word a firmware leaves itself there, Felucca's "usb_update_mode" mailbox; the EQ's
    /// own RAM too), the flash, the screen, and what `Periph::chip_reset` keeps.
    pub fn chip_reset(&mut self, cpu: &mut fm1_core::Cpu) {
        let Some(cause) = self.reset_req.take() else { return };
        let Some(boot) = self.boot.take() else {
            // (half a reset, the peripherals' without cpu0's, would be worse than none)
            eprintln!("chip reset not carried out: the emulator did not see cpu0 start");
            return;
        };
        if std::env::var_os("FM1_DUAL_TRACE").is_some() || std::env::var_os("FM1_RESET_TRACE").is_some() {
            eprintln!("chip reset at {} ms ({})", self.periph.ms(), if cause == p33::P33::RST_WDT { "watchdog" } else { "PR_PWR" });
        }
        self.resets += 1;
        self.periph.chip_reset();
        self.p33.chip_reset(cause);
        let mut old = std::mem::take(&mut self.usb);
        if old.cable {
            self.usb.plug(self.periph.hz);
        }
        self.usb.keep_recording(&mut old); // (a computer's recording goes on across the reset)
        (self.paused, self.lock_owner, self.cpu1_release, self.cpu1_released_once, self.crc) = ([false; 2], None, false, false, 0);
        (self.cpu1_idle, self.cpu1_fault) = (false, None);
        (self.cpu1_running, self.waits) = (false, [None; 2]);
        self.flash.chip_reset();
        self.refill.chip_reset();
        // (the FFT / vector unit, the EQ and the sample-rate converter: their registers, a job done)
        self.hwdsp.chip_reset();
        self.hweq.chip_reset();
        self.hwsrc.chip_reset();
        self.ble.chip_reset();
        cpu.set_plain_state(&boot.cpu);
        // the guards as at power-on: no causes, the PC limits as `new` sets them (the restored
        // SFRs; the runner gives the core `pc_windows` again before its next block)
        (self.dbg_cause, self.emu_cause, self.pc_guard_spent) = (0, 0, false);
        (cpu.pc_win, cpu.pc_trip) = (None, false);
        self.pc_guard_dirty = true;
        // (core 1 is dropped: nothing it owes or stalled on carries over)
        (self.core1_charging, self.core1_ticks, self.core1_debt) = (false, 0, 0);
        self.sfr_lo.clone_from(&boot.sfr_lo);
        self.sfr = boot.sfr.clone();
        (self.sfc_con, self.sfc_unenc, self.bt_window) = (boot.sfc.0, boot.sfc.1, boot.bt_window);
        if let Some((at, bytes)) = boot.info.clone() {
            for (i, b) in bytes.into_iter().enumerate() {
                self.write8(at + i as u32, b);
            }
        }
        self.sfc_reread();
        self.loop_skip.next_try = 0;
        self.loop_skip.passed = None;
        self.boot = Some(boot);
    }

    /// A P33 access done: what it asks of the chip (p33.rs). The watchdog starts its count
    /// when it is switched on or fed, and stops when it is switched off.
    fn p33_event(&mut self) {
        match self.p33.take_event() {
            Some(p33::Event::Wdt { fed }) => {
                let con = self.p33.reg(p33::P33::WDT_CON, false);
                let pd = &mut self.periph;
                let before = pd.wdt_at;
                if con & 0x10 == 0 {
                    pd.wdt_at = u64::MAX;
                } else if fed || pd.wdt_at == u64::MAX {
                    pd.wdt_at = pd.cycles + pd.cycle_of_ms(p33::P33::wdt_ms(con)).max(1);
                }
                if pd.wdt_at < before {
                    // sooner than anything the run loop planned for (switched on, or a shorter
                    // period fed): compiled code leaves at this write, the loop looks again
                    pd.next_due = 0;
                } else {
                    // (a feed moves the deadline later: nothing comes due sooner, and a polling
                    // loop that feeds it each round can still be skipped)
                    pd.next_due = pd.next_due.min(pd.wdt_at);
                }
            }
            Some(p33::Event::Reset) => {
                self.reset_req.get_or_insert(p33::P33::RST_SOFT);
                self.periph.next_due = 0;
            }
            None => {}
        }
    }

    /// Does a 32-bit load from `addr` only look (no side effect, nothing that depends on the
    /// clock)? `read32_slow` region by region; byte and halfword loads outside RAM read the
    /// aligned word. What a polling loop may read and still go round unchanged.
    pub(crate) fn pure_read(&self, addr: u32) -> bool {
        let fm1 = self.board == Board::Fm1;
        match self.region(addr) {
            Region::Xip | Region::XipFlash | Region::Ram | Region::Ovl | Region::Sram2 => true,
            Region::Usb => self.usb.pure(addr),
            Region::Irqc | Region::Iomap | Region::Clk | Region::Ana | Region::Dbg | Region::Guard => true,
            // BLE pending/status words change when an advertising event
            // lands: a loop polling them must not be skipped past it
            Region::Bt => !matches!(addr, ble::BLE_IPND | ble::BLE_STAT | ble::BLE_G2PND | ble::BLE_COLRES),
            Region::Spi2 => addr != 0x11e00, // CON's done bit follows the clock
            Region::Crc | Region::P33 | Region::Alnk | Region::Uart1 | Region::Sfcenc | Region::Sfc | Region::Rf | Region::Stored => true,
            // the tick counter's word counts the clock
            Region::Irqc2 => addr != 0x1eef0f0,
            // the charging bit follows the cable, not the clock
            Region::Pmu => addr != 0x16a10,
            // the timers' control and period words; the counters count the clock, and other
            // words tick `Soc::ticks`
            Region::Timer => matches!(addr, 0x10800 | 0x10900 | 0x10908) || matches!(addr & !0x300, 0x10400 | 0x10408),
            // the SMK-37's matrix rows and SPI1 busy follow the clock; its ADC is left alone too (SPI1
            // busy on the FM-1 too with `lcd_timed`)
            Region::Gpio | Region::Adc => fm1,
            Region::Spi1 => fm1 && !self.lcd_timed_now(),
            // (the FFT / vector unit's done bit comes with the clock)
            Region::Spi0 | Region::Rand | Region::HwDsp | Region::HwEq | Region::HwSrc | Region::Unknown => false,
        }
    }

    /// May a polling loop's round store to `addr` (a 32-bit store; byte and halfword stores
    /// outside RAM write the aligned word)? Only where the round's effect is compared after it:
    /// the P33 port, and the FM-1's SARADC (its conversions are instant).
    pub(crate) fn loop_write_ok(&self, addr: u32) -> bool {
        match self.region(addr) {
            Region::P33 => true,
            Region::Adc => self.board == Board::Fm1 && matches!(addr, 0x13100 | 0x13104),
            _ => false,
        }
    }

    /// A load by core 1: what `read32` returns, unless a flaky core 1 misreads it (RAM only).
    /// Its TIMER4 polls skip no time (`Periph::core1_load`).
    pub fn core1_read32(&mut self, addr: u32) -> u32 {
        self.periph.core1_load = true;
        let v = self.read32(addr);
        self.periph.core1_load = false;
        self.core1_misread(addr, 4, v)
    }

    pub fn core1_read16(&mut self, addr: u32) -> u16 {
        self.periph.core1_load = true;
        let v = self.read16(addr);
        self.periph.core1_load = false;
        self.core1_misread(addr, 2, v as u32) as u16
    }

    pub fn core1_read8(&mut self, addr: u32) -> u8 {
        self.periph.core1_load = true;
        let v = self.read8(addr);
        self.periph.core1_load = false;
        self.core1_misread(addr, 1, v as u32) as u8
    }

    #[inline]
    fn core1_misread(&mut self, addr: u32, size: u32, v: u32) -> u32 {
        match self.flaky_core1.as_mut() {
            Some(f) if (addr.wrapping_sub(RAM_BASE) as usize) < self.ram.len() => f.load(addr, size, v),
            _ => v,
        }
    }

    /// Wire the chip into `board`'s panel (and its flash chip's id: the SMK-37 Pro's own part,
    /// the FM-1's `flash_part`).
    pub fn set_board(&mut self, board: Board) {
        self.board = board;
        self.periph.board = board;
        if self.clock_from_board {
            // the board's stock clock (360 MHz on the Pocket AMP): every
            // timed peripheral derives real time from `hz`, so a virtual
            // millisecond stays a real one at either clock
            self.periph.hz = board.cpu_mhz() * 1_000_000 * self.periph.cycle_ticks.max(1);
        }
        if board == Board::PocketAmp && self.periph.cycles == 0 {
            // the bootloader's 360 MHz clock setup, as it hands the app over
            // (before the run only: never over a firmware's own writes)
            for (addr, v) in CLK_BOOT {
                self.sfr_set(addr, v);
            }
        }
        if board == Board::PocketAmp {
            // volume pot ch2 mid, battery ch9 near full (Onyx reads
            // 00% / BATTERY CRITICAL at the generic 512 default)
            self.periph.adc_value[2] = 512;
            self.periph.adc_value[9] = 900;
        }
        self.flash.jedec = if board == Board::Smk37 { [0xeb, 0x60, 0x14] } else { self.flash_part.jedec() };
    }

    /// Do SPI1/LCD transfers take their time on the wire? The front
    /// end's word (`lcd_timed`) when it gave one; else the board's
    /// default: timed on the Pocket AMP and SMK-37 (their firmware's
    /// redraw rate is DMA-bound on hardware -- instant transfers let
    /// FLIPSIDE redraw ~13x too often), instant on the FM-1 (the
    /// upstream catalog's recorded timing).
    pub fn lcd_timed_now(&self) -> bool {
        self.lcd_timed.unwrap_or(matches!(self.board, Board::PocketAmp | Board::Smk37))
    }

    /// Which part the FM-1's flash is (the SMK-37 Pro keeps its own): before or after the boot.
    pub fn set_flash_part(&mut self, part: spiflash::FlashPart) {
        self.flash_part = part;
        self.set_board(self.board);
    }

    /// Advance the peripheral clock by `n` CPU cycles, moving any finished
    /// audio half out of RAM (int32 L/R holding a 24-bit sample in the low
    /// bits — Felucca writes Q15 << 7, audio.c OUT_SHIFT — decoded by
    /// `alnk_tx_i16`).
    pub fn advance(&mut self, n: u64) {
        let due = self.periph.advance(n);
        if due.wdt {
            self.reset_req.get_or_insert(p33::P33::RST_WDT);
        }
        if let Some((at, b)) = due.uart_rx {
            self.write8(at, b);
        }
        if due.ble_event {
            self.ble.on_event();
            self.periph.set_ble_irqs(self.ble.irq_lines());
        }
        for msg in due.usb_midi {
            self.usb.midi_send(&msg);
        }
        for a in due.usb_bus {
            self.usb.bus_action(a);
        }
        if !due.ble_peer.is_empty() {
            for a in due.ble_peer {
                self.ble.peer_action(a);
            }
            self.ble_sync();
        }
        if due.usb_frame {
            let pullup = self.sfr_get(usb::USB_IO_CON0) & 0x40 != 0;
            let mut u = std::mem::take(&mut self.usb);
            u.frame(self, pullup);
            self.periph.set_usb_irqs(u.irq_lines());
            self.usb = u;
        }
        if let Some((adr, words)) = due.audio_half {
            if self.audio_trace {
                eprintln!("half {} ms {}", self.periph.ms(), self.periph.cycles);
            }
            let mut half = std::mem::take(&mut self.refill.buf);
            half.clear();
            // the half lies in plain memory (the audio buffer in RAM): take its words
            // from the slice, not a bus read each; anything else reads as before
            match plain_bytes(&self.ram, &self.ovl, &self.sram2, &self.xip, adr, words.saturating_mul(4)) {
                Some(bytes) => half.extend(bytes.chunks_exact(4).map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))),
                None => half.extend((0..words).map(|i| self.read32(adr.wrapping_add(i * 4)))),
            }
            for &w in &half {
                self.periph.audio.push(alnk_tx_i16(w));
            }
            self.refill.half(adr, &half);
            self.refill.buf = half;
        }
        if let Some((adr, words)) = due.audio_rx_half {
            // Pocket AMP input half: the DI source (silence by default)
            for i in 0..words {
                let w = self.periph.di_word(i % 2 == 1);
                self.write32(adr.wrapping_add(i * 4), w);
            }
        }
    }

    /// A USB cable to a host (usb.rs): the SIE answers, and a frame every millisecond.
    pub fn usb_plug(&mut self) {
        self.usb.plug(self.periph.hz);
        self.periph.usb_period = (self.periph.hz / 1000).max(1);
        self.periph.usb_next = self.periph.cycles + self.periph.usb_period;
        self.periph.next_due = 0;
    }

    /// The highest-priority enabled pending interrupt: (irq, prio).
    #[inline]
    pub fn pending_irq(&self) -> Option<(u8, u8)> {
        self.periph.pending_irq()
    }

    /// Core `core` (0, 1) is paused by the other through its CON register's bit 2
    /// (0x1EEE000 / 0x1EEE004): the stock firmware stops core 1 around flash work.
    pub fn core_paused(&self, core: u32) -> bool {
        core < 2 && self.paused[core as usize]
    }

    /// The highest-priority interrupt pending for core `core` (its own enable bank).
    pub fn pending_irq_for(&self, core: u32) -> Option<(u8, u8)> {
        self.periph.pending_irq_for(core)
    }

    /// Would `core` still spin on `w` (`waits`): the hardware lock held by the other core, the
    /// byte lock not yet cleared (one outside the RAMs, which no `testset` should see: never
    /// cleared, so the core waits the slice out rather than retrying it a round at a time)?
    pub fn still_waits(&self, core: u32, w: Wait) -> bool {
        match w {
            Wait::Lock => self.lock_owner.is_some_and(|c| c != core),
            Wait::Byte(a) => !matches!(self.ram_byte(a), Some(0)),
        }
    }

    /// The byte at `a` in one of the RAMs (None: not in one).
    fn ram_byte(&self, a: u32) -> Option<u8> {
        [(&self.ram, RAM_BASE), (&self.ovl, OVL_BASE), (&self.sram2, SRAM2_BASE)]
            .into_iter()
            .find_map(|(r, base)| a.checked_sub(base).filter(|&o| (o as usize) < r.len()).map(|o| r.read8(o)))
    }

    /// The retained unknown accesses (the log keeps the last
    /// 8192..16384) — the peripheral bring-up TODO list.
    pub fn unknown_accesses(&self) -> &[UnknownAccess] {
        &self.unknown_log
    }

    /// Unknown accesses in total, drained ones included.
    pub fn unknown_total(&self) -> u64 {
        self.unknown_total
    }

    /// The debug console contents (DBG_MSG box writes).
    pub fn console_string(&self) -> String {
        String::from_utf8_lossy(&self.console).into_owned()
    }

    /// One FM1_BLE_TRACE line: emulated ms, R/W, address, value.
    fn ble_log(&mut self, is_write: bool, addr: u32, value: u32) {
        if self.ble_trace == 0 || self.ble_trace_n >= 400_000 {
            return;
        }
        if self.ble_trace == 1 && matches!(addr, 0x3101c | 0x14028 | 0x1402c) {
            return;
        }
        self.ble_trace_n += 1;
        let ms = self.periph.ms();
        eprintln!("BLE {ms} {} {addr:#x} {value:#010x}", if is_write { "W" } else { "R" });
    }

    /// Keep the peripheral clock and interrupt lines in step with the
    /// BLE model after a register write: arm the periodic advertising
    /// event on reaching advertising-ready, disarm it on power-down,
    /// and publish the pending/enabled IRQ lines.
    fn ble_sync(&mut self) {
        if matches!(self.ble.state(), BleState::AdvertisingReady | BleState::Connected) {
            if self.ble.advertising_since_ms.is_none() {
                self.ble.advertising_since_ms = Some(self.periph.ms());
            }
            if self.periph.ble_next == u64::MAX {
                self.periph.ble_period = (self.periph.hz / 1000 * ble::ADV_EVENT_MS).max(1);
                self.periph.ble_next = self.periph.cycles + self.periph.ble_period;
                self.periph.next_due = self.periph.next_due.min(self.periph.ble_next);
            }
        } else if self.periph.ble_next != u64::MAX {
            self.periph.ble_next = u64::MAX;
        }
        self.periph.set_ble_irqs(self.ble.irq_lines());
    }

    fn log_unknown(&mut self, addr: u32, width: u8, is_write: bool, value: u32) {
        self.unknown_total += 1;
        self.unknown_log.push(UnknownAccess {
            addr,
            width,
            is_write,
            value,
        });
        // keep the last 8192..16384 (dropping one at a time shifted the whole log per access)
        if self.unknown_log.len() >= 16384 {
            self.unknown_log.drain(..8192);
        }
    }

    #[inline(always)]
    fn region(&self, addr: u32) -> Region {
        let o = addr.wrapping_sub(SFR_LO);
        if o < SFR_HI - SFR_LO {
            return SFR_MAP[(o >> 3) as usize];
        }
        // the rest below 0x0100_0000: no memory region starts there (RAM, SRAM2, XIP, the overlay
        // and the interrupt controllers all lie above), so the order below is unchanged for them
        if addr < 0x0100_0000 {
            return match addr {
                0x50000..=0x501ff => Region::Gpio,
                0x51000..=0x5103f => Region::Iomap,
                0x14000..=0x140ff | 0x30000..=0x31fff => Region::Rf,
                0x40200..=0x4020f => Region::Sfc,
                0x40300..=0x4030f => Region::Sfcenc,
                0x40000..=0x41fff => Region::Stored,
                // the second USB PHY (the SMK-37's LED commons at 0x16A0C, its pads used as GPIO;
                // its stock firmware powers the PHY up at boot and waits for 0x16800 bit 4). The
                // Pocket AMP is the same chip and its PMU block is this range's tail, so the PHY
                // part maps the same way there (stored, 0x16800 bit 4 ready); no Pocket AMP
                // firmware traced so far touches it, but a PHY power-up poll must not read
                // unknown/never-ready. The FM-1's stock firmware touches the block too, as
                // before: unknown.
                0x16800..=0x16a1f if self.board == Board::Smk37 => Region::Usb,
                0x16800..=0x169ff if self.board == Board::PocketAmp => Region::Usb,
                0x16a00..=0x16a1f if self.board == Board::PocketAmp => Region::Pmu,
                0x20000..=0x2ffff => Region::Bt,
                hweq::BASE..=hweq::END | hweq::RAM..=hweq::RAM_END => Region::HwEq,
                hwsrc::BASE..=hwsrc::END => Region::HwSrc,
                _ => Region::Unknown,
            };
        }
        match addr {
            a if a >= XIP_BASE && (a - XIP_BASE) < self.xip.len() as u32 => Region::Xip,
            // past the loaded image the XIP window still shows the flash chip (the stock
            // firmware reads its USR preset area, which it writes over SPI, through XIP)
            a if self.xip_flash && a >= XIP_BASE && (a - XIP_BASE) as usize + XIP_FLASH_OFFSET < spiflash::FLASH_SIZE => Region::XipFlash,
            a if a >= RAM_BASE && (a - RAM_BASE) < self.ram.len() as u32 => Region::Ram,
            a if a >= OVL_BASE && (a - OVL_BASE) < self.ovl.len() as u32 => Region::Ovl,
            a if a >= SRAM2_BASE && (a - SRAM2_BASE) < self.sram2.len() as u32 => Region::Sram2,
            0x1eee000..=0x1eee0ff => Region::Irqc,
            0x1eef000..=0x1eef3ff => Region::Irqc2,
            0x1eee240..=0x1eee24f => Region::Dbg,
            hwdsp::BASE..=hwdsp::END => Region::HwDsp,
            0x1eee250..=0x1eee3ff => Region::Guard,
            _ => Region::Unknown,
        }
    }

    /// FM1_TPROF: a flash cache miss counted by core and line
    #[cold]
    fn miss_note(&mut self, addr: u32) {
        let core = self.core1_charging as u64;
        if let Some(h) = self.miss_hist.as_mut() {
            *h.entry(core << 32 | (addr & !63) as u64).or_insert(0) += 1;
        }
    }

    /// A flash cache miss's ticks: core 1's own time while it runs, else the clock's
    #[inline(always)]
    fn xip_charge(&mut self, t: u64) {
        if self.core1_charging {
            self.core1_ticks += t;
        } else {
            self.periph.cycles += t;
        }
    }

    /// The CPU's guards (as Felucca's and Dinghy's hal/fm1_guard.h arm them). A guard that trips
    /// sets its cause in DBG_MSG and raises the CPU exception, interrupt 1 (fm1_irq.h's fault
    /// report reads both); fm1-emu did not have them, so code that trips one on an FM-1 (a probe
    /// run from RAM outside the PC limits, 2026-10-24) ran on here.
    pub fn guard_trip(&mut self, bit: u32) {
        self.dbg_cause |= 1 << bit;
        if bit == 12 {
            // once per acknowledgement (`pc_guard_spent`)
            if self.pc_guard_spent {
                return;
            }
            self.pc_guard_spent = true;
        }
        self.raise_exception();
    }

    /// The CPU exception (interrupt 1) is raised: pending until cpu0 takes it, when the firmware
    /// has it enabled (as Felucca's, Dinghy's and fm1-dock's fm1_irq.h do). Not enabled, it is
    /// dropped (the cause stays in DBG_MSG / EMU_MSG): pending for good, it would keep the run
    /// from skipping a loop or an idle stretch ever again.
    fn raise_exception(&mut self) {
        if self.periph.irq_enabled(0, 1) {
            self.periph.exc_pending = true;
            self.periph.next_due = 0;
        }
    }

    /// The HW DSP / EQ / SRC units' clock: CPU cycles (their jobs' costs are), the clock's ticks
    /// over `Periph::cycle_ticks`
    #[inline]
    fn unit_clock(&self) -> u64 {
        self.periph.cycles / self.periph.cycle_ticks.max(1)
    }

    /// A misaligned 16- / 32-bit RAM access (`strict_align`): EMU_MSG bit 0 and the exception
    #[cold]
    fn misaligned(&mut self, addr: u32, size: u32) {
        if std::env::var_os("FM1_STRICT_LOG").is_some() {
            eprintln!("misaligned {size}-byte access at {addr:#010x}");
        }
        self.emu_cause |= 1;
        self.raise_exception();
    }

    /// A bus-invalid access (DBG_EN's bits 4 / 5: AXI read / write): a guard trip once armed
    fn bus_invalid(&mut self, bit: u32) {
        if self.sfr_get(0x1eee340) & (1 << bit) != 0 {
            self.guard_trip(bit);
        }
    }

    /// The PC limits (0x1EEE380 / 84: window 0 high / low, 88 / 8C: window 1): code may run inside
    /// either window and an instruction fetched outside both raises the exception (DBG_MSG bit
    /// 12).
    pub fn pc_windows(&mut self) -> Option<[(u32, u32); 2]> {
        let w = [(self.sfr_get(0x1eee384), self.sfr_get(0x1eee380)), (self.sfr_get(0x1eee38c), self.sfr_get(0x1eee388))];
        (w[0].1 != 0 || w[1].1 != 0).then_some(w)
    }

    fn sfr_get(&self, addr: u32) -> u32 {
        if addr < SFR_LO_END && addr & 3 == 0 {
            return self.sfr_lo[(addr >> 2) as usize];
        }
        *self.sfr.get(&addr).unwrap_or(&0)
    }

    fn sfr_set(&mut self, addr: u32, v: u32) {
        if addr < SFR_LO_END && addr & 3 == 0 {
            self.sfr_lo[(addr >> 2) as usize] = v;
            return;
        }
        self.sfr.insert(addr, v);
    }

    /// SPI1/MMIO side effects on 32-bit writes.
    fn spi1_write(&mut self, addr: u32, value: u32) {
        match addr {
            0x11d00 => {
                // CON: bit14 clears the pending transfer-done (and its IRQ 16), bit13 enables
                // the IRQ. The FM-1's stock LCD driver disables it before a transfer's interrupt
                // is due; taken anyway, the interrupt finds its handler idle, which returns
                // without clearing it, again and again.
                if value & 0x4000 != 0 {
                    self.periph.spi1_pending = false;
                }
                if value & 0x2000 == 0 {
                    self.periph.spi1_irq_off();
                }
                // (bit 15, done, is the read's; bit 14 only acts)
                self.sfr_set(addr, value & !0xc000);
            }
            0x11d04 => self.sfr_set(addr, value), // BAUD
            0x11d08 => {
                // BUF: single byte, D/C = PC8 state (SMK-37: PB5; its group B is the pad LEDs)
                if let Some(dc) = self.lcd_dc() {
                    self.lcd.feed(value as u8, dc);
                }
                self.sfr_set(addr, value);
                self.spi1_done(1);
            }
            0x11d0c => self.sfr_set(addr, value), // ADR
            0x11d10 => {
                // CNT: DMA `value` bytes from RAM[ADR] through the panel
                let adr = self.sfr_get(0x11d0c);
                let n = value.min(0x40000);
                // the DMA source is a bus address (RAM, SRAM or XIP): plain memory is
                // fed as a slice (a frame is 115200 bytes; a Vec and a bus read per
                // byte cost more than the panel model), anything else is read as before
                match plain_bytes(&self.ram, &self.ovl, &self.sram2, &self.xip, adr, n) {
                    Some(bytes) => match self.lcd_dc() {
                        Some(dc) => self.lcd.feed_dma(bytes, dc),
                        None => self.periph.smk.pad_frame(bytes),
                    },
                    None => {
                        let bytes: Vec<u8> = (0..n).map(|i| self.read8(adr.wrapping_add(i))).collect();
                        match self.lcd_dc() {
                            Some(dc) => self.lcd.feed_dma(&bytes, dc),
                            None => self.periph.smk.pad_frame(&bytes),
                        }
                    }
                }
                self.sfr_set(addr, 0);
                self.spi1_done(n);
            }
            _ => self.sfr_set(addr, value),
        }
    }

    /// Where SPI1's bytes go: the LCD with its D/C pin's state (FM-1: PC8; SMK-37: PB5, while
    /// IOMAP_CON1 bit 4 picks pin group A), or None: the SMK-37's pad LEDs (group B).
    fn lcd_dc(&self) -> Option<bool> {
        match self.board {
            Board::Fm1 => Some(self.sfr_get(0x50080) & 0x100 != 0),
            // Pocket AMP LCD D/C is PB5 (CS PB1), as on the SMK-37
            Board::PocketAmp => Some(self.sfr_get(0x50040) & 0x20 != 0),
            Board::Smk37 => (self.sfr_get(0x51020) & 0x10 == 0).then(|| self.sfr_get(0x50040) & 0x20 != 0),
        }
    }

    /// SPI2 (0x11E00, CON/BAUD/BUF/ADR/CNT like SPI1): the stock firmware shifts the key
    /// matrix's column pattern into the two 74HC595s with it, one 2-byte DMA per column,
    /// driven by its IRQ 37 handler (which also reads the rows and pulses RCLK on PA1).
    fn spi2_write(&mut self, addr: u32, value: u32) {
        match addr {
            0x11e00 => {
                if value & 0x4000 != 0 {
                    self.periph.spi2_pending = false;
                }
                self.sfr_set(addr, value & !0xc000);
            }
            0x11e08 => {
                self.periph.sr_shift_byte(value as u8);
                self.sfr_set(addr, value);
                self.spi2_started(1);
            }
            0x11e10 => {
                let adr = self.sfr_get(0x11e0c);
                for i in 0..value.min(64) {
                    let b = self.read8(adr.wrapping_add(i));
                    self.periph.sr_shift_byte(b);
                }
                self.sfr_set(addr, 0);
                self.spi2_started(value);
            }
            _ => self.sfr_set(addr, value),
        }
    }

    fn spi2_started(&mut self, bytes: u32) {
        let con = self.sfr_get(0x11e00);
        let baud = self.sfr_get(0x11e04);
        self.periph.spi2_start(bytes, baud, con & 0x2000 != 0);
    }

    /// A SPI1 transfer started: it takes the bytes' time on the wire (`Periph::spi1_start`): on the
    /// SMK-37 and Pocket AMP by default, on the FM-1 with `lcd_timed` (else done at once there),
    /// and whenever CON bit 13
    /// (interrupt enable) is set, since its end is IRQ 16, the stock LCD driver's DMA-done (its
    /// layer flush waits for the handler). FM-1 V16's driver enables it, starts the DMA and only
    /// then marks the DMA as running, so an interrupt at the start found its handler idle, which
    /// returned without clearing it, again and again.
    fn spi1_done(&mut self, bytes: u32) {
        let irq = self.sfr_get(0x11d00) & 0x2000 != 0;
        if irq || self.lcd_timed_now() {
            let baud = self.sfr_get(0x11d04);
            self.periph.spi1_start(bytes, baud, irq);
        }
    }

    /// A timer word `Periph::read` does not answer: its stored bits, and the read counted
    /// (`ticks`). The timers' counts are all answered there, from the cycle clock.
    fn timer_read(&mut self, addr: u32) -> u32 {
        self.ticks = self.ticks.wrapping_add(1);
        self.sfr_get(addr)
    }
}

/// The `n` bytes at bus address `adr` as a slice, when they lie wholly in one plain
/// memory (RAM, the overlay, SRAM2, the XIP image): what a DMA engine reads without
/// side effects, so a transfer can take the slice instead of a bus read per byte.
/// None: the caller reads through the bus as before (MMIO, a span crossing a region
/// end, the flash past the loaded image).
/// One ALNK TX word to an i16 sample. The sample is 24-bit in the low
/// bits of the word (periph.rs; the DI RX source writes the same
/// format), and bit 23 is its sign: writers are not required to
/// sign-extend into bits 31..24, and Onyx does not (observed
/// 2026-12-23: TX words like 0x00fffef3, -269 as 24-bit, with ALNK
/// CON0/CON1/CON3/LEN identical to stock/Pendel/FLIPSIDE). Decoding
/// the word as a plain i32 turned every negative Onyx sample into a
/// clamped +32767 — the "offset-binary, DC ~+16384" artifact. So
/// sign-extend from bit 23 first, then drop the low byte, exactly as
/// the USB 24-bit PCM decode does. For writers that do sign-extend
/// (stock, Pendel, FLIPSIDE, Felucca's Q15 << 7) this is identical to
/// the old `(w as i32) >> 8` clamped; a test pins that equivalence.
fn alnk_tx_i16(w: u32) -> i16 {
    (((w << 8) as i32) >> 16) as i16
}

fn plain_bytes<'a>(ram: &'a Ram, ovl: &'a Ram, sram2: &'a Ram, xip: &'a [u8], adr: u32, n: u32) -> Option<&'a [u8]> {
    for (base, mem) in [(RAM_BASE, ram.bytes()), (OVL_BASE, ovl.bytes()), (SRAM2_BASE, sram2.bytes()), (XIP_BASE, xip)] {
        let o = adr.wrapping_sub(base) as usize;
        if o as u64 + n as u64 <= mem.len() as u64 {
            return Some(&mem[o..o + n as usize]);
        }
    }
    None
}

/// `Soc::lcd_timed` as the native front ends (fm1-live, fm1-emu) take it from the environment:
/// FM1_LCD_INSTANT forces the instant LCD, FM1_STRICT / FM1_LCD_TIMED force the timed one, and
/// neither leaves the board's default (`Soc::lcd_timed_now`).
pub fn lcd_timed_from_env() -> Option<bool> {
    // (set at all is on, as the emulator's other switches)
    let on = |k: &str| std::env::var_os(k).is_some();
    if on("FM1_LCD_INSTANT") {
        Some(false)
    } else if on("FM1_STRICT") || on("FM1_LCD_TIMED") {
        Some(true)
    } else {
        None
    }
}

impl Bus for Soc {
    fn irq_window(&mut self) {
        if self.periph.any_pending() {
            self.periph.next_due = 0;
        }
    }
    fn service(&mut self) {
        self.periph.next_due = 0;
    }

    /// A word an FM-1 raises the illegal-instruction exception on (fm1-isa's `illegal` classes:
    /// pi32v2-isa hw/fm1-2026-11-15-excprobe, group 14): EMU_MSG bit 1 and the CPU exception, as
    /// for a misaligned access (`misaligned`). Not modelled: how late the chip takes it (a
    /// misaligned access's comes some 7 instructions on), and what a firmware that has not
    /// enabled the exception sees (here the cause is set and the run goes on).
    fn illegal(&mut self, _core: u32) -> bool {
        if std::env::var_os("FM1_STRICT_LOG").is_some() {
            eprintln!("illegal instruction");
        }
        self.emu_cause |= 2;
        self.raise_exception();
        true
    }

    fn idle(&mut self, core: u32) {
        if core == 0 {
            self.periph.idle();
        } else {
            self.cpu1_idle = true; // (a runner stepping core 1 against the SoC: fm1-emu's)
        }
    }

    fn spin(&mut self, core: u32, addr: u32) {
        if self.cpu1_running {
            self.waits[core as usize & 1] = Some(Wait::Byte(addr));
        }
    }

    fn hw_lock(&mut self, core: u32, set: bool) -> bool {
        match (set, self.lock_owner) {
            (true, Some(c)) if c != core => {
                if self.cpu1_running {
                    self.waits[core as usize & 1] = Some(Wait::Lock);
                }
                false
            }
            (true, _) => {
                self.lock_owner = Some(core);
                true
            }
            (false, Some(c)) if c == core => {
                self.lock_owner = None;
                true
            }
            (false, _) => true,
        }
    }

    #[inline(always)]
    fn tick(&mut self) -> bool {
        self.periph.tick()
    }
    #[inline(always)]
    fn irq_pending(&self) -> bool {
        self.periph.any_pending()
    }
    fn jit_mem(&mut self) -> Option<fm1_core::JitMem> {
        Some(fm1_core::JitMem {
            ram: self.ram.as_mut_ptr(),
            ram_base: RAM_BASE,
            ram_len: self.ram.len() as u32,
            ram_code: self.ram.code_ptr(),
            xip: self.xip.as_ptr(),
            xip_base: XIP_BASE,
            xip_len: self.xip.len() as u32,
        })
    }
    fn code_writes(&self) -> Option<u64> {
        Some(self.ram.code_writes)
    }
    fn code_mark(&mut self, lo: u32, hi: u32) {
        self.ram.mark_code(lo.wrapping_sub(RAM_BASE), hi.wrapping_sub(RAM_BASE));
    }
    #[inline]
    fn tick_room(&self) -> u64 {
        self.periph.tick_room()
    }
    #[inline]
    fn add_ticks(&mut self, n: u64) {
        self.periph.cycles += n;
    }
    #[inline]
    fn next_tick_due(&self) -> bool {
        self.periph.next_tick_due()
    }

    // RAM fast paths: same results as the region dispatch below (byte and
    // halfword accesses select within the aligned word), without walking it.
    // Whether an access lies in a memory is `offset + bytes <= length` with the sum made in 64
    // bits: the offset is the address less the memory's base, any 32 bits, and where an address
    // is 32 bits wide (the browser) a sum made there wraps for the last bytes below the base and
    // takes them for the memory's first.

    #[inline(always)]
    fn read8(&mut self, addr: u32) -> u8 {
        let o = addr.wrapping_sub(RAM_BASE);
        if (o as usize) < self.ram.len() {
            return self.ram.read8(o);
        }
        self.read32(addr & !3).to_le_bytes()[(addr & 3) as usize]
    }

    #[inline(always)]
    fn read16(&mut self, addr: u32) -> u16 {
        if addr & 1 != 0 && self.strict_align && (addr.wrapping_sub(RAM_BASE) as usize) < self.ram.len() {
            self.misaligned(addr, 2);
        }
        // halfwords sit at offsets 0 and 2 of the word (the old `>> 8` for
        // offset 2 returned bytes 1-2 and sheared every 16-bit pixel canvas)
        let v = self.read32(addr & !3);
        (v >> ((addr & 2) * 8)) as u16
    }

    #[inline(always)]
    fn read32(&mut self, addr: u32) -> u32 {
        let o = addr.wrapping_sub(RAM_BASE) as usize;
        if addr & 3 != 0 && self.strict_align && (o & !3) as u64 + 4 <= self.ram.len() as u64 {
            // the aligned-down word, as an FM-1 loads it (pi32v2-isa hw/fm1-2026-11-15-excprobe, group 1; RAM's last word too)
            self.misaligned(addr, 4);
            return self.ram.read32((o & !3) as u32);
        }
        if o as u64 + 4 <= self.ram.len() as u64 {
            return self.ram.read32(o as u32);
        }
        let x = addr.wrapping_sub(XIP_BASE) as usize;
        if x as u64 + 4 <= self.xip.len() as u64 {
            if let Some(c) = self.xip_cache.as_mut() {
                if c.access(addr) {
                    self.xip_charge(XipCache::MISS_TICKS);
                    self.miss_note(addr);
                }
            }
            return u32::from_le_bytes([self.xip[x], self.xip[x + 1], self.xip[x + 2], self.xip[x + 3]]);
        }
        if addr == 0x10804 {
            return self.periph.read_t4_count();
        }
        self.read32_slow(addr)
    }

    #[inline(always)]
    fn fetch_cost(&mut self, pc: u32) {
        if pc.wrapping_sub(XIP_BASE) < 0x0100_0000 {
            if let Some(c) = self.xip_cache.as_mut() {
                let (m1, m2) = (c.access(pc), c.access(pc.wrapping_add(4)));   /* (a 6-byte one may cross a line) */
                let miss = m1 as u64 + m2 as u64;
                self.xip_charge(miss * XipCache::MISS_TICKS);
                if m1 { self.miss_note(pc); }
                if m2 { self.miss_note(pc.wrapping_add(4)); }
            }
        }
    }

    /// An instruction fetch: never a misaligned access (`strict_align`), code is halfword-aligned
    #[inline(always)]
    fn fetch32(&mut self, addr: u32) -> u32 {
        let o = addr.wrapping_sub(RAM_BASE) as usize;
        if o as u64 + 4 <= self.ram.len() as u64 {
            return self.ram.read32(o as u32);
        }
        self.read32(addr)
    }

    #[inline(always)]
    fn write8(&mut self, addr: u32, value: u8) {
        let o = addr.wrapping_sub(RAM_BASE);
        if (o as usize) < self.ram.len() {
            return self.ram.write8(o, value);
        }
        self.write8_slow(addr, value)
    }

    #[inline(always)]
    fn write16(&mut self, addr: u32, value: u16) {
        if addr & 1 != 0 && self.strict_align && (addr.wrapping_sub(RAM_BASE) as usize) < self.ram.len() {
            self.misaligned(addr, 2);
        }
        // merged at (addr & 2) within the aligned word, as the slow path does
        let o = (addr & !1).wrapping_sub(RAM_BASE) as usize;
        if o as u64 + 2 <= self.ram.len() as u64 && addr & 1 == 0 {
            return self.ram.write16(o as u32, value);
        }
        self.write16_slow(addr, value)
    }

    #[inline(always)]
    fn write32(&mut self, addr: u32, value: u32) {
        let o = addr.wrapping_sub(RAM_BASE) as usize;
        if addr & 3 != 0 && self.strict_align && (o & !3) as u64 + 4 <= self.ram.len() as u64 {
            // the whole word at the aligned-down address, as an FM-1 stores it (pi32v2-isa hw/fm1-2026-11-15-excprobe, group 1;
            // RAM's last word too)
            self.misaligned(addr, 4);
            return self.ram.write32((o & !3) as u32, value);
        }
        if o as u64 + 4 <= self.ram.len() as u64 {
            return self.ram.write32(o as u32, value);
        }
        self.write32_slow(addr, value)
    }
}

impl Soc {
    #[inline(never)]
    fn read32_slow(&mut self, addr: u32) -> u32 {
        match self.region(addr) {
            Region::Xip => {
                let o = (addr - XIP_BASE) as usize;
                let g = |i: usize| self.xip.get(i).copied().unwrap_or(0);
                u32::from_le_bytes([g(o), g(o + 1), g(o + 2), g(o + 3)])
            }
            // (here only a word that ends past the RAM: the rest took `read32`'s fast path)
            Region::Ram => self.ram.read32_end(addr - RAM_BASE),
            Region::Sfcenc => self.sfr_get(addr),
            // SFC_CON reads back stored mode bits; busy (bit31) is idle here:
            // XIP fetches are not gated on it in this model (UNVERIFIED timing).
            Region::Sfc => self.sfr_get(addr) & !(1 << 31),
            Region::Rf => {
                // BBP port reads idle; everything else stored (see Rf)
                let v = if addr == 0x3101c { 0 } else { self.sfr_get(addr) };
                self.ble_log(false, addr, v);
                v
            }
            Region::Stored => self.sfr_get(addr),
            Region::Pmu => {
                let v = self.sfr_get(addr);
                if addr == 0x16a10 {
                    (v & !(1 << 16)) | if self.usb.cable { 0 } else { 1 << 16 }
                } else {
                    v
                }
            }
            Region::XipFlash => {
                let o = (addr - XIP_BASE) as usize + XIP_FLASH_OFFSET;
                let g = |i: usize| self.flash.mem.get(i).copied().unwrap_or(0xff);
                u32::from_le_bytes([g(o), g(o + 1), g(o + 2), g(o + 3)])
            }
            Region::Ovl => self.ovl.read32_end(addr - OVL_BASE),
            Region::Sram2 => self.sram2.read32_end(addr - SRAM2_BASE),
            Region::Irqc => {
                // 0x1eee008 bit 14: controller ready (the early init spins on it);
                // 0x1eee000 / 0x1eee004 (C0_CON / C1_CON): see `core_paused`
                let v = self.sfr_get(addr);
                match addr {
                    0x1eee008 => v | 0x4000,
                    0x1eee000 | 0x1eee004 => {
                        let core = ((addr >> 2) & 1) as usize;
                        (v & !0x14) | if self.paused[core] { 0x10 } else { 0 }
                    }
                    _ => v,
                }
            }
            Region::Usb if (usb::USB_LO..=usb::USB_HI).contains(&addr) => self.usb.read(addr, self.periph.cycles),
            // (the second USB PHY ready: bit 4 of its control word, once it is powered up)
            Region::Usb if addr == 0x16800 => self.sfr_get(addr) | 0x10,
            Region::Iomap | Region::Usb | Region::Clk => self.sfr_get(addr),
            // JL_ANA (analog: WLA, DAC trim). 0x11978 is the DAC trim measurement after the
            // strobe at the same word: bit 5 = conversion done, bits 8-15 = the value (mid
            // scale here), bit 18 = "this trim step is right". With these the stock
            // firmware's audio_ana calibration finishes at once instead of polling forever
            // (a trim only nudges the DAC's DC offset).
            Region::Ana => {
                let v = self.sfr_get(addr);
                if addr == 0x11978 { (v & !0xff00) | 0x4_0000 | 0x8000 | 0x20 } else { v }
            }
            // the Bluetooth baseband (bsfr 0x20000; ble.rs): stored
            // readback so RMW accumulates, modeled status/ack words,
            // self-clearing requests (bt_clkn_compare_arm at 0x2001C
            // reads done), and 0x2FC44, the base of the RAM window its
            // buffers live in, which the BT init writes (its .bd_base,
            // which opens the BT bss, SDK btctler_lib_bss.ld). The
            // stock BT stack checks buffers against it: descriptors
            // within 2 KiB and below its own .bd_base + 1088, bulk
            // buffers within 32 KiB; with V13's base kept, the SMK-37
            // firmware's check failed and it reset.
            Region::Bt => {
                // Stored readback (RMW accumulates as on hardware),
                // except the modeled status words (ble.rs) and the
                // window base 0x2fc44.
                let v = if addr == 0x2fc44 {
                    self.bt_window
                } else if let Some(v) = self.ble.read(addr) {
                    v
                } else {
                    self.sfr_get(addr)
                };
                self.ble_log(false, addr, v);
                v
            }
            // EMU_MSG: its causes only (what was written is not kept)
            Region::Irqc2 if addr == 0x1eef0d4 => self.emu_cause,
            Region::Gpio | Region::Adc | Region::Alnk | Region::Irqc2 | Region::Uart1 => {
                match self.periph.read(addr) {
                    Some(v) => v,
                    None => self.sfr_get(addr),
                }
            }
            Region::Timer => {
                match self.periph.read(addr) {
                    Some(v) => v,
                    None => self.timer_read(addr),
                }
            }
            Region::Spi0 => self.flash.read(addr),
            // SPI2: CON bit 15 reads done once the bytes are out
            // (timed like SPI1; the IRQ already was)
            Region::Spi2 => self.sfr_get(addr)
                | if addr == 0x11e00 && self.periph.cycles >= self.periph.spi2_done_at { 0x8000 } else { 0 },
            Region::Spi1 => {
                if addr == 0x11d00 {
                    // CON: transfer-done, once the bytes have gone out (the FM-1 without `lcd_timed`:
                    // always, so polls finish)
                    let busy = self.lcd_timed_now() && self.periph.cycles < self.periph.spi1_done_at;
                    self.sfr_get(addr) | if busy { 0 } else { 0x8000 }
                } else {
                    self.sfr_get(addr)
                }
            }
            // DBG_MSG: the causes of the guards that tripped (`guard_trip`); a word written there
            // goes to the console (the emulator's own channel) and is not read back
            Region::Dbg => if addr == 0x1eee244 { self.dbg_cause } else { self.sfr_get(addr) },
            Region::Guard => self.sfr_get(addr),
            Region::Crc => if addr == 0x13504 { self.crc as u32 } else { 0 },
            // JL_RAND (0x13B00 R64L, 0x13B04 R64H): a new number at every read, from a fixed
            // seed so runs repeat. Read as 0 it hung the stock firmware ~8 s after boot: a
            // routine in its audio driver parks the task when a random word equals a fixed
            // descrambled one, which real hardware never hits.
            Region::Rand => {
                let mut x = self.rand;
                x ^= x << 13;
                x ^= x >> 7;
                x ^= x << 17;
                self.rand = x;
                (if addr == 0x13b00 { x } else { x >> 32 }) as u32
            }
            Region::P33 => self.p33.read(addr),
            Region::HwDsp => self.hwdsp.read(addr, self.unit_clock()),
            Region::HwEq => self.hweq.read(addr, self.unit_clock()),
            Region::HwSrc => self.hwsrc.read(addr, self.unit_clock()),
            Region::Unknown => {
                if addr < NULL_PAGE {
                    self.bus_invalid(4); // a read of the NULL page (DBG_MSG bit 4, AXI read)
                }
                self.log_unknown(addr, 4, false, 0);
                0
            }
        }
    }

    #[inline(never)]
    fn write8_slow(&mut self, addr: u32, value: u8) {
        let cur = self.read32(addr & !3);
        let shift = (addr & 3) * 8;
        let mask = !(0xffu32 << shift);
        let merged = (cur & mask) | ((value as u32) << shift);
        self.write32(addr & !3, merged);
    }

    #[inline(never)]
    fn write16_slow(&mut self, addr: u32, value: u16) {
        let cur = self.read32(addr & !3);
        let shift = (addr & 2) * 8;
        let mask = !(0xffffu32 << shift);
        let merged = (cur & mask) | ((value as u32) << shift);
        self.write32(addr & !3, merged);
    }

    #[inline(never)]
    fn write32_slow(&mut self, addr: u32, value: u32) {
        match self.region(addr) {
            Region::Xip | Region::XipFlash => self.log_unknown(addr, 4, true, value), // flash writes go via the ROM
            Region::Ram => self.ram.write32_end(addr - RAM_BASE, value),
            Region::Ovl => self.ovl.write32_end(addr - OVL_BASE, value),
            Region::Sram2 => self.sram2.write32_end(addr - SRAM2_BASE, value),
            Region::Irqc => {
                if addr == 0x1eee000 || addr == 0x1eee004 {
                    // C0_CON / C1_CON: writing bit 2 pauses that core (bit 4 reads "paused");
                    // a write with bit 3 and without bit 2 runs it again. Both are pulses:
                    // the stock IPC pauses with `|= 4` and resumes with `|= 8` on the same word.
                    let core = ((addr >> 2) & 1) as usize;
                    if value & 4 != 0 {
                        self.paused[core] = true;
                    } else if value & 8 != 0 {
                        self.paused[core] = false;
                        if core == 1 && !self.cpu1_released_once {
                            // M-VAVE's FM1 Open SDK releases core 1 here (C1_CON |= 8), not at 0x10008
                            // (once: the stock firmware's IPC resumes core 1 the same way)
                            self.cpu1_released_once = true;
                            self.cpu1_release = true;
                            self.periph.next_due = 0;
                        }
                    }
                    self.sfr_set(addr, value & !0x14);
                } else {
                    self.sfr_set(addr, value);
                }
            }
            Region::Gpio => {
                if let Some(h) = self.gpio_writes.as_mut() {
                    *h.entry(addr).or_insert(0) += 1;
                }
                // PD0 drives the flash chip select; PA1/PA3/PA4 clock the
                // key-matrix shift registers
                if addr == 0x500c0 {
                    self.flash.set_cs(value & 1 == 0);
                    self.sync_xip();
                }
                self.periph.write(addr, value);
                self.sfr_set(addr, value)
            }
            Region::Alnk | Region::Irqc2 => {
                if (0x1eef100..=0x1eef17f).contains(&addr) || (0x1eef300..=0x1eef37f).contains(&addr) {
                    self.ble_log(true, addr, value);
                }
                if addr == 0x1eef0d4 {
                    // EMU_MSG: a write clears the causes it has 1s for and is not kept (Felucca's,
                    // Dinghy's and fm1-dock's fm1_irq.h write all ones at init: kept, every later
                    // read would show every cause)
                    self.emu_cause &= !value;
                    return;
                }
                if !self.periph.write(addr, value) {
                    self.sfr_set(addr, value);
                }
            }
            Region::Spi0 => {
                self.flash.write(addr, value);
                self.sync_xip();
            }
            Region::Iomap | Region::Ana => self.sfr_set(addr, value),
            Region::P33 => {
                self.p33.write(addr, value);
                self.p33_event();
            }
            Region::Bt => {
                self.ble_log(true, addr, value);
                if addr == 0x2fc44 {
                    self.bt_window = value;
                } else if !self.ble.write(addr, value) {
                    self.sfr_set(addr, value);
                }
                self.ble_sync();
            }
            Region::Clk => {
                if addr == 0x10008 && value & 8 != 0 && self.sfr_get(addr) & 8 == 0 && !self.cpu1_released_once {
                    // (once, as C1_CON's: set again later, with core 1 running, nothing would take
                    // the latch, and the runner would stop cpu0 after every block call)
                    self.cpu1_released_once = true;
                    self.cpu1_release = true;
                    self.periph.next_due = 0; // the runner looks at it before the next instruction
                }
                self.sfr_set(addr, value)
            }
            Region::Usb if (usb::USB_LO..=usb::USB_HI).contains(&addr) => {
                self.usb.write(addr, value, self.periph.cycles);
                self.periph.set_usb_irqs(self.usb.irq_lines());
            }
            Region::Usb => {
                if addr == 0x16a0c && self.board == Board::Smk37 {
                    self.periph.smk.commons = value;
                }
                self.sfr_set(addr, value)
            }
            Region::Uart1 | Region::Adc | Region::Timer => {
                if !self.periph.write(addr, value) {
                    self.sfr_set(addr, value);
                }
            }
            Region::Spi1 => self.spi1_write(addr, value),
            Region::Spi2 => self.spi2_write(addr, value),
            // the CRC-16 unit (chip_crc16): [+4] = the register (the SDK seeds it with 0),
            // each write to [+0] feeds one byte through CRC-16/CCITT (0x1021, MSB first).
            // The stock NOR file system checks every directory entry with it.
            Region::Rand => {}
            Region::Crc => match addr {
                0x13500 => {
                    let mut c = self.crc ^ ((value as u16 & 0xff) << 8);
                    for _ in 0..8 {
                        c = if c & 0x8000 != 0 { (c << 1) ^ 0x1021 } else { c << 1 };
                    }
                    self.crc = c;
                }
                0x13504 => self.crc = value as u16,
                _ => {}
            },
            Region::Dbg => {
                // (0x1EEE240 is the box's write enable: stored)
                match addr & !3 {
                    0x1eee244 => {
                        // (its first `CONSOLE_MAX` bytes: only fm1-emu reads it, the start of it)
                        if self.console.len() < CONSOLE_MAX {
                            self.console.extend_from_slice(&value.to_le_bytes());
                        }
                    }
                    0x1eee248 => self.dbg_cause &= !value,
                    _ => {}
                }
                self.sfr_set(addr, value);
            }
            Region::Guard => {
                // DBG_CON bit 18 re-arms the PC limits' exception and reads back 0
                let value = if addr == 0x1eee344 && value & 1 << 18 != 0 {
                    self.pc_guard_spent = false;
                    value & !(1 << 18)
                } else {
                    value
                };
                if (0x1eee380..=0x1eee38f).contains(&addr) {
                    // (the runner hands the core its new windows before the next block: the run
                    // stops at once, as for an event due now)
                    self.pc_guard_dirty = true;
                    self.periph.next_due = 0;
                }
                self.sfr_set(addr, value);
            }
            Region::Sfc | Region::Rf | Region::Stored | Region::Pmu => {
                if self.region(addr) == Region::Rf {
                    self.ble_log(true, addr, value);
                    self.ble.write(addr, value); // WL_BTEN enable tracking
                    self.sfr_set(addr, value);
                    self.ble_sync();
                } else {
                    self.sfr_set(addr, value);
                }
            }
            Region::Sfcenc => {
                match addr {
                    0x40300 => self.sfc_con = value & 0xff,
                    0x40308 => self.sfc_unenc.1 = value,
                    0x4030c => self.sfc_unenc.0 = value,
                    _ => {}
                }
                self.sfr_set(addr, value);
                self.sfc_reread();
            }
            Region::HwDsp => {
                // (the unit reads and writes RAM through the bus: taken out while it runs)
                let mut u = std::mem::take(&mut self.hwdsp);
                let cycles = self.unit_clock();
                u.write(self, addr, value, cycles);
                self.hwdsp = u;
            }
            Region::HwEq => {
                let mut u = std::mem::take(&mut self.hweq);
                let cycles = self.unit_clock();
                u.write(self, addr, value, cycles);
                self.hweq = u;
            }
            Region::HwSrc => {
                let mut u = std::mem::take(&mut self.hwsrc);
                let cycles = self.unit_clock();
                u.write(self, addr, value, cycles);
                self.hwsrc = u;
            }
            Region::Unknown => {
                if addr < NULL_PAGE {
                    self.bus_invalid(5); // a write to the NULL page (DBG_MSG bit 5, AXI write)
                }
                self.log_unknown(addr, 4, true, value)
            }
        }
    }
}

/// M-VAVE's stock firmware out of its update package: the XIP window's contents (the app
/// area, unscrambled), the whole flash (the image as written, grown to the chip's size, the
/// USR patch area given this emulator's default bank when blank and then an optional DX7
/// bank in slots 1-32) and the entry point.
pub struct Stock {
    pub xip: Vec<u8>,
    pub flash: Vec<u8>,
    pub entry: u32,
    /// The board the package is for (its identity), with its identity.
    pub board: Board,
    pub identity: String,
    /// The chip key the package's app area is scrambled with.
    pub key: u16,
    /// The protected image's end in flash (`fwsc::Unpacked::end`): decrypted up to here as
    /// installed (`Soc::sfc_boot`).
    pub app_end: usize,
    /// The USR area (the firmware's patch bank), if this package has one, and how its board's
    /// stock firmware lays the bank out in it.
    pub usr: Option<usize>,
    pub usr_layout: fwsc::UsrLayout,
}

pub fn stock_from_package(pkg: &[u8], syx: Option<&[u8]>) -> Result<Stock, String> {
    let u = fwsc::unpack(pkg)?;
    let board = Board::of_identity(&u.identity);
    let mut flash = fwsc::full_flash(&u.raw, FLASH_SIZE);
    // the app's resource region, which the update loader writes after the app (Polly 0.6.4's
    // band styles, Melodee 1.6's factory sounds): without it the firmware boots, and does without
    fwsc::lay_resources(&mut flash, &u.res);
    if board == Board::Smk37 {
        // a unit's factory calibration record, with the stock defaults
        fwsc::smk_trim_fill_defaults(&mut flash);
    }
    // the patch bank real units carry from the factory (the SMK-37 Pro's stock firmware loads
    // its current patch from an erased area as it is, and plays nothing); any package with a USR
    // entry gets it, community firmwares too (none tested reads that area)
    let usr = fwsc::usr_offset(&u);
    let usr_layout = fwsc::UsrLayout::of(board);
    if let Some(usr) = usr {
        fwsc::usr_fill_defaults(&mut flash, usr, usr_layout);
        if let Some(b) = syx {
            fwsc::usr_load_syx(&mut flash, usr, usr_layout, b, 0)?;
        }
    }
    let app = u.entry("app.bin").map(|h| h.offset).unwrap_or(0x120);
    Ok(Stock { xip: u.xip, flash, entry: XIP_BASE.wrapping_add(app as u32), board, identity: u.identity, key: u.key, app_end: u.end, usr, usr_layout })
}

/// Ready a Soc for a package's firmware: its board, its flash chip, and the SPL's boot
/// parameters at `params`. Returns the value for r0.
pub fn stock_boot(soc: &mut Soc, flash: &[u8], params: u32, board: Board) -> u32 {
    soc.set_board(board);
    soc.flash.load(flash);
    soc.xip_flash = true;
    write_boot_info(soc, params, flash)
}

/// The trim value in the boot-parameter block: the one an FM-1 had (`write_boot_info`).
const BOOT_TRIM: u32 = 0xf80a;

/// The boot-parameter block the SPL (uboot.boot) hands the stock app in r0, as the SDK's
/// `BOOT_DEVICE_INFO` (include_lib/system/boot.h) and the SPL's own code at 0x31B2..0x3200
/// build it: fs_info (-> the flash header copied right after the struct), sfc_base_addr (the
/// flash offset behind XIP 0x02000000: 0x4000), app_addr 0x02000000, chip_id, trim_value, an
/// 8-byte MAC, then the 32-byte flash header unmasked (CRC-16 keystream from 0xFFFF; its CRC
/// checks). The app copies parts of it to 0x01C7FD50 (boot_hwinfo_save) and its NOR file
/// system finds the flash from sfc_base_addr. Writes the block at `at` (RAM); returns `at`.
///
/// As an FM-1's loaders (M-VAVE's uboot.boot 015 and m-bootloader 2.3) left it at the app's
/// entry (pi32v2-isa hw/fm1-2026-11-14-bootprobe): chip_id is the chip key (the flash's, `flash_key`:
/// 0x980F there), trim_value that unit's 0xF80A, the MAC all 0xFF (none programmed).
pub fn write_boot_info(soc: &mut Soc, at: u32, flash: &[u8]) -> u32 {
    let mut head = [0u8; 32];
    head.copy_from_slice(&flash[..32]);
    fwsc::unmask(&mut head, 0xffff);
    let chip = fwsc::flash_key(flash).unwrap_or(0) as u32;
    let words = [at + 24, 0x4000, XIP_BASE, chip | BOOT_TRIM << 16, u32::MAX, u32::MAX];
    for (i, w) in words.iter().enumerate() {
        soc.write32(at + 4 * i as u32, *w);
    }
    for (i, b) in head.iter().enumerate() {
        soc.write8(at + 24 + i as u32, *b);
    }
    at
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn alnk_tx_decode_sign_extends_the_24_bit_sample() {
        // not sign-extended writers (Onyx, observed 2026-12-23): bit 23
        // is the sign, bits 31..24 are zero even for negative samples
        assert_eq!(alnk_tx_i16(0x00ff_fef3), -2); // -269 >> 8
        assert_eq!(alnk_tx_i16(0x00ff_ffff), -1);
        assert_eq!(alnk_tx_i16(0x0080_0000), -32768);
        assert_eq!(alnk_tx_i16(0x007f_ffff), 32767);
        assert_eq!(alnk_tx_i16(0x0000_1a8c), 26);
        assert_eq!(alnk_tx_i16(0), 0);
        // sign-extended writers (stock/Pendel/FLIPSIDE/Felucca Q15<<7):
        // identical to the old (w as i32) >> 8 clamped, everywhere the
        // top byte is the sign extension of bit 23
        for s in [-32768i32, -12345, -256, -1, 0, 1, 255, 12345, 32767] {
            let w = (s << 7) as u32; // Q15 << 7, sign-extended
            assert_eq!(alnk_tx_i16(w), ((w as i32) >> 8).clamp(-32768, 32767) as i16, "s={s}");
            assert_eq!(alnk_tx_i16(w), (s >> 1) as i16, "s={s}");
        }
        for v in [-8_388_608i32, -1_000_000, -269, -1, 0, 1, 269, 1_000_000, 8_388_607] {
            let w = v as u32; // sign-extended 24-bit value
            assert_eq!(alnk_tx_i16(w), ((w as i32) >> 8).clamp(-32768, 32767) as i16, "v={v}");
            // and the same value stored Onyx-style (top byte zero)
            assert_eq!(alnk_tx_i16(w & 0x00ff_ffff), alnk_tx_i16(w), "v={v}");
        }
    }

    #[test]
    fn plain_bytes_only_wholly_inside_one_plain_memory() {
        let mut soc = Soc::new(0x1000, vec![0xaa; 0x100]);
        soc.write8(RAM_BASE + 4, 0x5a);
        let got = plain_bytes(&soc.ram, &soc.ovl, &soc.sram2, &soc.xip, RAM_BASE + 4, 2).unwrap();
        assert_eq!(got[0], 0x5a);
        assert!(plain_bytes(&soc.ram, &soc.ovl, &soc.sram2, &soc.xip, XIP_BASE, 0x100).is_some());
        // crossing a region end, MMIO, and past the loaded image: read through the bus
        assert!(plain_bytes(&soc.ram, &soc.ovl, &soc.sram2, &soc.xip, RAM_BASE + 0xfff, 2).is_none());
        assert!(plain_bytes(&soc.ram, &soc.ovl, &soc.sram2, &soc.xip, 0x11d00, 4).is_none());
        assert!(plain_bytes(&soc.ram, &soc.ovl, &soc.sram2, &soc.xip, XIP_BASE + 0xff, 2).is_none());
        // an address just below a base does not wrap into it
        assert!(plain_bytes(&soc.ram, &soc.ovl, &soc.sram2, &soc.xip, RAM_BASE - 2, 4).is_none());
    }

    #[test]
    fn core_1_starts_held_and_timer4_keeps_its_period() {
        // what JamesOS 1.0 checks before anything else: core 1 held in reset (C1_CON bit 1, not
        // bit 3), and later TIMER4 as it set it, `T4_CON & 0xff == 9` and T4_PRD 0xFFFFFFFF
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        assert_eq!(soc.read32(0x1eee004) & 0xa, 2, "core 1 held at start");
        // a pause and a resume of core 1 (bits 2 and 3 as pulses) leave the held bit as written
        soc.write32(0x1eee004, 2 | 4);
        assert_eq!(soc.read32(0x1eee004) & 0x12, 0x12, "paused, still held");
        soc.write32(0x10800, 0);
        soc.write32(0x10808, 0xffff_ffff);
        soc.write32(0x10804, 0);
        soc.write32(0x10800, (2 << 2) | 1 | (1 << 14));
        assert_eq!(soc.read32(0x10800) & 0xff, 9);
        assert_eq!(soc.read32(0x10808), 0xffff_ffff, "the period reads back");
    }

    #[test]
    fn core_1_polling_timer4_does_not_move_the_clock() {
        // Frodhes' dual-core build: core 1 waits for jobs reading TIMER4's count in a loop
        // (fm1_core1.h c1_pause). Its run is paced by core 0's cycles, so a skip there runs the
        // shared clock ahead of core 0, and the watchdog fires before core 0 has booted.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.periph.skip_idle = true;
        soc.write32(0x10800, 1);
        let c = soc.periph.cycles;
        for _ in 0..8 {
            soc.core1_read32(0x10804);
        }
        assert_eq!(soc.periph.cycles, c, "core 1's polls moved the clock");
        for _ in 0..8 {
            soc.read32(0x10804);
        }
        assert!(soc.periph.cycles > c, "core 0's polls skip as before");
    }

    #[test]
    fn sfc_con_stores_mode_and_reads_idle() {
        // Pocket AMP flash driver (FLIPSIDE/Pendel): read mode [11:8], spin
        // while bit31 busy, write 0 for XIP off, restore saved value after.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.write32(0x40200, 0x8000_0300);
        assert_eq!(soc.read32(0x40200), 0x300, "mode stored, busy reads idle");
        soc.write32(0x40200, 0);
        assert_eq!(soc.read32(0x40200), 0, "XIP off write reads back");
        assert!(soc.unknown_accesses().is_empty(), "SFC accesses are not unknown");
    }

    /// The SFC encrypted window end to end (documented formula only,
    /// UNVERIFIED against a captured vendor vector: see
    /// `fwsc::tests::sfc_keystream_matches_documented_formula_unverified`).
    /// A package boot leaves CON=3 with the plain window from the
    /// protected image's end (stock: flash 0xb5000); below it the XIP
    /// window decrypts what the chip holds, inside it reads as stored,
    /// and the firmware moving SFCENC re-reads the blocks it shows.
    #[test]
    fn sfc_encrypted_window_decrypts_below_the_plain_window() {
        // stored at flash 0x5000: the ciphertext of the pattern below
        // under the documented formula (k0 = 0x980f ^ 0x400)
        let plain: [u8; 32] = [0x03, 0x0a, 0x11, 0x18, 0x1f, 0x26, 0x2d, 0x34, 0x3b, 0x42, 0x49, 0x50, 0x57, 0x5e, 0x65, 0x6c, 0x73, 0x7a, 0x81, 0x88, 0x8f, 0x96, 0x9d, 0xa4, 0xab, 0xb2, 0xb9, 0xc0, 0xc7, 0xce, 0xd5, 0xdc];
        let cipher: [u8; 32] = [0x0c, 0x35, 0x6f, 0xe4, 0xc6, 0x94, 0x68, 0xbe, 0x0e, 0x28, 0xbc, 0xba, 0x83, 0xd7, 0x77, 0x48, 0x1a, 0x89, 0x67, 0x65, 0x55, 0x22, 0xd4, 0x17, 0xcd, 0x7e, 0x21, 0xf0, 0x86, 0x6d, 0xb2, 0x12];
        // stored at flash 0xb4fe0 (last block below the plain window):
        // the keystream itself, i.e. an encrypted all-zero block
        let zeros_cipher: [u8; 32] = [0xf7, 0xee, 0xfd, 0xfa, 0xd5, 0x8b, 0x37, 0x4f, 0x9e, 0x3c, 0x78, 0xf0, 0xc1, 0xa3, 0x67, 0xce, 0xbd, 0x7a, 0xd5, 0xaa, 0x54, 0x89, 0x12, 0x24, 0x69, 0xd2, 0xa4, 0x69, 0xd2, 0xa4, 0x69, 0xf3];
        // stored at flash 0xb5000 (inside the plain window), and what it
        // decrypts to if the window is switched off (CON bit 1 clear)
        let stored_plain: [u8; 32] = [0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4];
        let stored_decrypted: [u8; 32] = [0xaa, 0xb8, 0xba, 0x92, 0xfc, 0x21, 0xbd, 0x80, 0xd4, 0x7d, 0x09, 0xfc, 0x08, 0xe1, 0x34, 0xba, 0x88, 0xed, 0x01, 0xf5, 0x02, 0xcc, 0x57, 0x64, 0x2c, 0x9c, 0xfb, 0x69, 0xb2, 0x05, 0x4d, 0xd8];
        let at = |flash: usize| flash - XIP_FLASH_OFFSET;

        // no chip key (a bare --bin): the window shows the chip as stored
        let mut bare = Soc::new(1 << 20, vec![0; 0xb2000]);
        bare.restore_sector(0x5000, &cipher);
        assert_eq!(&bare.xip[at(0x5000)..at(0x5000) + 32], &cipher[..], "no key: as stored");

        let mut soc = Soc::new(1 << 20, vec![0; 0xb2000]);
        soc.sfc_boot(0x980f, 0xb5000);
        assert_eq!(soc.read32(0x40300), 3, "CON as the loader leaves it");
        assert_eq!(soc.read32(0x4030c), XIP_BASE + 0xb1000, "UNENC_L at flash 0xb5000");
        assert_eq!(soc.read32(0x40308), 0x07ff_ffff, "UNENC_H");
        soc.restore_sector(0x5000, &cipher);
        soc.restore_sector(0xb4fe0, &zeros_cipher);
        soc.restore_sector(0xb5000, &stored_plain);
        assert_eq!(&soc.xip[at(0x5000)..at(0x5000) + 32], &plain[..], "below the window: decrypted");
        assert_eq!(soc.read32(XIP_BASE + 0x1000), u32::from_le_bytes(plain[..4].try_into().unwrap()), "read through XIP");
        assert!(soc.xip[at(0xb4fe0)..at(0xb4fe0) + 32].iter().all(|&b| b == 0), "last encrypted block: decrypted");
        assert_eq!(&soc.xip[at(0xb5000)..at(0xb5000) + 32], &stored_plain[..], "in the plain window: as stored");
        assert_eq!(&soc.flash.mem[0x5000..0x5020], &cipher[..], "the chip still holds the ciphertext");

        // the firmware moves the plain window down over 0x5000: re-read as stored
        soc.write32(0x4030c, XIP_BASE + 0x1000);
        assert_eq!(&soc.xip[at(0x5000)..at(0x5000) + 32], &cipher[..], "window moved: as stored");
        // CON=1: decrypt everywhere, no plain window
        soc.write32(0x40300, 1);
        assert_eq!(&soc.xip[at(0x5000)..at(0x5000) + 32], &plain[..], "CON=1: decrypted again");
        assert_eq!(&soc.xip[at(0xb5000)..at(0xb5000) + 32], &stored_decrypted[..], "CON=1: past the old window decrypts too");
        // CON=0: decryption off, everything as stored
        soc.write32(0x40300, 0);
        assert_eq!(&soc.xip[at(0x5000)..at(0x5000) + 32], &cipher[..], "CON=0: as stored");
        assert_eq!(&soc.xip[at(0xb5000)..at(0xb5000) + 32], &stored_plain[..], "CON=0: as stored");
        assert!(soc.unknown_accesses().is_empty(), "SFCENC accesses are not unknown");
    }

    #[test]
    fn unknown_total_counts_what_the_capped_log_drained() {
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        // null-page reads: logged unknown, read 0, counted in total
        assert_eq!(soc.read32(0), 0);
        assert_eq!(soc.read32(4), 0);
        assert_eq!(soc.unknown_total(), 2);
        assert_eq!(soc.unknown_accesses().len(), 2);
        for _ in 0..20_000 {
            soc.read32(0x00f0_0000); // no region there: unknown
        }
        assert_eq!(soc.unknown_total(), 20_002);
        assert!(soc.unknown_accesses().len() < 16_384, "log stays capped");
        assert!(soc.unknown_accesses().len() >= 8_192, "and keeps the tail");
    }

    #[test]
    fn sfc_window_edges_inverted_and_unaligned() {
        // Model behaviour at the edges (hardware granularity
        // UNVERIFIED): an inverted plain window (L > H) is empty, so
        // CON=3 decrypts like CON=1; an unaligned UNENC_L decides by
        // the 32-byte block's start, whole-block.
        let mut soc = Soc::new(1 << 20, vec![0; 0xb2000]);
        soc.sfc_boot(0x980f, 0xb5000);
        soc.restore_sector(0x5000, &[0x5a; 64]);
        let at = |flash: usize| flash - XIP_FLASH_OFFSET;
        let decrypted = soc.xip[at(0x5000)..at(0x5040)].to_vec();
        assert!(decrypted.iter().any(|&b| b != 0x5a), "below window: decrypted");
        soc.write32(0x4030c, XIP_BASE + 0x2000); // L above H below
        soc.write32(0x40308, XIP_BASE + 0x1000);
        assert_eq!(&soc.xip[at(0x5000)..at(0x5040)], &decrypted[..], "inverted window: empty");
        // UNENC_L mid-block (flash 0x5010): block at 0x5000 starts
        // below it and stays decrypted; the next block is plain
        soc.write32(0x40308, 0x07ff_ffff);
        soc.write32(0x4030c, XIP_BASE + 0x1010);
        assert_eq!(&soc.xip[at(0x5000)..at(0x5020)], &decrypted[..32]);
        assert!(soc.xip[at(0x5020)..at(0x5040)].iter().all(|&b| b == 0x5a), "next block plain");
        // CON values past the two known bits: bit 0 alone decides
        soc.write32(0x40300, 0xfe);
        assert!(soc.xip[at(0x5000)..at(0x5040)].iter().all(|&b| b == 0x5a), "CON bit0 clear: as stored");
    }

    #[test]
    fn pocket_amp_saradc_defaults_and_conversion() {
        // volume pot ch2 mid, battery ch9 near full; a conversion is
        // instant, done bit 7, IRQ 24 only when CON bit 5 enables it,
        // acknowledged by CON = 0x40 (the stock driver's shape)
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        soc.set_board(Board::PocketAmp);
        let convert = |soc: &mut Soc, ch: u32, irq: bool| {
            soc.write32(0x13100, 0x50 | ch << 8 | if irq { 0x20 } else { 0 });
            soc.read32(0x13104)
        };
        assert_eq!(convert(&mut soc, 2, false), 512, "pot mid");
        assert_eq!(soc.read32(0x13100) & 0x80, 0x80, "done");
        assert_eq!(convert(&mut soc, 9, false), 900, "battery near full");
        soc.periph.icfg[(periph::IRQ_SARADC >> 3) as usize] |= 1 << ((periph::IRQ_SARADC & 7) * 4);
        assert_eq!(convert(&mut soc, 9, true), 900);
        assert_eq!(soc.periph.pending_irq().map(|(n, _)| n), Some(periph::IRQ_SARADC));
        soc.write32(0x13100, 0x40); // acknowledge
        assert_eq!(soc.read32(0x13100) & 0x80, 0, "done cleared");
        assert!(soc.periph.pending_irq().is_none(), "IRQ acknowledged");
        // scripted pot/battery values land on the same channels
        soc.periph.apply(&Action::Adc { ch: 2, value: 100 });
        soc.periph.apply(&Action::Adc { ch: 9, value: 2000 });
        assert_eq!(convert(&mut soc, 2, false), 100);
        assert_eq!(convert(&mut soc, 9, false), 1023, "clamped to 10 bits");
    }

    #[test]
    fn bbp_port_reads_idle_rf_regs_stored() {
        // Regression: storing BBP port 0x3101c verbatim blanked the
        // stock UI (1 LCD frame); it must read idle. RF-die SPI words
        // and the rest of the RF block store normally.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.write32(0x3101c, 0x0070_1234);
        assert_eq!(soc.read32(0x3101c), 0, "BBP port reads idle");
        for a in [0x14000, 0x14028, 0x1402c, 0x31004] {
            soc.write32(a, 0x0070_1234);
            assert_eq!(soc.read32(a), 0x0070_1234, "stored at {a:#x}");
        }
        assert!(soc.unknown_accesses().is_empty());
    }


    #[test]
    fn watchdog_feed_stop_and_period_change_semantics() {
        // P33 port access: CON/DAT byte transfers (p33.rs)
        fn p33_write(soc: &mut Soc, addr: u8, data: u8) {
            soc.write32(0x13e08, 1);
            for b in [0x00u8, addr, data] {
                soc.write32(0x13e0c, b as u32);
                soc.write32(0x13e08, 0x11);
            }
            soc.write32(0x13e08, 0);
        }
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.set_board(Board::PocketAmp);
        let ms = soc.periph.cycle_of_ms(1);
        // run at period code 3 (8 ms): deadline 8 ms out
        p33_write(&mut soc, 0x80, 0x10 | 3);
        assert_eq!(soc.periph.wdt_at, 8 * ms);
        // period change without a feed keeps the running deadline
        // (model rule, UNVERIFIED: the count is not restarted)
        soc.advance(2 * ms);
        p33_write(&mut soc, 0x80, 0x10 | 0);
        assert_eq!(soc.periph.wdt_at, 8 * ms);
        // a feed restarts at the new period (1 ms)
        p33_write(&mut soc, 0x80, 0x10 | 0x40 | 0);
        assert_eq!(soc.periph.wdt_at, 3 * ms);
        // stopping cancels; no reset comes due after it
        p33_write(&mut soc, 0x80, 0);
        assert_eq!(soc.periph.wdt_at, u64::MAX);
        soc.advance(100 * ms);
        assert!(!soc.reset_due());
        // run again and let it expire: reset due, cause is the WDT
        p33_write(&mut soc, 0x80, 0x10 | 0);
        soc.advance(2 * ms);
        assert!(soc.reset_due());
    }

    /// Watchdog recovery end to end: expiry -> chip reset -> cause in
    /// RST_SRC, watchdog stopped, RAM/flash kept, and the cycle can
    /// repeat (a firmware that never feeds it reset-loops bounded,
    /// it does not wedge the model).
    #[test]
    fn watchdog_expiry_recovers_through_chip_reset() {
        fn p33_write(soc: &mut Soc, addr: u8, data: u8) {
            soc.write32(0x13e08, 1);
            for b in [0x00u8, addr, data] {
                soc.write32(0x13e0c, b as u32);
                soc.write32(0x13e08, 0x11);
            }
            soc.write32(0x13e08, 0);
        }
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.set_board(Board::PocketAmp);
        let mut cpu = fm1_core::Cpu::new(XIP_BASE);
        soc.take_boot(&cpu);
        soc.write32(RAM_BASE + 0x100, 0xdead_beef);
        soc.flash.mem[0x65000] = 0x42;
        let ms = soc.periph.cycle_of_ms(1);
        for round in 1..=3 {
            p33_write(&mut soc, 0x80, 0x10); // run, 1 ms period, never fed
            soc.advance(2 * ms);
            assert!(soc.reset_due(), "round {round}: expiry due");
            soc.chip_reset(&mut cpu);
            assert_eq!(soc.resets, round);
            assert!(!soc.reset_due(), "round {round}: reset carried out");
            assert_eq!(soc.p33.reg(p33::P33::RST_SRC, false), p33::P33::RST_WDT,
                       "round {round}: cause kept");
            assert_eq!(soc.p33.reg(p33::P33::WDT_CON, false), 0,
                       "round {round}: watchdog stopped by the reset");
            assert_eq!(soc.read32(RAM_BASE + 0x100), 0xdead_beef, "RAM kept");
            assert_eq!(soc.flash.mem[0x65000], 0x42, "flash kept");
            soc.advance(10 * ms);
            assert!(!soc.reset_due(), "round {round}: no phantom second reset");
        }
    }

    #[test]
    fn ble_stock_bring_up_reaches_advertising_ready_and_pends_irq45() {
        // The stock Pocket AMP sequence (FM1_BLE_TRACE 2026-12-23,
        // second boot): RF cal, WL_BTEN 0x80 -> 0xc0080 -> 0xc0081,
        // baseband config, BLE block + engine enable, IRQ 29/45
        // unmasked in ICFG, then the link-open column burst ending in
        // column 14 = 0x8000. Before the BLE model the baseband read
        // 0, so the IEN read-modify-writes lost bits (0x100, not
        // 0x101) and no event interrupt ever pended.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.set_board(Board::PocketAmp);
        soc.write32(0x14000, 0x80);
        soc.write32(0x14000, 0xc0080);
        soc.write32(0x14000, 0xc0081);
        assert_eq!(soc.ble.state(), BleState::RfEnabled);
        soc.write32(0x2fc44, 0x01c10c24); // .bd_base window
        assert_eq!(soc.read32(0x2fc44), 0x01c10c24);
        soc.write32(0x2fc80, 1); // BLE block enable
        soc.write32(0x28000, 1); // engine control
        soc.write32(0x28034, 0x901);
        assert_eq!(soc.ble.state(), BleState::BasebandReady);
        // ICFG: IRQ45 (0x114 nibble 5) and IRQ29 (0x10c nibble 5),
        // as the stock firmware unmasks them (0x550055 / 0x5f0001).
        soc.write32(0x1eef114, 0x0055_0055);
        soc.write32(0x1eef10c, 0x005f_0001);
        // IEN/G2EN RMW as traced: byte/halfword merges must accumulate.
        soc.write16(0x28028, 0x0001);
        soc.write16(0x28028 + 2, 0x0000);
        let v = soc.read32(0x28028);
        soc.write32(0x28028, v | 0x100);
        assert_eq!(soc.read32(0x28028), 0x101, "IEN RMW accumulates");
        soc.write32(0x2804c, 0x101);
        assert_eq!(soc.read32(0x2804c), 1, "G2EN ack bit not stored");
        // Link-open column burst, ending column 14 = 0x8000.
        for col in 0..=16u32 {
            soc.write32(0x28020, 0);
            soc.write32(0x2801c, col << 10 | 5);
        }
        soc.write32(0x28020, 0x8000);
        soc.write32(0x2801c, 14 << 10 | 5);
        assert_eq!(soc.ble.state(), BleState::AdvertisingReady);
        assert!(soc.ble.advertising_since_ms.is_some());
        assert!(soc.pending_irq_for(0).is_none(), "no event yet");
        // One advertising period later the event pends IRQ 45.
        soc.advance(soc.periph.cycle_of_ms(ble::ADV_EVENT_MS + 1));
        assert_eq!(soc.ble.events, 1);
        assert_eq!(soc.read32(0x28030), 1, "IPND event bit");
        assert_eq!(soc.read32(0x28038), 0x80, "STAT flag, not busy");
        assert_eq!(soc.pending_irq_for(0).map(|(n, _)| n), Some(45));
        // The ISR acknowledges: IACK + STAT bit 6. Line drops.
        soc.write32(0x2802c, 1);
        soc.write32(0x28038, 0x40);
        assert_eq!(soc.read32(0x28030), 0);
        assert!(soc.pending_irq_for(0).is_none());
        // Stored baseband config reads back (RMW fidelity).
        soc.write32(0x2fc00, 0x00ffd144);
        assert_eq!(soc.read32(0x2fc00), 0x00ffd144);
        assert!(soc.unknown_accesses().is_empty());
    }

    #[test]
    fn ble_peer_rx_pends_irq29_through_the_script() {
        // Stock bring-up (as above, abbreviated), then a scripted
        // virtual peer: connect + a BLE-MIDI note must pend IRQ 29
        // (IPND bit 8) once its time comes, and IACK bit 8 clears it.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.set_board(Board::PocketAmp);
        soc.write32(0x14000, 0xc0081);
        soc.write32(0x2fc80, 1);
        soc.write32(0x28000, 1);
        soc.write32(0x1eef114, 0x0055_0055); // IRQ45 unmasked
        soc.write32(0x1eef10c, 0x005f_0001); // IRQ29 unmasked
        soc.write32(0x28028, 0x101);
        soc.write32(0x28020, 0x8000);
        soc.write32(0x2801c, 14 << 10 | 5);
        assert_eq!(soc.ble.state(), BleState::AdvertisingReady);
        let at = soc.periph.cycle_of_ms(10);
        soc.periph.schedule(at, Action::BlePeer(PeerAction::Connect));
        soc.periph.schedule(at, Action::BlePeer(PeerAction::Rx(ble::ble_midi_packet(&[0x90, 60, 100]))));
        soc.advance(soc.periph.cycle_of_ms(11));
        assert_eq!(soc.ble.state(), BleState::Connected);
        assert_eq!(soc.read32(0x28030), 0x101, "event + RX pending");
        // IRQ45 and IRQ29 both pending; the controller reports one
        // (priority order), so ack the event and IRQ29 must surface.
        soc.write32(0x2802c, 1);
        soc.ble_sync();
        assert_eq!(soc.pending_irq_for(0).map(|(n, _)| n), Some(29), "RX IRQ");
        soc.write32(0x2802c, 0x100);
        soc.ble_sync();
        assert_eq!(soc.read32(0x28030), 0);
        assert_eq!(soc.ble.rx_acked, 1);
        assert!(soc.unknown_accesses().is_empty());
    }

    #[test]
    fn wifi_mac_bbp_window_stores_registers() {
        // Pocket AMP stock RF init: radio config read-modify-writes
        // (0x30f00 |= 0x400, 0x30f04 |= 0x800, x9 each), MAC 0x31004 = 3,
        // 0x3030c = 0x1e. Stored readback; the radio itself is not modeled.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        for _ in 0..9 {
            let v = soc.read32(0x30f00);
            soc.write32(0x30f00, v | 0x400);
            let v = soc.read32(0x30f04);
            soc.write32(0x30f04, v | 0x800);
        }
        soc.write32(0x31004, 3);
        soc.write32(0x3030c, 0x1e);
        assert_eq!(soc.read32(0x30f00), 0x400);
        assert_eq!(soc.read32(0x30f04), 0x800);
        assert_eq!(soc.read32(0x31004), 3);
        assert_eq!(soc.read32(0x3030c), 0x1e);
        assert!(soc.unknown_accesses().is_empty(), "MAC/BBP accesses are not unknown");
    }

    #[test]
    fn sfc_clock_aes_region_stores_registers() {
        // Pocket AMP stock: clock-table reads at 0x40400 (x3) / 0x40500,
        // writes of 0 at 0x40438 / 0x41c00. Stored; SFC_CON/SFCENC keep
        // their functional models inside the same region.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        assert_eq!(soc.read32(0x40400), 0);
        assert_eq!(soc.read32(0x40500), 0);
        soc.write32(0x40438, 0);
        soc.write32(0x41c00, 0);
        soc.write32(0x40400, 0x1234);
        assert_eq!(soc.read32(0x40400), 0x1234, "stored readback");
        soc.write32(0x40200, 0x8000_0300);
        assert_eq!(soc.read32(0x40200), 0x300, "SFC_CON busy still reads idle");
        assert!(soc.unknown_accesses().is_empty(), "region accesses are not unknown");
    }

    #[test]
    fn clock_power_mailbox_and_small_sfr_blocks_store() {
        // Pocket AMP stock in 2 s: RST_SRC (0x100c0) and 0x10200 read
        // once, 0x13400 = 0x6d, 0x13600 |= 0x40 (x4), P33 mailbox
        // 0x13e00 = 0x200c and 0x13e04 |= 0x10.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        assert_eq!(soc.read32(0x100c0), 0, "reset source: power-on value");
        assert_eq!(soc.read32(0x10200), 0);
        soc.write32(0x13400, 0x6d);
        for _ in 0..4 {
            let v = soc.read32(0x13600);
            soc.write32(0x13600, v | 0x40);
        }
        soc.write32(0x13e00, 0x200c);
        let v = soc.read32(0x13e04);
        soc.write32(0x13e04, v | 0x10);
        assert_eq!(soc.read32(0x13400), 0x6d);
        assert_eq!(soc.read32(0x13600), 0x40);
        assert_eq!(soc.read32(0x13e00), 0x200c);
        assert_eq!(soc.read32(0x13e04), 0x10);
        assert!(soc.unknown_accesses().is_empty(), "block accesses are not unknown");
    }

    #[test]
    fn pocketamp_pmu_block_stores_and_reports_charging() {
        // Pocket AMP stock: 0x16a00/0x16a08 read-modify-written during
        // PLL/PMU setup (x13/x2 reads), PMU status 0x16a10 polled.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.set_board(Board::PocketAmp);
        for _ in 0..12 {
            let v = soc.read32(0x16a00);
            soc.write32(0x16a00, v & !1);
        }
        soc.write32(0x16a08, 0);
        assert_eq!(soc.read32(0x16a00), 0);
        assert_ne!(soc.read32(0x16a10) & (1 << 16), 0, "no cable: not charging");
        soc.usb_plug();
        assert_eq!(soc.read32(0x16a10) & (1 << 16), 0, "USB power: charging (active low)");
        assert!(soc.unknown_accesses().is_empty(), "PMU accesses are not unknown");
        // board-scoped: on the FM-1 the block stays on the bring-up list
        let mut fm1 = Soc::new(1 << 20, vec![0; 0x1000]);
        assert_eq!(fm1.read32(0x16a10), 0);
        assert_eq!(fm1.unknown_accesses().len(), 1);
    }

    #[test]
    fn pocketamp_second_usb_phy_stores_and_reads_ready() {
        // Same AC791N block the SMK-37 maps at 0x16800..0x16a1f; on the
        // Pocket AMP only the PMU tail (0x16a00..) was modeled and the
        // PHY part read unknown/0, so a PHY power-up poll on 0x16800
        // bit 4 (the SMK-37 stock boot wait) could never finish. No
        // traced Pocket AMP firmware touches it yet (stock/Onyx/Pendel/
        // FLIPSIDE, 3-10 s headless: zero unknown there); stored +
        // ready-idle is the smallest safe model. PHY semantics beyond
        // that are UNVERIFIED.
        let mut soc = Soc::new(1 << 20, vec![0; 0x1000]);
        soc.set_board(Board::PocketAmp);
        assert_eq!(soc.read32(0x16800) & 0x10, 0x10, "PHY ready bit reads set");
        soc.write32(0x16800, 0x1234_5678);
        assert_eq!(soc.read32(0x16800), 0x1234_5678 | 0x10, "stored, ready bit forced");
        for a in [0x16804, 0x16900, 0x169fc] {
            soc.write32(a, 0x0070_1234);
            assert_eq!(soc.read32(a), 0x0070_1234, "stored at {a:#x}");
        }
        // the PMU tail keeps its own model, charging bit included
        assert_ne!(soc.read32(0x16a10) & (1 << 16), 0, "no cable: not charging");
        assert!(soc.unknown_accesses().is_empty(), "PHY accesses are not unknown");
        // board-scoped: on the FM-1 the PHY part stays on the bring-up list
        let mut fm1 = Soc::new(1 << 20, vec![0; 0x1000]);
        assert_eq!(fm1.read32(0x16800), 0);
        assert_eq!(fm1.unknown_accesses().len(), 1);
    }

    #[test]
    fn sfr_table_matches_ranges() {
        for a in SFR_LO..SFR_HI {
            assert_eq!(SFR_MAP[((a - SFR_LO) >> 3) as usize], sfr_region(a), "{a:#x}");
        }
    }

    /// `region` as the chain of compares it was: the table and the early return below
    /// 0x0100_0000 must give the same answer for every peripheral address, on both boards.
    fn region_chain(soc: &Soc, addr: u32) -> Region {
        match addr {
            0x1eee000..=0x1eee0ff => Region::Irqc,
            0x1eef000..=0x1eef3ff => Region::Irqc2,
            0x12e00..=0x12e3f => Region::Alnk,
            0x50000..=0x501ff => Region::Gpio,
            0x51000..=0x5103f => Region::Iomap,
            0x14000..=0x140ff | 0x30000..=0x31fff => Region::Rf,
            0x40200..=0x4020f => Region::Sfc,
            0x40300..=0x4030f => Region::Sfcenc,
            0x40000..=0x41fff => Region::Stored,
            0x10000..=0x103ff => Region::Clk,
            0x10400..=0x1091f => Region::Timer,
            0x11c00..=0x11c1f => Region::Spi0,
            0x11d00..=0x11d1f => Region::Spi1,
            0x11e00..=0x11e1f => Region::Spi2,
            0x11800..=0x1183f => Region::Usb,
            0x16800..=0x16a1f if soc.board == Board::Smk37 => Region::Usb,
            0x16800..=0x169ff if soc.board == Board::PocketAmp => Region::Usb,
            0x16a00..=0x16a1f if soc.board == Board::PocketAmp => Region::Pmu,
            0x12100..=0x1212f => Region::Uart1,
            0x13100..=0x1311f => Region::Adc,
            0x13500..=0x1350f => Region::Crc,
            0x13400..=0x1340f | 0x13600..=0x1360f | 0x13e00..=0x13e07 => Region::Stored,
            0x13b00..=0x13b07 => Region::Rand,
            0x11900..=0x119ff => Region::Ana,
            0x13e08..=0x13e0f => Region::P33,
            0x20000..=0x2ffff => Region::Bt,
            0x1e000..=0x1e01f | 0x1e800..=0x1eb3f => Region::HwEq,
            0x14300..=0x14323 => Region::HwSrc,
            0x1eee240..=0x1eee24f => Region::Dbg,
            0x1eee250..=0x1eee3ff => Region::Guard,
            _ => Region::Unknown,
        }
    }

    #[test]
    fn region_by_table_matches_the_chain() {
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        for board in [Board::Fm1, Board::Smk37, Board::PocketAmp] {
            soc.board = board;
            for a in (0..0x60000).chain(0x0100_0000..0x0100_0100) {
                assert_eq!(soc.region(a), region_chain(&soc, a), "{a:#x} on {board:?}");
            }
        }
    }

    #[test]
    fn the_sfc_decrypts_below_the_plain_window() {
        // a package's app area (flash 0x4000..0x7000) and a flash file from a run before, with
        // blocks scrambled as an updater writes them (fwsc::unscramble's cipher, its own inverse)
        let key = 0x980f;
        let mut soc = Soc::new(64 * 1024, vec![0xff; 0x20000]);
        soc.xip_flash = true;
        soc.sfc_boot(key, 0x7000);
        let plain: Vec<u8> = (0..0x1000u32).map(|i| (i * 7 + 3) as u8).collect();
        let scrambled = |at: usize| -> Vec<u8> {
            let mut b = plain.clone();
            for blk in (0..b.len()).step_by(32) {
                fwsc::unmask(&mut b[blk..blk + 32], key ^ ((at + blk - XIP_FLASH_OFFSET) >> 2) as u16);
            }
            b
        };
        let mut image = soc.flash.mem.clone();
        image[0x5000..0x6000].copy_from_slice(&scrambled(0x5000));
        image[0x7000..0x8000].copy_from_slice(&scrambled(0x7000));
        image[0x9000..0x9004].copy_from_slice(&[0x12, 0x34, 0x56, 0x78]);
        soc.restore_flash(&image);
        assert_eq!(&soc.xip[0x1000..0x2000], &plain[..], "the app area: decrypted, as the loader leaves the SFC");
        assert_ne!(&soc.xip[0x3000..0x4000], &plain[..], "past the app area: as stored");
        assert_eq!(soc.read32(XIP_BASE + 0x5000), 0x7856_3412);
        // the firmware's own window, from flash 0x8000 (as Felucca's fm1_flash.h sets it)
        let con = soc.read8(0x40300);
        soc.write8(0x40300, con & !2);
        soc.write32(0x4030c, XIP_BASE + 0x8000 - XIP_FLASH_OFFSET as u32);
        soc.write32(0x40308, 0x07ff_ffff);
        let con = soc.read8(0x40300);
        soc.write8(0x40300, con | 2);
        assert_eq!(soc.read8(0x40300), 3, "decrypt (as the loader left it) and the plain window");
        assert_eq!(&soc.xip[0x3000..0x4000], &plain[..], "below the firmware's window: decrypted now");
        assert_eq!(&soc.xip[0x1000..0x2000], &plain[..]);
        assert_eq!(soc.read32(XIP_BASE + 0x5000), 0x7856_3412, "in the window: as stored");
        // a write below the window reaches XIP decrypted; in it, as stored
        soc.flash.mem[0x6000..0x7000].copy_from_slice(&scrambled(0x6000));
        soc.flash.changed = Some((0x6000, 0x7000));
        soc.sync_xip();
        assert_eq!(&soc.xip[0x2000..0x3000], &plain[..], "written below the plain window: decrypted");
        soc.flash.mem[0xa000..0xa004].copy_from_slice(&[1, 2, 3, 4]);
        soc.flash.changed = Some((0xa000, 0xa004));
        soc.sync_xip();
        assert_eq!(soc.read32(XIP_BASE + 0x6000), 0x0403_0201, "written in the plain window: as stored");
    }

    #[test]
    fn flash_writes_show_through_xip() {
        // a booted package's window (0x80000 bytes, flash 0x4000..0x84000): erasing the sector
        // at flash 0x74000 and programming two bytes there reads back through XIP 0x02070000,
        // as April OS's samples do
        let mut soc = Soc::new(1 << 16, vec![0xaa; 0x80000]);
        for cmd in [&[0x06][..], &[0x20, 0x07, 0x40, 0x00], &[0x06], &[0x02, 0x07, 0x40, 0x00, 0x12, 0x34]] {
            soc.write32(0x500c0, 0); // PD0 low: chip select
            for &b in cmd {
                soc.write32(spiflash::SPI0_BASE + 8, b as u32);
            }
            soc.write32(0x500c0, 1);
        }
        assert_eq!(soc.read32(0x0207_0000), 0xffff_3412);
        assert_eq!(soc.read32(0x0207_0ffc), 0xffff_ffff, "the rest of the sector erased");
        assert_eq!(soc.read32(0x0207_1000), 0xaaaa_aaaa, "the next sector as installed");
        assert_eq!(soc.flash.revision, 2, "erase and program persist even after XIP consumes changed");
        assert!(!soc.flash.busy());
    }

    #[test]
    fn a_restored_flash_shows_through_xip() {
        // the installed window (xip) holds 0xaa; the saved chip has new bytes at 0x74000 (in the
        // window) and 0xf0000 (past it): both reach the chip, the first also the window
        let mut soc = Soc::new(1 << 16, vec![0xaa; 0x80000]);
        soc.xip_flash = true;
        let mut image = soc.flash.mem.clone();
        image[0x74000..0x74004].copy_from_slice(&[0x46, 0x53, 0x4d, 0x36]);
        image[0xf0000] = 0x12;
        let rev = soc.flash.revision;
        soc.restore_flash(&image);
        assert_eq!(soc.flash.mem, image);
        assert_eq!(soc.read32(XIP_BASE + (0x74000 - XIP_FLASH_OFFSET) as u32), 0x364d_5346);
        assert_eq!(soc.read32(XIP_BASE + (0x75000 - XIP_FLASH_OFFSET) as u32), 0xaaaa_aaaa, "an unchanged sector keeps the installed bytes");
        assert_eq!(soc.flash.revision, rev.wrapping_add(2));
    }

    #[test]
    fn a_power_cut_stops_half_way_through_an_op() {
        // cut at op 2 (the page program): erased, two of the four bytes programmed, then nothing
        let mut soc = Soc::new(1 << 16, vec![0xaa; 0x80000]);
        soc.flash.cut_at = Some(2);
        for cmd in [&[0x06][..], &[0x20, 0x07, 0x40, 0x00], &[0x06], &[0x02, 0x07, 0x40, 0x00, 0x12, 0x34, 0x56, 0x78],
                    &[0x06], &[0x20, 0x07, 0x50, 0x00]] {
            soc.write32(0x500c0, 0);
            for &b in cmd {
                soc.write32(spiflash::SPI0_BASE + 8, b as u32);
            }
            soc.write32(0x500c0, 1);
        }
        assert_eq!(soc.read32(0x0207_0000), 0xffff_3412, "the first half of the page program");
        assert_eq!(soc.read32(0x0207_1000), 0xaaaa_aaaa, "the erase after the cut never happened");
        assert_eq!(soc.flash.ops, 3);
        assert!(soc.flash.cut());
    }

    #[test]
    fn pll0_reads_as_the_bootloader_left_it() {
        // felucca-bsp's audio driver: ALNK0 starts only under this clock (fm1_clock.h)
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        assert_eq!(soc.read32(0x119a0), 0x4540_0203);
        assert_eq!(soc.read32(0x119a4) & 0x07ff_ffff, 0x0750_3026);
        // still a plain register: what the firmware writes reads back
        soc.write32(0x119a0, 0x4540_0200);
        assert_eq!(soc.read32(0x119a0), 0x4540_0200);
    }

    #[test]
    fn the_pocket_amp_boots_at_its_stock_360_mhz_clock() {
        // the board's stock clock, and the bootloader's register setup a
        // firmware checks for it (FLIPSIDE's flip_hal_clock_check: all five)
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        assert_eq!(soc.periph.hz, 240_000_000, "an FM-1 until a board is wired");
        soc.set_board(Board::PocketAmp);
        assert_eq!(soc.periph.hz, 360_000_000);
        assert_eq!(soc.periph.cycle_of_ms(1000), 360_000_000, "a virtual second is a real one");
        assert_eq!(soc.read32(0x10014), 6, "CLK_SYS_CON: PLL1 * 2/3");
        assert_eq!(soc.read32(0x119a8), 0x0940_022b, "PLL1_CON0");
        assert_eq!(soc.read32(0x119ac), 0x0750_310c, "PLL1_CON1");
        assert_eq!(soc.read32(0x10008), 0x0001_0200, "HSB /2, LSB /3, core 1 held");
        assert!(soc.read32(0x1000c) & 0x100 != 0, "CLK_MUX_CON on the PLL mux");
        // a firmware's own clock writes are not seeded over, and a clock a
        // front end pinned does not follow the board
        soc.write32(0x10014, 2);
        soc.periph.cycles = 1;
        soc.set_board(Board::PocketAmp);
        assert_eq!(soc.read32(0x10014), 2);
        soc.clock_from_board = false;
        soc.periph.hz = 240_000_000;
        soc.set_board(Board::PocketAmp);
        assert_eq!(soc.periph.hz, 240_000_000, "a pinned clock stays");
    }

    /// A chip with IRQ 16 enabled in cpu0's bank and SPI1 at the LCD's BAUD.
    fn spi1_soc(board: Board) -> Soc {
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        soc.set_board(board);
        soc.periph.icfg[(periph::IRQ_SPI1 >> 3) as usize] |= 1 << ((periph::IRQ_SPI1 & 7) * 4);
        soc.write32(0x11d04, 3);
        soc
    }

    #[test]
    fn spi1_interrupt_comes_after_the_bytes_time_on_the_wire() {
        let mut soc = spi1_soc(Board::Fm1);
        soc.write32(0x11d00, 0xa021);
        soc.write32(0x11d0c, RAM_BASE);
        soc.write32(0x11d10, 0x800);
        soc.advance(1_000);
        assert_eq!(soc.periph.pending_irq(), None, "still on the wire");
        soc.advance(1_000_000);
        assert_eq!(soc.periph.pending_irq().map(|(n, _)| n), Some(periph::IRQ_SPI1));
    }

    #[test]
    fn spi1_con_clears_its_interrupt_enable() {
        let mut soc = spi1_soc(Board::Fm1);
        soc.write32(0x11d00, 0xe021);
        assert_ne!(soc.read32(0x11d00) & 0x2000, 0);
        soc.write32(0x11d00, 0xc021);
        assert_eq!(soc.read32(0x11d00) & 0x2000, 0);
    }

    #[test]
    fn spi1_interrupt_disabled_before_it_is_due_never_comes() {
        // the stock LCD driver (FM-1 V16) after a held key: a DMA started with the interrupt
        // enabled, then acknowledged with the interrupt disabled before its bytes are out
        let mut soc = spi1_soc(Board::Fm1);
        soc.write32(0x11d00, 0xe021);
        soc.write32(0x11d0c, RAM_BASE);
        soc.write32(0x11d10, 0x800);
        soc.write32(0x11d00, 0xc021);
        soc.advance(1_000_000);
        assert_eq!(soc.periph.pending_irq(), None);
    }

    #[test]
    fn usb_frame_and_bus_reset_interrupts_are_acknowledged_independently() {
        const CON0: u32 = usb::USB_LO;
        const CON1: u32 = CON0 + 4;
        const ON: u32 = 0x0005;
        const SOFIE: u32 = 1 << 10;
        const SIEIE: u32 = 1 << 11;
        const CLR_SOF_PND: u32 = 1 << 12;
        const SOF_PND: u32 = 1 << 13;
        const SIE_PND: u32 = 1 << 14;

        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        for irq in [periph::IRQ_USB_SOF, periph::IRQ_USB_CTRL] {
            soc.periph.icfg[(irq >> 3) as usize] |= 1 << ((irq & 7) * 4);
        }
        soc.usb_plug();
        let frame = soc.periph.usb_period;
        soc.write32(usb::USB_IO_CON0, 0x40);
        soc.write32(CON0, ON | SOFIE);
        soc.advance(frame);
        assert_eq!(soc.pending_irq(), Some((periph::IRQ_USB_SOF, 0)));
        soc.write32(CON0, ON | CLR_SOF_PND);
        assert_eq!(soc.read32(CON0) & SOF_PND, 0);
        assert_eq!(soc.pending_irq(), None);

        for _ in 0..100 {
            soc.advance(frame);
        }
        soc.write32(CON0, ON | SIEIE);
        assert_eq!(soc.pending_irq(), None, "reset is masked in the SIE");
        soc.write32(CON1, 0x0b04); // INTRUSBE: enable reset
        assert_ne!(soc.read32(CON0) & SIE_PND, 0);
        assert_eq!(soc.pending_irq(), Some((periph::IRQ_USB_CTRL, 0)));
        soc.write32(CON1, 0x4600); // INTRUSB: read and acknowledge reset
        assert_eq!(soc.pending_irq(), None);
        assert_eq!(soc.read32(CON0) & SIE_PND, 0);
        assert_ne!(soc.read32(CON0) & SOF_PND, 0);
    }

    #[test]
    fn fm1_lcd_timing_is_the_socs_own() {
        // `Soc::lcd_timed`, per machine (no process-wide switch): the FM-1's LCD DMA is busy for
        // its time on the wire only with it; without, done at once (polls finish)
        for timed in [false, true, false] {
            let mut soc = spi1_soc(Board::Fm1);
            soc.lcd_timed = Some(timed);
            soc.write32(0x11d00, 0x0021);
            soc.write32(0x11d0c, RAM_BASE);
            soc.write32(0x11d10, 0x800);
            assert_eq!(soc.read32(0x11d00) & 0x8000 == 0, timed, "timed {timed}");
            assert_eq!(soc.pure_read(0x11d00), !timed);
            soc.advance(1_000_000);
            assert_ne!(soc.read32(0x11d00) & 0x8000, 0, "done once the bytes are out");
        }
    }

    #[test]
    fn pocketamp_lcd_dma_is_timed_by_default() {
        // the Pocket AMP's redraw is DMA-bound on hardware: instant
        // transfers let FLIPSIDE complete 1215 window frames in the
        // 3.4 s panel scenario, timed ones 93 (stock 121 -> 114).
        // FM1_LCD_INSTANT (Some(false)) still forces the old model.
        for (board, timed) in [(Board::PocketAmp, true), (Board::Smk37, true), (Board::Fm1, false)] {
            let mut soc = spi1_soc(board);
            assert_eq!(soc.lcd_timed_now(), timed, "{board:?} default");
            soc.write32(0x11d00, 0x0021);
            soc.write32(0x11d0c, RAM_BASE);
            soc.write32(0x11d10, 0x800);
            assert_eq!(soc.read32(0x11d00) & 0x8000 == 0, timed, "{board:?} busy");
        }
        let mut soc = spi1_soc(Board::PocketAmp);
        soc.lcd_timed = Some(false);
        soc.write32(0x11d00, 0x0021);
        soc.write32(0x11d0c, RAM_BASE);
        soc.write32(0x11d10, 0x800);
        assert_ne!(soc.read32(0x11d00) & 0x8000, 0, "instant override: done at once");
    }

    #[test]
    fn hw_unit_jobs_take_their_cycles_on_the_strict_clock() {
        // FM1_STRICT's clock counts eighths of a cycle (`Periph::cycle_ticks`): a HW DSP job takes
        // its cycles there too, 8 x the ticks
        let done_after = |scale: u64| {
            let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
            soc.periph.cycle_ticks = scale;
            let d = RAM_BASE + 0x100;
            soc.write32(d, (64 << 16) | 2); // a 64-point real FFT
            soc.write32(d + 4, RAM_BASE + 0x1000);
            soc.write32(d + 8, RAM_BASE + 0x2000);
            soc.write32(0x1ee0404, d);
            soc.write32(0x1ee0400, (1 << 8) | (1 << 6) | 1);
            let t0 = soc.periph.cycles;
            while soc.read32(0x1ee0400) & 0x80 == 0 {
                soc.periph.cycles += 1;
            }
            soc.periph.cycles - t0
        };
        let (one, eight) = (done_after(1), done_after(8));
        assert!(one > 1);
        assert!((8 * one - 7..=8 * one).contains(&eight), "{one} cycles, {eight} ticks");
    }

    #[test]
    fn smk37_spi1_done_bit_is_busy_after_a_read_modify_write() {
        // a driver that acknowledges with CON |= bit 14 writes back the done bit it read
        let mut soc = spi1_soc(Board::Smk37);
        soc.write32(0x11d08, 0x2c);
        soc.advance(1_000);
        let con = soc.read32(0x11d00);
        soc.write32(0x11d00, con | 0x4000);
        soc.write32(0x11d0c, RAM_BASE);
        soc.write32(0x11d10, 0x800);
        assert_eq!(soc.read32(0x11d00) & 0x8000, 0, "the DMA is still on the wire");
    }

    #[test]
    fn a_word_over_the_end_of_a_ram_moves_the_bytes_that_are_there() {
        // an unaligned load or store over the last 1-3 bytes of the RAM, the overlay and the SRAM
        // banks: the bytes inside, 0 read for the rest (as bytes past them read), nothing stored
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        for (base, len) in [(RAM_BASE, 1u32 << 16), (OVL_BASE, 512 * 1024), (SRAM2_BASE, 256 * 1024)] {
            let end = base + len;
            soc.write32(end - 4, 0x4433_2211);
            for k in 1..4 {
                assert_eq!(soc.read32(end - 4 + k), 0x4433_2211 >> (8 * k), "{base:#x}: {k} past the last word");
            }
            soc.write32(end - 2, 0xddcc_bbaa);
            assert_eq!(soc.read32(end - 4), 0xbbaa_2211, "{base:#x}: the two bytes inside stored");
            soc.write32(end - 1, 0x77);
            assert_eq!(soc.read32(end - 4), 0x77aa_2211);
            assert_eq!(soc.read32(end), 0, "{base:#x}: nothing past it");
        }
    }

    #[test]
    fn the_bytes_below_a_memory_are_not_its_first() {
        // the 4 bytes below RAM and below XIP, at every width and aligned or not: nothing answers
        // (0 read, a store changes nothing), where their offsets from the base, 0xFFFFFFFC.., plus
        // the access's bytes come to 0..3 in 32 bits
        let mut soc = Soc::new(1 << 16, vec![0x5a; 0x1000]);
        soc.write32(RAM_BASE, 0x1122_3344);
        for strict in [false, true] {
            soc.strict_align = strict;
            for base in [RAM_BASE, XIP_BASE] {
                for a in base - 4..base {
                    assert_eq!((soc.read32(a), soc.read16(a), soc.read8(a), soc.fetch32(a)), (0, 0, 0, 0), "{a:#x}");
                    soc.write32(a, !0);
                    soc.write16(a, !0);
                    soc.write8(a, !0);
                }
            }
            assert_eq!((soc.read32(RAM_BASE), soc.read32(XIP_BASE)), (0x1122_3344, 0x5a5a_5a5a));
            assert_eq!(soc.emu_cause, 0, "none of them a misaligned RAM access");
        }
        // (the first and last words of each still are theirs)
        soc.write32(RAM_BASE + (1 << 16) - 4, 0x5566_7788);
        assert_eq!((soc.read32(RAM_BASE + (1 << 16) - 4), soc.fetch32(RAM_BASE)), (0x5566_7788, 0x1122_3344));
        assert_eq!((soc.read32(XIP_BASE + 0xffc), soc.read16(XIP_BASE + 0xffe)), (0x5a5a_5a5a, 0x5a5a));
    }

    #[test]
    fn the_console_keeps_its_first_mebibyte() {
        let mut soc = Soc::new(1 << 16, vec![0; 0x1000]);
        for i in 0..(CONSOLE_MAX as u32 / 4 + 1000) {
            soc.write32(0x1eee244, i);
        }
        assert_eq!(soc.console.len(), CONSOLE_MAX);
        assert_eq!((&soc.console[..8], &soc.console[CONSOLE_MAX - 4..]), (&[0u8, 0, 0, 0, 1, 0, 0, 0][..], &(CONSOLE_MAX as u32 / 4 - 1).to_le_bytes()[..]));
    }
}

impl hwdsp::Mem for Soc {
    fn rd(&mut self, a: u32) -> u32 {
        self.read32(a)
    }
    fn wr(&mut self, a: u32, v: u32) {
        self.write32(a, v)
    }
}

impl usb::Dma for Soc {
    fn dma_read8(&mut self, addr: u32) -> u8 {
        self.read8(addr)
    }
    fn dma_write8(&mut self, addr: u32, v: u8) {
        self.write8(addr, v)
    }
}
