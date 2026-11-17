/*
 * Host simulation of the solicited CAN path: can_sol.c + mcp2515.c run
 * unmodified against a model of the MCP2515 (SPI instruction level), of the
 * ECUs' ISO-TP side and of what the car-side module does while its own frame
 * is on the wire.
 *
 * Model of the module as measured on the car 2026-11-17 (`can_txprobe`, panda
 * acknowledging, ignition off): from SAG_FROM_US (50) into a frame of our own
 * until BLACKOUT_TAIL_US (350) after its end the controller answers 0xFF on
 * SO and ignores the instruction (SIM_EXEC=0; RESET was ignored too), and an
 * SPI transaction between SAG_FROM_US and the end of the frame destroys the
 * frame: error frame, TEC +8. Without SPI traffic in that window the frame
 * goes out clean (2000 of 2000). A share of the attempts loses arbitration
 * (SIM_ARB_PCT), and SIM_ERR_PCT can add errors that are not ours.
 * One-shot mode (CANCTRL.OSM) is modelled: a lost or destroyed attempt clears
 * TXREQ and sets MLOA / TXERR instead of being repeated.
 *
 * The same harness is compiled against the previous firmware sources
 * (test/run_can_sim.sh extracts them from git) to show what changed.
 */
#include "config.h"
#include "can_sol.h"
#include "mcp2515.h"
#include "out.h"
#include "led.h"
#include "hardware/spi.h"
#include "hardware/watchdog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ---- parameters (env) ---------------------------------------------------- */
static int      P_EXEC = 0;            /* blackout: instruction executed (1) or ignored (0, as measured) */
static uint32_t P_TAIL_US = 350;       /* blackout after the end of our frame */
static uint32_t P_SAG_FROM_US = 50;    /* blackout / vulnerable from this far into our frame */
static int      P_KILL = 1;            /* an SPI transaction during our frame destroys it */
static int      P_ARB_PCT = 10;        /* attempts that lose arbitration */
static uint32_t P_CF_GAP_US = 0;       /* ECU consecutive-frame spacing; 0 = honour our STmin */
static int      P_ERR_PCT = 0;         /* transmit attempts hit by an error frame that is not our doing */
static uint32_t P_STALL_PCT = 3;       /* main-loop passes that take 3 ms (USB, AVC-LAN work) */
static int      P_BLACKOUT = 1;
static int      P_BUS_DEAD = 0;        /* nothing acknowledges (ignition off) */

/* ---- time ---------------------------------------------------------------- */
static uint64_t sim_us;
static void sim_run_events(void);
static void adv(uint32_t us) { sim_us += us; sim_run_events(); }
uint32_t time_us_32(void) { adv(1); return (uint32_t)sim_us; }
void busy_wait_us_32(uint32_t us) { adv(us); }
void sleep_us(uint64_t us) { adv((uint32_t)us); }
void sleep_ms(uint32_t ms) { adv(ms * 1000u); }
uint32_t now_ms(void) { return (uint32_t)(sim_us / 1000u); }
void watchdog_update(void) {}

static uint32_t rng_s = 12345;
static uint32_t rnd(void) { rng_s = rng_s * 1664525u + 1013904223u; return rng_s >> 8; }

/* ---- out / led stubs ------------------------------------------------------ */
out_stats_t g_out;
static unsigned n_busoff_msg, n_quiet_msg;
static char last_resp[2048], last_resp_any[1024];
static unsigned n_resp_lines;
bool out_line(const char *s, size_t n)
{
    if (strstr(s, "\"a\":\"sub\"") || strstr(s, "\"a\":\"resp\"")) {
        if (n >= sizeof(last_resp)) n = sizeof(last_resp) - 1;
        memcpy(last_resp, s, n); last_resp[n] = 0; n_resp_lines++;
    }
    if (strstr(s, "can_looptest")) { size_t m = n < sizeof(last_resp_any) - 1 ? n : sizeof(last_resp_any) - 1; memcpy(last_resp_any, s, m); last_resp_any[m] = 0; }
    if (strstr(s, "CAN_BUSOFF")) n_busoff_msg++;
    if (strstr(s, "CAN_BUS_QUIET")) n_quiet_msg++;
    if (getenv("SIM_VERBOSE")) printf("%8.3f %.*s\n", sim_us / 1e6, (int)n, s);
    return true;
}
bool out_json(const char *fmt, ...)
{
    char b[1024]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    return out_line(b, (size_t)n);
}
int out_seq_field(char *dst, size_t cap) { (void)dst; (void)cap; return 0; }
uint32_t out_next_seq(void) { return 0; }
void out_sys_err(const char *code) { out_json("{\"id\":0,\"d\":{\"err\":\"%s\"}}", code); }
void out_sys_log(const char *msg) { (void)msg; }
void led_init(void) {}
void led_event(led_event_t ev) { (void)ev; }
void led_set_can_ok(bool ok) { (void)ok; }
void led_set_host(bool c) { (void)c; }
void led_task(void) {}

