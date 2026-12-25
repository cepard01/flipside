//! fm1-emu: run an FM-1 firmware image in the emulated SoC.
//!
//! Usage:
//!   fm1-emu --bin app.bin [--flash decrypted.bin] [--entry 0x02000000] [--steps N] [--trace K] [--quiet]
//!   fm1-emu ... --flaky-core1 1e-6 [--seed 7]   # core 1 misreads RAM now and then (fm1_soc::flaky)
//!
//! Loads the image at the XIP base (0x02000000), boots from `--entry` and
//! reports: instructions retired, per-class histogram, unknown-class halts
//! and the unknown-MMIO bring-up list.

use std::collections::HashMap;
use std::process::ExitCode;

use fm1_core::{Bus, CoreError, Cpu};
use fm1_soc::{machine, Soc, XIP_BASE, RAM_BASE};

mod buildinfo;

const DEFAULT_RAM: usize = 1024 * 1024;
/// RAM runs from RAM_BASE up to the XIP window: more would cover the code with RAM
const MAX_RAM: usize = (XIP_BASE - RAM_BASE) as usize;
/// The largest firmware/flash/bank file read whole: real packages and
/// images are ~1 MiB, so this only stops a wrong path (a disk image,
/// a log) from being loaded into memory as firmware.
const MAX_FILE: u64 = 16 * 1024 * 1024;

/// Read a firmware-side file, refusing one past `MAX_FILE`.
fn read_capped(path: &str) -> Result<Vec<u8>, String> {
    let len = std::fs::metadata(path).map_err(|e| e.to_string())?.len();
    if len > MAX_FILE {
        return Err(format!("{path} is {len} bytes, more than the {MAX_FILE} a firmware file can be"));
    }
    std::fs::read(path).map_err(|e| e.to_string())
}

