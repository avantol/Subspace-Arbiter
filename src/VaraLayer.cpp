#include "VaraLayer.h"
#include "Log.h"
#include "Settings.h"

#include <QDateTime>
#include <QHostAddress>
#include <QTimer>

static double nowS() { return QDateTime::currentMSecsSinceEpoch() / 1000.0; }

// chosen: how often VARA's port is tried again while VARA is not listening yet
static constexpr int kDialRetryMs = 250;
// [1.0.11] chosen: a line given to VARA that got no answer in this time gets none. The
// slowest answer seen is 2.6 s (VARA HF under Wine, WM8Q, 108 LISTEN OFF lines); every
// kind of line VarAC sent was answered (station log, 29 Oct to 2 Dec 2026).
static constexpr double kAnswerGiveUpS = 30.0;

VaraLayer::VaraLayer(const Settings &s, Log &log, QObject *parent)
    : QObject(parent), m_log(log), m_varaWaitS(s.layerVaraWaitS), m_logLines(s.layerLogLines),
      m_txHoldSet(s.xarantineTxHold) {
    open(m_cmd, "command", s.layerCmdPort, s.layerVaraCmdPort);
    open(m_data, "data", s.layerCmdPort + 1, s.layerVaraCmdPort + 1);
    open(m_kiss, "KISS", s.layerKissPort, s.layerVaraKissPort);
    m_listening = m_portTrouble.isEmpty();
    if (m_listening)
        m_log(QString("layer: VarAC side %1 / %2 / KISS %3, VARA side %4 / %5 / KISS %6")
                  .arg(m_cmd.listenPort).arg(m_data.listenPort).arg(m_kiss.listenPort)
                  .arg(m_cmd.varaPort).arg(m_data.varaPort).arg(m_kiss.varaPort));
    else
        m_log("layer: cannot listen (" + m_portTrouble + "); VarAC cannot reach VARA through the arbiter");
    // [1.0.15] NOTHING is logged here after the ports line: CAT Watch (0.13.11, _arb_start_in)
    // finds the ports only in the ONE line before the arbiter's start line. 1.0.14 wrote the
    // xarantine_tx_hold line here, between the two, and CAT Watch's Check setup said "CAN'T
    // TELL ... the Arbiter's start line names no layer ports" (WM8Q 2026-12-05, TODO 382).
}

// [1.0.15] The layer's other start notes, written by the arbiter AFTER its two start lines.
void VaraLayer::logStartNotes() {
    if (m_txHoldSet)
        m_log("layer: xarantine_tx_hold is on: the modem is told TXHOLD ON with every LISTEN OFF and TXHOLD OFF at "
              "the release (Xarantine's hold command; VARA does not know it)");
}

void VaraLayer::open(Pipe &p, const QString &name, int listenPort, int varaPort) {
    p.name = name;
    p.listenPort = listenPort;
    p.varaPort = varaPort;
    connect(&p.server, &QTcpServer::newConnection, this, [this, &p]() { accepted(p); });
    if (!p.server.listen(QHostAddress::LocalHost, quint16(listenPort))) {
        if (!m_portTrouble.isEmpty()) m_portTrouble += "; ";
        m_portTrouble += QString("port %1: %2").arg(listenPort).arg(p.server.errorString());
    }
}

void VaraLayer::accepted(Pipe &p) {
    while (QTcpSocket *sock = p.server.nextPendingConnection()) {
        if (p.varac || p.vara) closePipe(p, "VarAC connected again");
        ++p.gen;
        p.varac = sock;
        p.waitLogged = false;
        sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        connect(sock, &QTcpSocket::readyRead, this, [this, &p, sock]() {
            if (p.varac == sock) fromVaracSide(p);
        });
        connect(sock, &QTcpSocket::disconnected, this, [this, &p, sock]() {
            if (p.varac == sock) closePipe(p, "VarAC closed it");
        });
        m_log(QString("layer: %1: VarAC connected").arg(p.name));
        p.dialUntil = nowS() + m_varaWaitS;
        dial(p);
    }
}

void VaraLayer::dial(Pipe &p) {
    auto *sock = new QTcpSocket(this);
    int gen = p.gen;
    p.vara = sock;
    p.varaOpen = false;
    connect(sock, &QTcpSocket::connected, this, [this, &p, sock]() {
        if (p.vara != sock) return;
        sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        p.varaOpen = true;
        m_log(QString("layer: %1: connected to VARA on %2").arg(p.name).arg(p.varaPort));
        if (&p == &m_cmd) emit changed();
        fromVaracSide(p);   // what VarAC sent while VARA's side was not open yet
    });
    connect(sock, &QTcpSocket::readyRead, this, [this, &p, sock]() {
        if (p.vara == sock) fromVaraSide(p);
    });
    connect(sock, &QTcpSocket::disconnected, this, [this, &p, sock]() {
        if (p.vara == sock && p.varaOpen) closePipe(p, "VARA closed it");
    });
    connect(sock, &QTcpSocket::errorOccurred, this, [this, &p, sock, gen](QAbstractSocket::SocketError) {
        if (p.vara != sock) return;
        if (p.varaOpen) {
            closePipe(p, "VARA side: " + sock->errorString().left(60));
            return;
        }
        // VARA is not listening yet: VarAC's side stays open and unread meanwhile
        sock->disconnect(this);
        sock->deleteLater();
        p.vara = nullptr;
        if (nowS() >= p.dialUntil) {
            closePipe(p, QString("VARA did not listen on %1 within %2 s").arg(p.varaPort).arg(int(m_varaWaitS)));
            return;
        }
        if (!p.waitLogged) m_log(QString("layer: %1: VARA not listening on %2 yet; waiting").arg(p.name).arg(p.varaPort));
        p.waitLogged = true;
        QTimer::singleShot(kDialRetryMs, this, [this, &p, gen]() {
            if (p.gen == gen && p.varac && !p.vara) dial(p);
        });
    });
    sock->connectToHost(QHostAddress::LocalHost, quint16(p.varaPort));
}

void VaraLayer::closePipe(Pipe &p, const QString &why) {
    if (!p.varac && !p.vara) return;
    ++p.gen;
    QTcpSocket *both[2] = {p.varac, p.vara};
    p.varac = p.vara = nullptr;
    p.varaOpen = false;
    p.fromVarac.clear();
    p.fromVara.clear();
    for (QTcpSocket *s : both) {
        if (!s) continue;
        s->disconnect(this);
        s->flush();
        s->abort();
        s->deleteLater();
    }
    m_log(QString("layer: %1: closed (%2)").arg(p.name, why));
    if (&p != &m_cmd) return;
    // VarAC gave up everything it had asked for; a hold ends with its connection
    dropKept("the command connection closed");
    noEnd("the command connection closed");
    ownEnd("the command connection closed");
    m_held = m_deaf = m_varaBusy = m_oweDisconnected = false;
    m_sent.clear();
    m_offConfirmed = false;
    m_txHeld = m_txHoldRefused = false;   // [1.0.14] the next connection's modem is asked afresh
    m_pttKept = m_pendingKept = false;
    m_varacListen.clear();
    m_link = m_ptt = false;
    m_burstT = 0;
    if (!m_closing) emit changed();
}

// -- bytes in ------------------------------------------------------------------
void VaraLayer::fromVaracSide(Pipe &p) {
    if (!p.varac || !p.varaOpen) return;   // nothing is read from VarAC until VARA's side is open
    QByteArray data = p.varac->readAll();
    if (data.isEmpty()) return;
    if (&p == &m_cmd) {
        int gen = p.gen;
        p.fromVarac += data.replace('\n', '\r');
        int i;
        while (p.gen == gen && (i = p.fromVarac.indexOf('\r')) >= 0) {
            QString line = QString::fromLatin1(p.fromVarac.left(i)).trimmed();
            p.fromVarac.remove(0, i + 1);
            if (!line.isEmpty()) varacLine(line);
        }
        return;
    }
    if (&p == &m_kiss) {
        // VarAC sends on the KISS port only what VARA is to transmit (a broadcast)
        QString shown = QString("%1 bytes %2").arg(data.size()).arg(QString::fromLatin1(data.left(30).toHex()));
        if (m_held) {
            keep(true, data, "KISS frame, " + shown);
            return;
        }
        say("KISS VarAC -> VARA: " + shown);
        int n = ++m_startN;
        m_log(QString("VarAC: start %1 given to VARA at once: KISS frame, %2 bytes").arg(n).arg(data.size()));
        passed(n, false);
        started("a frame on the KISS port");
    }
    p.vara->write(data);
    p.vara->flush();
}

