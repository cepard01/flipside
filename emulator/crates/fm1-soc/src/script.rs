//! Shared benchmark input script, scheduled on the emulated clock.
use crate::{Action, Soc};

/// The most actions one script may queue (a benchmark script is
/// dozens; this only stops a malformed one from growing without
/// bound — the excess is dropped, as malformed items already are).
const SCRIPT_MAX: usize = 100_000;

pub fn queue(soc: &mut Soc, keys: &str) {
    for k in keys.split(',') {
        if soc.periph.script.len() >= SCRIPT_MAX {
            break;
        }
        if let Some((t, rest)) = k.split_once(':') {
            // `ms:mHEX` sends MIDI bytes into the MIDI IN jack (`ms:m903c64` = note on C4).
            // Byte-wise hex: slicing at byte offsets panics inside a
            // multi-byte character (`m` + `aéx`); odd/non-hex drops.
            if let Some(hex) = rest.trim().strip_prefix('m') {
                if let Ok(t) = t.trim().parse::<u64>() {
                    let at = soc.periph.cycle_of_ms(t);
                    let nib = |c: u8| -> Option<u8> {
                        match c {
                            b'0'..=b'9' => Some(c - b'0'),
                            b'a'..=b'f' => Some(c - b'a' + 10),
                            b'A'..=b'F' => Some(c - b'A' + 10),
                            _ => None,
                        }
                    };
                    for p in hex.as_bytes().chunks_exact(2) {
                        if soc.periph.script.len() >= SCRIPT_MAX {
                            break;
                        }
                        if let (Some(hi), Some(lo)) = (nib(p[0]), nib(p[1])) {
                            soc.periph.script.push_back((at, Action::Midi { b: hi << 4 | lo }));
                        }
                    }
                }
                continue;
            }
            // `ms:pot:N` sets the volume pot to N (0..1023): SARADC
            // channel 2 on the Pocket AMP, the FM-1 MASTER pot's 4 else
            if let Some(v) = rest.trim().strip_prefix("pot:") {
                if let (Ok(t), Ok(value)) = (t.trim().parse::<u64>(), v.trim().parse::<u16>()) {
                    let at = soc.periph.cycle_of_ms(t);
                    let ch = if soc.board == crate::Board::PocketAmp { 2 } else { 4 };
                    soc.periph.script.push_back((at, Action::Adc { ch, value: value.min(1023) }));
                }
                continue;
            }
            // `ms:adcN:V` sets SARADC channel N directly (the Pocket
            // AMP's battery is `adc9:900`); same spelling as fm1-emu
            if let Some((ch, v)) = rest.trim().strip_prefix("adc").and_then(|r| r.split_once(':')) {
                if let (Ok(t), Ok(ch), Ok(value)) = (t.trim().parse::<u64>(), ch.parse::<u8>(), v.trim().parse::<u16>()) {
                    let at = soc.periph.cycle_of_ms(t);
                    soc.periph.script.push_back((at, Action::Adc { ch, value: value.min(1023) }));
                }
                continue;
            }
            // `ms:aN:V` sets analog input N to V (0..1023): the SMK-37's `ANALOG_*` (pads 0..15 by force,
            // faders 16..19, the pitch and mod wheels 20, 21, the pedal 22); on the FM-1 SARADC channel N
            if let Some((ch, v)) = rest.trim().strip_prefix('a').and_then(|r| r.split_once(':')) {
                if let (Ok(t), Ok(ch), Ok(value)) = (t.trim().parse::<u64>(), ch.parse::<u8>(), v.trim().parse::<u16>()) {
                    let at = soc.periph.cycle_of_ms(t);
                    soc.periph.script.push_back((at, Action::Adc { ch, value: value.min(1023) }));
                }
                continue;
            }
            // `ms:eN:clicks` turns matrix encoder N
            if let Some((e, c)) = rest.strip_prefix('e').and_then(|r| r.split_once(':')) {
                if let (Ok(t), Ok(enc), Ok(clicks)) = (t.trim().parse::<u64>(), e.parse::<u8>(), c.parse::<i32>()) {
                    let at = soc.periph.cycle_of_ms(t);
                    soc.periph.script.push_back((at, Action::Enc { enc, clicks }));
                }
                continue;
            }
            // `ms:ID@VEL` presses at velocity VEL (1..127; FM-1: how hard it lands on its pill),
            // `ms:ID~VEL` presses a held key to VEL's force (aftertouch)
            let (rest, vel, pressure) = match rest.trim().split_once(['@', '~']) {
                Some((i, v)) => (i, v.parse::<u8>().ok(), rest.contains('~')),
                None => (rest, None, false),
            };
            let id = rest;
            let (id, down) = match id.trim().strip_suffix('^') { Some(i) => (i, false), None => (id.trim(), true) };
            // a number, or a name on this board's panel (FM-1: `PLAY`, `C4`; SMK-37: `seqplay`, `k12`)
            let id = id.parse::<u8>().ok().or_else(|| match soc.board {
                crate::Board::Smk37 => crate::smk::key_id(id),
                crate::Board::Fm1 | crate::Board::PocketAmp => crate::periph::key_id(id),
            });
            if let (Ok(t), Some(id)) = (t.trim().parse::<u64>(), id) {
                let at = soc.periph.cycle_of_ms(t);
                match (vel, pressure) {
                    (Some(vel), true) => soc.periph.script.push_back((at, Action::Pressure { id, vel })),
                    (Some(vel), false) => {
                        soc.periph.script.push_back((at, Action::KeyVel { vel }));
                        if soc.board == crate::Board::Smk37 {
                            // the SMK-37's velocity is the time between a key's two contacts: 80 ms (1) ..
                            // 2 ms (127), on fm1-live's panel's curve
                            soc.periph.script.push_back((at, Action::Vel { us: smk_contact_us(vel) }));
                        }
                        soc.periph.script.push_back((at, Action::Key { id, down }));
                    }
                    _ => soc.periph.script.push_back((at, Action::Key { id, down })),
                }
            }
        }
    }
    soc.periph.script.make_contiguous().sort_by_key(|(c, _)| *c);
}