const USAGE: &str = "usage: fm1-emu --bin APP.bin | --fwsc FIRMWARE.fwsc [options]
run:   [--flash DECRYPTED.bin] [--raw-flash CHIP.bin] [--syx BANK.syx] [--entry 0x02000000]
       [--steps N (5000000)] [--ms MS] [--ram BYTES (1048576, at most 4194304)] [--quiet]
       [--flaky-core1 RATE [--seed N]] [--cpu1-survives (a fault on core 1 stops it alone; cpu0 goes on)]
       [--fast (block runner: JIT + idle skipping; debug aids keep the reference loop)] [--board pocketamp|fm1|smk37]
       [--clock-mhz N (alias --mhz; the CPU clock; default: the board's stock clock -- 360 pocketamp, 240 fm1/smk37.
               Timers/ALNK/LCD derive real time from it, so --ms/--keys/--snap stay real milliseconds)] [--flash-chip p25q80|uc25hq80 (the FM-1's flash part: the stock Puya, or the newer units')]
       [--usb (a cable to a host: the SIE answers, the host resets and enumerates the device
               -- device/configuration/string descriptors, SET_ADDRESS, SET_CONFIGURATION --
               and the report ends with the captured descriptors in hex; without it the SIE
               stays silent, as on a unit with no cable, and Pocket AMP charging reads off)]
       [--usb-data (implies --usb; after SET_CONFIGURATION exercise the class data paths:
               MIDI bulk note on/off + IN polls, audio iso IN recording + iso OUT playback,
               interrupt IN polls; interfaces/endpoints and ACK/NAK/STALL counters reported)]
       [--usb-midi 'T:903c64,T:803c00' (timed USB-MIDI messages from the host; implies --usb)]
       [--usb-editor (implies --usb; the editor surface: standard requests, alt switching,
               endpoint halt, SysEx identity + fragmented SysEx, SET_CONFIGURATION 0 and back;
               every outcome reported, a stall is the firmware's answer)]
       [--usb-bus 'T:suspend,T:resume,T:reset' (scripted host bus actions; implies --usb)]
input: [--keys 'T[-T2]:PLAY,T:n7,T:k12,T:enc0:+3,T:pot:512,T:midi:903c64,T:PA3:bounce'] (times in ms; :bounce = contact-bounce train on press+release;
        the SMK-37's buttons by their printed names too: T:PATCH, T:SEQPLAY)
       [--ble-peer 'T:connect,T:midi:903c64,T:rx:HEX,T:mtu:100,T:gatt:HEX,T:disconnect'] (a virtual BLE peer:
        scripted connection + RX packets raising IRQ 29; register semantics UNVERIFIED,
        see fm1_soc::ble; actions before advertising-ready are deferred until it opens)
out:   [--wav OUT.wav] [--flash-out CHIP.bin] [--snap MS,MS (work/lcd_MS.bmp)] [--dump ADDR N (N words at the end)]
debug: [--trace K (the first K instructions)]
       [--break-pc ADDR (registers at each hit)] [--watch ADDR (each change of a word)]
tools: --list IMAGE START END | --describe OBJDUMP | --check-decode FILE | --sem-run FILE
       | --exec-check OBJDUMP IMAGE | --coverage | --version | --help
(addresses in hex)
env:   FM1_BREAK_MAX=N (8)        stop reporting --break-pc after N hits
       FM1_BREAK_PCS=ADDR,ADDR    more breakpoints
       FM1_TRACE_RANGE=FROM:TO    trace every instruction from step FROM to TO
       FM1_HIST_TOP=N (12)        lines of the class histogram
       FM1_LIST_END=ADDR:LEN,...  list memory as it is after the run
       FM1_IRQ_TRACE, FM1_DUAL_TRACE, FM1_FLASH_TRACE, FM1_LCD_TRACE, FM1_AUDIO_TRACE,
       FM1_GPIO_TRACE, FM1_BLE_TRACE, FM1_RESET_TRACE, FM1_TRACE  logs
       FM1_FLASH_CUT=N        cut the power at the Nth flash erase/program op (fault injection)
       FM1_ADC_QUIET          SARADC reads without their count of noise (steady pressure)
       FM1_NO_LOOPSKIP        polling loops run round by round (byte-identical, slower)
       FM1_STRICT             strict bus timing/fetch costs; FM1_STRICT_LOG lists misaligned accesses
       FM1_FWSC_XIP=FILE          save a package's XIP window; FM1_FWSC_DIR lists its directory
       FM1_NO_BLOCKS              --fast still steps every instruction (the reference loop)
       FM1_NO_JIT                 --fast without the JIT (block interpreter + idle skipping)
       FM1_SUPERVISOR_START       start in supervisor mode (the old single stack)
       FM1_NO_RAM_BLOCKS          RAM code a step at a time (the reference)
       FM1_USB_TRACE              --usb: the host's transactions and each descriptor served
       FM1_USB_SIE_NS=N           --usb: each SIE register access takes N ns (default 1000)
       FM1_LCD_TIMED              the LCD's transfers take their time at the SPI clock, as on an FM-1
                                  (also with FM1_STRICT; FM1_LCD_INSTANT turns it off; default: at once)
a bare-metal program ends its run by jumping outside every code region: a halt, exit status 1
(else it runs to --steps: 0)";
const DEFAULT_STEPS: u64 = 5_000_000;

/// Flash offset of `app.bin` inside the JLFS app area. The XIP window maps flash 0x4000 at
/// 0x02000000, so app.bin runs from 0x02000120 like Felucca's (2026-10-10: the earlier
/// "flash - 0x4120" mapping put every absolute pointer 0x120 off: task entries, the cpu1
/// stub at 0x020001B8 and the `.data` copy all landed mid-instruction). `--flash` maps the
/// whole decrypted flash image from 0x4000 so reads past app.bin see what the hardware sees.
const APP_FLASH_OFFSET: usize = 0x4120;
use fm1_soc::XIP_FLASH_OFFSET;

struct Args {
    bin: String,
    flash: Option<String>,
    /// The flash as stored on the chip (app area encrypted): what SPI0 reads return. The XIP
    /// window keeps the decrypted `--flash` image (the SFC decrypts on the fly).
    raw_flash: Option<String>,
    /// M-VAVE's stock firmware straight from its update package (.fwsc): XIP window, flash
    /// chip and boot parameters from it (fm1_soc::stock_from_package)
    fwsc: Option<String>,
    /// a DX7 32-voice bank (.syx) for the stock firmware's patch slots 1-32
    syx: Option<String>,
    entry: u32,
    steps: u64,
    trace: Option<u64>,
    quiet: bool,
    ram: usize,
    /// print every change of this RAM word (pc, old -> new)
    watch: Option<u32>,
    /// print the registers each time execution reaches this pc (first 8 hits)
    break_pc: Option<u32>,
    /// dump `n` words of memory at `addr` when the run ends
    dump: Option<(u32, u32)>,
    /// run for this many emulated milliseconds (real ms at the CPU clock, 1 insn/cycle)
    ms: Option<u64>,
    /// `--clock-mhz N`: pin the CPU clock (default: the board's stock clock)
    clock_mhz: Option<u64>,
    /// write the I2S output (44.1 kHz stereo 16-bit) here
    wav: Option<String>,
    /// front-panel script: `t[-t2]:PLAY`, `t:n7`, `t:k12`, `t:enc0:+3`,
    /// `t:SELECT:-1`, `t:pot:512`, `t:midi:903c64` (times in ms; a key without t2 is held 150 ms)
    keys: Vec<String>,
    /// save the LCD at these times (ms) as work/lcd_<ms>.bmp
    snap: Vec<u64>,
    /// a flaky core 1 (fm1_soc::flaky): the chance that one of its RAM loads misreads
    flaky_core1: Option<f64>,
    /// `--cpu1-survives`: a fault on core 1 stops that core alone, cpu0 goes on (`Soc::cpu1_survives`)
    cpu1_survives: bool,
    /// `--flash-chip NAME`: the FM-1's flash part (`fm1_soc::FlashPart`)
    flash_part: fm1_soc::FlashPart,
    /// the flaky core's generator seed (the same seed, the same misreads; default 1)
    seed: Option<u64>,
    /// `--board pocketamp|fm1|smk37`: panel wiring for a bare `--bin` image
    /// (a `.fwsc` package carries its own board identity)
    board: Option<fm1_soc::Board>,
    /// `--fast`: the block runner (JIT + idle skipping), no per-instruction bookkeeping
    fast: bool,
    /// `--flash-out FILE`: dump the NOR chip image when the run ends
    flash_out: Option<String>,
    /// `--usb`: a cable to a host (fm1_soc::usb): enumeration runs headless and
    /// the captured descriptors are reported at the end
    usb: bool,
    /// `--ble-peer`: timed virtual BLE peer actions (fm1_soc::ble::PeerAction)
    ble_peer: Vec<String>,
    /// `--usb-data`: class data probe after enumeration (fm1_soc::usb)
    usb_data: bool,
    /// `--usb-midi`: timed host->device USB-MIDI messages, hex
    usb_midi: Vec<String>,
    /// `--usb-editor`: editor-surface probe after enumeration
    usb_editor: bool,
    /// `--usb-bus`: timed host bus actions (suspend/resume/reset)
    usb_bus: Vec<String>,
}

fn main() -> ExitCode {
    if std::env::args().any(|a| a == "--version" || a == "-V") {
        println!("{}", buildinfo::version("fm1-emu"));
        if let Some(w) = buildinfo::stale() {
            println!("warning: {w}");
        }
        return ExitCode::SUCCESS;
    }
    if std::env::args().any(|a| a == "--help" || a == "-h") {
        println!("{USAGE}");
        return ExitCode::SUCCESS;
    }
    if std::env::args().any(|a| a == "--coverage") {
        return coverage_report();
    }
    // `--describe OBJDUMP`: for every instruction listed (address, then its bytes), the micro-op
    // the emulator decodes it into (fm1_core::describe), as `addr|text` lines
    if let Some(i) = std::env::args().position(|a| a == "--describe") {
        let path = std::env::args().nth(i + 1).unwrap_or_default();
        let Ok(text) = std::fs::read_to_string(&path) else {
            eprintln!("cannot read {path}");
            return ExitCode::FAILURE;
        };
        for line in text.lines() {
            let Some((addr, rest)) = line.trim_start().split_once(':') else { continue };
            let Ok(pc) = u32::from_str_radix(addr.trim(), 16) else { continue };
            let bytes: Vec<u8> = rest.split('\t').next().unwrap_or("").split_whitespace()
                .map_while(|b| u8::from_str_radix(b, 16).ok()).collect();
            if bytes.is_empty() {
                continue;
            }
            let mut win = 0u64;
            for (k, b) in bytes.iter().take(6).enumerate() {
                win |= (*b as u64) << (8 * k);
            }
            if let Some(d) = fm1_core::describe(win, pc) {
                println!("{pc:x}|{d}");
            }
        }
        return ExitCode::SUCCESS;
    }
    // `--check-decode FILE`: for every line of hex bytes (an instruction, then what follows it),
    // what the emulator makes of it: `line|len|class|status`, status `ok`, `unsupported` (decoded,
    // no semantics), `undecoded` or the core's error, from one step on a scratch machine
    // (tools/fuzz_decode.py feeds it instructions and compares with the vendor disassembler)
    if let Some(i) = std::env::args().position(|a| a == "--check-decode") {
        let path = std::env::args().nth(i + 1).unwrap_or_default();
        let Ok(text) = std::fs::read_to_string(&path) else {
            eprintln!("cannot read {path}");
            return ExitCode::FAILURE;
        };
        for (n, line) in text.lines().enumerate() {
            let hex = line.trim();
            let bytes: Vec<u8> = hex_bytes_capped(hex, 64).unwrap_or_default();
            let mut win = 0u64;
            for (k, b) in bytes.iter().take(8).enumerate() {
                win |= (*b as u64) << (8 * k);
            }
            let Some((len, name)) = fm1_core::decode_info(win, XIP_BASE) else {
                println!("{n}|0|-|undecoded");
                continue;
            };
            let mut image = bytes.clone();
            image.resize(64, 0);
            let mut soc = Soc::new(64 * 1024, image);
            let mut cpu = Cpu::new(XIP_BASE);
            cpu.sp = RAM_BASE + 0x8000;
            for r in cpu.regs.iter_mut() {
                *r = RAM_BASE + 0x1000;
            }
            let status = match cpu.step(&mut soc) {
                Ok(()) => "ok".to_string(),
                Err(CoreError::Unsupported { .. }) | Err(CoreError::MissingSlot { .. }) => "unsupported".to_string(),
                Err(e) => format!("{e:?}").replace('|', "/"),
            };
            println!("{n}|{len}|{name}|{status}");
        }
        return ExitCode::SUCCESS;
    }
    // `--sem-run FILE`: lines `HEX R0 .. R15 C` (an instruction, then the registers and the carry,
    // hex): run the instruction once (a dual-issue head with a nop after it) and print
    // `R0 .. R15 C` afterwards, or `err ...` (tools/sem_check.py compares this with the vendor
    // disassembler's text)
    if let Some(i) = std::env::args().position(|a| a == "--sem-run") {
        let path = std::env::args().nth(i + 1).unwrap_or_default();
        let Ok(text) = std::fs::read_to_string(&path) else {
            eprintln!("cannot read {path}");
            return ExitCode::FAILURE;
        };
        for line in text.lines() {
            let f: Vec<&str> = line.split_whitespace().collect();
            if f.len() != 18 {
                println!("err input");
                continue;
            }
            let mut image: Vec<u8> = hex_bytes_capped(f[0], 64).unwrap_or_default();
            image.resize(64, 0);
            let mut soc = Soc::new(64 * 1024, image);
            let mut cpu = Cpu::new(XIP_BASE);
            cpu.sp = RAM_BASE + 0x8000;
            for (k, r) in cpu.regs.iter_mut().enumerate() {
                *r = u32::from_str_radix(f[1 + k], 16).unwrap_or(0);
            }
            cpu.flags = if f[17] == "1" { fm1_core::F_C } else { 0 };
            let mut r = cpu.step(&mut soc);
            if r.is_ok() && cpu.pair_pending.is_some() {
                r = cpu.step(&mut soc);
            }
            match r {
                Ok(()) => println!("{} {}", cpu.regs.iter().map(|v| format!("{v:x}")).collect::<Vec<_>>().join(" "),
                                   (cpu.flags & fm1_core::F_C != 0) as u8),
                Err(e) => println!("err {}", format!("{e:?}").split_whitespace().next().unwrap_or("")),
            }
        }
        return ExitCode::SUCCESS;
    }
    // `--list IMAGE START END`: a linear listing with the emulator's own decoder (it knows the
    // FPU and the float compares objdump cannot print): address, bytes, syntax, slot values,
    // and the micro-op the core runs
    if let Some(i) = std::env::args().position(|a| a == "--list") {
        let a: Vec<String> = std::env::args().skip(i + 1).take(3).collect();
        let num = |s: &str| u32::from_str_radix(s.trim_start_matches("0x"), 16).ok();
        let (Some(image), Some(start), Some(end)) = (a.first().and_then(|p| std::fs::read(p).ok()),
            a.get(1).and_then(|s| num(s)), a.get(2).and_then(|s| num(s))) else {
            eprintln!("usage: fm1-emu --list IMAGE START END (hex)");
            return ExitCode::FAILURE;
        };
        let mut pc = start;
        while pc < end {
            let o = (pc - XIP_BASE) as usize;
            let mut win = 0u64;
            for k in 0..6 {
                win |= (*image.get(o + k).unwrap_or(&0) as u64) << (8 * k);
            }
            match fm1_isa::decode_win(win, pc) {
                Ok(insn) => {
                    let n = insn.entry.len as usize;
                    let bytes: Vec<String> = (0..n).map(|k| format!("{:02x}", (win >> (8 * k)) & 0xff)).collect();
                    let vals: Vec<String> = insn.entry.slots.iter().map(|sl| sl.value(win).to_string()).collect();
                    let d = fm1_core::describe(win, pc).unwrap_or_default();
                    println!("{pc:08x}  {:<18} {:<34} [{}]  {d}", bytes.join(" "), insn.entry.syntax, vals.join(", "));
                    pc += n as u32;
                }
                Err(_) => {
                    println!("{pc:08x}  {:02x} {:02x}               ?", win & 0xff, (win >> 8) & 0xff);
                    pc += 2;
                }
            }
        }
        return ExitCode::SUCCESS;
    }
    // `--exec-check OBJDUMP IMAGE`: execute every instruction the listing shows once, on a sandbox
    // CPU (registers pointing into RAM) over IMAGE mapped at XIP, and report the classes the core
    // cannot execute (Unsupported / MissingSlot), grouped by class, with an example each
    if let Some(i) = std::env::args().position(|a| a == "--exec-check") {
        let path = std::env::args().nth(i + 1).unwrap_or_default();
        let bin = std::env::args().nth(i + 2).unwrap_or_default();
        let (Ok(text), Ok(image)) = (std::fs::read_to_string(&path), std::fs::read(&bin)) else {
            eprintln!("usage: fm1-emu --exec-check OBJDUMP IMAGE");
            return ExitCode::FAILURE;
        };
        let mut soc = Soc::new(1 << 20, image);
        let mut cpu = Cpu::new(0);
        let mut bad: Vec<(&'static str, u32, String, u32)> = Vec::new();
        let (mut tried, mut panics) = (0u32, 0u32);
        for line in text.lines() {
            let Some((addr, rest)) = line.trim_start().split_once(':') else { continue };
            let Ok(pc) = u32::from_str_radix(addr.trim(), 16) else { continue };
            let mut parts = rest.split('\t').filter(|p| !p.trim().is_empty());
            let bytes = parts.next().unwrap_or("");
            let asm = parts.next().unwrap_or("").trim().to_string();
            if bytes.split_whitespace().count() == 0 || asm.contains("unknown") {
                continue;
            }
            tried += 1;
            cpu.pc = pc;
            cpu.regs = [0x01c4_0000; 16];
            cpu.sp = 0x01c8_0000;
            cpu.rets = 0x01c4_0000;
            cpu.rep_reg = None;
            cpu.rep_count = 0;
            cpu.pred_skips.clear();
            cpu.pair_pending = None;
            let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| cpu.step(&mut soc)));
            match r {
                Ok(Err(CoreError::Unsupported { name, .. })) | Ok(Err(CoreError::MissingSlot { name, .. })) => {
                    match bad.iter_mut().find(|b| b.0 == name) {
                        Some(b) => b.3 += 1,
                        None => bad.push((name, pc, asm, 1)),
                    }
                }
                Err(_) => {
                    panics += 1;
                    cpu = Cpu::new(0);
                }
                _ => {}
            }
        }
        bad.sort_by_key(|b| std::cmp::Reverse(b.3));
        for (name, pc, asm, n) in &bad {
            println!("{n:6}  {name:32} {pc:#010x}  {asm}");
        }
        println!("{tried} instructions executed, {} classes unsupported ({} instructions), {panics} panics",
            bad.len(), bad.iter().map(|b| b.3).sum::<u32>());
        return ExitCode::SUCCESS;
    }
    let mut args = match parse_args() {
        Ok(a) => a,
        Err(e) => {
            eprintln!("error: {e}\n{USAGE}");
            return ExitCode::from(2);
        }
    };
    if args.seed.is_some() && args.flaky_core1.is_none() {
        eprintln!("error: --seed needs --flaky-core1 (it seeds its misreads)");
        return ExitCode::from(2);
    }
    if args.ram > MAX_RAM {
        eprintln!("error: --ram {} is more than the {MAX_RAM} bytes between {RAM_BASE:#010x} and the code at {XIP_BASE:#010x}", args.ram);
        return ExitCode::from(2);
    }

    let mut flash_image: Option<Vec<u8>> = None;
    let mut stock: Option<fm1_soc::Stock> = None;
    // a file the run was asked for could not be written: said on stderr, and the exit status is 1
    let mut failed = false;
    if let Some(path) = &args.fwsc {
        let syx = match args.syx.as_ref().map(|p| read_capped(p)).transpose() {
            Ok(s) => s,
            Err(e) => {
                eprintln!("error: cannot read the --syx bank: {e}");
                return ExitCode::FAILURE;
            }
        };
        match read_capped(path).and_then(|p| fm1_soc::stock_from_package(&p, syx.as_deref())) {
            Ok(st) => {
                // FM1_FWSC_XIP=file: save the XIP window (the app area unscrambled) for a disassembler
                if let Ok(out) = std::env::var("FM1_FWSC_XIP") {
                    match std::fs::write(&out, &st.xip) {
                        Ok(()) => println!("XIP window ({} bytes from 0x02000000, {}) -> {out}", st.xip.len(), st.identity),
                        Err(e) => {
                            eprintln!("error: cannot write {out}: {e}");
                            failed = true;
                        }
                    }
                }
                if std::env::var_os("FM1_FWSC_DIR").is_some() {
                    if let Ok(u) = read_capped(path).and_then(|p| fm1_soc::fwsc::unpack(&p)) {
                        println!("app area at {:#x}, {} bytes visible through XIP", u.area, u.xip.len());
                        for h in &u.dir {
                            println!("  {:16} offset {:#08x} size {:#08x} flags {:#04x}", h.name, h.offset, h.size, h.flags);
                        }
                    }
                }
                args.bin = path.clone();
                args.entry = st.entry;
                stock = Some(st);
            }
            Err(e) => {
                eprintln!("error: {path}: {e}");
                return ExitCode::FAILURE;
            }
        }
    }
    let read = if let Some(st) = &stock { Ok(st.xip.clone()) } else { read_capped(&args.bin) };
    let mut image = match read {
        Ok(b) => b,
        Err(e) => {
            eprintln!("error: cannot read {}: {e}", args.bin);
            return ExitCode::FAILURE;
        }
    };
    if let Some(flash) = &args.flash {
        match read_capped(flash) {
            Ok(f) if f.len() > APP_FLASH_OFFSET && f[APP_FLASH_OFFSET..].starts_with(&image) => {
                image = f[XIP_FLASH_OFFSET..].to_vec();
                flash_image = Some(f);
                if args.entry == XIP_BASE {
                    args.entry = XIP_BASE + (APP_FLASH_OFFSET - XIP_FLASH_OFFSET) as u32;
                }
            }
            Ok(_) => {
                eprintln!("error: {flash} does not contain {} at {APP_FLASH_OFFSET:#x}", args.bin);
                return ExitCode::FAILURE;
            }
            Err(e) => {
                eprintln!("error: cannot read {flash}: {e}");
                return ExitCode::FAILURE;
            }
        }
    }
    // pad the XIP window so sparse reads-return-0 behaviour is explicit
    image.resize(image.len().max(1) , 0);

    let raw_flash = match args.raw_flash.as_ref().map(|path| read_capped(path).map_err(|e| (path, e))).transpose() {
        Ok(raw) => raw,
        Err((path, e)) => {
            eprintln!("error: cannot read {path}: {e}");
            return ExitCode::FAILURE;
        }
    };
    // `--fast` runs the block runner (`machine::Machine::run`: micro-op blocks, the JIT
    // unless FM1_NO_JIT, idle/loop skipping, core 1 in slices) instead of stepping every
    // instruction of both cores here: the stock boot is mostly idle/testset polling, and
    // stepping it took ~40x real time. The per-instruction debug aids keep the reference
    // loop below, as does FM1_NO_BLOCKS (the exact-stepping escape hatch).
    let blocks = args.fast
        && args.trace.is_none()
        && args.break_pc.is_none()
        && args.watch.is_none()
        && ["FM1_TRACE_RANGE", "FM1_BREAK_PCS", "FM1_IRQ_TRACE", "FM1_TRACE", "FM1_NO_BLOCKS"]
            .iter()
            .all(|k| std::env::var_os(k).is_none());
    let opts = machine::Options {
        // the board's stock clock unless pinned: a Pocket AMP package (or
        // --board pocketamp) runs at 360 MHz, an FM-1 at the nominal 240
        mhz: args.clock_mhz,
        ram_size: args.ram,
        // (the reference loop steps every instruction, to be traced: none is skipped,
        // none compiled; the block runner skips idle time and compiles hot blocks)
        skip_idle: blocks,
        jit: blocks && std::env::var_os("FM1_NO_JIT").is_none(),
        // the SPL hands cpu0 over in user mode: crt0s set `sp` and then a different `ssp`
        // (the stock app's two stacks, Felucca's _ustack/_sstack); cpu1 starts in supervisor mode
        // (the stock stub leaves it with `rti`). FM1_SUPERVISOR_START: the old single stack.
        user: std::env::var_os("FM1_SUPERVISOR_START").is_none(),
        // FM1_LCD_TIMED (or FM1_STRICT): the LCD's transfers take their time, as on an FM-1
        lcd_timed: fm1_soc::lcd_timed_from_env(),
        flash_part: args.flash_part,
        cpu1_survives: args.cpu1_survives,
        flaky_core1: args.flaky_core1.map(|rate| (rate, args.seed.unwrap_or(1))),
        // a package boot leaves the SFC decrypting below its plain window, as the
        // loader does (firmwares read-modify-write SFCENC, preserving bit 0); a bare
        // `--bin` image is plain, with no chip key
        sfc: stock.is_some(),
        ..Default::default()
    };
    // The boot is the front ends' one (fm1_soc::machine: r0 -> the SPL's boot-parameter struct, an
    // all-zero pair near the top of RAM unless a package brings the real ones); the cores and the
    // SoC are then run by the block runner (`--fast`) or stepped by this program's own loop.
    let boots_package = stock.is_some();
    let mut mach = match stock {
        // (the window and the entry as settled above)
        Some(st) => machine::Machine::from_stock(fm1_soc::Stock { xip: image, entry: args.entry, ..st }, &opts),
        None => machine::Machine::from_image(image, args.entry, &opts),
    };
    if let Some(board) = args.board {
        mach.soc.set_board(board);
    }
    if args.usb {
        // the cable is in from power-on: the SIE answers, the Pocket AMP PMU
        // charging bit reads active, and once the firmware raises its pull-up
        // the host resets and enumerates it (fm1_soc::usb)
        mach.soc.usb_plug();
        if args.usb_data {
            mach.soc.usb.data_probe();
        }
        if args.usb_editor {
            mach.soc.usb.editor_probe();
        }
    }
    // (a package's flash chip is its own, all of it: with one, these would leave nothing on it)
    if !boots_package {
        if let Some(f) = &flash_image {
            mach.soc.flash.load(f);
        }
        if let Some(raw) = &raw_flash {
            mach.soc.flash.load(raw);
        }
        if let Some(f) = &flash_image {
            // a whole flash image: the stock firmware, which reads the SPL's boot parameters
            mach.cpu.regs[0] = fm1_soc::write_boot_info(&mut mach.soc, machine::BOOT_PARAMS, f);
        }
    }
    if let Some(ms) = args.ms {
        args.steps = mach.soc.periph.cycle_of_ms(ms);
    }
    for k in &args.keys {
        match parse_key_script(k, mach.soc.board) {
            Some(evs) => {
                for (ms, a) in evs {
                    let at = mach.soc.periph.cycle_of_ms(ms);
                    mach.soc.periph.script.push_back((at, a));
                }
            }
            None => {
                eprintln!("error: bad --keys item {k:?}");
                return ExitCode::FAILURE;
            }
        }
    }
    for k in &args.ble_peer {
        match parse_ble_peer(k) {
            Some((ms, a)) => {
                let at = mach.soc.periph.cycle_of_ms(ms);
                mach.soc.periph.script.push_back((at, a));
            }
            None => {
                eprintln!("error: bad --ble-peer item {k:?}");
                return ExitCode::FAILURE;
            }
        }
    }
    for k in &args.usb_midi {
        match parse_usb_midi(k) {
            Some((ms, a)) => {
                let at = mach.soc.periph.cycle_of_ms(ms);
                mach.soc.periph.script.push_back((at, a));
            }
            None => {
                eprintln!("error: bad --usb-midi item {k:?}");
                return ExitCode::FAILURE;
            }
        }
    }
    for k in &args.usb_bus {
        match parse_usb_bus(k) {
            Some((ms, a)) => {
                let at = mach.soc.periph.cycle_of_ms(ms);
                mach.soc.periph.script.push_back((at, a));
            }
            None => {
                eprintln!("error: bad --usb-bus item {k:?}");
                return ExitCode::FAILURE;
            }
        }
    }
    mach.soc.periph.script.make_contiguous().sort_by_key(|(c, _)| *c);
    let mut snaps: Vec<u64> = args.snap.clone();
    snaps.sort_unstable();
    let mut irq_count: u64 = 0;
    // interrupts taken per source and core (the summary's busiest)
    let mut irq_by: std::collections::BTreeMap<(u32, u8), u64> = Default::default();
    // cpu0 instructions outside any ISR, in one ISR level, in a nested level
    let mut busy = [0u64; 3];
    let irq_trace = std::env::var("FM1_IRQ_TRACE").is_ok();
    if !args.quiet {
        println!(
            "fm1-emu: {} bytes at {XIP_BASE:#010x}, entry {:#010x}, ram {} bytes at {RAM_BASE:#010x}, clock {} MHz",
            mach.soc.xip.len(),
            args.entry,
            mach.soc.ram.len(),
            mach.soc.periph.hz / mach.soc.periph.cycle_ticks.max(1) / 1_000_000,
        );
    }
    // the block runner (`--fast`): the whole run here, in chunks to the snapshot times
    // and the end; the reference loop below then runs zero steps and only reports
    let mut halt_msg: Option<String> = None;
    let mut cpu1_insns: u64 = 0;
    if blocks {
        halt_msg = run_blocks_cli(&mut mach, &args, &mut snaps, &mut failed);
        cpu1_insns = mach.cpu1.as_ref().map(|c| c.insn_count).unwrap_or(0);
    }
    let machine::Machine { cpu, mut soc, .. } = mach;
    // cpu1 (core id 1) is held until cpu0 releases it with `0x10008 |= 8`
    // in cpu1_boot_start; it then boots from the vector at 0x02000098.
    let mut cpus: Vec<Cpu> = vec![cpu];
    let mut cpu1_started = false;
    let mut report_core = 0usize;

    let mut hist: HashMap<&'static str, u64> = HashMap::new();
    let mut pchist: HashMap<u32, u64> = HashMap::new();
    // per-halfword counters for code in XIP (the HashMap above keeps RAM pcs)
    let mut xip_hist: Vec<u64> = vec![0; soc.xip.len() / 2 + 1];
    let mut halt: Option<CoreError> = None;
    let mut nop_run = 0u32;
    let mut watch_val = args.watch.map(|a| soc.read32(a));
    let mut break_hits = 0u32;
    let break_max: u32 = std::env::var("FM1_BREAK_MAX").ok().and_then(|v| v.parse().ok()).unwrap_or(8);
    // FM1_TRACE_RANGE=start:end: every instruction in that range of total steps
    let trace_range: Option<(u64, u64)> = std::env::var("FM1_TRACE_RANGE").ok().and_then(|v| {
        let (a, b) = v.split_once(':')?;
        Some((a.trim().parse().ok()?, b.trim().parse().ok()?))
    });
    // FM1_BREAK_PCS=hex,hex: more breakpoints (same report as --break-pc)
    let extra_breaks: Vec<u32> = std::env::var("FM1_BREAK_PCS").ok()
        .map(|v| v.split(',').filter_map(|x| u32::from_str_radix(x.trim().trim_start_matches("0x"), 16).ok()).collect())
        .unwrap_or_default();
    let mut total_steps: u64 = 0;
    let mut ring: Vec<u32> = Vec::new();
    // last executed instructions (pc, class, sp) for the halt report
    let mut tail: std::collections::VecDeque<(u32, &'static str, u32)> = std::collections::VecDeque::new();
    // per core: the last 60 instructions that were not a `nop` (a jump into zeroed memory
    // slides through nops; this keeps where it came from)
    let mut tails: [std::collections::VecDeque<(u32, &'static str, u32)>; 2] = Default::default();

    let dump_every: u64 = 1 << 20;
    let mut stop = false;
    let mut park = false; // (core 1 stopped on a fault this step: dropped below)
    if !blocks {
        soc.take_boot(&cpus[0]);
    }
    for _ in 0..if blocks { 0 } else { args.steps } {
        // a chip reset (the watchdog, PR_PWR): cpu0 from its start, core 1 held again
        if soc.reset_due() {
            soc.chip_reset(&mut cpus[0]);
            cpus.truncate(1);
            cpu1_started = false;
            if !args.quiet {
                println!("chip reset at step {total_steps} ({} ms)", soc.periph.ms());
            }
        }
        // core 1 as the runners start it (`machine::released_cpu1`): from the entry the release wrote
        // into the word at 0x01C7FFF8, or an older image's RAM loop, with its stacks
        if !cpu1_started {
            // (an entry in RAM is one in the FM-1's megabyte, whatever --ram says: the wild-jump check
            // below knows that megabyte as code too)
            if let Some(c1) = machine::released_cpu1(&mut soc, machine::RAM_SIZE) {
                if !args.quiet {
                    // (the word as the release read it, not through the bus again: with a --ram that
                    // ends below it that would be a second unknown access in the summary)
                    let word = if soc.ram.len() >= 0x7_fffc { soc.ram.read32(0x7_fff8) } else { 0 };
                    println!("cpu1 entry {:#010x} (word at 0x01C7FFF8: {word:#010x})", c1.pc);
                }
                cpus.push(c1);
                cpu1_started = true;
                if !args.quiet {
                    println!("cpu1 released at step {total_steps}");
                }
            }
        }
        for ci in 0..cpus.len() {
            let cpu = &mut cpus[ci];
            total_steps += 1;
            if soc.core_paused(cpu.core_id) {
                // held by the other core (CON bit 2); time runs on with cpu0's slot
                if ci == 0 {
                    soc.advance(1);
                }
                continue;
            }
            if cpu.core_id == 1 && soc.cpu1_idle {
                // asleep since its `idle`, until an interrupt from its bank is pending
                if soc.pending_irq_for(1).is_none() {
                    continue;
                }
                soc.cpu1_idle = false;
            }
            if (Some(cpu.pc) == args.break_pc || extra_breaks.contains(&cpu.pc)) && break_hits < break_max {
                break_hits += 1;
                println!("break c{} pc={:#010x} [{}] sp={:#010x} rets={:#010x} irq_levels={:?} r0-11={:x?}", cpu.core_id, cpu.pc, total_steps, cpu.sp, cpu.rets, cpu.irq_levels, &cpu.regs[..12]);
                if break_hits == break_max {
                    println!("    (the last hit shown: FM1_BREAK_MAX={break_max})");
                }
                for (ri, &v) in cpu.regs[..3].iter().enumerate() {
                    if (RAM_BASE..RAM_BASE + 0x0010_0000).contains(&v) || (XIP_BASE..XIP_BASE + 0x0010_0000).contains(&v) {
                        let bytes: Vec<u8> = (0..40).map(|k| soc.read8(v + k)).collect();
                        let text: String = bytes.iter().map(|&b| if (32..127).contains(&b) { b as char } else { '.' }).collect();
                        println!("    r{ri} -> {text:?}");
                    }
                }
                if break_hits == 1 {
                    // how it got here: the last instructions (both cores interleaved)
                    for (pc, name, sp) in &tail {
                        println!("    {pc:#010x} sp={sp:#010x} {name}");
                    }
                }
            }
            if total_steps > 0 && total_steps % dump_every == 0 {
                let _ = fm1_soc::write_bmp("work/lcd.bmp", &soc.lcd.fb, soc.lcd.inverted);
            }
            let last_pc = cpu.pc;
            let tail_name = if args.fast && args.trace.is_none() && trace_range.is_none() { "?" } else { soc_instruction_name(&soc, last_pc).unwrap_or("?") };
            if let Some((a, b)) = trace_range {
                if (a..b).contains(&total_steps) {
                    println!("T {total_steps} c{} {last_pc:#010x} {tail_name} irq={:?} ie={} r0={:#x} r1={:#x}", cpu.core_id, cpu.irq_levels, cpu.ie, cpu.regs[0], cpu.regs[1]);
                }
            }
            if !args.fast && tail.len() >= 80 {
                tail.pop_front();
            }
            if !args.fast { tail.push_back((last_pc, tail_name, cpu.sp)); }
            if !args.fast && tail_name != "nop" && tail_name != "?" {
                let t = &mut tails[(cpu.core_id as usize).min(1)];
                if t.len() >= 60 {
                    t.pop_front();
                }
                t.push_back((last_pc, tail_name, cpu.sp));
            }
            // a pc outside every code region: a wild jump (report where it came from)
            let pc = cpu.pc;
            let mapped = (RAM_BASE..RAM_BASE + 0x0010_0000).contains(&pc)
                || (XIP_BASE..XIP_BASE + 0x0010_0000).contains(&pc)
                || (0x0400_0000..0x0410_0000).contains(&pc)
                || (0x01f0_0000..0x01f1_0000).contains(&pc);
            if !mapped {
                halt = Some(CoreError::Decode(fm1_isa::DecodeError::UnknownInstruction { raw: 0, addr: pc }));
                println!("halt: core {} jumped to {pc:#010x} (outside every code region)", cpu.core_id);
                report_core = ci;
                stop = true;
                break;
            }
            // a run of literal-zero `nop`s means we fell into empty RAM
            if !args.fast && tail_name == "nop" { nop_run += 1 } else { nop_run = 0 }
            if nop_run > 24 {
                halt = Some(CoreError::Decode(fm1_isa::DecodeError::UnknownInstruction { raw: 0, addr: last_pc }));
                println!("halt: nop slide (>24 consecutive nops) at {last_pc:#010x}");
                report_core = ci;
                stop = true;
                break;
            }
            if ci == 0 {
                soc.advance(1);
                if let Some(&at) = snaps.first() {
                    if soc.periph.ms() >= at {
                        snaps.remove(0);
                        let path = format!("work/lcd_{at}.bmp");
                        if let Err(e) = fm1_soc::write_bmp(&path, &soc.lcd.fb, soc.lcd.inverted) {
                            eprintln!("error: cannot write {path}: {e}");
                            failed = true;
                        }
                    }
                }
            }
            // each core takes the pending sources its own bank enables (0x1EEF100 / 0x1EEF300);
            // one vector table serves both
            if let Some((n, prio)) = soc.pending_irq_for(cpu.core_id) {
                if cpu.irq_ready(prio) {
                    let handler = soc.read32(fm1_soc::VEC_BASE + 4 * n as u32);
                    if irq_trace {
                        println!("c{} irq {n} prio {prio} -> {handler:#010x} at {} ms (pc {:#010x}, depth {})", cpu.core_id, soc.periph.ms(), cpu.pc, cpu.irq_levels.len());
                    }
                    cpu.interrupt(handler, prio);
                    irq_count += 1;
                    *irq_by.entry((cpu.core_id, n)).or_default() += 1;
                }
            }
            if ci == 0 {
                if cpu.irq_levels.is_empty() { busy[0] += 1 } else { busy[cpu.irq_levels.len().min(2)] += 1 }
            }
            let stepped = if cpu.core_id == 1 && soc.flaky_core1.is_some() {
                cpu.step(&mut fm1_soc::machine::Core1Loads(&mut soc))
            } else {
                cpu.step(&mut soc)
            };
            match stepped {
                Ok(()) => {
                    if let (Some(a), Some(old)) = (args.watch, watch_val) {
                        let now = soc.read32(a);
                        if now != old {
                            println!("watch {a:#010x}: {old:#010x} -> {now:#010x} at pc={last_pc:#010x} [{}]", cpu.insn_count);
                            watch_val = Some(now);
                        }
                    }
                    if !args.fast {
                        *hist.entry(tail_name).or_insert(0) += 1;
                        if last_pc >= XIP_BASE && ((last_pc - XIP_BASE) as usize) < xip_hist.len() * 2 {
                            xip_hist[((last_pc - XIP_BASE) / 2) as usize] += 1;
                        } else {
                            *pchist.entry(last_pc).or_insert(0) += 1;
                        }
                        if ring.len() >= 12 {
                            ring.remove(0);
                        }
                        ring.push(last_pc);
                    }
                    if let Some(k) = args.trace {
                        if cpu.insn_count <= k && !args.quiet {
                            println!(
                                "[{count:8}] pc={pc:#010x} sp={sp:#010x} insn={insn} r0={r0:#010x}",
                                count = cpu.insn_count,
                                pc = last_pc,
                                sp = cpu.sp,
                                insn = tail_name,
                                r0 = cpu.regs[0],
                            );
                        }
                    }
                }
                Err(e) if cpu.core_id == 1 && soc.cpu1_survives => {
                    // the chip's core 1 faults there and stops; cpu0 goes on alone
                    if !args.quiet { println!("cpu1 stopped at step {total_steps} ({} ms): {e:?} at pc {:#010x} (the chip's core would fault; cpu0 goes on alone)", soc.periph.ms(), cpu.pc); }
                    soc.cpu1_fault = Some(format!("{e:?}"));
                    park = true;
                    break;
                }
                Err(e) => {
                    halt = Some(e);
                    report_core = ci;
                    stop = true;
                    break;
                }
            }
        }
        if park {
            cpus.truncate(1);
            park = false;
        }
        if stop {
            break;
        }
    }
    // a snapshot past the end of the run (or past a halt) was asked
    // for and never written: say so, and fail, instead of rc 0 with
    // a missing file a script then hashes stale or not at all
    if !snaps.is_empty() {
        let missed: Vec<String> = snaps.iter().map(|at| format!("work/lcd_{at}.bmp")).collect();
        eprintln!("error: snapshot(s) never reached (run ended at {} ms): {}", soc.periph.ms(), missed.join(", "));
        failed = true;
    }
    let cpu = &cpus[report_core];
    // the files of the run are written with --quiet too: it silences the report, not what was asked for
    let _ = fm1_soc::write_bmp("work/lcd.bmp", &soc.lcd.fb, soc.lcd.inverted);
    if let Some(f) = &args.flash_out {
        if let Err(e) = std::fs::write(f, &soc.flash.mem) {
            eprintln!("error: cannot write {f}: {e}");
            failed = true;
        }
    }
    if args.usb {
        // asked for explicitly: printed with --quiet too, like the files of the run
        for line in soc.usb.report_lines() {
            println!("{line}");
        }
    }
    let wav = args.wav.as_ref().map(|w| (w, write_wav(w, &soc.periph.audio)));
    if let Some((w, Err(e))) = &wav {
        eprintln!("error: cannot write {w}: {e}");
        failed = true;
    }

    if !args.quiet {
        let mut top: Vec<(&'static str, u64)> = hist.into_iter().collect();
        top.sort_by_key(|(_, c)| std::cmp::Reverse(*c));
        let total: u64 = top.iter().map(|(_, c)| c).sum();
        let top_n = std::env::var("FM1_HIST_TOP").ok().and_then(|v| v.parse().ok()).unwrap_or(12);
        println!(
            "stopped after {} instructions ({}, hist top-{} of {} classes):",
            cpu.insn_count,
            if halt.is_some() || halt_msg.is_some() { "halt" } else { "step limit" },
            top.len().min(top_n),
            top.len(),
        );
        for (name, n) in top.iter().take(top_n) {
            println!("  {name:<28} {n:8} ({:5.1}%)", 100.0 * *n as f64 / total as f64);
        }
        let mut pcs: Vec<(u32, u64)> = pchist.into_iter().collect();
        pcs.extend(xip_hist.iter().enumerate().filter(|(_, &n)| n > 0).map(|(i, &n)| (XIP_BASE + 2 * i as u32, n)));
        pcs.sort_by_key(|(_, c)| std::cmp::Reverse(*c));
        println!("last executed pcs:");
        for (i, pc) in ring.iter().enumerate() {
            print!("{}{pc:#x}", if i == 0 { "" } else { " -> " });
        }
        println!();
        println!("pc histogram top-8:");
        for (pc, n) in pcs.iter().take(8) {
            println!("  {pc:#010x}  {n}");
        }
        {
            if blocks {
                // the block runner does not count interrupts or ISR time per instruction
                println!(
                    "time {} ms, {} audio halves ({} samples), {} starved",
                    soc.periph.ms(),
                    soc.periph.audio_halves,
                    soc.periph.audio.len() / 2,
                    soc.refill.starved
                );
                println!(
                    "cpu1: {} instructions, {} cycles skipped as idle",
                    cpu1_insns, soc.periph.skipped
                );
            } else {
                let tot = (busy[0] + busy[1] + busy[2]).max(1) as f64;
                println!(
                    "cpu0: {:.1}% in an ISR, {:.1}% nested ({:.1} M ISR instructions per emulated s)",
                    100.0 * busy[1] as f64 / tot,
                    100.0 * busy[2] as f64 / tot,
                    (busy[1] + busy[2]) as f64 / (soc.periph.ms().max(1) as f64 / 1000.0) / 1e6
                );
                println!(
                    "time {} ms, {} interrupts, {} audio halves ({} samples), {} starved",
                    soc.periph.ms(),
                    irq_count,
                    soc.periph.audio_halves,
                    soc.periph.audio.len() / 2,
                    soc.refill.starved
                );
                let mut by: Vec<_> = irq_by.iter().collect();
                by.sort_by(|a, b| b.1.cmp(a.1));
                let by: Vec<String> = by.iter().take(8).map(|((c, n), k)| format!("c{c} irq {n} x{k}")).collect();
                println!("interrupts by source: {}", by.join(", "));
            }
            if let Some(f) = &soc.flaky_core1 {
                println!("flaky core 1 (seed {}): {} misreads in {} RAM loads", args.seed.unwrap_or(1), f.misreads, f.loads);
            }
            if let Some((w, Ok(()))) = &wav {
                println!("wav: {w} ({:.2} s)", soc.periph.audio.len() as f64 / 2.0 / WAV_RATE as f64);
            }
            let con = soc.console_string();
            if !con.is_empty() {
                println!("console ({} bytes):", con.len());
                for line in con.lines().take(20) {
                    println!("  | {line}");
                }
            }
            println!(
                "lcd frames={} inverted={} display_on={}",
                soc.lcd.frames, soc.lcd.inverted, soc.lcd.display_on,
            );
            let adc: Vec<String> = soc.periph.adc_counts.iter().enumerate()
                .filter(|(_, n)| **n > 0).map(|(ch, n)| format!("ch{ch}={n}")).collect();
            if !adc.is_empty() {
                println!("saradc conversions: {}", adc.join(" "));
            }
            println!(
                "ble state={} advertising_since_ms={} events={}",
                soc.ble.state().name(),
                soc.ble.advertising_since_ms.map(|ms| ms.to_string()).unwrap_or_else(|| "-".into()),
                soc.ble.events,
            );
            if soc.flash.ops > 0 || soc.flash.cut_at.is_some() {
                // erase/program ops are the power-cut points (FM1_FLASH_CUT)
                println!(
                    "flash ops={} cut_at={} cut={}",
                    soc.flash.ops,
                    soc.flash.cut_at.map(|c| c.to_string()).unwrap_or_else(|| "-".into()),
                    soc.flash.cut(),
                );
            }
            println!("{}", soc.ble.peer_report());
        if let Some(h) = soc.gpio_writes.clone() {
            println!("gpio writes by address:");
            for (a, n) in h {
                println!("  {a:#07x} x{n}  now {:#010x}", soc.read32(a));
            }
        }
        // FM1_LIST_END=addr:len[,addr:len]: list memory as it is after the run (RAM code too)
        if let Ok(spec) = std::env::var("FM1_LIST_END") {
            for part in spec.split(',') {
                let Some((a, n)) = part.split_once(':') else { continue };
                let (Ok(mut pc), Ok(n)) = (u32::from_str_radix(a.trim_start_matches("0x"), 16), u32::from_str_radix(n.trim_start_matches("0x"), 16)) else { continue };
                let end = pc + n;
                println!("listing {pc:#010x}..{end:#010x}:");
                while pc < end {
                    let mut win = 0u64;
                    for k in 0..6 {
                        win |= (soc.read8(pc + k) as u64) << (8 * k);
                    }
                    match fm1_isa::decode_win(win, pc) {
                        Ok(insn) => {
                            let len = insn.entry.len as u32;
                            let bytes: Vec<String> = (0..len).map(|k| format!("{:02x}", (win >> (8 * k)) & 0xff)).collect();
                            let vals: Vec<String> = insn.entry.slots.iter().map(|sl| sl.value(win).to_string()).collect();
                            println!("  {pc:08x}  {:<18} {:<34} [{}]  {}", bytes.join(" "), insn.entry.syntax, vals.join(", "), fm1_core::describe(win, pc).unwrap_or_default());
                            pc += len;
                        }
                        Err(_) => {
                            println!("  {pc:08x}  {:04x} ?", win & 0xffff);
                            pc += 2;
                        }
                    }
                }
            }
        }
        }
        if let Some(e) = &halt {
            println!("last instructions before the halt:");
            for (pc, name, sp) in &tail {
                println!("  {pc:#010x} sp={sp:#010x} {name}");
            }
            println!("core {report_core}'s last instructions that were not nops:");
            for (pc, name, sp) in &tails[report_core.min(1)] {
                println!("  {pc:#010x} sp={sp:#010x} {name}");
            }
            println!("{}", halt_reason(e, cpu));
        }
        if let Some(e) = &halt_msg {
            println!("halt reason: {e}");
            println!("  pc={:#010x} sp={:#010x} rets={:#010x}", cpu.pc, cpu.sp, cpu.rets);
        }
        let mmio = soc.unknown_accesses();
        if !mmio.is_empty() {
            // one line per (address, direction), in first-hit order
            let mut seen: Vec<(u32, bool, u32, u64)> = Vec::new();
            for a in mmio {
                match seen.iter_mut().find(|s| s.0 == a.addr && s.1 == a.is_write) {
                    Some(s) => s.3 += 1,
                    None => seen.push((a.addr, a.is_write, a.value, 1)),
                }
            }
            // addresses, not (address, direction) pairs; the total
            // counts accesses the capped log has already drained
            let mut addrs: Vec<u32> = seen.iter().map(|s| s.0).collect();
            addrs.sort_unstable();
            addrs.dedup();
            let total = soc.unknown_total();
            let retained = if total as usize > mmio.len() {
                format!(" (last {} retained)", mmio.len())
            } else {
                String::new()
            };
            println!(
                "{total} unknown MMIO accesses at {} addresses{retained} (bring-up list, first 24):",
                addrs.len()
            );
            for (addr, is_write, value, n) in seen.iter().take(24) {
                let op = if *is_write { "write" } else { "read " };
                // the stock firmware's only unknowns: two null-page
                // reads, kept visible as a diagnostic, not modeled away
                let tag = if *addr < 0x1000 { " (null page)" } else { "" };
                println!("  {op} @ {addr:#010x} first value={value:#010x} x{n}{tag}");
            }
        }
    } else if let Some(e) = &halt {
        // (on stderr: with --quiet stdout is the --dump's)
        eprintln!("{}", halt_reason(e, cpu));
    } else if let Some(e) = &halt_msg {
        eprintln!("halt reason: {e}");
    }
    if let Some((addr, n)) = args.dump {
        println!("dump {addr:#010x} ({n} words):");
        for row in (0..n).step_by(8) {
            let words: Vec<String> = (row..(row + 8).min(n)).map(|k| format!("{:08x}", soc.read32(addr.wrapping_add(4 * k)))).collect();
            println!("  {:#010x}: {}", addr.wrapping_add(4 * row), words.join(" "));
        }
    }
    if halt.is_some() || halt_msg.is_some() || failed {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

/// The `--fast` run: the block runner (`machine::Machine::run`) in chunks, to each
/// `--snap` time and to the end (`--ms`: that many emulated cycles; else `--steps`
/// cpu0 instructions). A chunk is at most the cycles (or instructions) left to the
/// next snapshot or the end, so a snapshot lands at its time, not a chunk past it;
/// an idle skip inside a chunk can still carry the clock to the next timed event.
/// Returns why it halted, if it did.
fn run_blocks_cli(
    mach: &mut machine::Machine,
    args: &Args,
    snaps: &mut Vec<u64>,
    failed: &mut bool,
) -> Option<String> {
    let target_cycles = args.ms.map(|ms| mach.soc.periph.cycle_of_ms(ms));
    let mut stalls = 0u32;
    loop {
        while let Some(&at) = snaps.first() {
            if mach.soc.periph.ms() < at {
                break;
            }
            snaps.remove(0);
            let path = format!("work/lcd_{at}.bmp");
            if let Err(e) = fm1_soc::write_bmp(&path, &mach.soc.lcd.fb, mach.soc.lcd.inverted) {
                eprintln!("error: cannot write {path}: {e}");
                *failed = true;
            }
        }
        let cycles = mach.soc.periph.cycles;
        let mut chunk: u64 = 1 << 20;
        match target_cycles {
            Some(target) => {
                if cycles >= target {
                    break;
                }
                chunk = chunk.min(target - cycles);
            }
            None => {
                let done = mach.cpu.insn_count;
                if done >= args.steps {
                    break;
                }
                chunk = chunk.min(args.steps - done);
            }
        }
        if let Some(&at) = snaps.first() {
            let snap_cycle = mach.soc.periph.cycle_of_ms(at);
            if snap_cycle > cycles {
                chunk = chunk.min(snap_cycle - cycles);
            }
        }
        let before = (cycles, mach.cpu.insn_count, mach.soc.resets);
        let cpu1_before = mach.cpu1.is_some();
        if let Err(e) = mach.run(chunk.max(1) as u32) {
            return Some(e);
        }
        if !args.quiet && !cpu1_before && mach.cpu1.is_some() {
            println!("cpu1 released at {} ms", mach.soc.periph.ms());
        }
        if !args.quiet && mach.soc.resets != before.2 {
            println!("chip reset at {} ms", mach.soc.periph.ms());
        }
        if (mach.soc.periph.cycles, mach.cpu.insn_count, mach.soc.resets) == before {
            stalls += 1;
            if stalls > 10_000 {
                return Some("block runner made no progress".to_string());
            }
        } else {
            stalls = 0;
        }
    }
    None
}

/// Why the run halted, which binary halted, and the halting core's registers: the end of the
/// report, and with --quiet all that is said of a halt.
fn halt_reason(e: &CoreError, cpu: &Cpu) -> String {
    let regs: String = cpu.regs.iter().enumerate().map(|(i, r)| format!("r{i}={r:#010x} ")).collect();
    format!("halt reason: {e:?}\n{}\n  pc={:#010x} sp={:#010x} rets={:#010x}\n{regs}", buildinfo::halt_note("fm1-emu"), cpu.pc, cpu.sp, cpu.rets)
}

/// The SoC doesn't track names; recover the executed class name by decoding
/// at the PC the step starts from (every step: the histogram and the tails
/// of the report are by name; the decoder caches).
fn soc_instruction_name(soc: &Soc, pc: u32) -> Option<&'static str> {
    if let Ok(win) = fetch_window(soc, pc) {
        if let Ok(insn) = fm1_isa::decode_win_cached(win, pc) {
            return Some(insn.entry.name);
        }
    }
    None
}

fn fetch_window(soc: &Soc, pc: u32) -> Result<u64, ()> {
    if pc >= XIP_BASE && (pc - XIP_BASE) + 6 <= soc.xip.len() as u32 {
        let o = (pc - XIP_BASE) as usize;
        let b = &soc.xip[o..o + 6];
        let mut w = 0u64;
        for (i, byte) in b.iter().enumerate() {
            w |= (*byte as u64) << (8 * i);
        }
        return Ok(w);
    }
    // RAM code (copied by the firmware itself) decodes too
    if pc >= RAM_BASE && (pc - RAM_BASE) + 6 <= soc.ram.len() as u32 {
        let mut w = 0u64;
        for i in 0..6u32 {
            w |= (soc.ram.read8(pc - RAM_BASE + i) as u64) << (8 * i);
        }
        return Ok(w);
    }
    Err(())
}

/// `--coverage`: execute the first corpus sample of every ISA class on a
/// scratch SoC and report the classes whose semantics are missing, grouped
/// by printed shape and weighted by corpus count. The to-do list for the
/// core, in priority order.
fn coverage_report() -> ExitCode {
    use std::collections::BTreeMap;
    let mut unsupported: BTreeMap<&'static str, (u64, Vec<&'static str>)> = BTreeMap::new();
    let mut no_slots: BTreeMap<&'static str, (u64, Vec<&'static str>)> = BTreeMap::new();
    let (mut ok_n, mut ok_w, mut total_w) = (0u64, 0u64, 0u64);
    for e in fm1_isa::ISA.iter() {
        total_w += e.count as u64;
        let Some(&sample) = e.samples.first() else { continue };
        let mut image = sample.to_le_bytes().to_vec();
        image.resize(64, 0);
        let mut soc = Soc::new(64 * 1024, image);
        let mut cpu = Cpu::new(XIP_BASE);
        cpu.sp = RAM_BASE + 0x8000;
        for r in cpu.regs.iter_mut() {
            *r = RAM_BASE + 0x1000;
        }
        match cpu.step(&mut soc) {
            Ok(()) => {
                ok_n += 1;
                ok_w += e.count as u64;
            }
            Err(CoreError::Unsupported { .. }) | Err(CoreError::MissingSlot { .. }) => {
                let bucket = if e.slots.is_empty() { &mut no_slots } else { &mut unsupported };
                let ent = bucket.entry(e.syntax).or_insert((0, Vec::new()));
                ent.0 += e.count as u64;
                ent.1.push(e.name);
            }
            Err(_) => {}
        }
    }
    println!(
        "{ok_n} classes execute ({:.1}% of corpus instructions by weight)",
        100.0 * ok_w as f64 / total_w.max(1) as f64
    );
    for (title, map) in [("no semantics for the shape (slots solved)", &unsupported), ("operand slots unsolved", &no_slots)] {
        let mut rows: Vec<_> = map.iter().collect();
        rows.sort_by_key(|(_, (w, _))| std::cmp::Reverse(*w));
        let w: u64 = rows.iter().map(|(_, (w, _))| w).sum();
        println!("-- {title}: {} shapes, {:.1}% of corpus", rows.len(), 100.0 * w as f64 / total_w.max(1) as f64);
        for (syntax, (w, names)) in rows.iter().take(60) {
            println!("  {w:6}  {syntax:<40} {}", names.join(" "));
        }
    }
    ExitCode::SUCCESS
}

fn parse_args() -> Result<Args, String> {
    parse_args_from(&std::env::args().collect::<Vec<_>>())
}

/// Named parse errors: which option, and the value it rejected (the
/// old Option parse fell back to bare usage, so `--board bogus` and
/// `--clock-mhz 0` were indistinguishable from a typo'd flag).
fn parse_args_from(a: &[String]) -> Result<Args, String> {
    let missing = |a: &[String], i: usize| format!("{} needs a value", a[i]);
    let bad = |a: &[String], i: usize| {
        format!("bad {} value {:?}", a[i], a.get(i + 1).map(String::as_str).unwrap_or(""))
    };
    let mut i = 1;
    let mut args = Args {
        bin: String::new(),
        flash: None,
        raw_flash: None,
        fwsc: None,
        syx: None,
        entry: XIP_BASE, // reset vector; the CRT sets sp/ssp and copies .data
        steps: DEFAULT_STEPS,
        trace: None,
        quiet: false,
        ram: DEFAULT_RAM,
        watch: None,
        break_pc: None,
        dump: None,
        ms: None,
        wav: None,
        keys: Vec::new(),
        snap: Vec::new(),
        flaky_core1: None,
        cpu1_survives: false,
        flash_part: fm1_soc::FlashPart::P25q80,
        seed: None,
        board: None,
        fast: false,
        flash_out: None,
        clock_mhz: None,
        usb: false,
        ble_peer: Vec::new(),
        usb_data: false,
        usb_midi: Vec::new(),
        usb_editor: false,
        usb_bus: Vec::new(),
    };
    let mut have_bin = false;
    let mut bin_given = false;
    let mut entry_given = false;
    while i < a.len() {
        match a[i].as_str() {
            "--bin" => {
                args.bin = a.get(i + 1).ok_or_else(|| missing(a, i))?.clone();
                have_bin = true;
                bin_given = true;
                i += 2;
            }
            "--entry" => {
                entry_given = true;
                args.entry = parse_hex(a.get(i + 1).ok_or_else(|| missing(a, i))?).ok_or_else(|| bad(a, i))?;
                i += 2;
            }
            "--fwsc" => {
                args.fwsc = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.clone());
                have_bin = true;
                i += 2;
            }
            "--syx" => {
                args.syx = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.clone());
                i += 2;
            }
            "--raw-flash" => {
                args.raw_flash = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.clone());
                i += 2;
            }
            "--flash" => {
                args.flash = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.clone());
                i += 2;
            }
            "--steps" => {
                args.steps = a.get(i + 1).ok_or_else(|| missing(a, i))?.parse().ok().ok_or_else(|| bad(a, i))?;
                i += 2;
            }
            "--trace" => {
                args.trace = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.parse::<u64>().ok().ok_or_else(|| bad(a, i))?);
                i += 2;
            }
            "--ram" => {
                args.ram = a.get(i + 1).ok_or_else(|| missing(a, i))?.parse().ok().ok_or_else(|| bad(a, i))?;
                i += 2;
            }
            "--dump" => {
                let addr = parse_hex(a.get(i + 1).ok_or_else(|| missing(a, i))?).ok_or_else(|| bad(a, i))?;
                // a dump is printed: cap it at a million words
                let n: u32 = a.get(i + 2).ok_or_else(|| missing(a, i))?.parse::<u32>().ok().filter(|n| *n <= 1_000_000).ok_or_else(|| bad(a, i))?;
                args.dump = Some((addr, n));
                i += 3;
            }
            "--break-pc" => {
                args.break_pc = Some(parse_hex(a.get(i + 1).ok_or_else(|| missing(a, i))?).ok_or_else(|| bad(a, i))?);
                i += 2;
            }
            "--watch" => {
                args.watch = Some(parse_hex(a.get(i + 1).ok_or_else(|| missing(a, i))?).ok_or_else(|| bad(a, i))?);
                i += 2;
            }
            "--quiet" => {
                args.quiet = true;
                i += 1;
            }
            "--cpu1-survives" => {
                args.cpu1_survives = true;
                i += 1;
            }
            "--flash-chip" => {
                args.flash_part = fm1_soc::FlashPart::parse(a.get(i + 1).ok_or_else(|| missing(a, i))?).ok_or_else(|| bad(a, i))?;
                i += 2;
            }
            "--ms" => {
                args.ms = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.parse().ok().ok_or_else(|| bad(a, i))?);
                i += 2;
            }
            "--clock-mhz" | "--mhz" => {
                args.clock_mhz = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.parse::<u64>().ok().filter(|n| (1..=1000).contains(n)).ok_or_else(|| format!("bad {} value {:?} (1..=1000)", a[i], a[i + 1]))?);
                i += 2;
            }
            "--flash-out" => {
                args.flash_out = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.clone());
                i += 2;
            }
            "--wav" => {
                args.wav = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.clone());
                i += 2;
            }
            "--keys" => {
                args.keys.extend(a.get(i + 1).ok_or_else(|| missing(a, i))?.split(',').map(|k| k.trim().to_string()).filter(|k| !k.is_empty()));
                i += 2;
            }
            "--flaky-core1" => {
                args.flaky_core1 = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.parse::<f64>().ok().filter(|r| (0.0..=1.0).contains(r)).ok_or_else(|| bad(a, i))?);
                i += 2;
            }
            "--seed" => {
                args.seed = Some(a.get(i + 1).ok_or_else(|| missing(a, i))?.parse().ok().ok_or_else(|| bad(a, i))?);
                i += 2;
            }
            "--fast" => {
                args.fast = true;
                i += 1;
            }
            "--usb" => {
                args.usb = true;
                i += 1;
            }
            "--usb-data" => {
                args.usb = true;
                args.usb_data = true;
                i += 1;
            }
            "--usb-editor" => {
                args.usb = true;
                args.usb_editor = true;
                i += 1;
            }
            "--usb-bus" => {
                args.usb = true;
                args.usb_bus.extend(a.get(i + 1).ok_or_else(|| missing(a, i))?.split(',').map(|k| k.trim().to_string()).filter(|k| !k.is_empty()));
                i += 2;
            }
            "--usb-midi" => {
                args.usb = true;
                args.usb_midi.extend(a.get(i + 1).ok_or_else(|| missing(a, i))?.split(',').map(|k| k.trim().to_string()).filter(|k| !k.is_empty()));
                i += 2;
            }
            "--ble-peer" => {
                args.ble_peer.extend(a.get(i + 1).ok_or_else(|| missing(a, i))?.split(',').map(|k| k.trim().to_string()).filter(|k| !k.is_empty()));
                i += 2;
            }
            "--board" => {
                args.board = Some(match a.get(i + 1).ok_or_else(|| missing(a, i))?.to_ascii_lowercase().as_str() {
                    "pocketamp" | "pocket-amp" | "pocket" => fm1_soc::Board::PocketAmp,
                    "fm1" | "fm-1" => fm1_soc::Board::Fm1,
                    "smk37" | "smk-37" => fm1_soc::Board::Smk37,
                    _ => return Err(bad(a, i)),
                });
                i += 2;
            }
            "--snap" => {
                for t in a.get(i + 1).ok_or_else(|| missing(a, i))?.split(',') {
                    if args.snap.len() >= 1024 {
                        // each snapshot is a BMP file
                        return Err("--snap takes at most 1024 times".to_string());
                    }
                    args.snap.push(t.trim().parse().map_err(|_| {
                        format!("bad --snap value {t:?} in {:?}", a[i + 1])
                    })?);
                }
                i += 2;
            }
            _ => return Err(format!("unknown option {:?}", a[i])),
        }
    }
    // combinations that used to be silently ignored: a package boot
    // brings its own flash chip (the --flash/--raw-flash load is
    // skipped for it), a .syx bank only patches a package, and
    // --bin/--fwsc are alternatives (the package overwrote --bin)
    if bin_given && args.fwsc.is_some() {
        return Err("--bin and --fwsc are alternatives: pass one firmware".to_string());
    }
    if args.fwsc.is_some() && args.raw_flash.is_some() {
        return Err("--raw-flash cannot restore a chip with --fwsc (a package brings its own flash); boot the app with --bin to restore an image".to_string());
    }
    if args.fwsc.is_some() && args.flash.is_some() {
        return Err("--flash cannot back a --fwsc package (it brings its own flash); --flash pairs with --bin".to_string());
    }
    if entry_given && args.fwsc.is_some() {
        return Err("--entry is the package's own with --fwsc; --entry pairs with --bin".to_string());
    }
    if args.syx.is_some() && args.fwsc.is_none() {
        return Err("--syx needs --fwsc (a bank patches the stock package's slots)".to_string());
    }
    if have_bin {
        Ok(args)
    } else {
        Err("no firmware: pass --bin APP.bin or --fwsc FIRMWARE.fwsc".to_string())
    }
}

fn parse_hex(s: &str) -> Option<u32> {
    let s = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")).unwrap_or(s);
    if s.is_empty() {
        return None;
    }
    u32::from_str_radix(s, 16).ok()
}

/// Hex bytes from a script item, byte-wise: an odd length, a non-hex
/// (or non-ASCII) character, an empty string, or more than `max`
/// bytes is a bad item, never a panic or an unbounded allocation.
/// (Slicing the string at byte offsets panicked on inputs like
/// `aéx`, where offset 2 falls inside a multi-byte character.)
fn hex_bytes_capped(hex: &str, max: usize) -> Option<Vec<u8>> {
    let b = hex.as_bytes();
    if b.is_empty() || b.len() % 2 != 0 || b.len() / 2 > max {
        return None;
    }
    let nib = |c: u8| -> Option<u8> {
        match c {
            b'0'..=b'9' => Some(c - b'0'),
            b'a'..=b'f' => Some(c - b'a' + 10),
            b'A'..=b'F' => Some(c - b'A' + 10),
            _ => None,
        }
    };
    b.chunks_exact(2).map(|p| Some(nib(p[0])? << 4 | nib(p[1])?)).collect()
}

/// One `--keys` item -> timed front-panel actions.
///   `1000:PLAY`        press PLAY at 1.0 s for 150 ms
///   `1000-1600:n7`     hold note key 7 (C4) from 1.0 to 1.6 s
///   `2000:k12`         matrix key id 12
///   `2000:enc0:+3`     3 clockwise clicks on encoder 0; names SELECT/ALGO/PRESET/K1..K4
///   `2500:pot:512`     the MASTER pot (SARADC ch 4)
///   `3000:midi:903c64` MIDI bytes into the MIDI IN jack (note on C4)
fn parse_key_script(item: &str, board: fm1_soc::Board) -> Option<Vec<(u64, fm1_soc::Action)>> {
    use fm1_soc::Action;
    let mut parts = item.splitn(3, ':');
    let when = parts.next()?;
    let what = parts.next()?;
    let arg = parts.next();
    let (t0, t1) = match when.split_once('-') {
        Some((a, b)) => (a.parse::<u64>().ok()?, Some(b.parse::<u64>().ok()?)),
        None => (when.parse::<u64>().ok()?, None),
    };
    if t1.is_some_and(|t1| t1 < t0) {
        return None; // a hold that ends before it starts
    }
    // a tap releases 150 ms later; near u64::MAX that addition must
    // not wrap the release to before the press
    let tap_up = t0.checked_add(150)?;
    if what.eq_ignore_ascii_case("midi") {
        if t1.is_some() { return None; } // a range holds a key; this is instant
        // at most a second of jack backlog (the UART queue's cap)
        let bytes = hex_bytes_capped(arg?, 3125)?;
        return Some(bytes.into_iter().map(|b| (t0, Action::Midi { b })).collect());
    }
    if what.eq_ignore_ascii_case("pot") {
        if t1.is_some() { return None; } // a range holds a key; this is instant
        let v: u16 = arg?.parse().ok()?;
        // Pocket AMP volume pot is SARADC ch 2; the FM-1 MASTER pot is ch 4
        let ch = if board == fm1_soc::Board::PocketAmp { 2 } else { 4 };
        return Some(vec![(t0, Action::Adc { ch, value: v.min(1023) })]);
    }
    if let Some(ch) = what.to_ascii_lowercase().strip_prefix("adc").and_then(|c| c.parse::<u8>().ok()) {
        if t1.is_some() { return None; }
        let v: u16 = arg?.parse().ok()?;
        return Some(vec![(t0, Action::Adc { ch, value: v.min(1023) })]);
    }
    if what.eq_ignore_ascii_case("di") {
        if t1.is_some() { return None; } // a range holds a key; this is instant
        // `t:di:FREQ` or `t:di:FREQxAMP` (amp permille, default 250);
        // the DI sine is sampled at 44.118 kHz, so past Nyquist it
        // would only alias — refuse it instead of feeding a lie
        let (f, a) = match arg?.split_once('x') {
            Some((f, a)) => (f.parse::<u32>().ok()?, a.parse::<u16>().ok()?),
            None => (arg?.parse::<u32>().ok()?, 250),
        };
        if f > 22_059 {
            return None;
        }
        return Some(vec![(t0, Action::Di { freq: f, amp: a.min(1000) })]);
    }
    if board == fm1_soc::Board::PocketAmp {
        // panel pins by name: PA0 PA1 PA3 PH6 PH8 PH9 -> key ids 0..5
        let pins = ["PA0", "PA1", "PA3", "PH6", "PH8", "PH9"];
        if let Some(id) = pins.iter().position(|p| p.eq_ignore_ascii_case(what)) {
            let up = t1.unwrap_or(tap_up);
            if arg.is_some_and(|a| a.eq_ignore_ascii_case("bounce")) {
                return Some(vec![
                    (t0, Action::KeyBounce { id: id as u8, down: true }),
                    (up, Action::KeyBounce { id: id as u8, down: false }),
                ]);
            }
            if arg.is_some() {
                return None;
            }
            return Some(vec![
                (t0, Action::Key { id: id as u8, down: true }),
                (up, Action::Key { id: id as u8, down: false }),
            ]);
        }
    }
    if let Some(enc) = fm1_soc::periph::enc_id(what) {
        if t1.is_some() { return None; }
        let clicks: i32 = arg?.trim_start_matches('+').parse().ok()?;
        if clicks.unsigned_abs() > 10_000 {
            return None; // a script typo, not a spin (4 transitions a detent)
        }
        return Some(vec![(t0, Action::Enc { enc, clicks })]);
    }
    // a name on this board's panel, as fm1-soc's script.rs has it (the SMK-37's ARP, FX, SEQ are its buttons, not
    // the FM-1's keys of the same names)
    let id = match board {
        fm1_soc::Board::Smk37 => fm1_soc::smk::key_id(what),
        fm1_soc::Board::Fm1 | fm1_soc::Board::PocketAmp => fm1_soc::periph::key_id(what),
    }?;
    let up = t1.unwrap_or(tap_up);
    if arg.is_some_and(|a| a.eq_ignore_ascii_case("bounce")) {
        return Some(vec![
            (t0, Action::KeyBounce { id, down: true }),
            (up, Action::KeyBounce { id, down: false }),
        ]);
    }
    if arg.is_some() {
        return None;
    }
    Some(vec![(t0, Action::Key { id, down: true }), (up, Action::Key { id, down: false })])
}

/// One `--ble-peer` item -> a timed virtual-peer action.
///   `2000:connect` / `4000:disconnect`
///   `2200:midi:903c64`  a BLE-MIDI packet (header+timestamp+message)
///   `2200:rx:02000b`    a raw RX payload, hex
///   `2200:mtu:100`      the connection's ATT MTU (23..=517)
///   `2400:gatt:HEX`     a GATT write value, fragmented at MTU-3
fn parse_ble_peer(item: &str) -> Option<(u64, fm1_soc::Action)> {
    use fm1_soc::{ble::ble_midi_packet, Action, PeerAction};
    let mut parts = item.splitn(3, ':');
    let t: u64 = parts.next()?.parse().ok()?;
    let what = parts.next()?;
    // a BLE packet is at most the 251-byte LL payload the model
    // queues (ble.rs truncates there); refuse more at parse time
    let action = match what.to_ascii_lowercase().as_str() {
        "connect" if parts.next().is_none() => PeerAction::Connect,
        "disconnect" if parts.next().is_none() => PeerAction::Disconnect,
        "midi" => PeerAction::Rx(ble_midi_packet(&hex_bytes_capped(parts.next()?, 249)?)),
        "rx" => PeerAction::Rx(hex_bytes_capped(parts.next()?, 251)?),
        // a write value may span many fragments; 4 KiB bounds the script
        "gatt" => PeerAction::GattWrite(hex_bytes_capped(parts.next()?, 4096)?),
        "mtu" => PeerAction::Mtu(parts.next()?.parse().ok()?),
        _ => return None,
    };
    Some((t, Action::BlePeer(action)))
}

/// One `--usb-midi` item: `T:HEX`, a complete MIDI message from the host.
fn parse_usb_midi(item: &str) -> Option<(u64, fm1_soc::Action)> {
    let (t, hex) = item.split_once(':')?;
    // one host message (a SysEx included): 4 KiB is far past any
    // editor dump this probe is for, and bounds the queue behind it
    let msg = hex_bytes_capped(hex, 4096)?;
    Some((t.parse().ok()?, fm1_soc::Action::UsbMidi { msg }))
}

/// One `--usb-bus` item: `T:suspend|resume|reset`.
fn parse_usb_bus(item: &str) -> Option<(u64, fm1_soc::Action)> {
    use fm1_soc::usb::UsbBusAction;
    let (t, what) = item.split_once(':')?;
    let a = match what.to_ascii_lowercase().as_str() {
        "suspend" => UsbBusAction::Suspend,
        "resume" => UsbBusAction::Resume,
        "reset" => UsbBusAction::BusReset,
        _ => return None,
    };
    Some((t.parse().ok()?, fm1_soc::Action::UsbBus(a)))
}

/// The modeled I2S frame rate: TIMER4's 24 MHz crystal over 544 ticks
/// a frame (periph.rs FRAME_T4) = 44117.6 Hz. The WAV is tagged with
/// it (44118), not 44100: tagging 44100 played every recording back
/// 0.04% slow/flat and made latency/frequency measurement lie.
const WAV_RATE: u32 = 44118;

