# Gateway v3 — RP2350 (C, pico-sdk)

From-scratch rewrite of the AVC-LAN / CAN / RS485 gateway for the
**Waveshare RP2350-Zero** (same pinout as the RP2040-Zero the v2.x MicroPython
firmware ran on; the RP2040 build is kept as a fallback target).

Design goals, in order:

1. **AVC-LAN frames reach the host the instant they end.** The PIO measures
   every dominant pulse and pushes it the moment the pulse ends; a per-bit
   decoder running in the PIO interrupt finishes the frame on its **last ACK
   slot** and hands it to the main loop, which writes the NDJSON line to USB
   and flushes it. No bus-silence timeout, no burst aggregation (`cnt` is
   gone), no GC pauses, nothing in the loop ever blocks. Bench figure from the
   cycle simulation: last-bit edge → word in the CPU ≈ 1.75 µs; end-to-end to
   the host is dominated by the USB poll (≤ 1 ms).
2. **CAN is solicited-only.** The controller sits in listen-only mode until a
   request or subscription needs it, hardware acceptance filters admit only
   the response ids of live queries, and a small non-blocking engine runs one
   request at a time with an inter-request gap. Passive CAN streaming is gone
   (that job now belongs to the panda).
3. **Same wire protocol.** The NDJSON envelope, device ids, `req`/`sub`/
   `unsub`/`subs`/`mode`/`tx` actions, `GATEWAY_READY`, `GW_HB`, `IDENT`,
   satellite tunnelling and error codes are unchanged, so the backend and the
   satellite tools keep working. Additions are listed below.

```
gateway-rp2350/
├── CMakeLists.txt, build.sh          build (Ninja, pico-sdk 2.2.0)
├── src/
│   ├── avclan.pio                    RX pulse-width capture, TX bit generator
│   ├── avclan_codec.[ch]             IEBus bit-stream decoder/encoder (pure C, unit-tested)
│   ├── avclan.[ch]                   PIO/IRQ/DMA glue, polarity detection, echo tagging
│   ├── mcp2515.[ch]                  SPI driver, acceptance filters
│   ├── can_sol.[ch]                  request/subscription engine, ISO-TP
│   ├── rs485.[ch]                    UART1 + DE, IRQ receive ring, non-blocking TX
│   ├── usb_cdc.c, usb_descriptors.c  TinyUSB CDC ("Prius Gateway", VID 2E8A PID 000A)
│   ├── commands.c                    NDJSON command dispatch, heartbeat, stats
│   ├── out.[ch]                      line output, seq counter
│   ├── led.c, ws2812.pio             on-board status LED
│   └── json_util.[ch], jsmn.h        tiny JSON helpers (jsmn, MIT)
├── test/run.sh, test_codec.c         host unit tests (codec + JSON helpers)
├── test/pio_sim.py                   cycle-level simulation of both PIO programs
└── tools/gwctl.py                    host CLI: monitor, whoami, raw pulses, avc/req/sub, bootsel
```

## Hardware

Pinout is identical to v2.x (see `../gateway/docs/wiring.md` and
`../gateway/docs/avclan-phy.md`):

| Function | GPIO |
|---|---|
| AVC-LAN RX (LM339 out, 4k7 to 3V3) | GP0 |
| AVC-LAN TX (→ 2k2 → BC547 base, HIGH = dominant) | GP1 |
| MCP2515 SCK / MOSI / MISO / CS / INT | GP2 / GP3 / GP4 / GP5 / GP6 |
| RS485 DE / TX / RX (UART1, 115200) | GP7 / GP8 / GP9 |
| WS2812 status LED (on the Zero boards) | GP16 |

CAN: 500 kbps, 8 MHz crystal, SPI 4 MHz — the CNF register values that were
verified on this module are transcribed unchanged (`mcp2515.c`, `set_bit_timing`).
Remember the 5 V MCP2515 module needs the MISO divider.

**PHY as built (2026-10-14):** 10 kΩ inputs, 220 kΩ from 5 V into IN− (pin 6), no feedback, car
white (Data+) on the left/T pin → `pol hi`. See `../gateway/docs/avclan-phy.md`.

**RX polarity is detected at boot**: GP0 is sampled for ~60 ms and the
majority level is taken as idle; the opposite is dominant. With the LM339
front end from the PHY doc that yields idle-high/dominant-low, and the GPIO
input inverter is switched on so the PIO always sees dominant = high. The
result is reported as `avc_pol` in `GATEWAY_READY` (`"lo"` = dominant pulls
GP0 low) and can be forced with `avc_cfg`.

### Status LED

| Colour | Meaning |
|---|---|
| green breathing | idle, host port open |
| blue breathing | idle, no host |
| red breathing | MCP2515 did not initialise |
| cyan flash | AVC-LAN frame delivered |
| amber flash | CAN request/response |
| violet flash | RS485 traffic |

