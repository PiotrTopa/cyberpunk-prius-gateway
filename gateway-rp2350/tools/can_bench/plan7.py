REAL = [(0x023,[2,34,2,28,0,0,108]),(0x03B,[0,54,0,219,81]),(0x0B3,[4,50,3,167,17,170]),(0x3C8,[6,52,41,0,51]),(0x348,[4,96,52,0,16,249]),(0x0B1,[4,92,3,209,17,252]),(0x025,[0,0,0,0,0,0,0,0]),(0x030,[0,0,0,0,0,0,0,0x80]),(0x0B4,[0,0,0,0,0,0,0,0xBC]),(0x244,[0,0,0,0,0,0,0x80,0xCC]),(0x52C,[0x23,0x5C]),(0x5A4,[0x10,0x50])]
P.set_mode(0); P.reset_counts(); time.sleep(1.5)
c = P.snap(); log("silent check frames:", sum(c.values()))
if sum(c.values()) > 20: raise SystemExit("bus not quiet - car awake?")
log("whoami", G.cmd(0, {"a":"whoami"}, "IDENT"))
ISO_PAYLOAD = bytes(range(0x61, 0x61 + 38))      # 38-byte multi-frame answer (like 21 C3 / 21 CF)
iso = {"ff":0, "fc":0, "cf":0}
def responder(cid, payload, bus, now):
    if bus >= 128: return
    if cid == 0x7DF and len(payload) >= 3:
        P.send([(0x7E8, bytes([4,0x41,payload[2],0x12,0x34,0,0,0]), 0)])
    elif cid == 0x7E2 and len(payload) >= 1:
        if payload[0] >> 4 == 3:
            iso["fc"] += 1
            def cfs():
                seq = 1; off = 6
                while off < len(ISO_PAYLOAD):
                    time.sleep(0.005)
                    chunk = ISO_PAYLOAD[off:off+7]; chunk += bytes(7 - len(chunk))
                    P.send([(0x7EA, bytes([0x20 | (seq & 15)]) + chunk, 0)]); iso["cf"] += 1
                    seq += 1; off += 7
            threading.Thread(target=cfs, daemon=True).start()
        else:
            iso["ff"] += 1
            P.send([(0x7EA, bytes([0x10, len(ISO_PAYLOAD)]) + ISO_PAYLOAD[:6], 0)])
bg = {"mode": None, "sent": 0}
def bgloop():
    k = 0
    while bg["mode"] != "stop":
        m = bg["mode"]
        if m == "burst":
            fr = []
            for i in range(30):
                cid, d = REAL[k % len(REAL)]; k += 1; fr.append((cid, bytes(d), 0))
            P.send(fr); bg["sent"] += 30; time.sleep(0.02)
        elif m == "paced":
            cid, d = REAL[k % len(REAL)]; k += 1
            P.send([(cid, bytes(d), 0)]); bg["sent"] += 1; time.sleep(0.0003)
        else: time.sleep(0.05)
threading.Thread(target=bgloop, daemon=True).start()
def phase(name, secs, pmode, reply=False, bgm=None, isotp=False, single=True):
    P.on_frame = None; bg["mode"] = None
    if P.mode != pmode: P.set_mode(pmode)
    r = G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE", 3); time.sleep(0.2)
    P.reset_counts(); G.resp.clear(); G.msgs.clear(); bg["sent"] = 0
    for k in iso: iso[k] = 0
    P.on_frame = responder if reply else None; bg["mode"] = bgm
    d0 = G.wait_diag(); slot = 0
    if single:
        for s in range(4):
            G.cmd(1, {"a":"sub","slot":slot,"i":"0x7DF","d":[2,1,[12,13,5,4][s],0,0,0,0,0],"r":["0x7E8"],"t":30,"int":50}, "SUB_OK"); slot += 1
    if isotp:
        for s in range(2):
            G.cmd(1, {"a":"sub","slot":slot,"i":"0x7E2","d":[2,0x21,[0xC3,0xCF][s],0,0,0,0,0],"r":["0x7EA"],"t":300,"int":100,"isotp":True}, "SUB_OK"); slot += 1
    t_end = time.monotonic() + secs; tecs = []
    while time.monotonic() < t_end:
        d = G.wait_diag()
        if d: tecs.append(d.get("tec"))
    G.cmd(1, {"a":"unsub","slot":"all"}, "UNSUB_ALL"); time.sleep(0.4); bg["mode"] = None; P.on_frame = None
    d1 = G.wait_diag(); c = P.snap()
    gwtx = sum(v for (cid, bus), v in c.items() if cid in (0x7DF, 0x7E2) and bus < 128)
    log("PHASE %s | tec samples %s | bg sent %d | iso %s" % (name, tecs, bg["sent"], dict(iso) if isotp else "-"))
    print("     gw:", dshow(d1, d0), " ".join("%s=%s" % (k, d1[k] - d0.get(k, 0)) for k in ("tx_retry","poll_bad") if d1 and k in d1), flush=True)
    print("     panda saw gw frames %d (%s) | gw lines %s | msgs %s" % (gwtx, {("%X" % k[0]): v for k, v in sorted(c.items()) if k[1] < 128}, dict(G.resp), dict(G.msgs)), flush=True)
    if d1 and d1.get("mode") != "NORMAL": time.sleep(5.3)