fn write_wav(path: &str, samples: &[i16]) -> std::io::Result<()> {
    use std::io::Write;
    let data_len = (samples.len() * 2) as u32;
    let mut f = std::io::BufWriter::new(std::fs::File::create(path)?);
    f.write_all(b"RIFF")?;
    f.write_all(&(36 + data_len).to_le_bytes())?;
    f.write_all(b"WAVEfmt ")?;
    f.write_all(&16u32.to_le_bytes())?;
    f.write_all(&1u16.to_le_bytes())?; // PCM
    f.write_all(&2u16.to_le_bytes())?; // stereo
    f.write_all(&WAV_RATE.to_le_bytes())?;
    f.write_all(&(WAV_RATE * 4).to_le_bytes())?;
    f.write_all(&4u16.to_le_bytes())?;
    f.write_all(&16u16.to_le_bytes())?;
    f.write_all(b"data")?;
    f.write_all(&data_len.to_le_bytes())?;
    for s in samples {
        f.write_all(&s.to_le_bytes())?;
    }
    Ok(())
}

#[cfg(test)]
mod key_script_tests {
    use super::{parse_args_from, parse_ble_peer, parse_key_script, parse_usb_bus, parse_usb_midi, USAGE};
    use fm1_soc::{Action, Board};

    fn first_key(item: &str, board: Board) -> Option<u8> {
        parse_key_script(item, board)?.into_iter().find_map(|(_, a)| match a {
            Action::Key { id, .. } => Some(id),
            _ => None,
        })
    }

