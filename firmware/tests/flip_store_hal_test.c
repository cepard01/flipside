/*
 * flip_store_hal_test.c — Integration: flip_store over the real
 * emulator HAL flash (page-chunked backend), power loss injected at
 * every programmed byte through that path. Old-or-new, never torn.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <string.h>
#include "flip_hal.h"
#include "flip_store.h"
#include "flip_app.h"
#include "../emu/flip_emu.h"

/* App entry points the emulator loop references, stubbed. */
void flip_app_init(void) {}
void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes)
{
    (void)in_l; (void)in_r; (void)nframes;
    if (out_l) memset(out_l, 0, FLIP_BLOCK_SIZE * sizeof(int16_t));
    if (out_r) memset(out_r, 0, FLIP_BLOCK_SIZE * sizeof(int16_t));
}
int flip_app_main_iter(void) { return 0; }

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

#define REGION 0x80000u
static uint8_t payload_a[FLIP_STORE_MAX_PAYLOAD];
static uint8_t payload_b[FLIP_STORE_MAX_PAYLOAD];
static uint8_t out[FLIP_STORE_MAX_PAYLOAD];

static void fill(uint8_t *p, uint32_t seed)
{
    for (uint32_t i = 0; i < FLIP_STORE_MAX_PAYLOAD; i++)
        p[i] = (uint8_t)(seed + i * 31u);
}
int main(void)
{
    printf("flip_store over HAL flash integration\n");
    flip_emu_set_headless(true);
    CHECK(flip_hal_init() == 0, "hal init headless");
    fill(payload_a, 0x11); fill(payload_b, 0x77);

    flip_store_t s;
    CHECK(flip_store_init_hal(&s, REGION) == 0, "init_hal in region");
    CHECK(flip_store_init_hal(&s, 0xF0000u) != 0,
          "init_hal rejects region past flash end");
    CHECK(flip_store_init_hal(&s, REGION + 1u) != 0,
          "init_hal rejects unaligned region");
    CHECK(flip_store_init_hal(&s, REGION) == 0, "init_hal again");

    /* Full-size payload crosses several 256 B pages: only works if
     * the backend chunks (HAL rejects page-crossing writes). */
    CHECK(flip_flash_write(REGION + 250u, payload_a, 16) != 0,
          "raw HAL write crossing page is rejected (precondition)");
    CHECK(flip_store_write(&s, 3, payload_a,
                           FLIP_STORE_MAX_PAYLOAD) == 0,
          "1024 B record written via page-chunked backend");
    int n = flip_store_read(&s, 3, out, sizeof(out));
    CHECK(n == FLIP_STORE_MAX_PAYLOAD &&
          memcmp(out, payload_a, sizeof(out)) == 0,
          "1024 B record reads back byte-identical");

    /* Power loss at every byte of the overwrite, through HAL flash:
     * read must return the whole old or whole new payload. */
    uint32_t total = 16u + FLIP_STORE_MAX_PAYLOAD + 1u;
    int torn = 0, old_seen = 0, new_seen = 0;
    for (uint32_t cut = 0; cut <= total; cut++) {
        flip_store_t w;
        if (flip_store_init_hal(&w, REGION) != 0) { torn++; break; }
        /* restore known old record first (fresh seq each round) */
        if (flip_store_write(&w, 3, payload_a,
                             FLIP_STORE_MAX_PAYLOAD) != 0) { torn++; break; }
        flip_store_inject_fault(&w, cut);
        (void)flip_store_write(&w, 3, payload_b,
                               FLIP_STORE_MAX_PAYLOAD);
        flip_store_t r;
        if (flip_store_init_hal(&r, REGION) != 0) { torn++; break; }
        n = flip_store_read(&r, 3, out, sizeof(out));
        if (n != FLIP_STORE_MAX_PAYLOAD) torn++;
        else if (memcmp(out, payload_a, sizeof(out)) == 0) old_seen++;
        else if (memcmp(out, payload_b, sizeof(out)) == 0) new_seen++;
        else torn++;
    }
    CHECK(torn == 0, "power loss at every byte: never torn");
    CHECK(old_seen > 0 && new_seen > 0,
          "both old and new outcomes observed across cut points");
    printf("  cuts: old=%d new=%d of %u\n", old_seen, new_seen, total + 1u);

    /* Other record ids unaffected; corrupt newest falls back. */
    CHECK(flip_store_write(&s, 4, payload_b, 64) == 0, "record 4 write");
    n = flip_store_read(&s, 4, out, sizeof(out));
    CHECK(n == 64 && memcmp(out, payload_b, 64) == 0, "record 4 intact");
    flip_hal_deinit();
    printf(failures ? "RESULT: %d FAILURES\n"
                    : "RESULT: ALL STORE-HAL TESTS PASS\n", failures);
    return failures ? 1 : 0;
}
