#include "Arbiter.h"
#include "CourierLink.h"
#include "FldigiLink.h"
#include "FlrigWatch.h"
#include "Log.h"
#include "SubspaceLink.h"
#include "VaraLayer.h"
#include "VaracFiles.h"
#include "config.h"

#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <algorithm>
#include <QFileInfo>
#include <QJsonObject>

static double nowS() { return QDateTime::currentMSecsSinceEpoch() / 1000.0; }

// Subspace's RIG.FREQ and flrig's dial reading (once a second) arrive in either order; a dial
// change is Subspace's when its RIG.FREQ came within this many seconds either side. chosen.
static constexpr double kDialMatchS = 2.0;

static QString clockText(double t) {
    return QDateTime::fromMSecsSinceEpoch(qint64(t * 1000)).toString("HH:mm:ss");
}

Arbiter::Arbiter(const Settings &s, Log &log, QObject *parent)
    : QObject(parent), m_s(s), m_log(log), m_pollS(s.pollMs / 1000.0) {
    m_flrig = new FlrigWatch(s, log, this);
    m_fldigi = new FldigiLink(s, log, this);
    m_courier = new CourierLink(s, log, this);
    m_subspace = new SubspaceLink(s, log, this);
    m_layer = new VaraLayer(s, log, this);
    connect(m_layer, &VaraLayer::changed, this, &Arbiter::decideSoon);
    connect(m_fldigi, &FldigiLink::changed, this, &Arbiter::decideSoon);
    connect(m_courier, &CourierLink::changed, this, &Arbiter::decideSoon);
    connect(m_subspace, &SubspaceLink::eventQueued, this, &Arbiter::decideSoon);

    subspace.name = "Subspace"; subspace.enabled = s.holdSubspace;
    subspace.own = {Reason::SUBSPACE, Reason::SUBSPACE_REPLY};
    fldigi.name = "fldigi"; fldigi.enabled = s.holdFldigi;
    fldigi.own = {Reason::FLDIGI};
    varac.name = "VarAC"; varac.enabled = s.holdVarac;
    varac.own = {Reason::VARA, Reason::VARA_TX};
    courier.name = "HF Courier"; courier.enabled = s.holdCourier;
    courier.own = {Reason::COURIER};
    for (const QString &r : Reason::ORDER) m_sources[r] = false;
    m_fldigi->setAsking(fldigi.enabled);
    m_courier->setAsking(courier.enabled);

    m_tick.setInterval(s.pollMs);
    connect(&m_tick, &QTimer::timeout, this, &Arbiter::tick);
}

Arbiter::~Arbiter() { stop(); }

void Arbiter::start() {
    // The two start lines keep their wording from before 1.0.12 (CAT Watch and the station's
    // start script read them). "holds" now means: takes part. The layer is the only way to
    // VarAC, and Subspace and fldigi are asked to ask whenever they take part.
    m_log(QString("arbiter %1 started; holds: Subspace %2, fldigi %3, VarAC %4 (lever: layer)%5")
              .arg(ARBITER_VERSION, subspace.enabled ? "on" : "off", fldigi.enabled ? "on" : "off",
                   varac.enabled ? "on" : "off",
                   m_s.iniPath.isEmpty() ? QString() : "; settings from " + m_s.iniPath));
    m_log(QString("study build: ask / grant: Subspace %1, fldigi %2")
              .arg(subspace.enabled ? "on" : "off", fldigi.enabled ? "on" : "off"));
    // [1.0.15] The order of the start lines is read by CAT Watch: the layer's ports line, then
    // these two, with nothing between. Every other start note comes after them.
    m_layer->logStartNotes();
    for (const QString &gone : m_s.goneKeys)
        m_log("settings: " + gone + " is no longer used and was not read (1.0.12: the layer is the only "
              "method for VarAC, and every program asks)");
    // after the CAT-Watch-read lines above: HF Courier is an optional fourth program
    // (K7VDA). When off here the arbiter does not watch it at all (it has no read-only
    // state query, unlike the others).
    m_log(QString("HF Courier: ask / grant %1 (optional; on %2:%3)")
              .arg(courier.enabled ? "on" : "off", m_s.courierHost).arg(m_s.courierPort));
    m_tick.start();
    QTimer::singleShot(0, this, &Arbiter::tick);
}

void Arbiter::stop() {
    if (m_stopped) return;
    m_stopped = true;
    m_tick.stop();
    if (m_dialVfo >= 0) logDial();
    releaseAll();
    // [study] Subspace stops asking now instead of when its lease lapses; fldigi's lease
    // (ask/fldigi_lease_ms) lapses by itself
    if (m_ssAskOn && m_subspace->up()) m_subspace->request("TX.SET_ASK", {{"ASK", false}}, nullptr);
    m_ssAskOn = false;
    m_layer->close();   // VarAC's and VARA's connections end with the arbiter
    // the last sends (TX.SET_ASK off, the layer's lines) go out before the sockets close
    // (600 ms, chosen: Subspace answers in well under that)
    QEventLoop flush;
    QTimer::singleShot(600, &flush, &QEventLoop::quit);
    flush.exec();
    m_subspace->close();
}

