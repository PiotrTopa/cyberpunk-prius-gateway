#include "hardware/pio.h"
#include "commands.h"
#include "config.h"
#include "out.h"
#include "json_util.h"
#include "avclan.h"
#include "can_sol.h"
#include "mcp2515.h"
#include "rs485.h"
#include "hardware/gpio.h"
#include "usb_cdc.h"
#include "led.h"
#include "avc_pers.h"
#include "pers_store.h"

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "hardware/watchdog.h"
#include <string.h>
#include <stdio.h>

bool g_log_rx = false;

static uint32_t s_boot_ms;
static uint8_t  s_hb_counter;

#define MAX_TOKENS 200

/* ------------------------------------------------------------------------ */
/* helpers                                                                   */
/* ------------------------------------------------------------------------ */

static bool parse_query(const json_t *j, int d, can_query_t *q)
{
    memset(q, 0, sizeof(*q));
    int ti = json_obj_get(j, d, "i");
    if (!json_get_hexint(j, ti, &q->req_id)) { out_sys_err("BAD_CAN_ID"); return false; }

    int arr = json_obj_get(j, d, "d");
    int n = json_count(j, arr);
    if (arr < 0 || n < 0 || n > 8) { out_sys_err("BAD_CAN_DATA"); return false; }
    for (int i = 0; i < n; i++) {
        uint32_t v;
        if (!json_get_int_base(j, json_array_item(j, arr, i), 10, &v) || v > 255) { out_sys_err("BAD_CAN_DATA"); return false; }
        q->req[i] = (uint8_t)v;
    }
    q->req_len = (uint8_t)n;

    bool e = false;
    json_get_bool(j, json_obj_get(j, d, "e"), &e);
    q->ext = e;

    long t = 100;
    json_get_long(j, json_obj_get(j, d, "t"), &t);
    if (t < 10) t = 10;
    if (t > 10000) t = 10000;
    q->timeout_ms = (uint32_t)t;

    bool isotp = false;
    json_get_bool(j, json_obj_get(j, d, "isotp"), &isotp);
    if (t >= 300) isotp = true;          /* v2.x: long timeout implies multi-frame */
    q->isotp = isotp;

    int r = json_obj_get(j, d, "r");
    if (r >= 0 && json_count(j, r) > 0) {
        int nr = json_count(j, r);
        if (nr > CAN_MAX_RESP_IDS) nr = CAN_MAX_RESP_IDS;
        for (int i = 0; i < nr; i++) {
            uint32_t v;
            if (!json_get_hexint(j, json_array_item(j, r, i), &v)) { out_sys_err("BAD_RESP_ID"); return false; }
            q->resp[i] = v;
        }
        q->nresp = (uint8_t)nr;
    } else {
        for (int i = 0; i < 8; i++) q->resp[i] = 0x7E8u + (uint32_t)i;
        q->nresp = 8;
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* id 0: system                                                              */
/* ------------------------------------------------------------------------ */

static void handle_sys(const json_t *j, int d)
{
    int t;
    bool b;

    if ((t = json_obj_get(j, d, "seq")) >= 0 && json_get_bool(j, t, &b)) {
        g_out.seq_enabled = b;
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"seq\":%s}}", b ? "true" : "false");
    }
    if ((t = json_obj_get(j, d, "isotp_debug")) >= 0 && json_get_bool(j, t, &b)) {
        g_can.isotp_debug = b;
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"isotp_debug\":%s}}", b ? "true" : "false");
    }
    if ((t = json_obj_get(j, d, "test")) >= 0) {
        if (json_str_eq(j, t, "rs485")) {
            if (!g_rs485.ready) out_json("{\"id\":0,\"d\":{\"test\":\"rs485\",\"err\":\"NOT_INIT\"}}");
            else out_json("{\"id\":0,\"d\":{\"test\":\"rs485\",\"w\":%d,\"ok\":true}}", rs485_test_pattern());
        } else if (json_str_eq(j, t, "avc")) {
            bool rx_idle, rx_drive, rx_after;
            avclan_test_loopback(&rx_idle, &rx_drive, &rx_after);
            out_json("{\"id\":0,\"d\":{\"test\":\"avc\",\"rx_idle\":%d,\"rx_drive\":%d,\"rx_after\":%d}}",
                     rx_idle ? 1 : 0, rx_drive ? 1 : 0, rx_after ? 1 : 0);
        } else if (json_str_eq(j, t, "tx_pio")) {
            out_json("{\"id\":0,\"d\":{\"msg\":\"TX_PIO_PULSE\"}}");
        } else if (json_str_eq(j, t, "tx_c")) {
            pio_sm_set_enabled(pio1, 1, false);
            pio_sm_clear_fifos(pio1, 1);
            pio_sm_restart(pio1, 1);
            pio_sm_clkdiv_restart(pio1, 1);
            pio_sm_exec(pio1, 1, pio_encode_jmp(0));
            
            pio_sm_put(pio1, 1, 16);          /* nbits-1 */
            pio_sm_put(pio1, 1, 0xAAAAAAAA);  /* data */
            
            pio_sm_set_enabled(pio1, 1, true);
            out_json("{\"id\":0,\"d\":{\"test\":\"tx_c\",\"ok\":true}}");
        } else if (json_str_eq(j, t, "tx_high")) {
            avclan_test_tx(1);
            out_json("{\"id\":0,\"d\":{\"test\":\"tx_high\",\"gp1\":1,\"gp0\":%d}}", avclan_rx_level() ? 1 : 0);
        } else if (json_str_eq(j, t, "tx_low")) {
            avclan_test_tx(0);
            out_json("{\"id\":0,\"d\":{\"test\":\"tx_low\",\"gp1\":0,\"gp0\":%d}}", avclan_rx_level() ? 1 : 0);
        } else if (json_str_eq(j, t, "tx_sq")) {
            out_json("{\"id\":0,\"d\":{\"test\":\"tx_sq\",\"status\":\"running_10s\"}}");
            avclan_test_tx(2);
            out_json("{\"id\":0,\"d\":{\"test\":\"tx_sq\",\"status\":\"done\"}}");
        }
    }

    int a = json_obj_get(j, d, "a");
    if (a < 0) return;

    if (json_str_eq(j, a, "whoami") || json_str_eq(j, a, "identify") || json_str_eq(j, a, "id")) {
        sys_emit_ident();
    } else if (json_str_eq(j, a, "stats")) {
        sys_emit_stats();
    } else if (json_str_eq(j, a, "rs485_pins")) {
        /* Pad levels as the MCU reads them back, plus direction and function. */
        out_json("{\"id\":0,\"d\":{\"rs485_pins\":{\"hold\":%d,\"gp10_de\":%d,\"gp7_de\":%d,\"gp8_tx\":%d,\"gp9_rx\":%d,"
                 "\"out10\":%d,\"out7\":%d,\"out8\":%d,\"fn8\":%d,\"fn9\":%d,\"fn10\":%d}}}",
                 rs485_holding() ? 1 : 0, gpio_get(PIN_RS485_DE), gpio_get(PIN_RS485_DE_V2),
                 gpio_get(PIN_RS485_TX), gpio_get(PIN_RS485_RX),
                 gpio_is_dir_out(PIN_RS485_DE), gpio_is_dir_out(PIN_RS485_DE_V2), gpio_is_dir_out(PIN_RS485_TX),
                 (int)gpio_get_function(PIN_RS485_TX), (int)gpio_get_function(PIN_RS485_RX), (int)gpio_get_function(PIN_RS485_DE));
    } else if (json_str_eq(j, a, "rs485_probe")) {
        /* {"a":"rs485_probe","drive":true|false,"pin":8|9,"lvl":0|1,"s":1..120} */
        bool drive = false; long pin = PIN_RS485_TX, lvl = 0, s = 5;
        json_get_bool(j, json_obj_get(j, d, "drive"), &drive);
        json_get_long(j, json_obj_get(j, d, "pin"), &pin);
        json_get_long(j, json_obj_get(j, d, "lvl"), &lvl);
        json_get_long(j, json_obj_get(j, d, "s"), &s);
        if (s < 1) s = 1;
        if (s > 120) s = 120;
        rs485_probe(drive, (unsigned)pin, lvl != 0, (uint32_t)s * 1000u);
        out_json("{\"id\":0,\"d\":{\"rs485_probe\":{\"drive\":%d,\"pin\":%ld,\"lvl\":%d,\"s\":%ld}}}", drive ? 1 : 0, pin, lvl ? 1 : 0, s);
    } else if (json_str_eq(j, a, "can_spitest")) {
        long n = 1000; json_get_long(j, json_obj_get(j, d, "n"), &n);
        if (n < 1) n = 1; if (n > 20000) n = 20000;
        unsigned bc, bm, bs;
        uint32_t t0 = time_us_32();
        mcp_spi_test((unsigned)n, &bc, &bm, &bs);
        out_json("{\"id\":0,\"d\":{\"can_spitest\":{\"n\":%ld,\"bad_cnf\":%u,\"bad_mode\":%u,\"unstable\":%u,\"us\":%lu}}}",
                 n, bc, bm, bs, (unsigned long)(time_us_32() - t0));
    } else if (json_str_eq(j, a, "can_peek")) {
        /* raw register snapshot, no reset; "resync" = 2 ms CS-high pause first */
        long rs = 0; json_get_long(j, json_obj_get(j, d, "resync"), &rs);   /* pause in us */
        if (rs > 0) mcp_spi_pause((uint32_t)rs);
        out_json("{\"id\":0,\"d\":{\"can_peek\":{\"canstat\":\"%02X\",\"canctrl\":\"%02X\",\"cnf\":\"%02X%02X%02X\",\"tec\":%u,\"eflg\":\"%02X\",\"txb0\":\"%02X\",\"int\":%d}}}",
                 mcp_read_reg(0x0E), mcp_read_reg(0x0F), mcp_read_reg(0x2A), mcp_read_reg(0x29), mcp_read_reg(0x28),
                 mcp_read_reg(0x1C), mcp_read_reg(0x2D), mcp_read_reg(0x30), mcp_int_asserted() ? 1 : 0);
    } else if (json_str_eq(j, a, "can_guard")) {
        bool on = true; json_get_bool(j, json_obj_get(j, d, "on"), &on);
        g_can_guard_on = on;
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"can_guard\":%s}}", on ? "true" : "false");
    } else if (json_str_eq(j, a, "can_gap")) {
        long us = 20; json_get_long(j, json_obj_get(j, d, "us"), &us);
        if (us < 0) us = 0; if (us > 1000) us = 1000;
        mcp_set_gap_us((uint32_t)us);
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"can_gap_us\":%ld}}", us);
    } else if (json_str_eq(j, a, "can_spi")) {
        long hz = 0; json_get_long(j, json_obj_get(j, d, "hz"), &hz);
        if (hz < 100000) hz = 100000; if (hz > 10000000) hz = 10000000;
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"can_spi_hz\":%lu}}", (unsigned long)mcp_spi_set_hz((uint32_t)hz));
    } else if (json_str_eq(j, a, "gpio_all")) {
        out_json("{\"id\":0,\"d\":{\"gpio_all\":\"%08lX\"}}", (unsigned long)gpio_get_all());
    } else if (json_str_eq(j, a, "rs485_hold")) {
        /* {"a":"rs485_hold","tx":0|1,"s":1..120} */
        long tx = 1, s = 10;
        json_get_long(j, json_obj_get(j, d, "tx"), &tx);
        json_get_long(j, json_obj_get(j, d, "s"), &s);
        if (s < 1) s = 1;
        if (s > 120) s = 120;
        rs485_hold(tx != 0, (uint32_t)s * 1000u);
        out_json("{\"id\":0,\"d\":{\"rs485_hold\":{\"de\":1,\"tx\":%d,\"s\":%ld}}}", tx ? 1 : 0, s);
    } else if (json_str_eq(j, a, "rs485_diag")) {
        if (rs485_holding()) { out_sys_err("RS485_HOLD_ACTIVE"); return; }
        uint8_t lv[6];
        rs485_diag(lv);
        out_json("{\"id\":0,\"d\":{\"rs485_diag\":{\"rx_de0\":[%d,%d,%d],\"rx_de1\":[%d,%d,%d],\"pulls\":\"none,up,down\"}}}",
                 lv[0], lv[1], lv[2], lv[3], lv[4], lv[5]);
    } else if (json_str_eq(j, a, "avc_raw")) {
        bool on = true;
        json_get_bool(j, json_obj_get(j, d, "on"), &on);
        avclan_set_raw(on);
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"avc_raw\":%s}}", on ? "true" : "false");
    } else if (json_str_eq(j, a, "avc_err")) {
        bool on = true;
        json_get_bool(j, json_obj_get(j, d, "on"), &on);
        g_avc.debug_errors = on;
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"avc_err\":%s}}", on ? "true" : "false");
    } else if (json_str_eq(j, a, "avc_cfg")) {
        long v;
        int pol = json_obj_get(j, d, "pol");
        if ((t = json_obj_get(j, d, "ack")) >= 0) {
            uint32_t a = 0;
            if (json_get_hexint(j, t, &a) && a <= 0xFFF) avclan_set_ack_addr((uint16_t)a);
            else avclan_set_ack_addr(0);
        }
        if ((t = json_obj_get(j, d, "glitch")) >= 0 && json_get_long(j, t, &v) && v > 0 && v < 100) g_avc_thr.glitch_us = (uint16_t)v;
        if ((t = json_obj_get(j, d, "t1")) >= 0 && json_get_long(j, t, &v) && v > 0 && v < 200)     g_avc_thr.one_max_us = (uint16_t)v;
        if ((t = json_obj_get(j, d, "t0")) >= 0 && json_get_long(j, t, &v) && v > 0 && v < 1000)    g_avc_thr.zero_max_us = (uint16_t)v;
        if ((t = json_obj_get(j, d, "tstart")) >= 0 && json_get_long(j, t, &v) && v > 0 && v < 5000) g_avc_thr.start_max_us = (uint16_t)v;
        if (pol >= 0) {
            if (json_str_eq(j, pol, "auto"))     avclan_set_polarity(AVC_POL_AUTO);
            else if (json_str_eq(j, pol, "hi"))  avclan_set_polarity(AVC_POL_DOMINANT_HIGH);
            else if (json_str_eq(j, pol, "lo"))  avclan_set_polarity(AVC_POL_DOMINANT_LOW);
        }
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"avc_cfg\":{\"pol\":\"%s\",\"glitch\":%u,\"t1\":%u,\"t0\":%u,\"tstart\":%u,\"ack\":\"%03X\"}}}",
                 g_avc.dominant_low ? "lo" : "hi", g_avc_thr.glitch_us, g_avc_thr.one_max_us,
                 g_avc_thr.zero_max_us, g_avc_thr.start_max_us, g_avc.ack_addr);
    } else if (json_str_eq(j, a, "can_cfg")) {
        long v;
        if ((t = json_obj_get(j, d, "stmin")) >= 0 && json_get_long(j, t, &v) && v >= 0 && v <= 127)   g_can.isotp_stmin_ms = (uint8_t)v;
        if ((t = json_obj_get(j, d, "gap")) >= 0 && json_get_long(j, t, &v) && v >= 0 && v <= 5000)    g_can.inter_request_gap_ms = (uint16_t)v;
        if ((t = json_obj_get(j, d, "retries")) >= 0 && json_get_long(j, t, &v) && v >= 0 && v <= 5)   g_can.isotp_retries = (uint8_t)v;
        if ((t = json_obj_get(j, d, "busoff_hold")) >= 0 && json_get_long(j, t, &v) && v >= 0 && v <= 600000) g_can.busoff_hold_ms = (uint32_t)v;
        if ((t = json_obj_get(j, d, "quiet")) >= 0 && json_get_long(j, t, &v) && v >= 0 && v <= 60000)  g_can.quiet_probe_ms = (uint32_t)v;
        if ((t = json_obj_get(j, d, "pad")) >= 0 && json_get_long(j, t, &v) && v >= 0 && v <= 255)      g_can.fc_pad = (uint8_t)v;
        if ((t = json_obj_get(j, d, "txsettle")) >= 0 && json_get_long(j, t, &v) && v >= 0 && v <= 20000) g_can.tx_settle_us = (uint32_t)v;
        if ((t = json_obj_get(j, d, "txpoll")) >= 0 && json_get_long(j, t, &v) && v >= 100 && v <= 30000) g_can.tx_poll_us = (uint32_t)v;
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"can_cfg\":{\"stmin\":%u,\"gap\":%u,\"retries\":%u,\"busoff_hold\":%lu,\"quiet\":%lu,\"pad\":%u,\"txsettle\":%lu,\"txpoll\":%lu}}}",
                 g_can.isotp_stmin_ms, g_can.inter_request_gap_ms, g_can.isotp_retries,
                 (unsigned long)g_can.busoff_hold_ms, (unsigned long)g_can.quiet_probe_ms, g_can.fc_pad,
                 (unsigned long)g_can.tx_settle_us, (unsigned long)g_can.tx_poll_us);
    } else if (json_str_eq(j, a, "can_txprobe")) {
        /* bench: {"a":"can_txprobe","n":20,"op":1,"d":100,"settle":3000,"reps":1,"rg":40}; needs NORMAL and no subscriptions */
        long n = 20, op = 1, dl = 100, st = 3000, reps = 1, rg = 40, pid = 0x7DF, fill = 0;
        json_get_long(j, json_obj_get(j, d, "i"), &pid); json_get_long(j, json_obj_get(j, d, "fill"), &fill);
        json_get_long(j, json_obj_get(j, d, "n"), &n); json_get_long(j, json_obj_get(j, d, "op"), &op);
        json_get_long(j, json_obj_get(j, d, "d"), &dl); json_get_long(j, json_obj_get(j, d, "settle"), &st);
        json_get_long(j, json_obj_get(j, d, "reps"), &reps); json_get_long(j, json_obj_get(j, d, "rg"), &rg);
        if (n < 1) n = 1; if (n > 200) n = 200; if (dl < 0) dl = 0; if (dl > 20000) dl = 20000;
        if (st < 500) st = 500; if (st > 30000) st = 30000; if (reps < 1) reps = 1; if (reps > 100) reps = 100;
        if (!g_can.ready || !g_can.tx_enabled || mcp_get_mode() != MCP_MODE_NORMAL) { out_sys_err("CAN_NOT_NORMAL"); return; }
        mcp_probe_t r;
        mcp_tx_probe((unsigned)n, (int)op, (uint32_t)dl, (uint32_t)st, (int)reps, (uint32_t)rg, (uint32_t)(pid & 0x7FF), (uint8_t)fill, &r);
        out_json("{\"id\":0,\"d\":{\"can_txprobe\":{\"op\":%ld,\"d\":%ld,\"n\":%u,\"ff\":%u,\"ok\":%u,\"other\":%u,\"hits\":%u,\"tec_up\":%u,\"busy\":%u,\"txerr\":%u,\"mloa\":%u,\"late_ff\":%u,\"skip\":%u,\"last\":\"%02X%02X%02X\",\"tec\":%u}}}",
                 op, dl, r.n, r.ff, r.ok, r.other, r.hits, r.tec_up, r.still_busy, r.txerr, r.mloa, r.late_ff, r.skipped, r.last[0], r.last[1], r.last[2], r.tec_end);
    } else if (json_str_eq(j, a, "can_looptest")) {
        long n = 20; json_get_long(j, json_obj_get(j, d, "n"), &n);
        if (n < 1) n = 1; if (n > 100) n = 100;
        can_sol_action_looptest((unsigned)n);
    } else if (json_str_eq(j, a, "log_rx")) {
        bool on = true;
        json_get_bool(j, json_obj_get(j, d, "on"), &on);
        g_log_rx = on;
        out_json("{\"id\":0,\"d\":{\"msg\":\"CFG_UPDATED\",\"log_rx\":%s}}", on ? "true" : "false");
    } else if (json_str_eq(j, a, "reset")) {
        out_json("{\"id\":0,\"d\":{\"msg\":\"RESET\"}}");
        sleep_ms(20);
        watchdog_reboot(0, 0, 10);
        for (;;) tight_loop_contents();
    } else if (json_str_eq(j, a, "bootsel")) {
        out_json("{\"id\":0,\"d\":{\"msg\":\"BOOTSEL\"}}");
        sleep_ms(50);
        reset_usb_boot(0, 0);
    }
}

