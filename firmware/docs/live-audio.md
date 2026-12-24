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
# Default devices, auto channel (loudest duplicated), preset P02:
./build/flipside_emu --live --preset 2
# Explicit interface (plughw: resamples 48 kHz -> 44118 Hz):
./build/flipside_emu --live --input-device plughw:1,0 --output-device plughw:1,0 --preset 2
# Force a channel, add input trim, faster meter:
./build/flipside_emu --live --live-channel right --live-gain 12 --live-meter 0.5
./build/flipside_emu --live --live-channel stereo
# What PCM names exist?
./build/flipside_emu --list-audio-devices
# Smoke test without hardware: loop a WAV through the live path:
./build/flipside_emu --live-mock di.wav --preset 1
./build/flipside_emu --headless --frames 90 --live-mock di.wav
```

List devices with `arecord -l` / `aplay -l` /
`--list-audio-devices`. `--input-live` is an alias for `--live`.
`--preset N` is 1-based like the pedal (2 = P02, range 1..80), same as `--di/--render`.

## No signal? Read the meter first

Every second (default) the emulator logs the raw input level per
channel, before gain:

```
emu: live meter in L [----------] -99.0 dBFS (0) R [########--] -12.2 dBFS (7999) sel=auto(right) gain +0.0 dB ring 64 f underruns 0 dropped 0 clipped 0
```

- **Both channels -99 dBFS / silent WARNING:** frames arrive but
  carry silence — on PipeWire (CachyOS) `default` is usually the
  microphone or a muted source, **not** your pedalboard/interface.
  Check outside the emulator first:
  `arecord -l`, `wpctl status`, `pactl list short sources`, then
  `pw-record /tmp/di.wav` (play, Ctrl-C) and `aplay /tmp/di.wav`.
  If that records your guitar, pick the card explicitly:
  `--input-device plughw:CARD,DEV` (numbers from `arecord -l`).
- **Zero frames WARNING:** capture opened but delivers nothing —
  wrong/muted source or device busy; same checks as above.
- **Capture open failed (stage + snd_strerror logged per attempt):**
  the emulator tries S16 stereo 44118/48000/44100, S16 mono, then
  S24/S32 stereo 48000, then falls back to the `pipewire`, `pulse`
  and `default` PCMs. `Device or resource busy` on `plughw:1,0`
  usually means PipeWire owns the card — use
  `--input-device pipewire` and set the Pocket AMP as the default
  source (`wpctl status`, then `wpctl set-default ID` with the
  source id), or check `arecord -l` whether capture is on another
  device (`plughw:1,1`).
- **One channel alive:** `--live-channel auto` (default) already
  duplicates the loudest; force `left`/`right` if auto guesses
  wrong with a stereo source.
- **Level very low (e.g. -45 dBFS):** raise the interface gain
  first, then `--live-gain 12` (range -24..+36 dB, clipping counted
  in the meter).
- **Rate WARNING (48000 != 44118):** `hw:` bypasses resampling and
  the ring fills/starves; use `plughw:CARD,DEV` or `default`.
- Mono capture devices are accepted and duplicated; actual
  channels/rate/period/buffer granted by ALSA are logged at open.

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
- Format is S16_LE, 1-2 capture channels, native 44118 Hz. With
  `default`/`plughw:` ALSA resamples transparently; with `hw:` a
  device that cannot do 44118 Hz runs at its nearest rate and the
  emulator warns (pitch/ring drift). Prefer `plughw:` for a
  specific interface unless it natively accepts 44118 Hz.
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
  24-bit capture (S16_LE), channel mapping is auto/left/right/stereo.
- Not measured on Pedro's interface yet: real round-trip latency
  and xrun behaviour are UNVERIFIED until played through hardware.
- Feedback warning: live input + speakers + high gain = feedback,
  same as a real pedalboard. Start with master low / headphones.

Headless note: without a playback device the pump runs a fixed cadence faster than real time, so `--live-mock` underruns there are expected; with a real output device the pump is gated by ALSA and underruns should stay near zero.
