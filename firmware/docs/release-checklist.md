# Release checklist (base gate for any future release)

Versioning, tag plan and draft notes: [`releasing.md`](releasing.md).
Nothing here authorizes a tag, a push or a flash by itself: each
needs Pedro's explicit go for that specific action. Current
candidate: v0.9.0-alpha.1 (unreleased, untagged, never flashed;
`1.0.0` is reserved for the first hardware-proven release).

## Every merge to main
- [ ] `make check` green (firmware/): clean -Werror build, host
      unit/fuzz/long-run tests, ASan/UBSan, invariants, static
      analysis (cppcheck when installed, GCC `-fanalyzer`
      fallback so it is never silently skipped)
- [ ] Editor tests green: `node --test editor/tests/editor.test.mjs`
      (42 tests: protocol/mock loopback, fake WebMIDI/WebUSB,
      SysEx cap, headless DOM smoke; version/PID/name drift
      guards against the firmware sources)
- [ ] Test matrix honest: `make test-matrix` (firmware/) reports
      PASS/FAIL/SKIP per stage — a missing JieLi/cargo/node
      toolchain is a named SKIP, never a silent pass; chip-*
      stages (realtime/morph/switch/tools/usb/usb-audio/nam/
      chord/roundtrip) run a freshly built bin, never a stale one
- [ ] Headless emulator smoke: deterministic frame dump
      (`--dump-screens` walks all 22 screens, mode-asserted,
      inside `make test`)
- [ ] No heap / libm transcendentals / unbounded loops in audio path
- [ ] New state statically allocated, size documented in
      architecture.md / memory-map.md (POOL/BSS budgets gated)
- [ ] English, GPL-3.0-only, original code (reference projects
      are clean-room only; pendel-bsp MPL-2.0 with attribution)
- [ ] CHANGELOG `[Unreleased]` updated for user-visible changes

## Every tagged release
- [ ] `VERSION`, `firmware/include/flip_version.h`, editor,
      README badge and `CHANGELOG.md` agree (editor tests fail
      on drift); changelog `[Unreleased]` moved into the new
      version section with the release date
- [ ] Full test matrix green at the exact tagged commit
      (coverage table re-derived, not copied)
- [ ] `.fwsc` built from a clean tree, `--verify` +
      `--simulate-install` pass, SHA-256 published
- [ ] Reproducible build check: two clean builds, identical
      hashes (version stamp is git hash, never a timestamp)
- [ ] Public build keeps the BLE radio off (BLE is a user build;
      BTIF calibration fenced — see
      [`bluetooth-calibration.md`](bluetooth-calibration.md))
- [ ] Pedro authorizes the tag (and any image publication)
      explicitly; only then tag and push the tag

## Before ANY hardware flash (hard blockers, all required)
- [ ] SFC codec proven against a captured vendor vector / the
      real loader (codec is implemented opt-in `--encrypt`, but
      unproven and the container is not the vendor UFW — see
      [`flash-safety.md`](flash-safety.md); do not flash)
- [ ] pi32v2 cross-build with the JieLi toolchain, size fits the
      app area (done in emulator; re-verify at the flash commit)
- [ ] Two compared, identical 1 MiB flash backups of the target
      unit, with the protected-region (BTIF/OTP/USR/key_mac)
      SHA-256 recorded; blank-BTIF images refused
- [ ] Recovery rehearsed: jl-uboot-tool + RP2040 transporter
- [ ] Hardware QA plan ready (dumps/hashes, USB telemetry,
      screen photos, recordings, checklist exported for review)
- [ ] Pedro's explicit go for that specific flash
