#include "can_sol.h"
#include "config.h"
#include "out.h"
#include "led.h"
#include "pico/stdlib.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

can_sol_stats_t g_can = { .isotp_stmin_ms = 5, .isotp_retries = 1, .inter_request_gap_ms = 5,
                          .busoff_hold_ms = 5000, .quiet_probe_ms = 1000,
                          .tx_settle_us = 700, .tx_poll_us = 1500 };
can_sub_t       g_can_subs[CAN_MAX_SUBS];

#define TXB_ENGINE 0
#define TXB_RAW    1

/* ---- one-shot request queue -------------------------------------------- */
static can_query_t s_reqq[CAN_REQ_QUEUE];
static uint8_t     s_reqq_head, s_reqq_tail;

/* ---- engine ------------------------------------------------------------ */
typedef enum { ENG_IDLE = 0, ENG_SENDING, ENG_WAIT_RESP, ENG_WAIT_CF, ENG_GAP, ENG_FC_SENDING } eng_state_t;

static struct {
    eng_state_t state;
    can_query_t q;
    int         slot;            /* subscription slot or -1 for a one-shot request */
    uint8_t     attempt;
    uint32_t    start_ms;
    uint32_t    deadline_ms;
    uint32_t    gap_until_ms;
    uint32_t    fc_start_ms;
    /* ISO-TP */
    uint32_t    rx_id;
    uint32_t    fc_target;
    uint16_t    total;
    uint16_t    received;
    uint8_t     expected_seq;
    uint8_t     buf[CAN_ISOTP_MAX];
} s_eng;

static uint8_t  s_rr;                    /* round-robin start slot */
static uint32_t s_filter_ids[CAN_MAX_SUBS * CAN_MAX_RESP_IDS + CAN_MAX_RESP_IDS];
static int      s_filter_n = -1;
static bool     s_filter_all;

/* ---- sniff (opt-in pass-through) ---------------------------------------- */
static uint32_t s_sn_ids[CAN_SNIFF_MAX_IDS];
static int      s_sn_n;                      /* 0 = every id */
static uint8_t  s_sn_last[2048][9];          /* [std id] = dlc+1 (0 = unseen), data */
static uint32_t s_sn_eflg_ms;

/* ---- transmit supervision ------------------------------------------------ */
/* The MCP2515 leaves bus-off by itself after 128 x 11 recessive bits (about
 * 3 ms at 500 kbit/s), so the 1 Hz TXBO check of 3.2.9 saw almost none of the
 * bus-offs (TEC reached 256 about every 15 s on the 2026-11-16 drives, with
 * CAN_REINIT BUSOFF logged twice). The TEC is read after every job instead:
 * it only ever falls by 1 per transmitted frame, so a large fall that we did
 * not cause (CONFIG entry clears it) is a bus-off recovery. */
static uint8_t  s_tec_prev;
static bool     s_tec_valid;
static uint32_t s_hold_until_ms;        /* no job starts before this */
static bool     s_hold;
static uint8_t  s_tx_to_streak;         /* consecutive requests that never left the buffer */

static void tec_forget(void) { s_tec_valid = false; }
static bool     s_diag_due;             /* can_diag asked for while a frame was in flight */

static void hold_tx(uint32_t ms)
{
    uint32_t until = now_ms() + ms;
    if (!s_hold || (int32_t)(until - s_hold_until_ms) > 0) s_hold_until_ms = until;
    s_hold = true;
}

static void tec_watch(void)
{
    uint8_t tec = mcp_read_reg(0x1C /*TEC*/);
    if (s_tec_valid) {
        if (tec > s_tec_prev) g_can.tec_up += (uint32_t)(tec - s_tec_prev);
        else if (s_tec_prev >= 96 && tec + 64 < s_tec_prev) {
            g_can.busoffs++;
            out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_BUSOFF\",\"tec_before\":%u,\"n\":%lu,\"hold_ms\":%lu}}",
                     s_tec_prev, (unsigned long)g_can.busoffs, (unsigned long)g_can.busoff_hold_ms);
            if (g_can.busoff_hold_ms) hold_tx(g_can.busoff_hold_ms);
        }
    }
    s_tec_prev = tec;
    s_tec_valid = true;
}

/* ---- waiting for our own frame without touching SPI ----------------------- */
/* Measured on the car module 2026-11-17 (panda acknowledging, ignition off):
 * from about 50 us into a dominant-heavy frame of our own until about 350 us
 * after it the controller answers 0xFF on SPI, and ONE SPI transaction in
 * that window destroys the frame (TXERR, TEC +8; 16 of 16 frames). Without
 * SPI traffic 2000 of 2000 frames went out clean. 3.0.0 .. 3.2.10 polled
 * TXBnCTRL right after the request to send: 19-35 % of the transmissions on
 * the road and 75 % on the bench were hit, hence the bus-offs.
 *
 * So: after RTS the engine only watches the INT pin (TX0IE). INT low for
 * tx_settle_us -> READ STATUS: TX0IF = sent. No INT within tx_poll_us ->
 * READ STATUS: TXREQ clear without TX0IF = the one-shot attempt was lost
 * (arbitration, error, no acknowledge) -> request to send again, until the
 * 30 ms budget is used up. */
static struct {
    uint32_t rts_us;         /* last request to send / last look */
    uint32_t int_us;         /* INT first seen low */
    bool     int_seen;
    uint32_t deadline_ms;
} s_tx;
static uint32_t s_raw_quiet_until_us;    /* SPI kept quiet after a raw "tx" */
static bool     s_raw_quiet;
static bool     s_filters_dirty;

