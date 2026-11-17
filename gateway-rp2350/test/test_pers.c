/* Host-side unit tests for the AVC-LAN personality engine (avc_pers.c) and the
 * early-frame buffer (avc_early.c). Build & run: ./test/run.sh */
#include "avc_pers.h"
#include "avc_early.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ---- captured transmissions ---------------------------------------------- */

#define MAXTX 256
static struct { avc_frame_t f; uint32_t t; uint16_t tag; } s_tx[MAXTX];
static int s_ntx;
static uint32_t s_now;
static bool s_refuse;      /* simulate a full TX queue */

static bool send_cb(const avc_frame_t *f, uint16_t tag)
{
    if (s_refuse || s_ntx >= MAXTX) return false;
    s_tx[s_ntx].f = *f;
    s_tx[s_ntx].t = s_now;
    s_tx[s_ntx].tag = tag;
    s_ntx++;
    return true;
}

/* ---- blob builder ---------------------------------------------------------- */

typedef struct { uint8_t b[PERS_MAX_BLOB]; size_t n; uint8_t *nf; } blob_t;

static void put16(blob_t *x, uint16_t v) { x->b[x->n++] = (uint8_t)(v >> 8); x->b[x->n++] = (uint8_t)v; }

static void rule_begin(blob_t *x, uint8_t flags, uint16_t m, uint16_t s, uint8_t lmin, uint8_t lmax,
                       uint8_t need_set, uint8_t need_clr, uint8_t set, uint8_t clr,
                       const uint8_t *prefix, uint8_t plen)
{
    x->n = 0;
    x->b[x->n++] = PERS_T_MATCH;
    x->b[x->n++] = flags;
    put16(x, m); put16(x, s);
    x->b[x->n++] = lmin; x->b[x->n++] = lmax;
    x->b[x->n++] = need_set; x->b[x->n++] = need_clr; x->b[x->n++] = set; x->b[x->n++] = clr;
    x->b[x->n++] = plen;
    memcpy(x->b + x->n, prefix, plen); x->n += plen;
    x->nf = &x->b[x->n]; x->b[x->n++] = 0;
}

static void periodic_begin(blob_t *x, uint8_t run_set, uint8_t send_set, uint16_t first, uint16_t period)
{
    x->n = 0;
    x->b[x->n++] = PERS_T_PERIODIC;
    x->b[x->n++] = 0;
    x->b[x->n++] = run_set; x->b[x->n++] = send_set;
    put16(x, first); put16(x, period);
    x->nf = &x->b[x->n]; x->b[x->n++] = 0;
}

static void add_frame(blob_t *x, uint16_t m, uint16_t s, bool bcast, uint16_t delay,
                      const uint8_t *data, uint8_t len, const uint8_t *patches, uint8_t np)
{
    put16(x, m); put16(x, s);
    x->b[x->n++] = (uint8_t)(0x0F | (bcast ? 0x80 : 0));
    put16(x, delay);
    x->b[x->n++] = len; x->b[x->n++] = np;
    memcpy(x->b + x->n, patches, 2u * np); x->n += 2u * np;
    memcpy(x->b + x->n, data, len); x->n += len;
    (*x->nf)++;
}

static avc_frame_t mk(uint16_t m, uint16_t s, const char *hex)
{
    avc_frame_t f;
    memset(&f, 0, sizeof(f));
    f.master = m; f.slave = s; f.control = 15; f.broadcast = (s == 0xFFF || s == 0x1FF);
    while (*hex) {
        unsigned v;
        if (sscanf(hex, "%2x", &v) == 1) f.data[f.len++] = (uint8_t)v;
        hex += 2;
        while (*hex == ' ') hex++;
    }
    return f;
}

static bool data_is(const avc_frame_t *f, const char *hex)
{
    avc_frame_t g = mk(0, 0, hex);
    return f->len == g.len && memcmp(f->data, g.data, g.len) == 0;
}