void VaraLayer::fromVaraSide(Pipe &p) {
    if (!p.vara || !p.varac) return;
    QByteArray data = p.vara->readAll();
    if (data.isEmpty()) return;
    if (&p == &m_cmd) {
        int gen = p.gen;
        p.fromVara += data.replace('\n', '\r');
        int i;
        while (p.gen == gen && (i = p.fromVara.indexOf('\r')) >= 0) {
            QString line = QString::fromLatin1(p.fromVara.left(i)).trimmed();
            p.fromVara.remove(0, i + 1);
            if (!line.isEmpty()) varaLine(line);
        }
        return;
    }
    p.varac->write(data);
    p.varac->flush();
}

// -- the command lines -----------------------------------------------------------
void VaraLayer::varacLine(const QString &line) {
    QString word = line.toUpper();
    // [1.0.12] TUNE with a level keys VARA as CONNECT and CQFRAME do (station log, 28 Nov
    // 19:19:59: "TUNE 0", OK, PTT ON; "TUNE OFF" 1.6 s later, OK, PTT OFF). Before 1.0.12
    // it went to VARA at once, also while another program had the radio.
    if (word.startsWith("CONNECT ") || word.startsWith("CQFRAME ") || isTuneStart(word)) {
        if (m_held) {
            keep(false, line.toLatin1(), line);
            return;
        }
        int n = ++m_startN;
        m_log(QString("VarAC: start %1 given to VARA at once: %2").arg(n).arg(line));
        passed(n, word.startsWith("CONNECT "));
        started(line);
    } else if (word == "ABORT" || word == "DISCONNECT") {
        // VARA never saw a kept CONNECT, so it answers this line with OK and nothing more;
        // VarAC waits for DISCONNECTED (measured 2026-11-20 17:06). The layer says it
        // after VARA's OK.
        if (dropKept("VarAC sent " + line)) m_oweDisconnected = true;
    } else if (word == "TUNE OFF") {
        // a kept TUNE that VarAC ends before the release is never sent: VARA would key at
        // the release for a tune the operator has already ended. TUNE OFF itself goes on.
        dropKeptTune("VarAC sent TUNE OFF");
    } else if (word.startsWith("LISTEN")) {
        // VarAC sends LISTEN ON and LISTEN CQ once, when it connects (8 starts, 2026-11-20)
        if (m_varacListen.isEmpty() || m_varacListen.last() != line) m_varacListen << line;
    }
    toVara(line, false);
    if (m_deaf && word.startsWith("LISTEN") && word != "LISTEN OFF") toVara("LISTEN OFF", true);
}

