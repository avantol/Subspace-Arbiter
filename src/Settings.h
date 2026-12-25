#pragma once
// Every number the arbiter uses, with its basis stated in defaultIniText().
// The defaults ARE the configuration: a station needs no ini file. One is
// read only if it exists (or --ini names it), and only the keys present
// override the defaults.
#include <QString>
#include <QStringList>

struct Settings {
    // [ports]
    QString flrigHost = "127.0.0.1";
    int flrigPort = 12345;
    QString subspaceHost = "127.0.0.1";
    int subspacePort = 2442;
    QString fldigiHost = "127.0.0.1";
    int fldigiPort = 7362;
    QString courierHost = "127.0.0.1";
    int courierPort = 7390;        // HF Courier's XML-RPC server (K7VDA, 2026-12-24)
    // [holds]: does the program take part (asked to ask; VarAC: held by the layer)
    bool holdSubspace = true;
    bool holdFldigi = true;
    bool holdVarac = true;
    bool holdCourier = true;       // HF Courier is optional: this only matters when it runs
    // [timing]
    int pollMs = 200;              // chosen: flrig answers get_ptt from cache; one poll = reaction time
    double statePollS = 2;         // chosen: STATION.GET_BUSY backstop
    double subspaceFrameGapS = 2.5;// measured: PTT drops 1.2-1.6 s between frames, 1.4 s between queued messages
    double subspaceReplyMaxS = 120;// chosen: over Subspace's longest reply allowance (Slow speed, 96 s)
    double varaPttMatchS = 2;      // chosen: a PTT change this fresh may be a program's whose report is still on its way
    double varaBurstHoldS = 12;    // measured: VARA pauses up to 11.5 s inside a link, 3 s between connect requests
    double unknownGuardS = 15;     // measured: VARA bursts pause up to 11.5 s (K7RIE)
    double unkeyClaimS = 3;        // measured: fldigi reports RX ~1 s before its PTT off reaches flrig
    double xmlrpcTimeoutS = 1;     // chosen
    double reconnectS = 5;         // chosen
    // [varac] the layer between VarAC and VARA: since 1.0.12 the only method
    int layerCmdPort = 8300;       // VARA HF's usual command port (data = +1): VarAC needs no change
    int layerKissPort = 8100;      // VARA HF's usual KISS port
    int layerVaraCmdPort = 8310;   // chosen: where VARA is moved to in VARA.ini (data = +1)
    int layerVaraKissPort = 8110;  // chosen
    double layerVaraWaitS = 120;   // chosen: VARA under Wine took 12 to 20 s to listen (measured)
    double layerConfirmWaitS = 5;  // chosen: twice the slowest OK to LISTEN OFF seen (2.6 s, VARA under Wine)
    bool layerLogLines = true;     // every command line between VarAC and VARA goes to the log
    // [1.0.14] The modem is Xarantine with its hold command: the layer sends TXHOLD ON with
    // every LISTEN OFF and TXHOLD OFF at the release. OFF unless set: VARA does not know the
    // command, and nothing new is sent to VARA (Andy 2026-12-04).
    bool xarantineTxHold = false;
    // [ask]
    int fldigiAskLeaseMs = 3000;       // chosen: 15 state queries inside one lease
    int courierAskLeaseMs = 3000;      // chosen: matches fldigi (K7VDA assumed ~3 s); 15 polls per lease
    int subspaceAskLeaseMs = 15000;    // chosen: three renewals inside one lease
    double subspaceAskRenewS = 5;      // chosen
    // [log]
    QString logFile = "arbiter.log";

    QString iniPath;               // the file read, if any (for the log line)
    QString iniLookedAt;           // where the file is looked for, there or not (Setup names it)
    QStringList goneKeys;          // [1.0.12] keys of the hold method found in the file: not read, said at start-up

    // Reads the ini over the defaults. A missing file is fine.
    static Settings load(const QString &iniPath);
    // The documented template.
    static QString defaultIniText();
};