## Build & flash

Toolchain is expected under `~/.pico-sdk/` (installed 2026-09-16: ARM GCC
14.2.Rel1, pico-sdk 2.2.0, cmake+ninja in a venv) or on `$PATH`/`$PICO_SDK_PATH`.

```bash
./build.sh                                    # → build-waveshare_rp2350_zero/prius_gateway.uf2
PICO_BOARD=waveshare_rp2040_zero ./build.sh   # RP2040-Zero fallback
./test/run.sh                                 # host unit tests
./test/run_can_sim.sh                         # CAN engine against a simulated MCP2515 / ECUs
python3 test/pio_sim.py                       # PIO timing simulation (needs a build)
```

Flash: hold BOOT while plugging in (or `tools/gwctl.py bootsel` on a running
v3 gateway — no need to reach the board in the dash), then copy the `.uf2`
to the mounted `RP2350` drive.

In the car the backend owns the port; use the maintenance-window procedure
from `../satellites/README.md` before running `gwctl.py`.

## First power-up in the car (bring-up checklist)

The v2.x receiver sampled bits at a point that does not match the IEBus bit
shape and never consumed ACK slots, and its transmitter emitted 20 µs
dominant pulses for both bit values. v3 implements the IEBus frame exactly
(broadcast bit, parity, ACK slots, 166/20/32 µs timing), so **the decoded
frames may differ from what v2.x reported for the same traffic** — notably
control values, and possibly byte alignment in frames the old decoder
accepted by chance. Host-side pattern matching that was fitted to v2.x
output (`avc_decoder.py`, `avc_state.py`) must be re-validated against a
fresh capture. Procedure:

1. `gwctl.py monitor --hb` — expect `GATEWAY_READY` with `"avc_pol"`, then
   `GW_HB` every second with `avc_lvl` (raw GP0 level; must be 1 when idle
   with the PHY doc wiring) and `avc` (frame counter) climbing when the car
   is awake.
2. If frames are not decoding: `gwctl.py raw --seconds 5 --csv pulses.csv`
   streams every dominant width (positive, µs) and gap (negative). A healthy
   bus shows clusters at ≈20, ≈32 and ≈166 µs. Retune with
   `{"id":0,"d":{"a":"avc_cfg","t1":26,"t0":100,"glitch":6}}` if the
   comparator shifts the widths; `{"a":"avc_err","on":true}` reports every
   parity/length failure with the field it died in.
3. Compare a minute of `id:2` lines with a v2.x recording
   (`cyberpank-prius-gen2-computer/assets/data/avc_lan_messages.ndjson`) and
   refit the host decoders where they differ.
4. TX: `gwctl.py avc 110 440 F 00 5E 29 60 01` (beep). The frame comes back
   on RX tagged `"echo":1`; `"nak":1` on it means no slave acknowledged.

## Protocol: what changed

Everything in `../PROTOCOL.md` and `../gateway/docs/protocol.md` still applies.
Differences and additions:

**AVC-LAN (id 2) frames** — emitted immediately, one line per frame.
`cnt` is no longer present (nothing is aggregated). New optional members:
`"b":1` broadcast frame, `"nak":1` individual frame with an unacknowledged
slot, `"echo":1` the frame is our own transmission seen back on the bus.
TX accepts an optional `"b":true` (default: broadcast when `s` is `FFF`).

**CAN (id 1)** — no passive frames. `req` timeout errors now carry the
expected response id: `{"a":"resp","err":"TIMEOUT","i":"0x7EA","req":"0x7E2"}`.
Subscription timeouts stay silent (counted in `subs`, which now includes
`ok`/`to`/`isotp`). ISO-TP flow control asks for STmin 5 ms, BS 0
(`can_cfg`). A one-shot request queue holds 8 entries; subscriptions are
polled round-robin, one job at a time, 5 ms apart.

Opt-in pass-through (3.1.0, off by default — nothing changes unless sent):
`{"id":1,"d":{"a":"sniff","on":true,"chg":false,"ids":["0x3C8"]}}` drops
subscriptions/queued requests, forces listen-only, accepts every id (or only
`ids`, max 32) and streams each frame as
`{"id":1,"ts":ms,"d":{"a":"sniff","t":µs,"i":"0x3C8","x":"0011…"}}`
(`"e":true` for extended ids). `chg:true` emits a standard-id frame only when
its payload changed. `req`/`sub`/`tx` answer `CAN_SNIFF_ACTIVE` while it is
on; `{"a":"sniff","on":false}` restores the normal filters. While on,
`can_diag` is followed by `{"can_sniff":{"rx","out","ovr"}}`.

