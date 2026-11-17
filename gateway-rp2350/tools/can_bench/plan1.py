REAL = [(0x023,[2,34,2,28,0,0,108]),(0x03B,[0,54,0,219,81]),(0x0B3,[4,50,3,167,17,170]),(0x3C8,[6,52,41,0,51]),(0x348,[4,96,52,0,16,249]),(0x0B1,[4,92,3,209,17,252])]
P.set_mode(0); P.reset_counts(); time.sleep(2.0)
c = P.snap(); log("silent check frames:", sum(c.values()), list(c.items())[:10])
if sum(c.values()) > 20: raise SystemExit("bus not quiet - car awake?")
log("whoami", G.cmd(0, {"a":"whoami"}, "IDENT")); log("peek", G.peek())
log("spitest", G.cmd(0, {"a":"can_spitest","n":2000}, "can_spitest", 8))
G.cmd(0, {"a":"can_cfg","quiet":0,"busoff_hold":0}, "CFG_UPDATED")
log("mode", G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE")); log("peek", G.peek())
# B: oscillator check from the unacknowledged retransmission period
frame = [2,1,12,0,0,0,0,0]
st = {"n":0,"t0":None,"t1":None}
def cnt(cid, payload, bus, now):
    if cid == 0x7DF:
        if st["t0"] is None: st["t0"] = now
        st["t1"] = now; st["n"] += 1; st["bus"] = bus
G.cmd(1, {"a":"tx","i":"0x7DF","d":frame}); time.sleep(1.0)
P.on_frame = cnt; time.sleep(10.0); P.on_frame = None
log("peek during storm", G.peek())
if st["n"] > 100:
    per = (st["t1"]-st["t0"])/(st["n"]-1); sb = stuffed_bits(0x7DF, frame); cyc = sb + 27
    log("storm: n=%d bus=%s period=%.3f us, stuffed=%d cycle bits=%d -> bit time %.4f us (nominal 2.0000) => clock ratio %.4f" % (st["n"], st.get("bus"), per*1e6, sb, cyc, per*1e6/cyc, 2.0/(per*1e6/cyc)))
else: log("storm: only", st["n"], "frames seen; counts", P.snap())
BUS = st.get("bus", 0) & 0x7F
# C: panda ACKs, gateway polls
P.set_mode(19); time.sleep(0.5); log("peek after ACK", G.peek()); log("panda dbg:", repr(P.debug()[-600:]))
def poll_phase(name, secs):
    P.reset_counts(); G.resp.clear()
    d0 = G.wait_diag(); log(name, "start", dshow(d0))
    for s in range(4):
        G.cmd(1, {"a":"sub","slot":s,"i":"0x7DF","d":[2,1,[12,13,5,4][s],0,0,0,0,0],"r":["0x7E8"],"t":10,"int":50}, "SUB_OK")
    p = d0; t_end = time.monotonic() + secs
    while time.monotonic() < t_end:
        d = G.wait_diag(); log(name, dshow(d, p)); p = d
    G.cmd(1, {"a":"unsub","slot":"all"}, "UNSUB_ALL"); time.sleep(0.3)
    c = P.snap(); log(name, "panda saw:", {("%X/%d" % k): v for k, v in sorted(c.items())}, "gw lines:", dict(G.resp))
    log(name, "total", dshow(G.wait_diag(), d0)); log("panda dbg:", repr(P.debug()[-800:]))
poll_phase("C(ack only)", 20)
# D: panda transmits: replies + background broadcast traffic
P.set_mode(17); time.sleep(0.5)
def reply(cid, payload, bus, now):
    if cid == 0x7DF and bus < 128 and len(payload) >= 3:
        P.send([(0x7E8, bytes([4,0x41,payload[2],0x12,0x34,0,0,0]), bus)])
bg = {"run": True, "sent": 0}
def bgloop():
    k = 0
    while bg["run"]:
        fr = []
        for i in range(30):
            cid, d = REAL[k % len(REAL)]; k += 1
            fr.append((cid, bytes(d), BUS))
        P.send(fr); bg["sent"] += 30; time.sleep(0.02)
P.on_frame = reply
poll_phase("D1(replies)", 15)
threading.Thread(target=bgloop, daemon=True).start()
poll_phase("D2(replies+bg 1500fps)", 25)
bg["run"] = False; P.on_frame = None; log("bg sent", bg["sent"])
time.sleep(0.5)
