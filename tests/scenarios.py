#!/usr/bin/env python3
"""The acceptance checks for the arbiter, run against the bench fakes. No radio,
no real program.

    ARBITER_BIN=build/arbiter python3 tests/scenarios.py        all of them
    ARBITER_BIN=build/arbiter python3 tests/scenarios.py 17 31  only these

The checks read the fakes' records and the arbiter's log file, never the
program's internals.

Since 1.0.12 the arbiter has one method (ask / grant, and the layer between
VarAC and VARA). The scenarios of the hold method (1 to 4, 6, 8 to 15) and the
Python arbiter they also ran against are gone with it; 5, 7 and 16 test things
that are still there (the dial line, "Connections Full") and were kept. The
numbers of the others did not change.
"""

import os
import signal
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, ROOT)
sys.path.insert(0, HERE)

from fakes import (FakeFlrig, FakeFldigi, FakeSubspace, FakeVara, FakeVarac,   # noqa: E402
                   free_pair, free_port)

BIN = os.environ.get("ARBITER_BIN", "")
if BIN:
    # The test arbiter runs under another process name. Under the name "arbiter" CAT Watch
    # reports "2 copies of the Arbiter" at a station whose own Arbiter runs (WM8Q 2026-11-22,
    # three times), and the station launcher's check for a running Arbiter finds it.
    _named = os.path.join(os.path.dirname(os.path.abspath(BIN)), "bench-test-arb")
    if not os.path.exists(_named):
        os.symlink(os.path.abspath(BIN), _named)
    BIN = _named
POLL_MS = 50          # bench: faster than the field default of 200
FRAME_GAP_S = 0.8     # bench: the fake's gap between frames is 0.3 s


class Bench:
    """Fakes plus one arbiter, the binary as a subprocess."""

    def __init__(self, lease_s=300.0, max_connections=2, holds=("on", "on", "on"), extra_ini="",
                 varac_extra="", subspace_ask=False, fldigi_ask=False, layer=False):
        """subspace_ask / fldigi_ask: that fake is a program that can ask.
        layer: the scenario uses VarAC (connect_varac()) and the fake VARA. The arbiter's
        layer is always there since 1.0.12, so its ports are always set to free ones: the
        bench never takes 8300 / 8301 / 8100, which a station's own Arbiter may hold."""
        del layer
        self.dir = tempfile.mkdtemp(prefix="arbiter-bench-")
        self.flrig = FakeFlrig()
        self.fldigi = FakeFldigi(self.flrig, has_ask=fldigi_ask)
        self.subspace = FakeSubspace(self.flrig, lease_s=lease_s, max_connections=max_connections,
                                     has_ask=subspace_ask)
        self.varac = None
        self.vara = FakeVara()
        self.layer_port = free_pair()
        self.layer_kiss = free_port()
        varac_extra += ("layer_port = %d\nlayer_kiss_port = %d\n"
                        "layer_vara_port = %d\nlayer_vara_kiss_port = %d\n"
                        % (self.layer_port, self.layer_kiss, self.vara.cmd_port, self.vara.kiss_port))
        self.ini = os.path.join(self.dir, "arbiter.ini")
        self.logfile = os.path.join(self.dir, "arbiter.log")
        with open(self.ini, "w") as f:
            # only the overrides: the arbiter reads its built-in defaults first
            f.write("[ports]\nflrig_port = %d\nsubspace_port = %d\nfldigi_port = %d\n" % (
                self.flrig.port, self.subspace.port, self.fldigi.port))
            f.write("\n[holds]\nsubspace = %s\nfldigi = %s\nvarac = %s\n" % holds)
            f.write("\n[timing]\npoll_ms = %d\nsubspace_frame_gap_s = %s\nreconnect_s = 0.5\nstate_poll_s = 0.5\n"
                    % (POLL_MS, FRAME_GAP_S))
            f.write(extra_ini)
            f.write("\n[varac]\n")
            f.write(varac_extra)
        self.proc = None

    # -- life cycle -------------------------------------------------------------
    def start(self, wait_connected=True):
        self.proc = subprocess.Popen([BIN, "--console", "--ini", self.ini],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if wait_connected:
            wait_for(lambda: self.logged("Subspace: connected") and self.logged("fldigi: connected")
                     and self.logged("flrig: connected"), 6.0)
            time.sleep(0.3)

    def stop_arbiter(self, hard=False):
        """Clean close (window close / SIGTERM), or a hard kill."""
        if self.proc and self.proc.poll() is None:
            if hard:
                self.proc.kill()
            else:
                self.proc.send_signal(signal.SIGTERM)
            self.proc.wait(8.0)

    def connect_varac(self):
        """VarAC connects to the layer (its three connections and its two LISTEN lines)."""
        self.varac = FakeVarac(self.layer_port, self.layer_kiss)
        ok = wait_for(lambda: self.logged("layer: KISS: connected to VARA") and
                      len(self.vara.got("LISTEN CQ")) == 1, 4.0)
        time.sleep(0.2)
        return ok

    def stop(self):
        self.stop_arbiter()
        for f in (self.varac, self.vara, self.subspace, self.fldigi, self.flrig):
            if f:
                f.close()

    # -- what the arbiter did, read from its log --------------------------------------
    def log_lines(self):
        try:
            with open(self.logfile, encoding="utf-8") as f:
                return [l.rstrip("\n") for l in f]
        except OSError:
            return []

    def logged(self, text):
        return any(text in l for l in self.log_lines())

    def held(self, name):
        """True after the last 'disabled' line for that program without a later release."""
        state = False
        for l in self.log_lines():
            if ("  %s: " % name) not in l:
                continue
            body = l.split("  %s: " % name, 1)[1]
            if body.startswith("disabled ("):
                state = True
            elif body.startswith("released"):
                state = False
        return state

    def set_enabled_requests(self):
        return [(p.get("ENABLED"), p.get("REASON")) for t, p, _ in self.subspace.requests if t == "TX.SET_ENABLED"]


def wait_for(cond, timeout, step=0.02):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if cond():
            return True
        time.sleep(step)
    return cond()


def check(ok, what, fails):
    print("   %s  %s" % ("ok  " if ok else "FAIL", what))
    if not ok:
        fails.append(what)


# ----------------------------------------------------------------------------

def scenario_5():
    """The dial moves during a VARA link: no action, one log line."""
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True)
    fails = []
    try:
        b.start()
        check(b.connect_varac(), "VarAC connected through the layer", fails)
        b.vara.say("CONNECTED WM8Q K9RXX 500")
        check(wait_for(lambda: b.logged("VarAC: link open"), 3.0), "VARA link open", fails)
        b.flrig.vfo = 7110000
        # the dial is read once a second; with no RIG.FREQ from Subspace the line waits 2 s for one
        wait_for(lambda: b.logged("dial 7110000"), 4.0)
        time.sleep(0.5)
        check(all(c[0] != "set_vfo" and c[0] != "set_ptt" for c in b.flrig.calls), "arbiter touched nothing on flrig", fails)
        dial = [l for l in b.log_lines() if "dial 7110000" in l]
        check(len(dial) == 1 and "VARA link" in dial[0], "dial change logged once, with the link noted", fails)
        b.vara.say("DISCONNECTED")
        check(wait_for(lambda: b.logged("VarAC: link closed"), 3.0), "VARA link closed", fails)
    finally:
        b.stop()
    return fails


def scenario_7():
    """Subspace 'Connections Full': plain-words status, retry, and asked to ask once a slot opens."""
    b = Bench(max_connections=0, subspace_ask=True, fldigi_ask=True)
    fails = []
    try:
        b.start(wait_connected=False)
        check(wait_for(lambda: b.logged("raise 'TCP max connections'"), 5.0), "refusal reported in plain words", fails)
        check(not b.logged("Subspace: asks before it transmits"), "nothing is known of Subspace while it refuses", fails)
        b.subspace.max_connections = 2
        check(wait_for(lambda: b.logged("Subspace: connected"), 5.0), "reconnected once a slot opened", fails)
        check(wait_for(lambda: b.logged("Subspace: asks before it transmits"), 4.0), "asked to ask after the reconnect", fails)
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: len(b.subspace.sends) == 1 and b.subspace.sends[0][1] == "granted", 2.0),
              "its message is granted", fails)
        t.join(8.0)
    finally:
        b.stop()
    return fails


def scenario_16():
    """[dial] A dial change is Subspace's when its RIG.FREQ comes within 2 s either side of the
    arbiter's dial reading (W1NEM 12 Nov 21:00:29: read first, logged "program unknown")."""
    b = Bench()
    fails = []
    dial = lambda hz: [l for l in b.log_lines() if "flrig: dial %d " % hz in l]
    try:
        b.start()
        time.sleep(1.2)                       # the starting dial has been read
        b.subspace.push("RIG.FREQ", DIAL=3564000)
        time.sleep(0.2)
        b.flrig.vfo = 3564000                 # RIG.FREQ first, dial reading after
        check(wait_for(lambda: dial(3564000), 3.0), "dial change logged (RIG.FREQ first)", fails)
        check(dial(3564000) and dial(3564000)[0].endswith("(Subspace)"), "credited to Subspace", fails)
        time.sleep(2.5)
        b.flrig.vfo = 7115000                 # dial reading first, RIG.FREQ 1.3 s later
        time.sleep(1.3)
        b.subspace.push("RIG.FREQ", DIAL=7115000)
        check(wait_for(lambda: dial(7115000), 3.0), "dial change logged (RIG.FREQ after)", fails)
        check(dial(7115000) and dial(7115000)[0].endswith("(Subspace)"), "credited to Subspace, not 'program unknown'", fails)
        time.sleep(2.5)
        b.flrig.vfo = 14078000                # no RIG.FREQ at all
        check(wait_for(lambda: dial(14078000), 4.0), "dial change logged (no RIG.FREQ)", fails)
        check(dial(14078000) and dial(14078000)[0].endswith("(program unknown)"), "program unknown", fails)
        check(len(dial(3564000)) == 1 and len(dial(7115000)) == 1, "each change logged once", fails)
    finally:
        b.stop()
    return fails


# ----------------------------------------------------------------------------
# [study] ask / grant and the layer: branch study-ask-grant, the C++ arbiter only

def _study_skip():
    print("   skipped: ask / grant and the layer are in the C++ arbiter only (set ARBITER_BIN)")
    return []