/* ------------------------------------------------------------------------ */
/* id 1: CAN                                                                 */
/* ------------------------------------------------------------------------ */

static void handle_can(const json_t *j, int d)
{
    int a = json_obj_get(j, d, "a");
    can_query_t q;

    if (a < 0 || json_str_eq(j, a, "tx")) {
        if (!parse_query(j, d, &q)) return;
        can_frame_t f = { .id = q.req_id, .ext = q.ext, .dlc = q.req_len };
        memset(f.data, 0, 8);
        memcpy(f.data, q.req, q.req_len);
        can_sol_action_tx(&f);
    } else if (json_str_eq(j, a, "req")) {
        if (!parse_query(j, d, &q)) return;
        can_sol_action_req(&q);
    } else if (json_str_eq(j, a, "sub")) {
        long slot = -1, interval = 1000;
        json_get_long(j, json_obj_get(j, d, "slot"), &slot);
        json_get_long(j, json_obj_get(j, d, "int"), &interval);
        if (slot < 0 || slot >= CAN_MAX_SUBS) { out_sys_err("INVALID_SLOT"); return; }
        if (!parse_query(j, d, &q)) return;
        if (interval < 50) interval = 50;
        can_sol_action_sub((int)slot, &q, (uint32_t)interval);
    } else if (json_str_eq(j, a, "unsub")) {
        int s = json_obj_get(j, d, "slot");
        long slot;
        if (json_str_eq(j, s, "all")) can_sol_action_unsub(-1);
        else if (json_get_long(j, s, &slot)) can_sol_action_unsub((int)slot);
        else out_sys_err("SLOT_NOT_FOUND");
    } else if (json_str_eq(j, a, "subs")) {
        can_sol_action_list();
    } else if (json_str_eq(j, a, "sniff")) {
        bool on = true, chg = false;
        json_get_bool(j, json_obj_get(j, d, "on"), &on);
        json_get_bool(j, json_obj_get(j, d, "chg"), &chg);
        uint32_t ids[CAN_SNIFF_MAX_IDS];
        int n = 0;
        int arr = json_obj_get(j, d, "ids");
        int cnt = arr >= 0 ? json_count(j, arr) : 0;
        for (int i = 0; i < cnt && n < CAN_SNIFF_MAX_IDS; i++) {
            uint32_t v;
            if (!json_get_hexint(j, json_array_item(j, arr, i), &v) || v > 0x1FFFFFFF) { out_sys_err("BAD_CAN_ID"); return; }
            ids[n++] = v;
        }
        can_sol_action_sniff(on, chg, ids, n);
    } else if (json_str_eq(j, a, "mode")) {
        int m = json_obj_get(j, d, "m");
        if (json_str_eq(j, m, "normal") || json_str_eq(j, m, "tx")) can_sol_action_mode(true);
        else if (json_str_eq(j, m, "listen")) can_sol_action_mode(false);
        else out_sys_err("INVALID_MODE");
    } else {
        out_sys_err("UNKNOWN_ACTION");
    }
}

