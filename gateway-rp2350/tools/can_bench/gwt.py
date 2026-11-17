#!/usr/bin/env python3
"""Gateway <-> panda CAN bench harness (car OFF only). Runs a plan file (python) with helpers."""
import sys, time, json, threading, ctypes, importlib.util, collections, struct
import serial

GW = "/dev/serial/by-id/usb-Cyberpunk_Prius_Prius_Gateway_E6637C05E7656B39-if00"
spec = importlib.util.spec_from_file_location("panda_can", "/home/user/cyberpunk/cyberpunk_computer/io/panda_can.py")
pc = importlib.util.module_from_spec(spec); sys.modules["panda_can"] = pc; spec.loader.exec_module(pc)

T0 = time.monotonic()
def log(*a):
    print("[%7.2f]" % (time.monotonic() - T0), *a, flush=True)

class Panda:
    def __init__(self):
        self.usb = pc.LibusbPanda()
        if not self.usb.open(): raise SystemExit("no panda")
        self.lib = self.usb._lib; self.h = self.usb._handle
        self.counts = collections.Counter(); self.bus_counts = collections.Counter()
        self.total = 0; self.on_frame = None; self.run = True; self.mode = None
        self.fmt = None; self.tail = b""; self.badbuf = 0; self.lock = threading.Lock()
        self.last = {}
        self.usb.control_out(pc.REQ_POWER_SAVE, 0, 0)
        self.usb.control_out(pc.REQ_HEARTBEAT, 0, 0)
        threading.Thread(target=self._hb, daemon=True).start()
        threading.Thread(target=self._rd, daemon=True).start()
    def ident(self):
        fw = self.usb.control_in(pc.REQ_VERSION, 0, 0, 0x40).split(b"\0")[0]
        vers = self.usb.control_in(pc.REQ_PACKET_VERSIONS, 0, 0, 16)
        return fw, vers.hex()
    def set_mode(self, m):
        self.usb.control_out(pc.REQ_SAFETY_MODE, m, 0, 15000); self.mode = m
        self.usb.control_out(pc.REQ_POWER_SAVE, 0, 0)
        time.sleep(0.3)
    def health(self):
        raw = self.usb.control_in(pc.REQ_HEALTH, 0, 0, 64)
        return pc.parse_health(raw, "v9")
    def _hb(self):
        while self.run:
            try: self.usb.control_out(pc.REQ_HEARTBEAT, 0, 0)
            except Exception as e: log("panda hb err", e)
            time.sleep(0.4)
    def _rd(self):
        while self.run:
            try: data = self.usb.bulk_read(timeout_ms=20)
            except Exception as e:
                log("panda rd err", e); time.sleep(0.2); continue
            if not data: continue
            try: frames = pc.unpack_can_buffer_v2(data)
            except Exception:
                self.badbuf += 1; continue
            now = time.monotonic()
            for cid, payload, bus in frames:
                with self.lock:
                    self.counts[(cid, bus)] += 1; self.total += 1
                    self.last[(cid, bus)] = payload
                cb = self.on_frame
                if cb: cb(cid, payload, bus, now)
    def reset_counts(self):
        with self.lock: self.counts.clear(); self.total = 0
    def snap(self):
        with self.lock: return dict(self.counts)
    def send(self, frames):
        buf = pc.pack_can_buffer_v2(frames)
        arr = (ctypes.c_ubyte * len(buf)).from_buffer_copy(buf); got = ctypes.c_int(0)
        rc = self.lib.libusb_bulk_transfer(self.h, 0x03, arr, len(buf), ctypes.byref(got), 200)
        return rc
    def debug(self):
        out = b""
        for _ in range(200):
            try: r = self.usb.control_in(0xE0, 0, 0, 0x40)
            except Exception as e: break
            if not r: break
            out += r
        return out.decode("ascii", "replace")
    def close(self):
        self.run = False; time.sleep(0.5)
        try: self.usb.exit()
        except Exception: pass