// -- Subspace events ------------------------------------------------------------
void Arbiter::subspaceEvents(double now) {
    for (const QJsonObject &msg : m_subspace->takeEvents()) {
        QString t = msg.value("type").toString();
        QJsonObject p = msg.value("params").toObject();
        if (t == "RIG.PTT") {
            bool on = p.contains("PTT") ? p.value("PTT").toBool()
                                        : msg.value("value").toString().toLower() == "on";
            if (on) {
                // [1.0.10, TODO 373] a key-up with no grant standing, inside Subspace's own
                // ARQ send session: no ask is needed for it (WM8Q 2026-11-28 18:55:58,
                // three repeats of an ARQ message; the log had no line for them)
                if (!m_ssPtt && m_ssGrantId == 0 && m_ssArq && m_ssAskSupport == 1) {
                    if (m_ssSessKeys == 0)
                        m_log(QString("Subspace: keyed again inside its ARQ send session (no ask needed; the session began with message %1)")
                                  .arg(m_ssLastGrantId));
                    ++m_ssSessKeys;
                    m_ssSessKeyT = now;
                }
                m_ssPtt = true; m_ssMsg = true; m_ssNoGap = false;
                if (m_ssGrantId != 0 && !m_ssGrantKeyed) { m_ssGrantKeyed = true; m_ssGrantKeyT = now; }
            }
            // a PTT off that follows no PTT on ends no frame: a message halted before its
            // key-up sends one (station 2026-11-20 19:14:56: VarAC held again for 2.6 s)
            else {
                if (m_ssPtt && m_ssSessKeyT > 0) m_ssSessAirS += now - m_ssSessKeyT;
                m_ssSessKeyT = 0;
                if (m_ssPtt) m_ssLastOffT = now;
                m_ssPtt = false;
                if (m_ssNoGap) m_ssMsg = false;   // its end was reported: no frame follows
                // the polled "transmitting" is older than this event (bench 2026-11-21:
                // it stood up to 1 s after the PTT off); the ARQ state is asked for anew
                if (m_ssBusyTx) m_ssBusy = m_ssBusyTx = false;
                m_ssBusyPolledT = 0;
            }
        } else if (t == "TX.ASK") {
            // [study] ASKING true: a message's first frame waits for a grant. false: that
            // ask is given up, or the granted message is over.
            qint64 id = qint64(p.value("ASK_ID").toDouble());
            if (p.value("ASKING").toBool()) {
                if (id != 0 && id != m_ssAskId && id != m_ssGrantId) {
                    m_ssAskId = id;
                    m_ssAskT = now;
                    m_ssAskTold.clear();
                    m_log(QString("Subspace: asks to transmit (message %1, key-up in %2 ms)")
                              .arg(id).arg(qint64(p.value("KEYUP_IN_MS").toDouble())));
                }
            } else if (id == m_ssAskId && id != 0) {
                m_ssAskId = 0;
                m_ssAskTold.clear();
                m_log(QString("Subspace: no longer asks (message %1)").arg(id));
                m_log(QString("TX: Subspace message %1: NOT SENT (given up %2 s after it asked)")
                          .arg(id).arg(now - m_ssAskT, 0, 'f', 1));
            } else if (id == m_ssGrantId && id != 0) {
                m_log(QString("Subspace: transmission over (message %1, %2 s after the grant)")
                          .arg(id).arg(now - m_ssGrantT, 0, 'f', 1));
                m_log(m_ssGrantKeyed
                          ? QString("TX: Subspace message %1: SENT, completed (cleared to send %2 s after it asked; PTT off %3 s after keyed)")
                                .arg(id).arg(m_ssGrantWaitS, 0, 'f', 1).arg(now - m_ssGrantKeyT, 0, 'f', 1)
                          : QString("TX: Subspace message %1: NOT SENT (cleared to send, but ended without a PTT-on)").arg(id));
                m_ssGrantId = 0;
                m_ssGrantKeyed = false;
                if (p.contains("REPLY_MS")) {
                    m_ssNoGap = true;
                    if (!m_ssPtt) m_ssMsg = false;
                    double replyS = qMin(p.value("REPLY_MS").toDouble() / 1000.0, m_s.subspaceReplyMaxS);
                    if (replyS > 0) {
                        m_ssReplyId = id;
                        m_ssReplyUntil = now + replyS;
                        m_log(QString("Subspace: keeps the radio for the reply it expects (message %1, up to %2 s)")
                                  .arg(id).arg(replyS, 0, 'f', 1));
                    }
                }
            }
        } else if (t == "TX.REPLY") {
            // [study] the reply wait of the message just sent: a new time, or 0 = over
            qint64 id = qint64(p.value("ASK_ID").toDouble());
            if (id != 0 && id == m_ssReplyId) {
                double replyS = qMin(p.value("REPLY_MS").toDouble() / 1000.0, m_s.subspaceReplyMaxS);
                if (replyS > 0) {
                    m_ssReplyUntil = now + replyS;
                    m_log(QString("Subspace: a reply is coming in; the wait goes on (up to %1 s more)").arg(replyS, 0, 'f', 1));
                } else {
                    endSubspaceReply("Subspace has its reply");
                }
            }
        } else if (t == "TX.COMPLETE") {
            m_ssMsg = false;
        } else if (t == "TX.PENDING") {
            // a frame waits for its key-up, KEYUP_IN_MS from now (Subspace's clock is not
            // ours, so it is relative); lapses subspace_frame_gap_s after it if no PTT came
            m_ssPendingUntil = p.value("PENDING").toBool()
                ? now + p.value("KEYUP_IN_MS").toDouble() / 1000.0 + m_s.subspaceFrameGapS
                : 0;
        } else if (t == "RIG.FREQ") {
            m_ssDialT = now;
        } else if (t == "STATION.CLOSING") {
            m_ssPendingUntil = 0;
            m_ssAskId = 0;
            if (m_ssGrantId != 0) endSubspaceGrant("Subspace is closing");
            if (m_ssReplyId != 0) endSubspaceReply("Subspace is closing");
            m_log("Subspace: closing");
        }
    }
}

// -- ask / grant ------------------------------------------------------------------
QStringList Arbiter::othersThan(const Program &p) const {
    QStringList others;
    for (const QString &r : Reason::ORDER)
        if (m_sources.value(r) && !p.own.contains(r)) others << r;
    return others;
}

QStringList Arbiter::inTheWayOf(const Program &p) const {
    // what a grant waits for: the other programs, and the radio itself. fldigi reports RX
    // about 1 s before its PTT off reaches flrig (measured, see unkey_claim_s): a program
    // granted in that second would key a radio that the late PTT off then un-keys.
    QStringList others = othersThan(p);
    if (others.isEmpty() && m_flrig->ptt == 1) others << Reason::UNKNOWN;
    return others;
}

