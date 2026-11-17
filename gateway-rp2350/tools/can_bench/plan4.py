P.set_mode(0); P.reset_counts(); time.sleep(1.5)
c = P.snap(); log("silent check frames:", sum(c.values()))
if sum(c.values()) > 20: raise SystemExit("bus not quiet - car awake?")
G.cmd(0, {"a":"can_cfg","quiet":0,"busoff_hold":0}, "CFG_UPDATED"); G.cmd(0, {"a":"can_guard","on":False}, "CFG_UPDATED")
P.set_mode(19)
log("mode", G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE")); log("peek", G.peek())
def probe(op, d, n=16, **kw):
    q = {"a":"can_txprobe","n":n,"op":op,"d":d}; q.update(kw)
    r = G.cmd(0, q, "can_txprobe", 10)
    r = r["can_txprobe"] if r else {}
    return "d=%s: ff %s ok %s oth %s | hits %s/%s txerr %s busy %s last %s" % (d, r.get("ff"), r.get("ok"), r.get("other"), r.get("hits"), r.get("n"), r.get("txerr"), r.get("busy"), r.get("last"))
SW = [0, 20, 40, 60, 80, 100, 140, 180, 220, 240, 260, 280, 300, 340, 400, 600, 1000, 2000]
for name, kw in (("id 7DF fill 00 (dominant-heavy data)", {"i":0x7DF,"fill":0}), ("id 7DF fill FF (recessive-heavy data)", {"i":0x7DF,"fill":255}), ("id 7DF fill 55", {"i":0x7DF,"fill":0x55}), ("id 000 fill 00 (dominant from the start)", {"i":0,"fill":0})):
    log("op1 READ TXB0CTRL,", name)
    for d in SW: print("   ", probe(1, d, **kw), flush=True)
log("op0 no SPI, fill 00:", probe(0, 100, 50, fill=0))
for op, nm in ((2, "three clocked bytes, CS HIGH"), (3, "CS low 10 us, no clock"), (4, "READ STATUS"), (5, "READ CNF1"), (7, "MISO/INT levels, no SPI")):
    log("op%d %s, fill 00" % (op, nm))
    for d in (20, 80, 140, 220, 300): print("   ", probe(op, d, fill=0), flush=True)
log("op1 burst: 8 reads 40 us apart from d=1000 (after the frame)", probe(1, 1000, reps=8, rg=40, fill=0))
G.cmd(0, {"a":"can_guard","on":True}, "CFG_UPDATED")
G.cmd(0, {"a":"can_cfg","quiet":1000,"busoff_hold":5000}, "CFG_UPDATED")
