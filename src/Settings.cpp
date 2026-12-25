#include "Settings.h"

#include <QFileInfo>
#include <QSettings>

static bool onOff(const QVariant &v, bool dflt) {
    if (!v.isValid()) return dflt;
    QString s = v.toString().trimmed().toLower();
    if (s == "on" || s == "true" || s == "yes" || s == "1") return true;
    if (s == "off" || s == "false" || s == "no" || s == "0") return false;
    return dflt;
}

Settings Settings::load(const QString &iniPath) {
    Settings s;
    s.iniLookedAt = iniPath;
    if (iniPath.isEmpty() || !QFileInfo::exists(iniPath))
        return s;
    QSettings ini(iniPath, QSettings::IniFormat);
    s.iniPath = iniPath;
    auto str = [&](const char *k, const QString &d) { return ini.value(k, d).toString().trimmed(); };
    auto num = [&](const char *k, double d) { bool ok; double v = ini.value(k, d).toDouble(&ok); return ok ? v : d; };
    s.flrigHost = str("ports/flrig_host", s.flrigHost);
    s.flrigPort = int(num("ports/flrig_port", s.flrigPort));
    s.subspaceHost = str("ports/subspace_host", s.subspaceHost);
    s.subspacePort = int(num("ports/subspace_port", s.subspacePort));
    s.fldigiHost = str("ports/fldigi_host", s.fldigiHost);
    s.fldigiPort = int(num("ports/fldigi_port", s.fldigiPort));
    s.courierHost = str("ports/courier_host", s.courierHost);
    s.courierPort = int(num("ports/courier_port", s.courierPort));
    s.holdSubspace = onOff(ini.value("holds/subspace"), s.holdSubspace);
    s.holdFldigi = onOff(ini.value("holds/fldigi"), s.holdFldigi);
    s.holdVarac = onOff(ini.value("holds/varac"), s.holdVarac);
    s.holdCourier = onOff(ini.value("holds/courier"), s.holdCourier);
    s.pollMs = int(num("timing/poll_ms", s.pollMs));
    s.statePollS = num("timing/state_poll_s", s.statePollS);
    s.subspaceFrameGapS = num("timing/subspace_frame_gap_s", s.subspaceFrameGapS);
    s.subspaceReplyMaxS = num("timing/subspace_reply_max_s", s.subspaceReplyMaxS);
    s.varaPttMatchS = num("timing/vara_ptt_match_s", s.varaPttMatchS);
    s.varaBurstHoldS = num("timing/vara_burst_hold_s", s.varaBurstHoldS);
    s.unknownGuardS = num("timing/unknown_guard_s", s.unknownGuardS);
    s.unkeyClaimS = num("timing/unkey_claim_s", s.unkeyClaimS);
    s.xmlrpcTimeoutS = num("timing/xmlrpc_timeout_s", s.xmlrpcTimeoutS);
    s.reconnectS = num("timing/reconnect_s", s.reconnectS);
    s.layerCmdPort = int(num("varac/layer_port", s.layerCmdPort));
    s.layerKissPort = int(num("varac/layer_kiss_port", s.layerKissPort));
    s.layerVaraCmdPort = int(num("varac/layer_vara_port", s.layerVaraCmdPort));
    s.layerVaraKissPort = int(num("varac/layer_vara_kiss_port", s.layerVaraKissPort));
    s.layerVaraWaitS = num("varac/layer_vara_wait_s", s.layerVaraWaitS);
    s.layerConfirmWaitS = num("varac/layer_confirm_wait_s", s.layerConfirmWaitS);
    s.layerLogLines = onOff(ini.value("varac/layer_log_lines"), s.layerLogLines);
    s.xarantineTxHold = onOff(ini.value("varac/xarantine_tx_hold"), s.xarantineTxHold);
    s.fldigiAskLeaseMs = int(num("ask/fldigi_lease_ms", s.fldigiAskLeaseMs));
    s.courierAskLeaseMs = int(num("ask/courier_lease_ms", s.courierAskLeaseMs));
    s.subspaceAskLeaseMs = int(num("ask/subspace_lease_ms", s.subspaceAskLeaseMs));
    s.subspaceAskRenewS = num("ask/subspace_renew_s", s.subspaceAskRenewS);
    s.logFile = str("log/file", s.logFile);
    if (s.pollMs < 50) s.pollMs = 50;

    // [1.0.12] Keys of the hold method, still in a settings file written for an older
    // arbiter: not read any more, and said so at start-up (a key that silently stopped
    // working is a trap). "lever = layer" says what is the case anyway and is not named.
    for (const char *k : {"timing/renew_s", "timing/varac_dead_s", "timing/vara_stale_s", "varac/log_path",
                          "varac/db_path", "varac/varac_renew_s", "varac/unkey_block_label",
                          "varac/unkey_block_ms", "varac/unkey_block_renew_s", "ask/subspace", "ask/fldigi"})
        if (ini.contains(k)) s.goneKeys << QString(k).replace('/', ": ");
    QString const lever = str("varac/lever", "layer").toLower();
    if (lever != "layer") s.goneKeys << "varac: lever = " + lever;
    return s;
}