/* ------------------------------------------------------------------------ */
/* id 2: AVC-LAN transmit                                                    */
/* ------------------------------------------------------------------------ */

static bool parse_avc_frame(const json_t *j, int d, avc_frame_t *f)
{
    memset(f, 0, sizeof(*f));
    uint32_t m, s, c;
    if (!json_get_hexint(j, json_obj_get(j, d, "m"), &m) || m > 0xFFF ||
        !json_get_hexint(j, json_obj_get(j, d, "s"), &s) || s > 0xFFF ||
        !json_get_int_base(j, json_obj_get(j, d, "c"), 10, &c) || c > 0xF) {
        out_sys_err("BAD_AVC_HEADER");
        return false;
    }
    f->master = (uint16_t)m;
    f->slave = (uint16_t)s;
    f->control = (uint8_t)c;

    int arr = json_obj_get(j, d, "d");
    int n = json_count(j, arr);
    if (arr < 0 || n > AVC_MAX_DATA) { out_sys_err("BAD_AVC_DATA"); return false; }
    for (int i = 0; i < n; i++) {
        uint32_t v;
        if (!json_get_hexint(j, json_array_item(j, arr, i), &v) || v > 255) { out_sys_err("BAD_AVC_DATA"); return false; }
        f->data[i] = (uint8_t)v;
    }
    f->len = (uint8_t)n;

    bool b = (s == 0xFFF);
    json_get_bool(j, json_obj_get(j, d, "b"), &b);
    f->broadcast = b;
    return true;
}

