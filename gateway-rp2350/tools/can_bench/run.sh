#!/bin/bash
# usage: run.sh <plan.py> [extra files...]  -> copies to phone, runs in a window as root
set -u
: "${PHONE:?user@host of the phone}" "${PHONE_SUDO_PIPE:?command that pipes the sudo password to its child, e.g. a vault exec wrapper}"
D="$(cd "$(dirname "$0")" && pwd)"; mkdir -p "$D/logs"
scp -q -o ConnectTimeout=10 $D/gwt.py $D/win.sh "$@" "$PHONE":/tmp/ || exit 1
$PHONE_SUDO_PIPE ssh -o ConnectTimeout=10 "$PHONE" "sudo -S -p '' sh /tmp/win.sh python3 /tmp/gwt.py /tmp/$(basename $1)" 2>&1 | tee $D/logs/$(basename $1 .py)_$(date +%H%M%S).log | grep -v CAN_BUSOFF
