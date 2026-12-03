"""Bench fakes for the arbiter: no radio, no real program.

FakeFlrig     XML-RPC: rig.get_ptt, rig.get_vfo, rig.set_ptt, rig.set_vfo, main.get_version,
              rig.block_unkey (flrig-subspace 8; has_block=False = stock flrig): a PTT
              OFF carrying the blocked label (HTTP User-Agent) is ignored unless that
              label made the current key; labelled_set_ptt() sends one as VarAC would
FakeFldigi    XML-RPC: main.get_trx_state, main.rx_only, main.rx_tx, main.tx, main.rx
FakeSubspace  JSON lines on TCP: STATION.GET_BUSY, TX.GET_ENABLED, TX.SET_ENABLED (with a
              lease), EVENTS.KEEPALIVE; pushes RIG.PTT / TX.COMPLETE / TX.ENABLED, and
              TX.PENDING through pending();
              transmit(frames) drives flrig's PTT the way Subspace does; auto_reply_due()
              is refused while TX is off, exactly as the station refuses a send.
VaracLog      writes VarAC's command-log lines ("27/10/2026 12:47:24 - PTT ON").

Each fake records what the arbiter sent to it, so a scenario can assert on it.
"""

import json
import os
import socket
import socketserver
import sqlite3
import threading
import time
from xmlrpc.server import SimpleXMLRPCRequestHandler, SimpleXMLRPCServer


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class _Rpc(SimpleXMLRPCServer):
    allow_reuse_address = True

    def __init__(self, port):
        super().__init__(("127.0.0.1", port), logRequests=False, allow_none=True)


class _LabelHandler(SimpleXMLRPCRequestHandler):
    """Keeps the request's HTTP User-Agent on the server while the method runs."""

    def do_POST(self):
        self.server.current_ua = self.headers.get("User-Agent", "")
        super().do_POST()


class FakeFlrig:
    """flrig-subspace 8 as far as the arbiter sees it; has_block=False = stock flrig
    (no rig.block_unkey: a fault)."""

    def __init__(self, has_block=True):
        self.port = free_port()
        self.ptt = 0
        self.vfo = 7115000
        self.calls = []
        self.block_label = ""
        self.block_until = 0.0
        self.key_owner = ""
        self.srv = SimpleXMLRPCServer(("127.0.0.1", self.port), requestHandler=_LabelHandler,
                                      logRequests=False, allow_none=True)
        self.srv.current_ua = ""
        self.srv.register_function(lambda: int(self.ptt), "rig.get_ptt")
        self.srv.register_function(lambda: str(self.vfo), "rig.get_vfo")
        self.srv.register_function(self._set_ptt, "rig.set_ptt")
        self.srv.register_function(self._set_vfo, "rig.set_vfo")
        self.srv.register_function(lambda: "fake 1.0", "main.get_version")
        if has_block:
            self.srv.register_function(self._block_unkey, "rig.block_unkey")
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def _block_unkey(self, label, ms):
        ms = int(ms)
        self.calls.append(("block_unkey", (label, ms), time.time()))
        if ms <= 0 or not label:
            self.block_label, self.block_until = "", 0.0
            return 0
        ms = min(ms, 15000)
        self.block_label, self.block_until = label, time.time() + ms / 1000.0
        return ms

    def blocking(self):
        return bool(self.block_label) and time.time() < self.block_until

    def key(self, v, owner):
        """A fake program keys or un-keys the radio directly (its own key, carried out)."""
        self.ptt = int(v)
        self.key_owner = owner if v else ""

    def _set_ptt(self, v):
        v = int(v)
        ua = self.srv.current_ua
        if (not v and self.blocking() and ua == self.block_label
                and self.key_owner and self.key_owner != ua):
            self.calls.append(("set_ptt_ignored", v, time.time()))
            return 0
        self.calls.append(("set_ptt", v, time.time()))
        self.ptt = v
        self.key_owner = (ua or "(no label)") if v else ""
        return 0

    def labelled_set_ptt(self, v, label):
        """A program with this HTTP label sends set_ptt (VarAC: "XML-RPC.NET")."""
        import xmlrpc.client as _xc

        class _T(_xc.Transport):
            user_agent = label
        _xc.ServerProxy("http://127.0.0.1:%d" % self.port, transport=_T()).rig.set_ptt(int(v))

    def _set_vfo(self, v):
        self.calls.append(("set_vfo", int(v), time.time()))
        self.vfo = int(v)
        return 0

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


