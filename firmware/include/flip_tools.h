#ifndef FLIP_TOOLS_H
#define FLIP_TOOLS_H

/*
 * flip_tools.h — Tuner + metronome + looper + drum machine
 * (fixed-point)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * Timing model: flip_tools_audio() runs in the audio ISR and only
 * copies mono input into a capture buffer / adds the click sample
 * (O(1) per sample, no division, no libm). The autocorrelation
 * analysis runs in flip_tools_poll() from the main loop, never in
 * the ISR, so the real-time half-period budget is untouched.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    bool valid;          /* a confident pitch is present */
    uint32_t freq_mhz;   /* detected fundamental, milli-Hz */
    uint8_t midi;        /* nearest MIDI note (69 = A4) */
    int16_t cents;       /* -50..+50 vs nearest note */
    uint16_t level;      /* capture peak, 0..32768 */
} flip_tuner_result_t;

void flip_tools_init(void);

/* ISR side. tuner_on captures input for analysis; metro_on mixes
 * the click (bpm 40..240, sig beats/bar, beat 0 accented) over
 * out_l/out_r in place. Entering either mode restarts it. */
void flip_tools_audio(const int16_t *in_l, const int16_t *in_r,
                      int16_t *out_l, int16_t *out_r, uint32_t nframes,
                      bool tuner_on, bool metro_on,
                      uint16_t bpm, uint8_t sig);

/* Main-loop side: run pending tuner analysis, return latest result. */
const flip_tuner_result_t *flip_tools_poll(void);

/* Current metronome beat (0..sig-1), for the beat indicator. */
uint8_t flip_tools_metro_beat(void);

/* ------------------------------------------------------------------ */
/* Looper: mono mu-law (G.711) 8-bit storage in the chip POOL
 * arena (132,354 B; int16 would need 264 KiB and only ~154 KiB
 * of POOL is free). Records the post-chain output (what you
 * hear), plays back mixed over both channels, and keeps playing
 * on other screens once started. Overdub adds the live signal
 * over the loop with the old layer decaying x7/8 per pass (once
 * per stored sample per pass, even at varispeed < 100%).
 * Speed 50..150% is varispeed (pitch follows), reverse flips
 * the phase direction; both apply to play and overdub.
 *
 * Length/quality modes trade bandwidth for time in the same
 * arena (docs/looper.md): the live signal is low-passed
 * (binomial FIR) and decimated before mu-law storage, playback
 * linearly interpolates back up.
 *   HI   decimate 1: 3.0 s, full 44,118 Hz stored rate
 *   LONG decimate 2: 6.0 s, ~11 kHz audio bandwidth
 *   XL   decimate 4: 12.0 s, ~5.5 kHz audio bandwidth (lo-fi)
 * The mode can only change with no loop recorded (a stored
 * loop is never reinterpreted at another rate).
 *
 * Undo/redo of the last overdub layer ping-pongs the arena
 * halves: entering overdub snapshots the loop into the other
 * half, undo/redo flip which half plays (O(1), no copy in the
 * ISR). That is only possible while the loop fits one half
 * (HI 1.5 s / LONG 3.0 s / XL 6.0 s); a longer loop uses the
 * whole arena and overdub has no undo -- the status says so
 * honestly (undo_available false) instead of pretending.
 * Only the last layer is undoable; a new overdub replaces the
 * snapshot (and clears redo), like classic loopers.
 *
 * Quantize (OFF/BEAT/BAR) aligns to the metronome grid at the
 * current BPM/time signature (flip_looper_set_tempo; the app
 * mirrors tap tempo / MIDI clock into it every block):
 * transport arms record/play to start on the next beat/bar,
 * arms close/overdub-toggle to land on the next grid point /
 * loop wrap, and an immediate (forced) close snaps the length
 * to the nearest beat/bar (trim or silence-pad). The grid
 * phase advances in flip_looper_audio while quantize is on
 * (even stopped, so the click and the loop never drift apart)
 * and the metronome click in flip_tools_audio follows the
 * same grid; call flip_looper_audio BEFORE flip_tools_audio
 * in a block so the click is never recorded into the loop.
 * Changing BPM re-grids the phase. A quantize unit longer
 * than the mode maximum (slow BPM, XL aside) closes at the
 * cap instead -- length then is the cap, not a whole bar.
 *
 * Transport (main loop): flip_looper_transport() cycles
 * STOP(empty)->REC->PLAY->OVERDUB->PLAY... and STOP(loop)->PLAY
 * (arming first when quantize is on; pressing again while
 * armed forces the action immediately).
 * flip_looper_stop_clear() cancels an armed action / stops;
 * pressed again while stopped it clears the loop. Closing a
 * recording shorter than 100 ms discards it (quantized closes
 * are at least one beat/bar). Recording auto-closes into
 * PLAY at the mode cap. */