/* {"id":2,"d":{"a":"auto","slot":0,"on":true,"m":"110","s":"FFF","d":["12","01","00"],
 *               "tx":{"m":"178","s":"110","c":15,"d":[...]}}}   set a slot
 * {"id":2,"d":{"a":"auto","slot":0,"on":false}}                 clear a slot
 * {"id":2,"d":{"a":"auto"}}                                     report the table */
static void handle_avc_auto(const json_t *j, int d)
{
    long slot = -1;
    json_get_long(j, json_obj_get(j, d, "slot"), &slot);
    bool on = true;
    json_get_bool(j, json_obj_get(j, d, "on"), &on);

    if (slot < 0) {
        char buf[512]; char *p = buf;
        p += sprintf(p, "{\"id\":2,\"d\":{\"auto\":[");
        for (int i = 0; i < AVC_AUTO_SLOTS; i++) {
            const avc_auto_t *a = avclan_auto_get(i);
            p += sprintf(p, "%s{\"slot\":%d,\"on\":%s,\"hits\":%lu}", i ? "," : "", i,
                         a->on ? "true" : "false", (unsigned long)a->hits);
        }
        p += sprintf(p, "]}}");
        out_line(buf, (size_t)(p - buf));
        return;
    }
    if (slot >= AVC_AUTO_SLOTS) { out_sys_err("BAD_AUTO_SLOT"); return; }
    if (!on) {
        avclan_auto_set((int)slot, NULL);
        out_json("{\"id\":2,\"d\":{\"auto\":%ld,\"on\":false}}", slot);
        return;
    }
    avc_auto_t a;
    memset(&a, 0, sizeof(a));
    a.on = true;
    uint32_t v;
    int t;
    a.master = 0xFFFF; a.slave = 0xFFFF;
    if ((t = json_obj_get(j, d, "m")) >= 0) { if (!json_get_hexint(j, t, &v) || v > 0xFFF) { out_sys_err("BAD_AVC_HEADER"); return; } a.master = (uint16_t)v; }
    if ((t = json_obj_get(j, d, "s")) >= 0) { if (!json_get_hexint(j, t, &v) || v > 0xFFF) { out_sys_err("BAD_AVC_HEADER"); return; } a.slave = (uint16_t)v; }
    int arr = json_obj_get(j, d, "d");
    int n = arr >= 0 ? json_count(j, arr) : 0;
    if (n > AVC_AUTO_PREFIX) { out_sys_err("BAD_AVC_DATA"); return; }
    for (int i = 0; i < n; i++) {
        if (!json_get_hexint(j, json_array_item(j, arr, i), &v) || v > 255) { out_sys_err("BAD_AVC_DATA"); return; }
        a.prefix[i] = (uint8_t)v;
    }
    a.plen = (uint8_t)n;
    int tx = json_obj_get(j, d, "tx");
    if (tx < 0 || !parse_avc_frame(j, tx, &a.reply)) return;
    if (!avclan_auto_set((int)slot, &a)) { out_sys_err("BAD_AVC_DATA"); return; }
    out_json("{\"id\":2,\"d\":{\"auto\":%ld,\"on\":true}}", slot);
}