/* ---- MCP2515 model -------------------------------------------------------- */
static uint8_t reg[0x80];
#define CANSTAT 0x0E
#define CANCTRL 0x0F
#define TEC 0x1C
#define REC 0x1D
#define CANINTE 0x2B
#define CANINTF 0x2C
#define EFLG 0x2D
static bool cs_is_low;
static uint64_t tx_start_us, tx_end_us;      /* our frame on the wire (0 = none) */
static int tx_buf = -1;
static unsigned tx_attempts;
static uint64_t black_from, black_to;
static unsigned stat_tx_frames, stat_tx_errors, stat_busoff, stat_rxovr, stat_ff_answers;
static unsigned stat_wrong_timing_normal, stat_killed, stat_arb_lost;
static bool att_lost, att_killed;

static void chip_reset(void)
{
    memset(reg, 0, sizeof(reg));
    reg[CANCTRL] = 0x87; reg[CANSTAT] = 0x80;
    tx_buf = -1; tx_start_us = tx_end_us = 0;
}
static uint8_t mode(void) { return reg[CANSTAT] & 0xE0; }
static void set_mode_req(void)
{
    uint8_t m = reg[CANCTRL] & 0xE0;
    if (m == 0x80 && mode() != 0x80) { reg[TEC] = reg[REC] = 0; reg[EFLG] = 0; }
    if (m == 0x00 && mode() != 0x00) {
        if (reg[0x2A] != 0xC0 || reg[0x29] != 0xD8 || (reg[0x28] & 7) != 1) stat_wrong_timing_normal++;
    }
    reg[CANSTAT] = (uint8_t)((reg[CANSTAT] & 0x1F) | m);
}
static uint32_t std_id(const uint8_t *r) { return ((uint32_t)r[0] << 3) | (r[1] >> 5); }
static bool match(uint32_t id, int maskreg, int f)
{
    static const int freg[6] = { 0x00, 0x04, 0x08, 0x10, 0x14, 0x18 };
    uint32_t m = std_id(&reg[maskreg]), v = std_id(&reg[freg[f]]);
    return (id & m) == (v & m);
}
static void store(int buf, uint32_t id, const uint8_t *d)
{
    uint8_t *r = &reg[buf == 0 ? 0x61 : 0x71];
    r[0] = (uint8_t)(id >> 3); r[1] = (uint8_t)((id & 7) << 5); r[2] = r[3] = 0; r[4] = 8;
    memcpy(r + 5, d, 8);
    reg[CANINTF] |= (uint8_t)(buf == 0 ? 0x01 : 0x02);
}
/* a frame from the bus reaches the controller */
static void bus_rx(uint32_t id, const uint8_t *d)
{
    if (mode() != 0x00 && mode() != 0x60 && mode() != 0x40) return;
    bool all0 = (reg[0x60] & 0x60) == 0x60, all1 = (reg[0x70] & 0x60) == 0x60;
    bool m0 = all0 || match(id, 0x20, 0) || match(id, 0x20, 1);
    bool m1 = all1 || match(id, 0x24, 2) || match(id, 0x24, 3) || match(id, 0x24, 4) || match(id, 0x24, 5);
    if (m0) {
        if (!(reg[CANINTF] & 0x01)) { store(0, id, d); return; }
        if ((reg[0x60] & 0x04) && !(reg[CANINTF] & 0x02)) { store(1, id, d); return; }
        if (!(reg[0x60] & 0x04) || !m1) { reg[EFLG] |= 0x40; stat_rxovr++; return; }
        reg[EFLG] |= 0x80; stat_rxovr++; return;
    }
    if (m1) {
        if (!(reg[CANINTF] & 0x02)) { store(1, id, d); return; }
        reg[EFLG] |= 0x80; stat_rxovr++;
    }
}
bool gpio_get(unsigned pin) { adv(1); return pin == PIN_CAN_INT ? !(reg[CANINTF] & reg[CANINTE]) : false; }
void gpio_put(unsigned pin, bool v) { if (pin == PIN_CAN_CS) cs_is_low = !v; }
void gpio_init(unsigned pin) { (void)pin; }
void gpio_set_dir(unsigned pin, bool out) { (void)pin; (void)out; }
void gpio_pull_up(unsigned pin) { (void)pin; }
void gpio_set_function(unsigned pin, int fn) { (void)pin; (void)fn; }
struct spi_inst { int x; };
static struct spi_inst spi1_obj;
spi_inst_t *const spi1 = &spi1_obj;
unsigned spi_init(spi_inst_t *s, unsigned hz) { (void)s; return hz; }
unsigned spi_set_baudrate(spi_inst_t *s, unsigned hz) { (void)s; return hz; }
void spi_set_format(spi_inst_t *s, unsigned b, int c, int p, int o) { (void)s; (void)b; (void)c; (void)p; (void)o; }