void VaraLayer::varaLine(const QString &line) {
    QString word = line.toUpper();
    if (word == "BUSY ON" || word == "BUSY OFF") {
        m_varaBusy = word == "BUSY ON";
        if (m_held) {
            say("VARA said, kept back during the hold: " + line);
            return;
        }
    }
    Sent sent;
    if (takeAnswer(word, &sent) && sent.own) {
        say("VARA said, kept back (answer to the layer's own line): " + line);
        if (sent.word == "TXHOLD" && word != "OK") {
            // [1.0.14] the setting is on, but this modem has no hold command (VARA, or a
            // Xarantine from before TXHOLD). Said once, and not sent again on this connection.
            m_txHoldRefused = true;
            m_txHeld = false;
            m_log("layer: the modem answered TXHOLD with " + line + ": it has no hold command (xarantine_tx_hold is on, "
                  "but this modem is not Xarantine with TXHOLD). Not sent again on this connection; the hold goes on "
                  "by LISTEN OFF alone");
        }
        if (sent.off && m_deaf) {
            // [1.0.11] VARA has read LISTEN OFF: from here it answers no caller. WRONG is
            // no confirmation: the arbiter then grants nobody and says so at its time limit.
            // Not while a later line of the layer's own is unanswered (LISTEN OFF, then the
            // LISTEN lines of a release, then LISTEN OFF again): VARA reads those next and
            // listens again in between; the last LISTEN OFF's answer is the one that counts.
            bool laterOwn = false;
            for (const Sent &s : m_sent) laterOwn = laterOwn || s.own;
            m_offConfirmed = word == "OK" && !laterOwn;
            if (m_offConfirmed) emit changed();
            else if (word != "OK") m_log("layer: VARA answered the layer's LISTEN OFF with " + line + ": not taken as confirmed");
        }
        return;
    }
    double now = nowS();
    bool fact = true;
    // [1.0.12] VARA was told LISTEN OFF and keys all the same (it began before it read the
    // line and the operator's Release granted without its answer; or it does not keep to
    // LISTEN OFF): its PENDING / PTT ON are not passed to VarAC, which would key the radio
    // on PTT ON, and neither is the line that ends each. VarAC is never held while it
    // transmits (a link, a start command of its own), so nothing of a transmission that
    // VarAC began is kept back. The kept lines do not count as VarAC transmitting: the
    // radio was not keyed for them. (Before 1.0.12 they counted, and a "transmitting"
    // VarAC is released from its hold: VARA was told to listen again and VarAC BUSY OFF
    // in the middle of the other program's transmission.)
    bool keepBack = false;
    bool const silenced = m_held && m_deaf;
    if (word.startsWith("DISCONNECTED")) {
        if (m_open.n && m_open.connect) endOpen("no link");
        if (m_link) m_log("VarAC: link closed");
        m_link = false;
        m_burstT = 0;   // the link is over: no burst hold lingers after it
    } else if (word.startsWith("CONNECTED")) {
        if (m_open.n && m_open.connect) endOpen("link open");
        if (!m_link) m_log("VarAC: link open");
        m_link = true;
    } else if (word.startsWith("PTT ON") && silenced) {
        keepBack = m_pttKept = true;
    } else if (word.startsWith("PTT OFF") && m_pttKept) {
        keepBack = true;
        m_pttKept = false;
    } else if (word.startsWith("PENDING") && silenced) {
        keepBack = m_pendingKept = true;
    } else if (word.startsWith("CANCELPENDING") && m_pendingKept) {
        keepBack = true;
        m_pendingKept = false;
    } else if (word.startsWith("PTT ON")) {
        m_ptt = true; m_pttT = now; m_burstT = now;
        if (m_open.n) {
            if (++m_open.keyed == 1) m_open.onT = now;
        } else if (!m_link && m_ownOnT <= 0) {
            // [1.0.14] no start command of VarAC's is open and no link: the modem keyed by
            // itself (its own tune button, its answer to a caller). It gets its one line
            // for "Show transmissions" at its PTT OFF, see ownEnd(). Log only: who has the
            // radio is decided by m_ptt and m_burstT, as before.
            m_ownOnT = now;
        }
        // a PTT ON that is passed on has its PTT OFF passed on, whatever was owed before:
        // VarAC keyed for it and must un-key
        m_pttKept = false;
    } else if (word.startsWith("PTT OFF")) {
        m_ptt = false; m_pttT = now; m_burstT = now;
        ownEnd("");
        // a CQ, a beacon or a broadcast is one transmission: PENDING, PTT ON, PTT OFF
        // (measured 2026-11-22, 12 of 12 on the station). A CONNECT keys several times.
        if (m_open.n && !m_open.connect && m_open.keyed > 0) {
            endOpen("");
            // its end is known, so no burst hold lingers after it (the hold is for the pauses
            // inside a link and between connect requests). WM8Q 2026-11-22 16:37: a Subspace
            // message waited 12.1 s after a broadcast's PTT OFF and missed its slot.
            if (!m_link) m_burstT = 0;
        }
    } else if (word.startsWith("PENDING")) {
        m_burstT = now;
        m_pendingKept = false;
    } else {
        fact = false;
    }
    if (keepBack) {
        // [1.0.13] no "layer:" at the start of this line: CAT Watch keeps only a few kinds of
        // "layer: ..." lines (its arbiter_line_kept) and dropped this one from its reports
        m_log(QString("FAULT: VARA said %1 %2: kept back from VarAC%3")
                  .arg(line, word.startsWith("PTT OFF") || word.startsWith("CANCELPENDING")
                                 ? "to end what was kept back" : "although it was told LISTEN OFF",
                       word.startsWith("PTT ON") ? ", so VarAC does not key the radio"
                       : word.startsWith("PTT OFF") ? ", so VarAC does not un-key the radio" : ""));
        return;
    }
    toVarac(line);
    if (word == "OK" && m_oweDisconnected) {
        m_oweDisconnected = false;
        toVarac("DISCONNECTED");
        m_log("layer: VarAC told DISCONNECTED (its kept CONNECT never reached VARA)");
    }
    if (fact) emit changed();
}

