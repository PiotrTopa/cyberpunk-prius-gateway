#!/usr/bin/env bash
# Host simulation of the solicited CAN path (test/can_sim.c): the current
# sources and, for comparison, the 3.2.10 sources from git (commit d9fdedc).
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build-test/old
CFLAGS="-std=c11 -Wall -Wextra -O1 -g -Itest/host"
cc $CFLAGS -DSIM_HAVE_LOOPTEST -Isrc src/can_sol.c src/mcp2515.c test/can_sim.c -o build-test/can_sim_new
for f in can_sol.c can_sol.h mcp2515.c mcp2515.h config.h out.h led.h; do
    git show d9fdedc:gateway-rp2350/src/$f > build-test/old/$f
done
cc $CFLAGS -Ibuild-test/old build-test/old/can_sol.c build-test/old/mcp2515.c test/can_sim.c -o build-test/can_sim_old
python3 test/can_sim_check.py
