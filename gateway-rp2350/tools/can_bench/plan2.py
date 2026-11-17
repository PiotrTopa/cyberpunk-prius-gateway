P.set_mode(0); P.reset_counts(); time.sleep(1.5)
c = P.snap(); log("silent check frames:", sum(c.values()))
if sum(c.values()) > 20: raise SystemExit("bus not quiet - car awake?")
G.cmd(0, {"a":"can_cfg","quiet":0,"busoff_hold":0}, "CFG_UPDATED")
P.set_mode(19)
log("mode", G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE")); log("peek", G.peek())
def raw_phase(name, n, period):
    P.reset_counts(); d0 = G.wait_diag(); p0 = G.peek()
    for i in range(n):
        G.cmd(1, {"a":"tx","i":"0x7DF","d":[2,1,12,i & 255,0,0,0,0]}); time.sleep(period)
        if i % 250 == 249: log(name, i+1, "peek", G.peek())
    time.sleep(0.3); d1 = G.wait_diag()
    log(name, "panda saw", {("%X/%d" % k): v for k, v in P.snap().items()}, "tec %s -> %s" % (p0["tec"], G.peek()["tec"]), "|", dshow(d1, d0))
def poll_phase(name, secs):
    P.reset_counts(); G.resp.clear()
    d0 = G.wait_diag()
    for s in range(4):
        G.cmd(1, {"a":"sub","slot":s,"i":"0x7DF","d":[2,1,[12,13,5,4][s],0,0,0,0,0],"r":["0x7E8"],"t":10,"int":50}, "SUB_OK")
    p = d0; t_end = time.monotonic() + secs
    while time.monotonic() < t_end:
        d = G.wait_diag(); p = d
    G.cmd(1, {"a":"unsub","slot":"all"}, "UNSUB_ALL"); time.sleep(0.3)
    d1 = G.wait_diag()
    log(name, "panda saw:", {("%X/%d" % k): v for k, v in sorted(P.snap().items())}, "| total", dshow(d1, d0))
    if d1 and d1.get("mode") != "NORMAL":
        time.sleep(5.2); log("re-enable", G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE"))
raw_phase("E raw tx (no SPI during frame) spi 1M", 1000, 0.004)
poll_phase("F poll spi 1M", 10)
for hz in (500000, 250000, 100000):
    log(G.cmd(0, {"a":"can_spi","hz":hz}, "CFG_UPDATED"))
    log("spitest", G.cmd(0, {"a":"can_spitest","n":500}, "can_spitest", 8))
    poll_phase("F poll spi %d" % hz, 10)
    raw_phase("E raw tx spi %d" % hz, 500, 0.004)
log(G.cmd(0, {"a":"can_spi","hz":1000000}, "CFG_UPDATED"))
for gap in (100, 300):
    log(G.cmd(0, {"a":"can_gap","us":gap}, "CFG_UPDATED"))
    poll_phase("G poll spi 1M gap %d us" % gap, 10)
log(G.cmd(0, {"a":"can_gap","us":20}, "CFG_UPDATED"))
G.cmd(0, {"a":"can_cfg","quiet":1000,"busoff_hold":5000}, "CFG_UPDATED")