typedef enum {
    FLIP_LOOP_STOP = 0, FLIP_LOOP_REC, FLIP_LOOP_PLAY, FLIP_LOOP_OVERDUB
} flip_looper_state_t;
typedef enum {
    FLIP_LOOP_MODE_HI = 0, FLIP_LOOP_MODE_LONG, FLIP_LOOP_MODE_XL,
    FLIP_LOOP_MODE_COUNT
} flip_looper_mode_t;
typedef enum {
    FLIP_LOOP_QUANT_OFF = 0, FLIP_LOOP_QUANT_BEAT, FLIP_LOOP_QUANT_BAR,
    FLIP_LOOP_QUANT_COUNT
} flip_looper_quant_t;
/* Armed (quantize-pending) transport action, FLIP_LOOP_PEND_NONE
 * when nothing is armed. */
typedef enum {
    FLIP_LOOP_PEND_NONE = 0, FLIP_LOOP_PEND_REC, FLIP_LOOP_PEND_PLAY,
    FLIP_LOOP_PEND_CLOSE, FLIP_LOOP_PEND_OVERDUB,
    FLIP_LOOP_PEND_EXIT_OVERDUB
} flip_looper_pending_t;

/* Arena capacity in stored (mu-law) samples = bytes. */
#define FLIP_LOOP_MAX_SAMPLES (3u * 44118u)
/* One ping-pong half: longest loop that still gets undo. */
#define FLIP_LOOP_HALF_SAMPLES (FLIP_LOOP_MAX_SAMPLES / 2u)

typedef struct {
    flip_looper_state_t state;
    flip_looper_mode_t mode;
    flip_looper_quant_t quant;
    flip_looper_pending_t pending;
    uint8_t speed_pct;      /* 50..150 varispeed */
    bool reverse;
    bool undo_available;    /* last overdub layer can be removed */
    bool redo_available;    /* undone layer can be restored */
    bool undo_possible;     /* loop fits a half (or none recorded) */
    uint16_t bpm;           /* quantize grid tempo 40..240 */
    uint8_t sig;            /* beats per bar 1..12 */
    uint32_t stored_samples;/* mu-law bytes in the active loop */
    uint32_t length_ms;     /* 0 = no loop */
    uint32_t max_ms;        /* mode cap: 3000 / 6000 / 12000 */
    uint32_t bars_x100;     /* loop length in bars at bpm, x100 */
    uint32_t pos_pct;       /* playhead 0..100 */
} flip_looper_status_t;

void flip_looper_transport(void);
void flip_looper_stop_clear(void);
void flip_looper_clear(void);          /* stop + empty + no undo */
/* Undo/redo the last overdub layer. 0 ok, -1 unavailable
 * (no snapshot, recording, arena claimed, import in flight). */
int flip_looper_undo(void);
int flip_looper_redo(void);
/* Mode change: 0 ok, -1 rejected (loop recorded / recording /
 * armed / arena claimed). Quantize/tempo/speed/reverse are
 * always accepted (tempo re-grids the phase). */
int flip_looper_set_mode(flip_looper_mode_t mode);
void flip_looper_set_quant(flip_looper_quant_t quant);
void flip_looper_set_tempo(uint16_t bpm, uint8_t sig);
void flip_looper_set_speed(uint8_t pct);   /* 50..150, clamped */
void flip_looper_set_reverse(bool reverse);
flip_looper_state_t flip_looper_state(void);
flip_looper_mode_t flip_looper_mode(void);
flip_looper_quant_t flip_looper_quant(void);
flip_looper_pending_t flip_looper_pending(void);
uint8_t flip_looper_speed(void);
bool flip_looper_reverse(void);
bool flip_looper_undo_available(void);
bool flip_looper_redo_available(void);
uint32_t flip_looper_length_ms(void);      /* 0 = no loop */
uint32_t flip_looper_max_ms(void);
uint32_t flip_looper_pos_pct(void);        /* playhead 0..100 */
void flip_looper_status(flip_looper_status_t *out);

/* ISR side: record/mix in place over out_l/out_r. O(1) per
 * sample, no division (phase step / grid lengths precomputed
 * by the setters). Call before flip_tools_audio in a block. */
void flip_looper_audio(int16_t *out_l, int16_t *out_r, uint32_t nframes);

/* Editor loop transfer (main loop only; docs/looper.md).
 * Export reads the active loop's stored mu-law bytes while
 * STOP/PLAY (rejected -1 while REC/OVERDUB/armed/claimed, so
 * a download never tears against the ISR). Import stops and
 * clears any loop at begin, stages chunks straight into the
 * arena, and commit validates length + CRC32 of the stored
 * bytes before the loop becomes playable (STOP); a failed
 * commit leaves no loop. Audio itself is not persisted to
 * flash (the journal cannot hold it -- docs/looper.md); the
 * app persists metadata/config and the editor file carries
 * the audio. */
int flip_looper_export_chunk(uint32_t offset, uint8_t *out,
                             uint32_t out_cap); /* bytes copied or -1 */
uint32_t flip_looper_audio_crc32(void); /* of stored bytes, cached */
int flip_looper_import_begin(flip_looper_mode_t mode);
int flip_looper_import_chunk(uint32_t offset, const uint8_t *data,
                             uint32_t len);