class FakeFldigi:
    """has_ask=True: the fldigi-subspace of branch study-ask-grant. main.get_tx_ask(lease_ms)
    answers "<state> <waiting> <granted>" and keeps fldigi asking for lease_ms; while it
    asks, start() (the T/R button, a macro) waits for main.tx_grant(serial), or for the
    lease to lapse. has_ask=False: neither method exists (a fault), as in every other fldigi."""

    def __init__(self, flrig=None, has_ask=False):
        self.port = free_port()
        self.flrig = flrig
        self.state = "RX"
        self.rx_only = False
        self.refuse_rx_tx = 0   # answer this many rx_tx requests with a fault
        self.fail_state = 0     # answer this many get_trx_state requests with a fault
        self.calls = []
        self.ask_until = 0.0    # asking lasts until then
        self.serial = 0
        self.waiting = 0        # the serial of the start that waits
        self.granted = 0        # the serial of the granted start, until it ends
        self.starts = []        # (serial, "granted" / "lease lapsed" / "not asked", time)
        self.closed = False
        self.srv = _Rpc(self.port)
        self.srv.register_function(self._get_trx_state, "main.get_trx_state")
        self.srv.register_function(self._rx_only, "main.rx_only")
        self.srv.register_function(self._rx_tx, "main.rx_tx")
        self.srv.register_function(self._tx, "main.tx")
        self.srv.register_function(self._rx, "main.rx")
        if has_ask:
            self.srv.register_function(self._get_tx_ask, "main.get_tx_ask")
            self.srv.register_function(self._tx_grant, "main.tx_grant")
            threading.Thread(target=self._ask_loop, daemon=True).start()
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    # -- ask / grant (study) ------------------------------------------------------
    def _get_tx_ask(self, lease_ms):
        self.ask_until = time.time() + int(lease_ms) / 1000.0
        return "%s %d %d" % (self.state, self.waiting, self.granted)

    def _tx_grant(self, serial):
        self.calls.append(("tx_grant", time.time(), int(serial)))
        if self.waiting == 0 or int(serial) != self.waiting:
            return "not waiting"
        self._go("granted")
        return "granted"

    def _go(self, how):
        serial, self.waiting = self.waiting, 0
        self.granted = serial if how == "granted" else 0
        self.starts.append((serial, how, time.time()))
        self.state = "TX"
        if self.flrig:
            self.flrig.key(1, "fldigi")

    def _ask_loop(self):
        while not self.closed:
            time.sleep(0.02)
            if self.waiting and time.time() > self.ask_until:
                self._go("lease lapsed")     # nobody renews the asking: the start goes ahead

    def start(self):
        """The T/R button or a macro. Returns "refused" (rx_only), "waiting" or "tx"."""
        if self.rx_only:
            self.calls.append(("tx_refused", time.time()))
            return "refused"
        if self.state == "TX":
            return "tx"
        if time.time() < self.ask_until:
            if not self.waiting:             # a repeated start is the same start
                self.serial += 1
                self.waiting = self.serial
            return "waiting"
        self.serial += 1
        self.starts.append((self.serial, "not asked", time.time()))
        self.state = "TX"
        if self.flrig:
            self.flrig.key(1, "fldigi")
        return "tx"

    def end(self):
        """The transmission is over, or the waiting start is given up."""
        self.waiting = 0
        self.granted = 0
        self._rx()

    def _get_trx_state(self):
        if self.fail_state > 0:
            self.fail_state -= 1
            self.calls.append(("state_failed", time.time()))
            raise RuntimeError("get_trx_state failed (bench)")
        return self.state

    def _rx_only(self):
        self.calls.append(("rx_only", time.time()))
        self.rx_only = True
        self._rx()
        return ""

    def _rx_tx(self):
        if self.refuse_rx_tx > 0:
            self.refuse_rx_tx -= 1
            self.calls.append(("rx_tx_refused", time.time()))
            raise RuntimeError("rx_tx refused (bench)")
        self.calls.append(("rx_tx", time.time()))
        self.rx_only = False
        self._rx()
        return ""

    def _tx(self):
        """A macro or the T/R button: refused while rx_only, as in stock fldigi."""
        if self.rx_only:
            self.calls.append(("tx_refused", time.time()))
            return ""
        self.state = "TX"
        if self.flrig:
            self.flrig.key(1, "fldigi")
        return ""

    def _rx(self):
        self.state = "RX"
        if self.flrig:
            self.flrig.key(0, "fldigi")
        return ""

    def close(self):
        self.closed = True
        self.srv.shutdown()
        self.srv.server_close()


