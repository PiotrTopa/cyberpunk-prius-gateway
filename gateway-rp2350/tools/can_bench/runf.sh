#!/bin/bash
# usage: runf.sh <uf2> <plan.py>   flash then run the plan, one window
set -u
: "${PHONE:?user@host of the phone}" "${PHONE_SUDO_PIPE:?command that pipes the sudo password to its child, e.g. a vault exec wrapper}"
D="$(cd "$(dirname "$0")" && pwd)"; mkdir -p "$D/logs"
scp -q -o ConnectTimeout=10 $D/gwt.py $D/win.sh $D/flash.sh $1 $2 $D/../gwctl.py "$PHONE":/tmp/ || exit 1
$PHONE_SUDO_PIPE ssh -o ConnectTimeout=10 "$PHONE" "sudo -S -p '' sh /tmp/win.sh sh -c 'sh /tmp/flash.sh /tmp/$(basename $1) && python3 /tmp/gwt.py /tmp/$(basename $2)'" 2>&1 | tee $D/logs/$(basename $2 .py)_$(date +%H%M%S).log | grep -v "CAN_BUSOFF\|GW: "
