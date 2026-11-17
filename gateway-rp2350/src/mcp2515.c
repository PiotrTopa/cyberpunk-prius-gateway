#include "mcp2515.h"
#include "config.h"
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "hardware/watchdog.h"
#include "hardware/gpio.h"
#include <string.h>

#define SPI_PORT spi1

/* registers */
#define R_RXF0SIDH  0x00
#define R_RXF3SIDH  0x10
#define R_RXM0SIDH  0x20
#define R_RXM1SIDH  0x24
#define R_CNF3      0x28
#define R_CNF2      0x29
#define R_CNF1      0x2A
#define R_CANINTE   0x2B
#define R_CANINTF   0x2C
#define R_EFLG      0x2D
#define R_TXB0CTRL  0x30
#define R_RXB0CTRL  0x60
#define R_RXB1CTRL  0x70
#define R_CANCTRL   0x0F
#define R_CANSTAT   0x0E
#define R_TEC       0x1C
#define R_REC       0x1D

/* instructions */
#define I_RESET      0xC0
#define I_READ       0x03
#define I_WRITE      0x02
#define I_BITMOD     0x05
#define I_READ_STAT  0xA0
#define I_RX_STAT    0xB0
#define I_READ_RXB0  0x90
#define I_READ_RXB1  0x94
#define I_LOAD_TXB0  0x40
#define I_RTS        0x80

#define TXREQ 0x08

static bool s_present;
static uint32_t s_spi_hz = CAN_SPI_HZ;   /* runtime-adjustable (can_spi), survives re-init */

/* MCP2515 SPI timing: CS setup before the first clock (tCSS) and, above all,
 * CS disable time between two commands (tCSH, 50 ns min). Back-to-back
 * transactions from the 125 MHz core violated tCSH; the chip then lost its
 * command framing and answered 0xFF (or shifted data) until a long pause
 * resynchronised it - the "controller dead / in CONFIG" episodes of 2026-11-06. */
static uint32_t s_last_cs_high_us;
static uint32_t s_min_gap_us = 20;        /* idle time enforced between two commands */
static inline void cs_low(void)
{
    while ((uint32_t)(time_us_32() - s_last_cs_high_us) < s_min_gap_us) tight_loop_contents();
    gpio_put(PIN_CAN_CS, 0); busy_wait_us_32(1);
}
static inline void cs_high(void) { busy_wait_us_32(1); gpio_put(PIN_CAN_CS, 1); s_last_cs_high_us = time_us_32(); }
void mcp_set_gap_us(uint32_t us) { s_min_gap_us = us; }
void mcp_spi_pause(uint32_t us) { busy_wait_us_32(us); s_last_cs_high_us = time_us_32() - s_min_gap_us; }

static uint32_t s_resyncs;        /* reads that came back 0xFF and were retried after a pause */
uint32_t mcp_spi_resyncs(void) { return s_resyncs; }

static uint8_t read_reg_raw(uint8_t reg)
{
    uint8_t tx[3] = { I_READ, reg, 0 }, rx[3];
    cs_low();
    spi_write_read_blocking(SPI_PORT, tx, rx, 3);
    cs_high();
    return rx[2];
}

/* A register that reads 0xFF is almost always a controller that lost its SPI
 * command framing (seen 2026-11-06 right after transmissions: every read
 * answers 0xFF until the bus idles for ~2 ms). Pause and read again; genuine
 * 0xFF values (TEC/REC at 255) only cost the pause. */
uint8_t mcp_read_reg(uint8_t reg)
{
    uint8_t v = read_reg_raw(reg);
    if (v != 0xFF) return v;
    mcp_spi_pause(2000);
    s_resyncs++;
    return read_reg_raw(reg);
}

void mcp_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t tx[3] = { I_WRITE, reg, val };
    cs_low();
    spi_write_blocking(SPI_PORT, tx, 3);
    cs_high();
}

static void write_regs(uint8_t reg, const uint8_t *vals, int n)
{
    uint8_t tx[2 + 16] = { I_WRITE, reg };
    if (n > 16) n = 16;
    memcpy(tx + 2, vals, (size_t)n);
    cs_low();
    spi_write_blocking(SPI_PORT, tx, (size_t)(2 + n));
    cs_high();
}

void mcp_bit_modify(uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t tx[4] = { I_BITMOD, reg, mask, val };
    cs_low();
    spi_write_blocking(SPI_PORT, tx, 4);
    cs_high();
}

