/*
 * flip_store_hal.c — flip_store backend over the HAL flash API.
 * Programming is chunked at FLIP_FLASH_PAGE boundaries: the HAL
 * rejects page-crossing writes (real NOR parts wrap/fault there),
 * so a record spanning pages becomes several page-local programs.
 * Erase/read map 1:1. Same code on emulator and chip.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_store.h"
#include "flip_hal.h"
#include <stddef.h>

static int hal_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    (void)ctx;
    return flip_flash_read(addr, buf, len);
}
static int hal_program(void *ctx, uint32_t addr, const uint8_t *buf,
                       uint32_t len)
{
    (void)ctx;
    while (len > 0) {
        uint32_t chunk = FLIP_FLASH_PAGE - (addr % FLIP_FLASH_PAGE);
        if (chunk > len) chunk = len;
        if (flip_flash_write(addr, buf, chunk) != 0) return -1;
        addr += chunk; buf += chunk; len -= chunk;
    }
    return 0;
}
static int hal_erase(void *ctx, uint32_t addr)
{
    (void)ctx;
    return flip_flash_erase_sector(addr);
}
int flip_store_init_hal(flip_store_t *s, uint32_t region_base)
{
    static const flip_store_backend_t backend = {
        hal_read, hal_program, hal_erase, NULL
    };
    return flip_store_init_backend(s, &backend, FLIP_FLASH_SIZE,
                                   region_base);
}