void Arbiter::subspaceAsk(double now) {
    bool want = subspace.enabled;
    if (!want) {
        if (m_ssAskOn) {
            m_subspace->request("TX.SET_ASK", {{"ASK", false}}, nullptr);
            m_log("Subspace: no longer asked to ask (switched off in the arbiter's window or settings)");
        }
        m_ssAskOn = false;
        m_ssAskSentT = 0;
        if (m_ssAskId != 0)
            m_log(QString("TX: Subspace message %1: NOT KNOWN (asking was switched off while it waited)").arg(m_ssAskId));
        m_ssAskId = 0;
        return;
    }
    // sent again every subspace_renew_s, also to a Subspace that did not answer: one
    // missed answer must not leave a Subspace that can ask marked as one that cannot
    if (m_ssAskSentT > 0 && now - m_ssAskSentT < m_s.subspaceAskRenewS) return;
    m_ssAskSentT = now;
    m_ssAskOn = true;
    m_subspace->request("TX.SET_ASK", {{"ASK", true}, {"LEASE_MS", m_s.subspaceAskLeaseMs}}, [this](const QJsonObject &r) {
        if (!m_subspace->up()) return;   // the link dropped: nothing is known
        if (r.isEmpty()) {
            // a Subspace without ask / grant gives no answer to a request it does not know.
            // One that answered before keeps its 1: its own lease ends its asking.
            // [1.0.12] Such a Subspace is NOT held (its TX switch, TX.SET_ENABLED, went with
            // the hold method): a fault, said once. Its key-ups are still seen (RIG.PTT,
            // TX.PENDING), so the other programs wait while it transmits.
            if (m_ssAskSupport == -1) {
                m_ssAskSupport = 0;
                // the line begins as it did before 1.0.12: CAT Watch finds a program that
                // cannot ask by "this Subspace has no ask / grant"
                // [1.0.16] WM8Q 2026-12-06, a newly installed PC: a Subspace 533, which can ask, gave no
                // answer because its "Accept TCP Requests" was off (a first run leaves it off; Subspace
                // then drops every request that comes over its API). The line said only "a build with
                // ask / grant is needed". It now names both things that are needed
                m_log("Subspace: this Subspace has no ask / grant (TX.SET_ASK not answered): FAULT, it is NOT held "
                      "and transmits unchecked. Needed: Subspace build 533 or later, and \"Accept TCP Requests\" "
                      "ticked in Subspace's Settings > Reporting");
            }
            return;
        }
        if (m_ssAskSupport != 1) m_log("Subspace: asks before it transmits");
        m_ssAskSupport = 1;
    });
}

void Arbiter::endSubspaceGrant(const QString &why) {
    m_log(QString("Subspace: grant over (%1)").arg(why));
    m_log(QString("TX: Subspace message %1: %2 (%3)").arg(m_ssGrantId)
              .arg(m_ssGrantKeyed ? "SENT, its end not reported" : "NOT SENT", QString(why).replace("key-up", "PTT-on")));
    m_ssGrantId = 0;
    m_ssGrantKeyed = false;
}

void Arbiter::endSubspaceSession(double now) {
    // [1.0.10, TODO 373] the session's key-ups that needed no ask, as one transmission line
    if (m_ssSessKeys == 0) return;
    if (m_ssSessKeyT > 0) m_ssSessAirS += now - m_ssSessKeyT;
    m_log(QString("TX: Subspace ARQ session of message %1: SENT, %2 more key-up%3 with no ask needed (%4 s on the air)")
              .arg(m_ssLastGrantId).arg(m_ssSessKeys).arg(m_ssSessKeys == 1 ? "" : "s").arg(m_ssSessAirS, 0, 'f', 1));
    m_ssSessKeys = 0;
    m_ssSessAirS = 0;
    m_ssSessKeyT = 0;
}

void Arbiter::endSubspaceReply(const QString &why) {
    m_log(QString("Subspace: reply wait over (%1)").arg(why));
    m_ssReplyId = 0;
    m_ssReplyUntil = 0;
}

void Arbiter::considerSubspace(double now) {
    if (m_ssAskId == 0) return;
    QStringList const others = inTheWayOf(subspace);
    if (!others.isEmpty() && !subspace.overridden) {
        if (m_reserved == &subspace)   // [1.0.11] VARA began an answer before it read LISTEN OFF
            m_log(QString("Subspace: its turn is given up (%1 began before VARA answered LISTEN OFF)").arg(others.first()));
        subspace.waiting = true;
        subspace.waitReason = others.first();
        if (others.first() != m_ssAskTold) {   // Subspace shows what it waits for
            m_ssAskTold = others.first();
            m_subspace->request("TX.GRANT", {{"ASK_ID", double(m_ssAskId)}, {"GRANT", false}, {"REASON", m_ssAskTold}}, nullptr);
            m_log(QString("Subspace: waits (%1)").arg(m_ssAskTold));
        }
        return;
    }
    // [1.0.11] not before VARA has answered LISTEN OFF. The operator's release grants it
    // without that, as it grants it over a program that is in the way.
    if (!subspace.overridden && !modemStoodDown(subspace, now)) return;
    qint64 const id = m_ssAskId;
    m_ssAskId = 0;
    m_ssAskTold.clear();
    if (m_ssReplyId != 0) endSubspaceReply("Subspace transmits again");
    endSubspaceSession(now);   // a new ask: what the last session sent without one is written first
    m_ssGrantId = id;
    m_ssLastGrantId = id;
    m_ssGrantT = now;
    m_ssGrantWaitS = now - m_ssAskT;
    m_ssGrantKeyed = false;
    m_subspace->request("TX.GRANT", {{"ASK_ID", double(id)}, {"GRANT", true}}, [this, id](const QJsonObject &r) {
        // no answer: the rule in decide() ends a grant that is followed by no key-up
        if (m_ssGrantId != id || r.isEmpty()) return;
        if (!r.value("params").toObject().value("OK").toBool()) endSubspaceGrant("Subspace no longer waits for it");
    });
    m_log(QString("Subspace: granted (message %1, %2 s after it asked)").arg(id).arg(now - m_ssAskT, 0, 'f', 1));
    // it has the radio from this instant: whatever is decided next in this pass sees it
    m_sources[Reason::SUBSPACE] = true;
    subspace.transmitting = true;
}