    #[test]
    fn ble_peer_items_parse() {
        use fm1_soc::{Action, PeerAction};
        assert_eq!(parse_ble_peer("2000:connect"), Some((2000, Action::BlePeer(PeerAction::Connect))));
        assert_eq!(parse_ble_peer("2200:midi:903c64"),
                   Some((2200, Action::BlePeer(PeerAction::Rx(vec![0x80, 0x80, 0x90, 0x3c, 0x64])))));
        assert_eq!(parse_ble_peer("2200:rx:0200"),
                   Some((2200, Action::BlePeer(PeerAction::Rx(vec![0x02, 0x00])))));
        assert_eq!(parse_ble_peer("2200:mtu:100"),
                   Some((2200, Action::BlePeer(PeerAction::Mtu(100)))));
        assert_eq!(parse_ble_peer("2400:gatt:0102"),
                   Some((2400, Action::BlePeer(PeerAction::GattWrite(vec![1, 2])))));
        assert_eq!(parse_ble_peer("2200:mtu:abc"), None);
        assert_eq!(parse_usb_bus("2000:suspend"),
                   Some((2000, Action::UsbBus(fm1_soc::usb::UsbBusAction::Suspend))));
        assert_eq!(parse_usb_bus("2000:reset"),
                   Some((2000, Action::UsbBus(fm1_soc::usb::UsbBusAction::BusReset))));
        assert_eq!(parse_usb_bus("2000:bogus"), None);
        assert_eq!(parse_key_script("1000:PA3:bounce", fm1_soc::Board::PocketAmp),
                   Some(vec![(1000, Action::KeyBounce { id: 2, down: true }),
                             (1150, Action::KeyBounce { id: 2, down: false })]));
        assert_eq!(parse_key_script("1000:PA3:bogus", fm1_soc::Board::PocketAmp), None);
        assert_eq!(parse_ble_peer("2200:bogus"), None);
        assert_eq!(parse_ble_peer("2200:midi:903"), None);
    }

    #[test]
    fn usb_midi_items_parse() {
        assert_eq!(parse_usb_midi("2500:903c64"),
                   Some((2500, Action::UsbMidi { msg: vec![0x90, 0x3c, 0x64] })));
        assert_eq!(parse_usb_midi("2500:903"), None);
        assert_eq!(parse_usb_midi("bogus"), None);
    }

    #[test]
    fn pocket_amp_panel_items_parse() {
        // volume pot is SARADC ch2 on the Pocket AMP, ch4 on the FM-1;
        // adcN addresses a channel directly (battery ch9)
        assert_eq!(parse_key_script("100:pot:700", Board::PocketAmp),
                   Some(vec![(100, Action::Adc { ch: 2, value: 700 })]));
        assert_eq!(parse_key_script("100:pot:700", Board::Fm1),
                   Some(vec![(100, Action::Adc { ch: 4, value: 700 })]));
        assert_eq!(parse_key_script("100:adc9:250", Board::PocketAmp),
                   Some(vec![(100, Action::Adc { ch: 9, value: 250 })]));
        assert_eq!(parse_key_script("900:di:440", Board::PocketAmp),
                   Some(vec![(900, Action::Di { freq: 440, amp: 250 })]));
        assert_eq!(parse_key_script("900:di:440x500", Board::PocketAmp),
                   Some(vec![(900, Action::Di { freq: 440, amp: 500 })]));
        // panel pins tap for 150 ms; an explicit range holds longer
        assert_eq!(parse_key_script("1000:PA3", Board::PocketAmp),
                   Some(vec![(1000, Action::Key { id: 2, down: true }),
                             (1150, Action::Key { id: 2, down: false })]));
        assert_eq!(parse_key_script("1000-2000:PH8", Board::PocketAmp),
                   Some(vec![(1000, Action::Key { id: 4, down: true }),
                             (2000, Action::Key { id: 4, down: false })]));
        assert_eq!(parse_key_script("1000:bogus", Board::PocketAmp), None);
        assert_eq!(parse_key_script("1000:pot:", Board::PocketAmp), None);
        assert_eq!(parse_ble_peer("2200:rx:"), None);
        assert_eq!(parse_usb_midi("2500:"), None);
    }