static void run_until(avc_pers_t *p, uint32_t t)
{
    while ((int32_t)(s_now - t) < 0) { s_now++; pers_tick(p, s_now, send_cb); }
}

static void rx(avc_pers_t *p, const avc_frame_t *f) { pers_on_frame(p, f, s_now, send_cb); pers_tick(p, s_now, send_cb); }

/* ---------------------------------------------------------------------------- */

static void test_validate(void)
{
    printf("pers: validation\n");
    blob_t x;
    const uint8_t pre[] = { 0x12, 0x01, 0x20 };
    const uint8_t d[] = { 0x00, 0x01, 0x12, 0x30, 0x00, 0xFF };
    const uint8_t echo[] = { 4, PERS_OP_ECHO | 3 };
    rule_begin(&x, PERS_F_STOP, 0x110, 0xFFFF, 4, 4, 0, 0, 0, 0, pre, 3);
    add_frame(&x, 0x178, 0x110, false, 0, d, 6, echo, 1);
    CHECK(pers_validate(x.b, x.n) == PERS_OK);
    CHECK(pers_validate(x.b, x.n + 1) == PERS_E_LONG);        /* trailing byte */
    CHECK(pers_validate(x.b, x.n - 1) < 0);                   /* truncated */
    x.b[2] = 0x10;                                            /* master 0x1010 > 0xFFF, not ANY */
    CHECK(pers_validate(x.b, x.n) == PERS_E_ADDR);
    x.b[2] = 0x01;

    const uint8_t badpos[] = { 6, PERS_OP_ECHO };             /* pos == len */
    rule_begin(&x, 0, 0x110, 0xFFFF, 0, 255, 0, 0, 0, 0, pre, 3);
    add_frame(&x, 0x178, 0x110, false, 0, d, 6, badpos, 1);
    CHECK(pers_validate(x.b, x.n) == PERS_E_PATCH);

    periodic_begin(&x, 0, 0, 1000, 5000);                     /* would run unconditionally */
    add_frame(&x, 0x178, 0x1FF, true, 0, d, 5, NULL, 0);
    CHECK(pers_validate(x.b, x.n) == PERS_E_PERIOD);
    periodic_begin(&x, 1, 1, 1000, 50);                       /* period too short */
    add_frame(&x, 0x178, 0x1FF, true, 0, d, 5, NULL, 0);
    CHECK(pers_validate(x.b, x.n) == PERS_E_PERIOD);
    periodic_begin(&x, 1, 1, 1000, 5000);
    add_frame(&x, 0x178, 0x1FF, true, 0, d, 6, echo, 1);      /* echo patch without a request */
    CHECK(pers_validate(x.b, x.n) == PERS_E_PATCH);
    const uint8_t t[] = { 0, 0, 0 };
    periodic_begin(&x, 1, 1, 1000, 5000);
    add_frame(&x, 0x178, 0x1FF, true, 0, t, 3, NULL, 0);
    CHECK(pers_validate(x.b, x.n) == PERS_OK);
    x.b[0] = 7;
    CHECK(pers_validate(x.b, x.n) == PERS_E_TYPE);

    uint8_t big[PERS_MAX_DATA + 1] = { 0 };
    rule_begin(&x, 0, 0x110, 0xFFFF, 0, 255, 0, 0, 0, 0, pre, 3);
    add_frame(&x, 0x178, 0x110, false, 0, big, PERS_MAX_DATA + 1, NULL, 0);
    CHECK(pers_validate(x.b, x.n) == PERS_E_DATA);
    rule_begin(&x, 0, 0x110, 0xFFFF, 0, 255, 0, 0, 0, 0, pre, 3);
    add_frame(&x, 0x178, 0x110, false, PERS_MAX_DELAY_MS + 1, d, 6, NULL, 0);
    CHECK(pers_validate(x.b, x.n) == PERS_E_DELAY);

    uint8_t out[8];
    CHECK(pers_hex_decode("0aFf10", 6, out, sizeof(out)) == 3 && out[0] == 0x0A && out[1] == 0xFF && out[2] == 0x10);
    CHECK(pers_hex_decode("0g", 2, out, sizeof(out)) == PERS_E_HEX);
    CHECK(pers_hex_decode("012", 3, out, sizeof(out)) == PERS_E_HEX);
}