void Arbiter::considerFldigi(double now) {
    if (m_flWaitSerial == 0) return;
    QStringList const others = inTheWayOf(fldigi);
    if (!others.isEmpty() && !fldigi.overridden) {
        if (m_reserved == &fldigi)   // [1.0.11]
            m_log(QString("fldigi: its turn is given up (%1 began before VARA answered LISTEN OFF)").arg(others.first()));
        fldigi.waiting = true;
        fldigi.waitReason = others.first();
        if (others.first() != m_flWaitTold) {
            m_flWaitTold = others.first();
            m_log(QString("fldigi: waits (%1)").arg(m_flWaitTold));
        }
        return;
    }
    if (!fldigi.overridden && !modemStoodDown(fldigi, now)) return;   // [1.0.11]
    m_fldigi->grant(m_flWaitSerial);
    m_log(QString("fldigi: granted (start %1, %2 s after it asked)").arg(m_flWaitSerial).arg(now - m_flWaitT, 0, 'f', 1));
    m_flGrantSerial = m_flWaitSerial;
    m_flGrantT = now;
    m_flGrantWaitS = now - m_flWaitT;
    m_flWaitSerial = 0;
    m_flWaitTold.clear();
    m_flLastTxT = now;
    m_sources[Reason::FLDIGI] = true;
    fldigi.transmitting = true;
}

void Arbiter::considerCourier(double now) {
    if (m_coWaitId == 0) return;
    QStringList const others = inTheWayOf(courier);
    if (!others.isEmpty() && !courier.overridden) {
        if (m_reserved == &courier)   // [1.0.11]
            m_log(QString("HF Courier: its turn is given up (%1 began before VARA answered LISTEN OFF)").arg(others.first()));
        courier.waiting = true;
        courier.waitReason = others.first();
        if (others.first() != m_coWaitTold) {
            m_coWaitTold = others.first();
            m_log(QString("HF Courier: waits (%1)").arg(m_coWaitTold));
        }
        return;
    }
    if (!courier.overridden && !modemStoodDown(courier, now)) return;   // [1.0.11]
    m_courier->grant(m_coWaitId);
    m_log(QString("HF Courier: granted (start %1, %2 s after it asked)").arg(m_coWaitId).arg(now - m_coWaitT, 0, 'f', 1));
    m_coGrantId = m_coWaitId;
    m_coGrantT = now;
    m_coGrantOnAir = false;
    m_coGrantWaitS = now - m_coWaitT;
    m_coWaitId = 0;
    m_coWaitTold.clear();
    m_coLastTxT = now;
    m_sources[Reason::COURIER] = true;
    courier.transmitting = true;
}

bool Arbiter::modemStoodDown(Program &p, double now) {
    // Nothing to confirm: VarAC's hold switched off, or VarAC released by the operator for
    // this busy period (VarAC is then the operator's own matter, as before); VarAC or VARA
    // not connected to the layer (no VARA line can reach VarAC).
    if (!varac.enabled || varac.overridden || !m_layer->connected()) return true;
    if (m_layer->stoodDown()) return true;
    if (m_reserved != &p) {
        m_reserved = &p;
        m_reservedT = now;
        m_reservedLate = false;
    }
    m_reservedNow = true;
    // the radio is p's from here: the other asker waits for it, and the hold path of this
    // pass tells VarAC BUSY ON and VARA LISTEN OFF (the same lines as before 1.0.11, in the
    // same instant; only the grant now waits for VARA's OK)
    m_sources[p.own.first()] = true;
    p.waiting = true;
    p.waitReason = Reason::MODEM;
    if (!m_reservedLate && now - m_reservedT > m_s.layerConfirmWaitS) {
        m_reservedLate = true;
        m_log(QString("%1: NOT granted: VARA has not answered LISTEN OFF for %2 s (its turn is kept; "
                      "Release in the arbiter's window grants it without VARA's answer)")
                  .arg(p.name).arg(now - m_reservedT, 0, 'f', 1));
        if (&p == &subspace && m_ssAskId != 0) {   // Subspace shows what it waits for
            m_ssAskTold = Reason::MODEM;
            m_subspace->request("TX.GRANT", {{"ASK_ID", double(m_ssAskId)}, {"GRANT", false}, {"REASON", m_ssAskTold}}, nullptr);
        }
    }
    return false;
}

void Arbiter::subspaceStatePoll(double now) {
    if (now - m_ssBusyPolledT < m_s.statePollS) return;
    m_ssBusyPolledT = now;
    m_subspace->request("STATION.GET_BUSY", {}, [this, now](const QJsonObject &r) {
        if (r.isEmpty()) return;
        QJsonObject p = r.value("params").toObject();
        QString reason = p.value("BUSY_REASON").toString();
        bool busy = p.value("BUSY").toBool();
        // "transmitting" and PTT are also pushed (RIG.PTT), at the instant: an answer
        // asked for before the last pushed PTT off is older than that event
        bool fresh = now > m_ssLastOffT;
        m_ssBusyTx = fresh && busy && reason == "transmitting";
        m_ssArq = busy && (reason == "arq_tx" || reason == "arq_negotiating");
        m_ssBusy = m_ssBusyTx || m_ssArq;
        if (fresh && p.value("PTT").toBool()) { m_ssPtt = true; m_ssMsg = true; }
    }, 1000);
}

// -- one tick -----------------------------------------------------------------------
void Arbiter::tick() {
    double now = nowS();
    m_flrig->poll();
    m_fldigi->poll();
    m_courier->poll();
    if (m_subspace->up()) {
        subspaceStatePoll(now);
        subspaceAsk(now);
    }
    decide();
}

void Arbiter::decideSoon() {
    // queued: the report that asks for it is handled in full first, and several reports
    // in one pass of the event loop give one decide()
    if (m_decideQueued || m_stopped) return;
    m_decideQueued = true;
    QMetaObject::invokeMethod(this, [this]() {
        m_decideQueued = false;
        if (!m_stopped) decide();
    }, Qt::QueuedConnection);
}

