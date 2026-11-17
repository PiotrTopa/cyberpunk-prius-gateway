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
│   ├── avc_pers.[ch]                 3.3.0 personality: data-driven AVC-LAN rule engine (pure C, unit-tested)
│   ├── avc_early.[ch]                3.3.0 early-frame buffer (frames seen before the host connected)
│   ├── pers_store.[ch]               3.3.0 personality in the last flash sector (CRC, save on request only)
│   ├── mcp2515.[ch]                  SPI driver, acceptance filters
│   ├── can_sol.[ch]                  request/subscription engine, ISO-TP
│   ├── rs485.[ch]                    UART1 + DE, IRQ receive ring, non-blocking TX
│   ├── usb_cdc.c, usb_descriptors.c  TinyUSB CDC ("Prius Gateway", VID 2E8A PID 000A)
│   ├── commands.c                    NDJSON command dispatch, heartbeat, stats
│   ├── out.[ch]                      line output, seq counter
│   ├── led.c, ws2812.pio             on-board status LED
│   └── json_util.[ch], jsmn.h        tiny JSON helpers (jsmn, MIT)
├── test/run.sh, test_codec.c         host unit tests (codec + JSON helpers)
├── test/test_pers.c                  personality + early buffer unit tests (persistence, echo, timers, NAK retry)
├── test/pers_sim.c, pers_replay.py   personality against the accepted 2026-10-14 emulator sessions
├── test/fixtures/nav_*.hex           nav rule sets as the backend generates them
├── test/pio_sim.py                   cycle-level simulation of both PIO programs
└── tools/gwctl.py                    host CLI: monitor, whoami, raw pulses, avc/req/sub, bootsel
```

## Hardware

Pinout as built (`src/config.h`; the AVC-LAN side is as in `../gateway/docs/avclan-phy.md`, the CAN
and RS485-direction pins moved from the v2.x positions on 2026-09-20):

| Function | GPIO |
|---|---|
| AVC-LAN RX (LM339 out, 4k7 to 3V3) | GP0 |
| AVC-LAN TX (→ 2k2 → BC547 base, HIGH = dominant) | GP1 |
| MCP2515 SCK / MOSI / MISO / CS (SPI1, through level shifters) / INT | GP26 / GP27 / GP28 / GP29 / GP15 |
| RS485 DE / TX / RX (UART1, 115200) | GP10 (GP7 mirrored) / GP8 / GP9 |
| WS2812 status LED (on the Zero boards) | GP16 |

CAN: 500 kbps, 8 MHz crystal, SPI 1 MHz — the CNF register values that were
verified on this module are transcribed unchanged (`mcp2515.c`, `set_bit_timing`).
The 5 V MCP2515 module sits behind level shifters. **Its SPI port does not answer while the module
transmits a frame, and SPI traffic at that moment destroys the frame**: see "CAN transmit path" below
before touching the driver.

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
polled round-robin, one job at a time, 5 ms apart. Since 3.2.11 the controller runs in one-shot
mode: the engine repeats a request that lost arbitration (up to 30 ms), and a raw `tx` frame is one
attempt (`CAN_TX_FULL` while another frame is leaving).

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

**AVC-LAN nav personality (3.3.0, inactive unless a personality is stored and enabled):** see
"Personality" below.

**System (id 0)** — `GW_HB` gains `avc` (frames delivered), `avc_err`,
`avc_lvl`, `drop` (lines the host did not read). `GATEWAY_READY` gains
`fw`, `board`, `avc_pol`. New actions:

| Command | Effect |
|---|---|
| `{"a":"stats"}` | all counters (AVC, CAN, RS485, USB); 3.3.0: `avc.tx_pers` (frames sent by the personality), `avc.early` (frames kept for the host) |
| `{"a":"avc_raw","on":true}` | stream raw pulse widths |
| `{"a":"avc_err","on":true}` | report decode errors |
| `{"a":"avc_cfg","pol":"auto\|hi\|lo","t1":26,"t0":100,"tstart":400,"glitch":6}` | polarity / thresholds (µs) |
| `{"a":"can_cfg","stmin":5,"gap":5,"retries":1,"busoff_hold":5000,"quiet":1000,"pad":0,"txsettle":700,"txpoll":1500}` | ISO-TP and scheduler tuning; 3.2.10: pause after a bus-off (ms), probe spacing on a quiet bus (ms), flow-control padding byte; 3.2.11: SPI-quiet times around our own frame (µs) |
| `{"a":"can_txprobe","n":16,"op":1,"d":100,"i":2015,"fill":0}` | 3.2.11 bench, NORMAL only, isolated bus with one acknowledging node: n frames (id `i` decimal, 8 data bytes `fill`), each followed by ONE SPI operation `d` µs after the request to send (op 0 none, 1 READ TXB0CTRL, 2 clocks with CS high, 3 CS pulse, 4 READ STATUS, 5 READ CNF1, 7 pin levels); reports 0xFF answers and destroyed frames (`hits`) |
| `{"a":"can_looptest","n":20}` | 3.2.10, only while TX is off (LISTEN): n frames through LOOPBACK mode, counts 0xFF SPI answers during transmission; nothing reaches the bus |
| `{"a":"log_rx","on":true}` | v2.x-style `USB_RX` / `RS485_TX` log lines (off by default) |
| `{"a":"reset"}` | watchdog reboot |
| `{"a":"bootsel"}` | reboot into the UF2 bootloader |

Lines the host is not reading (port closed, or its buffer full) are dropped
rather than queued — stale events are worse than missing ones for touch
input — and counted in `drop`.

## Personality: the gateway answers the display on its own (3.3.0)

**Why.** The display (110) runs its nav (178) start-up dialogue within ~1.5 s of its roll call
(`12 01 00`; `12 01 01` at +1.02 s, identification and setup at +1.1 s, cold starts 2026-10-14).
With the gateway powered at ACC the host needs ~4 s before it can answer (2026-11-17 19:09:26:
relay 1 s, USB enumeration 2 s, host connect 1 s, `drop: 54`), so the display gives up on the nav
("check external system"). 3.3.0 keeps a **personality** in flash and answers from power-on: the
rules are loaded from flash before USB is up and AVC-LAN is initialised before CAN and RS485, so
the gateway answers from the first main-loop pass (tens of ms after power-on; polarity detection
takes ~60 ms of that).

**What it is.** A data-driven rule table (`src/avc_pers.h` has the exact binary format), not
hard-coded nav logic:

- *Match rule*: received frame (master, slave, data prefix ≤ 12 bytes, length bounds, condition on 8
  state flags) → state change + up to 16 reply frames, each with its own delay (0–10 000 ms; delay 0
  is queued at once, like the auto-reply slots, ≈0.3 ms after the frame) and up to 4 patches:
  copy a request byte (ping `12 01 20 XX` → `00 01 12 30 XX FF`) or the gateway clock's hour /
  minute / second in BCD. Flags: `STOP` (no later rule is tried), `RETRY_NAK` (a reply whose echo
  comes back NAKed is resent, at most 3 times).
- *Periodic rule*: runs while a set of state flags is set (the phase starts when they become set),
  sends its frames at each beat if another set of flags is set. A periodic rule must depend on a
  flag, so nothing is ever sent without a received frame having started it.
- *Bus asleep*: no frame from another unit for 10 s clears all flags and drops everything still
  scheduled. The gateway therefore never keeps transmitting into a sleeping bus.
- Our own echoes are never matched. When a rule answers a frame, the RAM auto-reply slots are
  skipped for that frame (no double answer from the gateway itself).
- Limits: 32 rules, 3072 bytes of rules, 16 frames per rule, 24 data bytes per frame, 32 frames
  scheduled at once. The nav set uses 21 rules / 918 bytes.

**The nav set** is built by the backend (`cyberpank-prius-gen2-computer`,
`comm/avc/personality.py`, `nav_rules()`): every reply of `nav_emulator.py`, with its delays —
roll calls, identification, setup 80/81, the setup-82 burst (6 frames incl. the three to the climate
ECU 1C6, then 3 × `58 32/56/34 E0` at 350/650/950 ms), `00 01 07`, `32 58 E0`, `6E 58 E0`, language
`B7 LL`, time, screen grant / release, button acks, 60 s ping, and the screen-58 heartbeats.
Decisions:

| Item | In firmware? | Why |
|---|---|---|
| Time reply `00 58 56 9E 00 01 01 HH MM SS FF` | yes, from the gateway clock | Asked 0.3 s after setup (`00 56 58 8E` at +1.42 s) and every 5 s on the nav screen: always before the host can be there. The gateway has no wall clock at power-on, so the clock counts from 00:00:00 at power-on until the host sets it (`op:"clock"`, sent by the backend at connect and every 10 min). The real nav did exactly this before its GPS fix (2026-10-14: `00 01 01 00 00 17`), and the display accepted it. One owner for the reply means no hand-over race. |
| Screen request `00 12 58 42 02 01` → grant + `1FF 58 31 F1 02 00` | yes | With the nav screen as the last screen, the display asks for it ~4.2 s after the roll call (`run1_nav`, real nav), i.e. just when the host connects (~4 s); in the 2026-11-17 late start it left screen 58 two seconds later. Too close to leave to the host. |
| 5 s heartbeats `58 31 F1 02 00` / `58 01 DB …` | yes (periodic rule) | Only while screen 58 is shown (flags set by the grant, by `12 01 60 58` after a grant, cleared by `12 01 60 XX`, the release and the roll call); first beat 1 s after the first grant, as `nav_emu.py`. In firmware so they start without the host and nothing has to be handed over. |
| Live announce `178->1FF 01 12 13 58 24 85` after a backend restart | no, host | Needs a judgement over seconds of traffic ("display does not talk to 178"); with the personality answering from power-on it is only a fallback. |
| Climate remote presses, touch / button decoding | no, host | Not part of the dialogue. |

**No double answers (contract).** A received frame that a rule answered is delivered to the host
with `"au":1`; the echo of a frame the personality sent carries `"au":1` too. The host answers only
frames without `au`, does no NAK retry for `au` echoes, and does not run its own heartbeats once a
grant came back with `au`. Requests the personality has no rule for arrive untagged and are answered
by the host as before.

**Early-frame buffer.** While no host has the port open (DTR), every received frame is kept with its
gateway-uptime timestamp `ts` and its `echo` / `au` flags: the first 64 frames (the start-up
dialogue) plus a ring of the newest 64 (`lost` counts frames overwritten in the ring). `{"id":2,"d":{"a":"early"}}`
delivers them as `{"id":2,"ts":T,"d":{"q":{frame}}}` (no `seq`, so live consumers ignore them) and
ends with `{"id":2,"d":{"early":{"n":N,"lost":L,"now":ms,"done":true}}}`; the buffer is then empty.
Not asking leaves the output exactly as before. `ts` and `now` use the same millisecond clock as the
live frames, so the first `12 01 00` tells when the display's roll call happened after power-on.

**Persistence.** One 4 KB sector at the end of the flash (`PICO_FLASH_SIZE_BYTES − 4096`; the
firmware image is ~110 KB, a UF2 update does not touch it). Image: magic `AVP1`, format 1, enable
flag, ACK address, rule count, body length, CRC-32 of the body, CRC-32 of the header, then each rule
as (u16 length, blob). Loaded at boot by a plain memory-mapped read; any bad magic, CRC, length or
rule → empty table and `pers_flash:"corrupt"` (an erased sector → `"blank"`): 3.2.11 behaviour. With
a valid image and the enable flag set, the stored ACK address (178) is applied at boot as well.
Written **only** on `op:"save"`, and not at all when the sector already holds the same bytes
(`pers_save:"same"`). The erase/program (~45 ms typical, datasheet worst case ~400 ms) runs through
`flash_safe_execute()` with interrupts off (one core is used; core 1 is never started). It starts
only when the AVC-LAN has been free of pulses for 2 ms, no frame is being received or sent, our TX
queue and the PIO RX FIFO are empty, checked again with interrupts already off; otherwise it waits up
to 2 s and answers `pers_save:"busy"`. A frame that starts during the erase is lost and not
acknowledged by us (the display repeats unacknowledged frames); the receiver is resynchronised
afterwards. Save when the car is off or at least not during the start-up dialogue.

**Commands (id 2)** — all new, all optional:

| Command | Reply |
|---|---|
| `{"a":"pers"}` | `{"pers":{"fmt":1,"on","active","n","bytes","crc","ack","state","clock","flash":"loaded\|blank\|corrupt","stored":{"crc","n","on","ack"}\|null,"matches","tx","retry","pend_full","beats","idle","early","cap":{…}}}` (`crc` = zlib CRC-32 over the rules as (u16 BE length, blob): the host computes the same) |
| `{"a":"pers","op":"list"}` (or `"i":k`) | one `{"pr":k,"hits":N,"r":"HEX"}` per rule, then `{"pers_end":n,"crc":…}` |
| `{"a":"pers","op":"set","i":k,"r":"HEX"}` | replace rule k (`k == n` appends): `{"pers_set":k,"ok":true,"n":n}` or `"ok":false,"err":code` (validation: see `avc_pers.h`) |
| `{"a":"pers","op":"clear"}` | empty RAM table (status) |
| `{"a":"pers","op":"enable","on":true\|false}` | run / stop the table in RAM (status); stopping also drops scheduled frames |
| `{"a":"pers","op":"save"}` | store rules + enable flag + the **current** `avc_cfg` ACK address: `{"pers_save":"ok\|same\|busy\|verify\|too_big","crc","n","on","ack","ms"}` |
| `{"a":"pers","op":"clock","s":0..86399}` | set the gateway clock (seconds of the day, RAM only): `{"pers_clock":s}` |
| `{"a":"early"}` | early-frame buffer, see above |

`GATEWAY_READY` gains `pers` (rule count), `pers_on`, `pers_flash`, `early` (frames waiting).
On a 3.2.x gateway the `pers`/`early` commands are rejected with `BAD_AVC_HEADER` and nothing is
sent on the bus; the backend asks `whoami` first and only uses them from 3.3.0 on.

**Safety.** The personality transmits only frames that are written in its rules, only in answer to
received frames (or from a periodic rule that a received frame enabled, while the bus is awake).
With no stored personality (blank / corrupt sector, or enable flag off) 3.3.0 sends exactly what
3.2.11 sends. The RX interrupt and the ACK path are unchanged; matching runs in the main loop where
the auto-reply slots ran (a few µs per frame for the 21 nav rules).

**Host tests** (`./test/run.sh`): `test_pers` (validation, append/replace, flash image round trip,
flipped bits / blank / zero / truncated sector → empty, CRC-32 check value, echo patch, delays and
a full TX queue, flags + periodic rule + bus-idle reset, NAK retry, clock BCD, early ring);
`pers_replay.py` feeds the display's frames of `emu11_cold_lang02`, `emu10_cold_english` and
`emu8_release_ack` (2026-10-14, accepted by the real display) into the engine and requires the
same replies as the emulator sent, byte for byte (clock bytes masked): 66/66, 146/146 and 400/400
frames identical; immediate and scheduled replies within −4…+0.4 ms of the recorded ones (ours
are earlier: no USB round trip); heartbeat intervals within 20 ms of the emulator's (its timer
jitters). Where the emulator of that day did not send a reply yet (emu10: B7 to
`32 58 F0 … 02`; emu8: release broadcast and soft-button ack), our extra replies are excluded.
Not covered on the host: the PIO/USB glue in `avclan.c` (echo/`au` tagging, early-buffer delivery)
and the flash write itself; see the checklist below.

### Flash and verify on the car (3.3.0)

**Done 2026-11-17 21:45 CET** (car off): flashed with `tools/car_flash.sh` (run as root on the phone;
edit the `UF2=` path), the backend wrote 21 rules and saved in 39 ms, and after a gateway power
cycle it reported `verified (21 rules, crc 5B267644, flash loaded)` without writing. Two things the
script handles that the plain procedure does not:

* **The phone's USB host controller dies when the gateway enters BOOTSEL** (`xHCI host controller
  not responding, assume dead`, 5 s after the disconnect, twice out of two on 2026-11-17; not seen
  on 2026-11-16). Everything on USB disappears, the powerbox included. Recovery without a reboot:
  `echo a600000.usb > /sys/bus/platform/drivers/dwc3/unbind`, then `bind`; the RP2 drive is there
  afterwards.
* **The gateway's power needs a holder for the whole procedure** (`satellite_power_hold
  {"name":"flash","on":true}`): with the key off the backend switches relay ch3 off 10 s after the
  last holder is gone, and its holders are lost when it restarts.

The start with the display (step 4 below) is still open.


1. Build: `PICO_BOARD=waveshare_rp2040_zero ./build.sh` →
   `build-waveshare_rp2040_zero/prius_gateway.uf2` (the car's board is the RP2040-Zero).
2. Flash as usual (backend stopped / maintenance window, `tools/gwctl.py bootsel`, copy the UF2).
   The sector is blank after the first flash: the gateway behaves as 3.2.11 until the backend
   installs the personality.
3. Start the backend with the new nav emulator. Its log must show `gateway 3.3.0`, then
   `gateway personality differs … writing 21 rules + save`, `gateway personality save: ok (… ms)`,
   `gateway personality verified (21 rules, crc 5B267644, …)` (crc for English `B7 02`, new time
   format). At the next connect only `verified` (no write). `{"id":2,"d":{"a":"pers"}}` by hand:
   `"active":true`, `"flash":"loaded"`, `stored.crc` = `crc`, `stored.ack:"178"`.
4. Next cold start (key on with the gateway powered by ACC, not by the entry wake-lock):
   - backend log line `early buffer: N frames, … roll call at T ms`: T is the display's roll call in
     gateway uptime (unknown so far; expected well under 4000);
   - the early frames show `12 01 00` with `"au":1` and the echo of `00 01 12 10 58 24 85` with
     `"au":1`, the setup requests `00 12 01 02 17 80/81`, `… 17 82` and `00 56 58 8E` with `"au":1`,
     the burst echoes without `nak`;
   - `stats`: `tx_pers` > 0, `acks` > 0; `pers.matches` > 10;
   - the display: no "check external system"; the nav screen (58) comes up when it was the last one;
     time on the nav screen 00:00:xx until the backend has connected, then the phone's time;
   - with the backend connected: no AVC frame sent by the backend for an `au` request
     (`nav_emulator` `tx` counter stays at 0 during the start).
5. If the display misbehaves: `{"id":2,"d":{"a":"pers","op":"enable","on":false}}` (RAM) restores
   3.2.11 behaviour at once, `{"a":"pers","op":"clear"}` + `{"a":"pers","op":"save"}` removes it
   from flash. The backend reinstalls it at its next connect unless it runs with
   `--no-nav-personality` (then it only switches it off in RAM for its session).

## CAN transmit path: root cause (2026-11-17) and firmware 3.2.11

**Cause of the transmit errors and bus-offs: the firmware talked to the MCP2515 over SPI while the
MCP2515 was transmitting.** All 3.x firmware polled `TXBnCTRL` right after the request to send. On
this module (SPI through level shifters) the SPI port stops working while the transceiver drives a
dominant-heavy frame, and one SPI transaction in that window destroys the frame on the wire. Every
OBD/UDS request is such a frame (`02 21 C3 00 00 00 00 00`). The 2026-11-16 conclusion "hardware
fault of the transmit path" is withdrawn: with the firmware keeping off the SPI bus the same module,
wiring and bit timing transmit without a single error.

Measured in the car on 2026-11-17, ignition off, two nodes on the powertrain CAN: the gateway and the
panda (SAFETY_NOOUTPUT = acknowledges, or ALLOUTPUT = also answers and replays broadcast frames; back
in SAFETY_SILENT afterwards). Tools and plans: `tools/can_bench/`; logs: `../captures/2026-11-17/`.

1. Frames sent with no SPI traffic while they are on the wire (raw `tx`, fw 3.2.10): 2000 of 2000
   received by the panda, TEC 0, `tec_up` 0. The same firmware polling: `tec_up` 6022 for 1000
   requests, 25 bus-offs in 10 s. Polling at an SPI clock of 500, 250 or 100 kHz: bus-offs all the
   same, so a slower clock is no remedy. (At 100 kHz the raw frames were not clean either: 221 0xFF
   answers and about 40 errors in 500 frames; not examined, the clock stays at 1 MHz.)
2. `can_txprobe` (ONE SPI operation at a set time after the request to send, 16 frames per point,
   8 data bytes of `00`, frame on the wire from about 0 to 250 µs):

   | Operation at | 0–40 µs | 60 µs | 80–180 µs | 220 µs | 240–400 µs | 600 µs and later |
   |---|---|---|---|---|---|---|
   | READ TXB0CTRL answer | valid | 0xFF 9/16 | 0xFF 16/16 | 0xFF | 0xFF | valid |
   | frames destroyed (TXERR, TEC +8) | 0 | 0 | 16/16 | 10/16 | 0 | 0 |

   READ STATUS and READ CNF1 behave the same. Clocking three bytes with CS high, a CS pulse without a
   clock, or no SPI at all: 0 frames destroyed. Data bytes `FF` (few dominant bits): the port answers
   during the frame except at its very end (220 µs) and nothing is destroyed; `55`: dead from 100 µs. Identifier 0x000 with
   `00` data: dead from 50 µs. So the port dies after about 40–50 µs of mostly dominant bits and
   comes back 150–350 µs after the frame; a transaction that needs the controller in that time kills
   the frame. In LOOPBACK (transceiver idle) there is no dead time (`can_looptest`).
3. Nobody acknowledges (ignition off, panda silent), fw 3.2.10: the controller repeats the frame
   without a gap (69 927 frames in 12 s), the SPI port never comes back, the firmware cannot abort
   and reports the controller dead (`CAN_NOT_ALIVE`, `CAN_REINIT ... ok:false`: the re-initialisation
   with SPI RESET fails too).
   This is the "module loses power/SPI, chip dropping out with the car off" of 2026-11-06: no loose
   wire is needed to explain it.
4. History: the 3.0.0 drive of 2026-10-07 already answered 9 % of the requests, the one-shot build
   of 2026-11-06 53 of 1786 (read then as lost arbitration). The defect came with the 3.x engine,
   which looks at the controller within 100 µs of the request to send; it is not a recent wiring
   change. Bit timing is not involved: frame period of the unacknowledged repetition 274.9 µs for
   137 bit times = 2.007 µs per bit, REC 0, and CNF1–3 are unchanged in 3.2.11.

What is still a property of the hardware: a healthy MCP2515 can be read while it transmits. Why this
one cannot (supply or ground of the module under the dominant-bit current, or the level shifter
supply) was not measured; the firmware no longer depends on it.

Firmware 3.2.11:

* **No SPI between the request to send and the end of the frame.** Completion comes on the INT pin
  (`TX0IE`); 700 µs after INT falls (`txsettle`) one READ STATUS confirms `TX0IF`. The 1 Hz
  supervision, `can_diag`, filter updates after `sub`/`unsub` and raw `tx` wait while a frame of
  ours may be on the wire (`can_sol_tx_in_flight`).
* **One-shot mode** (`CANCTRL.OSM`, verified by the supervision like the bit timing): the controller
  makes one attempt. No INT within 1.5 ms (`txpoll`): READ STATUS; `TXREQ` clear without `TX0IF` means
  the attempt was lost (arbitration, error, no acknowledge) and the engine requests it again, for up
  to 30 ms (2 ms on a quiet bus). An unacknowledged frame can no longer repeat without end.
* `can_diag` gains `tx_retry` (requests to send repeated) and `poll_bad` (looks answered 0xFF).
* Host simulation (`./test/run_can_sim.sh`) now models the measured module: 3.2.10 loses 756
  attempts for 992 frames sent and goes bus-off 19 times in 300 s there, 3.2.11 loses none, also
  with 40 % arbitration losses.

Same test plan on both builds, same evening (`tools/can_bench/plan6.py`, 12 s per phase, 4
single-frame subscriptions at 50 ms, defaults otherwise):

| Phase | 3.2.10 | 3.2.11 |
|---|---|---|
| A nobody acknowledges | 69 927 frames, controller reported dead, 4 re-inits | 49 frames, TEC 128, `CAN_BUS_QUIET`, controller alive |
| B panda acknowledges | 100 requests, `tec_up` 616, 3 bus-offs | 418 requests, `tec_up` 0, 0 bus-offs |
| C panda answers | 41 answered, `tec_up` 555, 3 bus-offs | 1195 of 1196 answered, `tec_up` 0 |
| D + 1400 frames/s in bursts | 38 answered, `tec_up` 479, 3 bus-offs | 1204 of 1204, `tec_up` 0, 7 arbitration retries |
| E + paced broadcast replay | 40 answered, `tec_up` 326, 3 bus-offs | 1204 of 1204, `tec_up` 0, 1 retry |
| F + ISO-TP (38-byte answers) | 34 answered, `tec_up` 517, 3 bus-offs | 829 of 829, 274 multi-frame, `isotp_err` 0 |
| G ISO-TP only | 21 answered, `tec_up` 494, 3 bus-offs | 302 of 302, `isotp_err` 0 |
| H 500 raw frames, no polling | 500 received, `tec_up` 0 | 500 received, `tec_up` 0 |

(3.2.10 pauses 5 s after each bus-off, hence its low request counts.) The build left on the car
repeated phases A–H with the same result (`plan7.py`, log `08_final_fw3.2.11.log`: 5181 requests,
`tec_up` 0, 0 bus-offs, 573 multi-frame answers, `isotp_err` 0), loopback test and 2000-read SPI
test clean.

First drive with 3.2.11 must show in `can_diag`: `tec` 0–7 and `eflg` 00 throughout, `busoff` 0,
`tec_up` near 0 (a few times 8 per hour at most), `resync` and `poll_bad` near 0, `tx_retry` growing
slowly (lost arbitration on the busy bus, harmless), `isotp_err` near 0, answers for every poll. At
key-off: `CAN_BUS_QUIET`, no `CAN_NOT_ALIVE`.

## CAN transmit path: findings of 2026-11-16 and firmware 3.2.10

> Superseded in part by the section above: points 1 and 2 below (one trigger, "software cannot
> produce it", module hardware) were wrong about the cause. The trigger is the firmware's own SPI
> traffic during the transmission. Point 3 (ISO-TP) and the 3.2.10 changes stand.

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

3.2.10 was flashed on 2026-11-16 23:47 CET and replaced by 3.2.11 on 2026-11-17.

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
* **MCP2515 rule**: nothing touches SPI while `can_sol_tx_in_flight()` is true. New code that reads
  or writes the controller from the main loop has to check it.
* Stack is 4 KB (SCRATCH_Y); every large line buffer is static and only
  touched from the main loop.