void VaraLayer::toVarac(const QString &line) {
    if (!m_cmd.varac) return;
    QString word = line.toUpper();
    if (word != "IAMALIVE" && !word.startsWith("BUFFER")) say("-> VarAC: " + line);
    m_cmd.varac->write(line.toLatin1() + '\r');
    m_cmd.varac->flush();
}

void VaraLayer::toVara(const QString &line, bool own) {
    if (!m_cmd.vara || !m_cmd.varaOpen) return;
    QString word = line.toUpper();
    bool off = own && word == "LISTEN OFF";
    m_sent.append({own, off, word.section(' ', 0, 0), nowS()});
    if (off) m_offConfirmed = false;   // this LISTEN OFF has its own answer to come
    say(QString(own ? "layer -> VARA: " : "VarAC -> VARA: ") + line);
    m_cmd.vara->write(line.toLatin1() + '\r');
    m_cmd.vara->flush();
}

bool VaraLayer::takeAnswer(const QString &word, Sent *sent) {
    // a line that got no answer in kAnswerGiveUpS gets none: without this, one line VARA
    // never answers would pair every later answer with the wrong line for good
    double now = nowS();
    while (!m_sent.isEmpty() && now - m_sent.first().t > kAnswerGiveUpS) m_sent.removeFirst();
    if (m_sent.isEmpty()) return false;
    int i = -1;
    if (word == "OK" || word.startsWith("WRONG")) {
        i = 0;
    } else {
        // "VERSION VARA HF v4.9.0" answers VarAC's "VERSION", "TUNE 0" its "TUNE ?"
        QString first = word.section(' ', 0, 0);
        for (int k = 0; k < m_sent.size() && i < 0; ++k)
            if (!m_sent[k].own && m_sent[k].word == first) i = k;
    }
    if (i < 0) return false;
    *sent = m_sent.takeAt(i);
    return true;
}

void VaraLayer::say(const QString &text) {
    if (m_logLines) m_log("layer: " + text);
}

// -- start commands ----------------------------------------------------------------
void VaraLayer::started(const QString &) {
    // VARA transmits within a second of a start command (PENDING / PTT ON follow); the
    // other programs are held from this instant, not from VARA's first PTT ON
    m_burstT = nowS();
    emit changed();
}

void VaraLayer::passed(int n, bool connect) {
    noEnd(QString("start %1 followed it").arg(n));
    m_open = Open{};
    m_open.n = n;
    m_open.t = nowS();
    m_open.connect = connect;
}

void VaraLayer::endOpen(const QString &how) {
    QString keyed = QString("VARA keyed %1 time%2").arg(m_open.keyed).arg(m_open.keyed == 1 ? "" : "s");
    double s = nowS() - m_open.t;        // since VARA got the start command
    double air = nowS() - m_open.onT;    // since VARA's first PTT ON for it
    if (how.isEmpty())
        m_log(QString("VarAC: transmission over (start %1, on the air %2 s)").arg(m_open.n).arg(air, 0, 'f', 1));
    else
        m_log(QString("VarAC: start %1 over: %2 (%3 s after VARA got the connect command, %4)").arg(m_open.n).arg(how).arg(s, 0, 'f', 1).arg(keyed));
    // the one line for "Show transmissions": sent means VARA keyed for it
    if (how.isEmpty())
        m_log(QString("TX: VarAC start %1: SENT, completed (PTT off %2 s after keyed)").arg(m_open.n).arg(air, 0, 'f', 1));
    else if (m_open.keyed > 0)
        m_log(QString("TX: VarAC start %1: SENT, a connect: %2 (VARA's PTT went on %3 time%4)")
                  .arg(m_open.n).arg(how).arg(m_open.keyed).arg(m_open.keyed == 1 ? "" : "s"));
    else
        m_log(QString("TX: VarAC start %1: NOT SENT, a connect: %2 (VARA's PTT never went on)").arg(m_open.n).arg(how));
    m_open = Open{};
}