void Arbiter::decide() {
    double now = nowS();
    subspaceEvents(now);
    if (!m_subspace->up()) {
        // [study] a program that stopped has nothing: its ask, its grant and its
        // transmitting end with its connection, and the next Subspace is asked anew
        if (m_ssGrantId != 0) endSubspaceGrant("Subspace is not connected");
        if (m_ssReplyId != 0) endSubspaceReply("Subspace is not connected");
        if (m_ssPtt || m_ssMsg || m_ssBusy) m_log("Subspace: not connected; no longer counted as transmitting");
        m_ssPtt = m_ssMsg = m_ssBusy = m_ssBusyTx = m_ssArq = false;
        endSubspaceSession(now);
        m_ssPendingUntil = 0;
        m_ssAskSupport = -1;
        m_ssAskOn = false;
        m_ssAskSentT = 0;
        if (m_ssAskId != 0) m_log(QString("TX: Subspace message %1: NOT SENT (Subspace is not connected)").arg(m_ssAskId));
        m_ssAskId = 0;
        m_ssAskTold.clear();
    }
    VaraLayer::Snapshot va = m_layer->snapshot();
    if (varac.held && !m_layer->held()) {
        // the layer's hold ends when VarAC closes its command connection
        varac.held = false;
        m_log("VarAC: hold over (" + varac.reason + "): VarAC closed its connection");
        varac.reason.clear();
    }

    // [1.0.10, TODO 373] Subspace no longer reports its ARQ send session: it is over
    if (m_ssSessKeys > 0 && !m_ssArq && !m_ssPtt) endSubspaceSession(now);

    // who is transmitting
    if (m_ssMsg && !m_ssPtt && now - m_ssLastOffT > m_s.subspaceFrameGapS)
        m_ssMsg = false;   // no next frame came: the message ended without TX.COMPLETE (halted)
    // [study] a granted Subspace message has the radio until Subspace reports its end
    // (TX.ASK, ASKING false). Two rules end a grant whose end report did not come:
    // no key-up and no frame waiting for its key-up (TX.PENDING) subspace_frame_gap_s
    // after the grant; or, after its key-up, no frame and none waiting for that long.
    if (m_ssGrantId != 0) {
        bool frameWaits = m_ssPendingUntil > 0 && now < m_ssPendingUntil;
        if (!m_ssGrantKeyed && !frameWaits && now - m_ssGrantT > m_s.subspaceFrameGapS)
            endSubspaceGrant("no key-up followed it");
        else if (m_ssGrantKeyed && !m_ssPtt && !m_ssMsg && !frameWaits && now - m_ssLastOffT > m_s.subspaceFrameGapS)
            endSubspaceGrant("the message ended without its end report");
    }
    // still transmitting for subspace_frame_gap_s after the last PTT off: covers the gap between
    // frames and the 1.4 s between two queued messages (measured 2026-10-29)
    // [study] not after a message whose end Subspace reported: no frame follows that one
    bool ssTx = m_ssPtt || m_ssMsg || m_ssBusy || (!m_ssNoGap && now - m_ssLastOffT < m_s.subspaceFrameGapS) ||
                m_ssGrantId != 0;
    if (m_ssReplyId != 0 && now >= m_ssReplyUntil) endSubspaceReply("no reply came in the time allowed");
    // a frame waiting for its key-up (TX.PENDING) keeps the others off before Subspace keys
    // (W8UFO 10 Nov: VarAC keyed 185 ms before Subspace's slot), but does not shield
    // Subspace itself: a program already on the air (a VARA link that opens during the
    // wait) is still in the way of its grant.
    bool ssPending = m_ssPendingUntil > 0 && now < m_ssPendingUntil;
    bool flTx = m_fldigi->transmitting();
    if (flTx) m_flLastTxT = now;
    // [study] the end of a granted fldigi transmission, in the log as Subspace's is (CAT Watch
    // matches a key-up to its grant by these two lines). Also the end of a grant fldigi did
    // not take, or one cut short because fldigi stopped answering.
    if (m_flGrantSerial != 0 && !m_flGrantOnAir && m_fldigi->state() == "TX") { m_flGrantOnAir = true; m_flGrantOnAirT = now; }
    if (m_flGrantSerial != 0 && !flTx) {
        m_log(QString("fldigi: transmission over (start %1, %2 s after the grant)")
                  .arg(m_flGrantSerial).arg(now - m_flGrantT, 0, 'f', 1));
        m_log(m_flGrantOnAir
                  ? QString("TX: fldigi start %1: SENT, completed (cleared to send %2 s after it asked; PTT off %3 s after keyed)")
                        .arg(m_flGrantSerial).arg(m_flGrantWaitS, 0, 'f', 1).arg(now - m_flGrantOnAirT, 0, 'f', 1)
                  : QString("TX: fldigi start %1: NOT SENT (cleared to send, but fldigi never transmitted)").arg(m_flGrantSerial));
        m_flGrantSerial = 0;
        m_flGrantOnAir = false;
    }
    // HF Courier: end of a granted transmission, logged as fldigi's is (the same two lines
    // CAT Watch matches a start to its grant by). NOTE HF Courier's `granted` field is sticky
    // ("last id granted"), NOT an active flag, so the live signal is state=="TX" alone
    // (transmitting()); the grant lifecycle is owned here. Each HF Courier start is its own
    // ask/grant, so the radio is released between starts (state back to RX) and HF Courier
    // re-asks for the next frame.
    bool coTxing = m_courier->transmitting();      // state == "TX" (on the air now)
    if (coTxing) m_coLastTxT = now;
    if (m_coGrantId != 0 && !m_coGrantOnAir && coTxing) { m_coGrantOnAir = true; m_coGrantOnAirT = now; }
    // owns the radio while on the air, or in the gap between its grant and its start tx (grace =
    // subspace_frame_gap_s, reused: "a grant with no start tx yet"); once it starts, state drives it.
    bool coGrantWaitStart = m_coGrantId != 0 && !m_coGrantOnAir && now - m_coGrantT < m_s.subspaceFrameGapS;
    bool coTx = coTxing || coGrantWaitStart;
    if (m_coGrantId != 0 && !coTx) {
        m_log(QString("HF Courier: transmission over (start %1, %2 s after the grant)")
                  .arg(m_coGrantId).arg(now - m_coGrantT, 0, 'f', 1));
        m_log(m_coGrantOnAir
                  ? QString("TX: HF Courier start %1: SENT, completed (cleared to send %2 s after it asked; on the air %3 s)")
                        .arg(m_coGrantId).arg(m_coGrantWaitS, 0, 'f', 1).arg(now - m_coGrantOnAirT, 0, 'f', 1)
                  : QString("TX: HF Courier start %1: NOT SENT (cleared to send, but HF Courier never started tx)").arg(m_coGrantId));
        m_coGrantId = 0;
        m_coGrantOnAir = false;
    }
    // HF Courier started tx with no grant from us (an ARQ turnaround that hit its own 2 s wait
    // and started tx to save the link, or any un-arbitrated start): one TX: line per start, so
    // the bench can count them (the open ARQ-priority question).
    if (coTxing && m_coGrantId == 0) {
        if (!m_coUngranted) {
            m_coUngranted = true;
            m_log("TX: HF Courier: STARTED TX with no grant (on its own - an ARQ turnaround? counts for the bench)");
        }
    } else if (!coTxing) {
        m_coUngranted = false;
    }
    // VARA transmitting: PTT on now (a PTT ON without OFF counts for a minute), or a burst or
    // connect request within vara_burst_hold_s, so the gaps between bursts keep the hold.
    // Every PTT line the layer passed to VarAC counts. A PTT ON of VARA's that came while
    // it was told LISTEN OFF is not passed and not in the snapshot (VaraLayer, 1.0.12).
    bool vaBurst = (va.ptt && now - va.pttT < 60) || (now - va.burstT < m_s.varaBurstHoldS);
    bool vaTx = va.link || vaBurst;
    bool keyed = m_flrig->ptt == 1;
    // who owns the keyed radio: a program transmitting now, or one that stopped within
    // unkey_claim_s (its PTT off is still on its way), or VARA's PTT line, or a PTT change so
    // fresh that the owner's own report has not arrived yet
    bool claimed = m_ssPtt || now - m_ssLastOffT < m_s.unkeyClaimS ||
                   flTx || now - m_flLastTxT < m_s.unkeyClaimS ||
                   coTx || now - m_coLastTxT < m_s.unkeyClaimS ||
                   (va.ptt && qAbs(now - va.pttT) < 60) || qAbs(now - va.pttT) < m_s.unkeyClaimS ||
                   (now - m_flrig->pttChangedT) < m_s.varaPttMatchS;
    if (keyed && !claimed) {
        if (m_unknownKeyedUntil == 0) m_log("flrig: radio keyed, program unknown");
        m_unknownKeyedUntil = now + m_s.unknownGuardS;
    } else if (!keyed && m_unknownKeyedUntil > 0 && now > m_unknownKeyedUntil) {
        m_unknownKeyedUntil = 0;
    }
    bool unknown = m_unknownKeyedUntil > 0;

    m_sources[Reason::VARA] = va.link;
    m_sources[Reason::VARA_TX] = vaBurst && !va.link;
    m_sources[Reason::FLDIGI] = flTx;
    m_sources[Reason::SUBSPACE] = ssTx || ssPending;
    m_sources[Reason::SUBSPACE_REPLY] = m_ssReplyId != 0;
    m_sources[Reason::COURIER] = coTx;
    m_sources[Reason::UNKNOWN] = unknown;

    subspace.connected = m_subspace->up();
    fldigi.connected = m_fldigi->up();
    varac.connected = m_layer->connected();
    courier.connected = m_courier->up();
    for (Program *p : programs()) {
        if (p->connected) { p->seenUp = true; p->downT = 0; }
        else if (p->seenUp && p->downT == 0) p->downT = now;
        p->waiting = false;
        p->waitReason.clear();
    }
    subspace.transmitting = ssTx;
    fldigi.transmitting = flTx;
    varac.transmitting = vaTx;
    courier.transmitting = coTx;

    // [study] grants. A program that asks gets the radio when no other program has it
    // (or the operator released it in this window), one at a time, the one that asked
    // first before the other (chosen). VarAC does not ask: a start command it sends
    // while the radio is free is already in m_sources here (the layer reports it at once).
    int flWait = m_fldigi->asks() ? m_fldigi->waiting() : 0;
    if (flWait != m_flWaitSerial) {
        // a start that ends while it still waits (given up in fldigi, or fldigi gone): a
        // granted start has left m_flWaitSerial already, so this one never got its grant
        if (m_flWaitSerial != 0) {
            m_log(QString("fldigi: no longer asks (start %1)").arg(m_flWaitSerial));
            m_log(QString("TX: fldigi start %1: NOT SENT (given up %2 s after it asked)")
                      .arg(m_flWaitSerial).arg(now - m_flWaitT, 0, 'f', 1));
        }
        m_flWaitSerial = flWait;
        m_flWaitT = now;
        m_flWaitTold.clear();
        if (flWait != 0) m_log(QString("fldigi: asks to transmit (start %1)").arg(flWait));
    }
    int coWait = m_courier->asks() ? m_courier->waiting() : 0;
    if (coWait != m_coWaitId) {
        if (m_coWaitId != 0) {   // a start given up in HF Courier, or HF Courier gone
            m_log(QString("HF Courier: no longer asks (start %1)").arg(m_coWaitId));
            m_log(QString("TX: HF Courier start %1: NOT SENT (given up %2 s after it asked)")
                      .arg(m_coWaitId).arg(now - m_coWaitT, 0, 'f', 1));
        }
        m_coWaitId = coWait;
        m_coWaitT = now;
        m_coWaitTold.clear();
        if (coWait != 0) m_log(QString("HF Courier: asks to transmit (start %1)").arg(coWait));
    }
    m_reservedNow = false;
    // [study] grants, one at a time, the program that asked first before the others (chosen).
    // The consider* calls each early-return when their program is not asking, and the one
    // granted sets its source here, so a later consider* in this pass sees the radio taken.
    struct Asker { double t; void (Arbiter::*go)(double); };
    QList<Asker> askers;
    if (m_ssAskId != 0) askers.append({m_ssAskT, &Arbiter::considerSubspace});
    if (m_flWaitSerial != 0) askers.append({m_flWaitT, &Arbiter::considerFldigi});
    if (m_coWaitId != 0) askers.append({m_coWaitT, &Arbiter::considerCourier});
    std::stable_sort(askers.begin(), askers.end(), [](const Asker &a, const Asker &b) { return a.t < b.t; });
    for (const Asker &a : askers) (this->*a.go)(now);
    // [1.0.11] the radio is kept only for an asker that still waits for VARA's OK: granted,
    // given up, or no longer asking, and its reason is no source in the next pass
    if (!m_reservedNow) m_reserved = nullptr;

    bool busy = false;
    for (const QString &r : Reason::ORDER) busy = busy || m_sources[r];
    if (busy && !m_busyPeriod) {
        m_busyPeriod = true;
    } else if (!busy && m_busyPeriod) {
        m_busyPeriod = false;
        for (Program *p : programs()) {
            if (p->overridden) m_log(p->name + ": busy period over, override forgotten");
            p->overridden = false;
        }
    }

    // [1.0.12] The hold table has one row: VarAC, held by the layer while another program
    // has the radio. Subspace and fldigi wait inside themselves for their grant; nothing
    // of theirs is switched off from here (TX.SET_ENABLED and rx_only went with the hold
    // method). One that cannot ask is a fault, said in its status and once in the log.
    {
        QStringList const others = othersThan(varac);
        bool want = !others.isEmpty() && !varac.transmitting && !varac.overridden && varac.enabled;
        apply(varac, want, others.isEmpty() ? QString() : others.first(), now);
    }

    // the dial is never arbitrated, only logged, once per change. Subspace's RIG.FREQ may come
    // after the dial reading (W1NEM 12 Nov 21:00:29: read first, logged "program unknown"),
    // so without one yet the line waits up to kDialMatchS for it.
    if (m_flrig->vfo >= 0 && m_flrig->vfo != m_seenVfo) {
        if (m_dialVfo >= 0) logDial();   // an earlier change still waiting: decided now
        if (m_seenVfo >= 0) { m_dialVfo = m_flrig->vfo; m_dialT = now; m_dialLink = va.link; }
        m_seenVfo = m_flrig->vfo;
    }
    if (m_dialVfo >= 0 && (dialFromSubspace() || now - m_dialT >= kDialMatchS)) logDial();

    // the status texts carry the remedy, so a fresh station needs no manual; a program that
    // answered before and stopped (W1NEM 12 Nov 18:29: fldigi frozen) needs no setup, so it
    // gets the time it stopped instead
    subspace.status = m_subspace->status();
    if (!m_subspace->up() && !subspace.status.startsWith("refused"))
        subspace.status += subspace.seenUp
            ? "  since " + clockText(subspace.downT) + " (it was connected before: Subspace closed or stopped answering)"
            : "  (Subspace: Settings > Reporting: TCP API enabled, Accept TCP requests)";
    else if (!subspace.enabled)
        subspace.status += "; takes no part (switched off here): transmits unchecked";
    else if (m_ssAskSupport == 1)
        subspace.status += "; asks before it transmits";
    else if (m_ssAskSupport == 0)
        subspace.status += "; FAULT: this Subspace cannot ask: NOT held, transmits unchecked (needed: Subspace build 533 "
                           "or later, and \"Accept TCP Requests\" ticked in its Settings > Reporting)";
    fldigi.status = m_fldigi->up() ? "connected"
        : fldigi.seenUp ? "not answering since " + clockText(fldigi.downT) + "  (it answered before: fldigi may be frozen)"
                        : "not answering  (fldigi: Configure > Misc > TCP-IP sessions > XML: address 127.0.0.1, port 7362)";
    if (m_fldigi->up() && !fldigi.enabled)
        fldigi.status += "; takes no part (switched off here): transmits unchecked";
    else if (m_fldigi->up() && m_fldigi->asks())
        fldigi.status += "; asks before it transmits";
    else if (m_fldigi->up() && m_fldigi->askSupport() == 0)
        fldigi.status += "; FAULT: this fldigi cannot ask: NOT held, transmits unchecked (fldigi-subspace is needed)";
    // HF Courier is optional: a station that does not run it is not a fault. "not detected"
    // when it has never connected, the time it stopped when it had before.
    courier.status = m_courier->up() ? "connected"
        : courier.seenUp ? "not answering since " + clockText(courier.downT) + "  (it answered before: HF Courier closed or stopped)"
                         : "optional; not detected  (HF Courier: Settings > Arbiter > Coordinate with the Arbiter = yes, port "
                           + QString::number(m_s.courierPort) + ")";
    if (m_courier->up() && !courier.enabled)
        courier.status += "; takes no part (switched off here): transmits unwatched";
    else if (m_courier->up() && m_courier->asks())
        courier.status += "; asks before it transmits";
    else if (m_courier->up() && m_courier->askSupport() == 0)
        courier.status += "; FAULT: this HF Courier cannot ask: NOT held, transmits unchecked (HF Courier 2.0.1 or later is needed)";
    varac.status = m_layer->status();
}