class FakeSubspace:
    """Enough of the Subspace TCP API for the arbiter, with the Build 517 TX enable rules.
    has_ask=True: the Subspace of branch study-ask-grant (TX.SET_ASK, TX.ASK, TX.GRANT);
    send() is the operator's Send with the wait for the grant at the key-up.
    has_ask=False: TX.SET_ASK and TX.GRANT get no answer, as any request type the real
    program does not know."""

    def __init__(self, flrig=None, lease_s=300.0, max_connections=1, has_ask=False):
        self.port = free_port()
        self.flrig = flrig
        self.lease_s = lease_s
        self.max_connections = max_connections
        self.has_ask = has_ask
        self.ask_until = 0.0     # asking lasts until then
        self.ask_counter = 0
        self.ask_id = 0          # the message that waits for its grant
        self.granted_id = 0      # the granted message, until it is over
        self.wait_reasons = []   # what the arbiter said the message waits for
        self.sends = []          # (ask_id, "granted" / "lease lapsed" / "not asked", time)
        self.tx_enabled = True
        self.remote = False
        self.reason = ""
        self.lease_t = None
        self.transmitting = False
        self.busy_reason = ""
        self.clients = []
        self.requests = []      # (type, params, time)
        self.refused_sends = 0
        self.sent = []          # messages that went on the air
        self.lock = threading.Lock()
        fake = self

        class Handler(socketserver.StreamRequestHandler):
            def handle(self):
                with fake.lock:
                    if len(fake.clients) >= fake.max_connections:
                        self.wfile.write(b'{"type":"API.ERROR","value":"Connections Full"}\n')
                        return
                    fake.clients.append(self)
                try:
                    for raw in self.rfile:
                        line = raw.strip()
                        if not line:
                            continue
                        try:
                            msg = json.loads(line.decode("utf-8"))
                        except ValueError:
                            continue
                        fake._handle(self, msg)
                finally:
                    with fake.lock:
                        if self in fake.clients:
                            fake.clients.remove(self)

        class Server(socketserver.ThreadingTCPServer):
            allow_reuse_address = True
            daemon_threads = True

        self.srv = Server(("127.0.0.1", self.port), Handler)
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        threading.Thread(target=self._lease_loop, daemon=True).start()

    # -- wire ---------------------------------------------------------------
    def _send_to(self, h, obj):
        try:
            h.wfile.write((json.dumps(obj) + "\n").encode("utf-8"))
            h.wfile.flush()
        except OSError:
            pass

    def push(self, mtype, value="", **params):
        params["_ID"] = -1
        with self.lock:
            cs = list(self.clients)
        for h in cs:
            self._send_to(h, {"type": mtype, "value": value, "params": params})

    def _handle(self, h, msg):
        t = msg.get("type", "")
        p = msg.get("params", {}) or {}
        rid = p.get("_ID", 0)
        self.requests.append((t, dict(p), time.time()))
        if t == "EVENTS.KEEPALIVE":
            self._send_to(h, {"type": "EVENTS.PONG", "params": {"_ID": rid, "UTC": int(time.time() * 1000)}})
        elif t == "STATION.GET_BUSY":
            busy = self.transmitting or bool(self.busy_reason)
            self._send_to(h, {"type": "STATION.BUSY", "value": self.busy_reason, "params": {
                "_ID": rid, "BUSY": busy, "BUSY_REASON": self.busy_reason or ("transmitting" if self.transmitting else ""),
                "PTT": self.transmitting, "ARQ_TX_ACTIVE": self.busy_reason == "arq_tx", "ARQ_RX_ACTIVE": False}})
        elif t == "TX.GET_ENABLED":
            self._send_to(h, {"type": "TX.ENABLED", "params": {
                "_ID": rid, "ENABLED": self.tx_enabled, "REMOTE": self.remote, "REASON": self.reason}})
        elif t == "TX.SET_ENABLED":
            self._set_enabled(h, rid, p)
        elif t in ("TX.SET_ASK", "TX.GRANT"):
            if not self.has_ask:
                return                       # the real program gives no answer to a type it does not know
            if t == "TX.SET_ASK":
                on = bool(p.get("ASK"))
                self.ask_until = time.time() + int(p.get("LEASE_MS", 0)) / 1000.0 if on else 0.0
                self._send_to(h, {"type": "TX.ASKING", "params": {"_ID": rid, "OK": True, "ASK": on}})
            else:
                aid = int(p.get("ASK_ID", 0))
                ok = aid != 0 and aid == self.ask_id
                if ok and p.get("GRANT"):
                    self.granted_id = aid
                elif ok:
                    self.wait_reasons.append(str(p.get("REASON", "")))
                self._send_to(h, {"type": "TX.GRANT", "params": {"_ID": rid, "OK": ok, "ASK_ID": aid}})
        else:
            self._send_to(h, {"type": "API.ERROR", "value": "unknown " + t, "params": {"_ID": rid}})

    def _set_enabled(self, h, rid, p):
        if "ENABLED" not in p:
            self._send_to(h, {"type": "TX.ENABLED", "params": {"_ID": rid, "OK": False, "REASON": "missing",
                                                                "ENABLED": self.tx_enabled, "REMOTE": self.remote}})
            return
        want = bool(p["ENABLED"])
        reason = str(p.get("REASON", "") or "remote command")[:40]
        changed = want != self.tx_enabled
        if changed:
            self._button(want, by_remote=True, reason=reason)
        held = self.remote and not self.tx_enabled
        if held and not want:
            self.reason = reason
            self.lease_t = time.time() + self.lease_s
        self._send_to(h, {"type": "TX.ENABLED", "params": {
            "_ID": rid, "ENABLED": self.tx_enabled, "REMOTE": self.remote, "REASON": self.reason if held else "",
            "HOLD_S": int(self.lease_s) if held else 0, "CHANGED": changed, "OK": True}})

    def _button(self, on, by_remote, reason="", override=False, expired=False):
        """The TX enable button toggled: the one place the event comes from."""
        self.tx_enabled = on
        self.remote = (not on) and by_remote
        self.reason = reason if self.remote else ""
        if on:
            self.lease_t = None
        if not on and self.transmitting:
            self.transmitting = False       # the full halt cuts the message
            if self.flrig:
                self.flrig.key(0, "Hamlib")
        self.push("TX.ENABLED", ENABLED=on, REMOTE=self.remote, REASON=self.reason,
                  OVERRIDE=override, EXPIRED=expired)

    def _lease_loop(self):
        while True:
            time.sleep(0.1)
            if self.lease_t and time.time() > self.lease_t and not self.tx_enabled:
                self._button(True, by_remote=False, expired=True)

    # -- the station's behaviour the scenarios drive -----------------------------
    def operator_click(self, on):
        override = on and self.remote and not self.tx_enabled
        self._button(on, by_remote=False, override=override)

    def transmit(self, frames=2, frame_s=0.6, gap_s=0.3, text="WM8Q: K7RIE SNR +05"):
        """A message of N frames: PTT on/off per frame on flrig, TX.COMPLETE at the end.
        Refused (as the station refuses it) while TX enable is off."""
        if not self.tx_enabled:
            self.refused_sends += 1
            return False
        self.transmitting = True
        self.dropped = False
        for i in range(frames):
            if not self.transmitting:
                return False
            if self.flrig:
                self.flrig.key(1, "Hamlib")
            self.push("RIG.PTT", "on", PTT=True, UTC=int(time.time() * 1000))
            time.sleep(frame_s)
            if self.dropped:
                return False                 # the program stopped during the frame (drop())
            if i == frames - 1:
                self.push("TX.COMPLETE", text, SUBMODE=0, UTC=int(time.time() * 1000))
            if self.flrig:
                self.flrig.key(0, "Hamlib")
            self.push("RIG.PTT", "off", PTT=False, UTC=int(time.time() * 1000))
            if i < frames - 1:
                time.sleep(gap_s)
        self.transmitting = False
        self.sent.append(text)
        return True

    def drop(self):
        """Subspace stops without a word (a crash) and is started again: the connection
        closes, the radio un-keys, nothing of the asking is left."""
        with self.lock:
            cs = list(self.clients)
        self.transmitting = False
        self.dropped = True
        self.ask_until = 0.0
        self.ask_id = 0
        self.granted_id = 0
        for h in cs:
            try:
                h.connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        if self.flrig:
            self.flrig.key(0, "Hamlib")

    def send(self, frames=1, frame_s=0.5, gap_s=0.3, text="WM8Q: K7RIE HELLO", give_up_s=None,
             silent_after_grant=False, at_ask=None, halt_after_grant_s=None, reply_ms=None):
        """The operator's Send in the study Subspace. While the arbiter's asking stands, the
        message's first frame waits for TX.GRANT; a lapsed asking lets it go (as before the
        study); give_up_s = the operator halts the waiting message after that long;
        silent_after_grant = the grant is taken and nothing follows (no key-up, no report);
        at_ask = a scenario's function that is handed the sending of the ask and calls it
        itself (to time the ask against something else);
        halt_after_grant_s = the operator halts the granted message that long after the
        grant, before its key-up: the end report, and 0.2 s later a PTT off although
        nothing was keyed (the program's stopTx2(), station log 2026-11-20 19:14:56);
        reply_ms = the end report carries REPLY_MS (a Subspace with the reply wait): how
        long the message's reply is waited for, 0 = it expects none.
        Returns "refused", "given up", "halted", or how it went out."""
        if not self.tx_enabled:
            self.refused_sends += 1
            return "refused"
        how = "not asked"
        aid = 0
        if self.has_ask and time.time() < self.ask_until:
            self.ask_counter += 1
            aid = self.ask_id = self.ask_counter
            t0 = time.time()
            ask = lambda: self.push("TX.ASK", ASK_ID=aid, ASKING=True, KEYUP_IN_MS=300)
            if at_ask:
                at_ask(ask)
            else:
                ask()
            while True:
                if self.granted_id == aid:
                    how = "granted"
                    break
                if time.time() > self.ask_until:
                    how = "lease lapsed"
                    break
                if give_up_s is not None and time.time() - t0 > give_up_s:
                    self.ask_id = 0
                    self.push("TX.ASK", ASK_ID=aid, ASKING=False)
                    return "given up"
                if not self.tx_enabled:
                    self.ask_id = 0
                    self.push("TX.ASK", ASK_ID=aid, ASKING=False)
                    self.refused_sends += 1
                    return "refused"
                time.sleep(0.01)
            self.ask_id = 0
            if how != "granted":
                self.push("TX.ASK", ASK_ID=aid, ASKING=False)
        self.sends.append((aid, how, time.time()))
        if silent_after_grant and how == "granted":
            self.granted_id = 0
            return how
        if halt_after_grant_s is not None and how == "granted":
            time.sleep(halt_after_grant_s)
            self.granted_id = 0
            self.push("TX.ASK", ASK_ID=aid, ASKING=False)
            time.sleep(0.2)
            self.push("RIG.PTT", "off", PTT=False, UTC=int(time.time() * 1000))
            return "halted"
        done = self.transmit(frames=frames, frame_s=frame_s, gap_s=gap_s, text=text)
        if how == "granted" and (done or self.granted_id == aid):
            self.granted_id = 0
            if reply_ms is None:
                self.push("TX.ASK", ASK_ID=aid, ASKING=False)
            else:
                self.reply_id = aid
                self.push("TX.ASK", ASK_ID=aid, ASKING=False, REPLY_MS=reply_ms)
        return how

    def reply(self, ms):
        """[study] the reply wait of the message last sent: a reply's frame came in (ms more
        from now), or the reply is complete (0)"""
        self.push("TX.REPLY", ASK_ID=self.reply_id, REPLY_MS=ms)

    def pending(self, keyup_in_ms=None):
        """A slotted frame waits for its key-up (keyup_in_ms from now), or stops waiting (None).
        Never while TX is off, as the station."""
        if keyup_in_ms is None:
            self.push("TX.PENDING", PENDING=False)
        elif self.tx_enabled:
            self.push("TX.PENDING", PENDING=True, KEYUP_IN_MS=int(keyup_in_ms))

    def auto_reply_due(self):
        return self.transmit(frames=1, frame_s=0.4, text="auto-reply")

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