**AVC-LAN nav emulation helpers (3.2.0, both off by default):**

- `{"id":0,"d":{"a":"avc_cfg","ack":"178"}}` — stretch every ACK slot of individual frames addressed
  to that slave (`"000"` = off). Done in the RX interrupt: 6 µs into the slot GP1 is driven dominant
  until 30 µs, so the master sees a '0' (ACK). Without it the display's unicasts to the emulated nav
  die at the address field (2026-10-14: 464 aborted headers in 40 s). Counted in `stats.avc.acks`.
- `{"id":2,"d":{"a":"auto","slot":0,"on":true,"m":"110","s":"FFF","d":["12","01","00"],
  "tx":{"m":"178","s":"110","c":15,"d":[…]}}}` — auto-reply table (4 slots): when a received frame
  matches master/slave/data prefix, the reply is queued from the main loop and leaves ≈0.3 ms after
  the frame (the real nav answers the roll call in 0.5 ms; a host round trip is ≈2.5 ms and collides
  with the climate ECU). `{"a":"auto","slot":0,"on":false}` clears, `{"a":"auto"}` lists hits.
  `tools/nav_emu.py --fw-auto --fw-ack` uses both.

**System (id 0)** — `GW_HB` gains `avc` (frames delivered), `avc_err`,
`avc_lvl`, `drop` (lines the host did not read). `GATEWAY_READY` gains
`fw`, `board`, `avc_pol`. New actions:

| Command | Effect |
|---|---|
| `{"a":"stats"}` | all counters (AVC, CAN, RS485, USB) |
| `{"a":"avc_raw","on":true}` | stream raw pulse widths |
| `{"a":"avc_err","on":true}` | report decode errors |
| `{"a":"avc_cfg","pol":"auto\|hi\|lo","t1":26,"t0":100,"tstart":400,"glitch":6}` | polarity / thresholds (µs) |
| `{"a":"can_cfg","stmin":5,"gap":5,"retries":1,"busoff_hold":5000,"quiet":1000,"pad":0}` | ISO-TP and scheduler tuning; 3.2.10: pause after a bus-off (ms), probe spacing on a quiet bus (ms), flow-control padding byte |
| `{"a":"can_looptest","n":20}` | 3.2.10, only while TX is off (LISTEN): n frames through LOOPBACK mode, counts 0xFF SPI answers during transmission; nothing reaches the bus |
| `{"a":"log_rx","on":true}` | v2.x-style `USB_RX` / `RS485_TX` log lines (off by default) |
| `{"a":"reset"}` | watchdog reboot |
| `{"a":"bootsel"}` | reboot into the UF2 bootloader |

Lines the host is not reading (port closed, or its buffer full) are dropped
rather than queued — stale events are worse than missing ones for touch
input — and counted in `drop`.

## CAN transmit path: findings of 2026-11-16 and firmware 3.2.10

State on the car with 3.2.9 (trip logs of 2026-11-13 and 2026-11-16, 63 min, `can_diag` every 5 s):

| Observation | Value |
|---|---|
| requests / frames transmitted | 6.5 requests/s + about 2.2 flow controls/s |
| TEC | sawtooth 0 → 255, a bus-off about every 15 s (56 in 855 s); `CAN_REINIT BUSOFF` twice in 9 trips, because TXBO was sampled once a second and the controller leaves bus-off by itself after 3 ms |
| transmit attempts hit by an error | 19–35 % (from the TEC slope: +8 per error, −1 per frame) |
| REC | 0 (peaks only together with a bus-off): every frame of the car is received cleanly |
| `resync` (SPI answer 0xFF) | 1.1 per transmitted frame, on every drive |
| `tx_to`, `mloa`, `berr`, `txerr`, `tx_blocked` | 0 |
| single-frame requests without an answer | 0.1 % |
| `isotp_err` | 8–12 % of requests (20–30 % of the multi-frame ones); after the retry 89–100 % of the polls deliver |

What follows from it:

1. **The two symptoms have one trigger: the module's own transmission.** The bus is clean for the
   controller as a receiver (REC 0 at about 1650 frames/s), and it answers 0xFF on SPI exactly once
   per frame it sends. Bit timing (8 MHz, CNF 0xC0/0xD8/0x01: 8 TQ, sample point 75 %, 500 kbit/s)
   would hurt reception too, and it does not. A TEC that passes 128 and reaches bus-off needs bit
   errors on our own frames: acknowledge errors stop counting at error-passive. The panda is in
   SAFETY_SILENT and never transmits; the gateway is the only node polling.
