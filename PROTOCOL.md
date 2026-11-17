# Communication Protocol Specification

This document defines the **NDJSON (Newline Delimited JSON)** protocol used for communication between the Host (PC/Raspberry Pi) and the Gateway (RP2040).

## 1. General Architecture

> Gateway firmware **v3** (`gateway-rp2350/`) keeps this protocol unchanged and adds a few
> optional members and system actions; see
> [gateway-rp2350/README.md — Protocol: what changed](./gateway-rp2350/README.md#protocol-what-changed).
> Passive CAN frames (section "ID 1" RX) are no longer emitted by v3.

*   **Transport:** USB CDC (Serial).
*   **Baudrate:** 1,000,000 (Recommended).
*   **Format:** NDJSON. Each line is a valid JSON object.
*   **Direction:** Bidirectional asynchronous.

### Root Object Structure

To maximize throughput, property names are minimized.

```json
{
  "id": <int>,      // Device ID / Channel
  "ts": <int>,      // Timestamp (ms), optional in TX
  "seq": <int>,     // Sequence Counter (0-65535), optional RX only
  "d":  <any>       // Payload Data (Object, Array, or Value)
}
```

| Key | Description | Type | Notes |
| :--- | :--- | :--- | :--- |
| `id` | **Device ID** | `int` | Routing channel (see Device Map). |
| `ts` | **Timestamp** | `int` | Gateway uptime in milliseconds. |
| `seq`| **Sequence**  | `int` | (Optional) Cyclic counter (0-65535) for checking data continuity. Enable via config. |
| `d` | **Data** | `any` | Protocol-specific payload. |

---

## 2. Device Map

| ID | Name | Description | Routing Logic |
| :--- | :--- | :--- | :--- |
| `0` | **SYSTEM** | Gateway Status & Control | Processed internally by RP2040. |
| `1` | **CAN** | Vehicle CAN Bus | Wrapped & Forwarded to/from CAN Controller. |
| `2` | **AVC-LAN** | Multimedia Bus | Wrapped & Forwarded to/from PIO State Machines. |
| `6-255` | **SAT** | RS485 Satellites | Wrapped & Forwarded to/from RS485 Bus. |

---

## 3. Payload Definitions

### ID 0: SYSTEM (Gateway Status)

Used for lifecycle events, errors, and configuration.

**RX (Gateway -> Host):**
```json
{"id":0, "d": {"msg": "GATEWAY_READY", "ver": "2.6.0", "role": "gateway", "can": "CAN_READY", "rs485": "READY"}}
{"id":0, "ts":105, "d": {"err": "RX_OVERFLOW"}}
{"id":0, "ts":110, "d": {"ack": true}}
// Configuration Update Response
{"id":0, "d": {"msg": "CFG_UPDATED", "seq": true}}
// Identify reply (see "Device Identification" below)
{"id":0, "d": {"msg": "IDENT", "role": "gateway", "ver": "2.27.0"}}
```

**TX (Host -> Gateway) - Configuration:**
Enable Sequence Counter (continuity check):
```json
{"id":0, "d": {"seq": true}}
```

#### Device Identification (`whoami`)

The gateway and the powerbox share this NDJSON envelope **and both use ids 1 and
2 for different buses**, so the numeric id can NOT tell the two USB-CDC devices
apart. Identity is therefore carried on the SYSTEM channel (id 0). The host
discovers which `/dev/ttyACM*` is which by sending a unified identify request and
reading the role from the reply (or from the boot `*_READY` banner, which now
also carries `role`):

```json
// Host -> device
{"id":0, "d": {"a": "whoami"}}
// Device -> host
{"id":0, "d": {"msg": "IDENT", "role": "gateway",  "ver": "2.27.0"}}
{"id":0, "d": {"msg": "IDENT", "role": "powerbox", "ver": "1.1.0"}}
```

`role` is one of `"gateway"` or `"powerbox"`. The backend binds each role to its
stable `/dev/serial/by-id/...-if00` path so it survives re-enumeration/replug.

### ID 1: CAN (Vehicle Bus)

Transparent bridge to the vehicle's Controller Area Network.

**Payload Structure:**
```json
{
  "i": <int|hex_str>, // CAN ID (11-bit or 29-bit)
  "d": <[int]>,       // Data Bytes (0-8 integers)
  "e": <bool>         // Extended Frame (Optional, default false)
}
```

**Example:**
```json
// RX: Odometer data
{"id":1, "ts":2200, "d": {"i": "0x2C4", "d": [0, 0, 12, 55]}}

// TX: Unlock Doors
{"id":1, "d": {"i": "0x5A0", "d": [128, 1]}}
```

### ID 2: AVC-LAN (Multimedia)

Bridge for the NEC IEBus-based AVC-LAN.

**Payload Structure:**
```json
{
  "m": <hex_str>,     // Master Address (12-bit)
  "s": <hex_str>,     // Slave Address (12-bit)
  "c": <int>,         // Control Flag (4-bit)
  "d": <[hex_str]>,   // Data Bytes (Array of Hex Strings)
  "cnt": <int>        // Burst Count (RX only, for aggregation)
}
```
*Note: Hex strings are used here for readability as per convention in the car hacking community.*

#### Gateway v3.3.0: stored personality and early-frame buffer

Optional members and commands (details, binary rule format, flash layout and safety notes:
[gateway-rp2350/README.md — Personality](./gateway-rp2350/README.md#personality-the-gateway-answers-the-display-on-its-own-330),
`gateway-rp2350/src/avc_pers.h`):

```json
// RX: a frame the gateway's stored personality answered (host must not answer it);
//     on an echo ("echo":1) "au":1 means the personality sent that frame
{"id":2, "ts":3787468, "seq":12, "d": {"m":"110", "s":"178", "c":15, "d":["00","12","58","8F"], "au":1}}
// RX: frames kept while no host had the port open (only after {"a":"early"}), then a summary
{"id":2, "ts":812, "d": {"q": {"m":"110", "s":"FFF", "c":15, "d":["12","01","00"], "b":1, "au":1}}}
{"id":2, "d": {"early": {"n":41, "lost":0, "now":5210, "done":true}}}

// TX: personality
{"id":2, "d": {"a":"pers"}}                                   // status: on, active, n, crc, flash, stored{crc,n,on,ack}, cap ...
{"id":2, "d": {"a":"pers", "op":"list"}}                      // {"pr":k,"hits":N,"r":"HEX"} ... {"pers_end":n,"crc":"..."}
{"id":2, "d": {"a":"pers", "op":"set", "i":0, "r":"0003..."}} // {"pers_set":0,"ok":true,"n":1} | "ok":false,"err":code
{"id":2, "d": {"a":"pers", "op":"clear"}}                     // RAM only
{"id":2, "d": {"a":"pers", "op":"enable", "on":true}}         // RAM only
{"id":2, "d": {"a":"pers", "op":"save"}}                      // {"pers_save":"ok|same|busy|verify|too_big",...}: rules + enable + current avc_cfg ack
{"id":2, "d": {"a":"pers", "op":"clock", "s":45296}}          // gateway clock, seconds of the day (time reply)
{"id":2, "d": {"a":"early"}}                                  // deliver the early-frame buffer
```

`crc` is the zlib CRC-32 over the rules as (u16 big-endian length, blob), so the host can compare its
wanted rule set without listing it. The flash sector is written only on `save` and only if it differs.
Firmware before 3.3.0 rejects these commands with `BAD_AVC_HEADER`; detect the version with `whoami`.

**Example:**
```json
// RX: Volume Up
{"id":2, "ts":3500, "d": {"m":"190", "s":"110", "c":0, "d":["01","FF"], "cnt":1}}

// TX: Change Mode
{"id":2, "d": {"m":"190", "s":"110", "c":0, "d":["02"]}}
```

### ID > 5: SATELLITES (RS485)

Transparent tunnel to distributed modules. The `id` corresponds to the target satellite address on the RS485 bus.

**Payload Structure:**
Defined by the specific satellite implementation. The Gateway treats `d` as a transparent payload.

**Example (Window Controller at ID 6):**
```json
// TX: Open Window
{"id":6, "d": {"cmd": "OPEN", "val": 100}}

// RX: Status Report
{"id":6, "ts":9999, "d": {"temp": 24.5, "state": "IDLE"}}
```