static void start_attempt(uint64_t at)
{
    /* bus wait: the frame starts 0..800 us after the request (bus traffic) */
    tx_start_us = at + 60 + rnd() % 800;
    att_killed = false;
    att_lost = !P_BUS_DEAD && (int)(rnd() % 100) < P_ARB_PCT;
    if (att_lost) { tx_end_us = tx_start_us + 30; }             /* gives way inside the identifier: no dominant load */
    else {
        tx_end_us = tx_start_us + 250;
        if (P_BLACKOUT) { black_from = tx_start_us + P_SAG_FROM_US; black_to = tx_end_us + P_TAIL_US; }
    }
    tx_attempts++;
}
static void rts(int b)
{
    if (mode() != 0x00 && mode() != 0x40) return;
    reg[0x30 + 0x10 * b] |= 0x08;
    reg[0x30 + 0x10 * b] &= (uint8_t)~0x70;
    if (tx_buf < 0) { tx_buf = b; tx_attempts = 0; start_attempt(sim_us); }
}

static void ecu_on_frame(uint32_t id, const uint8_t *d);

static void chip_events(void)
{
    while (tx_buf >= 0 && tx_end_us && sim_us >= tx_end_us) {
        uint8_t *c = &reg[0x30 + 0x10 * tx_buf];
        if (!(*c & 0x08)) { tx_buf = -1; tx_end_us = 0; break; }     /* aborted before it started */
        bool osm = (reg[CANCTRL] & 0x08) != 0;
        if (mode() == 0x40) {                                         /* loopback: no bus, no errors */
            *c &= (uint8_t)~0x08; reg[CANINTF] |= (uint8_t)(0x04 << tx_buf);
            uint8_t *t = c + 1; bus_rx(std_id(t), t + 5);
            tx_buf = -1; tx_end_us = 0; break;
        }
        if (att_lost) {                                               /* arbitration lost: no error count */
            stat_arb_lost++;
            if (osm) { *c = (uint8_t)((*c & ~0x08) | 0x20); tx_buf = -1; tx_end_us = 0; break; }
            start_attempt(tx_end_us + 250);                           /* after the winner's frame */
            continue;
        }
        bool err = P_BUS_DEAD || att_killed || (int)(rnd() % 100) < P_ERR_PCT;
        if (err) {
            stat_tx_errors++;
            if (att_killed) stat_killed++;
            if (!(P_BUS_DEAD && reg[TEC] >= 128)) {                   /* ACK errors stop at error passive */
                unsigned t = reg[TEC] + 8u;
                if (t > 255) { stat_busoff++; reg[TEC] = 0; reg[EFLG] &= (uint8_t)~0x20; }
                else reg[TEC] = (uint8_t)t;
            }
            if (osm) { *c = (uint8_t)((*c & ~0x08) | 0x10); tx_buf = -1; tx_end_us = 0; break; }
            start_attempt(tx_end_us + 30);                            /* error frame, then retransmission */
            continue;
        }
        if (reg[TEC]) reg[TEC]--;
        stat_tx_frames++;
        *c &= (uint8_t)~0x08; reg[CANINTF] |= (uint8_t)(0x04 << tx_buf);
        uint8_t *t = c + 1;
        uint32_t id = std_id(t); uint8_t d[8]; memcpy(d, t + 5, 8);
        tx_buf = -1; tx_end_us = 0;
        ecu_on_frame(id, d);
    }
    reg[EFLG] = (uint8_t)((reg[EFLG] & 0xC0) | (reg[TEC] >= 128 ? 0x15 : reg[TEC] >= 96 ? 0x05 : 0));
}