static avc_pers_t P;   /* large: static */

/* The echo rule (ping 12 01 20 XX) plus a two-frame delayed rule. */
static void load_basic(avc_pers_t *p)
{
    blob_t x;
    pers_init(p);
    const uint8_t pre[] = { 0x12, 0x01, 0x20 };
    const uint8_t d[] = { 0x00, 0x01, 0x12, 0x30, 0x00, 0xFF };
    const uint8_t echo[] = { 4, PERS_OP_ECHO | 3 };
    rule_begin(&x, PERS_F_STOP, 0x110, 0xFFFF, 4, 4, 0, 0, 0, 0, pre, 3);
    add_frame(&x, 0x178, 0x110, false, 0, d, 6, echo, 1);
    CHECK(pers_set_rule(p, 0, x.b, x.n) == PERS_OK);

    const uint8_t pre2[] = { 0x00, 0x12, 0x01, 0x02, 0x11, 0x00, 0x17, 0x82 };
    const uint8_t a[] = { 0x00, 0x58, 0x32, 0xE0 }, c[] = { 0x00, 0x85, 0xE0, 0xE0 };
    rule_begin(&x, PERS_F_STOP, 0x110, 0x178, 0, 255, 0, 0, 0, 0, pre2, 8);
    add_frame(&x, 0x178, 0x110, false, 0, a, 4, NULL, 0);
    add_frame(&x, 0x178, 0x1C6, false, 3, c, 4, NULL, 0);
    add_frame(&x, 0x178, 0x110, false, 350, a, 4, NULL, 0);
    CHECK(pers_set_rule(p, 1, x.b, x.n) == PERS_OK);
    p->on = true;
}

static void test_echo_and_delays(void)
{
    printf("pers: echo rule, exact length, delays, inactive table\n");
    load_basic(&P);
    s_ntx = 0; s_now = 1000;
    avc_frame_t ping = mk(0x110, 0xFFF, "12 01 20 3A");
    CHECK(pers_on_frame(&P, &ping, s_now, send_cb) == 1);
    CHECK(s_ntx == 1 && s_tx[0].f.master == 0x178 && s_tx[0].f.slave == 0x110 && !s_tx[0].f.broadcast);
    CHECK(data_is(&s_tx[0].f, "00 01 12 30 3A FF"));
    CHECK(s_tx[0].tag == 1);
    avc_frame_t ping5 = mk(0x110, 0xFFF, "12 01 20 3A 00");      /* longer: lmax 4 */
    CHECK(pers_on_frame(&P, &ping5, s_now, send_cb) == 0);
    avc_frame_t other = mk(0x190, 0xFFF, "12 01 20 3A");          /* wrong master */
    CHECK(pers_on_frame(&P, &other, s_now, send_cb) == 0);
    CHECK(P.hits[0] == 1);

    s_ntx = 0;
    avc_frame_t s82 = mk(0x110, 0x178, "00 12 01 02 11 00 17 82 1C 68");
    CHECK(pers_on_frame(&P, &s82, s_now, send_cb) == 3);
    CHECK(s_ntx == 1);                                          /* delay 0 at once */
    run_until(&P, 1002);
    CHECK(s_ntx == 1);
    run_until(&P, 1003);
    CHECK(s_ntx == 2 && s_tx[1].f.slave == 0x1C6 && s_tx[1].t == 1003);
    run_until(&P, 1349);
    CHECK(s_ntx == 2);
    s_refuse = true;                                            /* TX queue full at the due time */
    run_until(&P, 1352);
    CHECK(s_ntx == 2);
    s_refuse = false;
    run_until(&P, 1353);
    CHECK(s_ntx == 3 && s_tx[2].t == 1353);                     /* sent as soon as there is room */

    s_ntx = 0;
    P.on = false;
    CHECK(pers_on_frame(&P, &ping, s_now, send_cb) == 0 && s_ntx == 0);
    P.on = true;
    pers_clear(&P);
    CHECK(pers_on_frame(&P, &ping, s_now, send_cb) == 0 && s_ntx == 0);
}