/* ---- personality (3.3.0) ------------------------------------------------- */

int g_pers_flash = PERS_STORE_BLANK;   /* set at boot by main(), after a save */

static const char *const FLASH_NAMES[] = { "loaded", "blank", "corrupt" };
static const char *const SAVE_NAMES[]  = { "ok", "same", "busy", "verify", "too_big" };

static void hex_out(char *p, const uint8_t *b, size_t n)
{
    static const char H[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) { *p++ = H[b[i] >> 4]; *p++ = H[b[i] & 15]; }
    *p = 0;
}

static void pers_emit_status(void)
{
    uint32_t scrc = 0; uint8_t sn = 0; bool son = false; uint16_t sack = 0;
    char stored[96] = "null";
    if (pers_store_peek(&scrc, &sn, &son, &sack))
        snprintf(stored, sizeof(stored), "{\"crc\":\"%08lX\",\"n\":%u,\"on\":%s,\"ack\":\"%03X\"}",
                 (unsigned long)scrc, sn, son ? "true" : "false", sack);
    const avc_pers_t *p = &g_pers;
    out_json("{\"id\":2,\"d\":{\"pers\":{\"fmt\":%d,\"on\":%s,\"active\":%s,\"n\":%u,\"bytes\":%u,\"crc\":\"%08lX\","
             "\"ack\":\"%03X\",\"state\":\"%02X\",\"clock\":%s,\"flash\":\"%s\",\"stored\":%s,"
             "\"matches\":%lu,\"tx\":%lu,\"retry\":%lu,\"pend_full\":%lu,\"beats\":%lu,\"idle\":%lu,\"early\":%u,"
             "\"cap\":{\"rules\":%d,\"bytes\":%d,\"frames\":%d,\"data\":%d,\"prefix\":%d,\"patch\":%d}}}}",
             PERS_FMT, p->on ? "true" : "false", pers_active(p) ? "true" : "false", p->n, p->used,
             (unsigned long)pers_body_crc(p), g_avc.ack_addr, p->state, p->clock_set ? "true" : "false",
             FLASH_NAMES[g_pers_flash < 3 ? g_pers_flash : 2], stored,
             (unsigned long)p->matches, (unsigned long)p->tx, (unsigned long)p->tx_retry,
             (unsigned long)p->pend_full, (unsigned long)p->beats, (unsigned long)p->idle_resets,
             (unsigned)avclan_early_count(),
             PERS_MAX_RULES, PERS_ARENA, PERS_MAX_FRAMES, PERS_MAX_DATA, PERS_MAX_PREFIX, PERS_MAX_PATCH);
}