void VaraLayer::noEnd(const QString &why) {
    if (!m_open.n) return;
    m_log(QString("VarAC: start %1: no end seen (%2; VARA keyed %3 time%4)")
              .arg(m_open.n).arg(why).arg(m_open.keyed).arg(m_open.keyed == 1 ? "" : "s"));
    m_log(m_open.keyed > 0
              ? QString("TX: VarAC start %1: SENT (VARA's PTT went on; no end seen: %2)").arg(m_open.n).arg(why)
              : QString("TX: VarAC start %1: NOT SENT (VARA's PTT never went on; %2)").arg(m_open.n).arg(why));
    m_open = Open{};
}

// [1.0.14] The one line for "Show transmissions" for a key-up of the modem's that no start
// command of VarAC's began and that is not inside a link: the modem's own tune button, or its
// answer to a caller. Before, such a key-up showed in the window while it lasted and left no
// TX line (WM8Q 2026-12-04 17:11: two tunes from Xarantine's own page, 8.4 s and 12.0 s).
// SENT means what it means for a numbered start: the modem said PTT ON and VarAC was told.
void VaraLayer::ownEnd(const QString &why) {
    if (m_ownOnT <= 0) return;
    double air = nowS() - m_ownOnT;
    m_ownOnT = 0;
    m_log(why.isEmpty()
              ? QString("TX: modem keyed with no VarAC command: SENT (PTT off %1 s after keyed)").arg(air, 0, 'f', 1)
              : QString("TX: modem keyed with no VarAC command: SENT (no end seen: %1)").arg(why));
}

void VaraLayer::keep(bool kiss, const QByteArray &payload, const QString &shown) {
    // VarAC sends a CQ as two identical CQFRAME lines 10 s apart on its own clock, without
    // waiting for an answer (measured 2026-11-20 17:11). Two passed on at once: VARA sends
    // one and answers WRONG to the other. An identical line is kept once.
    int n = ++m_startN;
    if (!kiss) {
        for (const Kept &k : m_kept) {
            if (!k.kiss && k.payload == payload) {
                m_log(QString("VarAC: start %1: the same line is already kept (start %2), not kept twice: %3")
                          .arg(n).arg(k.n).arg(shown));
                m_log(QString("TX: VarAC start %1: NOT SENT (the same line as start %2, which is stored once)").arg(n).arg(k.n));
                return;
            }
        }
    }
    m_kept.append({kiss, payload, nowS(), n});
    m_log(QString("VarAC: start %1 kept back until the release: %2").arg(n).arg(shown));
}

bool VaraLayer::dropKept(const QString &why) {
    bool hadConnect = false;
    double now = nowS();
    for (const Kept &k : m_kept) {
        if (isConnect(k)) hadConnect = true;
        m_log(QString("VarAC: start %1 thrown away after %2 s (%3): %4")
                  .arg(k.n).arg(now - k.t, 0, 'f', 1)
                  .arg(why, k.kiss ? QString("KISS frame, %1 bytes").arg(k.payload.size())
                                   : QString::fromLatin1(k.payload)));
        m_log(QString("TX: VarAC start %1: NOT SENT (stored %2 s, then thrown away: %3)")
                  .arg(k.n).arg(now - k.t, 0, 'f', 1).arg(why));
    }
    m_kept.clear();
    return hadConnect;
}