def _asking(b, subspace=True, fldigi=True):
    return wait_for(lambda: (not subspace or b.logged("Subspace: asks before it transmits")) and
                    (not fldigi or b.logged("fldigi: asks before it transmits")), 4.0)


def _send(b, **kw):
    t = threading.Thread(target=b.subspace.send, kwargs=kw, daemon=True)
    t.start()
    return t


def scenario_17():
    """Both programs ask. fldigi's start waits for Subspace's message; Subspace's next message
    waits for fldigi's transmission, and for the radio to un-key after it."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True)
    fails = []
    try:
        b.start()
        check(_asking(b), "the arbiter finds that both programs ask", fails)
        t = _send(b, frames=2, frame_s=0.6, gap_s=0.3)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0) and b.subspace.sends[0][1] == "granted",
              "radio free: Subspace's message is granted and keys", fails)
        check(b.fldigi.start() == "waiting", "fldigi's start waits inside fldigi", fails)
        check(wait_for(lambda: b.logged("fldigi: waits (Subspace TX)"), 2.0), "the arbiter says what fldigi waits for", fails)
        t.join()
        off_t = time.time()
        check(b.fldigi.state == "RX", "fldigi did not start during Subspace's message", fails)
        check(wait_for(lambda: b.fldigi.state == "TX", 3.0) and b.fldigi.starts[-1][1] == "granted",
              "fldigi starts by the grant after Subspace's message", fails)
        waited = time.time() - off_t
        check(waited >= FRAME_GAP_S - 0.15, "%.2f s after Subspace's last PTT off (frame gap %.1f s)" % (waited, FRAME_GAP_S), fails)
        t = _send(b, frames=1, frame_s=0.5)
        check(wait_for(lambda: b.subspace.wait_reasons == ["fldigi TX"], 2.0), "Subspace's next message waits, told 'fldigi TX'", fails)
        time.sleep(0.5)
        check(b.flrig.key_owner == "fldigi" and len(b.subspace.sends) == 1, "Subspace does not key during fldigi's transmission", fails)
        # fldigi reports RX before its PTT off reaches the radio (measured: about 1 s)
        b.fldigi.waiting = b.fldigi.granted = 0
        b.fldigi.state = "RX"
        check(wait_for(lambda: b.logged("fldigi: transmission over (start "), 2.0) and
              not any("fldigi: transmission over" in l for l in b.log_lines()[:[i for i, l in enumerate(b.log_lines()) if "fldigi: granted" in l][0]]),
              "the end of fldigi's granted transmission is logged, after its grant", fails)
        check(wait_for(lambda: b.subspace.wait_reasons[-1] == "radio keyed", 2.0), "fldigi reports RX, radio still keyed: Subspace told 'radio keyed'", fails)
        time.sleep(0.4)
        check(len(b.subspace.sends) == 1, "no grant onto a keyed radio", fails)
        b.flrig.key(0, "fldigi")
        check(wait_for(lambda: len(b.subspace.sends) == 2, 2.0) and b.subspace.sends[-1][1] == "granted",
              "granted when the radio is un-keyed", fails)
        t.join()
        check(wait_for(lambda: b.logged("Subspace: transmission over (message 2"), 2.0), "Subspace's end report arrives", fails)
        check(not b.set_enabled_requests() and not b.fldigi.rx_only and not b.logged("fldigi: disabled"),
              "neither program's own switch was thrown", fails)
    finally:
        b.stop()
    return fails


def scenario_18():
    """The layer and a Subspace that asks: a message waits for a VARA link to end; VarAC is held
    with BUSY ON / LISTEN OFF during Subspace's message; VarAC's kept CONNECT goes on after it."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    try:
        b.start()
        check(b.connect_varac(), "VarAC reaches VARA through the layer, its LISTEN lines passed on", fails)
        check(_asking(b), "the arbiter finds that both programs ask", fails)
        b.vara.say("CONNECTED WM8Q K9AVT 500")
        check(wait_for(lambda: b.logged("VarAC: link open"), 2.0), "VARA link seen in the layer's traffic", fails)
        t = _send(b, frames=1, frame_s=0.8)
        check(wait_for(lambda: b.subspace.wait_reasons == ["VARA link"], 2.0), "Subspace's message waits, told 'VARA link'", fails)
        time.sleep(0.4)
        check(not b.subspace.sends and b.flrig.ptt == 0, "nothing keyed during the link", fails)
        check(not b.set_enabled_requests() and not b.fldigi.rx_only, "no switch thrown in programs that ask", fails)
        b.vara.say("DISCONNECTED")
        t0 = time.time()
        check(wait_for(lambda: len(b.subspace.sends) == 1, 2.0), "granted after DISCONNECTED", fails)
        if b.subspace.sends:
            check(b.subspace.sends[0][2] - t0 < 0.3, "within %.2f s of it" % (b.subspace.sends[0][2] - t0), fails)
        check(wait_for(lambda: b.varac.got("BUSY ON") and b.vara.got("LISTEN OFF"), 1.0),
              "during Subspace's message VarAC is told BUSY ON, VARA LISTEN OFF", fails)
        b.varac.say("CONNECT WM8Q K9AVT")
        time.sleep(0.3)
        check(not b.vara.got("CONNECT WM8Q K9AVT") and b.logged("kept back until the release: CONNECT WM8Q K9AVT"),
              "VarAC's CONNECT is kept back", fails)
        t.join()
        check(wait_for(lambda: b.vara.got("CONNECT WM8Q K9AVT"), 3.0), "passed on to VARA after Subspace's message", fails)
        check(wait_for(lambda: len(b.varac.got("BUSY OFF")) == 1, 1.0) and len(b.vara.got("LISTEN ON")) == 2
              and len(b.vara.got("LISTEN CQ")) == 2, "VarAC told BUSY OFF, VARA given VarAC's LISTEN lines again", fails)
        t = _send(b, frames=1, frame_s=0.3)
        check(wait_for(lambda: b.subspace.wait_reasons[-1:] == ["VARA TX"], 2.0), "the passed CONNECT makes Subspace's next message wait ('VARA TX')", fails)
        b.vara.say("DISCONNECTED")
        check(wait_for(lambda: len(b.subspace.sends) == 2, 2.0), "granted when VARA says DISCONNECTED", fails)
        t.join()
        b.stop_arbiter()
        check(wait_for(lambda: not b.varac.cmd.open, 3.0), "arbiter closed: VarAC's connection to VARA is closed", fails)
    finally:
        b.stop()
    return fails


def scenario_19():
    """[1.0.12] Programs that cannot ask: a fault said once each. They are NOT held (no TX
    switch, no receive-only): during a VARA link nothing of theirs is switched off. Their
    transmitting is still seen, so VarAC is held while one of them transmits."""
    if not BIN:
        return _study_skip()
    b = Bench(layer=True)
    fails = []
    try:
        b.start()
        check(wait_for(lambda: b.logged("Subspace: this Subspace has no ask / grant (TX.SET_ASK not answered): FAULT, it is NOT held"), 4.0),
              "Subspace that cannot ask: a fault (no answer to TX.SET_ASK)", fails)
        check(b.logged("fldigi: this fldigi has no ask / grant (main.get_tx_ask): FAULT, it is NOT held"), "fldigi that cannot ask: a fault", fails)
        check(b.connect_varac(), "VarAC connected through the layer", fails)
        b.vara.say("CONNECTED WM8Q K9RXX 500")
        check(wait_for(lambda: b.logged("VarAC: link open"), 3.0), "VARA link open", fails)
        time.sleep(1.5)
        check(b.subspace.tx_enabled and not b.set_enabled_requests(), "during the link Subspace's TX switch is not thrown", fails)
        check(not b.fldigi.rx_only and not any(c[0] in ("rx_only", "rx_tx") for c in b.fldigi.calls),
              "during the link fldigi is not sent receive-only", fails)
        b.vara.say("DISCONNECTED")
        check(wait_for(lambda: b.logged("VarAC: link closed"), 3.0), "VARA link closed", fails)
        time.sleep(0.3)
        t = threading.Thread(target=b.subspace.transmit, kwargs=dict(frames=1, frame_s=1.0), daemon=True)
        t.start()
        check(wait_for(lambda: len(b.varac.got("BUSY ON")) == 1 and len(b.vara.got("LISTEN OFF")) == 1, 1.0),
              "that Subspace transmits unasked: VarAC is held meanwhile (BUSY ON, VARA LISTEN OFF)", fails)
        t.join(8.0)
        check(wait_for(lambda: len(b.varac.got("BUSY OFF")) == 1, 4.0), "VarAC released after it", fails)
        said = [l for l in b.log_lines() if "has no ask / grant" in l]
        check(len(said) == 2 and not b.logged("API.ERROR"), "each fault said once, no error lines", fails)
    finally:
        b.stop()
    return fails


def scenario_20():
    """[1.0.12] Subspace asks, fldigi cannot: that fldigi is not held during Subspace's granted
    message (a fault, said); Subspace's next message still waits while it transmits."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True)
    fails = []
    try:
        b.start()
        check(_asking(b, fldigi=False), "the arbiter finds that Subspace asks", fails)
        check(wait_for(lambda: b.logged("fldigi: this fldigi has no ask / grant (main.get_tx_ask): FAULT"), 2.0), "fldigi that cannot ask: a fault", fails)
        t = _send(b, frames=2, frame_s=0.6, gap_s=0.3)
        check(wait_for(lambda: len(b.subspace.sends) == 1, 2.0), "radio free: Subspace's message is granted", fails)
        time.sleep(0.6)
        check(not b.fldigi.rx_only and not any(c[0] == "rx_only" for c in b.fldigi.calls),
              "fldigi is not sent receive-only during it", fails)
        t.join()
        time.sleep(1.2)
        b.fldigi._tx()
        time.sleep(0.3)
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: b.subspace.wait_reasons == ["fldigi TX"], 2.0), "Subspace's message waits for an fldigi that cannot ask", fails)
        b.fldigi._rx()
        check(wait_for(lambda: len(b.subspace.sends) == 2, 2.0), "granted when fldigi is back in receive", fails)
        t.join()
        check(not b.set_enabled_requests(), "Subspace's TX switch was never thrown", fails)
    finally:
        b.stop()
    return fails


def scenario_21():
    """Subspace stops without a word in the middle of its granted message."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True)
    fails = []
    try:
        b.start()
        check(_asking(b), "the arbiter finds that both programs ask", fails)
        _send(b, frames=1, frame_s=4.0)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0), "Subspace's message is granted and keys", fails)
        time.sleep(0.3)
        check(b.fldigi.start() == "waiting" and wait_for(lambda: b.logged("fldigi: waits (Subspace TX)"), 2.0),
              "fldigi's start waits for it", fails)
        b.subspace.drop()
        t0 = time.time()
        check(wait_for(lambda: b.logged("Subspace: grant over (Subspace is not connected)"), 2.0), "the grant ends with Subspace's connection", fails)
        check(b.logged("Subspace: not connected; no longer counted as transmitting"), "Subspace no longer counted as transmitting", fails)
        check(wait_for(lambda: b.fldigi.state == "TX", 2.0), "fldigi is granted %.2f s after Subspace stopped" % (time.time() - t0), fails)
        b.fldigi.end()
    finally:
        b.stop()
    return fails