/* {"id":2,"d":{"a":"pers"}}                               status
 * {"id":2,"d":{"a":"pers","op":"list"[,"i":k]}}           rules as hex blobs
 * {"id":2,"d":{"a":"pers","op":"set","i":k,"r":"00.."}}   replace rule k (k == n appends)
 * {"id":2,"d":{"a":"pers","op":"clear"}}                  empty the RAM table
 * {"id":2,"d":{"a":"pers","op":"enable","on":true}}       run / stop the personality (RAM)
 * {"id":2,"d":{"a":"pers","op":"save"}}                   write rules + on + current ACK address to flash
 * {"id":2,"d":{"a":"pers","op":"clock","s":45296}}        gateway clock, seconds of the day (RAM) */
static void handle_pers(const json_t *j, int d)
{
    int op = json_obj_get(j, d, "op");
    if (op < 0) { pers_emit_status(); return; }

    if (json_str_eq(j, op, "list")) {
        static char buf[2 * PERS_MAX_BLOB + 64];
        long only = -1;
        json_get_long(j, json_obj_get(j, d, "i"), &only);
        for (int i = 0; i < g_pers.n; i++) {
            if (only >= 0 && i != only) continue;
            size_t len;
            const uint8_t *b = pers_rule(&g_pers, i, &len);
            int k = sprintf(buf, "{\"id\":2,\"d\":{\"pr\":%d,\"hits\":%lu,\"r\":\"", i, (unsigned long)g_pers.hits[i]);
            hex_out(buf + k, b, len);
            k += (int)(2 * len);
            k += sprintf(buf + k, "\"}}");
            out_line(buf, (size_t)k);
        }
        out_json("{\"id\":2,\"d\":{\"pers_end\":%u,\"crc\":\"%08lX\"}}", g_pers.n, (unsigned long)pers_body_crc(&g_pers));
    } else if (json_str_eq(j, op, "set")) {
        static uint8_t blob[PERS_MAX_BLOB];
        long i = -1;
        json_get_long(j, json_obj_get(j, d, "i"), &i);
        int t = json_obj_get(j, d, "r");
        int n = PERS_E_HEX;
        if (t >= 0 && json_is_string(j, t))
            n = pers_hex_decode(j->js + j->tok[t].start, (size_t)(j->tok[t].end - j->tok[t].start), blob, sizeof(blob));
        int e = n < 0 ? n : pers_set_rule(&g_pers, (int)i, blob, (size_t)n);
        if (e == PERS_OK) out_json("{\"id\":2,\"d\":{\"pers_set\":%ld,\"ok\":true,\"n\":%u}}", i, g_pers.n);
        else              out_json("{\"id\":2,\"d\":{\"pers_set\":%ld,\"ok\":false,\"err\":%d}}", i, e);
    } else if (json_str_eq(j, op, "clear")) {
        pers_clear(&g_pers);
        pers_emit_status();
    } else if (json_str_eq(j, op, "enable")) {
        bool on = true;
        json_get_bool(j, json_obj_get(j, d, "on"), &on);
        avclan_pers_enable(on);
        pers_emit_status();
    } else if (json_str_eq(j, op, "save")) {
        g_pers.ack = g_avc.ack_addr;
        uint32_t t0 = now_ms();
        pers_save_result_t r = pers_store_save(&g_pers);
        if (r == PERS_SAVE_OK || r == PERS_SAVE_SAME) g_pers_flash = PERS_STORE_LOADED;
        out_json("{\"id\":2,\"d\":{\"pers_save\":\"%s\",\"crc\":\"%08lX\",\"n\":%u,\"on\":%s,\"ack\":\"%03X\",\"ms\":%lu}}",
                 SAVE_NAMES[r], (unsigned long)pers_body_crc(&g_pers), g_pers.n, g_pers.on ? "true" : "false",
                 g_pers.ack, (unsigned long)(now_ms() - t0));
    } else if (json_str_eq(j, op, "clock")) {
        long sec = -1;
        if (!json_get_long(j, json_obj_get(j, d, "s"), &sec) || sec < 0 || sec >= 86400) { out_sys_err("BAD_PERS_CLOCK"); return; }
        pers_set_clock(&g_pers, (uint32_t)sec, now_ms());
        out_json("{\"id\":2,\"d\":{\"pers_clock\":%ld}}", sec);
    } else {
        out_sys_err("UNKNOWN_ACTION");
    }
}