typedef enum { TXW_PENDING = 0, TXW_DONE, TXW_TIMEOUT } txw_t;

static void tx_wait_begin(uint32_t budget_ms)
{
    s_tx.rts_us = time_us_32();
    s_tx.int_seen = false;
    s_tx.deadline_ms = now_ms() + budget_ms;
}

static txw_t tx_wait(void)
{
    uint32_t nowu = time_us_32();
    bool look = false;
    if (mcp_int_asserted()) {
        if (!s_tx.int_seen) { s_tx.int_seen = true; s_tx.int_us = nowu; }
        if ((uint32_t)(nowu - s_tx.int_us) >= g_can.tx_settle_us) look = true;
    } else {
        s_tx.int_seen = false;
    }
    if (!look && (uint32_t)(nowu - s_tx.rts_us) >= g_can.tx_poll_us) look = true;
    if (!look) return TXW_PENDING;

    bool late = (int32_t)(now_ms() - s_tx.deadline_ms) >= 0;
    uint8_t st;
    if (!mcp_status_raw(&st)) {
        /* 0xFF: our frame is on the wire right now (and this look has
         * probably destroyed it). Look again one period later. */
        g_can.tx_poll_bad++;
        s_tx.rts_us = s_tx.int_us = time_us_32();
        if (late) { mcp_spi_pause(2000); mcp_tx_abort(TXB_ENGINE); return TXW_TIMEOUT; }
        return TXW_PENDING;
    }
    if (st & 0x08) {                         /* TX0IF: sent and acknowledged */
        mcp_clear_txif(TXB_ENGINE);
        return TXW_DONE;
    }
    if (st & 0x03) {                         /* a received frame holds INT low: take it out of the way */
        can_frame_t f[2];
        int n = mcp_read_pending(f);
        g_can.rx_other += (uint32_t)n;
    }
    if (!(st & 0x04)) {                      /* TXREQ clear, not sent: the attempt was lost */
        uint8_t res = mcp_tx_result(TXB_ENGINE);
        if (res & 0x20) g_can.tx_mloa++;
        if (res & 0x10) g_can.tx_berr++;
        if (late) return TXW_TIMEOUT;
        g_can.tx_retries++;
        mcp_rts(TXB_ENGINE);
    } else if (late) {                       /* never found the bus idle */
        mcp_tx_abort(TXB_ENGINE);
        return TXW_TIMEOUT;
    }
    s_tx.rts_us = s_tx.int_us = time_us_32();
    s_tx.int_seen = false;
    return TXW_PENDING;
}

/* true while a frame of ours may be on the wire: no SPI traffic then */
bool can_sol_tx_in_flight(void)
{
    if (s_raw_quiet) {
        if ((int32_t)(time_us_32() - s_raw_quiet_until_us) < 0) return true;
        s_raw_quiet = false;
    }
    return s_eng.state == ENG_SENDING || s_eng.state == ENG_FC_SENDING;
}

/* ------------------------------------------------------------------------ */

static void ilog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ilog(const char *fmt, ...)
{
    if (!g_can.isotp_debug) return;
    char msg[160];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof(msg), fmt, ap); va_end(ap);
    out_json("{\"id\":0,\"d\":{\"isotp\":\"%s\"}}", msg);
}

static bool ensure_tx_enabled(void)
{
    if (!g_can.ready) { out_sys_err("CAN_OFFLINE"); return false; }
    if (g_can.tx_enabled) return true;
    if (!mcp_enable_tx()) { out_sys_err("CAN_MODE_SWITCH_FAIL"); return false; }
    tec_forget();
    g_can.tx_enabled = true;
    return true;
}

/* Recompute the hardware acceptance filters from every live query.
 * `extra` is a query about to start (not yet visible through the engine state). */
static void refresh_filters(bool force, const can_query_t *extra)
{
    if (!g_can.ready) return;
    if (g_can.sniff) {             /* pass-through: hardware accepts everything */
        if (force || !s_filter_all || s_filter_n != 0) {
            s_filter_n = 0;
            s_filter_all = true;
            mcp_set_filters(NULL, 0, true);
            tec_forget();
        }
        return;
    }
    uint32_t ids[sizeof(s_filter_ids) / sizeof(s_filter_ids[0])];
    int n = 0;
    bool all = false;

    #define ADD_QUERY(qp) do { \
        if ((qp)->ext) all = true; \
        for (int _i = 0; _i < (qp)->nresp && n < (int)(sizeof(ids)/sizeof(ids[0])); _i++) { \
            uint32_t _v = (qp)->resp[_i]; bool _dup = false; \
            for (int _k = 0; _k < n; _k++) if (ids[_k] == _v) { _dup = true; break; } \
            if (!_dup) ids[n++] = _v; \
        } } while (0)

    for (int i = 0; i < CAN_MAX_SUBS; i++) if (g_can_subs[i].used) ADD_QUERY(&g_can_subs[i].q);
    for (uint8_t i = s_reqq_tail; i != s_reqq_head; i = (uint8_t)((i + 1) % CAN_REQ_QUEUE)) ADD_QUERY(&s_reqq[i]);
    if (s_eng.state != ENG_IDLE && s_eng.state != ENG_GAP) ADD_QUERY(&s_eng.q);
    if (extra) ADD_QUERY(extra);
    #undef ADD_QUERY

    if (n == 0) {   /* nothing pending: fall back to the OBD range */
        for (int i = 0; i < 8; i++) ids[n++] = 0x7E8u + (uint32_t)i;
    }

    bool same = !force && (all == s_filter_all) && (n == s_filter_n) &&
                memcmp(ids, s_filter_ids, sizeof(uint32_t) * (size_t)n) == 0;
    if (same) return;

    memcpy(s_filter_ids, ids, sizeof(uint32_t) * (size_t)n);
    s_filter_n = n;
    s_filter_all = all;
    mcp_set_filters(ids, n, all);
    tec_forget();          /* CONFIG entry cleared the error counters */
}

