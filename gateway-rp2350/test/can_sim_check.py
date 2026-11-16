#!/usr/bin/env python3
"""Run the CAN host simulation (old = 3.2.9, new = working tree) and check
what 3.2.10 claims. Called by test/run_can_sim.sh."""
import os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, "..", "build-test")


def run(which, **env):
    e = dict(os.environ)
    e.update({k: str(v) for k, v in env.items()})
    out = subprocess.run([os.path.join(BIN, "can_sim_" + which)], env=e, capture_output=True,
                         text=True, timeout=300, check=True).stdout
    res = [l for l in out.splitlines() if l.startswith("RESULT")][-1]
    d = {k: int(v, 16) if k in ("mode", "intf") else int(v) for k, v in (f.split("=") for f in res.split()[1:])}
    d["_out"] = out
    return d


fails = []


def check(name, cond, detail=""):
    print(("ok   " if cond else "FAIL ") + name + (("  " + detail) if detail else ""))
    if not cond:
        fails.append(name)


# 1. The module answers 0xFF on SPI while its own frame is on the wire and for
#    a while after (bench 2026-11-06: until ~2 ms of idle). 3.2.9 then loses
#    ISO-TP frames at the rate seen in the car (isotp_err 8..12 % of requests,
#    resp/req 0.88); 3.2.10 loses none, whether the controller still executes
#    the instruction (exec=1) or not.
for exec_ in (1, 0):
    for tail in (1000, 2500):
        o = run("old", SIM_TAIL_US=tail, SIM_EXEC=exec_)
        n = run("new", SIM_TAIL_US=tail, SIM_EXEC=exec_)
        tag = "tail %d us exec %d" % (tail, exec_)
        check("3.2.9 loses ISO-TP frames (%s)" % tag, o["isotp_err"] >= 0.04 * o["req"],
              "isotp_err %d of %d requests, resp/req %.3f" % (o["isotp_err"], o["req"], o["resp"] / o["req"]))
        check("3.2.10 loses none (%s)" % tag, n["isotp_err"] == 0 and n["iso_failed"] == 0 and n["resp"] == n["req"],
              "isotp_err %d of %d requests" % (n["isotp_err"], n["req"]))
        check("3.2.10 replies intact (%s)" % tag, n["corrupt"] == 0)
        check("3.2.10 transmits fewer frames (%s)" % tag, n["frames"] < o["frames"],
              "%d vs %d in 300 s" % (n["frames"], o["frames"]))

# 2. ECU that sends consecutive frames 1 ms apart, 3 ms loop stalls: still intact.
n = run("new", SIM_CF_GAP_US=1000, SIM_TAIL_US=2500, SIM_STALL_PCT=10)
check("3.2.10 with 1 ms consecutive frames and stalls", n["isotp_err"] <= 0.01 * n["req"] and n["corrupt"] == 0,
      "isotp_err %d of %d" % (n["isotp_err"], n["req"]))

# 3. Every bus-off is seen and reported (3.2.9 sampled TXBO once a second).
n = run("new", SIM_TAIL_US=2500)
check("every bus-off reported", n["busoff"] > 0 and n["busoff_msgs"] == n["busoff"],
      "%d bus-offs, %d CAN_BUSOFF lines" % (n["busoff"], n["busoff_msgs"]))
n40 = run("new", SIM_TAIL_US=2500, SIM_ERR_PCT=5)
check("no bus-off at 5 % transmit errors", n40["busoff"] == 0 and n40["busoff_msgs"] == 0)

# 4. Nothing acknowledges (ignition off): probe once a second, short bursts.
o = run("old", SIM_BUS_DEAD=1, SIM_SECONDS=60)
n = run("new", SIM_BUS_DEAD=1, SIM_SECONDS=60)
check("quiet bus: far fewer unacknowledged frames", n["attempts"] < o["attempts"] / 5 and n["quiet_msgs"] >= 1,
      "%d vs %d attempts in 60 s" % (n["attempts"], o["attempts"]))

# 5. NORMAL is only ever entered with the bit timing in place.
for d in (o, n, n40):
    check("NORMAL only with verified bit timing", d["badnormal"] == 0)

# 6. Loopback self test: nothing on the bus, back in LISTEN, filters restored
#    (0x123 rejected, 0x7E8 accepted into RXB0).
l = run("new", SIM_LOOPTEST=1, SIM_BLACKOUT=0)
line = [x for x in l["_out"].splitlines() if x.startswith("LOOPTEST")][0]
check("loopback test runs clean", '"ok":true' in line and '"tx_fail":0' in line and '"rx_bad":0' in line
      and '"ff_reads":0' in line and '"mode":"LISTEN"' in line, line[9:])
check("loopback test puts nothing on the bus", l["frames"] == 0 and l["attempts"] == 0 and l["mode"] == 0x60
      and l["intf"] == 0x01 and l["badnormal"] == 0)
lb = run("new", SIM_LOOPTEST=1, SIM_BLACKOUT=1, SIM_TAIL_US=2500)
line = [x for x in lb["_out"].splitlines() if x.startswith("LOOPTEST")][0]
check("loopback test counts 0xFF answers when the controller itself misbehaves", '"ff_reads":0' not in line, line[9:])

print("\n%d failed" % len(fails) if fails else "\nall passed")
sys.exit(1 if fails else 0)