QString Settings::defaultIniText() {
    return QStringLiteral(
        "# Arbiter settings. The program needs none of this: these are its defaults.\n"
        "# Every number has its basis stated: \"measured\" on a real station, or \"chosen\".\n"
        "# Only the keys present here override the built-in values. Change, restart.\n"
        "#\n"
        "# One program has the radio at a time, by permission: Subspace and fldigi-subspace\n"
        "# ask the arbiter before they transmit; VarAC reaches the VARA modem through the\n"
        "# arbiter. Since 1.0.12 there is no other method: the keys of the older hold method\n"
        "# (lever, log_path, db_path, varac_renew_s, unkey_block_*, renew_s, varac_dead_s,\n"
        "# vara_stale_s, and subspace / fldigi under [ask]) are gone and are not read.\n"
        "\n[ports]\n"
        "flrig_host = 127.0.0.1\nflrig_port = 12345\n"
        "subspace_host = 127.0.0.1\nsubspace_port = 2442\n"
        "fldigi_host = 127.0.0.1\nfldigi_port = 7362\n"
        "# HF Courier (K7VDA): its XML-RPC server, on only when HF Courier is set to\n"
        "# coordinate with the arbiter (Settings > Arbiter). Optional: a station that does\n"
        "# not run HF Courier shows it as not detected, which is harmless.\n"
        "courier_host = 127.0.0.1\ncourier_port = 7390\n"
        "\n[holds]\n"
        "# on / off per program: does it take part. Off = Subspace, fldigi or HF Courier is\n"
        "# not asked to ask, VarAC is not held by the layer; that program then transmits\n"
        "# unchecked. The same as the \"Enable Arb\" box in the window. HF Courier has no\n"
        "# read-only state query, so off also means the arbiter stops watching it.\n"
        "subspace = on\nfldigi = on\nvarac = on\ncourier = on\n"
        "\n[timing]\n"
        "# poll_ms: how often flrig and fldigi are asked. chosen. flrig answers rig.get_ptt\n"
        "# from its cache in about 0 ms; one poll is the reaction time.\n"
        "poll_ms = 200\n"
        "# state_poll_s: how often Subspace is asked STATION.GET_BUSY (ARQ state). chosen.\n"
        "state_poll_s = 2\n"
        "# subspace_frame_gap_s: a Subspace message is still in progress this long after\n"
        "# its PTT drops. measured: 1.2 to 1.6 s between frames, 1.4 s between two queued\n"
        "# messages (WM8Q 2026-10-29); must stay under the 3.75 s Subspace slot.\n"
        "subspace_frame_gap_s = 2.5\n"
        "# subspace_reply_max_s: the longest time Subspace keeps the radio after a message\n"
        "# to hear the reply it expects, whatever time Subspace itself names.\n"
        "# chosen: 120 s, over Subspace's longest allowance (Slow speed, 96 s).\n"
        "subspace_reply_max_s = 120\n"
        "# vara_ptt_match_s: a PTT change read from flrig this recently may be a program's\n"
        "# whose own report has not arrived yet; it is not called \"program unknown\". chosen.\n"
        "vara_ptt_match_s = 2\n"
        "# vara_burst_hold_s: after a VARA PTT OFF (or a PENDING connect request) VARA\n"
        "# keeps the radio this long, so the gaps between VARA's bursts do not hand the\n"
        "# radio to another program. measured: up to 11.5 s between frames inside a link\n"
        "# (K7RIE), 3 s between connect requests (WM8Q).\n"
        "vara_burst_hold_s = 12\n"
        "# unknown_guard_s: keying no program claims counts as busy this long after the\n"
        "# unkey. measured: VARA bursts pause up to 11.5 s (K7RIE).\n"
        "unknown_guard_s = 15\n"
        "# unkey_claim_s: a program that reported itself transmitting this recently still\n"
        "# owns the keyed radio. measured: fldigi reports RX about 1 s before its PTT off\n"
        "# reaches flrig.\n"
        "unkey_claim_s = 3\n"
        "# xmlrpc_timeout_s: a stalled flrig or fldigi must not stall the arbiter. chosen.\n"
        "xmlrpc_timeout_s = 1\n"
        "# reconnect_s: retry interval for a program that is not answering. chosen.\n"
        "reconnect_s = 5\n"
        "\n[varac]\n"
        "# The layer: VarAC reaches VARA through the arbiter. VarAC connects to layer_port,\n"
        "# layer_port + 1 and layer_kiss_port (VARA HF's usual 8300 / 8301 / 8100, so VarAC\n"
        "# needs no change); the arbiter connects on to VARA, which is moved to\n"
        "# layer_vara_port (+ 1) and layer_vara_kiss_port in VARA.ini. While another program\n"
        "# has the radio VarAC is told BUSY ON and VARA is told LISTEN OFF, and VarAC's start\n"
        "# commands (CONNECT, CQFRAME, TUNE, a broadcast) wait in the arbiter (measured with\n"
        "# VarAC 16.1.8 and VARA HF 4.9.0, 2026-11-20). VarAC reaches VARA only while the\n"
        "# arbiter runs.\n"
        "layer_port = 8300\nlayer_kiss_port = 8100\n"
        "layer_vara_port = 8310\nlayer_vara_kiss_port = 8110\n"
        "# layer_vara_wait_s: how long VarAC's connection waits for VARA to listen. chosen;\n"
        "# VARA under Wine took 12 to 20 s (measured).\n"
        "layer_vara_wait_s = 120\n"
        "# layer_confirm_wait_s: a Subspace or fldigi that asks is granted only after VARA\n"
        "# answered the arbiter's LISTEN OFF (VARA then answers no caller). No answer in\n"
        "# this time: not granted, said in the log and the window; Release grants it.\n"
        "# chosen: twice the slowest answer seen, 2.6 s (VARA HF under Wine).\n"
        "layer_confirm_wait_s = 5\n"
        "# layer_log_lines: every command line between VarAC and VARA in the log.\n"
        "layer_log_lines = on\n"
        "# xarantine_tx_hold: on ONLY when the modem is Xarantine with its hold command\n"
        "# (TXHOLD). The arbiter then sends TXHOLD ON with every LISTEN OFF and TXHOLD OFF\n"
        "# at the release: while held, Xarantine starts nothing and plays nothing, also\n"
        "# not from its own tune button. Leave off with VARA: VARA does not know the\n"
        "# command.\n"
        "xarantine_tx_hold = off\n"
        "\n[ask]\n"
        "# Subspace and fldigi-subspace ask the arbiter before they transmit and wait,\n"
        "# inside the program, for the grant. A Subspace or fldigi that cannot ask is shown\n"
        "# as a FAULT; it is not held.\n"
        "# fldigi_lease_ms: each state query (every poll_ms) keeps fldigi asking this long;\n"
        "# a stopped arbiter's asking ends within it and fldigi starts as without it. chosen.\n"
        "fldigi_lease_ms = 3000\n"
        "# courier_lease_ms: the same for HF Courier (ask_state). chosen: 3000, matching\n"
        "# fldigi (K7VDA assumed about 3 s); 15 polls inside one lease.\n"
        "courier_lease_ms = 3000\n"
        "# subspace_lease_ms, subspace_renew_s: the same for Subspace (TX.SET_ASK). chosen.\n"
        "subspace_lease_ms = 15000\nsubspace_renew_s = 5\n"
        "\n[log]\n"
        "# file: relative to this ini's folder (or to the data folder without an ini).\n"
        "file = arbiter.log\n");
}
