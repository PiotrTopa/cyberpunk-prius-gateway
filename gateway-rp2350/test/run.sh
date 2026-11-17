#!/usr/bin/env bash
# Build and run the host-side unit tests (no Pico toolchain needed).
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build-test
CFLAGS="-std=c11 -Wall -Wextra -O1 -g -Isrc"
cc $CFLAGS src/avclan_codec.c src/json_util.c test/test_codec.c -o build-test/test_codec
./build-test/test_codec
# 3.3.0 personality engine + early-frame buffer
cc $CFLAGS src/avc_pers.c src/avc_early.c test/test_pers.c -o build-test/test_pers
./build-test/test_pers
cc $CFLAGS src/avc_pers.c test/pers_sim.c -o build-test/pers_sim
python3 test/pers_replay.py --sim build-test/pers_sim