uint8_t mcp_read_status(void)
{
    uint8_t tx[2] = { I_READ_STAT, 0 }, rx[2];
    cs_low();
    spi_write_read_blocking(SPI_PORT, tx, rx, 2);
    cs_high();
    return rx[1];
}

uint8_t mcp_rx_status(void)
{
    uint8_t tx[2] = { I_RX_STAT, 0 }, rx[2];
    cs_low();
    spi_write_read_blocking(SPI_PORT, tx, rx, 2);
    cs_high();
    return rx[1];
}

uint8_t mcp_get_mode(void)
{
    return mcp_read_reg(R_CANSTAT) & 0xE0;
}

const char *mcp_mode_name(uint8_t mode)
{
    switch (mode & 0xE0) {
    case MCP_MODE_NORMAL:   return "NORMAL";
    case MCP_MODE_SLEEP:    return "SLEEP";
    case MCP_MODE_LOOPBACK: return "LOOPBACK";
    case MCP_MODE_LISTEN:   return "LISTEN";
    case MCP_MODE_CONFIG:   return "CONFIG";
    default:                return "UNKNOWN";
    }
}

static uint8_t s_mode_shadow = MCP_MODE_CONFIG;   /* last mode we set successfully */

bool mcp_mode_valid(uint8_t mode)
{
    switch (mode & 0xE0) {
    case MCP_MODE_NORMAL: case MCP_MODE_SLEEP: case MCP_MODE_LOOPBACK:
    case MCP_MODE_LISTEN: case MCP_MODE_CONFIG: return true;
    default: return false;
    }
}

/* Cheap liveness/integrity check: a responding, correctly configured chip
 * reports one of the five modes and still holds our CNF1 (0xC0). A dead SPI
 * link reads 0xFF everywhere (mode 0xE0 = reserved), a reset or corrupted
 * chip loses CNF1. Either way the caller must not drive the bus. */
static bool alive_once(void)
{
    uint8_t stat = mcp_read_reg(R_CANSTAT);
    if (!mcp_mode_valid(stat)) return false;
    if (mcp_read_reg(R_CNF1) != 0xC0) return false;
    if (mcp_read_reg(R_CNF2) != 0xD8) return false;
    if ((mcp_read_reg(R_CNF3) & 0x07) != 0x01) return false;
    if (!(mcp_read_reg(R_CANCTRL) & 0x08)) return false;   /* one-shot mode lost: could retransmit without end */
    return true;
}

bool mcp_alive(void)
{
    if (alive_once()) return true;
    mcp_spi_pause(2000);           /* lost SPI framing recovers after an idle pause (2026-11-06) */
    return alive_once();
}

/* The MCP2515 honours a REQOP change only once every pending transmission has
 * completed (datasheet 10.0), so: abort pending TX before asking for CONFIG
 * and wait up to 20 ms. Only the five valid modes are ever written, and a
 * failed request is undone by writing back the last mode we KNOW we set
 * (never a value read from the chip: a corrupted read must not become a
 * reserved REQOP). 2026-11-06: 3.2.7 wrote a read-back value here and the
 * controller ended up in an undefined state on the road. */
bool mcp_set_mode(uint8_t mode)
{
    mode &= 0xE0;
    if (!mcp_mode_valid(mode)) return false;
    if (mcp_get_mode() == mode) { s_mode_shadow = mode; return true; }
    if (mode == MCP_MODE_CONFIG) {
        for (int b = 0; b < 3; b++) mcp_bit_modify((uint8_t)(R_TXB0CTRL + 0x10 * b), TXREQ, 0);
    }
    mcp_bit_modify(R_CANCTRL, 0xE0, mode);
    uint32_t t0 = time_us_32();
    while ((uint32_t)(time_us_32() - t0) < 20000) {
        if (mcp_get_mode() == mode) { s_mode_shadow = mode; return true; }
        sleep_us(50);
    }
    if (mcp_get_mode() == mode) { s_mode_shadow = mode; return true; }
    mcp_bit_modify(R_CANCTRL, 0xE0, s_mode_shadow);   /* withdraw the request */
    return false;
}

static void set_bit_timing(void);

/* LISTEN -> NORMAL. The bit timing is written again and read back while the
 * controller is still in CONFIG; NORMAL is requested only if all three CNF
 * registers verify (a controller in NORMAL with wrong timing error-flags
 * every frame on the bus, even without transmitting: 2026-11-06). Entering
 * CONFIG clears TEC, REC and EFLG. */