static int spi_xfer(const uint8_t *tx, uint8_t *rx, size_t n)
{
    uint8_t dummy[64];
    if (!rx) rx = dummy;
    adv(4);
    bool dark = P_BLACKOUT && sim_us >= black_from && sim_us < black_to;
    if (P_KILL && tx_buf >= 0 && tx_end_us && !att_lost && sim_us >= tx_start_us + P_SAG_FROM_US && sim_us < tx_end_us)
        att_killed = true;                                            /* SPI traffic while our frame is on the wire */
    adv((uint32_t)n * 8);
    memset(rx, 0, n);
    if (dark && !P_EXEC) { memset(rx, 0xFF, n); stat_ff_answers++; return (int)n; }
    uint8_t ins = tx[0];
    if (ins == 0xC0) chip_reset();
    else if (ins == 0x03) { for (size_t i = 2; i < n; i++) rx[i] = reg[(tx[1] + i - 2) & 0x7F]; }
    else if (ins == 0x02) {
        for (size_t i = 2; i < n; i++) {
            uint8_t a = (uint8_t)((tx[1] + i - 2) & 0x7F);
            bool cfg_only = (a >= 0x28 && a <= 0x2A) || a < 0x28;       /* CNF, filters, masks */
            if (cfg_only && mode() != 0x80 && !(a >= 0x0C && a <= 0x0F)) continue;
            if (a == CANSTAT) continue;
            reg[a] = tx[i];
            if (a == CANCTRL) set_mode_req();
        }
    }
    else if (ins == 0x05 && n >= 4) {
        uint8_t a = tx[1] & 0x7F;
        reg[a] = (uint8_t)((reg[a] & ~tx[2]) | (tx[3] & tx[2]));
        if (a == CANCTRL) set_mode_req();
        if ((a & 0x0F) == 0 && a >= 0x30 && a <= 0x50 && !(reg[a] & 0x08) && tx_buf == (a - 0x30) / 0x10
            && sim_us < tx_start_us) { tx_buf = -1; tx_end_us = 0; reg[a] |= 0x40; }   /* abort before SOF */
    }
    else if (ins == 0xA0) {
        uint8_t s = (uint8_t)((reg[CANINTF] & 0x03) | ((reg[0x30] & 0x08) ? 0x04 : 0) | ((reg[CANINTF] & 0x04) ? 0x08 : 0)
                    | ((reg[0x40] & 0x08) ? 0x10 : 0) | ((reg[CANINTF] & 0x08) ? 0x20 : 0));
        for (size_t i = 1; i < n; i++) rx[i] = s;
    }
    else if (ins == 0xB0) { for (size_t i = 1; i < n; i++) rx[i] = (uint8_t)((reg[CANINTF] & 0x03) << 6); }
    else if (ins == 0x90 || ins == 0x94) {
        int b = ins == 0x90 ? 0 : 1;
        for (size_t i = 1; i < n && i < 14; i++) rx[i] = reg[(b ? 0x71 : 0x61) + i - 1];
        reg[CANINTF] &= (uint8_t)~(b ? 0x02 : 0x01);                    /* released when CS rises */
    }
    else if ((ins & 0xF8) == 0x40) { int b = (ins >> 1) & 3; for (size_t i = 1; i < n && i < 14; i++) reg[0x31 + 0x10 * b + i - 1] = tx[i]; }
    else if ((ins & 0xF8) == 0x80) { for (int b = 0; b < 3; b++) if (ins & (1 << b)) rts(b); }
    if (dark) { memset(rx, 0xFF, n); stat_ff_answers++; }
    return (int)n;
}
int spi_write_read_blocking(spi_inst_t *s, const uint8_t *tx, uint8_t *rx, size_t n) { (void)s; return spi_xfer(tx, rx, n); }
int spi_write_blocking(spi_inst_t *s, const uint8_t *tx, size_t n) { (void)s; return spi_xfer(tx, NULL, n); }

