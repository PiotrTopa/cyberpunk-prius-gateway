# 2026-11-17 — gateway CAN transmit errors: root cause and fix (car, ignition off)

Night session 01:27–02:30 CET in the car, key off, powertrain CAN asleep (0 frames in every 1.5 s
pre-check). Two nodes awake behind relay ch3: the gateway (RP2040-Zero + MCP2515 module, SPI through
level shifters) and the panda. The panda was taken out of SAFETY_SILENT for the tests only
(19 = NOOUTPUT: acknowledges; 17 = ALLOUTPUT: also transmits) and is back in SAFETY_SILENT (read back
from its health record at the end of every run; the backend sets it again on connect).

Frames put on the bus: OBD requests `0x7DF 02 01 0C/0D/05/04`, hybrid-ECU requests `0x7E2 02 21 C3/CF`
and flow controls from the gateway; from the panda the matching answers (`0x7E8`, `0x7EA`) and a
replay of broadcast frames taken from the trip logs (0x023, 0x03B, 0x0B3, 0x3C8, 0x348, 0x0B1, ...).
`can_txprobe` frames: `0x7DF` / `0x000` with 8 equal data bytes. Nothing was sent to a write, clear,
session or security service. BEAN and AVC-LAN untouched.

Result: `../../gateway-rp2350/README.md`, section "CAN transmit path: root cause (2026-11-17) and
firmware 3.2.11". Tools: `../../gateway-rp2350/tools/can_bench/` (`gwt.py` harness on the phone,
`win.sh` maintenance window, `flash.sh`, plan files).

| File | Firmware | What |
|---|---|---|
| `01_fw3.2.10_storm_poll_reply.log` | 3.2.10 | bit time from the unacknowledged repetition (2.007 µs); controller "dead" during it; polling with panda ACK / answers / 1500 frames/s: bus-off every 150 ms |
| `02_fw3.2.10_raw_vs_poll_spi_clock.log` | 3.2.10 | raw `tx` (no SPI during the frame): 1000 + 500 + 500 frames, TEC 0; polling at SPI 1 MHz / 500 k / 250 k / 100 k: bus-offs; command gap 300 µs: none |
| `04_probe_timing_sweep.log` | 3.2.10-p2 (bench build with `can_txprobe`) | one SPI operation at 0–2000 µs after the request to send, four frame contents, six operations |
| `05_fw3.2.11-t1_phases.log` | 3.2.11-t1 (first fix build) | phases A–G, all clean |
| `06_ab_fw3.2.10.log`, `07_ab_fw3.2.11.log` | 3.2.10 / 3.2.11 | the same plan (`plan6.py`) on both builds, 02:03 and 02:07 CET |
| `08_final_fw3.2.11.log` | 3.2.11 as committed and left on the car | `plan7.py`: phases A–H plus subscription bursts with listen/normal flips, loopback test, SPI read test |

Images: `../firmware/prius_gateway-rp2040-3.2.11-spi-quiet-tx.uf2` (on the car),
`../firmware/prius_gateway-rp2040-3.2.10-can-supervision.uf2` (previous).

Phase I of `plan7.py` (subscription bursts and listen/normal flips while the panda keeps answering)
is harsher than the car: while the gateway is in LISTEN nobody acknowledges the panda, which then
repeats its consecutive frame without a gap; back in NORMAL the gateway receives that flood (`other`
1682, one RXB0 overflow, 311 status reads that changed while being read). Transmit side: `tec_up` 0,
no bus-off, no re-init, 408 of 414 answered.

Notes for the next bench session:

* The backend cuts relay ch3 about 10 s after it is switched on with the key off; `win.sh` stops the
  backend right after the gateway enumerates and keeps the powerbox heartbeat (`powerbox_maint.py`).
* The gateway's jump to the UF2 bootloader kills the phone's xHCI every time; `flash.sh` rebinds
  `a600000.usb` and the drive appears.
* Do not wait on the ssh session with a short local timeout: the window script must reach its exit
  trap, or the backend stays down and the powerbox presses the phone's power button after 20 s.
