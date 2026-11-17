/* Host driver for the personality engine (avc_pers.c), used by pers_replay.py.
 *
 * stdin, one command per line:
 *   R <hex blob>                       append a rule
 *   ON                                 enable the table
 *   C <sec_of_day> <t_ms>              set the clock at t_ms
 *   F <t_ms> <master> <slave> <b> <hex data>   frame from another unit at t_ms
 *   E <t_ms>                           run the clock up to t_ms
 * stdout:
 *   TX <t_ms> <tag> <master> <slave> <b> <hex data>
 *   AU <t_ms> <n>                      the last F was answered with n frames
 *   ERR <code> <line>
 * Time advances in 1 ms steps with pers_tick() at every step (the firmware
 * ticks in every main-loop pass, i.e. every few microseconds).
 */
#include "avc_pers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static avc_pers_t P;
static uint32_t s_now;
static bool s_started;

static bool send_cb(const avc_frame_t *f, uint16_t tag)
{
    printf("TX %u %u %03X %03X %d ", s_now, tag, f->master, f->slave, f->broadcast ? 1 : 0);
    for (int i = 0; i < f->len; i++) printf("%02X", f->data[i]);
    printf("\n");
    return true;
}

static void run_until(uint32_t t)
{
    if (!s_started) { s_now = t; s_started = true; }
    while ((int32_t)(s_now - t) < 0) { s_now++; pers_tick(&P, s_now, send_cb); }
}

int main(void)
{
    static char line[8192];
    static uint8_t blob[PERS_MAX_BLOB];
    pers_init(&P);
    int ln = 0;
    while (fgets(line, sizeof(line), stdin)) {
        ln++;
        size_t n = strcspn(line, "\r\n");
        line[n] = 0;
        if (line[0] == 'R' && line[1] == ' ') {
            int k = pers_hex_decode(line + 2, strlen(line + 2), blob, sizeof(blob));
            int e = k < 0 ? k : pers_set_rule(&P, P.n, blob, (size_t)k);
            if (e) printf("ERR %d %d\n", e, ln);
        } else if (!strcmp(line, "ON")) {
            P.on = true;
        } else if (line[0] == 'C') {
            unsigned sod, t;
            if (sscanf(line + 1, "%u %u", &sod, &t) == 2) { run_until(t); pers_set_clock(&P, sod, s_now); }
        } else if (line[0] == 'E') {
            run_until((uint32_t)strtoul(line + 1, NULL, 10));
        } else if (line[0] == 'F') {
            unsigned t, m, s; int b; char hex[256] = "";
            if (sscanf(line + 1, "%u %x %x %d %255s", &t, &m, &s, &b, hex) < 4) { printf("ERR parse %d\n", ln); continue; }
            avc_frame_t f;
            memset(&f, 0, sizeof(f));
            f.master = (uint16_t)m; f.slave = (uint16_t)s; f.control = 15; f.broadcast = b != 0;
            int k = pers_hex_decode(hex, strlen(hex), f.data, AVC_MAX_DATA);
            if (k < 0) { printf("ERR hex %d\n", ln); continue; }
            f.len = (uint8_t)k;
            run_until(t);
            int a = pers_on_frame(&P, &f, s_now, send_cb);
            if (a > 0) printf("AU %u %d\n", s_now, a);
            pers_tick(&P, s_now, send_cb);
        }
    }
    return 0;
}
