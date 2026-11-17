/* Personality persistence: one flash sector at the end of the flash (3.3.0). */
#pragma once
#include "avc_pers.h"

typedef enum {
    PERS_STORE_LOADED = 0,   /* valid image */
    PERS_STORE_BLANK,        /* erased sector: never saved */
    PERS_STORE_CORRUPT,      /* bad magic / CRC / rule: ignored, empty table */
} pers_store_state_t;

typedef enum {
    PERS_SAVE_OK = 0,        /* erased + programmed + verified */
    PERS_SAVE_SAME,          /* flash already holds this image: nothing written */
    PERS_SAVE_BUSY,          /* AVC-LAN never went quiet: nothing written */
    PERS_SAVE_VERIFY,        /* written, read-back differs */
    PERS_SAVE_TOO_BIG,
} pers_save_result_t;

/* Offset of the sector from the start of the flash. */
uint32_t pers_store_offset(void);

/* Read the sector (memory-mapped, no flash command) into p. */
pers_store_state_t pers_store_load(avc_pers_t *p);

/* Body CRC, enable flag and ACK address of what the sector holds now. false = no valid image. */
bool pers_store_peek(uint32_t *crc, uint8_t *n, bool *on, uint16_t *ack);

/* Write p (rules, p->on, p->ack) if it differs from the sector. Waits for a
 * quiet AVC-LAN first; runs the erase/program with interrupts off. */
pers_save_result_t pers_store_save(const avc_pers_t *p);