void VaraLayer::dropKeptTune(const QString &why) {
    double now = nowS();
    for (int i = m_kept.size() - 1; i >= 0; --i) {
        const Kept &k = m_kept[i];
        if (!isTune(k)) continue;
        m_log(QString("VarAC: start %1 thrown away after %2 s (%3): %4")
                  .arg(k.n).arg(now - k.t, 0, 'f', 1).arg(why, QString::fromLatin1(k.payload)));
        m_log(QString("TX: VarAC start %1: NOT SENT (stored %2 s, then thrown away: %3)")
                  .arg(k.n).arg(now - k.t, 0, 'f', 1).arg(why));
        m_kept.removeAt(i);
    }
}

void VaraLayer::passKept() {
    QList<Kept> kept;
    kept.swap(m_kept);
    double now = nowS();
    for (const Kept &k : kept) {
        QTcpSocket *to = k.kiss ? (m_kiss.varaOpen ? m_kiss.vara : nullptr)
                                : (m_cmd.varaOpen ? m_cmd.vara : nullptr);
        QString shown = k.kiss ? QString("KISS frame, %1 bytes").arg(k.payload.size())
                               : QString::fromLatin1(k.payload);
        if (!to) {
            m_log(QString("VarAC: start %1 not given to VARA (VARA's side is closed): %2").arg(k.n).arg(shown));
            m_log(QString("TX: VarAC start %1: NOT SENT (VARA's side is closed)").arg(k.n));
            continue;
        }
        to->write(k.kiss ? k.payload : k.payload + '\r');
        to->flush();
        m_log(QString("VarAC: start %1 given to VARA after %2 s: %3").arg(k.n).arg(now - k.t, 0, 'f', 1).arg(shown));
        passed(k.n, isConnect(k));
        m_burstT = now;
    }
}

// -- the hold ------------------------------------------------------------------------
bool VaraLayer::hold(bool listening) {
    if (!m_held) {
        if (!connected()) return false;
        m_held = true;
        toVarac("BUSY ON");
    }
    setDeaf(!listening);
    return true;
}

void VaraLayer::setDeaf(bool deaf) {
    if (deaf == m_deaf) return;
    m_deaf = deaf;
    m_offConfirmed = false;   // [1.0.11] VARA listens again, or its LISTEN OFF is only now sent
    if (deaf) {
        txHold(true);         // [1.0.14] before LISTEN OFF: the OK that grants comes after it
        toVara("LISTEN OFF", true);
    } else {
        txHold(false);
        for (const QString &line : m_varacListen) toVara(line, true);
    }
}

// [1.0.14] see the header
void VaraLayer::txHold(bool on) {
    if (!m_txHoldSet || m_txHoldRefused || on == m_txHeld) return;
    if (!m_cmd.vara || !m_cmd.varaOpen) return;
    m_txHeld = on;
    toVara(on ? "TXHOLD ON" : "TXHOLD OFF", true);
}

bool VaraLayer::release() {
    if (!m_held) return false;
    m_held = false;
    txHold(false);            // [1.0.14] before the kept start commands: a held Xarantine refuses them
    passKept();
    setDeaf(false);
    if (m_varaBusy) say("release: VARA itself says busy; BUSY OFF left to VARA");
    else toVarac("BUSY OFF");
    return true;
}

VaraLayer::Snapshot VaraLayer::snapshot() const {
    Snapshot s;
    s.link = m_link;
    s.ptt = m_ptt;
    s.pttT = m_pttT;
    s.burstT = m_burstT;
    return s;
}

QString VaraLayer::status() const {
    if (!m_listening) return "cannot listen (" + m_portTrouble + ")";
    if (!m_cmd.varac) return QString("waiting for VarAC on port %1").arg(m_cmd.listenPort);
    if (!m_cmd.varaOpen) return QString("VarAC connected, VARA not listening on port %1").arg(m_cmd.varaPort);
    // every start command of VarAC's passes here first and waits while the radio is taken:
    // for the operator the same as the two programs that ask
    QString s = "connected; asks before it transmits";
    if (!m_kept.isEmpty()) s += QString("; %1 start command(s) stored").arg(m_kept.size());
    return s;
}

void VaraLayer::close() {
    if (m_closing) return;
    release();   // a closing arbiter leaves VarAC and VARA as they would be without it
    m_closing = true;
    for (Pipe *p : {&m_cmd, &m_data, &m_kiss}) {
        p->server.close();
        closePipe(*p, "arbiter closing");
    }
}