bool Arbiter::setupComplete() const {
    // all three reachable, and the two that ask can ask
    return m_subspace->up() && m_ssAskSupport == 1 && m_fldigi->up() && m_fldigi->askSupport() == 1 &&
           m_layer->connected();
}

QString Arbiter::setupText() const {
    // this PC's own files, named for the OS it runs on
#ifdef Q_OS_WIN
    const QString exe = "Arbiter.exe";
    const QString varacUsual = "C:\\VarAC\\VarAC.ini";
#else
    const QString exe = "arbiter";
    const QString varacUsual = "<Wine prefix>/drive_c/VarAC/VarAC.ini";
#endif
    QString varacFiles;
    for (const QString &f : VaracFiles::settingsFiles())
        varacFiles += "    " + QDir::toNativeSeparators(f) + "\n";
    if (varacFiles.isEmpty())
        varacFiles = "    none found; usually " + varacUsual + "\n"
                     "    (VarAC's folder, beside VarAC.exe)\n";
    QString const arbIni = QDir::toNativeSeparators(m_s.iniLookedAt);
    QString const arbLines = QFileInfo::exists(m_s.iniLookedAt)
        ? "    " + arbIni + "  (in use)\n"
        : "    " + arbIni + "\n"
          "    (not there; none is needed. To make one with every setting\n"
          "    explained: " + exe + " --write-ini \"" + arbIni + "\")\n";

    return QStringLiteral(
        // [1.0.17] WM8Q 2026-12-07 (operator: "check the arbiter setup dialog text for accuracy, drop
        // mention of cluster PTT lock and that method"). Gone: the sentence about "Log VARA commands"
        // and the cluster PTT lock. Put right after the set-up of two newly installed PCs (6 and 7 Dec):
        // the builds that can ask are named; VARA needs KISS enabled (a first run leaves it off);
        // VarAC's Save writes VARA.ini beside its VARA path (the decoy folder); VarAC keys through
        // flrig; and flrig is NOT "nothing" when CAT Watch stands in front of it.
        "The Arbiter itself needs no settings. The other programs need these, once:\n\n"
        "Subspace (build 533 or later)\n"
        "  Settings > Reporting: TCP API enabled; \"Accept TCP Requests\" ticked;\n"
        "  TCP max connections at least one more than you use now\n"
        "  (SpotterX takes one or two, CAT Watch one, the Arbiter one).\n\n"
        "fldigi-subspace (4.2.13-WM8Q-6 or later)\n"
        "  Nothing: its XML-RPC server is always on. To check it:\n"
        "  Configure > Misc > TCP-IP sessions > XML: address 127.0.0.1,\n"
        "  port 7362 (the defaults; Default, then Restart, puts them back).\n\n"
        "HF Courier (optional, 2.0.1 or later)\n"
        "  Only if this station runs it. Settings > Arbiter: Coordinate with\n"
        "  the Arbiter = yes, port 7390. A station without HF Courier needs\n"
        "  nothing and shows it as not detected.\n\n") +
        QString(
        "VarAC and VARA\n"
        "  VarAC reaches VARA through the Arbiter, and only while the Arbiter\n"
        "  runs. VARA is moved to command port %1 (data %2) and KISS port %3,\n"
        "  with KISS enabled (VARA: Settings > VARA Setup). VarAC keeps its\n"
        "  usual ports %4 and %5 and must not start VARA itself: when VarAC\n"
        "  starts VARA it first writes its own ports into VARA.ini (measured\n"
        "  2026-11-20). In VarAC's settings file, with VarAC closed:\n"
        "  VarahfLaunchOnModemConnect=OFF. Each Save in VarAC's settings also\n"
        "  writes VarAC's ports into the VARA.ini beside VarAC's VARA path:\n"
        "  CAT Watch's Check setup makes a decoy folder for that path.\n"
        "  VarAC keys the radio through flrig: PTT control FLRig, port 12345.\n"
        "  Start VARA and the Arbiter before VarAC.\n"
        "  In VarAC's settings file, with VarAC closed: under [RIG_CONTROL]\n")
            .arg(m_s.layerVaraCmdPort).arg(m_s.layerVaraCmdPort + 1).arg(m_s.layerVaraKissPort)
            .arg(m_s.layerCmdPort).arg(m_s.layerKissPort) +
        QStringLiteral(
        "  set SafetyPTTOffEveryMinute=OFF (VarAC has no screen for it). ON,\n"
        "  VarAC un-keys the radio once a minute, cutting off whichever\n"
        "  program is transmitting. VarAC's settings files on this PC\n"
        "  (one per profile; set it in the one you use):\n") + varacFiles +
        QStringLiteral(
        "\n"
        "flrig\n"
        "  The Arbiter talks to port 12345 like every other program. With\n"
        "  CAT Watch in the set, CAT Watch has 12345 and flrig is moved to\n"
        "  12346 (flrig: Config > Setup > Server > Xmlrpc port, then close\n"
        "  flrig and start it again). Without CAT Watch flrig stays on 12345.\n\n"
        "Arbiter\n"
        "  Nothing. Its settings file, only for exceptions:\n") + arbLines +
        QStringLiteral(
        "\n"
        "Then: Subspace and fldigi-subspace wait with their own transmission\n"
        "until the Arbiter grants it, and say so. A Subspace or fldigi that\n"
        "cannot ask is shown here as a FAULT: it is not held and transmits\n"
        "unchecked. VarAC shows the channel busy while another program has\n"
        "the radio. Close the Arbiter: Subspace and fldigi work as without\n"
        "it; VarAC has no VARA until the Arbiter runs again.");
}

