#!/bin/sh
# flash.sh <uf2>: gateway -> BOOTSEL -> copy UF2 -> wait for it to come back. Run inside the window (root).
set -u
GW=/dev/serial/by-id/usb-Cyberpunk_Prius_Prius_Gateway_E6637C05E7656B39-if00
UF2=$1
echo "== before"; python3 /tmp/gwctl.py --port "$GW" whoami 2>&1 | tail -1
modprobe usb-storage 2>/dev/null
python3 /tmp/gwctl.py --port "$GW" bootsel 2>&1 | tail -1
DEV=""
for i in $(seq 1 12); do DEV=$(blkid -L RPI-RP2 2>/dev/null) && [ -n "$DEV" ] && break; sleep 1; done
if [ -z "$DEV" ]; then
  echo "no drive after 12 s; dwc3 rebind"; dmesg | tail -3
  echo a600000.usb > /sys/bus/platform/drivers/dwc3/unbind; sleep 2; echo a600000.usb > /sys/bus/platform/drivers/dwc3/bind
  for i in $(seq 1 30); do DEV=$(blkid -L RPI-RP2 2>/dev/null) && [ -n "$DEV" ] && break; sleep 1; done
fi
[ -n "$DEV" ] || { echo "no RPI-RP2 drive"; exit 1; }
mkdir -p /mnt/rp2; mount "$DEV" /mnt/rp2 || exit 1
cp "$UF2" /mnt/rp2/ && sync; umount /mnt/rp2 2>/dev/null; echo "copied $UF2"
for i in $(seq 1 40); do [ -e "$GW" ] && break; sleep 1; done
[ -e "$GW" ] || { echo "gateway did not come back"; exit 1; }
sleep 2
echo "== after"; python3 /tmp/gwctl.py --port "$GW" whoami 2>&1 | tail -1