static void test_replace_append(void)
{
    printf("pers: append / replace keeps the arena compact\n");
    load_basic(&P);
    size_t l0, l1;
    const uint8_t *r1 = pers_rule(&P, 1, &l1);
    uint8_t keep[PERS_MAX_BLOB];
    memcpy(keep, r1, l1);
    pers_rule(&P, 0, &l0);
    uint32_t crc_before = pers_body_crc(&P);

    blob_t x;
    const uint8_t pre[] = { 0x00, 0x01, 0x07 };
    const uint8_t d[] = { 0x00, 0x01, 0x00, 0x17 };
    rule_begin(&x, PERS_F_STOP, 0x110, 0xFFFF, 3, 3, 0, 0, 0, 0, pre, 3);
    add_frame(&x, 0x178, 0x110, false, 0, d, 4, NULL, 0);
    CHECK(pers_set_rule(&P, 0, x.b, x.n) == PERS_OK);          /* replace with a shorter rule */
    CHECK(P.n == 2 && P.used == x.n + l1);
    size_t l;
    const uint8_t *r = pers_rule(&P, 1, &l);
    CHECK(l == l1 && memcmp(r, keep, l1) == 0);                 /* rule 1 moved intact */
    CHECK(pers_body_crc(&P) != crc_before);
    CHECK(pers_set_rule(&P, 3, x.b, x.n) == PERS_E_INDEX);     /* no gaps */
    CHECK(pers_set_rule(&P, 2, x.b, x.n) == PERS_OK && P.n == 3);
    /* fill the arena */
    int e = PERS_OK;
    while (e == PERS_OK && P.n < PERS_MAX_RULES) e = pers_set_rule(&P, P.n, keep, l1);
    CHECK(P.used <= PERS_ARENA);
    CHECK(e == PERS_E_FULL || P.n == PERS_MAX_RULES);
    CHECK(pers_set_rule(&P, PERS_MAX_RULES, x.b, x.n) == PERS_E_INDEX || P.n < PERS_MAX_RULES);
}