SECS = 12
def churn(name):
    """backend-like: 14 subscriptions sent in one burst, then listen/normal flips while polling"""
    if P.mode != 17: P.set_mode(17)
    P.on_frame = responder; G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE", 3); d0 = G.wait_diag(); G.msgs.clear(); G.resp.clear()
    for rnd in range(6):
        for s_ in range(7):
            G.cmd(1, {"a":"sub","slot":s_,"i":"0x7DF","d":[2,1,12+s_,0,0,0,0,0],"r":["0x7E8"],"t":30,"int":50})
            G.cmd(1, {"a":"sub","slot":8+s_,"i":"0x7E2","d":[2,0x21,0xC3,0,0,0,0,0],"r":["0x7EA"],"t":300,"int":100,"isotp":True})
        time.sleep(1.5)
        G.cmd(1, {"a":"mode","m":"listen"}, "CAN_MODE", 3); time.sleep(0.2)
        G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE", 3)
    G.cmd(1, {"a":"unsub","slot":"all"}, "UNSUB_ALL"); time.sleep(0.4); P.on_frame = None
    d1 = G.wait_diag()
    log("PHASE %s |" % name, dshow(d1, d0), "| lines", dict(G.resp), "msgs", dict(G.msgs))
phase("A no ACK (panda silent), 4 single-frame subs", 10, 0)
phase("B ACK only, no replies", SECS, 19)
phase("C replies", SECS, 17, reply=True)
phase("D replies + bg bursts (30 frames/20 ms)", SECS, 17, reply=True, bgm="burst")
phase("E replies + bg paced", SECS, 17, reply=True, bgm="paced")
phase("F ISO-TP 38-byte answers + single + bg paced", SECS, 17, reply=True, bgm="paced", isotp=True)
phase("G ISO-TP only, no bg", SECS, 17, reply=True, isotp=True, single=False)
churn("I subscription bursts + listen/normal flips")
P.set_mode(19)
G.cmd(1, {"a":"mode","m":"normal"}, "CAN_MODE", 3); P.reset_counts(); d0 = G.wait_diag()
for i in range(500):
    G.cmd(1, {"a":"tx","i":"0x7DF","d":[2,1,12,i & 255,0,0,0,0]}); time.sleep(0.004)
time.sleep(0.3); d1 = G.wait_diag()
log("PHASE H raw tx x500 (ACK only): panda saw", {("%X" % k[0]): v for k, v in P.snap().items()}, "|", dshow(d1, d0))
G.cmd(1, {"a":"mode","m":"listen"}, "CAN_MODE", 3); time.sleep(0.3)
log("looptest", G.cmd(0, {"a":"can_looptest","n":50}, "can_looptest", 8))
log("spitest", G.cmd(0, {"a":"can_spitest","n":2000}, "can_spitest", 8))
log("stats", G.cmd(0, {"a":"stats"}, "stats", 3))
bg["mode"] = "stop"
log("panda dbg tail:", repr(P.debug()[-200:]))
