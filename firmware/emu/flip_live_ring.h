#ifndef FLIP_LIVE_RING_H
#define FLIP_LIVE_RING_H
/* Live-input ring buffer (host emulator only, never chip code).
 * Stereo int16 frames, one producer (ALSA/mock capture thread),
 * one consumer (main-loop audio pump). Push drops the OLDEST frames
 * on overflow so latency stays bounded instead of growing; pop is
 * all-or-nothing per DSP block so a partial block never reaches the
 * chain. Mutex is held only for the copy, never across ALSA/DSP. */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <pthread.h>

#define FLIP_LIVE_RING_FRAMES 4096u /* ~93 ms at 44118 Hz ceiling */

typedef struct {
    int16_t buf[FLIP_LIVE_RING_FRAMES * 2];
    uint32_t read_idx, write_idx, count;
    uint64_t pushed, popped, dropped, underruns;
    pthread_mutex_t lock;
    bool ready;
} flip_live_ring_t;

static inline void flip_live_ring_init(flip_live_ring_t *r)
{
    memset(r, 0, sizeof(*r));
    pthread_mutex_init(&r->lock, NULL);
    r->ready = true;
}
static inline void flip_live_ring_destroy(flip_live_ring_t *r)
{
    if (r->ready) pthread_mutex_destroy(&r->lock);
    r->ready = false;
}
static inline void flip_live_ring_push(flip_live_ring_t *r,
                                       const int16_t *interleaved,
                                       uint32_t frames)
{
    if (!r->ready || !interleaved) return;
    pthread_mutex_lock(&r->lock);
    for (uint32_t i = 0; i < frames; i++) {
        if (r->count == FLIP_LIVE_RING_FRAMES) {
            r->read_idx = (r->read_idx + 1) % FLIP_LIVE_RING_FRAMES;
            r->count--;
            r->dropped++;
        }
        r->buf[r->write_idx * 2] = interleaved[i * 2];
        r->buf[r->write_idx * 2 + 1] = interleaved[i * 2 + 1];
        r->write_idx = (r->write_idx + 1) % FLIP_LIVE_RING_FRAMES;
        r->count++;
        r->pushed++;
    }
    pthread_mutex_unlock(&r->lock);
}
/* Pop exactly `frames` into interleaved out; false (counted as an
 * underrun) when fewer are buffered, leaving the ring untouched. */
static inline bool flip_live_ring_pop(flip_live_ring_t *r,
                                      int16_t *interleaved,
                                      uint32_t frames)
{
    if (!r->ready || !interleaved) return false;
    pthread_mutex_lock(&r->lock);
    if (r->count < frames) {
        r->underruns++;
        pthread_mutex_unlock(&r->lock);
        return false;
    }
    for (uint32_t i = 0; i < frames; i++) {
        interleaved[i * 2] = r->buf[r->read_idx * 2];
        interleaved[i * 2 + 1] = r->buf[r->read_idx * 2 + 1];
        r->read_idx = (r->read_idx + 1) % FLIP_LIVE_RING_FRAMES;
        r->count--;
        r->popped++;
    }
    pthread_mutex_unlock(&r->lock);
    return true;
}
typedef struct {
    uint64_t pushed, popped, dropped, underruns;
    uint32_t count;
} flip_live_ring_stats_t;
static inline flip_live_ring_stats_t flip_live_ring_stats(
    flip_live_ring_t *r)
{
    flip_live_ring_stats_t st = { 0, 0, 0, 0, 0 };
    if (!r->ready) return st;
    pthread_mutex_lock(&r->lock);
    st.pushed = r->pushed; st.popped = r->popped;
    st.dropped = r->dropped; st.underruns = r->underruns;
    st.count = r->count;
    pthread_mutex_unlock(&r->lock);
    return st;
}
static inline uint32_t flip_live_ring_count(flip_live_ring_t *r)
{
    if (!r->ready) return 0;
    pthread_mutex_lock(&r->lock);
    uint32_t c = r->count;
    pthread_mutex_unlock(&r->lock);
    return c;
}
#endif