void can_sol_init(void)
{
    memset(g_can_subs, 0, sizeof(g_can_subs));
    memset(&s_eng, 0, sizeof(s_eng));
    g_can.ready = mcp_init();
    g_can.tx_enabled = false;
    led_set_can_ok(g_can.ready);
    if (g_can.ready) refresh_filters(true, NULL);
}

/* ------------------------------------------------------------------------ */
/* Emission                                                                  */
/* ------------------------------------------------------------------------ */

static void emit_response(uint32_t rx_id, const uint8_t *data, int len)
{
    static char buf[1400];
    char *p = buf;
    p += sprintf(p, "{\"id\":1,\"ts\":%lu", (unsigned long)now_ms());
    p += out_seq_field(p, 24);
    if (s_eng.slot >= 0) p += sprintf(p, ",\"d\":{\"a\":\"sub\",\"slot\":%d", s_eng.slot);
    else                 p += sprintf(p, ",\"d\":{\"a\":\"resp\"");
    p += sprintf(p, ",\"i\":\"0x%lX\",\"d\":[", (unsigned long)rx_id);
    for (int i = 0; i < len; i++) p += sprintf(p, i ? ",%u" : "%u", data[i]);
    p += sprintf(p, "]}}");
    out_line(buf, (size_t)(p - buf));
    g_can.responses++;
    g_can.last_activity_ms = now_ms();
    led_event(LED_EV_CAN);
}

static void emit_req_error(const char *err)
{
    /* "i" carries the first expected response id so the host can attribute the failure. */
    out_json("{\"id\":1,\"d\":{\"a\":\"resp\",\"err\":\"%s\",\"i\":\"0x%lX\",\"req\":\"0x%lX\"}}",
             err, (unsigned long)(s_eng.q.nresp ? s_eng.q.resp[0] : 0), (unsigned long)s_eng.q.req_id);
}

/* ------------------------------------------------------------------------ */
/* Engine                                                                    */
/* ------------------------------------------------------------------------ */

static void job_finish(bool ok, const char *err)
{
    if (s_eng.slot >= 0 && g_can_subs[s_eng.slot].used) {
        if (ok) g_can_subs[s_eng.slot].ok++;
        else    g_can_subs[s_eng.slot].timeouts++;
    } else if (s_eng.slot < 0 && !ok) {
        emit_req_error(err);
    }
    if (!ok) {
        if (strcmp(err, "TIMEOUT") == 0) g_can.timeouts++;
    }
    /* A request that never left the transmit buffer in 30 ms was not
     * acknowledged by anyone or never found the bus idle (ignition off, bus
     * asleep, wiring). Three in a row: stop the subscription traffic and
     * probe with one request per quiet_probe_ms until one goes out. */
    if (!ok && strcmp(err, "TX_TIMEOUT") == 0) {
        if (s_tx_to_streak < 255) s_tx_to_streak++;
        if (s_tx_to_streak >= 3 && g_can.quiet_probe_ms) {
            if (!g_can.bus_quiet) out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_BUS_QUIET\",\"on\":true}}");
            g_can.bus_quiet = true;
            hold_tx(g_can.quiet_probe_ms);
        }
    } else if (ok || strcmp(err, "TIMEOUT") == 0 || s_eng.total) {
        /* the request was transmitted and acknowledged */
        if (g_can.bus_quiet) out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_BUS_QUIET\",\"on\":false}}");
        g_can.bus_quiet = false;
        s_tx_to_streak = 0;
    }
    s_eng.state = ENG_GAP;
    s_eng.gap_until_ms = now_ms() + g_can.inter_request_gap_ms;
    if (g_can.tx_enabled) tec_watch();
}

static bool job_send_request(void)
{
    can_frame_t f = { .id = s_eng.q.req_id, .ext = s_eng.q.ext, .dlc = 8 };
    memset(f.data, 0, 8);
    memcpy(f.data, s_eng.q.req, s_eng.q.req_len);
    /* OBD/UDS requests are conventionally padded to 8 bytes; the host already
     * sends 8 bytes, shorter arrays are padded with zeros here. */
    if (mcp_tx_busy(TXB_ENGINE)) mcp_tx_abort(TXB_ENGINE);
    mcp_flush_rx();
    ilog("TX REQ 0x%lX len=%u attempt=%u", (unsigned long)f.id, s_eng.q.req_len, s_eng.attempt + 1);
    if (!mcp_tx(TXB_ENGINE, &f)) { g_can.tx_errors++; return false; }
    tx_wait_begin(g_can.bus_quiet ? 2u : 30u);
    s_eng.state = ENG_SENDING;
    s_eng.start_ms = now_ms();
    s_eng.deadline_ms = s_eng.start_ms + s_eng.q.timeout_ms;
    g_can.requests++;
    led_event(LED_EV_CAN);
    return true;
}

