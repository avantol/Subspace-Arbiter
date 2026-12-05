#pragma once
// [study] The layer between VarAC and the VARA modem (varac/lever = layer).
// VarAC connects here on its usual ports; the layer connects on to VARA, which
// has been moved to other ports in VARA.ini. Everything is passed on unchanged,
// except while the arbiter holds VarAC:
//   - VarAC is told "BUSY ON" (VarAC then waits by itself with a CQ, a connect,
//     a beacon or a broadcast, and sends it in full after "BUSY OFF"); VARA's
//     own BUSY ON / BUSY OFF are kept back and their last value remembered
//   - VARA is told "LISTEN OFF" (it answers no caller; what it receives still
//     arrives), and VarAC's own LISTEN lines are sent again at the release
//   - a start command that VarAC sent in the same instant (CONNECT, CQFRAME, a
//     frame on the KISS port) is kept back and passed on at the release
//   - [1.0.12] VarAC's TUNE is a start command too (it keys VARA): kept back the same
//     way, and thrown away when VarAC sends TUNE OFF before the release
//   - [1.0.12] should VARA key all the same while it was told LISTEN OFF (PENDING,
//     PTT ON, and the PTT OFF that ends it), those lines are kept back from VarAC:
//     VarAC keys the radio on VARA's PTT ON and un-keys it on PTT OFF, and neither
//     may reach a radio that is another program's. They are logged as a fault and
//     do not count as VarAC transmitting (the radio was not keyed for them).
// All of it measured with the real VarAC 16.1.8 and VARA HF 4.9.0, 2026-11-20.
// The layer never makes up a "PTT ON" and never sends VARA a command that
// transmits by itself: its only commands of its own are LISTEN lines.
// Since 1.0.12 the layer is the only way the arbiter deals with VarAC and VARA.

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>

struct Settings;
class Log;

class VaraLayer : public QObject {
    Q_OBJECT
public:
    struct Snapshot {
        bool link = false;      // a CONNECTED link
        bool ptt = false;       // PTT ON without OFF
        double pttT = 0;        // arrival of the last PTT line
        double burstT = 0;      // last moment VARA was transmitting or about to (PENDING, a start command)
    };
    VaraLayer(const Settings &s, Log &log, QObject *parent = nullptr);
    void logStartNotes();   // [1.0.15] start notes that must come AFTER the arbiter's two start lines
    bool listening() const { return m_listening; }
    bool connected() const { return m_cmd.varac && m_cmd.varaOpen; }   // VarAC and VARA both
    QString status() const;
    Snapshot snapshot() const;
    // false while VarAC or VARA is not connected: nothing to hold. listening: VarAC is told
    // BUSY ON but VARA keeps answering callers (a wait in which no one here transmits);
    // called again on a standing hold it only changes that
    bool hold(bool listening = false);
    bool release();   // the kept start commands go to VARA, then VarAC's own LISTEN lines, then BUSY OFF
    bool held() const { return m_held; }   // ends by itself when VarAC closes its connection
    // [1.0.11] VarAC is held, VARA was told LISTEN OFF and has answered it: VARA answers no
    // caller now. VARA's lines come in the order it wrote them, so an answer to a caller
    // that it began before it read LISTEN OFF (PENDING, PTT ON) is here before this turns
    // true. Until then the arbiter grants nobody (Arbiter::modemStoodDown).
    bool stoodDown() const { return m_held && m_deaf && m_offConfirmed; }
    int kept() const { return int(m_kept.size()); }
    void close();

signals:
    void changed();   // VarAC started something, or VARA said something that changes who has the radio

private:
    struct Pipe {
        QString name;
        QTcpServer server;
        QTcpSocket *varac = nullptr, *vara = nullptr;
        bool varaOpen = false;
        int listenPort = 0, varaPort = 0;
        double dialUntil = 0;
        bool waitLogged = false;
        int gen = 0;                      // counts VarAC's connections, so a late timer finds its own gone
        QByteArray fromVarac, fromVara;   // command pipe: a line not yet complete
    };
    struct Kept {
        bool kiss;
        QByteArray payload;
        double t;
        int n;                            // its start number
    };
    // The start command VARA has now: every start command of VarAC's gets a number when it
    // arrives, and one log line for its end, as Subspace's messages and fldigi's starts have.
    struct Open {
        int n = 0;                        // 0 = none
        double t = 0;                     // when it went to VARA
        int keyed = 0;                    // VARA's PTT ON lines since then
        double onT = 0;                   // the first of them
        bool connect = false;             // (set by passed()) a CONNECT: ends with CONNECTED or DISCONNECTED
    };