/* ---- ECUs ------------------------------------------------------------------ */
typedef struct { uint32_t req, resp; uint8_t pid_mode, pid; int len; } ecu_pid_t;
static const ecu_pid_t pids[] = {
    { 0x7E0, 0x7E8, 0x01, 0x0C, 4 }, { 0x7E0, 0x7E8, 0x01, 0x04, 3 }, { 0x7E0, 0x7E8, 0x01, 0x10, 4 },
    { 0x7E0, 0x7E8, 0x01, 0x24, 6 }, { 0x7E0, 0x7E8, 0x01, 0x42, 4 },
    { 0x7E2, 0x7EA, 0x21, 0xC3, 39 }, { 0x7E2, 0x7EA, 0x21, 0xD3, 7 }, { 0x7E2, 0x7EA, 0x21, 0xC4, 30 },
    { 0x7E3, 0x7EB, 0x21, 0xCE, 33 }, { 0x7E3, 0x7EB, 0x21, 0xCF, 18 }, { 0x7E3, 0x7EB, 0x21, 0xD0, 31 },
};
static struct { bool active; uint32_t resp; uint8_t msg[64]; int len, sent, seq; uint64_t next_us; bool wait_fc; uint32_t gap_us; } xfer[3];
static struct { uint64_t at; uint32_t id; uint8_t d[8]; bool used; } pend[8];
static unsigned ecu_serial;

static void bus_later(uint64_t at, uint32_t id, const uint8_t *d)
{
    for (int i = 0; i < 8; i++) if (!pend[i].used) { pend[i].used = true; pend[i].at = at; pend[i].id = id; memcpy(pend[i].d, d, 8); return; }
}
static void ecu_on_frame(uint32_t id, const uint8_t *d)
{
    int e = id == 0x7E0 ? 0 : id == 0x7E2 ? 1 : id == 0x7E3 ? 2 : -1;
    if (e < 0) return;
    if ((d[0] & 0xF0) == 0x30) {                           /* flow control */
        if (xfer[e].active && xfer[e].wait_fc) {
            xfer[e].wait_fc = false;
            xfer[e].gap_us = P_CF_GAP_US ? P_CF_GAP_US : (uint32_t)d[2] * 1000u;
            xfer[e].next_us = sim_us + 400;
        }
        return;
    }
    for (unsigned i = 0; i < sizeof(pids) / sizeof(pids[0]); i++) {
        const ecu_pid_t *p = &pids[i];
        if (p->req != id || d[1] != p->pid_mode || d[2] != p->pid) continue;
        xfer[e].active = false;                            /* a new request aborts a running transfer */
        uint8_t m[64]; m[0] = (uint8_t)(p->pid_mode + 0x40); m[1] = p->pid;
        ecu_serial++;
        for (int k = 2; k < p->len; k++) m[k] = (uint8_t)(ecu_serial * 7 + k * 13 + p->pid);
        uint8_t f[8] = { 0 };
        if (p->len <= 7) { f[0] = (uint8_t)p->len; memcpy(f + 1, m, (size_t)p->len); bus_later(sim_us + 900, p->resp, f); }
        else {
            f[0] = 0x10; f[1] = (uint8_t)p->len; memcpy(f + 2, m, 6); bus_later(sim_us + 900, p->resp, f);
            xfer[e].active = true; xfer[e].wait_fc = true; xfer[e].resp = p->resp; memcpy(xfer[e].msg, m, 64);
            xfer[e].len = p->len; xfer[e].sent = 6; xfer[e].seq = 1;
        }
        return;
    }
}
static bool in_events;
static void sim_run_events(void)
{
    if (in_events) return;
    in_events = true;
    chip_events();
    for (int i = 0; i < 8; i++) if (pend[i].used && sim_us >= pend[i].at) { pend[i].used = false; bus_rx(pend[i].id, pend[i].d); }
    for (int e = 0; e < 3; e++) {
        if (!xfer[e].active || xfer[e].wait_fc || sim_us < xfer[e].next_us) continue;
        uint8_t f[8] = { 0 };
        f[0] = (uint8_t)(0x20 | (xfer[e].seq & 0x0F));
        int n = xfer[e].len - xfer[e].sent; if (n > 7) n = 7;
        memcpy(f + 1, xfer[e].msg + xfer[e].sent, (size_t)n);
        xfer[e].sent += n; xfer[e].seq++;
        xfer[e].next_us = sim_us + (xfer[e].gap_us ? xfer[e].gap_us : 300);
        if (xfer[e].sent >= xfer[e].len) xfer[e].active = false;
        bus_rx(xfer[e].resp, f);
    }
    in_events = false;
}