bool Arbiter::dialFromSubspace() const {
    return m_ssDialT > 0 && qAbs(m_ssDialT - m_dialT) < kDialMatchS;
}

void Arbiter::logDial() {
    m_log(QString("flrig: dial %1 (%2)%3")
              .arg(m_dialVfo)
              .arg(dialFromSubspace() ? "Subspace" : "program unknown", m_dialLink ? " during a VARA link" : ""));
    m_dialVfo = -1;
}

// [1.0.12] Only VarAC is held, and only by the layer: VarAC is told BUSY ON, VARA
// LISTEN OFF. During Subspace's reply wait nobody here transmits: VarAC starts nothing
// (BUSY ON), VARA still answers a caller (operator 2026-11-21). The log lines keep their
// wording ("disabled", "released"): CAT Watch reads them.
void Arbiter::apply(Program &p, bool want, const QString &reason, double now) {
    Q_UNUSED(now)
    bool const listening = reason == Reason::SUBSPACE_REPLY;
    if (want && !p.held) {
        if (m_layer->hold(listening)) {
            p.held = true; p.reason = reason;
            m_log(p.name + ": disabled (" + reason + ")");
        }
        // false: VarAC or VARA is not connected to the layer, so there is nothing to hold
        // and no line of VARA's can reach VarAC
    } else if (want && p.held) {
        if (reason != p.reason) {
            p.reason = reason;
            m_layer->hold(listening);   // the reason changed: VARA listening or not
            m_log(p.name + ": hold reason now " + reason);
        }
    } else if (!want && p.held) {
        // a held VarAC puts nothing on the air, so releasing it touches nothing
        m_layer->release();
        p.held = false;
        m_log(p.name + ": released (" + p.reason + " over)");
        p.reason.clear();
    }
}

void Arbiter::operatorRelease(Program &p) {
    if (p.held) {
        m_layer->release();   // only VarAC is ever held
        p.held = false;
        m_log(p.name + ": released by the operator (" + p.reason + "); not held again this busy period");
        p.reason.clear();
    } else if (p.waiting) {
        m_log(p.name + ": released by the operator while it waits (" + p.waitReason +
              "); granted without waiting, this busy period");
    }
    p.overridden = true;
}

void Arbiter::setEnabled(Program &p, bool on) {
    p.enabled = on;
    m_log(p.name + ": hold " + (on ? "enabled" : "disabled") + " by the operator");
    // a program that takes no part is not asked to ask either (Subspace: subspaceAsk() at
    // the next tick): it then transmits unchecked, which its status line says
    if (&p == &fldigi) m_fldigi->setAsking(on);
    if (&p == &courier) m_courier->setAsking(on);
    if (!on && p.held) {
        m_layer->release();
        p.held = false;
        p.reason.clear();
    }
}

void Arbiter::releaseAll() {
    for (Program *p : programs()) {
        if (p->held) {
            m_layer->release();
            p->held = false;
            m_log(p->name + ": released (arbiter closing)");
        }
    }
}
