# Contributing to FLIPSIDE

Thanks for helping. FLIPSIDE is original, clean-room, open-source
firmware for the M-VAVE / Donner Pocket AMP (JieLi AC791N), proven in
emulators before any hardware is touched. A few rules keep it that way.

## Ground rules

- **Clean-room only.** Never copy code, assets, preset names or voicings
  from stock, Onyx, Pendel, UltraRig or any other firmware. Public
  feature descriptions and hardware facts are fine; implementations must
  be original. `pendel-bsp` hardware facts are reused under MPL-2.0 with
  PA-MOD attribution — keep that attribution intact.
- **No firmware binaries.** Never commit stock `.fwsc`/`.ufw`/`.bin`
  images or extracted vendor material. They are gitignored; supply your
  own locally for emulator work.
- **Flash safety is a hard gate.** FLIPSIDE has never been flashed.
  Never write real flash without a verified 1 MiB backup and a rehearsed
  recovery path — see
  [`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md).
  Pull requests that weaken that gate will not be merged.
- **English in the repo** — code, comments, docs, UI strings and commit
  messages.
- **Honest status.** Emulator-proven is not hardware-proven. Mark
  unverified paths `UNVERIFIED` in docs and UI, and do not inflate the
  coverage table in the README: percentages count working, tested
  behavior, with the derivation shown.
- **Design language:** cyan/teal on slate, no red. Amber means warning.

## Building and testing

Firmware (host emulator + test suites):

```bash
cd firmware
make emu            # host emulator
make WERROR=1 test  # full host test suites — must pass
make test-sanitize  # sanitizer builds
make analyze        # static analysis
make invariants     # base invariant checks
```

Editor (single file, no build step):

```bash
node --test editor/tests/editor.test.mjs
# then open editor/flipside-editor.html in a browser (mock device built in)
```

Chip emulator:

```bash
cd emulator
cargo test --release
```

One portable source tree serves PC and chip: keep hardware-specific code
behind the HAL in `firmware/hal/` so everything else stays host-testable.

## Pull requests

- Keep changes small and atomic; one concern per commit.
- Add or update tests for behavior changes, and update the matching doc
  in `firmware/docs/` (index: [`firmware/docs/README.md`](firmware/docs/README.md)).
- Run `make WERROR=1 test` (and the editor/emulator suites when you touch
  those trees) before opening the PR, and say what you ran.
- Commit messages: `type(scope): short imperative summary`, e.g.
  `feat(morph): per-block mask/amount`. Explain *why* in the body when it
  is not obvious, including honest limits.
- By contributing you agree your work is licensed under the license of
  the tree you touch: GPL-3.0-only for `firmware/` and `editor/`, MIT for
  `emulator/` (see each tree's `LICENSE`).

## Versioning

Semantic Versioning; the root `VERSION` file is the single source
of truth, mirrored into the firmware, editor, README and
`CHANGELOG.md` (editor tests fail on drift). Add a changelog entry
under `[Unreleased]` for user-visible changes. Tags and releases
follow [`firmware/docs/releasing.md`](firmware/docs/releasing.md)
and need Pedro's explicit authorization — never tag as a side
effect of a normal push.

## Reporting bugs

Open a GitHub issue with: what you ran (host emulator, chip emulator or
editor), the exact command or steps, expected vs actual behavior, and
logs/frames where relevant. For anything security-sensitive, see
[`SECURITY.md`](SECURITY.md) instead. Please follow the
[Code of Conduct](CODE_OF_CONDUCT.md).