def scenario_22():
    """A waiting message given up by the operator; a grant that no key-up follows."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True)
    fails = []
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        b.vara.say("CONNECTED WM8Q K9RXX 500")
        check(wait_for(lambda: b.logged("VarAC: link open"), 3.0), "VARA link open", fails)
        check(b.subspace.send(give_up_s=0.6) == "given up", "the operator halts the waiting message", fails)
        check(wait_for(lambda: b.logged("Subspace: no longer asks (message 1)"), 2.0), "the arbiter drops the ask", fails)
        b.vara.say("DISCONNECTED")
        time.sleep(1.0)
        check(not b.logged("Subspace: granted"), "nothing is granted after the link", fails)
        check(b.subspace.send(silent_after_grant=True) == "granted", "a new message is granted", fails)
        check(b.fldigi.start() == "waiting" and wait_for(lambda: b.logged("fldigi: waits (Subspace TX)"), 1.0),
              "fldigi's start waits for it", fails)
        t0 = time.time()
        check(wait_for(lambda: b.logged("Subspace: grant over (no key-up followed it)"), 3.0),
              "no key-up follows: the grant ends by itself after %.1f s" % (time.time() - t0), fails)
        check(wait_for(lambda: b.fldigi.state == "TX", 3.0), "fldigi is granted after it", fails)
        b.fldigi.end()
    finally:
        b.stop()
    return fails


def scenario_23():
    """The arbiter stops: the programs' asking ends and they transmit as without it."""
    if not BIN:
        return _study_skip()
    ask = "\n[ask]\nsubspace_lease_ms = 1500\nsubspace_renew_s = 0.5\nfldigi_lease_ms = 600\n"
    fails = []
    b = Bench(subspace_ask=True, fldigi_ask=True, extra_ini=ask)
    try:
        b.start()
        check(_asking(b), "the arbiter finds that both programs ask", fails)
        b.stop_arbiter(hard=True)
        t0 = time.time()
        check(b.fldigi.start() == "waiting", "arbiter killed: fldigi's start still waits (its asking lasts 0.6 s)", fails)
        check(wait_for(lambda: b.fldigi.state == "TX", 2.0) and b.fldigi.starts[-1][1] == "lease lapsed",
              "it goes ahead by itself %.1f s later" % (time.time() - t0), fails)
        b.fldigi.end()
        how = b.subspace.send(frames=1, frame_s=0.3)
        check(how in ("lease lapsed", "not asked"), "Subspace's message goes out %.1f s after the kill (%s)" % (time.time() - t0, how), fails)
    finally:
        b.stop()
    b = Bench(subspace_ask=True, fldigi_ask=True)
    try:
        b.start()
        check(_asking(b), "second arbiter: both programs ask", fails)
        b.stop_arbiter()
        check(wait_for(lambda: b.subspace.ask_until == 0.0, 2.0), "clean close: Subspace told to stop asking", fails)
        check(b.subspace.send(frames=1, frame_s=0.3) == "not asked", "its message goes out at once", fails)
    finally:
        b.stop()
    return fails