/// The time between an SMK-37 key's two contacts for MIDI velocity `vel` (1..127): 80 ms .. 2 ms,
/// logarithmic (fm1-live's panel: lower on a key = harder).
pub fn smk_contact_us(vel: u8) -> u32 {
    let f = (vel.clamp(1, 127) - 1) as f32 / 126.0;
    (80_000f32.ln() + (2_000f32.ln() - 80_000f32.ln()) * f).exp() as u32
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn schedules_keys_encoders_and_midi_in_stable_time_order() {
        let mut soc = Soc::new(1 << 20, vec![]);
        queue(&mut soc, "100:21^,50:e2:-3,50:m903c64,0:21");
        let actions: Vec<_> = soc.periph.script.iter().map(|(_, a)| a.clone()).collect();
        assert_eq!(actions, vec![Action::Key { id: 21, down: true },
            Action::Enc { enc: 2, clicks: -3 }, Action::Midi { b: 0x90 },
            Action::Midi { b: 0x3c }, Action::Midi { b: 0x64 },
            Action::Key { id: 21, down: false }]);
        assert_eq!(soc.periph.script.back().unwrap().0, soc.periph.cycle_of_ms(100));
    }

    #[test]
    fn the_pocket_amps_pot_and_battery_channels() {
        let mut soc = Soc::new(1 << 20, vec![]);
        soc.set_board(crate::Board::PocketAmp);
        queue(&mut soc, "0:pot:700,10:adc9:250,20:adc2:9999");
        let actions: Vec<_> = soc.periph.script.iter().map(|(_, a)| a.clone()).collect();
        assert_eq!(actions, vec![Action::Adc { ch: 2, value: 700 },
            Action::Adc { ch: 9, value: 250 },
            Action::Adc { ch: 2, value: 1023 }], "pot is ch2 here, values clamp");
        // the FM-1 keeps its MASTER pot on ch4
        let mut soc = Soc::new(1 << 20, vec![]);
        queue(&mut soc, "0:pot:700");
        assert_eq!(soc.periph.script[0].1, Action::Adc { ch: 4, value: 700 });
    }

    #[test]
    fn malformed_midi_hex_is_dropped_not_panicked_on() {
        let mut soc = Soc::new(1 << 20, vec![]);
        // `aéx`: byte offset 2 is inside the multi-byte character
        queue(&mut soc, "0:maéx,10:m903c,20:mzz,30:m9");
        let actions: Vec<_> = soc.periph.script.iter().map(|(_, a)| a.clone()).collect();
        assert_eq!(actions, vec![Action::Midi { b: 0x90 }, Action::Midi { b: 0x3c }]);
    }

    #[test]
    fn a_script_queues_at_most_the_cap() {
        let mut soc = Soc::new(1 << 20, vec![]);
        queue(&mut soc, &"0:21,".repeat(SCRIPT_MAX + 5));
        assert_eq!(soc.periph.script.len(), SCRIPT_MAX);
    }

    #[test]
    fn random_scripts_never_panic_and_stay_bounded() {
        let alphabet: Vec<char> = "0123456789abcdefx:-+@~^.,émpotaedc".chars().collect();
        let mut state = 0x0fed_cba9_8765_4321u64;
        let mut next = move || {
            state = state.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (state >> 33) as usize
        };
        for board in [crate::Board::PocketAmp, crate::Board::Fm1, crate::Board::Smk37] {
            let mut soc = Soc::new(1 << 20, vec![]);
            soc.set_board(board);
            for _ in 0..200 {
                let len = next() % 200;
                let script: String = (0..len).map(|_| alphabet[next() % alphabet.len()]).collect();
                queue(&mut soc, &script);
                assert!(soc.periph.script.len() <= SCRIPT_MAX);
            }
            // applying whatever queued is also panic-free
            soc.advance(1_000_000);
        }
    }

    #[test]
    fn velocity_and_pressure() {
        let mut soc = Soc::new(1 << 20, vec![]);
        queue(&mut soc, "0:21@40,10:21~120,20:21^");
        let actions: Vec<_> = soc.periph.script.iter().map(|(_, a)| a.clone()).collect();
        assert_eq!(actions, vec![Action::KeyVel { vel: 40 }, Action::Key { id: 21, down: true },
            Action::Pressure { id: 21, vel: 120 }, Action::Key { id: 21, down: false }]);
    }

    #[test]
    fn smk_velocity_is_the_contact_time_and_analog_inputs_are_set() {
        let mut soc = Soc::new(1 << 20, vec![]);
        soc.set_board(crate::Board::Smk37);
        queue(&mut soc, "0:k12@127,10:k12^,20:a16:700,30:a20:900");
        let actions: Vec<_> = soc.periph.script.iter().map(|(_, a)| a.clone()).collect();
        assert_eq!(actions, vec![Action::KeyVel { vel: 127 }, Action::Vel { us: smk_contact_us(127) },
            Action::Key { id: 12, down: true }, Action::Key { id: 12, down: false },
            Action::Adc { ch: 16, value: 700 }, Action::Adc { ch: 20, value: 900 }]);
        assert!((1_990..=2_010).contains(&smk_contact_us(127)) && (79_000..=80_000).contains(&smk_contact_us(1)));
        assert!(smk_contact_us(20) > smk_contact_us(100));
    }
}
