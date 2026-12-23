//! fm1-emu as a script runs it: its exit status, and the files it was asked for.
//!
//! The image is zeroed memory: `nop`s, and after 24 of them the run halts ("nop slide"); fewer
//! steps end at the step limit.

use std::path::{Path, PathBuf};
use std::process::{Command, Output};

/// A new folder for a test, with `zeros.bin` in it.
fn scratch(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("fm1-emu-cli-{tag}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("zeros.bin"), [0u8; 256]).unwrap();
    dir
}

/// fm1-emu on the zeroed image, run in `dir` (where `work/` is, or is not).
fn emu(dir: &Path, args: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_fm1-emu")).current_dir(dir).args(["--bin", "zeros.bin"]).args(args).output().unwrap()
}

fn text(b: &[u8]) -> String {
    String::from_utf8_lossy(b).into_owned()
}

#[test]
fn a_halt_exits_1_and_the_step_limit_0() {
    let dir = scratch("status");
    let halted = emu(&dir, &["--steps", "100"]);
    assert!(text(&halted.stdout).contains("halt reason:"), "{}", text(&halted.stdout));
    assert_eq!(halted.status.code(), Some(1));
    let ran = emu(&dir, &["--steps", "10"]);
    assert!(text(&ran.stdout).contains("step limit"), "{}", text(&ran.stdout));
    assert_eq!(ran.status.code(), Some(0));
    std::fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn fast_runs_the_block_runner_and_still_reports_a_halt() {
    let dir = scratch("fast");
    std::fs::create_dir_all(dir.join("work")).unwrap();
    // the block runner: the same step limit and halt, without per-instruction counts
    let ran = emu(&dir, &["--fast", "--steps", "10", "--snap", "0"]);
    assert!(text(&ran.stdout).contains("step limit"), "{}", text(&ran.stdout));
    assert!(text(&ran.stdout).contains("audio halves"), "{}", text(&ran.stdout));
    assert!(dir.join("work/lcd_0.bmp").exists(), "the snapshot asked for");
    assert_eq!(ran.status.code(), Some(0));
    let halted = emu(&dir, &["--fast", "--steps", "100000"]);
    assert!(text(&halted.stdout).contains("halt reason:"), "{}", text(&halted.stdout));
    assert_eq!(halted.status.code(), Some(1));
    std::fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn quiet_still_writes_the_wav_and_the_screen_and_says_why_it_halted() {
    let dir = scratch("quiet");
    std::fs::create_dir_all(dir.join("work")).unwrap();
    let out = emu(&dir, &["--steps", "100", "--quiet", "--wav", "out.wav", "--dump", "1c00000", "8"]);
    assert_eq!(out.status.code(), Some(1));
    let wav = std::fs::read(dir.join("out.wav")).expect("the WAV asked for");
    assert_eq!(&wav[..4], b"RIFF");
    assert!(dir.join("work/lcd.bmp").exists(), "the screen at the end");
    // the reason on stderr, with the halting core's registers; stdout stays the dump's
    let (said, dump) = (text(&out.stderr), text(&out.stdout));
    assert!(said.contains("halt reason:") && said.contains("r15="), "{said}");
    assert!(!dump.contains("halt reason") && dump.contains("dump 0x01c00000 (8 words):"), "{dump}");
    assert!(!dump.contains("stopped after"), "--quiet: no report\n{dump}");
    std::fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn a_file_that_cannot_be_written_is_said_and_exits_1() {
    let dir = scratch("unwritable");
    // (no halt: only the files fail) a WAV into a folder that is not there
    let out = emu(&dir, &["--steps", "10", "--wav", "nowhere/out.wav"]);
    assert!(text(&out.stderr).contains("cannot write nowhere/out.wav"), "{}", text(&out.stderr));
    assert_eq!(out.status.code(), Some(1));
    // --snap writes work/lcd_<ms>.bmp, and here there is no work/
    let out = emu(&dir, &["--steps", "10", "--quiet", "--snap", "0"]);
    assert!(text(&out.stderr).contains("cannot write work/lcd_0.bmp"), "{}", text(&out.stderr));
    assert_eq!(out.status.code(), Some(1));
    // with work/ there, the same run is fine
    std::fs::create_dir_all(dir.join("work")).unwrap();
    let out = emu(&dir, &["--steps", "10", "--quiet", "--snap", "0"]);
    assert!(dir.join("work/lcd_0.bmp").exists());
    assert_eq!(out.status.code(), Some(0), "{}", text(&out.stderr));
    std::fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn bad_pocket_amp_arguments_are_refused() {
    let dir = scratch("badargs");
    // usage errors exit 2; a bad script item is named and exits 1
    for args in [
        vec!["--clock-mhz", "0"],
        vec!["--clock-mhz", "1001"],
        vec!["--clock-mhz", "fast"],
        vec!["--board", "pocketampx"],
    ] {
        let out = emu(&dir, &args);
        assert_eq!(out.status.code(), Some(2), "{args:?}: {}", text(&out.stderr));
    }
    for args in [
        vec!["--board", "pocketamp", "--keys", "1000:bogus"],
        vec!["--ble-peer", "1000:bogus"],
        vec!["--ble-peer", "1000:midi:903"],
        vec!["--usb-midi", "1000:903"],
        // non-ASCII hex: a named bad item (exit 1), not a panic (101)
        vec!["--keys", "0:midi:aéx"],
        vec!["--ble-peer", "0:rx:aéx"],
        vec!["--usb-midi", "0:aéx"],
        vec!["--board", "pocketamp", "--keys", "2000-1000:PA3"],
    ] {
        let out = emu(&dir, &args);
        assert_eq!(out.status.code(), Some(1), "{args:?}: {}", text(&out.stderr));
        assert!(text(&out.stderr).contains("error: bad"), "{args:?}: {}", text(&out.stderr));
    }
    // resource caps: a dump past a million words, more than 1024
    // snapshots, and a firmware file past 16 MiB are refused
    let out = emu(&dir, &["--dump", "1c00000", "1000001"]);
    assert_eq!(out.status.code(), Some(2), "dump cap: {}", text(&out.stderr));
    let snaps = vec!["0"; 1025].join(",");
    let out = emu(&dir, &["--snap", &snaps]);
    assert_eq!(out.status.code(), Some(2), "snap cap: {}", text(&out.stderr));
    std::fs::write(dir.join("big.bin"), vec![0u8; 16 * 1024 * 1024 + 1]).unwrap();
    let out = emu(&dir, &["--bin", "big.bin", "--steps", "10"]);
    assert_eq!(out.status.code(), Some(1), "file cap: {}", text(&out.stderr));
    assert!(text(&out.stderr).contains("more than"), "{}", text(&out.stderr));
    // the same shapes, valid, run: board clock line reports 360 MHz
    let out = emu(&dir, &["--board", "pocketamp", "--steps", "10",
                          "--keys", "0:pot:700,0:adc9:250", "--ble-peer", "0:connect"]);
    assert_eq!(out.status.code(), Some(0), "{}", text(&out.stderr));
    assert!(text(&out.stdout).contains("clock 360 MHz"), "{}", text(&out.stdout));
    let out = emu(&dir, &["--board", "pocketamp", "--clock-mhz", "240", "--steps", "10"]);
    assert!(text(&out.stdout).contains("clock 240 MHz"), "pinned clock: {}", text(&out.stdout));
    std::fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn a_snapshot_past_the_end_is_named_and_exits_1() {
    let dir = scratch("snap-past-end");
    std::fs::create_dir_all(dir.join("work")).unwrap();
    let out = emu(&dir, &["--steps", "10", "--quiet", "--snap", "999999"]);
    assert_eq!(out.status.code(), Some(1), "{}", text(&out.stderr));
    assert!(text(&out.stderr).contains("never reached"), "{}", text(&out.stderr));
    assert!(text(&out.stderr).contains("work/lcd_999999.bmp"), "{}", text(&out.stderr));
    assert!(!dir.join("work/lcd_999999.bmp").exists());
    std::fs::remove_dir_all(&dir).unwrap();
}