static void job_start(const can_query_t *q, int slot)
{
    s_eng.q = *q;
    s_eng.slot = slot;
    s_eng.attempt = 0;
    s_eng.received = s_eng.total = 0;
    refresh_filters(false, &s_eng.q);
    if (!job_send_request()) job_finish(false, "CAN_TX_FULL");
}

static bool pick_job(void)
{
    if (!g_can.tx_enabled) return false;
    uint32_t now = now_ms();
    if (s_hold) {
        if ((int32_t)(now - s_hold_until_ms) < 0) return false;
        s_hold = false;
    }

    if (s_reqq_tail != s_reqq_head) {
        can_query_t q = s_reqq[s_reqq_tail];
        s_reqq_tail = (uint8_t)((s_reqq_tail + 1) % CAN_REQ_QUEUE);
        job_start(&q, -1);
        return true;
    }
    for (int i = 0; i < CAN_MAX_SUBS; i++) {
        int slot = (s_rr + i) % CAN_MAX_SUBS;
        can_sub_t *s = &g_can_subs[slot];
        if (!s->used) continue;
        if ((uint32_t)(now - s->last_poll_ms) >= s->interval_ms || s->last_poll_ms == 0) {
            s->last_poll_ms = now;
            s_rr = (uint8_t)((slot + 1) % CAN_MAX_SUBS);
            job_start(&s->q, slot);
            return true;
        }
    }
    return false;
}

static bool id_expected(uint32_t id)
{
    for (int i = 0; i < s_eng.q.nresp; i++) if (s_eng.q.resp[i] == id) return true;
    return false;
}

static uint32_t fc_target_for(uint32_t rx_id)
{
    uint32_t tx = s_eng.q.req_id;
    if (tx == 0x7DF) return rx_id - 8;
    if (tx >= 0x7E0 && tx <= 0x7E7) return tx;
    if (rx_id >= 0x7E8 && rx_id <= 0x7EF) return rx_id - 8;
    return tx;
}

static void retry_or_fail(const char *err)
{
    g_can.isotp_errors++;
    if (s_eng.attempt < g_can.isotp_retries) {
        s_eng.attempt++;
        s_eng.received = s_eng.total = 0;
        ilog("retry after %s", err);
        if (job_send_request()) return;
    }
    job_finish(false, err);
}

static void handle_frame(const can_frame_t *f)
{
    if (!id_expected(f->id) || f->dlc == 0) { g_can.rx_other++; return; }

    if (!s_eng.q.isotp) {
        emit_response(f->id, f->data, f->dlc);
        job_finish(true, NULL);
        return;
    }

    uint8_t pci = f->data[0] >> 4;
    if (s_eng.state == ENG_WAIT_RESP) {
        if (pci == 0) {                                  /* single frame */
            uint8_t len = f->data[0] & 0x0F;
            if (len == 0 || len > 7 || len > f->dlc - 1) { g_can.rx_other++; return; }
            ilog("RX SF 0x%lX len=%u", (unsigned long)f->id, len);
            emit_response(f->id, f->data + 1, len);
            job_finish(true, NULL);
        } else if (pci == 1) {                           /* first frame */
            uint16_t total = (uint16_t)(((f->data[0] & 0x0F) << 8) | f->data[1]);
            if (total == 0 || total > CAN_ISOTP_MAX) { retry_or_fail("ISOTP_LEN"); return; }
            s_eng.rx_id = f->id;
            s_eng.total = total;
            s_eng.received = 0;
            int n = f->dlc - 2; if (n > 6) n = 6;
            memcpy(s_eng.buf, f->data + 2, (size_t)n);
            s_eng.received = (uint16_t)n;
            s_eng.expected_seq = 1;
            s_eng.fc_target = fc_target_for(f->id);
            uint8_t pad = g_can.fc_pad;
            can_frame_t fc = { .id = s_eng.fc_target, .ext = s_eng.q.ext, .dlc = 8,
                               .data = { 0x30, 0x00, g_can.isotp_stmin_ms, pad, pad, pad, pad, pad } };
            ilog("RX FF 0x%lX total=%u -> FC 0x%lX", (unsigned long)f->id, total, (unsigned long)fc.id);
            if (mcp_tx_busy(TXB_ENGINE)) mcp_tx_abort(TXB_ENGINE);
            if (!mcp_tx(TXB_ENGINE, &fc)) { g_can.tx_errors++; retry_or_fail("FC_TX_FAIL"); return; }
            /* Do not touch the receive buffers until the flow control frame
             * has left: the module answers 0xFF on SPI while it transmits,
             * and the ECU sends its first consecutive frame only afterwards. */
            tx_wait_begin(30u);
            s_eng.state = ENG_FC_SENDING;
            s_eng.fc_start_ms = now_ms();
        } else {
            g_can.rx_other++;
        }
        return;
    }

    /* ENG_WAIT_CF */
    if (f->id != s_eng.rx_id || pci != 2) { g_can.rx_other++; return; }
    uint8_t seq = f->data[0] & 0x0F;
    if (seq != s_eng.expected_seq) {
        if (seq == ((s_eng.expected_seq - 1) & 0x0F)) return;   /* duplicate */
        ilog("CF seq %u expected %u", seq, s_eng.expected_seq);
        retry_or_fail("ISOTP_SEQ");
        return;
    }
    int n = f->dlc - 1; if (n > 7) n = 7;
    if (s_eng.received + n > s_eng.total) n = s_eng.total - s_eng.received;
    memcpy(s_eng.buf + s_eng.received, f->data + 1, (size_t)n);
    s_eng.received = (uint16_t)(s_eng.received + n);
    s_eng.expected_seq = (uint8_t)((s_eng.expected_seq + 1) & 0x0F);
    if (s_eng.received >= s_eng.total) {
        ilog("complete %u bytes", s_eng.total);
        emit_response(s_eng.rx_id, s_eng.buf, s_eng.total);
        job_finish(true, NULL);
    }
}

