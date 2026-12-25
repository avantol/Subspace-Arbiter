#pragma once
// HF Courier over its XML-RPC server (K7VDA, 2026-12-24). One request at a time.
//
// Ask / grant (the same shape as fldigi-subspace, FldigiLink): the state query
// ask_state(lease_ms) answers a struct {state, waiting, granted, who} and each one
// renews HF Courier's asking for lease_ms, so a stopped arbiter's asking ends by
// itself and HF Courier transmits as without it. While HF Courier asks, a start tx
// of its own modem waits inside HF Courier until grant(id).
//
// Differences from FldigiLink (both deliberate):
//   - HF Courier is optional: off by default on its side (Settings > Arbiter >
//     Coordinate with the Arbiter), and its server listens only with a real radio.
//     A station that does not run it shows "not detected", not a fault.
//   - There is no read-only state method. ask_state is the only call and it renews
//     the lease, so when HF Courier takes no part here the arbiter simply stops
//     polling (the lease lapses, HF Courier transmits as usual) and is then blind
//     to it: the others are not held for it. An HF Courier build that faults
//     the ask_state call (an older build with a server but no ask / grant) is a
//     FAULT, said once, not held.
//   - No "fldigi_held.flag" leftover: this arbiter never left HF Courier receive-only.
//
// The reply's "who" ("HF Courier <CALL>") labels the window row.
#include "XmlRpcClient.h"

struct Settings;
class Log;

class CourierLink : public QObject {
    Q_OBJECT
public:
    CourierLink(const Settings &s, Log &log, QObject *parent = nullptr);
    void poll();
    bool up() const { return m_link.up(); }
    // HF Courier's `granted` field is sticky ("last id you granted"), NOT an active-grant flag,
    // so it must NOT feed "transmitting now" (that was a 2026-12-25 bug: the grant never ended).
    // The live signal is state=="TX" alone; the arbiter bridges grant->start tx and ends the grant.
    bool transmitting() const { return m_state == "TX"; }
    QString state() const { return m_state; }   // "TX" / "RX" / "" (not answering)
    QString who() const { return m_who; }        // "HF Courier <CALL>", for the row

    bool asks() const { return m_askSupport == 1 && m_askWanted; }
    void setAsking(bool on) { m_askWanted = on; }   // off: no more renewals, HF Courier's asking lapses
    bool askWanted() const { return m_askWanted; }
    int askSupport() const { return m_askSupport; }  // -1 not known yet, 0 no ask / grant in this build, 1 yes
    int waiting() const { return m_grantSent ? 0 : m_waiting; }   // id of a start that waits, 0 = none
    int granted() const { return m_granted; }
    void grant(int id);

signals:
    void changed();   // a start began to wait, or a granted one ended

private:
    void askAnswer(bool ok, const QVariant &v);
    void sendGrant(int id);

    XmlRpcClient m_link;
    Log &m_log;
    int m_askLeaseMs;
    QString m_state;
    QString m_who;
    bool m_askWanted = true;
    int m_askSupport = -1;
    int m_waiting = 0, m_granted = 0;
    int m_grantSent = 0;            // grant(id) sent, the state query has not shown it yet
    int m_grantQueued = 0;          // grant(id) waits for the request in flight
    bool m_grantAnswered = false;
    bool m_wasUp = false;
};
