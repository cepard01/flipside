# Releasing FLIPSIDE

How FLIPSIDE is versioned, tagged and published. Nothing in this
doc authorizes a tag, a push or a flash by itself: each of those
needs Pedro's explicit go for that specific release.

## Version scheme

[Semantic Versioning 2.0.0](https://semver.org/), `vMAJOR.MINOR.PATCH`
tags. The single source of truth is the root [`VERSION`](../../VERSION)
file; it is mirrored into `firmware/include/flip_version.h` (shown
on the SYSTEM screen next to the git hash), the web editor header
and diagnostics, the README badge and [`CHANGELOG.md`](../../CHANGELOG.md).
The editor test suite fails if the mirrors drift from `VERSION`.

Current candidate: **v0.9.0-alpha.1** (unreleased, untagged).

Why this number:

- **0.x** - pre-1.0. The public surface (editor protocol, preset
  and backup formats, panel UX) may still change between minors,
  and no build has run on real hardware.
- **0.9** - feature-complete against the honest ~80% stock-coverage
  table plus beyond-stock features (morph, NAM, looper, drums,
  KEYS, automation); what is missing is hardware proof, not scope.
- **-alpha.N** - emulator-proven only. The suffix drops only after
  a build is flashed on a backed-up unit, recovery is rehearsed
  and the hardware paths (LCD, USB, BLE radio, codec, battery)
  are verified on the device.

Bump rules while pre-1.0:

| Change | Bump |
|---|---|
| Breaking editor-protocol / preset / backup format change | MINOR |
| New feature, new model, new screen | MINOR |
| Bug fix, voicing tweak, doc/test only | PATCH |
| Emulator-only iteration toward hardware proof | `-alpha.N` increment |

`1.0.0` is reserved for the first hardware-proven release: flashed
from a verified 1 MiB backup, recovery rehearsed, radio-off public
build, BLE as a user build with BTIF calibration preserved.

## Tag plan

Tags are annotated, one per published release, named exactly
`v` + the contents of `VERSION`:

```bash
# only with Pedro's explicit authorization for this release
git tag -a v0.9.0-alpha.1 -m "FLIPSIDE v0.9.0-alpha.1 (alpha, emulator-proven, not flashed)"
git push origin v0.9.0-alpha.1
```

- No tag exists yet. Creating or pushing one is a release action,
  never a side effect of a normal push to `main`.
- A tag must point at the exact commit the release notes describe,
  with a clean tree and the full test matrix green at that commit.
- Pre-releases (`-alpha.N`, later `-beta.N`) are marked
  "pre-release" on GitHub and never ship a flashable image until
  the flash gate in `flash-safety.md` is satisfied.

## Release checklist

Extends `release-checklist.md`; all boxes, in order:

1. [ ] `VERSION`, `flip_version.h`, editor, README badge and
       `CHANGELOG.md` agree (editor tests enforce this).
2. [ ] Changelog: move `[Unreleased]` into the new version section
       with the release date; keep the honest-limits block current.
3. [ ] `make WERROR=1 test`, editor tests and emulator tests green
       at the tagged commit; coverage table re-derived, not copied.
4. [ ] Release notes drafted from the template below, with the
       not-flashed / UNVERIFIED status stated up front while it
       remains true.
5. [ ] Pedro authorizes the tag (and any image publication)
       explicitly; only then tag and push the tag.

## Draft release notes - v0.9.0-alpha.1

> **FLIPSIDE v0.9.0-alpha.1 - first versioned alpha. Emulator-proven, NOT
> flashed, NOT hardware-proven. Do not flash this build.**
>
> Original clean-room firmware for the M-VAVE / Donner Pocket AMP
> (JieLi AC791N): 80 named live/worship factory presets x 4 scenes
> with install choice (FLIPSIDE stock or your own backup, incl.
> approximate stock-backup import), A<->B morph, NAM A2-Lite
> captures (dedicated + in-chain lite, 6-capture library), looper
> + drums + metronome, harmonizer/whammy, KEYS synth with
> auto-entering dedicated mode, assignable automation, USB-MIDI +
> audio + editor protocol, single-file web editor with library,
> share bundles and full backup/restore v3, and an original BLE
> stack proven in loopback (public build: radio off; BLE is a
> user build, BTIF calibration fenced).
>
> Honest status: ~80% stock coverage by tested emulator behavior;
> LCD/USB/BLE-radio/codec/battery UNVERIFIED on hardware. Flashing
> stays locked until two identical 1 MiB backups exist and
> recovery is rehearsed - losing the per-unit Bluetooth
> calibration can disable BT permanently.
>
> Full detail: `CHANGELOG.md`, README coverage table,
> `firmware/docs/parity-map.md`.
