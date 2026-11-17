/*
 * Early-frame buffer (3.3.0): AVC-LAN frames received while no host has the
 * USB port open, kept for the host to fetch once it connects
 * ({"id":2,"d":{"a":"early"}}). Platform independent.
 *
 * Bounded: the first EARLY_HEAD frames are kept (the start-up dialogue, the
 * reason this exists), after that a ring holds the newest EARLY_TAIL frames;
 * frames overwritten in the ring are counted in `lost`.
 */
#pragma once
#include "avclan_codec.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define EARLY_HEAD 64
#define EARLY_TAIL 64

#define EARLY_F_ECHO 0x01   /* our own transmission */
#define EARLY_F_AU   0x02   /* answered by (or, for an echo, sent by) the personality */

typedef struct {
    avc_frame_t f;
    uint32_t    ts_ms;
    uint8_t     flags;
} early_slot_t;

typedef struct {
    early_slot_t head[EARLY_HEAD];
    early_slot_t tail[EARLY_TAIL];
    uint16_t     nhead;
    uint16_t     tail_w;     /* next write index in tail */
    uint16_t     ntail;      /* valid entries in tail (<= EARLY_TAIL) */
    uint32_t     lost;       /* overwritten in the ring */
} avc_early_t;

void   early_reset(avc_early_t *e);
void   early_push(avc_early_t *e, const avc_frame_t *f, uint32_t ts_ms, uint8_t flags);
size_t early_count(const avc_early_t *e);
/* i-th kept frame in arrival order (head, then tail oldest first); NULL past the end. */
const early_slot_t *early_get(const avc_early_t *e, size_t i);
