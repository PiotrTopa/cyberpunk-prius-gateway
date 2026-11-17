/*
 * Solicited-only CAN: request/response queries and periodic subscriptions,
 * with ISO 15765-2 (ISO-TP) reassembly. Nothing is streamed passively unless
 * the host opts in with the "sniff" action (listen-only pass-through).
 * Fully non-blocking; call can_sol_task() from the main loop.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "mcp2515.h"

#define CAN_MAX_SUBS      16
#define CAN_MAX_RESP_IDS  8
#define CAN_REQ_QUEUE     8
#define CAN_ISOTP_MAX     256

typedef struct {
    uint32_t req_id;
    bool     ext;
    uint8_t  req_len;
    uint8_t  req[8];
    uint8_t  nresp;
    uint32_t resp[CAN_MAX_RESP_IDS];
    uint32_t timeout_ms;
    bool     isotp;
} can_query_t;

typedef struct {
    bool        used;
    can_query_t q;
    uint32_t    interval_ms;
    uint32_t    last_poll_ms;
    uint32_t    ok;
    uint32_t    timeouts;
} can_sub_t;

typedef struct {
    bool     ready;             /* controller initialised */
    bool     tx_enabled;        /* NORMAL mode */
    uint32_t requests;          /* jobs started */
    uint32_t responses;
    uint32_t timeouts;
    uint32_t tx_errors;
    uint32_t isotp_errors;
    uint32_t rx_other;          /* frames not matching the active job */
    uint32_t raw_tx;
    uint32_t last_activity_ms;
    uint8_t  isotp_stmin_ms;    /* STmin we ask ECUs for (default 5) */
    uint8_t  isotp_retries;     /* default 1 */
    uint16_t inter_request_gap_ms; /* default 5 */
    bool     isotp_debug;
    /* opt-in passive pass-through ("sniff"); off by default */
    bool     sniff;
    bool     sniff_chg;         /* emit a frame only when its payload changed */
    uint32_t sniff_rx;          /* frames read from the controller */
    uint32_t sniff_out;         /* frames emitted to the host */
    uint32_t sniff_ovr;         /* controller receive-buffer overflows */
    uint32_t mode_fixes;        /* controller found in the wrong mode and put back */
    uint32_t reinits;
    /* 3.2.10 transmit supervision */
    uint32_t busoffs;           /* bus-off recoveries seen (TEC fell without our doing) */
    uint32_t tec_up;            /* sum of TEC increases: 8 per transmit error */
    uint32_t rx_overflows;      /* EFLG RXnOVR events: a received frame was dropped */
    uint32_t fc_timeouts;       /* flow control frame not on the bus within 30 ms */
    uint32_t busoff_hold_ms;    /* no requests for this long after a bus-off (default 5000, 0 = off) */
    uint32_t quiet_probe_ms;    /* request spacing while nothing acknowledges (default 1000, 0 = off) */
    bool     bus_quiet;         /* three requests in a row never left the buffer */
    uint8_t  fc_pad;            /* padding byte of the flow control frame (default 0x00) */
    /* 3.2.11: no SPI while our frame is on the wire */
    uint32_t tx_settle_us;      /* INT low this long before the first SPI access (default 700) */
    uint32_t tx_poll_us;        /* no INT this long after RTS: look whether the attempt was lost (default 1500) */
    uint32_t tx_retries;        /* requests to send repeated after a lost one-shot attempt */
    uint32_t tx_poll_bad;       /* looks that were answered 0xFF (our frame was on the wire) */
    uint32_t tx_mloa, tx_berr, tx_abort_to;   /* TX outcome causes */           /* controller re-initialised after it stopped responding */
} can_sol_stats_t;

#define CAN_SNIFF_MAX_IDS 32

extern can_sol_stats_t g_can;
extern bool g_can_guard_on;
extern can_sub_t       g_can_subs[CAN_MAX_SUBS];

void can_sol_init(void);
void can_sol_task(void);

/* Host actions (see PROTOCOL / README). Each emits its own NDJSON reply. */
void can_sol_action_tx(const can_frame_t *f);
void can_sol_action_req(const can_query_t *q);
void can_sol_action_sub(int slot, const can_query_t *q, uint32_t interval_ms);
void can_sol_action_unsub(int slot);          /* slot < 0: all */
void can_sol_action_list(void);
void can_sol_action_mode(bool normal);
/* Passive pass-through: listen-only, accept all (or only `ids`), stream every
 * frame as {"id":1,"d":{"a":"sniff",...}}. Disables req/sub/tx while on. */
void can_sol_action_sniff(bool on, bool chg, const uint32_t *ids, int n);

/* Bench: loopback self test ({"a":"can_looptest"}); only while TX is disabled. */
void can_sol_action_looptest(unsigned n);

/* Periodic diagnostics line ({"can_diag":...}). */
void can_sol_emit_diag(void);
/* true while a frame of ours may be on the wire (no SPI traffic then) */
bool can_sol_tx_in_flight(void);
