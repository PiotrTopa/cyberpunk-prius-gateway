#include "avc_early.h"
#include <string.h>

void early_reset(avc_early_t *e)
{
    e->nhead = 0;
    e->tail_w = 0;
    e->ntail = 0;
    e->lost = 0;
}

void early_push(avc_early_t *e, const avc_frame_t *f, uint32_t ts_ms, uint8_t flags)
{
    early_slot_t *s;
    if (e->nhead < EARLY_HEAD) {
        s = &e->head[e->nhead++];
    } else {
        s = &e->tail[e->tail_w];
        e->tail_w = (uint16_t)((e->tail_w + 1) % EARLY_TAIL);
        if (e->ntail < EARLY_TAIL) e->ntail++;
        else e->lost++;
    }
    s->f = *f;
    s->ts_ms = ts_ms;
    s->flags = flags;
}

size_t early_count(const avc_early_t *e)
{
    return (size_t)e->nhead + e->ntail;
}

const early_slot_t *early_get(const avc_early_t *e, size_t i)
{
    if (i < e->nhead) return &e->head[i];
    i -= e->nhead;
    if (i >= e->ntail) return NULL;
    size_t first = (e->tail_w + EARLY_TAIL - e->ntail) % EARLY_TAIL;
    return &e->tail[(first + i) % EARLY_TAIL];
}