bool mcp_enable_tx(void)
{
    if (!mcp_set_mode(MCP_MODE_CONFIG)) return false;
    set_bit_timing();
    mcp_write_reg(R_EFLG, 0x00);
    mcp_write_reg(R_TEC, 0x00);
    mcp_write_reg(R_REC, 0x00);
    mcp_write_reg(R_CANINTF, 0x00);
    mcp_bit_modify(R_CANCTRL, 0x08, 0x08);   /* one-shot mode, see mcp_init */
    if (!alive_once()) {                 /* mode valid + CNF1..3 as written + OSM */
        mcp_spi_pause(2000);
        if (!alive_once()) { mcp_set_mode(MCP_MODE_LISTEN); return false; }
    }
    return mcp_set_mode(MCP_MODE_NORMAL);
}

static void set_bit_timing(void)
{
    /* 8 MHz crystal, 500 kbps. Confirmed on this module 2026-02-17 — DO NOT CHANGE.
     *   CNF1 0xC0: SJW=4TQ, BRP=0 -> TQ = 250 ns
     *   CNF2 0xD8: BTLMODE=1, SAM=1, PHSEG1=4TQ, PRSEG=1TQ
     *   CNF3 0x01: PHSEG2=2TQ      => 8 TQ = 2 us per bit, sample point 75 %. */
    mcp_write_reg(R_CNF1, 0xC0);
    mcp_write_reg(R_CNF2, 0xD8);
    mcp_write_reg(R_CNF3, 0x01);
}

static void id_to_regs(uint32_t id, bool ext, uint8_t r[4])
{
    if (ext) {
        r[0] = (uint8_t)(id >> 21);
        r[1] = (uint8_t)(((id >> 13) & 0xE0) | 0x08 | ((id >> 16) & 0x03));
        r[2] = (uint8_t)(id >> 8);
        r[3] = (uint8_t)id;
    } else {
        r[0] = (uint8_t)(id >> 3);
        r[1] = (uint8_t)((id & 0x07) << 5);
        r[2] = 0;
        r[3] = 0;
    }
}

void mcp_set_filters(const uint32_t *ids, int n, bool accept_all)
{
    uint8_t prev = mcp_get_mode();
    if (prev != MCP_MODE_CONFIG && !mcp_set_mode(MCP_MODE_CONFIG)) return;

    uint8_t regs[4];
    if (accept_all || n <= 0) {
        /* RXM=11: receive any message, filters off */
        mcp_write_reg(R_RXB0CTRL, 0x64);
        mcp_write_reg(R_RXB1CTRL, 0x60);
    } else {
        /* RXB0 (mask 0, filters 0-1) rolls over into RXB1 (mask 1, filters
         * 2-5) when it is full, RXB1 does not roll anywhere. So every id must
         * match RXB0 to get two buffers of depth: an id matching only RXB1
         * has a depth of one and loses a consecutive frame whenever the loop
         * is 5 ms late (3.2.9 put the third response id on RXB1 alone).
         *   n <= 2: exact filters on both buffers.
         *   n  > 2: RXB0 takes a mask cover of all ids if that cover admits
         *           at most 8 ids (0x7E8/0x7EA/0x7EB -> 0x7E8..0x7EB), else
         *           the first two exactly; RXB1 takes up to four exactly,
         *           or the cover. */
        uint32_t diff = 0;
        for (int i = 1; i < n; i++) diff |= ids[0] ^ ids[i];
        uint32_t cover = 0x7FF & ~diff;
        int wide = 0;
        for (uint32_t b = diff & 0x7FF; b; b >>= 1) wide += (int)(b & 1);
        uint32_t mask0, mask1, filt[6];
        if (n <= 2 || wide > 3) {
            mask0 = 0x7FF;
            filt[0] = ids[0];
            filt[1] = ids[n > 1 ? 1 : 0];
        } else {
            mask0 = cover;
            filt[0] = filt[1] = ids[0];
        }
        if (n <= 4) {
            mask1 = 0x7FF;
            for (int i = 0; i < 4; i++) filt[2 + i] = ids[i < n ? i : n - 1];
        } else {
            mask1 = cover;
            for (int i = 0; i < 4; i++) filt[2 + i] = ids[0];
        }
        id_to_regs(mask0, false, regs); write_regs(R_RXM0SIDH, regs, 4);
        id_to_regs(mask1, false, regs); write_regs(R_RXM1SIDH, regs, 4);
        for (int i = 0; i < 6; i++) {
            uint8_t reg = (i < 3) ? (uint8_t)(R_RXF0SIDH + 4 * i) : (uint8_t)(R_RXF3SIDH + 4 * (i - 3));
            id_to_regs(filt[i], false, regs);
            write_regs(reg, regs, 4);
        }
        /* RXM=00 filters on; RXB0 rolls over into RXB1 when full */
        mcp_write_reg(R_RXB0CTRL, 0x04);
        mcp_write_reg(R_RXB1CTRL, 0x00);
    }
    mcp_write_reg(R_CANINTF, 0x00);
    if (prev != MCP_MODE_CONFIG) {
        /* Back to NORMAL only with the bit timing verified (a misframed
         * filter write could have landed in CNF1..3); otherwise LISTEN, and
         * the 1 Hz supervision re-initialises the controller. */
        if (prev == MCP_MODE_NORMAL && !alive_once()) prev = MCP_MODE_LISTEN;
        for (int i = 0; i < 3 && !mcp_set_mode(prev); i++) sleep_us(200);
    }
}