int flip_looper_import_commit(uint32_t stored_samples,
                              uint32_t crc32);

/* Dedicated-mode arena: the looper buffer (132,354 B, .pool) is
 * the only SRAM block big enough for the NAM A2-Lite activation
 * history (37.2 KiB; POOL headroom is ~19 KiB), so NAM claims
 * it. Claiming stops + clears any loop (undo snapshot too);
 * while claimed the looper transport/audio are no-ops and the
 * quantize grid pauses (the app skips flip_looper_audio in
 * dedicated mode). Release hands the buffer back (empty).
 * Claim is idempotent for the current owner.
 * Main-loop only, like transport. See flip_nam.h. */
uint8_t *flip_looper_arena_claim(uint32_t *cap_out);
void flip_looper_arena_release(void);
bool flip_looper_arena_claimed(void);

/* ------------------------------------------------------------------ */
/* Drum / backing machine: original kick/snare/hat synthesis (no
 * samples) playing 16-step (16th-note) patterns on the SAME grid
 * as the metronome click and the looper quantize, so all three
 * can never drift apart. Tempo/signature come from
 * flip_looper_set_tempo (the app mirrors tap tempo / MIDI clock
 * into it every block); changing BPM re-grids the phase exactly
 * like the looper. Step boundaries are (k*beat_len)/4 within the
 * bar, so 4 steps sum to the beat with no truncation drift;
 * swing delays odd 16ths by 0..50% of a step. Patterns are
 * authored velocity grids (0..3 per voice; hat 4 = open hat).
 * With a signature other than 4/4 the bar holds sig*4 steps and
 * the 16-step pattern truncates (sig<4) or cycles (sig>4).
 * Fill (default on): the last 4 steps of every 4th bar become a
 * snare crescendo (hat suppressed), like a backing band.
 *
 * Transport (main loop): starting while looper quantize is on
 * arms the drums to the next bar boundary (the shared grid is
 * already running and must not jump under an armed loop);
 * starting with quantize off resets the grid phase and starts
 * on step 0 at once -- and the metronome click, if the METRO
 * screen is up, follows the grid from then on, so click and
 * drums agree. Stopping cuts new triggers; voice tails decay
 * out naturally. Pattern/level/swing/fill edits apply from the
 * next step. Once started the drums keep playing on every
 * screen (like the looper), including NAM dedicated mode (the
 * synth needs no arena; the grid keeps running for the drums
 * while NAM owns the looper buffer). */
#define FLIP_DRUM_PATTERN_COUNT 8
#define FLIP_DRUM_STEPS 16
enum { FLIP_DRUM_KICK = 0, FLIP_DRUM_SNARE, FLIP_DRUM_HAT,
       FLIP_DRUM_VOICES };
typedef struct {
    bool playing;
    bool armed;         /* waiting for the next bar (quantize) */
    uint8_t pattern;    /* 0..FLIP_DRUM_PATTERN_COUNT-1 */
    uint8_t level;      /* 0..100 percent */
    uint8_t swing;      /* 0..50 percent of a 16th */
    bool fill;          /* 4th-bar snare fill */
    uint8_t step;       /* current pattern step 0..15 */
    uint16_t bpm;       /* grid tempo 40..240 */
    uint8_t sig;        /* beats per bar 1..12 */
    uint32_t bar;       /* bars since start (0 = first) */
} flip_drum_status_t;

void flip_drum_toggle(void);            /* start/stop (see above) */
void flip_drum_set_playing(bool on);
bool flip_drum_playing(void);
bool flip_drum_armed(void);
int flip_drum_set_pattern(uint8_t pattern); /* 0 ok, -1 invalid */
uint8_t flip_drum_pattern(void);
const char *flip_drum_pattern_name(uint8_t pattern);
/* Pattern velocity at a step (UI grid / tests): 0..3, hat 4 =
 * open. Out-of-range pattern/voice/step reads 0. */
uint8_t flip_drum_pattern_step(uint8_t pattern, uint8_t voice,
                               uint8_t step);
void flip_drum_set_level(uint8_t pct);  /* clamped 0..100 */
uint8_t flip_drum_level(void);
void flip_drum_set_swing(uint8_t pct);  /* clamped 0..50 */
uint8_t flip_drum_swing(void);
void flip_drum_set_fill(bool on);
bool flip_drum_fill(void);
uint8_t flip_drum_step(void);           /* current step 0..15 */
void flip_drum_status(flip_drum_status_t *out);

/* ISR side: trigger + mix the voices over out_l/out_r in place.
 * Call AFTER flip_looper_audio and flip_tools_audio in a block:
 * whichever of those advanced the shared grid snapshots the
 * block-start phase for this call, and when neither did (quantize
 * off, click off, or NAM skipping the looper) this call advances
 * the grid itself. O(1) per sample, integer only, no division
 * in the sample loop (boundaries are found once per block). */
void flip_drum_audio(int16_t *out_l, int16_t *out_r,
                     uint32_t nframes);

#endif /* FLIP_TOOLS_H */
