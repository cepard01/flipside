# Live audio — host emulator as a real pedalboard

`--live` turns the host emulator (`firmware/emu/flip_emu.c`) into a
pedalboard: guitar in through ALSA, the **same** app/DSP chain the
chip runs, processed audio out through ALSA, LCD/buttons in the X11
window. The chip emulator (`emulator/`) is unchanged — it injects
synthetic DI (`di:440`) for firmware validation; live playing belongs
to the host emulator, where the DSP source is identical.

## Usage

```bash
cd firmware && make emu
# Default devices, DI on channel 1 (left, duplicated), preset P02:
./build/flipside_emu --live --preset 1
# Explicit interface, lowest latency (hw: = no ALSA plug layer):
./build/flipside_emu --live --input-device hw:2,0 --output-device hw:2,0
# Guitar on channel 2, or true stereo in:
./build/flipside_emu --live --live-channel right
./build/flipside_emu --live --live-channel stereo
# Smoke test without hardware: loop a WAV through the live path:
./build/flipside_emu --live-mock di.wav --preset 1
./build/flipside_emu --headless --frames 90 --live-mock di.wav
```

List devices with `arecord -l` / `aplay -l`. `--input-live` is an
alias for `--live`. `--preset N` is 0-based (1 = P02), same as
`--di/--render`.

## How it works

```
ALSA capture (thread) --32-frame periods--> ring (4096 frames)
  -> main loop pops exact 32-frame blocks -> flip_app_process_block
  -> ALSA playback
```

- Capture runs on its own thread (`snd_pcm_wait` + `snd_pcm_readi`),
  never blocking the UI/DSP pump. The ring
  (`emu/flip_live_ring.h`) is mutex-protected only around the copy.
- Overflow drops the **oldest** frames: latency stays bounded
  instead of growing. Underrun emits one silent block (counted),
  never a partial/stale block and never tone mixed under the guitar.
- On exit it logs `live stats pushed/popped/dropped/underruns` and
  the ring occupancy in ms — use dropped/underruns to tune devices.
- Format is S16_LE stereo at the native 44118 Hz. With `default`
  (plug) ALSA resamples transparently; with `hw:` a device that
  cannot do 44118 Hz runs at its nearest rate and the emulator logs
  the mismatch (pitch/latency drift). Prefer `default` unless you
  need the latency and your interface accepts the rate.
- **Fallback:** if live capture cannot open (no device, busy, no
  ALSA build), the emulator logs it and feeds the synthetic `--tone`
  DI riff instead of dying. `--live-mock` bypasses devices entirely.

## Latency

Budget at 44118 Hz: capture period 32 frames ≈ 0.7 ms, DSP block
32 ≈ 0.7 ms, playback buffer 256 frames ≈ 5.8 ms ceiling, plus
whatever the ring holds (watch the stats; a healthy setup hovers at
a few blocks). The 4096-frame ring (~93 ms) is a ceiling for
drop-oldest, not the operating point. For lower latency use `hw:`
devices, a wired interface (not Bluetooth), and close other audio
apps; clicks usually mean period/buffer too small for the device —
fall back to `default`.

## Limits (honest)

- Linux/ALSA only; no PortAudio/Windows/macOS path yet.
- No sample-rate conversion of our own (ALSA plug does it), no
  24-bit capture (S16_LE), channel mapping is left/right/stereo.
- Not measured on Pedro's interface yet: real round-trip latency
  and xrun behaviour are UNVERIFIED until played through hardware.
- Feedback warning: live input + speakers + high gain = feedback,
  same as a real pedalboard. Start with master low / headphones.

Headless note: without a playback device the pump runs a fixed cadence faster than real time, so `--live-mock` underruns there are expected; with a real output device the pump is gated by ALSA and underruns should stay near zero.
