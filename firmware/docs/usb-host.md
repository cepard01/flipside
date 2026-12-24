# USB OTG / host mode: research + model (block H)

Portable model: `include/flip_usb_host.h` + `app/flip_usb_host.c`,
pinned by `tests/flip_usb_host_test.c` (virtual-bus device
fixture). The shipped firmware remains a USB **device**; host
mode is gated on hardware facts nobody has traced yet, and the
CONNECT screen says so (`USB HOST / GATED`).

## Why host mode is wanted

A wired USB-MIDI footswitch/keyboard without BLE (Chocolate
Plus over cable, a MIDI keyboard into KEYS mode), and possibly
mass storage for IR/backup files. All of those need the Pocket
AMP to be the USB host: source VBUS, detect the ID pin, and
drive the MUSB core in host mode.

## What is known

- The USB block is a Mentor MUSB full-speed core behind JieLi's
  register window at `0x11800` (CON0/CON1 indirect SIE access,
  endpoint buffer address registers, D+ pull-up in
  `USB_IO_CON0` bit 6). The FLIPSIDE device stack over it
  (`hal/flip_usb_jieli.c`) enumerates and moves MIDI + UAC1
  audio in the chip emulator; electrical behaviour is
  UNVERIFIED on hardware (docs/hal-status.md).
- The JieLi window **remaps** the classic MUSB byte map:
  INTRUSB is SIE index 6 here, not `0x0A`; INTRTX/INTRRX and
  their enables are likewise shifted (see `hal/flip_usb_jieli.c`
  and `emulator/crates/fm1-soc/src/usb.rs`). Classic host-mode
  registers (DEVCTL `0x60`, TXTYPE/RXTYPE, host CSR bits,
  frame number) therefore cannot be assumed at textbook
  offsets, and the emulator models no host-mode registers.
- The Pendel BSP contains a USB host mode, explicitly
  beta/experimental: opt-in behind explicit calls, forced off
  in its loaders (`FELUCCA_USB_HOST=0`), with its own doc
  stating the BSP adaptation and output path still need
  physical testing (reverse-engineering/notes/
  01-pendel-platform.md, sections 9-10). That is evidence the
  silicon can do it, not evidence this board can.
- No VBUS sense is wired in the device stack (presence is
  probed by whether the SIE answers), and our device
  descriptor advertises bus-powered 100 mA: nothing in the
  current design sources 5 V downstream.

## What is not known (the facts gate)

`flip_usb_host_facts_t` names exactly these, all unknown by
default, each individually blocking host mode:

| Fact | Why it matters | How to learn it |
|---|---|---|
| ID pin readable + grounded | OTG role detection; without it role must be forced, risking two hosts on one cable | Board inspection / continuity, GPIO trace in emulator against stock |
| VBUS drive + current budget | A downstream device needs 5 V; the cell + regulator may not source it | Schematic/board inspection, bench measurement with a load |
| Host SIE register map | Enumeration/transfers are impossible without DEVCTL/host CSR equivalents | Trace Pendel/stock host code paths in the chip emulator, extend `usb.rs` model first |

Until all three are known, `flip_usb_host_enumerate` refuses
before any bus traffic. This is deliberate: driving VBUS or
the PHY on guesses can damage the unit or the attached device.

## The portable model (done, tested)

- **Facts gate** with named blockers (ID unknown/floating,
  VBUS unknown/none, host regs unknown, device over VBUS
  budget); facts withdrawn while ready releases to DEVICE.
- **Descriptor parser**: device + configuration walk with
  every length bounds-checked (truncation matrix in tests),
  plan = VID/PID, EP0 size, config value, max power,
  self-powered, MIDI streaming bulk pair, HID/MSC/audio
  presence. Malformed chains are refused, never guessed.
- **Enumeration sequencer** over a virtual-bus callback
  interface (the shape the chip HAL would implement):
  device descriptor 8 B, SET_ADDRESS, full device,
  configuration head + full, parse, VBUS budget check
  (refused before SET_CONFIGURATION), SET_CONFIGURATION.
  Bounded NAK retry; stall/disconnect counted, role to
  HOST_ERROR, release returns to DEVICE.
- **MIDI data path**: bulk IN poll split into 4-byte event
  packets for the same app handlers as device-mode MIDI
  (non-multiple-of-4 dropped whole and counted), bulk OUT
  send with bounded NAK retry.

## Path to real host mode

1. Extend the chip emulator's USB model with host-mode
   registers as traced from Pendel/stock behaviour (never
   invented offsets), so enumeration can be proven there
   like device mode was.
2. Board facts: ID pin, VBUS source and budget, pull-downs.
3. HAL implementation of the virtual-bus callbacks over the
   traced registers; supply the facts; CONNECT row flips
   from GATED to the live role.
4. Only then: class drivers beyond MIDI (HID, mass storage)
   on top of the same enumeration plan.

Still UNVERIFIED: everything electrical, the host register
map, whether the connector even exposes ID/VBUS for host
use, and downstream power behaviour on battery.
