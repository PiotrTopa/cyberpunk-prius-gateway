#!/bin/sh
# maintenance window: relay ch3 on, backend stopped, powerbox keeper; runs "$@"; restores on exit
set -u
GW=/dev/serial/by-id/usb-Cyberpunk_Prius_Prius_Gateway_E6637C05E7656B39-if00
PB=/dev/serial/by-id/usb-MicroPython_Board_in_FS_mode_503359277a7c699f-if00
relay_on() {
python3 - <<'PY'
import urllib.request, json
r = urllib.request.Request("http://localhost:8080/api/v1/commands/set_relay", data=json.dumps({"channel":3,"on":True}).encode(), headers={"Content-Type":"application/json"}, method="POST")
try: print("relay:", urllib.request.urlopen(r, timeout=5).read()[:200])
except Exception as e: print("relay POST failed:", e)
PY
}
# the backend cuts ch3 about 10 s after it is switched on with the key off: stop it right after the gateway appears
for try in 1 2 3; do
  relay_on
  for i in $(seq 1 30); do [ -e "$GW" ] && break; sleep 1; done
  systemctl stop prius-backend
  sleep 1
  [ -e "$GW" ] && break
  echo "gateway gone after backend stop (try $try)"; systemctl start prius-backend; sleep 8
done
python3 /tmp/powerbox_maint.py --port "$PB" --out2 keep --quiet >/dev/null 2>&1 &
MAINT=$!
cleanup() { kill $MAINT 2>/dev/null; umount /mnt/rp2 2>/dev/null; systemctl start prius-backend; echo "backend restarted"; }
trap cleanup EXIT; trap "exit 1" HUP INT TERM
sleep 2
[ -e "$GW" ] || { echo "gateway absent"; exit 1; }
"$@"