/* ---- scenario --------------------------------------------------------------- */
static void sub(int slot, uint32_t req, uint32_t resp, uint8_t m, uint8_t pid, uint32_t interval, bool isotp)
{
    can_query_t q = { .req_id = req, .req_len = 8, .req = { 2, m, pid }, .nresp = 1, .resp = { resp },
                      .timeout_ms = isotp ? 500 : 200, .isotp = isotp };
    can_sol_action_sub(slot, &q, interval);
}
/* is the last emitted reply byte-identical to what the ECU model sent? */
static unsigned n_corrupt;
static void check_reply(void)
{
    static unsigned seen;
    if (n_resp_lines == seen) return;
    seen = n_resp_lines;
    const char *p = strstr(last_resp, "\"d\":["); if (!p) return;
    p = strstr(p + 1, "\"d\":["); if (!p) return;
    p += 5;
    uint8_t b[300] = { 0 }; int n = 0;
    while (*p && *p != ']' && n < 300) { b[n++] = (uint8_t)strtoul(p, (char **)&p, 10); if (*p == ',') p++; }
    int off = b[0] < 0x40 ? 1 : 0;                     /* raw single frame carries its PCI byte */
    int len = off ? b[0] : n;
    if (off && (b[0] & 0xF0)) { n_corrupt++; return; } /* a first/consecutive frame handed out as a reply */
    for (int k = 2; k < len; k++) {
        /* bytes follow m[k] = serial*7 + k*13 + pid for ONE serial: recover it from k=2, check the rest */
        uint8_t ser7 = (uint8_t)(b[off + 2] - 2 * 13 - b[off + 1]);
        if ((uint8_t)(ser7 + k * 13 + b[off + 1]) != b[off + k]) { n_corrupt++; return; }
    }
}