static void test_persistence(void)
{
    printf("pers: flash image round trip, CRC, corrupt / blank sector -> empty\n");
    static uint8_t img[4096];
    static avc_pers_t Q;
    load_basic(&P);
    P.ack = 0x178;
    memset(img, 0xFF, sizeof(img));
    size_t n = pers_serialize(&P, img, sizeof(img));
    CHECK(n == PERS_HDR_SIZE + 2u * P.n + P.used);
    int st = -1;
    CHECK(pers_deserialize(&Q, img, sizeof(img), &st) && st == 0);
    CHECK(Q.n == P.n && Q.used == P.used && memcmp(Q.arena, P.arena, P.used) == 0);
    CHECK(Q.on && Q.ack == 0x178);
    CHECK(pers_body_crc(&Q) == pers_body_crc(&P));
    uint32_t crc; uint8_t pn; bool on; uint16_t ack;
    CHECK(pers_image_peek(img, sizeof(img), &crc, &pn, &on, &ack) && crc == pers_body_crc(&P) && pn == P.n && on && ack == 0x178);

    /* a flipped bit anywhere -> empty table, "corrupt" */
    for (size_t i = 0; i < n; i += 7) {
        img[i] ^= 0x10;
        CHECK(!pers_deserialize(&Q, img, sizeof(img), &st) && st == 2 && Q.n == 0 && !Q.on && Q.ack == 0);
        img[i] ^= 0x10;
    }
    CHECK(pers_deserialize(&Q, img, sizeof(img), &st) && st == 0);
    /* truncated image (declared body longer than the sector) */
    CHECK(!pers_deserialize(&Q, img, PERS_HDR_SIZE + 4, &st) && st == 2);
    /* erased sector */
    memset(img, 0xFF, sizeof(img));
    CHECK(!pers_deserialize(&Q, img, sizeof(img), &st) && st == 1 && Q.n == 0);
    CHECK(!pers_image_peek(img, sizeof(img), NULL, NULL, NULL, NULL));
    /* all zeros */
    memset(img, 0, sizeof(img));
    CHECK(!pers_deserialize(&Q, img, sizeof(img), &st) && st == 2);
    /* empty set saved: valid, no rules */
    pers_init(&P);
    n = pers_serialize(&P, img, sizeof(img));
    CHECK(n == PERS_HDR_SIZE && pers_deserialize(&Q, img, sizeof(img), &st) && st == 0 && Q.n == 0);
    CHECK(pers_body_crc(&Q) == 0);
    /* a valid image whose rule fails validation (hand-made, CRCs fixed up) is rejected */
    load_basic(&P);
    n = pers_serialize(&P, img, sizeof(img));
    img[PERS_HDR_SIZE + 2] = 9;                       /* rule 0 type 9 */
    uint32_t body = (uint32_t)(n - PERS_HDR_SIZE);
    uint32_t c = pers_crc32(0, img + PERS_HDR_SIZE, body);
    img[12] = (uint8_t)c; img[13] = (uint8_t)(c >> 8); img[14] = (uint8_t)(c >> 16); img[15] = (uint8_t)(c >> 24);
    c = pers_crc32(0, img, 16);
    img[16] = (uint8_t)c; img[17] = (uint8_t)(c >> 8); img[18] = (uint8_t)(c >> 16); img[19] = (uint8_t)(c >> 24);
    CHECK(!pers_deserialize(&Q, img, sizeof(img), &st) && st == 2 && Q.n == 0);
    /* zlib-compatible CRC-32 */
    CHECK(pers_crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926u);
}

