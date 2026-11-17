/* AVC-LAN personality rule engine. See avc_pers.h for the rule format. */
#include "avc_pers.h"
#include <string.h>

static inline uint16_t be16(const uint8_t *b) { return (uint16_t)((b[0] << 8) | b[1]); }

/* ------------------------------------------------------------------------ */
/* validation                                                                */
/* ------------------------------------------------------------------------ */

/* Size of the frame starting at b[0] (n bytes available), or a negative error. */
static int frame_check(const uint8_t *b, size_t n, bool periodic)
{
    if (n < 9) return PERS_E_SHORT;
    if (be16(b) > 0xFFF || be16(b + 2) > 0xFFF) return PERS_E_ADDR;
    if ((b[4] & 0x70) != 0) return PERS_E_DATA;
    if (be16(b + 5) > PERS_MAX_DELAY_MS) return PERS_E_DELAY;
    uint8_t len = b[7], np = b[8];
    if (len > PERS_MAX_DATA) return PERS_E_DATA;
    if (np > PERS_MAX_PATCH) return PERS_E_PATCH;
    size_t sz = 9u + 2u * np + len;
    if (n < sz) return PERS_E_SHORT;
    for (int i = 0; i < np; i++) {
        uint8_t pos = b[9 + 2 * i], op = b[10 + 2 * i];
        if (pos >= len) return PERS_E_PATCH;
        if ((op & 0xC0) == PERS_OP_ECHO) {
            if (periodic || (op & 0x3F) >= AVC_MAX_DATA) return PERS_E_PATCH;
        } else if (op != PERS_OP_HOUR && op != PERS_OP_MIN && op != PERS_OP_SEC) {
            return PERS_E_PATCH;
        }
    }
    return (int)sz;
}

static int frames_check(const uint8_t *b, size_t n, bool periodic)
{
    if (n < 1) return PERS_E_SHORT;
    uint8_t nf = b[0];
    if (nf > PERS_MAX_FRAMES) return PERS_E_FRAMES;
    size_t pos = 1;
    for (int k = 0; k < nf; k++) {
        int sz = frame_check(b + pos, n - pos, periodic);
        if (sz < 0) return sz;
        pos += (size_t)sz;
    }
    return (int)pos;
}

int pers_validate(const uint8_t *b, size_t n)
{
    if (!b || n < 1) return PERS_E_SHORT;
    if (n > PERS_MAX_BLOB) return PERS_E_LONG;
    size_t pos;
    if (b[0] == PERS_T_MATCH) {
        if (n < 14) return PERS_E_SHORT;
        if (b[1] & ~(PERS_F_STOP | PERS_F_RETRY_NAK)) return PERS_E_TYPE;
        uint16_t m = be16(b + 2), s = be16(b + 4);
        if ((m > 0xFFF && m != 0xFFFF) || (s > 0xFFF && s != 0xFFFF)) return PERS_E_ADDR;
        if (b[6] > b[7] || b[6] > AVC_MAX_DATA) return PERS_E_PREFIX;
        uint8_t plen = b[12];
        if (plen > PERS_MAX_PREFIX || plen > b[7]) return PERS_E_PREFIX;
        pos = 13u + plen;
        if (n < pos + 1) return PERS_E_SHORT;
        int sz = frames_check(b + pos, n - pos, false);
        if (sz < 0) return sz;
        pos += (size_t)sz;
    } else if (b[0] == PERS_T_PERIODIC) {
        if (n < 9) return PERS_E_SHORT;
        if (b[1] != 0) return PERS_E_TYPE;
        if (b[2] == 0) return PERS_E_PERIOD;                 /* must depend on a state flag */
        if (be16(b + 6) < PERS_MIN_PERIOD_MS) return PERS_E_PERIOD;
        pos = 8;
        int sz = frames_check(b + pos, n - pos, true);
        if (sz < 0) return sz;
        pos += (size_t)sz;
    } else {
        return PERS_E_TYPE;
    }
    return pos == n ? PERS_OK : PERS_E_LONG;                  /* canonical: no trailing bytes */
}

/* ------------------------------------------------------------------------ */
/* rule set                                                                  */
/* ------------------------------------------------------------------------ */

void pers_reset_runtime(avc_pers_t *p)
{
    p->state = 0;
    memset(p->t_run, 0, sizeof(p->t_run));
    memset(p->pend, 0, sizeof(p->pend));
}

void pers_init(avc_pers_t *p)
{
    memset(p, 0, sizeof(*p));
}