int main(void)
{
    const char *v;
    if ((v = getenv("SIM_EXEC"))) P_EXEC = atoi(v);
    if ((v = getenv("SIM_TAIL_US"))) P_TAIL_US = (uint32_t)atoi(v);
    if ((v = getenv("SIM_CF_GAP_US"))) P_CF_GAP_US = (uint32_t)atoi(v);
    if ((v = getenv("SIM_ERR_PCT"))) P_ERR_PCT = atoi(v);
    if ((v = getenv("SIM_STALL_PCT"))) P_STALL_PCT = (uint32_t)atoi(v);
    if ((v = getenv("SIM_BLACKOUT"))) P_BLACKOUT = atoi(v);
    if ((v = getenv("SIM_BUS_DEAD"))) P_BUS_DEAD = atoi(v);
    if ((v = getenv("SIM_KILL"))) P_KILL = atoi(v);
    if ((v = getenv("SIM_ARB_PCT"))) P_ARB_PCT = atoi(v);
    if ((v = getenv("SIM_SAG_FROM_US"))) P_SAG_FROM_US = (uint32_t)atoi(v);
    uint32_t secs = (v = getenv("SIM_SECONDS")) ? (uint32_t)atoi(v) : 300;

    chip_reset();
    can_sol_init();
    if (!g_can.ready) { printf("init failed\n"); return 2; }
#ifdef SIM_HAVE_LOOPTEST
    if (getenv("SIM_LOOPTEST")) {
        /* nothing may reach the bus, and the controller must end in LISTEN
         * with the acceptance filters back */
        can_sol_action_looptest(20);
        uint8_t st7e8[8] = { 4, 0x41, 0x0C, 1, 2 }, st123[8] = { 1 };
        bus_rx(0x123, st123); bus_rx(0x7E8, st7e8);
        printf("LOOPTEST %s\n", strstr(last_resp_any, "can_looptest") ? last_resp_any : "none");
        printf("RESULT frames=%u attempts=%u mode=%02X intf=%02X badnormal=%u\n", stat_tx_frames,
               stat_tx_frames + stat_tx_errors, mode(), reg[CANINTF] & 3, stat_wrong_timing_normal);
        return 0;
    }
#endif
    can_sol_action_mode(true);
    /* the 2026-11-17 backend poll table (broadcast-covered slots suspended) */
    sub(1, 0x7E0, 0x7E8, 0x01, 0x04, 5000, false);
    sub(2, 0x7E2, 0x7EA, 0x21, 0xC3, 2000, true);
    sub(6, 0x7E2, 0x7EA, 0x21, 0xD3, 1000, false);
    sub(3, 0x7E3, 0x7EB, 0x21, 0xCE, 2000, true);
    sub(4, 0x7E3, 0x7EB, 0x21, 0xCF, 10000, true);
    sub(5, 0x7E3, 0x7EB, 0x21, 0xD0, 30000, true);
    sub(8, 0x7E2, 0x7EA, 0x21, 0xC4, 5000, true);
    sub(10, 0x7E0, 0x7E8, 0x01, 0x10, 5000, false);
    sub(11, 0x7E0, 0x7E8, 0x01, 0x24, 5000, false);
    sub(7, 0x7E0, 0x7E8, 0x01, 0x42, 30000, false);

    uint64_t end = (uint64_t)secs * 1000000u;
    while (sim_us < end) {
        can_sol_task();
        check_reply();
        adv(rnd() % 100 < P_STALL_PCT ? 3000 : 25);
    }
    unsigned long ok_iso = 0, to_iso = 0, ok_all = 0, to_all = 0;
    for (int i = 0; i < CAN_MAX_SUBS; i++) if (g_can_subs[i].used) {
        ok_all += g_can_subs[i].ok; to_all += g_can_subs[i].timeouts;
        if (g_can_subs[i].q.isotp) { ok_iso += g_can_subs[i].ok; to_iso += g_can_subs[i].timeouts; }
    }
    printf("fw %s  %us  exec=%d tail=%uus cf_gap=%uus err=%d%% stall=%u%% blackout=%d dead=%d\n",
           FW_VERSION, secs, P_EXEC, P_TAIL_US, P_CF_GAP_US, P_ERR_PCT, P_STALL_PCT, P_BLACKOUT, P_BUS_DEAD);
    printf("requests %lu responses %lu isotp_err %lu other %lu | jobs ok %lu failed %lu | isotp jobs ok %lu failed %lu\n",
           (unsigned long)g_can.requests, (unsigned long)g_can.responses, (unsigned long)g_can.isotp_errors,
           (unsigned long)g_can.rx_other, ok_all, to_all, ok_iso, to_iso);
    printf("bus: frames %u (%.2f/s) attempts-with-error %u busoff %u rx-overflow %u ff-answers %u corrupt-replies %u normal-with-wrong-timing %u\n",
           stat_tx_frames, stat_tx_frames / (double)secs, stat_tx_errors, stat_busoff, stat_rxovr, stat_ff_answers,
           n_corrupt, stat_wrong_timing_normal);
    printf("RESULT req=%lu resp=%lu isotp_err=%lu iso_failed=%lu frames=%u attempts=%u busoff=%u corrupt=%u busoff_msgs=%u quiet_msgs=%u badnormal=%u killed=%u arb_lost=%u errors=%u failed=%lu\n",
           (unsigned long)g_can.requests, (unsigned long)g_can.responses, (unsigned long)g_can.isotp_errors, to_iso,
           stat_tx_frames, stat_tx_frames + stat_tx_errors, stat_busoff, n_corrupt, n_busoff_msg, n_quiet_msg, stat_wrong_timing_normal,
           stat_killed, stat_arb_lost, stat_tx_errors, to_all);
    return 0;
}