def scenario_24():
    """The layer: a VarAC start command while the radio is free makes the others wait at once;
    of two programs that wait, the one that asked first is granted first."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        b.varac.say("CQFRAME WM8Q 500")
        check(wait_for(lambda: b.vara.got("CQFRAME WM8Q 500"), 1.0) and not b.varac.got("BUSY ON"),
              "radio free: VarAC's CQ goes to VARA at once", fails)
        t = _send(b, frames=1, frame_s=0.6)
        time.sleep(0.15)
        check(b.fldigi.start() == "waiting", "fldigi's start waits", fails)
        check(wait_for(lambda: b.subspace.wait_reasons == ["VARA TX"] and b.logged("fldigi: waits (VARA TX)"), 1.0),
              "both wait for VARA's transmission, before any PTT ON", fails)
        b.vara.say("PTT ON")
        time.sleep(0.5)
        b.vara.say("PTT OFF")
        check(not b.subspace.sends and b.fldigi.state == "RX", "nothing granted during VARA's transmission", fails)
        check(wait_for(lambda: len(b.subspace.sends) == 1, 3.0), "Subspace (asked first) is granted first", fails)
        check(b.fldigi.state == "RX" and wait_for(lambda: b.logged("fldigi: waits (Subspace TX)"), 1.0), "fldigi now waits for Subspace", fails)
        t.join()
        check(wait_for(lambda: b.fldigi.state == "TX", 3.0), "then fldigi is granted", fails)
        check(len(b.varac.got("BUSY ON")) == 1, "VarAC told BUSY ON once for both transmissions", fails)
        b.fldigi.end()
        check(wait_for(lambda: len(b.varac.got("BUSY OFF")) == 1, 2.0), "and BUSY OFF after them", fails)
    finally:
        b.stop()
    return fails


def scenario_25():
    """The layer while VarAC is held: a CQ's two identical lines kept once, VARA's own BUSY
    lines kept back, a kept CONNECT taken back by VarAC, VarAC closing during the hold."""
    if not BIN:
        return _study_skip()
    b = Bench(fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    try:
        b.start()
        check(b.connect_varac() and _asking(b, subspace=False), "VarAC connected through the layer; fldigi asks", fails)
        b.fldigi.start()
        check(wait_for(lambda: b.fldigi.state == "TX", 2.0), "radio free: fldigi's start is granted", fails)
        check(wait_for(lambda: b.varac.got("BUSY ON") and b.vara.got("LISTEN OFF"), 1.0), "VarAC told BUSY ON, VARA LISTEN OFF", fails)
        b.vara.say("BUSY ON")
        b.vara.say("BUSY OFF")
        b.varac.say("CQFRAME WM8Q 500")
        time.sleep(0.3)
        b.varac.say("CQFRAME WM8Q 500")
        time.sleep(0.3)
        check(len(b.varac.got("BUSY ON")) == 1 and not b.varac.got("BUSY OFF"), "VARA's own BUSY lines do not reach VarAC during the hold", fails)
        check(not b.vara.got("CQFRAME WM8Q 500") and b.logged("the same line is already kept"), "the CQ's second line is not kept twice", fails)
        b.fldigi.end()
        check(wait_for(lambda: b.varac.got("BUSY OFF"), 2.0), "fldigi over: VarAC told BUSY OFF", fails)
        time.sleep(0.3)
        check(len(b.vara.got("CQFRAME WM8Q 500")) == 1, "VARA gets the CQ line once", fails)
        check(len(b.varac.got("OK")) == 3, "VarAC sees VARA's OK for its own three lines only (%d)" % len(b.varac.got("OK")), fails)
        time.sleep(1.2)                       # the passed CQ counts as VARA transmitting for vara_burst_hold_s
        b.fldigi.start()
        check(wait_for(lambda: b.fldigi.state == "TX" and len(b.varac.got("BUSY ON")) == 2, 2.0), "second fldigi transmission: VarAC held again", fails)
        b.varac.say("CONNECT WM8Q K9AVT")
        time.sleep(0.2)
        b.varac.say("ABORT")
        check(wait_for(lambda: b.varac.got("DISCONNECTED"), 1.0) and b.vara.got("ABORT") and not b.vara.got("CONNECT WM8Q K9AVT"),
              "VarAC takes its kept CONNECT back: VARA never gets it, VarAC is told DISCONNECTED", fails)
        b.varac.close()
        check(wait_for(lambda: b.logged("VarAC: hold over (fldigi TX): VarAC closed its connection"), 2.0), "VarAC closes during the hold: the hold ends", fails)
        b.fldigi.end()
    finally:
        b.stop()
    return fails


def _spin(s):
    """A wait exact to well under a millisecond (sleep() is not)."""
    t = time.perf_counter() + s
    while time.perf_counter() < t:
        pass


def scenario_26():
    """The layer: a VarAC start command and another program's ask in the same instant, each
    kind of start command, the ask from 3 ms before the command to 3 ms after it (fldigi:
    anywhere in the arbiter's poll period). In every round one of the two gets the radio:
    the command goes to VARA and the program waits, or the program is granted and the
    command is kept until the release. Never both, never neither."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    rounds = []          # (program, kind, the ask that many ms after the command, who got the radio)
    wrong = []           # rounds where both or neither got it
    not_kept = []        # the program won and the command was not kept, or not passed on later
    not_waited = []      # VarAC won and the program was granted inside VARA's transmission
    latest = [0.0]       # the longest a kept command waited
    soonest = [99.0]     # the shortest time from a passed command to the loser's grant
    switch = sys.getswitchinterval()
    sys.setswitchinterval(0.0005)

    def command(n, kind):
        """The start command of round n: (name, send it, when VARA got it or None)."""
        if kind == "KISS":
            frame = b"\xc0\x00" + ("round %02d" % n).encode() + b"\xc0"
            seen = []

            def at_vara():
                if not seen and frame in b.vara.kiss.raw:
                    seen.append(time.time())
                return seen[0] if seen else None
            return "KISS frame", lambda: b.varac.kiss.sock.sendall(frame), at_vara
        line = "CQFRAME WM8Q-%d 500" % n if kind == "CQFRAME" else "CONNECT WM8Q K9R%02d" % n
        return line, lambda: b.varac.say(line), lambda: next((t for x, t in b.vara.cmd.lines if x == line), None)

    def kept_lines():
        return len([l for l in b.log_lines() if "kept back until the release" in l])

    def settle(holds, program_won):
        wait_for(lambda: len(b.varac.got("BUSY ON")) == holds and len(b.varac.got("BUSY OFF")) == holds, 5.0)
        time.sleep(1.2 if program_won else 0.2)     # a command passed on late counts as VARA transmitting

    def judge(who, kind, d_ms, a, g, kept0, at_vara, sent_t, grant_t, end_program):
        """a: the command is at VARA; g: the program is granted; both read 0.2 s after the first of them."""
        tag = "%s, %s, ask %+.1f ms" % (who, kind, d_ms)
        if a == g:
            wrong.append(tag + (": BOTH" if a else ": NEITHER"))
            end_program()
            rounds.append((who, kind, d_ms, "both" if a else "neither"))
            return False
        if g:
            ok = kept_lines() == kept0 + 1
            end_program()
            ok = wait_for(lambda: at_vara() is not None, 4.0, step=0.005) and ok
            if ok:
                latest[0] = max(latest[0], at_vara() - sent_t)
            else:
                not_kept.append(tag)
        else:
            ok = wait_for(lambda: grant_t() is not None, 4.0, step=0.005)
            gap = grant_t() - at_vara() if ok else 0.0
            if ok and gap >= 0.9:
                soonest[0] = min(soonest[0], gap)
            else:
                not_waited.append(tag + (": granted %.2f s after the command" % gap if ok else ": never granted"))
            end_program()
        rounds.append((who, kind, d_ms, who if g else "VarAC"))
        return g

    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        n = 0
        for kind in ("CQFRAME", "CONNECT", "KISS"):
            for d_ms in (-3.0, -1.0, -0.3, -0.1, -0.05, -0.02, 0.0, 0.0, 0.1, 0.3, 1.0, 3.0):
                n += 1
                name, start, at_vara = command(n, kind)
                r0, kept0, sent = len(b.subspace.requests), kept_lines(), []

                def both(ask, start=start, d_ms=d_ms, sent=sent):
                    if d_ms >= 0:
                        sent.append(time.time())
                        start()
                        _spin(d_ms / 1000.0)
                        ask()
                    else:
                        ask()
                        _spin(-d_ms / 1000.0)
                        sent.append(time.time())
                        start()

                def grant_t(r0=r0):
                    return next((t for q, p, t in b.subspace.requests[r0:] if q == "TX.GRANT" and p.get("GRANT")), None)
                t = _send(b, frames=1, frame_s=0.5, at_ask=both)
                wait_for(lambda: at_vara() is not None or grant_t() is not None, 1.0, step=0.002)
                time.sleep(0.2)
                won = judge("Subspace", kind, d_ms, at_vara() is not None, grant_t() is not None, kept0,
                            at_vara, sent[0] if sent else time.time(), grant_t, lambda t=t: t.join(8.0))
                settle(n, won)
        for d_ms in (0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55):
            n += 1
            name, start, at_vara = command(n, "CQFRAME")
            s0, kept0 = len(b.fldigi.starts), kept_lines()
            b.fldigi.start()                  # waits; the arbiter learns of it at its next poll
            _spin(d_ms / 1000.0)
            sent_t = time.time()
            start()

            def grant_t(s0=s0):
                return next((t for _, how, t in b.fldigi.starts[s0:] if how == "granted"), None)

            def end_fldigi():
                time.sleep(0.4)
                b.fldigi.end()
            wait_for(lambda: at_vara() is not None or grant_t() is not None, 1.0, step=0.002)
            time.sleep(0.2)
            won = judge("fldigi", "CQFRAME", -d_ms, at_vara() is not None, grant_t() is not None, kept0,
                        at_vara, sent_t, grant_t, end_fldigi)
            settle(n, won)

        for who in ("Subspace", "fldigi"):
            mine = [r for r in rounds if r[0] == who]
            print("        %s against VarAC, %d rounds (ask that many ms after the command: who got the radio)" % (who, len(mine)))
            for kind in ("CQFRAME", "CONNECT", "KISS"):
                row = ["%+g: %s" % (d, w) for _, k, d, w in mine if k == kind]
                if row:
                    print("          %-8s %s" % (kind, "   ".join(row)))
        check(not wrong, "%d rounds: one of the two got the radio in each, never both, never neither%s"
              % (len(rounds), "" if not wrong else " - " + "; ".join(wrong)), fails)
        winners = set(r[3] for r in rounds if r[0] == "Subspace")
        check(winners == {"Subspace", "VarAC"}, "both orders happened against Subspace (%s)" % ", ".join(sorted(winners)), fails)
        check(not not_kept, "a command that lost was kept and passed on to VARA after the program's transmission "
              "(at most %.1f s after VarAC sent it)%s" % (latest[0], "" if not not_kept else " - " + "; ".join(not_kept)), fails)
        check(not not_waited, "a program that lost was granted after VARA's transmission (soonest %.2f s after the command)%s"
              % (soonest[0], "" if not not_waited else " - " + "; ".join(not_waited)), fails)
        check(len(b.varac.got("BUSY ON")) == n and len(b.varac.got("BUSY OFF")) == n,
              "VarAC told BUSY ON and BUSY OFF once per round (%d / %d in %d rounds)"
              % (len(b.varac.got("BUSY ON")), len(b.varac.got("BUSY OFF")), n), fails)
    finally:
        sys.setswitchinterval(switch)
        b.stop()
    return fails


def scenario_27():
    """A granted message halted by the operator before its key-up: Subspace sends its end
    report and, 0.2 s later, a PTT off although nothing was keyed. That PTT off is not the
    end of a frame: VarAC is released once and not held again (station 2026-11-20 19:14:56:
    released, held again 0.2 s later for 2.6 s)."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        t = _send(b, halt_after_grant_s=0.4)
        check(wait_for(lambda: b.varac.got("BUSY ON"), 2.0), "the message is granted, VarAC told BUSY ON", fails)
        t.join()
        check(wait_for(lambda: b.logged("Subspace: transmission over (message 1"), 1.0) and
              wait_for(lambda: len(b.varac.got("BUSY OFF")) == 1, 1.0),
              "halted before its key-up: VarAC told BUSY OFF with the end report", fails)
        time.sleep(0.3)                       # the PTT off has come by now
        t0 = time.time()
        check(b.fldigi.start() == "waiting" and wait_for(lambda: b.fldigi.state == "TX", 0.35),
              "fldigi's start right after it is granted in %.2f s, not after the frame gap (%.1f s)"
              % (time.time() - t0, FRAME_GAP_S), fails)
        b.fldigi.end()
        time.sleep(0.8)
        holds = len([l for l in b.log_lines() if "VarAC: disabled (Subspace TX)" in l])
        check(holds == 1, "the PTT off that follows no PTT on does not hold VarAC again for Subspace (%d holds)" % holds, fails)
    finally:
        b.stop()
    return fails


def scenario_28():
    """The reply wait. A message that expects a reply keeps the radio after its end: fldigi's
    start waits, VarAC stays told BUSY ON while VARA listens again. The wait ends when
    Subspace has its reply, when the time runs out, or when Subspace transmits again. A
    message that expects none frees the radio at its PTT off, without the frame gap."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        listens = len(b.vara.got("LISTEN ON"))
        _send(b, reply_ms=4000).join()
        check(wait_for(lambda: b.logged("Subspace: keeps the radio for the reply it expects (message 1, up to 4.0 s)"), 1.0),
              "the end report names 4 s for the reply: Subspace keeps the radio", fails)
        check(wait_for(lambda: len(b.vara.got("LISTEN ON")) == listens + 1, 1.0) and not b.varac.got("BUSY OFF"),
              "VarAC stays told BUSY ON; VARA is told to listen again", fails)
        check(b.fldigi.start() == "waiting" and wait_for(lambda: b.logged("fldigi: waits (Subspace reply)"), 1.0),
              "fldigi's start waits, told 'Subspace reply'", fails)
        time.sleep(0.5)
        check(b.fldigi.state == "RX", "fldigi does not start during the reply wait", fails)
        b.subspace.reply(3000)
        check(wait_for(lambda: b.logged("Subspace: a reply is coming in"), 1.0), "a reply's frame comes in: the wait goes on", fails)
        t0 = time.time()
        b.subspace.reply(0)
        check(wait_for(lambda: b.fldigi.state == "TX", 0.35) and b.logged("Subspace: reply wait over (Subspace has its reply)"),
              "the reply is complete: fldigi is granted %.2f s later" % (time.time() - t0), fails)
        b.fldigi.end()
        b.flrig.key(0, "fldigi")
        check(wait_for(lambda: len(b.varac.got("BUSY OFF")) == 1, 2.0), "all over: VarAC told BUSY OFF", fails)

        _send(b, reply_ms=1200).join()
        t0 = time.time()
        check(wait_for(lambda: b.logged("Subspace: reply wait over (no reply came in the time allowed)"), 2.5),
              "no reply: the wait ends by itself after %.2f s (1.2 s named)" % (time.time() - t0), fails)
        check(time.time() - t0 >= 1.0, "not before the time named", fails)

        _send(b, reply_ms=5000).join()
        check(wait_for(lambda: b.logged("(message 3, up to 5.0 s)"), 1.0), "a third message keeps the radio for its reply", fails)
        t = _send(b, reply_ms=0)
        check(wait_for(lambda: b.logged("Subspace: reply wait over (Subspace transmits again)"), 1.0) and
              wait_for(lambda: len(b.subspace.sends) == 4 and b.subspace.sends[-1][1] == "granted", 1.0),
              "Subspace sends again during its own reply wait: granted at once", fails)
        t.join()
        time.sleep(0.3)
        t0 = time.time()
        check(b.fldigi.start() == "waiting" and wait_for(lambda: b.fldigi.state == "TX", 0.35),
              "a message that expects no reply: fldigi granted in %.2f s, not after the frame gap (%.1f s)"
              % (time.time() - t0, FRAME_GAP_S), fails)
        b.fldigi.end()
    finally:
        b.stop()
    return fails


def scenario_29():
    """Every transmit attempt has its end in the log: an fldigi start given up while it waits,
    and each of VarAC's start commands by its number (a CQ, a CONNECT that gets its link, one
    that gets none, one that VARA never keys for)."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        t = _send(b, frames=1, frame_s=1.0)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0), "Subspace's message keys", fails)
        check(b.fldigi.start() == "waiting" and wait_for(lambda: b.logged("fldigi: asks to transmit (start 1)"), 1.0),
              "fldigi's start waits", fails)
        b.fldigi.waiting = 0
        check(wait_for(lambda: b.logged("fldigi: no longer asks (start 1)"), 1.0), "given up while it waits: the log says so", fails)
        t.join()
        check(wait_for(lambda: b.varac.got("BUSY OFF"), FRAME_GAP_S + 2.0), "Subspace's message over: VarAC told BUSY OFF", fails)
        check(not b.logged("fldigi: granted") and b.fldigi.state == "RX", "the start given up is never granted", fails)

        b.varac.say("CQFRAME WM8Q 500")
        check(wait_for(lambda: b.logged("VarAC: start 1 given to VARA at once: CQFRAME WM8Q 500"), 1.0), "a CQ is start 1", fails)
        for line in ("PENDING", "PTT ON"):
            b.vara.say(line)
        time.sleep(0.3)
        check(not b.logged("VarAC: transmission over"), "no end while VARA is keyed", fails)
        b.vara.say("PTT OFF")
        check(wait_for(lambda: b.logged("VarAC: transmission over (start 1, "), 1.0), "its end at VARA's PTT OFF", fails)
        t0 = time.time()
        t = _send(b, frames=1, frame_s=0.3)
        check(wait_for(lambda: len(b.subspace.sends) == 2 and b.subspace.sends[-1][1] == "granted", 0.5),
              "no burst hold after a one-shot transmission: Subspace granted %.2f s later (hold 1.0 s)" % (time.time() - t0), fails)
        t.join()
        check(wait_for(lambda: len(b.varac.got("BUSY OFF")) == 2, FRAME_GAP_S + 2.0), "Subspace's message over: VarAC released", fails)

        b.varac.say("CONNECT WM8Q K9AVT")
        check(wait_for(lambda: b.logged("VarAC: start 2 given to VARA at once: CONNECT WM8Q K9AVT"), 1.0), "a CONNECT is start 2", fails)
        for line in ("PTT ON", "PTT OFF", "PTT ON", "PTT OFF"):
            b.vara.say(line)
            time.sleep(0.1)
        check(not b.logged("VarAC: start 2 over") and not b.logged("(start 2, "), "a CONNECT does not end at a PTT OFF", fails)
        b.vara.say("CONNECTED WM8Q K9AVT 500")
        check(wait_for(lambda: b.logged("VarAC: start 2 over: link open (") and b.logged("VARA keyed 2 times)"), 1.0),
              "it ends with the link, VARA's key-ups counted", fails)
        b.vara.say("DISCONNECTED")
        check(wait_for(lambda: b.logged("VarAC: link closed"), 1.0), "the link closes", fails)

        b.varac.say("CONNECT WM8Q K9XYZ")
        b.vara.say("PTT ON")
        time.sleep(0.1)
        b.vara.say("PTT OFF")
        b.vara.say("DISCONNECTED")
        check(wait_for(lambda: b.logged("VarAC: start 3 over: no link (") and b.logged("VARA keyed 1 time)"), 1.0),
              "a CONNECT nobody answers ends with 'no link'", fails)

        b.varac.say("CQFRAME WM8Q 500")
        time.sleep(0.2)
        b.varac.say("CQFRAME WM8Q-1 500")
        check(wait_for(lambda: b.logged("VarAC: start 4: no end seen (start 5 followed it; VARA keyed 0 times)"), 1.0),
              "a start VARA never keys for is said so when the next one comes", fails)
        b.varac.close()
        check(wait_for(lambda: b.logged("VarAC: start 5: no end seen (the command connection closed; VARA keyed 0 times)"), 2.0),
              "and when VarAC closes its connection", fails)
        # the one line per attempt that "Show transmissions" shows
        tx = [l.split("  TX: ", 1)[1] for l in b.log_lines() if "  TX: " in l]
        want = ["Subspace message 1: SENT, completed (cleared to send ", "Subspace message 2: SENT, completed (cleared to send ",
                "fldigi start 1: NOT SENT (given up ", "VarAC start 1: SENT, completed (PTT off ",
                "VarAC start 2: SENT, a connect: link open (VARA's PTT went on 2 times)",
                "VarAC start 3: SENT, a connect: no link (VARA's PTT went on 1 time)",
                "VarAC start 4: NOT SENT (VARA's PTT never went on; start 5 followed it)",
                "VarAC start 5: NOT SENT (VARA's PTT never went on; the command connection closed)"]
        for w in want:
            check(len([l for l in tx if l.startswith(w)]) == 1, "one line: " + w, fails)
        check(len(tx) == len(want), "and no other line (%d lines for %d attempts)" % (len(tx), len(want)), fails)
    finally:
        b.stop()
    return fails


SCENARIOS = {
    5: ("Dial moves during a VARA link", scenario_5),
    7: ("Subspace 'Connections Full'", scenario_7),
    16: ("Dial change credited to Subspace with RIG.FREQ before or after", scenario_16),
    17: ("[study] Both ask: each waits for the other's transmission and for the radio to un-key", scenario_17),
    18: ("[study] Layer: Subspace waits for a VARA link; VarAC held during Subspace's message", scenario_18),
    19: ("[1.0.12] Programs that cannot ask: a fault, not held", scenario_19),
    20: ("[1.0.12] Subspace asks, fldigi cannot: fldigi is not held", scenario_20),
    21: ("[study] Subspace stops in the middle of its granted message", scenario_21),
    22: ("[study] A waiting message given up; a grant no key-up follows", scenario_22),
    23: ("[study] The arbiter stops: asking ends, the programs transmit as without it", scenario_23),
    24: ("[study] Layer: a VarAC start makes the others wait at once; first asked, first granted", scenario_24),
    25: ("[study] Layer: what is kept and kept back while VarAC is held", scenario_25),
    26: ("[study] Layer: a VarAC start command and an ask in the same instant", scenario_26),
    27: ("[study] A granted message halted before its key-up: its PTT off holds nobody", scenario_27),
    28: ("[study] Reply wait: Subspace keeps the radio for the reply its message expects", scenario_28),
    29: ("[study] Every attempt has its end: an fldigi start given up, VarAC's numbered starts", scenario_29),
}


def scenario_30():
    """[1.0.10, TODO 373] Subspace's own ARQ send session. Its first key-up asks; the repeats
    after a missing ACK key with no ask while Subspace reports the session. The arbiter writes
    one line at the first of them and one transmission line when the session is over; fldigi
    stays waiting the whole time. A key-up under a grant, and one outside a session, write none."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True)
    fails = []
    try:
        b.start()
        check(_asking(b), "the arbiter finds that both programs ask", fails)
        b.subspace.busy_reason = "arq_tx"           # the session, as Subspace reports it
        _send(b, frames=1, frame_s=0.5, reply_ms=1000).join()
        check(wait_for(lambda: b.logged("TX: Subspace message 1: SENT, completed"), 1.0),
              "the session's first key-up asked and was granted", fails)
        check(not b.logged("keyed again inside its ARQ send session"), "no session line for the granted key-up", fails)
        check(b.fldigi.start() == "waiting", "fldigi's start waits", fails)
        check(wait_for(lambda: b.logged("Subspace: reply wait over (no reply came in the time allowed)"), 2.5),
              "no ACK: the reply wait runs out", fails)
        b.subspace.transmit(frames=1, frame_s=0.6)   # repeat 1: keys with no ask
        check(wait_for(lambda: b.logged("Subspace: keyed again inside its ARQ send session (no ask needed; "
                                        "the session began with message 1)"), 1.0),
              "repeat 1 keys with no ask: the arbiter says so", fails)
        time.sleep(0.7)
        b.subspace.transmit(frames=1, frame_s=0.6)   # repeat 2
        time.sleep(0.7)
        check(sum("keyed again inside its ARQ send session" in l for l in b.log_lines()) == 1,
              "repeat 2: the session line is written once, not per key-up", fails)
        check(b.fldigi.state == "RX" and not b.logged("fldigi: granted"), "fldigi was not granted during the session", fails)
        check(not b.logged("TX: Subspace ARQ session"), "no transmission line while the session goes on", fails)
        b.subspace.busy_reason = ""                  # the session gave up
        check(wait_for(lambda: b.logged("TX: Subspace ARQ session of message 1: SENT, 2 more key-ups with no ask needed ("), 2.0),
              "session over: one transmission line, 2 key-ups", fails)
        line = [l for l in b.log_lines() if "TX: Subspace ARQ session" in l][-1]
        air = float(line.split("(")[-1].split(" s on the air")[0])
        check(1.0 <= air <= 1.6, "its time on the air is the two key-ups (%.1f s, 1.2 s sent)" % air, fails)
        check(wait_for(lambda: b.fldigi.state == "TX", 3.0), "fldigi is granted after the session", fails)
        b.fldigi.end()
        b.flrig.key(0, "fldigi")
        time.sleep(0.5)
        n = len(b.log_lines())
        _send(b, frames=1, frame_s=0.4, reply_ms=0).join()   # an ordinary message, no session
        time.sleep(0.8)
        check(not any("ARQ send session" in l or "ARQ session" in l for l in b.log_lines()[n:]),
              "an ordinary message afterwards: no session lines", fails)
    finally:
        b.stop()
    return fails


SCENARIOS[30] = ("[1.0.10] Subspace's ARQ send session: key-ups that need no ask are logged", scenario_30)


def scenario_31():
    """[1.0.11; fails on 1.0.10, 8 of 28 rounds] The layer: the modem answers a caller by itself (no command from
    VarAC) in the same instant as another program's ask, the ask from 3 ms before the modem's
    PENDING to 3 ms after it (fldigi: anywhere in the arbiter's poll period).
    The fake modem behaves as XARA does (source, tag xarantine-2) and as the station log shows
    (WM8Q 26 Nov, two calls from K7VDA): it handles command lines and the signal in one
    sequence; told LISTEN OFF while it listens, it says OK and answers nobody; when a caller's
    request is complete first, it says PENDING, 10 ms later PTT ON, sends its answer in full
    even if LISTEN OFF comes meanwhile, then PTT OFF and CANCELPENDING.
    In every round one of the two must get the radio: the modem's PTT ON reaches VarAC (VarAC
    keys) and the program waits, or the program is granted and no PTT ON reaches VarAC.
    Never both, never neither."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    BURST_S = 0.6        # chosen: how long the fake modem's answer keys
    rounds = []          # (program, the ask that many ms after the PTT ON, who got the radio)
    wrong = []           # rounds where both or neither got it
    not_waited = []      # the modem won and the program was granted inside its transmission
    silent = [0]         # rounds where LISTEN OFF reached the modem first: it answered nobody
    soonest = [99.0]     # the shortest time from the modem's PTT OFF to the loser's grant
    switch = sys.getswitchinterval()
    sys.setswitchinterval(0.0005)

    one = threading.Lock()   # the modem's one sequence: a command line, or the caller's request
    deaf = [False, 0.0]      # told LISTEN OFF, and when

    def answer(text):
        with one:
            word = text.upper()
            if word == "LISTEN OFF":
                deaf[0], deaf[1] = True, time.time()
            elif word.startswith("LISTEN"):
                deaf[0] = False
            b.vara.cmd.say("OK")
        return None

    def modem(rec):
        """The caller's request is complete now: the modem answers, unless told LISTEN OFF."""
        with one:
            if deaf[0]:
                rec["answered"] = False
                return
            rec["answered"] = True
            rec["on_t"] = time.time()
            b.vara.cmd.say("PENDING")

        def rest():
            time.sleep(0.010)                # measured: PTT ON 10 and 11 ms after PENDING
            b.vara.cmd.say("PTT ON")
            time.sleep(BURST_S)
            rec["off_t"] = time.time()
            b.vara.cmd.say("PTT OFF")
            b.vara.cmd.say("CANCELPENDING")
        threading.Thread(target=rest, daemon=True).start()

    def judge(who, d_ms, rec, a, g, grant_t, end_program):
        """a: the modem's PTT ON reached VarAC; g: the program is granted; both read 0.2 s
        after the first of them."""
        tag = "%s, ask %+.2f ms" % (who, d_ms)
        if a == g:
            how = "BOTH" if a else "NEITHER"
            detail = ""
            if a:
                detail = " (PENDING sent %.2f ms %s the grant%s)" % (
                    abs(rec["on_t"] - grant_t()) * 1000.0, "before" if rec["on_t"] < grant_t() else "after",
                    ", %.2f ms before LISTEN OFF reached the modem" % ((deaf[1] - rec["on_t"]) * 1000.0)
                    if deaf[1] > rec["on_t"] else "")
            wrong.append(tag + ": " + how + detail)
            rounds.append((who, d_ms, how.lower()))
            end_program()
            return
        if g:
            if not rec.get("answered"):
                silent[0] += 1
            rounds.append((who, d_ms, who))
            end_program()
            return
        ok = wait_for(lambda: grant_t() is not None, 5.0, step=0.005)
        gap = grant_t() - rec.get("off_t", grant_t()) if ok else 0.0
        if ok and gap >= 0.9:
            soonest[0] = min(soonest[0], gap)
        else:
            not_waited.append(tag + (": granted %.2f s after the modem's PTT OFF" % gap if ok else ": never granted"))
        rounds.append((who, d_ms, "modem"))
        end_program()

    def settle(n):
        wait_for(lambda: len(b.varac.got("BUSY ON")) >= n and len(b.varac.got("BUSY OFF")) >= n, 6.0)
        time.sleep(1.4)     # the modem's burst hold (1.0 s) is over, VARA listens again

    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        b.vara.cmd.answer = answer
        n = 0
        for d_ms in (-3.0, -1.0, -0.5, -0.4, -0.3, -0.2, -0.15, -0.1, -0.05, -0.02, 0.0, 0.0, 0.1, 0.3, 1.0, 3.0):
            n += 1
            r0, on0, rec = len(b.subspace.requests), len(b.varac.got("PTT ON")), {}

            def both(ask, d_ms=d_ms, rec=rec):
                if d_ms >= 0:
                    modem(rec)
                    _spin(d_ms / 1000.0)
                    ask()
                else:
                    ask()
                    _spin(-d_ms / 1000.0)
                    modem(rec)

            def grant_t(r0=r0):
                return next((t for q, p, t in b.subspace.requests[r0:] if q == "TX.GRANT" and p.get("GRANT")), None)
            t = _send(b, frames=1, frame_s=0.5, at_ask=both)
            wait_for(lambda: len(b.varac.got("PTT ON")) > on0 or grant_t() is not None, 1.0, step=0.002)
            time.sleep(0.2)
            judge("Subspace", d_ms, rec, len(b.varac.got("PTT ON")) > on0, grant_t() is not None,
                  grant_t, lambda t=t: t.join(8.0))
            settle(n)
        for d_ms in (0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55):
            n += 1
            s0, on0, rec = len(b.fldigi.starts), len(b.varac.got("PTT ON")), {}
            b.fldigi.start()                  # waits; the arbiter learns of it at its next poll
            _spin(d_ms / 1000.0)
            modem(rec)

            def grant_t(s0=s0):
                return next((t for _, how, t in b.fldigi.starts[s0:] if how == "granted"), None)

            def end_fldigi():
                time.sleep(0.4)
                b.fldigi.end()
            wait_for(lambda: len(b.varac.got("PTT ON")) > on0 or grant_t() is not None, 1.0, step=0.002)
            time.sleep(0.2)
            judge("fldigi", -d_ms, rec, len(b.varac.got("PTT ON")) > on0, grant_t() is not None,
                  grant_t, end_fldigi)
            settle(n)

        for who in ("Subspace", "fldigi"):
            mine = [r for r in rounds if r[0] == who]
            print("        %s against the modem's own PENDING, %d rounds (ask that many ms after it: who got the radio)" % (who, len(mine)))
            print("          " + "   ".join("%+g: %s" % (d, w) for _, d, w in mine))
        print("        rounds in which LISTEN OFF reached the modem first, so it answered nobody: %d" % silent[0])
        check(not wrong, "%d rounds: one of the two got the radio in each, never both, never neither%s"
              % (len(rounds), "" if not wrong else " - " + "; ".join(wrong)), fails)
        winners = set(r[2] for r in rounds if r[0] == "Subspace")
        check({"Subspace", "modem"} <= winners, "both orders happened against Subspace (%s)" % ", ".join(sorted(winners)), fails)
        check(not not_waited, "a program that lost was granted after the modem's transmission (soonest %.2f s after its PTT OFF)%s"
              % (soonest[0], "" if not not_waited else " - " + "; ".join(not_waited)), fails)
    finally:
        sys.setswitchinterval(switch)
        b.stop()
    return fails


SCENARIOS[31] = ("[1.0.11] The layer: the modem's own answer to a caller (PENDING, PTT ON) and an ask in the same instant", scenario_31)


def scenario_32():
    """[1.0.11] The grant waits for VARA's OK to the layer's LISTEN OFF. (a) VARA held from
    before and confirmed (a frame of Subspace's waits for its key-up): the ask is granted at
    once, no second LISTEN OFF. (b) A line of VarAC's is still unanswered when the layer
    sends LISTEN OFF: VARA's first OK is VarAC's and grants nothing; the second grants.
    (c) VARA gives no answer: not granted, said once after layer_confirm_wait_s, Subspace
    told what it waits for, fldigi's start waits behind it; VARA's late OK grants it.
    (d) LISTEN OFF, a release's LISTEN lines and LISTEN OFF again, all unanswered: only the
    OK to the last LISTEN OFF grants."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True,
              extra_ini="vara_burst_hold_s = 1.0\n", varac_extra="layer_confirm_wait_s = 1.0\n")
    fails = []
    mute = [False]       # the fake modem keeps its answers back
    owed = []            # the lines it has not answered

    def answer(text):
        if mute[0]:
            owed.append(text)
            return None
        return "OK"

    def grants():
        return [t for q, p, t in b.subspace.requests if q == "TX.GRANT" and p.get("GRANT")]

    def settle(holds):
        wait_for(lambda: len(b.varac.got("BUSY OFF")) >= holds, 6.0)
        time.sleep(0.3)

    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        b.vara.cmd.answer = answer

        # (a) held and confirmed before the ask
        b.subspace.pending(1500)
        check(wait_for(lambda: len(b.vara.got("LISTEN OFF")) == 1 and
                       b.logged("kept back (answer to the layer's own line): OK"), 2.0),
              "(a) a frame waits for its key-up: VARA told LISTEN OFF, and it answers OK", fails)
        time.sleep(0.2)
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: len(grants()) == 1, 1.0), "(a) the ask is granted", fails)
        t.join(8.0)
        b.subspace.pending(None)
        check(len(b.vara.got("LISTEN OFF")) == 1, "(a) no second LISTEN OFF for it", fails)
        settle(1)

        # (b) VarAC's line unanswered ahead of the layer's LISTEN OFF
        ok0 = len(b.varac.got("OK"))
        mute[0] = True
        b.varac.say("BW500")
        check(wait_for(lambda: "BW500" in owed, 1.0), "(b) VarAC's BW500 is at VARA, not answered yet", fails)
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: "LISTEN OFF" in owed, 1.0), "(b) Subspace asks: VARA told LISTEN OFF", fails)
        b.vara.cmd.say("OK")             # VARA's answer to BW500
        check(wait_for(lambda: len(b.varac.got("OK")) == ok0 + 1, 1.0), "(b) VARA's first OK goes to VarAC: it answers BW500", fails)
        time.sleep(0.3)
        check(len(grants()) == 1, "(b) that OK grants nothing", fails)
        b.vara.cmd.say("OK")             # VARA's answer to LISTEN OFF
        check(wait_for(lambda: len(grants()) == 2, 1.0), "(b) VARA's second OK, to LISTEN OFF: granted", fails)
        time.sleep(0.2)
        check(len(b.varac.got("OK")) == ok0 + 1, "(b) the second OK is kept back from VarAC", fails)
        mute[0] = False
        del owed[:]
        t.join(8.0)
        settle(2)

        # (c) VARA gives no answer
        mute[0] = True
        t0 = time.time()
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: "LISTEN OFF" in owed, 1.0) and len(b.varac.got("BUSY ON")) == 3,
              "(c) Subspace asks: VarAC told BUSY ON, VARA LISTEN OFF", fails)
        check(b.fldigi.start() == "waiting", "(c) fldigi's start waits", fails)
        time.sleep(0.6)
        check(len(grants()) == 2 and not b.logged("NOT granted"), "(c) 0.6 s, no answer: not granted, nothing said yet", fails)
        check(wait_for(lambda: b.logged("Subspace: NOT granted: VARA has not answered LISTEN OFF for"), 1.5),
              "(c) after layer_confirm_wait_s (1.0 s here) the log says so", fails)
        check(wait_for(lambda: b.subspace.wait_reasons[-1:] == ["modem confirming"], 1.0),
              "(c) Subspace is told what it waits for ('modem confirming')", fails)
        check(b.logged("fldigi: waits (Subspace TX)") and b.fldigi.state == "RX", "(c) fldigi waits behind Subspace's turn", fails)
        time.sleep(1.2)
        check(sum("NOT granted" in l for l in b.log_lines()) == 1 and len(grants()) == 2,
              "(c) still no answer: still not granted, said once", fails)
        b.vara.cmd.say("OK")             # the late answer
        check(wait_for(lambda: len(grants()) == 3, 1.0), "(c) VARA's late OK (%.1f s after the ask): granted" % (time.time() - t0), fails)
        mute[0] = False
        t.join(8.0)
        check(wait_for(lambda: b.fldigi.state == "TX", 4.0) and b.fldigi.starts[-1][1] == "granted",
              "(c) fldigi is granted after Subspace's message", fails)
        b.fldigi.end()
        settle(3)
        time.sleep(1.0)

        # (d) an ask given up before VARA answered, then a new ask: LISTEN OFF, the two LISTEN
        # lines of the release, LISTEN OFF again, all four unanswered
        del owed[:]
        mute[0] = True
        n0 = len(grants())
        how = b.subspace.send(frames=1, frame_s=0.4, give_up_s=0.4)
        check(how == "given up" and wait_for(lambda: owed == ["LISTEN OFF", "LISTEN ON", "LISTEN CQ"], 1.0),
              "(d) an ask given up while VARA has not answered: VARA told to listen again", fails)
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: owed.count("LISTEN OFF") == 2, 1.0), "(d) a new ask: LISTEN OFF again", fails)
        for _ in range(3):               # VARA's answers to the first three lines
            b.vara.cmd.say("OK")
        time.sleep(0.4)
        check(len(grants()) == n0, "(d) the OK to the first LISTEN OFF grants nothing: VARA listens again after it", fails)
        b.vara.cmd.say("OK")             # to the last LISTEN OFF
        check(wait_for(lambda: len(grants()) == n0 + 1, 1.0), "(d) the OK to the last LISTEN OFF: granted", fails)
        mute[0] = False
        t.join(8.0)
    finally:
        b.stop()
    return fails


SCENARIOS[32] = ("[1.0.11] The grant waits for VARA's OK to LISTEN OFF: confirmed before, VarAC's line ahead, no answer", scenario_32)


def scenario_33():
    """[1.0.12] The keep-back safeguard. VARA keys although it was told LISTEN OFF and has
    answered it (a modem that does not keep to LISTEN OFF): its PENDING, PTT ON, PTT OFF and
    CANCELPENDING are kept back from VarAC, so VarAC neither keys nor un-keys the radio
    during the other program's message; VarAC stays held to the message's end. Then, with
    the radio free, VARA's lines reach VarAC again. In Subspace's reply wait VARA listens
    and may answer a caller: those lines are passed."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []

    def at_varac(word):
        return len(b.varac.got(word))

    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        t = _send(b, frames=1, frame_s=2.5)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0) and at_varac("BUSY ON") == 1, "Subspace's message is granted and keys; VarAC is held", fails)
        for line in ("PENDING", "PTT ON"):
            b.vara.say(line)
        time.sleep(0.5)
        check(at_varac("PENDING") == 0 and at_varac("PTT ON") == 0, "VARA keys while told LISTEN OFF: PENDING and PTT ON do not reach VarAC", fails)
        check(sum("FAULT: VARA said" in l for l in b.log_lines()) == 2, "each kept line is in the log as a fault", fails)
        # [1.0.13] CAT Watch drops most lines that begin "layer:" from its reports
        check(sum("  FAULT: VARA said" in l for l in b.log_lines()) == 2 and not b.logged("layer: FAULT"),
              "the fault lines do not begin with 'layer:', so CAT Watch keeps them", fails)
        b.vara.say("PTT OFF")
        b.vara.say("CANCELPENDING")
        time.sleep(0.4)
        check(at_varac("PTT OFF") == 0 and at_varac("CANCELPENDING") == 0, "the lines that end them do not reach VarAC either (no un-key)", fails)
        check(at_varac("BUSY OFF") == 0 and not b.logged("VarAC: released"), "VarAC is still held: the kept key-up did not count as VarAC transmitting", fails)
        check(len(b.vara.got("LISTEN ON")) == 1, "VARA was not told to listen again in the middle of Subspace's message", fails)
        t.join(8.0)
        check(wait_for(lambda: at_varac("BUSY OFF") == 1, 4.0), "VarAC released after Subspace's message", fails)
        time.sleep(0.3)
        for line in ("PENDING", "PTT ON"):
            b.vara.say(line)
        check(wait_for(lambda: at_varac("PENDING") == 1 and at_varac("PTT ON") == 1, 1.0), "radio free: VARA's PENDING and PTT ON reach VarAC", fails)
        b.vara.say("PTT OFF")
        b.vara.say("CANCELPENDING")
        check(wait_for(lambda: at_varac("PTT OFF") == 1 and at_varac("CANCELPENDING") == 1, 1.0), "and its PTT OFF and CANCELPENDING", fails)
        time.sleep(1.4)                  # VARA's burst hold (1.0 s here) is over

        # a PTT ON kept back whose PTT OFF never comes; the hold ends; VARA keys again
        t = _send(b, frames=1, frame_s=1.0)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0), "Subspace's next message is granted and keys", fails)
        b.vara.say("PTT ON")             # kept back; no PTT OFF follows
        t.join(8.0)
        check(wait_for(lambda: at_varac("BUSY OFF") == 2, 4.0), "VarAC released after it", fails)
        time.sleep(0.3)
        b.vara.say("PTT ON")
        b.vara.say("PTT OFF")
        check(wait_for(lambda: at_varac("PTT ON") == 2 and at_varac("PTT OFF") == 2, 1.0),
              "a later PTT ON is passed, and so is its PTT OFF (VarAC keyed, VarAC un-keys)", fails)
        time.sleep(1.4)

        # the reply wait: VarAC is held, VARA listens and may answer a caller
        t = _send(b, frames=1, frame_s=0.4, reply_ms=3000)
        t.join(8.0)
        check(wait_for(lambda: b.logged("Subspace: keeps the radio for the reply it expects"), 2.0), "Subspace's reply wait begins", fails)
        check(wait_for(lambda: len(b.vara.got("LISTEN ON")) == 4, 1.0) and at_varac("BUSY OFF") == 2, "VARA listens again, VarAC stays held", fails)
        b.vara.say("PENDING")
        b.vara.say("PTT ON")
        check(wait_for(lambda: at_varac("PENDING") == 2 and at_varac("PTT ON") == 3, 1.0), "VARA answers a caller in the reply wait: its lines reach VarAC", fails)
        b.vara.say("PTT OFF")
        check(wait_for(lambda: at_varac("PTT OFF") == 3, 1.0), "and its PTT OFF", fails)
    finally:
        b.stop()
    return fails