void pers_clear(avc_pers_t *p)
{
    p->n = 0;
    p->used = 0;
    memset(p->hits, 0, sizeof(p->hits));
    pers_reset_runtime(p);
}

bool pers_active(const avc_pers_t *p)
{
    return p->on && p->n > 0;
}

int pers_set_rule(avc_pers_t *p, int idx, const uint8_t *b, size_t n)
{
    int e = pers_validate(b, n);
    if (e < 0) return e;
    if (idx < 0 || idx > p->n || idx >= PERS_MAX_RULES) return PERS_E_INDEX;
    size_t old = idx < p->n ? p->len[idx] : 0;
    if ((size_t)p->used - old + n > PERS_ARENA) return PERS_E_FULL;
    if (idx == p->n) {
        p->off[idx] = p->used;
        p->n++;
    } else {
        uint16_t off = p->off[idx];
        memmove(p->arena + off + n, p->arena + off + old, p->used - (off + old));
        for (int i = idx + 1; i < p->n; i++) p->off[i] = (uint16_t)(p->off[i] + n - old);
    }
    memcpy(p->arena + p->off[idx], b, n);
    p->len[idx] = (uint16_t)n;
    p->used = (uint16_t)(p->used - old + n);
    p->hits[idx] = 0;
    pers_reset_runtime(p);
    return PERS_OK;
}

const uint8_t *pers_rule(const avc_pers_t *p, int idx, size_t *len)
{
    if (idx < 0 || idx >= p->n) return NULL;
    if (len) *len = p->len[idx];
    return p->arena + p->off[idx];
}

uint32_t pers_crc32(uint32_t crc, const uint8_t *b, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *b++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

uint32_t pers_body_crc(const avc_pers_t *p)
{
    uint32_t crc = 0;
    for (int i = 0; i < p->n; i++) {
        uint8_t l[2] = { (uint8_t)(p->len[i] >> 8), (uint8_t)p->len[i] };
        crc = pers_crc32(crc, l, 2);
        crc = pers_crc32(crc, p->arena + p->off[i], p->len[i]);
    }
    return crc;
}

/* ------------------------------------------------------------------------ */
/* flash image                                                               */
/* ------------------------------------------------------------------------ */

static void put32(uint8_t *b, uint32_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *b) { return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24); }

size_t pers_serialize(const avc_pers_t *p, uint8_t *out, size_t cap)
{
    size_t body = 2u * p->n + p->used;
    if (cap < PERS_HDR_SIZE + body) return 0;
    uint8_t *q = out + PERS_HDR_SIZE;
    for (int i = 0; i < p->n; i++) {
        *q++ = (uint8_t)(p->len[i] >> 8);
        *q++ = (uint8_t)p->len[i];
        memcpy(q, p->arena + p->off[i], p->len[i]);
        q += p->len[i];
    }
    put32(out, PERS_MAGIC);
    out[4] = PERS_FMT;
    out[5] = p->on ? 1 : 0;
    out[6] = (uint8_t)p->ack;
    out[7] = (uint8_t)(p->ack >> 8);
    out[8] = p->n;
    out[9] = 0;
    out[10] = (uint8_t)body;
    out[11] = (uint8_t)(body >> 8);
    put32(out + 12, pers_crc32(0, out + PERS_HDR_SIZE, body));
    put32(out + 16, pers_crc32(0, out, 16));
    return PERS_HDR_SIZE + body;
}

bool pers_image_peek(const uint8_t *img, size_t cap, uint32_t *crc, uint8_t *n, bool *on, uint16_t *ack)
{
    if (!img || cap < PERS_HDR_SIZE) return false;
    if (get32(img) != PERS_MAGIC || img[4] != PERS_FMT || get32(img + 16) != pers_crc32(0, img, 16)) return false;
    size_t body = (size_t)img[10] | ((size_t)img[11] << 8);
    if (body > cap - PERS_HDR_SIZE || get32(img + 12) != pers_crc32(0, img + PERS_HDR_SIZE, body)) return false;
    if (crc) *crc = get32(img + 12);
    if (n) *n = img[8];
    if (on) *on = (img[5] & 1) != 0;
    if (ack) *ack = (uint16_t)(img[6] | (img[7] << 8));
    return true;
}