static void test_state_periodic_idle(void)
{
    printf("pers: state flags, periodic rule, bus-idle reset\n");
    blob_t x;
    pers_init(&P);
    /* rule 0: grant 00 12 58 42 02 01 -> reply, set 0x03 */
    const uint8_t g[] = { 0x00, 0x12, 0x58, 0x42, 0x02, 0x01 }, gr[] = { 0x00, 0x58, 0x12, 0x52, 0x02, 0x01 };
    rule_begin(&x, PERS_F_STOP, 0x110, 0x178, 6, 6, 0, 0, 0x03, 0, g, 6);
    add_frame(&x, 0x178, 0x110, false, 0, gr, 6, NULL, 0);
    CHECK(pers_set_rule(&P, 0, x.b, x.n) == PERS_OK);
    /* rule 1: 12 01 60 (other screen) -> clr 0x01 */
    const uint8_t sc[] = { 0x12, 0x01, 0x60 };
    rule_begin(&x, PERS_F_STOP, 0x110, 0xFFFF, 4, 255, 0, 0, 0, 0x01, sc, 3);
    CHECK(pers_set_rule(&P, 1, x.b, x.n) == PERS_OK);
    /* rule 2: periodic, runs on 0x02, sends on 0x01: F1 at beat, DB +600 */
    const uint8_t f1[] = { 0x58, 0x31, 0xF1, 0x02, 0x00 }, db[] = { 0x58, 0x01, 0xDB, 0, 0, 0, 0, 0, 0 };
    periodic_begin(&x, 0x02, 0x01, 1000, 5000);
    add_frame(&x, 0x178, 0x1FF, true, 0, f1, 5, NULL, 0);
    add_frame(&x, 0x178, 0xFFF, true, 600, db, 9, NULL, 0);
    CHECK(pers_set_rule(&P, 2, x.b, x.n) == PERS_OK);
    P.on = true;

    s_ntx = 0; s_now = 5000;
    avc_frame_t traffic = mk(0x1C6, 0x110, "00 E0 5D F7 44");
    rx(&P, &traffic);
    run_until(&P, 20000);
    CHECK(s_ntx == 0);                                       /* never on its own */
    CHECK(P.idle_resets == 1 && !P.rx_seen);                 /* 10 s silence after the last frame */
    /* keep the bus alive every 500 ms from here on */
    avc_frame_t grant = mk(0x110, 0x178, "00 12 58 42 02 01");
    rx(&P, &grant);
    CHECK(P.state == 0x03 && s_ntx == 1);
    uint32_t tg = s_now;
    for (uint32_t t = tg; t < tg + 12000; t += 500) { run_until(&P, t); rx(&P, &traffic); }
    run_until(&P, tg + 12000);
    /* beats at +1000 and +6000 and +11000, each F1 then DB 600 ms later */
    CHECK(s_ntx == 1 + 6);
    CHECK(s_tx[1].t == tg + 1000 && data_is(&s_tx[1].f, "58 31 F1 02 00") && s_tx[1].f.broadcast);
    CHECK(s_tx[2].t == tg + 1600 && data_is(&s_tx[2].f, "58 01 DB 00 00 00 00 00 00"));
    CHECK(s_tx[3].t == tg + 6000 && s_tx[5].t == tg + 11000);
    /* display leaves screen 58: timer keeps its phase but sends nothing */
    avc_frame_t other = mk(0x110, 0xFFF, "12 01 60 5F 05 00 05");
    rx(&P, &other);
    CHECK(P.state == 0x02);
    int n0 = s_ntx;
    for (uint32_t t = s_now; t < tg + 15000; t += 500) { run_until(&P, t); rx(&P, &traffic); }
    CHECK(s_ntx == n0);
    /* re-grant at +15000: sending resumes on the old phase (beat at +16000) */
    run_until(&P, tg + 15000);
    rx(&P, &grant);
    CHECK(s_ntx == n0 + 1);
    for (uint32_t t = s_now; t < tg + 17000; t += 500) { run_until(&P, t); rx(&P, &traffic); }
    run_until(&P, tg + 17000);
    CHECK(s_ntx == n0 + 3 && s_tx[n0 + 1].t == tg + 16000 && s_tx[n0 + 2].t == tg + 16600);
    /* bus goes silent: after 10 s the session is forgotten, nothing is sent */
    n0 = s_ntx;
    uint32_t tq = s_now, resets = P.idle_resets;
    run_until(&P, tq + 10001);
    CHECK(P.state == 0 && P.idle_resets == resets + 1);
    int n1 = s_ntx;
    CHECK(n1 - n0 <= 4);                                      /* at most the beats before the timeout */
    run_until(&P, tq + 60000);
    CHECK(s_ntx == n1);
}