class VaracLog:
    """Writes VarAC's VARA command log, one line per event, the station's format,
    and a VarAC.db beside it with the `instance` table as VarAC 16.1 creates it
    (one row: VarAC's own instance)."""

    def __init__(self, path):
        self.path = path
        open(path, "w").close()
        self.db = os.path.join(os.path.dirname(path), "VarAC.db")
        con = sqlite3.connect(self.db)
        con.execute("CREATE TABLE instance (id INTEGER PRIMARY KEY AUTOINCREMENT, guid TEXT, name TEXT, "
                    "comments TEXT, busy INTEGER, busy_last_time TEXT, last_keepalive_time TEXT, "
                    "creation_time TEXT, is_deleted INTEGER, email_gateway_active INTEGER, "
                    "email_gateway_sender_node INTEGER, frequency INTEGER, band TEXT, mode TEXT, gps_nmea TEXT)")
        con.execute("INSERT INTO instance (guid, name, busy, busy_last_time, last_keepalive_time, creation_time, "
                    "is_deleted, email_gateway_active, email_gateway_sender_node, frequency, band, mode) VALUES "
                    "('a1bff5cf-4fb8-44dd-b331-f5dbf941212a', '', 0, '', '', '', 0, 0, 0, 14105000, '20m', 'VARA')")
        con.commit()
        con.close()

    def arbiter_row(self):
        """(busy, last_keepalive_time) of the Arbiter instance row, or None when absent."""
        con = sqlite3.connect(self.db)
        try:
            r = con.execute("SELECT busy, last_keepalive_time FROM instance WHERE name='Arbiter'").fetchone()
        finally:
            con.close()
        return r

    def line(self, kind):
        lt = time.localtime()
        stamp = time.strftime("%d/%m/%Y %H:%M:%S", lt)
        with open(self.path, "a", encoding="utf-8") as f:
            f.write("%s - %s\n" % (stamp, kind))