bool pers_deserialize(avc_pers_t *p, const uint8_t *img, size_t cap, int *status)
{
    pers_clear(p);
    p->on = false;
    p->ack = 0;
    if (status) *status = 2;
    if (!img || cap < PERS_HDR_SIZE) return false;
    if (get32(img) == 0xFFFFFFFFu) { if (status) *status = 1; return false; }
    if (get32(img) != PERS_MAGIC || img[4] != PERS_FMT) return false;
    if (get32(img + 16) != pers_crc32(0, img, 16)) return false;
    uint8_t n = img[8];
    size_t body = (size_t)img[10] | ((size_t)img[11] << 8);
    if (n > PERS_MAX_RULES || body > cap - PERS_HDR_SIZE || body > 2u * PERS_MAX_RULES + PERS_ARENA) return false;
    if (get32(img + 12) != pers_crc32(0, img + PERS_HDR_SIZE, body)) return false;
    const uint8_t *q = img + PERS_HDR_SIZE, *end = q + body;
    for (int i = 0; i < n; i++) {
        if (end - q < 2) goto bad;
        size_t l = ((size_t)q[0] << 8) | q[1];
        q += 2;
        if ((size_t)(end - q) < l || pers_set_rule(p, i, q, l) != PERS_OK) goto bad;
        q += l;
    }
    if (q != end) goto bad;
    p->on = (img[5] & 1) != 0;
    p->ack = (uint16_t)(img[6] | (img[7] << 8));
    if (p->ack > 0xFFF) p->ack = 0;
    if (status) *status = 0;
    return true;
bad:
    pers_clear(p);
    return false;
}

/* ------------------------------------------------------------------------ */
/* runtime                                                                   */
/* ------------------------------------------------------------------------ */

uint32_t pers_clock(const avc_pers_t *p, uint32_t now_ms)
{
    int64_t s = (int64_t)p->clock_off_s + (int64_t)(now_ms / 1000u);
    s %= 86400;
    if (s < 0) s += 86400;
    return (uint32_t)s;
}

void pers_set_clock(avc_pers_t *p, uint32_t sec_of_day, uint32_t now_ms)
{
    int64_t off = (int64_t)(sec_of_day % 86400u) - (int64_t)((now_ms / 1000u) % 86400u);
    if (off < 0) off += 86400;
    p->clock_off_s = (int32_t)off;
    p->clock_set = true;
}

static inline uint8_t bcd(uint32_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

/* Build reply frame at b (validated); returns its size. */
static size_t build_frame(const avc_pers_t *p, const uint8_t *b, const avc_frame_t *req,
                          uint32_t now_ms, avc_frame_t *out, uint16_t *delay)
{
    memset(out, 0, sizeof(*out));
    out->master = be16(b);
    out->slave = be16(b + 2);
    out->control = b[4] & 0x0F;
    out->broadcast = (b[4] & 0x80) != 0;
    *delay = be16(b + 5);
    uint8_t len = b[7], np = b[8];
    const uint8_t *patch = b + 9, *data = b + 9 + 2 * np;
    out->len = len;
    memcpy(out->data, data, len);
    for (int i = 0; i < np; i++) {
        uint8_t pos = patch[2 * i], op = patch[2 * i + 1];
        uint32_t sod;
        switch (op) {
        case PERS_OP_HOUR: sod = pers_clock(p, now_ms); out->data[pos] = bcd(sod / 3600); break;
        case PERS_OP_MIN:  sod = pers_clock(p, now_ms); out->data[pos] = bcd((sod / 60) % 60); break;
        case PERS_OP_SEC:  sod = pers_clock(p, now_ms); out->data[pos] = bcd(sod % 60); break;
        default: {
            uint8_t i_req = op & 0x3F;
            out->data[pos] = (req && i_req < req->len) ? req->data[i_req] : 0;
        }
        }
    }
    return 9u + 2u * np + len;
}

static bool pend_add(avc_pers_t *p, const avc_frame_t *f, uint32_t due, uint16_t tag)
{
    for (int i = 0; i < PERS_PENDING; i++) {
        if (!p->pend[i].used) {
            p->pend[i].f = *f;
            p->pend[i].due_ms = due;
            p->pend[i].tag = tag;
            p->pend[i].seq = p->seq++;
            p->pend[i].used = true;
            return true;
        }
    }
    p->pend_full++;
    return false;
}

/* Send or schedule the frame list at b (nframes byte first). */
static int emit_frames(avc_pers_t *p, int rule, const uint8_t *b, const avc_frame_t *req,
                       uint32_t now_ms, pers_send_fn send)
{
    uint8_t nf = *b++;
    uint16_t tag = (uint16_t)(rule + 1);
    int n = 0;
    for (int k = 0; k < nf; k++) {
        avc_frame_t f;
        uint16_t delay;
        b += build_frame(p, b, req, now_ms, &f, &delay);
        if (delay == 0 && send && send(&f, tag)) { p->tx++; n++; continue; }
        if (pend_add(p, &f, now_ms + delay, tag)) n++;
    }
    return n;
}

int pers_on_frame(avc_pers_t *p, const avc_frame_t *f, uint32_t now_ms, pers_send_fn send)
{
    p->last_rx_ms = now_ms;
    p->rx_seen = true;
    if (!pers_active(p)) return 0;
    int sent = 0;
    for (int i = 0; i < p->n; i++) {
        const uint8_t *b = p->arena + p->off[i];
        if (b[0] != PERS_T_MATCH) continue;
        uint16_t m = be16(b + 2), s = be16(b + 4);
        if (m != 0xFFFF && m != f->master) continue;
        if (s != 0xFFFF && s != f->slave) continue;
        if (f->len < b[6] || f->len > b[7]) continue;
        if ((p->state & b[8]) != b[8] || (p->state & b[9])) continue;
        uint8_t plen = b[12];
        if (plen > f->len || memcmp(b + 13, f->data, plen) != 0) continue;
        p->hits[i]++;
        p->matches++;
        p->state = (uint8_t)((p->state & ~b[11]) | b[10]);
        sent += emit_frames(p, i, b + 13 + plen, f, now_ms, send);
        if (b[1] & PERS_F_STOP) break;
    }
    return sent;
}

void pers_on_echo(avc_pers_t *p, const avc_frame_t *f, uint16_t tag, bool nak, uint32_t now_ms, pers_send_fn send)
{
    if (!nak || !pers_active(p)) return;
    int rule = (tag & 0xFF) - 1;
    unsigned retries = (tag >> 8) & 0x0F;
    if (rule < 0 || rule >= p->n) return;
    const uint8_t *b = p->arena + p->off[rule];
    if (b[0] != PERS_T_MATCH || !(b[1] & PERS_F_RETRY_NAK) || retries >= PERS_NAK_RETRIES) return;
    avc_frame_t r = *f;
    r.nak = false;
    uint16_t t = (uint16_t)((tag & 0xFF) | ((retries + 1) << 8));
    p->tx_retry++;
    if (send && send(&r, t)) { p->tx++; return; }
    pend_add(p, &r, now_ms, t);
}

void pers_tick(avc_pers_t *p, uint32_t now_ms, pers_send_fn send)
{
    /* Bus asleep: forget the session (flags, timers, anything still queued). */
    if (p->rx_seen && (int32_t)(now_ms - p->last_rx_ms) > PERS_BUS_IDLE_MS) {
        p->rx_seen = false;
        p->idle_resets++;
        pers_reset_runtime(p);
    }
    if (!pers_active(p)) return;

    /* Delayed frames, oldest first; stop at the first one the TX queue refuses. */
    for (;;) {
        int best = -1;
        for (int i = 0; i < PERS_PENDING; i++) {
            pers_pending_t *e = &p->pend[i];
            if (!e->used || (int32_t)(now_ms - e->due_ms) < 0) continue;
            if (best < 0 || (int32_t)(e->seq - p->pend[best].seq) < 0) best = i;
        }
        if (best < 0) break;
        if (!send || !send(&p->pend[best].f, p->pend[best].tag)) break;
        p->tx++;
        p->pend[best].used = false;
    }

    /* Periodic rules. */
    for (int i = 0; i < p->n; i++) {
        const uint8_t *b = p->arena + p->off[i];
        if (b[0] != PERS_T_PERIODIC) continue;
        bool run = p->rx_seen && (p->state & b[2]) == b[2];
        if (!run) { p->t_run[i] = false; continue; }
        if (!p->t_run[i]) { p->t_run[i] = true; p->t_next[i] = now_ms + be16(b + 4); }
        if ((int32_t)(now_ms - p->t_next[i]) < 0) continue;
        uint16_t period = be16(b + 6);
        p->t_next[i] += period;
        if ((int32_t)(now_ms - p->t_next[i]) >= 0) p->t_next[i] = now_ms + period;   /* fell behind */
        p->beats++;
        if ((p->state & b[3]) == b[3]) emit_frames(p, i, b + 8, NULL, now_ms, send);
    }
}

int pers_hex_decode(const char *s, size_t n, uint8_t *out, size_t cap)
{
    if (n % 2 || n / 2 > cap) return PERS_E_HEX;
    for (size_t i = 0; i < n; i += 2) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[i + k];
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                    (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) return PERS_E_HEX;
            v = v * 16 + d;
        }
        out[i / 2] = (uint8_t)v;
    }
    return (int)(n / 2);
}
