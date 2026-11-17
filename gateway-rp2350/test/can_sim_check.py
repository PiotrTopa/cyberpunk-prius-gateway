#!/usr/bin/env python3
"""Run the CAN host simulation (old = 3.2.10, new = working tree) against the
module model measured on the car 2026-11-17 and check what 3.2.11 claims.
Called by test/run_can_sim.sh."""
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


# 1. An SPI transaction while our own frame is on the wire destroys the frame.
#    3.2.10 polls TXBnCTRL after the request to send: transmit errors and
#    bus-offs as on the road. 3.2.11 waits on the INT pin: none.
for exec_ in (0, 1):
    for tail in (350, 1000):
        o = run("old", SIM_TAIL_US=tail, SIM_EXEC=exec_)
        n = run("new", SIM_TAIL_US=tail, SIM_EXEC=exec_)
        tag = "tail %d us exec %d" % (tail, exec_)
        check("3.2.10 destroys its own frames (%s)" % tag, o["killed"] >= 0.15 * o["frames"] and o["busoff"] > 0,
              "%d destroyed for %d sent, %d bus-offs" % (o["killed"], o["frames"], o["busoff"]))
        check("3.2.11 destroys none (%s)" % tag, n["killed"] == 0 and n["errors"] == 0 and n["busoff"] == 0,
              "%d frames, %d arbitration losses retried" % (n["frames"], n["arb_lost"]))
        check("3.2.11 every request answered (%s)" % tag,
              n["isotp_err"] == 0 and n["failed"] == 0 and n["resp"] == n["req"] and n["corrupt"] == 0,
              "resp %d of %d" % (n["resp"], n["req"]))

# 2. Busy bus: 40 % of the one-shot attempts lose arbitration; the engine
#    requests them again and nothing is lost.
n = run("new", SIM_ARB_PCT=40)
check("3.2.11 with 40 % arbitration losses", n["resp"] >= n["req"] - 1 and n["failed"] == 0 and n["killed"] == 0
      and n["arb_lost"] > 0.3 * n["frames"], "%d losses, %d frames, resp %d of %d" % (n["arb_lost"], n["frames"], n["resp"], n["req"]))

# 3. ECU that sends consecutive frames 1 ms apart, 3 ms loop stalls: still intact.
n = run("new", SIM_CF_GAP_US=1000, SIM_STALL_PCT=10)
check("3.2.11 with 1 ms consecutive frames and stalls", n["isotp_err"] <= 0.01 * n["req"] and n["corrupt"] == 0 and n["killed"] == 0,
      "isotp_err %d of %d" % (n["isotp_err"], n["req"]))

# 4. Errors that are not ours (25 %): every bus-off is seen and reported; none at 5 %.
n = run("new", SIM_ERR_PCT=25)
check("every bus-off reported", n["busoff"] > 0 and n["busoff_msgs"] == n["busoff"],
      "%d bus-offs, %d CAN_BUSOFF lines" % (n["busoff"], n["busoff_msgs"]))
n5 = run("new", SIM_ERR_PCT=5)
check("no bus-off at 5 % transmit errors", n5["busoff"] == 0 and n5["busoff_msgs"] == 0 and n5["resp"] == n5["req"])

# 5. Nothing acknowledges (ignition off). 3.2.10 leaves the frame to the
#    controller, which repeats it without a gap; 3.2.11 makes single attempts.
o = run("old", SIM_BUS_DEAD=1, SIM_SECONDS=60)
n = run("new", SIM_BUS_DEAD=1, SIM_SECONDS=60)
check("quiet bus: single attempts", n["attempts"] <= 60 * 4 and n["attempts"] < o["attempts"] / 2 and n["quiet_msgs"] >= 1,
      "%d vs %d attempts in 60 s" % (n["attempts"], o["attempts"]))

# 6. NORMAL is only ever entered with the bit timing in place.
for d in (o, n, n5):
    check("NORMAL only with verified bit timing", d["badnormal"] == 0)

# 7. Loopback self test: nothing on the bus, back in LISTEN, filters restored
#    (0x123 rejected, 0x7E8 accepted into RXB0).
l = run("new", SIM_LOOPTEST=1, SIM_BLACKOUT=0, SIM_KILL=0)
line = [x for x in l["_out"].splitlines() if x.startswith("LOOPTEST")][0]
check("loopback test runs clean", '"ok":true' in line and '"tx_fail":0' in line and '"rx_bad":0' in line
      and '"ff_reads":0' in line and '"mode":"LISTEN"' in line, line[9:])
check("loopback test puts nothing on the bus", l["frames"] == 0 and l["attempts"] == 0 and l["mode"] == 0x60
      and l["intf"] == 0x01 and l["badnormal"] == 0)

print("\n%d failed" % len(fails) if fails else "\nall passed")
sys.exit(1 if fails else 0)
