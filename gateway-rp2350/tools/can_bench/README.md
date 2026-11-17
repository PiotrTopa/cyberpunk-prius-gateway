# CAN bench: gateway and panda alone on the car's bus (ignition OFF only)

Used on 2026-11-17 to find and fix the gateway's transmit errors (`../../README.md`, "CAN transmit
path: root cause"). Runs on the phone as root inside a maintenance window.

| File | Role |
|---|---|
| `runf.sh <uf2> <plan.py>` / `run.sh <plan.py>` | from the laptop: copy the files to the phone, open the window, (flash,) run the plan, log to `logs/` |
| `win.sh` | on the phone: relay ch3 on, stop `prius-backend`, keep the powerbox heartbeat (`/tmp/powerbox_maint.py`), run the command, restart the backend on exit |
| `flash.sh <uf2>` | `gwctl.py bootsel`, xHCI rebind if the drive does not appear, copy the UF2 |
| `gwt.py <plan.py>` | harness: panda over libusb (safety mode, heartbeat, RX counts, TX), gateway over serial; always ends with gateway LISTEN and panda SAFETY_SILENT |
| `plan1.py` … `plan7.py` | test plans (`plan6.py` = the A/B plan, `plan7.py` = acceptance of a build, `plan4.py` needs a build with `can_txprobe`) |

Rules: car off (each plan first checks that the bus is silent), read-only OBD requests and replayed
broadcast frames only, a local timeout longer than the plan (the window must reach its exit trap),
`powerbox_maint.py` copied to `/tmp` on the phone beforehand.
