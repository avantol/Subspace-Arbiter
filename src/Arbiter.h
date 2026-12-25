#pragma once
// The arbiter: one program has the radio at a time, by permission.
//   - Subspace and fldigi-subspace ask before they transmit and wait inside
//     themselves for the grant (TX.SET_ASK / TX.ASK / TX.GRANT; main.get_tx_ask /
//     main.tx_grant).
//   - VarAC and the VARA modem are reached through the arbiter's own layer
//     (VaraLayer): every start command of VarAC's passes it and waits there while
//     another program has the radio, and VARA is told not to answer callers.
// Whatever is already transmitting finishes. Since 1.0.12 this is the only method:
// the hold method (each program's own TX switch, VarAC's cluster lock, the un-key
// block in flrig-subspace) is gone, and a program that cannot ask is a fault that
// is shown, not a program that is held.
#include "Settings.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

class Log;
class FlrigWatch;
class FldigiLink;
class CourierLink;
class SubspaceLink;
class VaraLayer;

// Reasons shown inside the held program (Subspace status bar: "TX disabled by <reason>")
namespace Reason {
inline const QString VARA = QStringLiteral("VARA link");
inline const QString VARA_TX = QStringLiteral("VARA TX");
inline const QString FLDIGI = QStringLiteral("fldigi TX");
inline const QString COURIER = QStringLiteral("HF Courier TX");
inline const QString SUBSPACE = QStringLiteral("Subspace TX");
// [study] Subspace's message is over and it waits for the reply it expects: nobody here
// transmits, the radio stays Subspace's so the reply is heard
inline const QString SUBSPACE_REPLY = QStringLiteral("Subspace reply");
inline const QString UNKNOWN = QStringLiteral("radio keyed");
// [1.0.11] what an asker waits for while VARA has not answered the layer's LISTEN OFF yet.
// Not a source: nobody transmits; it is only shown.
inline const QString MODEM = QStringLiteral("modem confirming");
inline const QStringList ORDER = {VARA, VARA_TX, FLDIGI, SUBSPACE, SUBSPACE_REPLY, COURIER, UNKNOWN};
}

struct Program {
    QString name;
    bool enabled = true;       // takes part (settings [holds], window checkbox "Enable Arb")
    bool connected = false;
    bool transmitting = false;
    bool held = false;         // VarAC only: held by the layer (BUSY ON)
    QString reason;            // what it is held for
    bool overridden = false;   // operator released it during this busy period
    bool seenUp = false;       // answered at least once since the arbiter started
    double downT = 0;          // when it stopped answering after that (0 = answering)
    QString status;
    QStringList own;           // the reasons that are this program's own transmitting
    bool waiting = false;      // Subspace, fldigi: it asked to transmit and waits for its grant
    QString waitReason;        // what it waits for
};

class Arbiter : public QObject {
    Q_OBJECT
public:
    Arbiter(const Settings &s, Log &log, QObject *parent = nullptr);
    ~Arbiter() override;
    void start();
    void stop();                       // every exit path: releases VarAC's hold, ends the asking, closes the layer
    void operatorRelease(Program &p);
    void setEnabled(Program &p, bool on);

    Program subspace, fldigi, varac, courier;
    QList<Program *> programs() { return {&subspace, &fldigi, &varac, &courier}; }
    bool setupComplete() const;        // all three reachable, Subspace and fldigi able to ask
    QString setupText() const;         // the one-time settings in the other programs, plain words,
                                       // with this PC's settings files
    const QHash<QString, bool> &sources() const { return m_sources; }
    FlrigWatch &flrig() { return *m_flrig; }
    Log &log() { return m_log; }

private:
    void tick();                       // asks the programs for their state, then decide()
    // Who has the radio, who is granted, who is held. Run by every tick and, [study], at
    // once when a program reports a change (a start that waits, a transmission over, a
    // VarAC start command), so a grant does not wait for the next tick.
    void decide();
    void decideSoon();
    void subspaceEvents(double now);
    void subspaceStatePoll(double now);
    // ask / grant
    QStringList othersThan(const Program &p) const;
    QStringList inTheWayOf(const Program &p) const;   // othersThan, and a radio that is still keyed
    void subspaceAsk(double now);              // TX.SET_ASK, renewed
    void considerSubspace(double now);
    void considerFldigi(double now);
    void considerCourier(double now);
    // [1.0.11] The layer: a program is granted only when VARA has answered the layer's
    // LISTEN OFF, so no answer of VARA's to a caller can cross with the grant (bench
    // scenario 31: 8 of 28 rounds gave both the radio in 1.0.10). False: the radio is
    // kept for p (its reason becomes a source, so the hold path tells VarAC BUSY ON and
    // VARA LISTEN OFF in this pass) and p waits for VARA's OK.
    bool modemStoodDown(Program &p, double now);
    void endSubspaceGrant(const QString &why);
    void apply(Program &p, bool want, const QString &reason, double now);   // VarAC's hold by the layer
    void releaseAll();
    bool dialFromSubspace() const;
    void logDial();

    Settings m_s;
    Log &m_log;
    double m_pollS;
    FlrigWatch *m_flrig;
    FldigiLink *m_fldigi;
    CourierLink *m_courier;
    SubspaceLink *m_subspace;
    VaraLayer *m_layer = nullptr;   // always there since 1.0.12: the only way to VarAC and VARA
    QTimer m_tick;
    bool m_stopped = false;
    bool m_decideQueued = false;