static bool sniff_wanted(const can_frame_t *f)
{
    if (s_sn_n > 0) {
        bool hit = false;
        for (int i = 0; i < s_sn_n; i++) if (s_sn_ids[i] == f->id) { hit = true; break; }
        if (!hit) return false;
    }
    if (g_can.sniff_chg && !f->ext && f->id < 2048) {
        uint8_t *last = s_sn_last[f->id];
        if (last[0] == f->dlc + 1 && memcmp(last + 1, f->data, f->dlc) == 0) return false;
        last[0] = (uint8_t)(f->dlc + 1);
        memcpy(last + 1, f->data, f->dlc);
    }
    return true;
}

static void sniff_emit(const can_frame_t *f)
{
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "{\"id\":1,\"ts\":%lu", (unsigned long)now_ms());
    n += out_seq_field(buf + n, sizeof(buf) - (size_t)n);
    n += snprintf(buf + n, sizeof(buf) - (size_t)n, ",\"d\":{\"a\":\"sniff\",\"t\":%lu,\"i\":\"0x%lX\"%s,\"x\":\"",
                  (unsigned long)time_us_32(), (unsigned long)f->id, f->ext ? ",\"e\":true" : "");
    for (int i = 0; i < f->dlc; i++) n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%02X", f->data[i]);
    n += snprintf(buf + n, sizeof(buf) - (size_t)n, "\"}}");
    if (out_line(buf, (size_t)n)) g_can.sniff_out++;
}

static void sniff_task(void)
{
    can_frame_t f[2];
    for (int i = 0; i < 4; i++) {
        int n = mcp_read_pending(f);
        if (n == 0) break;
        for (int k = 0; k < n; k++) {
            g_can.sniff_rx++;
            if (sniff_wanted(&f[k])) sniff_emit(&f[k]);
        }
    }
    uint32_t now = now_ms();
    if (now - s_sn_eflg_ms >= 100) {            /* overflow / error flags, 10 Hz */
        s_sn_eflg_ms = now;
        uint8_t eflg = mcp_read_reg(0x2D /*EFLG*/);
        if (eflg != 0xFF && (eflg & 0xC0)) { g_can.sniff_ovr++; mcp_bit_modify(0x2D, 0xC0, 0x00); }
        uint8_t st;
        if (mcp_int_asserted() && mcp_poll_status(&st) && !(st & 0x03))
            mcp_bit_modify(0x2C /*CANINTF*/, 0xFC, 0x00);
    }
}

/* Controller supervision, once a second.
 *  - chip not responding / configuration lost  -> hardware re-init (SPI RESET,
 *    bit timing, filters, LISTEN). TX stays disabled until the host asks for
 *    NORMAL again (its solicited watchdog does that by itself).
 *  - valid but unexpected mode -> put it back; three failures -> re-init.
 * Nothing here ever drives the bus; the worst case is a silent gateway. */
static uint32_t s_guard_ms, s_reinit_ms;
bool g_can_guard_on = true;              /* bench: can_guard {"on":false} pauses supervision */
static int s_guard_dead, s_guard_fail;

static void can_reinit(const char *why)
{
    uint32_t now = now_ms();
    if ((uint32_t)(now - s_reinit_ms) < 5000) return;     /* at most one per 5 s */
    s_reinit_ms = now;
    g_can.tx_enabled = false;
    s_eng.state = ENG_IDLE;
    s_reqq_head = s_reqq_tail = 0;
    g_can.ready = mcp_init();                               /* LISTEN, OBD filters */
    led_set_can_ok(g_can.ready);
    if (g_can.ready) refresh_filters(true, NULL);
    g_can.reinits++;
    tec_forget();
    s_guard_dead = s_guard_fail = 0;
    out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_REINIT\",\"why\":\"%s\",\"ok\":%s,\"n\":%lu}}",
             why, g_can.ready ? "true" : "false", (unsigned long)g_can.reinits);
}

static void mode_guard(uint32_t now)
{
    if (!g_can_guard_on) return;
    if ((uint32_t)(now - s_guard_ms) < 1000) return;
    if (can_sol_tx_in_flight()) return;          /* no SPI while our frame is on the wire */
    s_guard_ms = now;
    if (!mcp_alive()) {
        if (s_guard_dead == 0)
            out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_NOT_ALIVE\",\"canstat\":\"%02X\",\"cnf\":\"%02X%02X%02X\",\"canctrl\":\"%02X\"}}",
                     mcp_read_reg(0x0E), mcp_read_reg(0x2A), mcp_read_reg(0x29), mcp_read_reg(0x28), mcp_read_reg(0x0F));
        if (++s_guard_dead >= 2) can_reinit("DEAD");
        return;
    }
    s_guard_dead = 0;
    if (g_can.tx_enabled && (mcp_read_reg(0x2D /*EFLG*/) & 0x20 /*TXBO*/)) {
        can_reinit("BUSOFF");       /* we were hurting the bus: silence until the host re-enables TX */
        return;
    }
    uint8_t want = (g_can.tx_enabled && !g_can.sniff) ? MCP_MODE_NORMAL : MCP_MODE_LISTEN;
    uint8_t have = mcp_get_mode();
    if (have == want) { s_guard_fail = 0; return; }
    bool ok = mcp_set_mode(want);
    g_can.mode_fixes++;
    out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_MODE_FIX\",\"from\":\"%s\",\"to\":\"%s\",\"ok\":%s,\"n\":%lu}}",
             mcp_mode_name(have), mcp_mode_name(want), ok ? "true" : "false", (unsigned long)g_can.mode_fixes);
    if (ok) s_guard_fail = 0;
    else if (++s_guard_fail >= 3) can_reinit("MODE_STUCK");
}

