#!/bin/sh
set -u
GW=/dev/serial/by-id/usb-Cyberpunk_Prius_Prius_Gateway_E6637C05E7656B39-if00
PB=/dev/serial/by-id/usb-MicroPython_Board_in_FS_mode_503359277a7c699f-if00
UF2=/tmp/prius_gateway-rp2040-3.3.0.uf2
hold() { python3 - <<'E'
import urllib.request,json,time
for i in range(40):
    try:
        r=urllib.request.Request('http://localhost:8080/api/v1/commands/satellite_power_hold',data=json.dumps({'name':'flash','on':True}).encode(),headers={'Content-Type':'application/json'})
        print('hold', urllib.request.urlopen(r,timeout=4).read().decode()[:80]); break
    except Exception as e: time.sleep(1)
E
}
rp2dev() { lsblk -rno NAME,LABEL,MODEL 2>/dev/null | awk '$2=="RPI-RP2"{print "/dev/"$1; exit}'; }
hc_alive() { ls /sys/bus/usb/devices/ | grep -q '^1-1$'; }
hold
for i in $(seq 1 30); do [ -e "$GW" ] && break; sleep 1; done
[ -e "$GW" ] || { echo "gateway not present"; exit 1; }
sleep 3
systemctl stop prius-backend
python3 /tmp/powerbox_maint.py --port "$PB" --out2 keep --quiet >/dev/null 2>&1 &
MAINT=$!
cleanup() { kill $MAINT 2>/dev/null; umount /mnt/rp2 2>/dev/null; systemctl start prius-backend; echo "backend restarted"; hold; }
trap cleanup EXIT
sleep 3
echo "== before"; python3 /tmp/gwctl.py --port "$GW" whoami 2>&1 | tail -1
echo "== bootsel"; python3 /tmp/gwctl.py --port "$GW" bootsel 2>&1 | tail -1
DEV=""
for i in $(seq 1 45); do
    DEV=$(rp2dev); [ -n "$DEV" ] && break
    if [ $i -ge 8 ] && ! hc_alive; then
        echo "host controller dead at ${i}s: rebinding dwc3"
        echo a600000.usb > /sys/bus/platform/drivers/dwc3/unbind; sleep 2
        echo a600000.usb > /sys/bus/platform/drivers/dwc3/bind; sleep 5
        kill $MAINT 2>/dev/null; sleep 1
        python3 /tmp/powerbox_maint.py --port "$PB" --out2 keep --quiet >/dev/null 2>&1 &
        MAINT=$!
    fi
    sleep 1
done
[ -n "$DEV" ] || { echo "no RPI-RP2 drive"; lsblk -rno NAME,LABEL,MODEL | tail -4; exit 1; }
echo "drive $DEV"; mkdir -p /mnt/rp2; mount -t vfat "$DEV" /mnt/rp2 || exit 1
head -2 /mnt/rp2/INFO_UF2.TXT 2>/dev/null
cp "$UF2" /mnt/rp2/ && sync; umount /mnt/rp2 2>/dev/null; echo "copied"
for i in $(seq 1 40); do [ -e "$GW" ] && break; sleep 1; done
[ -e "$GW" ] || { echo "gateway did not come back"; exit 1; }
sleep 2
echo "== after"; python3 /tmp/gwctl.py --port "$GW" whoami 2>&1 | tail -1
echo "== looptest"; python3 /tmp/gwctl.py --port "$GW" send '{"a":"can_looptest","n":50}' --wait 4 2>&1 | grep -E "looptest|ERROR|err" | tail -2