    // [study] ask / grant, Subspace. TX.SET_ASK {ASK, LEASE_MS} switches Subspace's asking
    // on for one lease; Subspace then reports TX.ASK {ASK_ID, ASKING} when a message's
    // first frame waits, and keys only after TX.GRANT {ASK_ID, GRANT: true}. One message
    // is granted at a time; TX.ASK {ASKING: false} ends the ask or the granted message.
    int m_ssAskSupport = -1;        // -1 not known yet, 0 this Subspace does not answer TX.SET_ASK, 1 yes
    bool m_ssAskOn = false;         // TX.SET_ASK {ASK: true} was sent and not taken back
    double m_ssAskSentT = 0;
    qint64 m_ssAskId = 0;           // the message that waits for a grant (0 = none)
    double m_ssAskT = 0;            // when it asked
    QString m_ssAskTold;            // the reason last told to the waiting Subspace
    qint64 m_ssGrantId = 0;         // the granted message (0 = none)
    double m_ssGrantT = 0;
    bool m_ssGrantKeyed = false;    // its first PTT on was seen
    // [study] the reply wait. Subspace's end report carries REPLY_MS: how long it waits
    // for the reply its message expects (0: none). The radio stays Subspace's until then;
    // TX.REPLY {ASK_ID, REPLY_MS} from Subspace sets a new time (a reply is coming in) or
    // ends the wait (0: the reply is complete). An end report that carries REPLY_MS also
    // says no frame follows, so the frame gap is not waited out after its PTT off.
    qint64 m_ssReplyId = 0;         // the message whose reply is waited for (0 = none)
    double m_ssReplyUntil = 0;
    bool m_ssNoGap = false;         // the message's end was reported: free at its PTT off
    void endSubspaceReply(const QString &why);
    // [1.0.10, TODO 373] Subspace's own ARQ send session. Only the session's first key-up
    // asks (Subspace 527); its later key-ups (next chunks, repeats after a missing ACK)
    // go out with no ask while Subspace reports the session (m_ssArq) and the others stay
    // held by that state. They are counted here and written to the log, so every
    // transmission is accounted for: one line at the first, one "TX:" line at the end.
    bool m_ssArq = false;           // polled: arq_tx or arq_negotiating
    qint64 m_ssLastGrantId = 0;     // the last granted message (names the session)
    int m_ssSessKeys = 0;           // key-ups with no grant inside the session
    double m_ssSessAirS = 0;        // their time on the air
    double m_ssSessKeyT = 0;        // the key-up now on the air (0 = none)
    void endSubspaceSession(double now);
    // [study] ask / grant, fldigi (FldigiLink carries the protocol)
    int m_flWaitSerial = 0;         // the start that waits for a grant (0 = none)
    double m_flWaitT = 0;
    int m_flGrantSerial = 0;        // the granted start whose transmission has not ended yet (0 = none)
    double m_flGrantT = 0;
    bool m_flGrantOnAir = false;    // fldigi reported TX during this grant
    double m_flGrantOnAirT = 0;     // when it first did
    double m_flGrantWaitS = 0;      // from its ask to its grant
    double m_ssGrantKeyT = 0;       // Subspace's first key-up under its grant
    double m_ssGrantWaitS = 0;      // from Subspace's ask to its grant
    QString m_flWaitTold;
    // HF Courier ask / grant (CourierLink carries the protocol; the same shape as fldigi)
    int m_coWaitId = 0;             // the start that waits for a grant (0 = none)
    double m_coWaitT = 0;
    int m_coGrantId = 0;            // the granted start whose transmission has not ended yet (0 = none)
    double m_coGrantT = 0;
    bool m_coGrantOnAir = false;    // HF Courier reported TX during this grant
    double m_coGrantOnAirT = 0;
    double m_coGrantWaitS = 0;      // from its ask to its grant
    double m_coLastTxT = 0;
    bool m_coUngranted = false;     // HF Courier started tx with no grant from us (edge-logged for the bench)
    QString m_coWaitTold;
    // [1.0.11] the asker the radio is kept for while VARA's OK to LISTEN OFF is awaited
    Program *m_reserved = nullptr;
    double m_reservedT = 0;         // since when
    bool m_reservedNow = false;     // kept in this pass of decide()
    bool m_reservedLate = false;    // layer_confirm_wait_s passed, and it was said

    // Subspace message tracking (nothing pushed spans the gap between frames)
    bool m_ssPtt = false, m_ssMsg = false, m_ssBusy = false;
    bool m_ssBusyTx = false;        // m_ssBusy stands for the polled "transmitting", not for ARQ
    double m_ssLastOffT = 0, m_ssBusyPolledT = 0, m_ssDialT = 0;
    // TX.PENDING: a Subspace frame waits for its key-up, until this time (0 = none)
    double m_ssPendingUntil = 0;
    double m_flLastTxT = 0;
    double m_unknownKeyedUntil = 0;
    bool m_busyPeriod = false;
    QHash<QString, bool> m_sources;
    qint64 m_seenVfo = -1;
    // a dial change waiting for its line (-1 = none): seen at m_dialT, during a VARA link or not
    qint64 m_dialVfo = -1;
    double m_dialT = 0;
    bool m_dialLink = false;
};