static void handle_avc(const json_t *j, int d)
{
    int a = json_obj_get(j, d, "a");
    if (a >= 0 && json_str_eq(j, a, "auto")) { handle_avc_auto(j, d); return; }
    if (a >= 0 && json_str_eq(j, a, "pers")) { handle_pers(j, d); return; }
    if (a >= 0 && json_str_eq(j, a, "early")) { avclan_early_request(); return; }
    avc_frame_t f;
    if (!parse_avc_frame(j, d, &f)) return;
    if (!avclan_send(&f)) out_sys_err("AVC_TX_QUEUE_FULL");
}

/* ------------------------------------------------------------------------ */

void commands_handle_line(char *line, size_t len)
{
    long id;
    if (!json_scan_id(line, len, &id)) { out_json("{\"id\":0,\"d\":{\"err\":\"CMD_ERR\",\"msg\":\"no id\"}}"); return; }

    if (id >= DEV_SAT_MIN) {
        /* Transparent tunnel to the satellites. */
        if (!g_rs485.ready) { out_sys_err("RS485_OFFLINE"); return; }
        if (!rs485_send(line, len)) { out_sys_err("RS485_TX_FULL"); return; }
        if (g_log_rx) out_json("{\"id\":0,\"d\":{\"log\":\"RS485_TX\",\"len\":%u,\"to\":%ld}}", (unsigned)len, id);
        return;
    }

    static jsmntok_t toks[MAX_TOKENS];
    json_t j;
    int n = json_parse(&j, line, len, toks, MAX_TOKENS);
    if (n < 0) { out_json("{\"id\":0,\"d\":{\"err\":\"JSON_PARSE\",\"code\":%d}}", n); return; }
    int d = json_obj_get(&j, 0, "d");
    if (d < 0) return;

    if (g_log_rx) {
        char a[24] = "";
        json_str_copy(&j, json_obj_get(&j, d, "a"), a, sizeof(a));
        out_json("{\"id\":0,\"d\":{\"log\":\"USB_RX\",\"dev\":%ld,\"a\":\"%s\"}}", id, a);
    }

    switch (id) {
    case DEV_SYS: handle_sys(&j, d); break;
    case DEV_CAN: handle_can(&j, d); break;
    case DEV_AVC: handle_avc(&j, d); break;
    default:      out_sys_err("UNKNOWN_DEVICE"); break;
    }
}

/* ------------------------------------------------------------------------ */
/* system messages                                                           */
/* ------------------------------------------------------------------------ */

