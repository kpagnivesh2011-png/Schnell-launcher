#!/usr/bin/env python3
"""Minimal reimplementation of launcher-ipc v1 (include/launcher/ipc.h):
HELLO/HELLO_ACK, QUERY/RESULTS, PING/STATUS over a Unix socket.
Used to measure daemon-backed search latency WITHOUT the GUI render path
(labelled backend-only in the report; never mixed with end-to-end numbers).
"""
import socket, struct, time

T_HELLO, T_HELLO_ACK, T_QUERY, T_RESULTS, T_PING, T_STATUS = 1, 2, 3, 4, 8, 9
RESULT_TYPES = {0: "application", 1: "file", 2: "directory", 3: "calculator", 4: "web"}

def _frame(t, gen, body=b""):
    payload = struct.pack(">BBHQ", t, 1, 0, gen) + body
    return struct.pack(">I", len(payload)) + payload

def _s(text):
    b = text.encode() if isinstance(text, str) else text
    return struct.pack(">I", len(b)) + b

class DaemonIPC:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(10)
        self.sock.connect(path)
        self.f = self.sock.makefile("rb")
        self.gen = 10
        self.sock.sendall(_frame(T_HELLO, 0, struct.pack(">I", 8)))
        t, g, body = self._read()
        assert t == T_HELLO_ACK, f"expected HELLO_ACK got {t}"
        self.max_results = struct.unpack(">I", body[:4])[0]

    def _read(self):
        hdr = b""
        while len(hdr) < 4:
            chunk = self.f.read(4 - len(hdr))
            if not chunk: raise EOFError("daemon closed connection")
            hdr += chunk
        n = struct.unpack(">I", hdr)[0]
        data = b""
        while len(data) < n:
            chunk = self.f.read(n - len(data))
            if not chunk: raise EOFError("daemon closed mid-frame")
            data += chunk
        t, ver, res, gen = struct.unpack(">BBHQ", data[:12])
        return t, gen, data[12:]

    def query(self, text):
        """Returns (latency_ms, generation, [(type,title,subtitle,text), ...])"""
        self.gen += 1
        gen = self.gen
        t0 = time.monotonic()
        self.sock.sendall(_frame(T_QUERY, gen, _s(text)))
        while True:
            t, g, body = self._read()
            if t == T_RESULTS and g == gen: break
            if t == T_RESULTS: continue  # superseded generation: drop, keep waiting for ours
            raise RuntimeError(f"unexpected frame type={t} gen={g}")
        dt = (time.monotonic() - t0) * 1000
        cnt = struct.unpack(">I", body[:4])[0]; off = 4; out = []
        for _ in range(cnt):
            typ = body[off]; cid = struct.unpack(">Q", body[off+4:off+12])[0]; off += 12
            strs = []
            for _ in range(3):
                ln = struct.unpack(">I", body[off:off+4])[0]; off += 4
                strs.append(body[off:off+ln].decode("utf8", "replace")); off += ln
            out.append((RESULT_TYPES.get(typ, str(typ)), strs[0], strs[1], strs[2], cid))
        return dt, gen, out

    def query_submit_only(self, text):
        self.gen += 1
        self.sock.sendall(_frame(T_QUERY, self.gen, _s(text)))
        return self.gen

    def query_wait_gen(self, gen, timeout_s=10):
        self.sock.settimeout(timeout_s)
        t0 = time.monotonic()
        gens_seen = []
        while True:
            t, g, body = self._read()
            if t == T_RESULTS:
                gens_seen.append(g)
                if g == gen:
                    return (time.monotonic() - t0) * 1000, gens_seen

    def status(self):
        self.gen += 1
        self.sock.sendall(_frame(T_PING, self.gen))
        while True:
            t, g, body = self._read()
            if t == T_STATUS and g == self.gen: break
        entries, snapgen, cands, state, watches = struct.unpack(">QQIII", body[:28])
        return {"entries": entries, "snapshot_gen": snapgen, "candidates": cands,
                "state": state, "watches": watches}

    def close(self):
        try: self.sock.close()
        except Exception: pass