class Gateway:
    def __init__(self):
        self.ser = serial.Serial(GW, 1_000_000, timeout=0.05)
        self.lines = collections.deque(maxlen=20000); self.run = True
        self.diag = None; self.cv = threading.Condition(); self.verbose = False
        self.msgs = collections.Counter(); self.resp = collections.Counter()
        threading.Thread(target=self._rd, daemon=True).start()
    def _rd(self):
        while self.run:
            try: raw = self.ser.readline()
            except Exception as e:
                log("gw rd err", e); time.sleep(0.2); continue
            if not raw: continue
            try: o = json.loads(raw)
            except ValueError: continue
            d = o.get("d", {})
            if o.get("id") == 0:
                if d.get("msg") == "GW_HB": continue
                if "can_diag" in d: self.diag = d["can_diag"]
                elif d.get("msg"):
                    self.msgs[d["msg"]] += 1
                    if d["msg"] not in ("SUB_OK",): log("GW:", json.dumps(d))
                else: log("GW:", json.dumps(d))
            elif o.get("id") == 1:
                self.resp["err" if "err" in d else d.get("a", "?")] += 1
                if self.verbose: log("GW1:", json.dumps(d))
            with self.cv:
                self.lines.append(o); self.cv.notify_all()
    def cmd(self, dev, d, wait_key=None, timeout=3.0):
        with self.cv: n0 = len(self.lines); self.lines.clear()
        self.ser.write((json.dumps({"id": dev, "d": d}, separators=(",", ":")) + "\n").encode())
        if not wait_key: return None
        t_end = time.monotonic() + timeout
        with self.cv:
            while time.monotonic() < t_end:
                for o in list(self.lines):
                    dd = o.get("d", {})
                    if wait_key in dd or dd.get("msg") == wait_key: return dd
                self.cv.wait(0.1)
        return None
    def peek(self):
        r = self.cmd(0, {"a": "can_peek"}, "can_peek", 2.0)
        return r["can_peek"] if r else None
    def wait_diag(self, timeout=6.5):
        self.diag = None; t_end = time.monotonic() + timeout
        while self.diag is None and time.monotonic() < t_end: time.sleep(0.05)
        return self.diag
    def close(self):
        self.run = False; time.sleep(0.2); self.ser.close()

def stuffed_bits(can_id, data):
    """bits SOF..CRC (incl. stuff bits) of a standard data frame"""
    bits = [0] + [(can_id >> i) & 1 for i in range(10, -1, -1)] + [0, 0, 0] + [(len(data) >> i) & 1 for i in range(3, -1, -1)]
    for b in data: bits += [(b >> i) & 1 for i in range(7, -1, -1)]
    crc = 0
    for b in bits:
        nxt = b ^ ((crc >> 14) & 1); crc = (crc << 1) & 0x7FFF
        if nxt: crc ^= 0x4599
    bits += [(crc >> i) & 1 for i in range(14, -1, -1)]
    n = 0; run = 0; last = None
    for b in bits:
        if b == last: run += 1
        else: run = 1; last = b
        n += 1
        if run == 5:
            n += 1; last = 1 - b; run = 1
    return n

DK = ("mode","tec","rec","eflg","req","resp","to","txerr","isotp_err","other","resync","tx_blocked","mloa","berr","tx_to","busoff","tec_up","rxovr","garbled","badst","fc_to","quiet","reinit","mode_fix")
def dshow(d, p=None):
    if not d: return "no diag"
    s = []
    for k in DK:
        if k not in d: continue
        v = d[k]
        if p and isinstance(v, int) and k not in ("tec","rec","quiet") : v = v - p.get(k, 0)
        s.append("%s=%s" % (k, v))
    return " ".join(s)

if __name__ == "__main__":
    plan = open(sys.argv[1]).read()
    P = Panda(); G = None
    try:
        log("panda", P.ident())
        G = Gateway()
        exec(compile(plan, sys.argv[1], "exec"), globals())
    finally:
        try:
            if G:
                G.cmd(1, {"a": "unsub", "slot": "all"}); time.sleep(0.1)
                G.cmd(1, {"a": "mode", "m": "listen"}, "CAN_MODE", 2.0); time.sleep(0.2)
                log("final gw peek", G.peek())
        except Exception as e: log("gw cleanup err", e)
        try:
            P.on_frame = None
            P.set_mode(0); h = P.health(); log("final panda safety_mode", h.safety_mode if h else None)
        except Exception as e: log("panda cleanup err", e)
        P.close()
        if G: G.close()