SCENARIOS[33] = ("[1.0.12] VARA keys although told LISTEN OFF: its PTT lines are kept back from VarAC", scenario_33)


def scenario_34():
    """[1.0.12] VarAC's TUNE is a start command. Radio free: it goes to VARA at once and the
    others wait. While another program has the radio: it is kept back; TUNE OFF before the
    release throws it away (and goes on to VARA itself); without TUNE OFF it is passed on at
    the release. TUNE ? (a question) always goes through."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []

    def at_vara(line):
        return len(b.vara.got(line))

    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        # radio free
        b.varac.say("TUNE 0")
        check(wait_for(lambda: at_vara("TUNE 0") == 1, 1.0) and wait_for(lambda: b.logged("given to VARA at once: TUNE 0"), 1.0),
              "radio free: TUNE goes to VARA at once, as a numbered start", fails)
        b.vara.say("PTT ON")
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: b.subspace.wait_reasons == ["VARA TX"], 2.0), "Subspace's message waits for the tune", fails)
        b.varac.say("TUNE OFF")
        b.vara.say("PTT OFF")
        check(wait_for(lambda: b.logged("TX: VarAC start 1: SENT, completed"), 2.0), "the tune's end is in the log", fails)
        check(wait_for(lambda: len(b.subspace.sends) == 1, 4.0), "Subspace is granted after the tune", fails)
        # another program has the radio (Subspace's message, 2.5 s)
        t.join(8.0)
        time.sleep(1.5)
        t = _send(b, frames=1, frame_s=2.5)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0), "Subspace's next message is granted and keys", fails)
        b.varac.say("TUNE ?")
        check(wait_for(lambda: at_vara("TUNE ?") == 1, 1.0), "TUNE ? (a question) goes to VARA although VarAC is held", fails)
        b.varac.say("TUNE 0")
        time.sleep(0.4)
        check(at_vara("TUNE 0") == 1 and b.logged("kept back until the release: TUNE 0"), "TUNE during Subspace's message is kept back", fails)
        b.varac.say("TUNE OFF")
        check(wait_for(lambda: at_vara("TUNE OFF") == 2, 1.0) and wait_for(lambda: b.logged("thrown away after"), 1.0),
              "TUNE OFF before the release: the kept TUNE is thrown away, TUNE OFF goes on", fails)
        t.join(8.0)
        time.sleep(1.5)
        check(at_vara("TUNE 0") == 1, "nothing is tuned at the release", fails)
        # kept, and no TUNE OFF before the release
        t = _send(b, frames=1, frame_s=1.0)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0), "a third message is granted and keys", fails)
        b.varac.say("TUNE 0")
        time.sleep(0.3)
        check(at_vara("TUNE 0") == 1, "TUNE is kept back again", fails)
        t.join(8.0)
        check(wait_for(lambda: at_vara("TUNE 0") == 2, 4.0), "no TUNE OFF came: the kept TUNE is passed on at the release", fails)
        b.vara.say("PTT ON")
        b.varac.say("TUNE OFF")
        b.vara.say("PTT OFF")
        time.sleep(0.3)
    finally:
        b.stop()
    return fails


SCENARIOS[34] = ("[1.0.12] VarAC's TUNE is a start command: at once, kept back, thrown away, passed on", scenario_34)


def scenario_35():
    """[1.0.14] Xarantine's hold command, setting varac/xarantine_tx_hold. (a) on: the modem
    gets TXHOLD ON just before the layer's LISTEN OFF, and TXHOLD OFF at the release before a
    kept CONNECT. (b) none of the answers to the layer's own lines reaches VarAC. (c) on, but
    the modem answers TXHOLD with WRONG (VARA): said once, not sent again, the grant still
    comes from the OK to LISTEN OFF, VarAC sees no WRONG. (d) off, the default: no TXHOLD line
    ever reaches the modem."""
    if not BIN:
        return _study_skip()
    fails = []

    def at_modem(b):
        return [t for t, _ in b.vara.cmd.lines]

    def message(b, frame_s, what):
        t = _send(b, frames=1, frame_s=frame_s)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0), what, fails)
        return t

    # (a) (b)
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n",
              varac_extra="xarantine_tx_hold = on\n")
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "(a) VarAC connected through the layer; both programs ask", fails)
        check(b.logged("xarantine_tx_hold is on"), "(a) the log says at the start that the hold command is used", fails)
        # [1.0.15, TODO 382] CAT Watch 0.13.11 takes the layer's ports from the ONE line before
        # the start line, and the study line from just after it: nothing may stand between
        ls = b.log_lines()
        i = next((k for k, l in enumerate(ls) if " started; holds: " in l), -1)
        check(i > 0 and "layer: VarAC side " in ls[i - 1],
              "(a) [1.0.15] the layer's ports line stands directly before the start line", fails)
        check(0 <= i < len(ls) - 1 and "study build: ask / grant" in ls[i + 1],
              "(a) [1.0.15] the study line stands directly after the start line", fails)
        j = next((k for k, l in enumerate(ls) if "xarantine_tx_hold is on" in l), -1)
        check(j > i + 1, "(a) [1.0.15] the hold note comes after both start lines", fails)
        n0 = len(at_modem(b))
        ok0 = len(b.varac.got("OK"))
        t = message(b, 1.5, "(a) Subspace's message is granted and keys")
        seq = at_modem(b)[n0:]
        check(seq[:2] == ["TXHOLD ON", "LISTEN OFF"], "(a) the modem got TXHOLD ON, then LISTEN OFF: %r" % seq[:3], fails)
        b.varac.say("CONNECT WM8Q K7RIE")
        time.sleep(0.4)
        check("CONNECT WM8Q K7RIE" not in at_modem(b), "(a) VarAC's CONNECT during the message is kept back", fails)
        t.join(8.0)
        check(wait_for(lambda: "CONNECT WM8Q K7RIE" in at_modem(b), 4.0), "(a) the kept CONNECT is passed on at the release", fails)
        seq = at_modem(b)[n0:]
        check("TXHOLD OFF" in seq and "CONNECT WM8Q K7RIE" in seq and seq.index("TXHOLD OFF") < seq.index("CONNECT WM8Q K7RIE"),
              "(a) TXHOLD OFF reached the modem before the kept CONNECT: %r" % seq, fails)
        check(seq.count("TXHOLD ON") == 1 and seq.count("TXHOLD OFF") == 1, "(a) one TXHOLD ON and one TXHOLD OFF for the one hold", fails)
        time.sleep(0.4)
        check(len(b.varac.got("OK")) == ok0 + 1,
              "(b) VarAC got one OK, for its CONNECT, and none of the answers to the layer's own lines (%d)"
              % (len(b.varac.got("OK")) - ok0), fails)
        check(not b.logged("it has no hold command"), "(a) no complaint about the modem", fails)
    finally:
        b.stop()

    # (c)
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n",
              varac_extra="xarantine_tx_hold = on\n")
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "(c) VarAC connected through the layer; both programs ask", fails)
        b.vara.cmd.answer = lambda text: "WRONG" if text.startswith("TXHOLD") else "OK"
        t = message(b, 0.6, "(c) the modem answers TXHOLD ON with WRONG: Subspace is granted all the same")
        check(wait_for(lambda: b.logged("it has no hold command"), 1.0), "(c) the log says the modem has no hold command", fails)
        t.join(8.0)
        time.sleep(1.5)
        t = message(b, 0.6, "(c) a second message is granted")
        t.join(8.0)
        time.sleep(0.5)
        seq = at_modem(b)
        check(seq.count("TXHOLD ON") == 1 and seq.count("TXHOLD OFF") == 0,
              "(c) TXHOLD was sent once and never again (ON %d, OFF %d)" % (seq.count("TXHOLD ON"), seq.count("TXHOLD OFF")), fails)
        check(len(b.varac.got("WRONG")) == 0, "(c) VarAC saw no WRONG", fails)
        check(len([x for x in b.log_lines() if "it has no hold command" in x]) == 1, "(c) said once", fails)
    finally:
        b.stop()

    # (d)
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    try:
        b.start()
        check(b.connect_varac() and _asking(b), "(d) VarAC connected through the layer; both programs ask", fails)
        t = message(b, 0.6, "(d) setting off: Subspace's message is granted and keys")
        t.join(8.0)
        time.sleep(0.5)
        check(not any(x.startswith("TXHOLD") for x in at_modem(b)), "(d) no TXHOLD line reached the modem", fails)
        check("LISTEN OFF" in at_modem(b), "(d) LISTEN OFF did, as before", fails)
    finally:
        b.stop()
    return fails


SCENARIOS[35] = ("[1.0.14] Xarantine's hold command: TXHOLD with the setting on, WRONG from the modem, off by default", scenario_35)


def scenario_36():
    """[1.0.14] A key-up of the modem's that no start command of VarAC's began (the modem's
    own tune button) gets its one TX line at its PTT OFF. (a) radio free: one line, with the
    seconds; Subspace's message waits meanwhile, as before. (b) VarAC's own TUNE: its numbered
    line, and no line of the new kind. (c) inside a link: none. (d) a PTT ON kept back while
    another program has the radio: none (the radio was not keyed for it). (e) PTT ON, then
    VarAC's connection closes: the line says no end was seen."""
    if not BIN:
        return _study_skip()
    b = Bench(subspace_ask=True, fldigi_ask=True, layer=True, extra_ini="vara_burst_hold_s = 1.0\n")
    fails = []
    OWN = "TX: modem keyed with no VarAC command: SENT"

    def own():
        return [x for x in b.log_lines() if OWN in x]

    try:
        b.start()
        check(b.connect_varac() and _asking(b), "VarAC connected through the layer; both programs ask", fails)
        # (a)
        b.vara.say("PTT ON")
        check(wait_for(lambda: len(b.varac.got("PTT ON")) == 1, 1.0), "(a) the modem's PTT ON reaches VarAC", fails)
        t = _send(b, frames=1, frame_s=0.4)
        check(wait_for(lambda: b.subspace.wait_reasons == ["VARA TX"], 2.0), "(a) Subspace's message waits for the modem's key-up", fails)
        check(len(own()) == 0, "(a) no TX line before the PTT OFF", fails)
        time.sleep(0.6)
        b.vara.say("PTT OFF")
        check(wait_for(lambda: len(own()) == 1, 1.0), "(a) one TX line at the PTT OFF", fails)
        line = own()[0] if own() else ""
        check("(PTT off " in line and " s after keyed)" in line, "(a) it says how long the modem was keyed: %s" % line[31:], fails)
        check(wait_for(lambda: len(b.subspace.sends) == 1, 4.0), "(a) Subspace is granted after it", fails)
        t.join(8.0)
        time.sleep(1.5)
        # (b)
        b.varac.say("TUNE 0")
        check(wait_for(lambda: b.logged("given to VARA at once: TUNE 0"), 1.0), "(b) VarAC's TUNE is a numbered start", fails)
        b.vara.say("PTT ON")
        time.sleep(0.3)
        b.varac.say("TUNE OFF")
        b.vara.say("PTT OFF")
        check(wait_for(lambda: b.logged("TX: VarAC start 1: SENT, completed"), 2.0), "(b) its numbered TX line is written", fails)
        check(len(own()) == 1, "(b) and no line of the new kind", fails)
        time.sleep(1.4)
        # (c)
        b.vara.say("CONNECTED WM8Q K9RXX 500")
        check(wait_for(lambda: b.logged("VarAC: link open"), 1.0), "(c) a link opens", fails)
        b.vara.say("PTT ON")
        time.sleep(0.2)
        b.vara.say("PTT OFF")
        time.sleep(0.3)
        check(len(own()) == 1, "(c) a key-up inside the link gets no line", fails)
        b.vara.say("DISCONNECTED")
        check(wait_for(lambda: b.logged("VarAC: link closed"), 1.0), "(c) the link closes", fails)
        time.sleep(0.3)
        # (d)
        t = _send(b, frames=1, frame_s=1.5)
        check(wait_for(lambda: b.flrig.ptt == 1, 2.0), "(d) Subspace's message is granted and keys", fails)
        b.vara.say("PTT ON")
        time.sleep(0.3)
        b.vara.say("PTT OFF")
        time.sleep(0.3)
        check(sum("FAULT: VARA said" in x for x in b.log_lines()) == 2, "(d) the modem's PTT lines are kept back as faults", fails)
        check(len(own()) == 1, "(d) and get no TX line", fails)
        t.join(8.0)
        check(wait_for(lambda: len(b.varac.got("BUSY OFF")) >= 1, 4.0), "(d) VarAC released after the message", fails)
        time.sleep(1.5)
        # (e)
        b.vara.say("PTT ON")
        check(wait_for(lambda: len(b.varac.got("PTT ON")) == 4, 1.0), "(e) radio free: the modem's PTT ON reaches VarAC", fails)
        b.varac.close()
        check(wait_for(lambda: len(own()) == 2, 2.0), "(e) VarAC's connection closes: a second line", fails)
        check(own() and "no end seen: the command connection closed" in own()[-1], "(e) it says no end was seen", fails)
    finally:
        b.stop()
    return fails


SCENARIOS[36] = ("[1.0.14] The modem keyed with no VarAC command (its own tune button): one TX line at its PTT OFF", scenario_36)


def main(argv):
    if not BIN:
        print("set ARBITER_BIN to the arbiter program, for example ARBITER_BIN=build/arbiter")
        return 2
    picks = [int(a) for a in argv] or sorted(SCENARIOS)
    print("arbiter under test: %s" % BIN)
    total_fail = 0
    for n in picks:
        title, fn = SCENARIOS[n]
        print("%d. %s" % (n, title))
        fails = fn()
        print("   => %s\n" % ("PASS" if not fails else "FAIL (%d)" % len(fails)))
        total_fail += len(fails)
    print("ALL PASS" if not total_fail else "%d check(s) failed" % total_fail)
    return 0 if not total_fail else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
