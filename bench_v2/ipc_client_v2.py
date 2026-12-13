#!/usr/bin/env python3
"""IPC v1 client (v2): same wire format as bench_compare/ipc_client.py
plus parsing of the appended catalogue-completeness extension on
RESULTS and STATUS (absent fields default to state=0/unknown).
Used only for the SEARCH_IMPROVEMENTS measurements; the original
bench_compare client/data are untouched."""
import socket, struct, time

T_HELLO, T_HELLO_ACK, T_QUERY, T_RESULTS, T_PING, T_STATUS = 1, 2, 3, 4, 8, 9
RESULT_TYPES = {0: "application", 1: "file", 2: "directory", 3: "calculator", 4: "web"}
CATALOGUE_STATES = {0: "not_initialized", 1: "initializing", 2: "partial", 3: "ready", 4: "failed"}


def _frame(t, gen, body=b""):
    payload = struct.pack(">BBHQ", t, 1, 0, gen) + body
    return struct.pack(">I", len(payload)) + payload


def _s(text):
    b = text.encode() if isinstance(text, str) else text
    return struct.pack(">I", len(b)) + b


class DaemonIPCV2:
    def __init__(self, path, timeout=10):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(path)
        self.f = self.sock.makefile("rb")
        self.gen = 10
        # STATUS pushes may arrive unsolicited (after HELLO); collect them.
        self.pushed_statuses = []
        self.sock.sendall(_frame(T_HELLO, 0, struct.pack(">I", 8)))
        # Read until HELLO_ACK, recording any STATUS seen en route.
        while True:
            t, g, body = self._read()
            if t == T_STATUS:
                self.pushed_statuses.append(self._parse_status(body))
                continue
            assert t == T_HELLO_ACK, f"expected HELLO_ACK got {t}"
            break
        self.max_results = struct.unpack(">I", body[:4])[0]

    def _read(self):
        hdr = b""
        while len(hdr) < 4:
            chunk = self.f.read(4 - len(hdr))
            if not chunk:
                raise EOFError("daemon closed connection")
            hdr += chunk
        n = struct.unpack(">I", hdr)[0]
        data = b""
        while len(data) < n:
            chunk = self.f.read(n - len(data))
            if not chunk:
                raise EOFError("daemon closed mid-frame")
            data += chunk
        t, ver, res, gen = struct.unpack(">BBHQ", data[:12])
        return t, gen, data[12:]

    def _parse_status(self, body):
        entries, snapgen, cands, state, watches = struct.unpack(">QQIII", body[:28])
        out = {"entries": entries, "snapshot_gen": snapgen, "candidates": cands,
               "state": state, "watches": watches,
               "catalogue_state": 0, "catalogue_revision": 0, "pending_count": 0,
               "catalogue_state_name": "not_initialized(assumed-old-daemon)"}
        if len(body) >= 28 + 4 + 8 + 4:
            cs, rev, pend = struct.unpack(">IQI", body[28:44])
            out["catalogue_state"] = cs
            out["catalogue_revision"] = rev
            out["pending_count"] = pend
            out["catalogue_state_name"] = CATALOGUE_STATES.get(cs, f"?{cs}")
        return out

    def query(self, text):
        """Returns (latency_ms, generation, results, completeness) where
        results are (type,title,subtitle,text,candidate_id) and
        completeness is (state,revision,candidate_count) or None."""
        self.gen += 1
        gen = self.gen
        t0 = time.monotonic()
        self.sock.sendall(_frame(T_QUERY, gen, _s(text)))
        while True:
            t, g, body = self._read()
            if t == T_STATUS:
                self.pushed_statuses.append(self._parse_status(body))
                continue
            if t == T_RESULTS and g == gen:
                break
            if t == T_RESULTS:
                continue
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
        completeness = None
        if len(body) >= off + 16:
            cs, rev, cc = struct.unpack(">IQI", body[off:off+16])
            completeness = (cs, rev, cc)
        return dt, gen, out, completeness

    def status(self):
        self.gen += 1
        self.sock.sendall(_frame(T_PING, self.gen))
        while True:
            t, g, body = self._read()
            if t == T_STATUS and g == self.gen:
                return self._parse_status(body)
            if t == T_STATUS:
                self.pushed_statuses.append(self._parse_status(body))
                continue

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass
