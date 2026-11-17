/*
 * AVC-LAN "personality": a data-driven rule table that lets the gateway answer
 * another unit's dialogue on its own (3.3.0; written for the nav ECU 178 that
 * the display 110 expects at every start). Platform independent: the caller
 * supplies the clock (ms) and a send function; the flash glue is pers_store.c.
 *
 * A personality is an ordered list of rules. Each rule is one binary blob; the
 * host writes blobs as hex strings, the firmware stores the blobs as they are
 * (in RAM and, on an explicit "save", in one flash sector) and interprets them
 * in place.
 *
 * Match rule (type 0):
 *   [0] 0x00
 *   [1] flags: bit0 STOP (no later rule is tried after a match),
 *              bit1 RETRY_NAK (a reply whose echo comes back NAKed is resent, up to 3 times)
 *   [2..3] master (big endian; 0xFFFF = any)   [4..5] slave (0xFFFF = any)
 *   [6] lmin  [7] lmax       data length bounds (inclusive)
 *   [8] need_set [9] need_clr   state condition: (state & need_set) == need_set && !(state & need_clr)
 *   [10] set  [11] clr          on match: state = (state & ~clr) | set
 *   [12] plen (<= PERS_MAX_PREFIX), prefix[plen]
 *   then nframes (<= PERS_MAX_FRAMES) and the reply frames.
 *
 * Periodic rule (type 1):
 *   [0] 0x01  [1] 0
 *   [2] run_set   the timer runs while (state & run_set) == run_set (run_set != 0);
 *                 its phase starts when that becomes true
 *   [3] send_set  at each beat the frames are sent only if (state & send_set) == send_set
 *   [4..5] first_ms  [6..7] period_ms (>= 100)
 *   then nframes and the frames (no echo patches).
 *
 * Reply frame:
 *   [0..1] master (<= 0xFFF)  [2..3] slave (<= 0xFFF)
 *   [4] control (low nibble) | 0x80 broadcast
 *   [5..6] delay_ms after the trigger (<= PERS_MAX_DELAY_MS)
 *   [7] len (<= PERS_MAX_DATA)  [8] npatch (<= PERS_MAX_PATCH)
 *   npatch x (pos, op), then data[len]
 *   op 0x40|i  data[pos] = request byte i (0 if the request is shorter)
 *   op 0x81/0x82/0x83  data[pos] = hour / minute / second of the gateway clock, BCD
 *
 * State: 8 flag bits, all 0 at boot, cleared when the bus has been silent for
 * PERS_BUS_IDLE_MS (no frame from another unit) and by any rule's `clr`.
 * Periodic rules only beat while frames from other units keep arriving, so the
 * gateway never starts transmitting on a sleeping bus.
 */
#pragma once
#include "avclan_codec.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define PERS_FMT            1
#define PERS_MAX_RULES      32
#define PERS_ARENA          3072     /* bytes of rule blobs */
#define PERS_MAX_PREFIX     12
#define PERS_MAX_FRAMES     16       /* reply frames per rule */
#define PERS_MAX_DATA       24       /* data bytes per reply frame */
#define PERS_MAX_PATCH      4
#define PERS_MAX_DELAY_MS   10000
#define PERS_MIN_PERIOD_MS  100
#define PERS_PENDING        32       /* delayed reply frames in flight */
#define PERS_BUS_IDLE_MS    10000
#define PERS_NAK_RETRIES    3
#define PERS_MAX_BLOB       (13 + PERS_MAX_PREFIX + 1 + PERS_MAX_FRAMES * (9 + 2 * PERS_MAX_PATCH + PERS_MAX_DATA))

#define PERS_T_MATCH        0
#define PERS_T_PERIODIC     1
#define PERS_F_STOP         0x01
#define PERS_F_RETRY_NAK    0x02

#define PERS_OP_ECHO        0x40     /* | request byte index (0..31) */
#define PERS_OP_HOUR        0x81
#define PERS_OP_MIN         0x82
#define PERS_OP_SEC         0x83

/* Flash image (one sector): header + body. Body = n x (u16 len, blob). */
#define PERS_MAGIC          0x31505641u   /* "AVP1" little endian */
#define PERS_HDR_SIZE       20
#define PERS_IMAGE_MAX      (PERS_HDR_SIZE + 2 * PERS_MAX_RULES + PERS_ARENA)