    void open(Pipe &p, const QString &name, int listenPort, int varaPort);
    void accepted(Pipe &p);
    void dial(Pipe &p);
    void closePipe(Pipe &p, const QString &why);
    void fromVaracSide(Pipe &p);
    void fromVaraSide(Pipe &p);
    void varacLine(const QString &line);
    void varaLine(const QString &line);
    void toVarac(const QString &line);
    void toVara(const QString &line, bool own);
    void started(const QString &what);
    void passed(int n, bool connect);            // start n is at VARA now
    void endOpen(const QString &how);            // the one log line for its end
    void noEnd(const QString &why);              // it got no end of its own
    void ownEnd(const QString &why);             // [1.0.14] the one log line for a key-up no start command began
    static bool isConnect(const Kept &k) { return !k.kiss && k.payload.toUpper().startsWith("CONNECT "); }
    static bool isTune(const Kept &k) { return !k.kiss && k.payload.toUpper().startsWith("TUNE "); }
    // [1.0.12] "TUNE 0" (a level) keys VARA; "TUNE ?" asks for the level, "TUNE OFF" ends it
    static bool isTuneStart(const QString &word) {
        return word.startsWith("TUNE ") && word != "TUNE ?" && word != "TUNE OFF";
    }
    void keep(bool kiss, const QByteArray &payload, const QString &shown);
    bool dropKept(const QString &why);   // true when a CONNECT was among them
    void dropKeptTune(const QString &why);
    void passKept();
    void say(const QString &text);       // one traffic line in the log, when layer_log_lines is on
    void setDeaf(bool deaf);             // LISTEN OFF to VARA, or VarAC's own LISTEN lines again
    // [1.0.14] Xarantine's hold command, only with the setting varac/xarantine_tx_hold = on.
    // TXHOLD ON goes to the modem just before each LISTEN OFF of the layer's own, TXHOLD OFF
    // at the release before any kept start command (a held Xarantine answers CONNECT, CQFRAME
    // and TUNE with WRONG). While held, Xarantine starts nothing and plays nothing, also not
    // from its own tune button: the arbiter cannot stop a modem's sound, the modem can
    // (WM8Q 2026-12-04: VARA's own tune tone went out on top of Subspace's signal; TODO 378).
    // The grant still waits for the OK to LISTEN OFF, which the modem reads after TXHOLD ON.
    void txHold(bool on);

    Log &m_log;
    Pipe m_cmd, m_data, m_kiss;
    double m_varaWaitS;
    bool m_logLines;
    bool m_txHoldSet;                // [1.0.14] the setting varac/xarantine_tx_hold
    bool m_txHeld = false;           // the modem was told TXHOLD ON and not yet TXHOLD OFF
    bool m_txHoldRefused = false;    // the modem answered TXHOLD with WRONG: not sent again on this connection
    bool m_listening = false, m_closing = false;
    QString m_portTrouble;

    bool m_held = false;
    bool m_deaf = false;             // VARA was told LISTEN OFF by the layer
    bool m_varaBusy = false;         // VARA's own last BUSY ON / BUSY OFF
    // [1.0.11] The lines given to VARA whose answer has not come yet, oldest first: the
    // layer's own LISTEN lines and VarAC's. VARA answers each line once, in order (OK,
    // WRONG, or the line's first word again: "VERSION ...", "TUNE 0"; station log, 29 Oct
    // to 2 Dec 2026). The answer to a line of the layer's own is kept back from VarAC.
    // Before 1.0.11 a counter took the next OK for the layer's own line, also when a line
    // of VarAC's was still unanswered ahead of it; which OK answers the layer's LISTEN OFF
    // now decides a grant, so the order is kept.
    struct Sent {
        bool own;                    // the layer's own line
        bool off;                    // the layer's own LISTEN OFF
        QString word;                // the line's first word
        double t;
    };
    QList<Sent> m_sent;
    bool m_offConfirmed = false;     // VARA answered the layer's last LISTEN OFF with OK
    bool takeAnswer(const QString &word, Sent *sent);   // true: this line of VARA's answers *sent
    bool m_oweDisconnected = false;  // a kept CONNECT was thrown away: VarAC is told DISCONNECTED
    QStringList m_varacListen;       // VarAC's own LISTEN lines, in the order it sent them
    QList<Kept> m_kept;
    int m_startN = 0;                // VarAC's start commands, counted since the arbiter started
    Open m_open;
    double m_ownOnT = 0;             // [1.0.14] the modem's PTT ON with no start open and no link; 0 = none

    bool m_link = false, m_ptt = false;
    double m_pttT = 0, m_burstT = 0;
    // [1.0.12] VARA's lines kept back from VarAC because VARA keyed while it was told
    // LISTEN OFF. The line that ends each is kept back too, also after the release: VarAC
    // never saw the PTT ON, so its PTT OFF would un-key a radio VarAC did not key.
    bool m_pttKept = false;          // a PTT ON was kept back; its PTT OFF is owed the same
    bool m_pendingKept = false;      // a PENDING was kept back; its CANCELPENDING is owed the same
};