/* INT asserted with nothing to read, or after a read: error/overflow flags.
 * EFLG bit 6 RX0OVR, bit 7 RX1OVR = a frame was dropped because the buffer
 * (and its rollover target) was still full. */
static void rx_overflow_check(void)
{
    if (!mcp_int_asserted()) return;
    uint8_t st;
    if (!mcp_poll_status(&st) || (st & 0x03)) return;   /* frames pending: next pass */
    uint8_t eflg = mcp_read_reg(0x2D /*EFLG*/);
    if (eflg != 0xFF && (eflg & 0xC0)) {
        g_can.rx_overflows++;
        mcp_bit_modify(0x2D, 0xC0, 0x00);
    }
    mcp_bit_modify(0x2C /*CANINTF*/, 0xFC, 0x00);
}

void can_sol_task(void)
{
    if (!g_can.ready) {
        /* controller absent or dead: keep trying to bring it back (LISTEN only) */
        if (mcp_present()) mode_guard(now_ms());
        else can_reinit("ABSENT");
        return;
    }
    mode_guard(now_ms());
    if (g_can.sniff) { sniff_task(); return; }
    uint32_t now = now_ms();

    if (s_raw_quiet && can_sol_tx_in_flight()) return;       /* a raw "tx" frame is leaving */

    switch (s_eng.state) {
    case ENG_IDLE:
        if (s_filters_dirty) { s_filters_dirty = false; refresh_filters(false, NULL); }
        pick_job();
        break;

    case ENG_GAP:
        if ((int32_t)(now - s_eng.gap_until_ms) >= 0) {
            s_eng.state = ENG_IDLE;
            if (s_filters_dirty) { s_filters_dirty = false; refresh_filters(false, NULL); }
            pick_job();
        }
        break;

    case ENG_SENDING: {
        txw_t w = tx_wait();
        if (w == TXW_DONE) {
            s_eng.state = ENG_WAIT_RESP;
            /* the response timeout counts from the moment the request left */
            s_eng.deadline_ms = now_ms() + s_eng.q.timeout_ms;
        } else if (w == TXW_TIMEOUT) {
            /* not on the bus within 30 ms (2 ms for a probe on a quiet bus) */
            g_can.tx_abort_to++;
            g_can.tx_errors++;
            job_finish(false, "TX_TIMEOUT");
        }
        break;
    }

    case ENG_FC_SENDING: {
        txw_t w = tx_wait();
        if (w == TXW_DONE) {
            s_eng.state = ENG_WAIT_CF;
        } else if (w == TXW_TIMEOUT) {
            g_can.tx_errors++;
            g_can.fc_timeouts++;
            retry_or_fail("FC_TX_TIMEOUT");
        }
        break;
    }

    case ENG_WAIT_RESP:
    case ENG_WAIT_CF:
        if (mcp_int_asserted()) {
            can_frame_t f[2];
            for (int i = 0; i < 2 && (s_eng.state == ENG_WAIT_RESP || s_eng.state == ENG_WAIT_CF); i++) {
                int n = mcp_read_pending(f);
                if (n == 0) break;
                for (int k = 0; k < n; k++) {
                    if (s_eng.state == ENG_WAIT_RESP || s_eng.state == ENG_WAIT_CF) handle_frame(&f[k]);
                    else g_can.rx_other++;
                }
            }
            /* INT may also be an error flag, and a full buffer that overflowed
             * sets RXnOVR: count it (a lost frame) and clear both. */
            rx_overflow_check();
        }
        if (s_eng.state != ENG_GAP && (int32_t)(now - s_eng.deadline_ms) >= 0) {
            if (s_eng.q.isotp && s_eng.state == ENG_WAIT_CF) {
                ilog("CF timeout %u/%u", s_eng.received, s_eng.total);
                retry_or_fail("TIMEOUT");
            } else {
                ilog("response timeout");
                job_finish(false, "TIMEOUT");
            }
        }
        break;
    }

    if (s_diag_due && !can_sol_tx_in_flight()) can_sol_emit_diag();

    /* Keep the receive buffers from sitting full while idle (stray traffic
     * that slipped through the filters would otherwise pin INT low). */
    if ((s_eng.state == ENG_IDLE || s_eng.state == ENG_GAP) && mcp_int_asserted()) {
        can_frame_t f[2];
        int n = mcp_read_pending(f);
        if (n) g_can.rx_other += (uint32_t)n;
        else rx_overflow_check();
    }
}

/* ------------------------------------------------------------------------ */
/* Host actions                                                              */
/* ------------------------------------------------------------------------ */

