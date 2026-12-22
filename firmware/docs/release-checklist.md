# Release checklist (base gate for any future release)

## Every merge to main
- [ ] `make check` green: -Werror build, unit/fuzz/long-run tests,
      ASan/UBSan, static analysis (cppcheck when installed, GCC
      `-fanalyzer` fallback so it is never silently skipped)
- [ ] Headless emulator smoke: deterministic frame dump (cmp identical)
- [ ] No heap / libm transcendentals / unbounded loops in audio path
- [ ] New state statically allocated, size documented in architecture.md
- [ ] English, GPL-3.0-only, original code

## Every tagged release
- [ ] Version bump + changelog entry
- [ ] `.fwsc` built from a clean tree, `--verify` + `--simulate-install`
      pass, SHA-256 published
- [ ] Reproducible build check: two clean builds, identical hashes
      (version stamp is git hash, never a timestamp)
- [ ] Coverage report reviewed (flip_fx.c target >= 95% lines)

## Before ANY hardware flash (hard blockers, all required)
- [ ] SFC encryption understood and verified against the real loader
      (currently NOT implemented; packages are plaintext — do not flash)
- [ ] pi32v2 cross-build with the JieLi toolchain, size fits app area
- [ ] Two compared 1 MiB flash backups of the target unit
- [ ] Recovery rehearsed: jl-uboot-tool + RP2040 transporter
- [ ] Pedro's explicit go for that specific flash