static void test_nak_retry_and_clock(void)
{
    printf("pers: NAK retry (3x), clock BCD patches\n");
    blob_t x;
    pers_init(&P);
    const uint8_t rc[] = { 0x12, 0x01, 0x00 }, rr[] = { 0x00, 0x01, 0x12, 0x10, 0x58, 0x24, 0x85 };
    rule_begin(&x, PERS_F_STOP | PERS_F_RETRY_NAK, 0x110, 0xFFFF, 3, 3, 0, 0, 0, 0xFF, rc, 3);
    add_frame(&x, 0x178, 0x110, false, 0, rr, 7, NULL, 0);
    CHECK(pers_set_rule(&P, 0, x.b, x.n) == PERS_OK);
    const uint8_t tq[] = { 0x00, 0x56, 0x58, 0x8E };
    const uint8_t tr[] = { 0x00, 0x58, 0x56, 0x9E, 0x00, 0x01, 0x01, 0, 0, 0, 0xFF };
    const uint8_t tp[] = { 7, PERS_OP_HOUR, 8, PERS_OP_MIN, 9, PERS_OP_SEC };
    rule_begin(&x, PERS_F_STOP, 0x110, 0x178, 4, 4, 0, 0, 0, 0, tq, 4);
    add_frame(&x, 0x178, 0x110, false, 0, tr, 11, tp, 3);
    CHECK(pers_set_rule(&P, 1, x.b, x.n) == PERS_OK);
    P.on = true;

    s_ntx = 0; s_now = 100;
    avc_frame_t f = mk(0x110, 0xFFF, "12 01 00");
    rx(&P, &f);
    CHECK(s_ntx == 1 && s_tx[0].tag == 1);
    for (int k = 0; k < 5; k++) {
        avc_frame_t e = s_tx[s_ntx - 1].f;
        e.nak = true;
        pers_on_echo(&P, &e, s_tx[s_ntx - 1].tag, true, s_now, send_cb);
    }
    CHECK(s_ntx == 4);                                        /* original + 3 retries */
    CHECK(s_tx[3].tag == (1 | (3 << 8)) && data_is(&s_tx[3].f, "00 01 12 10 58 24 85") && !s_tx[3].f.nak);
    pers_on_echo(&P, &s_tx[0].f, 1, false, s_now, send_cb);   /* acknowledged echo: nothing */
    CHECK(s_ntx == 4);

    /* clock: counts from 00:00:00 at boot until set */
    s_ntx = 0; s_now = 3723000;                               /* 1 h 2 min 3 s */
    avc_frame_t t = mk(0x110, 0x178, "00 56 58 8E");
    rx(&P, &t);
    CHECK(s_ntx == 1 && data_is(&s_tx[0].f, "00 58 56 9E 00 01 01 01 02 03 FF"));
    pers_set_clock(&P, 23 * 3600 + 59 * 60 + 58, s_now);      /* 23:59:58 */
    s_now += 2500;                                            /* -> 00:00:00 (+0.5 s) */
    rx(&P, &t);
    CHECK(s_ntx == 2 && data_is(&s_tx[1].f, "00 58 56 9E 00 01 01 00 00 00 FF"));
    s_now += 45296000;                                        /* +12:34:56 */
    rx(&P, &t);
    CHECK(s_ntx == 3 && data_is(&s_tx[2].f, "00 58 56 9E 00 01 01 12 34 56 FF"));
    CHECK(P.clock_set);
}

static void test_early(void)
{
    printf("early: head kept, newest in the ring, lost counted\n");
    static avc_early_t e;
    early_reset(&e);
    CHECK(early_count(&e) == 0 && early_get(&e, 0) == NULL);
    avc_frame_t f = mk(0x110, 0xFFF, "12 01 00");
    for (int i = 0; i < 10; i++) { f.data[2] = (uint8_t)i; early_push(&e, &f, 100u + (uint32_t)i, i == 3 ? EARLY_F_AU : 0); }
    CHECK(early_count(&e) == 10 && e.lost == 0);
    CHECK(early_get(&e, 0)->ts_ms == 100 && early_get(&e, 9)->ts_ms == 109);
    CHECK(early_get(&e, 3)->flags == EARLY_F_AU && early_get(&e, 3)->f.data[2] == 3);
    int total = EARLY_HEAD + EARLY_TAIL + 25;
    early_reset(&e);
    for (int i = 0; i < total; i++) early_push(&e, &f, (uint32_t)i, 0);
    CHECK(early_count(&e) == EARLY_HEAD + EARLY_TAIL);
    CHECK(e.lost == 25);
    for (size_t i = 0; i < EARLY_HEAD; i++) CHECK(early_get(&e, i)->ts_ms == i);           /* the start */
    for (size_t i = 0; i < EARLY_TAIL; i++)                                                  /* the newest, in order */
        CHECK(early_get(&e, EARLY_HEAD + i)->ts_ms == (uint32_t)(total - EARLY_TAIL + (int)i));
    CHECK(early_get(&e, EARLY_HEAD + EARLY_TAIL) == NULL);
}

int main(void)
{
    test_validate();
    test_echo_and_delays();
    test_replace_append();
    test_persistence();
    test_state_periodic_idle();
    test_nak_retry_and_clock();
    test_early();
    if (failures) { printf("%d FAILURES\n", failures); return 1; }
    printf("all personality tests passed\n");
    return 0;
}