def free_pair():
    """Two free ports next to each other (VARA: command port, data port = command + 1)."""
    while True:
        p = free_port()
        s = socket.socket()
        try:
            s.bind(("127.0.0.1", p + 1))
        except OSError:
            continue
        finally:
            s.close()
        return p


class _Lines:
    """One TCP connection read as lines that end with CR (VARA's command port)."""

    def __init__(self, sock, answer=None):
        self.sock = sock
        self.lines = []          # (text, time)
        self.raw = b""
        self.answer = answer
        self.open = True
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        buf = b""
        while True:
            try:
                data = self.sock.recv(4096)
            except OSError:
                data = b""
            if not data:
                self.open = False
                return
            self.raw += data
            buf += data
            while b"\r" in buf:
                line, buf = buf.split(b"\r", 1)
                text = line.decode("latin-1").strip()
                if text:
                    self.lines.append((text, time.time()))
                    if self.answer:
                        reply = self.answer(text)
                        if reply:            # an answer function may send its own lines and return None
                            self.say(reply)

    def say(self, text):
        self.sock.sendall(text.encode("latin-1") + b"\r")

    def got(self, text):
        return [t for t, _ in self.lines if t == text]

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


class FakeVara:
    """The VARA modem's three ports for the layer (varac/lever = layer): command, data
    (command + 1) and KISS. Every command line is answered with OK, as VARA does; what
    VARA does on the air (PENDING, PTT ON, CONNECTED ...) the scenario says with say()."""

    def __init__(self):
        self.cmd_port = free_pair()
        self.kiss_port = free_port()
        self.cmd = None          # the layer's command connection (a _Lines)
        self.kiss = None
        self.closed = False
        self.servers = []
        for port, name in ((self.cmd_port, "cmd"), (self.cmd_port + 1, "data"), (self.kiss_port, "kiss")):
            srv = socket.socket()
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", port))
            srv.listen(2)
            self.servers.append(srv)
            threading.Thread(target=self._accept, args=(srv, name), daemon=True).start()

    def _accept(self, srv, name):
        while not self.closed:
            try:
                sock, _ = srv.accept()
            except OSError:
                return
            if name == "cmd":
                self.cmd = _Lines(sock, answer=lambda text: "OK")
            elif name == "kiss":
                self.kiss = _Lines(sock)
            else:
                self.data = _Lines(sock)

    def say(self, text):
        self.cmd.say(text)

    def got(self, text):
        return self.cmd.got(text) if self.cmd else []

    def close(self):
        self.closed = True
        for srv in self.servers:
            srv.close()
        for c in (self.cmd, self.kiss, getattr(self, "data", None)):
            if c:
                c.close()


class FakeVarac:
    """VarAC's three connections to the modem, made to the layer's ports, with the two
    LISTEN lines VarAC sends when it connects."""

    def __init__(self, cmd_port, kiss_port):
        self.cmd = _Lines(self._dial(cmd_port))
        self.data = _Lines(self._dial(cmd_port + 1))
        self.kiss = _Lines(self._dial(kiss_port))
        self.cmd.say("LISTEN ON")
        self.cmd.say("LISTEN CQ")

    @staticmethod
    def _dial(port):
        sock = socket.create_connection(("127.0.0.1", port), 3.0)
        sock.settimeout(None)
        return sock

    def say(self, text):
        self.cmd.say(text)

    def got(self, text):
        return self.cmd.got(text)

    def close(self):
        for c in (self.cmd, self.data, self.kiss):
            c.close()