void can_sol_action_tx(const can_frame_t *f)
{
    if (g_can.sniff) { out_sys_err("CAN_SNIFF_ACTIVE"); return; }
    if (!ensure_tx_enabled()) return;
    if (can_sol_tx_in_flight()) { out_sys_err("CAN_TX_FULL"); return; }   /* SPI stays quiet while a frame leaves */
    if (!mcp_tx(TXB_RAW, f)) { out_sys_err("CAN_TX_FULL"); return; }
    /* One attempt (one-shot mode), not supervised: bench use. Keep off SPI
     * until the frame and the module's recovery time have passed. */
    s_raw_quiet_until_us = time_us_32() + 1500;
    s_raw_quiet = true;
    g_can.raw_tx++;
    led_event(LED_EV_CAN);
}

void can_sol_action_req(const can_query_t *q)
{
    if (g_can.sniff) { out_sys_err("CAN_SNIFF_ACTIVE"); return; }
    if (!ensure_tx_enabled()) return;
    uint8_t next = (uint8_t)((s_reqq_head + 1) % CAN_REQ_QUEUE);
    if (next == s_reqq_tail) { out_sys_err("CAN_REQ_QUEUE_FULL"); return; }
    s_reqq[s_reqq_head] = *q;
    s_reqq_head = next;
}

void can_sol_action_sub(int slot, const can_query_t *q, uint32_t interval_ms)
{
    if (slot < 0 || slot >= CAN_MAX_SUBS) { out_sys_err("INVALID_SLOT"); return; }
    if (g_can.sniff) { out_sys_err("CAN_SNIFF_ACTIVE"); return; }
    if (!ensure_tx_enabled()) return;
    can_sub_t *s = &g_can_subs[slot];
    s->q = *q;
    s->interval_ms = interval_ms ? interval_ms : 1000;
    s->last_poll_ms = 0;
    s->ok = s->timeouts = 0;
    s->used = true;
    s_filters_dirty = true;                 /* applied by the engine between two jobs: CONFIG entry would abort a frame in flight */
    out_json("{\"id\":0,\"d\":{\"msg\":\"SUB_OK\",\"slot\":%d}}", slot);
}

void can_sol_action_unsub(int slot)
{
    if (slot < 0) {
        for (int i = 0; i < CAN_MAX_SUBS; i++) g_can_subs[i].used = false;
        s_filters_dirty = true;
        out_json("{\"id\":0,\"d\":{\"msg\":\"UNSUB_ALL\"}}");
        return;
    }
    if (slot >= CAN_MAX_SUBS || !g_can_subs[slot].used) { out_sys_err("SLOT_NOT_FOUND"); return; }
    g_can_subs[slot].used = false;
    s_filters_dirty = true;
    out_json("{\"id\":0,\"d\":{\"msg\":\"UNSUB_OK\",\"slot\":%d}}", slot);
}

void can_sol_action_list(void)
{
    static char buf[2048];
    size_t cap = sizeof(buf);
    int n = snprintf(buf, cap, "{\"id\":0,\"d\":{\"subs\":[");
    bool first = true;
    for (int i = 0; i < CAN_MAX_SUBS && (size_t)n < cap - 8; i++) {
        can_sub_t *s = &g_can_subs[i];
        if (!s->used) continue;
        n += snprintf(buf + n, cap - (size_t)n,
                      "%s{\"slot\":%d,\"i\":\"0x%lX\",\"int\":%lu,\"ok\":%lu,\"to\":%lu%s}",
                      first ? "" : ",", i, (unsigned long)s->q.req_id, (unsigned long)s->interval_ms,
                      (unsigned long)s->ok, (unsigned long)s->timeouts, s->q.isotp ? ",\"isotp\":true" : "");
        first = false;
    }
    if ((size_t)n > cap - 8) n = (int)cap - 8;
    n += snprintf(buf + n, cap - (size_t)n, "]}}");
    out_line(buf, (size_t)n);
}

void can_sol_action_mode(bool normal)
{
    if (!g_can.ready) { out_sys_err("CAN_OFFLINE"); return; }
    if (normal) {
        if (g_can.tx_enabled && mcp_get_mode() == MCP_MODE_NORMAL) {   /* already there: no mode flip */
            out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_MODE\",\"m\":\"NORMAL\"}}"); return;
        }
        if (mcp_enable_tx()) { tec_forget(); g_can.tx_enabled = true; out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_MODE\",\"m\":\"NORMAL\"}}"); }
        else out_sys_err("MODE_SWITCH_FAIL");
    } else {
        /* abandon any job, drop subscriptions (v2.x behaviour) */
        bool flying = can_sol_tx_in_flight();
        s_eng.state = ENG_IDLE;
        s_reqq_head = s_reqq_tail = 0;
        for (int i = 0; i < CAN_MAX_SUBS; i++) g_can_subs[i].used = false;
        if (flying) {                    /* let the one attempt pass, then withdraw what is left */
            mcp_spi_pause(1500); mcp_tx_abort(TXB_ENGINE); mcp_tx_abort(TXB_RAW); s_raw_quiet = false;
        }
        if (mcp_set_mode(MCP_MODE_LISTEN)) { g_can.tx_enabled = false; out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_MODE\",\"m\":\"LISTEN\"}}"); }
        else out_sys_err("MODE_SWITCH_FAIL");
        refresh_filters(false, NULL);
    }
}

void can_sol_action_sniff(bool on, bool chg, const uint32_t *ids, int n)
{
    if (!g_can.ready) { out_sys_err("CAN_OFFLINE"); return; }
    if (on) {
        /* same teardown as "mode listen": abandon jobs, drop subscriptions */
        bool flying = can_sol_tx_in_flight();
        s_eng.state = ENG_IDLE;
        s_reqq_head = s_reqq_tail = 0;
        for (int i = 0; i < CAN_MAX_SUBS; i++) g_can_subs[i].used = false;
        if (flying) {                    /* let the one attempt pass, then withdraw what is left */
            mcp_spi_pause(1500); mcp_tx_abort(TXB_ENGINE); mcp_tx_abort(TXB_RAW); s_raw_quiet = false;
        }
        if (!mcp_set_mode(MCP_MODE_LISTEN)) { out_sys_err("MODE_SWITCH_FAIL"); return; }
        g_can.tx_enabled = false;
        if (n > CAN_SNIFF_MAX_IDS) n = CAN_SNIFF_MAX_IDS;
        s_sn_n = n > 0 ? n : 0;
        for (int i = 0; i < s_sn_n; i++) s_sn_ids[i] = ids[i];
        memset(s_sn_last, 0, sizeof(s_sn_last));
        g_can.sniff_chg = chg;
        g_can.sniff_rx = g_can.sniff_out = g_can.sniff_ovr = 0;
        g_can.sniff = true;
        refresh_filters(true, NULL);
        mcp_flush_rx();
    } else {
        g_can.sniff = false;
        s_filter_n = -1;
        refresh_filters(true, NULL);
        mcp_flush_rx();
    }
    out_json("{\"id\":0,\"d\":{\"msg\":\"CAN_SNIFF\",\"on\":%s,\"chg\":%s,\"ids\":%d}}",
             g_can.sniff ? "true" : "false", g_can.sniff_chg ? "true" : "false", s_sn_n);
}

void can_sol_action_looptest(unsigned n)
{
    if (!g_can.ready) { out_sys_err("CAN_OFFLINE"); return; }
    if (g_can.tx_enabled || g_can.sniff) { out_sys_err("CAN_BUSY"); return; }   /* only from idle LISTEN */
    unsigned ff, reads, txf, rxb;
    bool ok = mcp_loopback_test(n, &ff, &reads, &txf, &rxb);
    s_filter_n = -1;
    refresh_filters(true, NULL);            /* acceptance filters back (CONFIG -> LISTEN) */
    mcp_flush_rx();
    out_json("{\"id\":0,\"d\":{\"can_looptest\":{\"ok\":%s,\"n\":%u,\"reads\":%u,\"ff_reads\":%u,\"tx_fail\":%u,\"rx_bad\":%u,\"mode\":\"%s\"}}}",
             ok ? "true" : "false", n, reads, ff, txf, rxb, mcp_mode_name(mcp_get_mode()));
}

void can_sol_emit_diag(void)
{
    if (can_sol_tx_in_flight()) { s_diag_due = true; return; }   /* reads registers: after the frame */
    s_diag_due = false;
    if (!mcp_present()) { out_json("{\"id\":0,\"d\":{\"can_diag\":{\"mode\":\"ABSENT\"}}}"); return; }
    uint8_t tec, rec, eflg;
    mcp_get_errors(&tec, &rec, &eflg);
    int nsubs = 0;
    for (int i = 0; i < CAN_MAX_SUBS; i++) if (g_can_subs[i].used) nsubs++;
    out_json("{\"id\":0,\"d\":{\"can_diag\":{\"mode\":\"%s\",\"tec\":%u,\"rec\":%u,\"eflg\":\"%02X\","
             "\"req\":%lu,\"resp\":%lu,\"to\":%lu,\"txerr\":%lu,\"isotp_err\":%lu,\"other\":%lu,\"subs\":%d,\"eng\":%d,\"mode_fix\":%lu,\"reinit\":%lu,\"alive\":%s,\"resync\":%lu,\"tx_blocked\":%lu,\"mloa\":%lu,\"berr\":%lu,\"tx_to\":%lu,"
             "\"busoff\":%lu,\"tec_up\":%lu,\"rxovr\":%lu,\"garbled\":%lu,\"badst\":%lu,\"fc_to\":%lu,\"quiet\":%d,"
             "\"tx_retry\":%lu,\"poll_bad\":%lu}}}",
             mcp_mode_name(mcp_get_mode()), tec, rec, eflg,
             (unsigned long)g_can.requests, (unsigned long)g_can.responses, (unsigned long)g_can.timeouts,
             (unsigned long)g_can.tx_errors, (unsigned long)g_can.isotp_errors, (unsigned long)g_can.rx_other,
             nsubs, (int)s_eng.state, (unsigned long)g_can.mode_fixes, (unsigned long)g_can.reinits, mcp_alive() ? "true" : "false", (unsigned long)mcp_spi_resyncs(), (unsigned long)mcp_tx_blocked(), (unsigned long)g_can.tx_mloa, (unsigned long)g_can.tx_berr, (unsigned long)g_can.tx_abort_to,
             (unsigned long)g_can.busoffs, (unsigned long)g_can.tec_up, (unsigned long)g_can.rx_overflows,
             (unsigned long)mcp_rx_garbled(), (unsigned long)mcp_bad_status(), (unsigned long)g_can.fc_timeouts, g_can.bus_quiet ? 1 : 0,
             (unsigned long)g_can.tx_retries, (unsigned long)g_can.tx_poll_bad);
    if (g_can.sniff)
        out_json("{\"id\":0,\"d\":{\"can_sniff\":{\"rx\":%lu,\"out\":%lu,\"ovr\":%lu}}}",
                 (unsigned long)g_can.sniff_rx, (unsigned long)g_can.sniff_out, (unsigned long)g_can.sniff_ovr);
}