/* Errors (negative). */
enum {
    PERS_OK = 0,
    PERS_E_TYPE = -1, PERS_E_SHORT = -2, PERS_E_LONG = -3, PERS_E_ADDR = -4,
    PERS_E_PREFIX = -5, PERS_E_FRAMES = -6, PERS_E_DATA = -7, PERS_E_PATCH = -8,
    PERS_E_DELAY = -9, PERS_E_PERIOD = -10, PERS_E_FULL = -11, PERS_E_INDEX = -12,
    PERS_E_HEX = -13,
};

/* Send a frame now; tag != 0 marks a personality frame (rule index + 1,
 * retry count in bits 8..11). Returns false if it could not be queued. */
typedef bool (*pers_send_fn)(const avc_frame_t *f, uint16_t tag);

typedef struct {
    avc_frame_t f;
    uint32_t due_ms;
    uint32_t seq;
    uint16_t tag;
    bool     used;
} pers_pending_t;

typedef struct {
    /* rule set */
    uint8_t  arena[PERS_ARENA];
    uint16_t used;
    uint8_t  n;
    uint16_t off[PERS_MAX_RULES];
    uint16_t len[PERS_MAX_RULES];
    uint32_t hits[PERS_MAX_RULES];
    bool     on;            /* runtime enable */
    uint16_t ack;           /* ACK address saved with the set (0 = none) */

    /* runtime */
    uint8_t  state;
    bool     t_run[PERS_MAX_RULES];
    uint32_t t_next[PERS_MAX_RULES];
    pers_pending_t pend[PERS_PENDING];
    uint32_t seq;
    uint32_t last_rx_ms;
    bool     rx_seen;
    int32_t  clock_off_s;   /* seconds of day = (clock_off_s + now/1000) mod 86400 */
    bool     clock_set;

    /* counters */
    uint32_t matches, tx, tx_retry, pend_full, beats, idle_resets;
} avc_pers_t;

void     pers_init(avc_pers_t *p);
void     pers_clear(avc_pers_t *p);                 /* empty rule set, runtime reset */
void     pers_reset_runtime(avc_pers_t *p);         /* state, timers, pending */
bool     pers_active(const avc_pers_t *p);          /* on && n > 0 */

int      pers_validate(const uint8_t *b, size_t n);
/* idx == p->n appends, idx < p->n replaces. */
int      pers_set_rule(avc_pers_t *p, int idx, const uint8_t *b, size_t n);
const uint8_t *pers_rule(const avc_pers_t *p, int idx, size_t *len);

uint32_t pers_crc32(uint32_t crc, const uint8_t *b, size_t n);   /* zlib-compatible, start 0 */
uint32_t pers_body_crc(const avc_pers_t *p);                     /* CRC of n x (u16 len BE, blob) */

size_t   pers_serialize(const avc_pers_t *p, uint8_t *out, size_t cap);
/* Valid image -> rules, on, ack loaded, true. Anything else -> empty set, false.
 * *status (optional): 0 valid, 1 blank (erased / never written), 2 corrupt. */
bool     pers_deserialize(avc_pers_t *p, const uint8_t *img, size_t cap, int *status);

/* Header + CRC check only (no rule parsing): body CRC (== pers_body_crc of
 * the stored set), rule count, enable flag, ACK address. */
bool     pers_image_peek(const uint8_t *img, size_t cap, uint32_t *crc, uint8_t *n, bool *on, uint16_t *ack);

/* A frame from another unit (never our own echo). Returns the number of reply
 * frames sent or scheduled (> 0: the frame was answered by the personality). */
int      pers_on_frame(avc_pers_t *p, const avc_frame_t *f, uint32_t now_ms, pers_send_fn send);
/* Our own personality frame seen back on the bus. */
void     pers_on_echo(avc_pers_t *p, const avc_frame_t *f, uint16_t tag, bool nak, uint32_t now_ms, pers_send_fn send);
/* Call often (main loop): delayed frames, periodic rules, bus-idle reset. */
void     pers_tick(avc_pers_t *p, uint32_t now_ms, pers_send_fn send);

void     pers_set_clock(avc_pers_t *p, uint32_t sec_of_day, uint32_t now_ms);
uint32_t pers_clock(const avc_pers_t *p, uint32_t now_ms);       /* seconds of day */

/* "0A1B.." -> bytes; returns count or PERS_E_HEX. */
int      pers_hex_decode(const char *s, size_t n, uint8_t *out, size_t cap);