bool mcp_present(void) { return s_present; }

/* SPI read-integrity test: read fixed registers n times, count bytes that
 * do not match. mode errors count CANSTAT reads that are not a valid mode. */
void mcp_spi_test(unsigned n, unsigned *bad_cnf, unsigned *bad_mode, unsigned *bad_stat)
{
    *bad_cnf = *bad_mode = *bad_stat = 0;
    for (unsigned i = 0; i < n; i++) {
        if (mcp_read_reg(R_CNF1) != 0xC0) (*bad_cnf)++;
        if (mcp_read_reg(R_CNF2) != 0xD8) (*bad_cnf)++;
        if ((mcp_read_reg(R_CNF3) & 0x07) != 0x01) (*bad_cnf)++;
        if (!mcp_mode_valid(mcp_read_reg(R_CANSTAT))) (*bad_mode)++;
        uint8_t a = mcp_read_reg(R_CANCTRL), b = mcp_read_reg(R_CANCTRL);
        if (a != b) (*bad_stat)++;
    }
}

uint32_t mcp_spi_set_hz(uint32_t hz)
{
    s_spi_hz = hz;
    return spi_set_baudrate(SPI_PORT, hz);
}


bool mcp_init(void)
{
    spi_init(SPI_PORT, s_spi_hz);
    spi_set_format(SPI_PORT, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_set_function(PIN_CAN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(PIN_CAN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(PIN_CAN_MISO, GPIO_FUNC_SPI);
    gpio_init(PIN_CAN_CS);
    gpio_set_dir(PIN_CAN_CS, GPIO_OUT);
    cs_high();
    gpio_init(PIN_CAN_INT);
    gpio_set_dir(PIN_CAN_INT, GPIO_IN);
    gpio_pull_up(PIN_CAN_INT);

    s_present = false;
    for (int attempt = 0; attempt < 5 && !s_present; attempt++) {
        uint8_t rst = I_RESET;
        cs_low(); spi_write_blocking(SPI_PORT, &rst, 1); cs_high();
        sleep_ms(10);
        mcp_write_reg(R_CNF1, 0x55);
        if (read_reg_raw(R_CNF1) == 0x55 && mcp_get_mode() == MCP_MODE_CONFIG) s_present = true;
        else sleep_ms(50);
        watchdog_update();
    }
    if (!s_present) return false;
    s_mode_shadow = MCP_MODE_CONFIG;

    set_bit_timing();
    /* One-shot mode. The controller makes ONE attempt per request to send and
     * the engine re-requests a frame that lost arbitration (can_sol.c). Two
     * reasons, both measured on the car 2026-11-17:
     *  - while this module drives a dominant-heavy frame its SPI port is dead
     *    (answers 0xFF, ignores commands, RESET included) from about 50 us
     *    into the frame until about 350 us after it. With automatic
     *    retransmission an unacknowledged frame (ignition off) repeats without
     *    a gap, the port never comes back and the firmware cannot abort it.
     *  - an SPI transaction in that window destroys the frame on the wire
     *    (TXERR, TEC +8), so completion is signalled on the INT pin (TX0IE)
     *    and the engine keeps off the SPI bus until then. */
    mcp_bit_modify(R_CANCTRL, 0x08, 0x08);
    mcp_write_reg(R_CANINTF, 0x00);
    mcp_write_reg(R_CANINTE, 0x07);          /* RX0IE | RX1IE | TX0IE drive the INT pin */

    /* Default acceptance: OBD-II ECU responses 0x7E8..0x7EF only. */
    uint32_t obd[8];
    for (int i = 0; i < 8; i++) obd[i] = 0x7E8u + (uint32_t)i;
    mcp_set_filters(obd, 8, false);

    return mcp_set_mode(MCP_MODE_LISTEN);
}

bool mcp_int_asserted(void)
{
    return !gpio_get(PIN_CAN_INT);
}

bool mcp_read_rx(int buf, can_frame_t *f)
{
    uint8_t st = mcp_rx_status();
    if (!((st >> 6) & (buf == 0 ? 1 : 2))) return false;

    uint8_t tx[14] = { buf == 0 ? I_READ_RXB0 : I_READ_RXB1 };
    uint8_t rx[14];
    cs_low();
    spi_write_read_blocking(SPI_PORT, tx, rx, 14);   /* auto-clears RXnIF */
    cs_high();

    const uint8_t *r = rx + 1;
    if (r[0] == 0xFF && r[1] == 0xFF && r[4] == 0xFF) {   /* framing lost: not a frame */
        mcp_spi_pause(2000);
        s_resyncs++;
        return false;
    }
    f->ext = (r[1] & 0x08) != 0;
    if (f->ext) {
        f->id = ((uint32_t)r[0] << 21) | (((uint32_t)r[1] & 0xE0) << 13) |
                (((uint32_t)r[1] & 0x03) << 16) | ((uint32_t)r[2] << 8) | r[3];
    } else {
        f->id = ((uint32_t)r[0] << 3) | (r[1] >> 5);
    }
    f->dlc = r[4] & 0x0F;
    if (f->dlc > 8) f->dlc = 8;
    memcpy(f->data, r + 5, 8);
    return true;
}

/* READ STATUS with the repeated data byte: the controller sends the same
 * status byte for as long as it is clocked. A valid answer has two equal
 * bytes and no TXB2 bits (TXB2 is never used). While the controller's own
 * frame is on the wire the car-side module answers 0xFF to everything
 * (one such read per transmitted frame on every drive, `resync` in can_diag);
 * acting on that as "both receive buffers full" made the 3.2.9 engine read
 * and release buffers blind. Invalid -> 2 ms pause, false, nothing touched. */
static uint32_t s_bad_status;
uint32_t mcp_bad_status(void) { return s_bad_status; }

bool mcp_poll_status(uint8_t *st)
{
    uint8_t tx[3] = { I_READ_STAT, 0, 0 }, rx[3];
    cs_low();
    spi_write_read_blocking(SPI_PORT, tx, rx, 3);
    cs_high();
    if (rx[1] != rx[2] || (rx[1] & 0xC0)) {
        s_bad_status++;
        s_resyncs++;
        mcp_spi_pause(2000);
        return false;
    }
    *st = rx[1];
    return true;
}

static uint32_t s_rx_garbled;
uint32_t mcp_rx_garbled(void) { return s_rx_garbled; }

/* Read one receive buffer WITHOUT releasing it (plain READ of RXBnSIDH..D7),
 * check that the bytes can be a frame, and only then clear RXnIF. A garbled
 * read leaves the frame in the controller for the next pass (READ RX BUFFER
 * releases the buffer when CS rises, whatever the host received). */
static bool read_rx_keep(int buf, can_frame_t *f)
{
    uint8_t tx[2 + 13] = { I_READ, (uint8_t)((buf == 0 ? R_RXB0CTRL : R_RXB1CTRL) + 1) };
    uint8_t rx[2 + 13];
    cs_low();
    spi_write_read_blocking(SPI_PORT, tx, rx, sizeof(tx));
    cs_high();
    const uint8_t *r = rx + 2;
    bool ext = (r[1] & 0x08) != 0;
    /* RXBnSIDL bit 2 and RXBnDLC bit 7 are unimplemented and read 0; an
     * answer of all ones (controller not driving SO) fails both. */
    if ((r[1] & 0x04) || (r[4] & 0x80)) {
        s_rx_garbled++;
        s_resyncs++;
        mcp_spi_pause(2000);
        return false;
    }
    f->ext = ext;
    if (ext) {
        f->id = ((uint32_t)r[0] << 21) | (((uint32_t)r[1] & 0xE0) << 13) |
                (((uint32_t)r[1] & 0x03) << 16) | ((uint32_t)r[2] << 8) | r[3];
    } else {
        f->id = ((uint32_t)r[0] << 3) | (r[1] >> 5);
    }
    f->dlc = r[4] & 0x0F;
    if (f->dlc > 8) f->dlc = 8;
    memcpy(f->data, r + 5, 8);
    mcp_bit_modify(R_CANINTF, buf == 0 ? 0x01 : 0x02, 0x00);
    return true;
}

/* Up to two pending frames in arrival order. Both buffers full means RXB0
 * filled first and the next frame rolled over into RXB1, so RXB0 is the
 * older one; both are taken from ONE status snapshot (3.2.9 polled RXB0
 * again after reading it, so a third frame could overtake the one waiting
 * in RXB1 -> ISO-TP sequence error). Returns the number of frames. */
int mcp_read_pending(can_frame_t out[2])
{
    uint8_t st;
    if (!mcp_poll_status(&st)) return 0;
    int n = 0;
    if ((st & 0x01) && read_rx_keep(0, &out[n])) n++;
    if ((st & 0x02) && read_rx_keep(1, &out[n])) n++;
    return n;
}

void mcp_flush_rx(void)
{
    /* Bounded: a controller that answers 0xFF on SPI (lost power, loose
     * wire) reports "frame pending" forever and would hang the main loop
     * until the watchdog fires. Two buffers, so a few rounds are plenty. */
    can_frame_t f[2];
    for (int i = 0; i < 8; i++)
        if (mcp_read_pending(f) == 0) break;
}

/* After TXREQ cleared: 0 = sent, else TXBnCTRL error bits (TXERR 0x10, MLOA 0x20, ABTF 0x40). */
uint8_t mcp_tx_result(int txb)
{
    return mcp_read_reg((uint8_t)(R_TXB0CTRL + 0x10 * txb)) & 0x70;
}

bool mcp_tx_busy(int txb)
{
    return (mcp_read_reg((uint8_t)(R_TXB0CTRL + 0x10 * txb)) & TXREQ) != 0;
}

void mcp_tx_abort(int txb)
{
    mcp_bit_modify((uint8_t)(R_TXB0CTRL + 0x10 * txb), TXREQ, 0);
    busy_wait_us_32(50);
}

static uint32_t s_tx_blocked;
uint32_t mcp_tx_blocked(void) { return s_tx_blocked; }

bool mcp_tx(int txb, const can_frame_t *f)
{
    /* Never put a frame on the bus unless the bit timing verifies right now:
     * a misframed SPI write could have landed in CNF1..3, and a node at the
     * wrong bit rate destroys every frame it sees. */
    if (mcp_read_reg(R_CNF1) != 0xC0 || mcp_read_reg(R_CNF2) != 0xD8) { s_tx_blocked++; return false; }
    if (mcp_tx_busy(txb)) return false;
    uint8_t tx[1 + 5 + 8];
    tx[0] = (uint8_t)(I_LOAD_TXB0 | (txb << 1));
    id_to_regs(f->id, f->ext, tx + 1);
    tx[5] = f->dlc > 8 ? 8 : f->dlc;
    memcpy(tx + 6, f->data, 8);
    cs_low();
    spi_write_blocking(SPI_PORT, tx, 6 + tx[5]);
    cs_high();
    /* Read the buffer back: a frame goes out only if ID, DLC and data are
     * exactly what we meant to send (a misframed SPI write must never put a
     * foreign ID or payload on the car bus). */
    {
        uint8_t rq[2 + 13] = { I_READ, (uint8_t)(R_TXB0CTRL + 0x10 * txb + 1) }, rb[2 + 13];
        cs_low(); spi_write_read_blocking(SPI_PORT, rq, rb, (size_t)(2 + 5 + tx[5])); cs_high();
        if (memcmp(rb + 2, tx + 1, (size_t)(5 + tx[5])) != 0) { s_tx_blocked++; return false; }
    }
    mcp_bit_modify(R_CANINTF, 0x1C, 0x00);    /* stale TXnIF would read as "sent" */
    mcp_rts(txb);
    return true;
}

/* Request to send what is already in the buffer (first attempt and the
 * engine's retries after a lost arbitration). Nothing may follow on SPI until
 * the frame has left: see can_sol.c, tx_wait(). */
void mcp_rts(int txb)
{
    uint8_t rts = (uint8_t)(I_RTS | (1 << txb));
    cs_low();
    spi_write_blocking(SPI_PORT, &rts, 1);
    cs_high();
}

/* READ STATUS, validated like mcp_poll_status but without the 2 ms pause:
 * the caller schedules the next look itself. */
bool mcp_status_raw(uint8_t *st)
{
    uint8_t tx[3] = { I_READ_STAT, 0, 0 }, rx[3];
    cs_low();
    spi_write_read_blocking(SPI_PORT, tx, rx, 3);
    cs_high();
    /* Not driven (0xFF) or TXB2 bits (never used): invalid. Two different
     * valid bytes are a flag that changed between them (a frame arrived
     * during the read): the later one counts. */
    if ((rx[1] & 0xC0) || (rx[2] & 0xC0)) { s_bad_status++; return false; }
    *st = rx[2];
    return true;
}

void mcp_clear_txif(int txb)
{
    mcp_bit_modify(R_CANINTF, (uint8_t)(0x04 << txb), 0x00);
}

void mcp_get_errors(uint8_t *tec, uint8_t *rec, uint8_t *eflg)
{
    *tec  = mcp_read_reg(R_TEC);
    *rec  = mcp_read_reg(R_REC);
    *eflg = mcp_read_reg(R_EFLG);
}

/* SPI integrity while the controller transmits, without touching the bus.
 * LOOPBACK mode sends TX buffers to the receive side internally; TXCAN stays
 * recessive and the transceiver draws no dominant current. Each round loads
 * and requests a frame, then reads TXB0CTRL unguarded every ~40 us for 600 us
 * (longer than a frame) and counts 0xFF answers, then checks the frame came
 * back intact. In the car in NORMAL mode one read per transmitted frame
 * answers 0xFF (`resync`): if this test shows none, the 0xFF answers need
 * the transceiver to drive the bus (module supply / ground under the
 * dominant-bit current), not the controller's transmit logic or SPI timing.
 * Only from LISTEN (TX disabled); returns to LISTEN. false = refused. */
bool mcp_loopback_test(unsigned n, unsigned *ff_reads, unsigned *reads, unsigned *tx_fail, unsigned *rx_bad)
{
    *ff_reads = *reads = *tx_fail = *rx_bad = 0;
    if (!s_present || !mcp_alive() || mcp_get_mode() != MCP_MODE_LISTEN) return false;
    if (!mcp_set_mode(MCP_MODE_CONFIG)) return false;
    mcp_write_reg(R_RXB0CTRL, 0x64);            /* accept anything for the test */
    mcp_write_reg(R_RXB1CTRL, 0x60);
    mcp_write_reg(R_CANINTF, 0x00);
    bool ok = alive_once() && mcp_set_mode(MCP_MODE_LOOPBACK);
    for (unsigned i = 0; ok && i < n; i++) {
        can_frame_t f = { .id = 0x7DE, .ext = false, .dlc = 8,
                          .data = { 0x02, 0x01, (uint8_t)i, 0, 0, 0, 0, 0 } }, g[2];
        watchdog_update();
        if (!mcp_tx(0, &f)) { (*tx_fail)++; continue; }
        uint32_t t0 = time_us_32();
        while ((uint32_t)(time_us_32() - t0) < 600) {
            (*reads)++;
            if (read_reg_raw(R_TXB0CTRL) == 0xFF) (*ff_reads)++;
            busy_wait_us_32(20);
        }
        mcp_spi_pause(2000);
        if (mcp_tx_busy(0)) { mcp_tx_abort(0); (*tx_fail)++; }
        int got = mcp_read_pending(g);
        if (got < 1 || g[0].id != f.id || g[0].dlc != 8 || memcmp(g[0].data, f.data, 8) != 0) (*rx_bad)++;
    }
    /* back to LISTEN through CONFIG; the caller restores the filters */
    bool back = mcp_set_mode(MCP_MODE_CONFIG);
    mcp_write_reg(R_CANINTF, 0x00);
    back = mcp_set_mode(MCP_MODE_LISTEN) && back;
    return ok && back;
}

/* Bench: one SPI operation at a chosen time after the request to send.
 * op 0 none, 1 READ TXB0CTRL, 2 three clocked bytes with CS HIGH (controller not
 * selected), 3 CS low for 10 us without a clock, 4 READ STATUS, 5 READ CNF1,
 * 6 READ CANSTAT, 7 MISO sampled as it idles (CS high). */
static void probe_xfer(const uint8_t *tx, uint8_t *rx, int n, bool cs)
{
    if (cs) { gpio_put(PIN_CAN_CS, 0); busy_wait_us_32(1); }
    spi_write_read_blocking(SPI_PORT, tx, rx, (size_t)n);
    if (cs) { busy_wait_us_32(1); gpio_put(PIN_CAN_CS, 1); }
    s_last_cs_high_us = time_us_32();
}

void mcp_tx_probe(unsigned n, int op, uint32_t delay_us, uint32_t settle_us, int reps, uint32_t rep_gap_us, uint32_t id, uint8_t fill, mcp_probe_t *r)
{
    memset(r, 0, sizeof(*r));
    for (unsigned i = 0; i < n; i++) {
        watchdog_update();
        mcp_spi_pause(3000);
        uint8_t tec0 = read_reg_raw(R_TEC);
        if (tec0 > 96) {                  /* start again from zero: CONFIG entry clears the counters */
            r->skipped++;
            sleep_ms(5);
            if (!mcp_enable_tx()) return;
            mcp_spi_pause(3000);
            tec0 = read_reg_raw(R_TEC);
        }
        uint8_t tx[14] = { I_LOAD_TXB0 };
        can_frame_t f = { .id = id, .ext = false, .dlc = 8, .data = { fill, fill, fill, fill, fill, fill, fill, fill } };
        id_to_regs(f.id, false, tx + 1); tx[5] = 8; memcpy(tx + 6, f.data, 8);
        cs_low(); spi_write_blocking(SPI_PORT, tx, 14); cs_high();
        uint8_t rts = (uint8_t)(I_RTS | 1);
        cs_low(); spi_write_blocking(SPI_PORT, &rts, 1); cs_high();
        uint32_t t0 = time_us_32();
        r->n++;
        for (int k = 0; k < reps; k++) {
            while ((uint32_t)(time_us_32() - t0) < delay_us + (uint32_t)k * rep_gap_us) tight_loop_contents();
            uint8_t rx[3] = { 0, 0, 0 };
            bool ff = false, ok = false;
            switch (op) {
            case 1: { uint8_t q[3] = { I_READ, R_TXB0CTRL, 0 }; probe_xfer(q, rx, 3, true);
                      ff = rx[2] == 0xFF; ok = (rx[2] & 0x87) == 0; break; }
            case 2: { uint8_t q[3] = { I_READ, R_TXB0CTRL, 0 }; probe_xfer(q, rx, 3, false);
                      ff = rx[2] == 0xFF; ok = ff; break; }
            case 3: gpio_put(PIN_CAN_CS, 0); busy_wait_us_32(10); gpio_put(PIN_CAN_CS, 1); s_last_cs_high_us = time_us_32(); ok = true; break;
            case 4: { uint8_t q[3] = { I_READ_STAT, 0, 0 }; probe_xfer(q, rx, 3, true);
                      ff = rx[1] == 0xFF; ok = rx[1] == rx[2] && !(rx[1] & 0xC0); break; }
            case 5: { uint8_t q[3] = { I_READ, R_CNF1, 0 }; probe_xfer(q, rx, 3, true);
                      ff = rx[2] == 0xFF; ok = rx[2] == 0xC0; break; }
            case 6: { uint8_t q[3] = { I_READ, R_CANSTAT, 0 }; probe_xfer(q, rx, 3, true);
                      ff = rx[2] == 0xFF; ok = (rx[2] & 0xE0) == 0; break; }
            case 7: rx[2] = (uint8_t)gpio_get(PIN_CAN_MISO); rx[1] = (uint8_t)gpio_get(PIN_CAN_INT); ok = rx[2] != 0; break;
            default: ok = true; break;
            }
            if (ff) r->ff++; else if (ok) r->ok++; else r->other++;
            memcpy(r->last, rx, 3);
        }
        while ((uint32_t)(time_us_32() - t0) < settle_us) tight_loop_contents();
        mcp_spi_pause(100);
        uint8_t ctrl = read_reg_raw(R_TXB0CTRL);
        if (ctrl == 0xFF) { mcp_spi_pause(3000); ctrl = read_reg_raw(R_TXB0CTRL); r->late_ff++; }
        if (ctrl & TXREQ) { r->still_busy++; mcp_bit_modify(R_TXB0CTRL, TXREQ, 0); mcp_spi_pause(3000); }
        if (ctrl & 0x10) r->txerr++;
        if (ctrl & 0x20) r->mloa++;
        uint8_t tec1 = read_reg_raw(R_TEC);
        if (tec1 > tec0) { r->hits++; r->tec_up += (unsigned)(tec1 - tec0); }
        r->tec_end = tec1;
    }
}