2. **Software cannot produce a bit error on the wire or an 0xFF answer during a transmission**; both
   point at the module while its transceiver drives dominant bits (supply or ground of the MCP2515
   board under the transceiver's ~60 mA, a marginal 3.3 V SPI level against a 5 V controller, or the
   transceiver itself). The same module browned out on 2026-11-06 ("controller dead / in CONFIG").
   `can_looptest` (3.2.10) separates the cases without touching the bus: in LOOPBACK the controller
   transmits internally and the transceiver stays recessive; `ff_reads` 0 there, against one per
   frame in NORMAL, puts the cause on the transceiver current path.
3. **The lost multi-frame answers were firmware.** After the flow control frame 3.2.9 went straight
   to reading the receive buffers. The RX STATUS answer during the 0xFF window reads as "both buffers
   full", and READ RX BUFFER releases a buffer whatever the host received; a consecutive frame was
   dropped or a stale buffer handed to the ISO-TP engine, which retried. `test/can_sim.c` reproduces
   it: with the 0xFF window lasting 1–2.5 ms after the frame (bench 2026-11-06: "until the bus idles
   for about 2 ms") 3.2.9 shows `isotp_err` 6–11 % of requests and resp/req 0.89–0.94 (car: 8–12 %,
   0.88); 3.2.10 shows none.
4. `CNF1` 0xC0 sets SJW = 4 TQ with PHSEG2 = 2 TQ. The datasheet asks for PHSEG2 > SJW. Reception is
   clean with it, so it is not changed here; a change (0x00, SJW 1 TQ, same bit rate and sample
   point) is a bench item with the panda listening.

Firmware 3.2.10 (built, host-tested, **not flashed**):

* Flow control: the engine waits for the frame to leave (`ENG_FC_SENDING`, guarded `TXREQ` reads)
  before it touches the receive buffers; `fc_to` counts a flow control that did not go out in 30 ms.
* Receive: `mcp_poll_status` (READ STATUS with the repeated byte; invalid answer → nothing is read),
  `mcp_read_pending` reads a buffer with a plain READ, checks the bytes and only then clears `RXnIF`;
  both buffers come from one status snapshot in arrival order. Counters `badst`, `garbled`, `rxovr`.
* Filters: every response id matches RXB0, which rolls over into RXB1 (3.2.9 put the third id,
  0x7EB, on RXB1 alone: one buffer of depth).
* NORMAL only with verified bit timing: `mcp_enable_tx` rewrites and reads back CNF1–3 in CONFIG, and
  `mcp_set_filters` returns to NORMAL only if they still verify (else LISTEN).
* Bus-off: the TEC is read after every job; a fall the firmware did not cause is a bus-off recovery
  → `CAN_BUSOFF` line, `busoff` counter, no requests for `busoff_hold` (5 s). `tec_up` sums the TEC
  increases (8 per transmit error).
* Quiet bus: three requests in a row that never left the buffer (nobody acknowledges: ignition off)
  → `CAN_BUS_QUIET`, one probe per second with a 5 ms window instead of 30 ms. Simulation: 596
  unacknowledged frames a minute instead of 7552.
* `can_diag` gains `busoff, tec_up, rxovr, garbled, badst, fc_to, quiet`.

Host tests: `./test/run_can_sim.sh` (compiles `can_sol.c` + `mcp2515.c` unmodified against a model of
the MCP2515, the ECUs and the 0xFF window; also against the 3.2.9 sources from git).

Flash only on the owner's word, by the procedure above (`gwctl.py bootsel`, copy the UF2). First run
in the car: `{"a":"can_looptest","n":50}` before the backend enables TX, then a drive; `can_diag`
must show `isotp_err` near 0 with `resync` still about 1 per frame (the module is unchanged), and
`busoff`/`tec_up` give the transmit error rate directly.

## Internals worth knowing

* **RX PIO** (4 MHz, 0.5 µs resolution): one word per edge; dominant words
  have bit 31 clear, gap words are the inverted gap count. Debounced ~1 µs.
  The µs conversion constants were calibrated against the simulator
  (`RX_DOM_TO_US`, `RX_GAP_TO_US`).
* **Decoder** (`avclan_codec.c`): symbols GLITCH < 6 µs < ONE < 26 µs < ZERO
  < 100 µs < START < 400 µs < STUCK. A start bit always resynchronises; a
  parity error drops the frame; a frame with no pulse for 600 µs is
  abandoned by the main loop.
* **TX PIO** (1 MHz): DMA-fed, exact 166/19 · 20/19 · 32/7 µs; waits for
  250 µs of bus silence before starting; up to 8 frames queued. ACK slots are
  sent as '1' and left for the slave to stretch.
* **Loop order**: AVC frames out → USB task/commands → CAN engine → RS485 →
  heartbeat/LED. Watchdog 8 s.
* Stack is 4 KB (SCRATCH_Y); every large line buffer is static and only
  touched from the main loop.
