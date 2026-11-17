/*
 * Personality persistence in the last flash sector.
 *
 * Safety (RP2040 and RP2350): an erase/program stalls XIP, so nothing may run
 * from flash and no interrupt may fire meanwhile. The firmware uses one core;
 * flash_safe_execute() disables interrupts on it (and would lock out core 1
 * if it were ever started with the lockout helper). The operation itself
 * (~45 ms erase + ~1 ms program for a 4 KB sector, datasheet worst case
 * ~400 ms) is only started when the AVC-LAN has been quiet for AVC_QUIET_US,
 * our TX queue is empty and the PIO RX FIFO is empty, checked again with
 * interrupts already off, so it never cuts into a frame being received or
 * sent. A frame that *starts* during the erase is lost (no ACK from us
 * either); the RX decoder is resynchronised afterwards. Writes happen only on
 * an explicit host "save", and only when the image differs from the sector.
 */
#include "pers_store.h"
#include "avclan.h"
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/watchdog.h"
#include <string.h>

#define AVC_QUIET_US      2000u
#define SAVE_TIMEOUT_MS   2000u

uint32_t pers_store_offset(void)
{
    return PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE;
}

static const uint8_t *sector(void)
{
    return (const uint8_t *)(XIP_BASE + pers_store_offset());
}

pers_store_state_t pers_store_load(avc_pers_t *p)
{
    int st;
    pers_deserialize(p, sector(), FLASH_SECTOR_SIZE, &st);
    return st == 0 ? PERS_STORE_LOADED : st == 1 ? PERS_STORE_BLANK : PERS_STORE_CORRUPT;
}

bool pers_store_peek(uint32_t *crc, uint8_t *n, bool *on, uint16_t *ack)
{
    return pers_image_peek(sector(), FLASH_SECTOR_SIZE, crc, n, on, ack);
}

static uint8_t s_img[FLASH_SECTOR_SIZE];

typedef struct { size_t len; bool busy; } save_job_t;

/* Runs with interrupts disabled (flash_safe_execute). */
static void __no_inline_not_in_flash_func(do_write)(void *arg)
{
    save_job_t *j = (save_job_t *)arg;
    if (!avclan_quiet_now(AVC_QUIET_US)) { j->busy = true; return; }
    j->busy = false;
    flash_range_erase(pers_store_offset(), FLASH_SECTOR_SIZE);
    flash_range_program(pers_store_offset(), s_img, j->len);
}

pers_save_result_t pers_store_save(const avc_pers_t *p)
{
    memset(s_img, 0xFF, sizeof(s_img));
    size_t n = pers_serialize(p, s_img, sizeof(s_img));
    if (n == 0) return PERS_SAVE_TOO_BIG;
    size_t len = (n + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE * FLASH_PAGE_SIZE;
    if (memcmp(sector(), s_img, len) == 0) return PERS_SAVE_SAME;

    uint32_t t0 = to_ms_since_boot(get_absolute_time());
    save_job_t job = { .len = len, .busy = true };
    while (job.busy) {
        watchdog_update();
        if (to_ms_since_boot(get_absolute_time()) - t0 > SAVE_TIMEOUT_MS) return PERS_SAVE_BUSY;
        if (!avclan_quiet_now(AVC_QUIET_US)) { tight_loop_contents(); continue; }
        if (flash_safe_execute(do_write, &job, 100) != PICO_OK) return PERS_SAVE_BUSY;
    }
    avclan_rx_resync();
    return memcmp(sector(), s_img, len) == 0 ? PERS_SAVE_OK : PERS_SAVE_VERIFY;
}