void sys_emit_ready(void)
{
    s_boot_ms = now_ms();
    out_json("{\"id\":0,\"d\":{\"msg\":\"GATEWAY_READY\",\"ver\":\"" FW_VERSION "\",\"role\":\"" FW_ROLE "\","
             "\"can\":\"%s\",\"rs485\":\"%s\",\"cores\":1,\"fw\":\"c-sdk\",\"board\":\"" PICO_BOARD "\",\"avc_pol\":\"%s\","
             "\"pers\":%u,\"pers_on\":%s,\"pers_flash\":\"%s\",\"early\":%u}}",
             g_can.ready ? "CAN_READY" : "CAN_INIT_FAIL", g_rs485.ready ? "READY" : "FAIL",
             g_avc.dominant_low ? "lo" : "hi", g_pers.n, pers_active(&g_pers) ? "true" : "false",
             FLASH_NAMES[g_pers_flash < 3 ? g_pers_flash : 2], (unsigned)avclan_early_count());
}

void sys_emit_ident(void)
{
    out_json("{\"id\":0,\"d\":{\"msg\":\"IDENT\",\"role\":\"" FW_ROLE "\",\"ver\":\"" FW_VERSION "\","
             "\"board\":\"" PICO_BOARD "\",\"wdt\":%d}}", watchdog_enable_caused_reboot() ? 1 : 0);
}

void sys_emit_heartbeat(void)
{
    s_hb_counter++;
    uint32_t up = (now_ms() - s_boot_ms) / 1000;
    out_json("{\"id\":0,\"d\":{\"msg\":\"GW_HB\",\"role\":\"" FW_ROLE "\",\"ver\":\"" FW_VERSION "\",\"n\":%u,\"up\":%lu,"
             "\"can\":%d,\"rs485\":%d,\"avc\":%lu,\"avc_err\":%lu,\"avc_lvl\":%d,\"drop\":%lu}}",
             s_hb_counter, (unsigned long)up, g_can.ready ? 1 : 0, g_rs485.ready ? 1 : 0,
             (unsigned long)g_avc.frames_out,
             (unsigned long)(g_avc_rx.parity_errors + g_avc_rx.length_errors + g_avc.timeouts),
             avclan_rx_level() ? 1 : 0, (unsigned long)g_out.dropped);
}

void sys_emit_stats(void)
{
    out_json("{\"id\":0,\"d\":{\"stats\":{"
             "\"avc\":{\"frames\":%lu,\"echo\":%lu,\"parity\":%lu,\"length\":%lu,\"aborted\":%lu,\"timeouts\":%lu,"
             "\"stray\":%lu,\"glitch\":%lu,\"ring_ovf\":%lu,\"words\":%lu,\"tx\":%lu,\"tx_deferred\":%lu,\"tx_qfull\":%lu,\"tx_auto\":%lu,\"tx_pers\":%lu,\"early\":%lu,\"acks\":%lu,\"ack\":\"%03X\",\"pol\":\"%s\"},"
             "\"can\":{\"ready\":%d,\"tx_en\":%d,\"req\":%lu,\"resp\":%lu,\"to\":%lu,\"txerr\":%lu,\"isotp_err\":%lu,\"other\":%lu,\"raw_tx\":%lu},"
             "\"rs485\":{\"tx_lines\":%lu,\"tx_bytes\":%lu,\"tx_full\":%lu,\"rx_lines\":%lu,\"rx_bad\":%lu,\"rx_ovr\":%lu,\"rx_bytes\":%lu,\"rx_fe\":%lu,\"rx_brk\":%lu,\"rx_fifo_ovr\":%lu},"
             "\"usb\":{\"lines\":%lu,\"dropped\":%lu,\"rx_lines\":%lu,\"rx_overlong\":%lu,\"connected\":%d}}}}",
             (unsigned long)g_avc.frames_out, (unsigned long)g_avc.frames_echo,
             (unsigned long)g_avc_rx.parity_errors, (unsigned long)g_avc_rx.length_errors,
             (unsigned long)g_avc_rx.aborted, (unsigned long)g_avc.timeouts,
             (unsigned long)g_avc_rx.stray_bits, (unsigned long)g_avc_rx.glitches,
             (unsigned long)g_avc.ring_overflow, (unsigned long)g_avc.fifo_words,
             (unsigned long)g_avc.tx_frames, (unsigned long)g_avc.tx_deferred, (unsigned long)g_avc.tx_queue_full, (unsigned long)g_avc.tx_auto, (unsigned long)g_avc.tx_pers, (unsigned long)g_avc.frames_early, (unsigned long)g_avc.acks, g_avc.ack_addr,
             g_avc.dominant_low ? "lo" : "hi",
             g_can.ready, g_can.tx_enabled, (unsigned long)g_can.requests, (unsigned long)g_can.responses,
             (unsigned long)g_can.timeouts, (unsigned long)g_can.tx_errors, (unsigned long)g_can.isotp_errors,
             (unsigned long)g_can.rx_other, (unsigned long)g_can.raw_tx,
             (unsigned long)g_rs485.tx_lines, (unsigned long)g_rs485.tx_bytes, (unsigned long)g_rs485.tx_ring_full,
             (unsigned long)g_rs485.rx_lines, (unsigned long)g_rs485.rx_bad, (unsigned long)g_rs485.rx_overrun,
             (unsigned long)g_rs485.rx_bytes, (unsigned long)g_rs485.rx_framing, (unsigned long)g_rs485.rx_break, (unsigned long)g_rs485.rx_fifo_ovr,
             (unsigned long)g_out.lines, (unsigned long)g_out.dropped, (unsigned long)g_usb.rx_lines,
             (unsigned long)g_usb.rx_overlong, usb_cdc_host_connected() ? 1 : 0);
}