    #[test]
    fn malformed_items_are_refused_not_panicked_on() {
        // non-ASCII hex used to panic slicing the string at byte 2
        assert_eq!(parse_key_script("0:midi:aéx", Board::PocketAmp), None);
        assert_eq!(parse_ble_peer("0:rx:aéx"), None);
        assert_eq!(parse_usb_midi("0:aéx"), None);
        // odd/empty hex, oversize payloads
        assert_eq!(parse_key_script("0:midi:903", Board::PocketAmp), None);
        assert_eq!(parse_key_script("0:midi:", Board::PocketAmp), None);
        assert_eq!(parse_ble_peer(&format!("0:rx:{}", "aa".repeat(252))), None);
        assert_eq!(parse_usb_midi(&format!("0:{}", "aa".repeat(4097))), None);
        // a hold ending before it starts, a tap at the end of time
        assert_eq!(parse_key_script("2000-1000:PA3", Board::PocketAmp), None);
        assert_eq!(parse_key_script("18446744073709551615:PA3", Board::PocketAmp), None);
        // trailing junk on connect, DI past Nyquist, absurd spin
        assert_eq!(parse_ble_peer("0:connect:extra"), None);
        assert_eq!(parse_key_script("0:di:44100", Board::PocketAmp), None);
        assert_eq!(parse_key_script("0:enc0:-2147483648", Board::Fm1), None);
        // values clamp like fm1-soc's script.rs instead of wrapping
        assert_eq!(parse_key_script("0:pot:9999", Board::PocketAmp),
                   Some(vec![(0, Action::Adc { ch: 2, value: 1023 })]));
        assert_eq!(parse_key_script("0:di:440x9999", Board::PocketAmp),
                   Some(vec![(0, Action::Di { freq: 440, amp: 1000 })]));
    }

    #[test]
    fn script_action_coverage_audit() {
        // every --keys action kind, and the edges around them
        assert_eq!(parse_key_script("0:midi:903c64", Board::Fm1).unwrap().len(), 3);
        assert_eq!(parse_key_script("0:enc6:-2", Board::Fm1),
                   Some(vec![(0, Action::Enc { enc: 6, clicks: -2 })]));
        assert_eq!(parse_key_script("0:SELECT:+3", Board::Fm1),
                   Some(vec![(0, Action::Enc { enc: 0, clicks: 3 })]));
        // K1..K4 are encoder names here (matrix keys are k5..): a bare
        // K1 has no clicks and is refused, not pressed as a key
        assert_eq!(parse_key_script("0:K1:+1", Board::Fm1),
                   Some(vec![(0, Action::Enc { enc: 2, clicks: 1 })]));
        assert_eq!(parse_key_script("0:K1", Board::Fm1), None);
        assert_eq!(parse_key_script("0:k12", Board::Fm1).unwrap()[0].1,
                   Action::Key { id: 12, down: true });
        assert_eq!(parse_key_script("0:n7", Board::Fm1).unwrap()[0].1,
                   Action::Key { id: 21, down: true });
        assert_eq!(parse_key_script("0:C4", Board::Fm1).unwrap()[0].1,
                   Action::Key { id: 21, down: true }, "C4 = n7");
        assert_eq!(parse_key_script("0:PLAY:bounce", Board::Fm1).unwrap()[0].1,
                   Action::KeyBounce { id: 12, down: true });
        // a hold range on an instant action is a typo, not ignored
        for item in ["0-100:midi:90", "0-100:pot:5", "0-100:adc9:5",
                     "0-100:di:440", "0-100:enc0:+1"] {
            assert_eq!(parse_key_script(item, Board::PocketAmp), None, "{item}");
        }
        // out-of-range ids refuse instead of wrapping
        for item in ["0:adc256:5", "0:enc7:+1", "0:k41", "0:n27", "0:di:22060"] {
            assert_eq!(parse_key_script(item, Board::Fm1), None, "{item}");
        }
        assert!(parse_key_script("0:di:22059", Board::PocketAmp).is_some());
        assert!(parse_key_script("0-0:PA3", Board::PocketAmp).is_some(), "zero hold");
    }

    #[test]
    fn wav_header_is_44118_stereo_pcm16() {
        let path = std::env::temp_dir().join(format!("fm1-wav-{}.wav", std::process::id()));
        super::write_wav(path.to_str().unwrap(), &[0, 32767, -32768, 1234]).unwrap();
        let w = std::fs::read(&path).unwrap();
        let _ = std::fs::remove_file(&path);
        assert_eq!(w.len(), 44 + 8);
        assert_eq!(&w[0..4], b"RIFF");
        assert_eq!(u32::from_le_bytes(w[4..8].try_into().unwrap()), 36 + 8);
        assert_eq!(&w[8..16], b"WAVEfmt ");
        assert_eq!(u16::from_le_bytes(w[20..22].try_into().unwrap()), 1, "PCM");
        assert_eq!(u16::from_le_bytes(w[22..24].try_into().unwrap()), 2, "stereo");
        assert_eq!(u32::from_le_bytes(w[24..28].try_into().unwrap()), 44118);
        assert_eq!(u32::from_le_bytes(w[28..32].try_into().unwrap()), 44118 * 4);
        assert_eq!(u16::from_le_bytes(w[32..34].try_into().unwrap()), 4);
        assert_eq!(u16::from_le_bytes(w[34..36].try_into().unwrap()), 16);
        assert_eq!(&w[36..40], b"data");
        assert_eq!(u32::from_le_bytes(w[40..44].try_into().unwrap()), 8);
        assert_eq!(&w[44..], &[0, 0, 0xff, 0x7f, 0x00, 0x80, 0xd2, 0x04]);
    }

    #[test]
    fn parsers_never_panic_on_random_items() {
        // deterministic LCG fuzz over the script-item alphabet
        // (separators, hex, unicode, signs): every parser must
        // answer Some/None, never panic, and bounded when Some
        let alphabet: Vec<char> = "0123456789abcdefxX:-+@~^.,éPAHpotadimclesnry".chars().collect();
        let mut state = 0x1234_5678_9abc_def0u64;
        let mut next = move || {
            state = state.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (state >> 33) as usize
        };
        for _ in 0..20_000 {
            let len = next() % 40;
            let item: String = (0..len).map(|_| alphabet[next() % alphabet.len()]).collect();
            for board in [Board::PocketAmp, Board::Fm1, Board::Smk37] {
                if let Some(actions) = parse_key_script(&item, board) {
                    assert!(actions.len() <= 3125, "{item:?}");
                }
            }
            if let Some((_, Action::BlePeer(fm1_soc::PeerAction::Rx(pkt)))) = parse_ble_peer(&item) {
                assert!(pkt.len() <= 251, "{item:?}");
            }
            if let Some((_, Action::UsbMidi { msg })) = parse_usb_midi(&item) {
                assert!(msg.len() <= 4096, "{item:?}");
            }
        }
    }

    #[test]
    fn cli_errors_name_the_option_and_value() {
        let argv = |v: &[&str]| {
            let a: Vec<String> = std::iter::once("fm1-emu").chain(v.iter().copied())
                .map(str::to_string).collect();
            parse_args_from(&a).err().unwrap_or_default()
        };
        assert!(argv(&["--nope"]).contains("unknown option \"--nope\""), "{}", argv(&["--nope"]));
        assert!(argv(&["--bin"]).contains("--bin needs a value"));
        assert!(argv(&["--bin", "x", "--board", "bogus"]).contains("bad --board value \"bogus\""));
        assert!(argv(&["--bin", "x", "--clock-mhz", "0"]).contains("1..=1000"));
        assert!(argv(&["--bin", "x", "--entry", "xyz"]).contains("bad --entry value \"xyz\""));
        assert!(argv(&["--bin", "x", "--snap", "10,abc"]).contains("bad --snap value \"abc\""));
        assert!(argv(&[]).contains("no firmware"));
        // silently-ignored combinations are named usage errors now
        assert!(argv(&["--bin", "x", "--fwsc", "y"]).contains("alternatives"));
        assert!(argv(&["--fwsc", "y", "--raw-flash", "c.bin"]).contains("--raw-flash cannot"));
        assert!(argv(&["--fwsc", "y", "--flash", "c.bin"]).contains("--flash cannot"));
        assert!(argv(&["--bin", "x", "--syx", "b.syx"]).contains("--syx needs --fwsc"));
        assert!(argv(&["--fwsc", "y", "--syx", "b.syx"]).is_empty());
        assert!(argv(&["--fwsc", "y", "--entry", "02000120"]).contains("--entry is the package's"));
        // and a full valid line still parses, aliases included
        let a: Vec<String> = ["fm1-emu", "--bin", "x", "--board", "pocketamp",
                              "--mhz", "360", "--fast", "--ms", "100"]
            .iter().map(|s| s.to_string()).collect();
        let args = parse_args_from(&a).expect("valid argv");
        assert_eq!(args.clock_mhz, Some(360));
    }

    #[test]
    fn usage_lists_every_option_and_env_knob() {
        // --help completeness, pinned: every option the parser accepts
        // and every env knob that changes a run is named in USAGE
        for opt in ["--bin", "--fwsc", "--flash", "--raw-flash", "--syx", "--entry",
                    "--steps", "--ms", "--ram", "--quiet", "--flaky-core1", "--seed",
                    "--cpu1-survives", "--fast", "--board", "--clock-mhz", "--mhz",
                    "--flash-chip", "--usb", "--usb-data", "--usb-midi", "--usb-editor",
                    "--usb-bus", "--keys", "--ble-peer", "--wav", "--flash-out",
                    "--snap", "--dump", "--trace", "--break-pc", "--watch",
                    "--list", "--describe", "--check-decode", "--sem-run",
                    "--exec-check", "--coverage", "--version", "--help"] {
            assert!(USAGE.contains(opt), "{opt} missing from --help");
        }
        for env in ["FM1_BREAK_MAX", "FM1_BREAK_PCS", "FM1_TRACE_RANGE", "FM1_HIST_TOP",
                    "FM1_LIST_END", "FM1_IRQ_TRACE", "FM1_DUAL_TRACE", "FM1_FLASH_TRACE",
                    "FM1_LCD_TRACE", "FM1_AUDIO_TRACE", "FM1_GPIO_TRACE", "FM1_BLE_TRACE",
                    "FM1_RESET_TRACE", "FM1_TRACE", "FM1_FLASH_CUT", "FM1_ADC_QUIET",
                    "FM1_NO_LOOPSKIP", "FM1_STRICT", "FM1_STRICT_LOG", "FM1_FWSC_XIP",
                    "FM1_FWSC_DIR", "FM1_NO_BLOCKS", "FM1_NO_JIT", "FM1_SUPERVISOR_START",
                    "FM1_NO_RAM_BLOCKS", "FM1_USB_TRACE", "FM1_USB_SIE_NS",
                    "FM1_LCD_TIMED", "FM1_LCD_INSTANT"] {
            assert!(USAGE.contains(env), "{env} missing from --help");
        }
    }

    #[test]
    fn names_are_the_boards_own() {
        for name in ["ARP", "FX", "SEQ"] {
            let smk = fm1_soc::smk::key_id(name);
            assert!(smk.is_some(), "{name} is an SMK-37 button");
            assert_eq!(first_key(&format!("100:{name}"), Board::Smk37), smk, "{name} on an SMK-37");
            assert_eq!(first_key(&format!("100:{name}"), Board::Fm1), fm1_soc::periph::key_id(name), "{name} on an FM-1");
        }
    }
}
