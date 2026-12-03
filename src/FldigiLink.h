#pragma once
// fldigi over its XML-RPC server. One request at a time on the link.
//
// Ask / grant (fldigi-subspace): the state query main.get_tx_ask(lease_ms) answers
// "<state> <waiting> <granted>" and each one renews fldigi's asking for lease_ms, so a
// stopped arbiter's asking ends by itself and fldigi starts as without it. While
// fldigi asks, a start waits inside fldigi (text kept) until main.tx_grant(serial).
//
// An fldigi without the method answers with a fault. Since 1.0.12 such an fldigi is
// NOT held (the receive-only hold, main.rx_only / main.rx_tx, went with the hold
// method): said once as a fault, its state still read with main.get_trx_state so the
// others wait while it transmits, asked again when fldigi reconnects.
//
// The one thing left of the receive-only hold: a marker file "fldigi_held.flag" beside
// the log, written by an arbiter before 1.0.12 that sent rx_only. One found at start-up
// means such an arbiter was killed while fldigi was receive-only; fldigi is then sent
// rx_tx until it takes it, and the marker is removed. This arbiter never writes one.
#include "XmlRpcClient.h"

struct Settings;
class Log;

class FldigiLink : public QObject {
    Q_OBJECT
public:
    FldigiLink(const Settings &s, Log &log, QObject *parent = nullptr);
    void poll();
    bool up() const { return m_link.up(); }
    // a granted start counts from the grant, before fldigi reports TX
    bool transmitting() const { return m_state == "TX" || m_granted != 0 || m_grantSent != 0; }
    QString state() const { return m_state; }   // "TX" / "RX" / "" (not answering)

    bool asks() const { return m_askSupport == 1 && m_askWanted; }
    void setAsking(bool on) { m_askWanted = on; }   // off: no more renewals, fldigi's asking lapses
    bool askWanted() const { return m_askWanted; }
    int askSupport() const { return m_askSupport; }  // -1 not known yet, 0 not in this fldigi, 1 yes
    int waiting() const { return m_grantSent ? 0 : m_waiting; }   // serial of a start that waits, 0 = none
    int granted() const { return m_granted; }
    void grant(int serial);

signals:
    void changed();   // a start began to wait, or a granted one ended

private:
    bool sendCmd(const QString &cmd, const QVariantList &args = {});
    void askAnswer(bool ok, const QVariant &v);

    XmlRpcClient m_link;
    Log &m_log;
    QString m_state;
    int m_askLeaseMs;
    bool m_askWanted = true;
    int m_askSupport = -1;
    int m_waiting = 0, m_granted = 0;
    int m_grantSent = 0;            // main.tx_grant sent, the state query has not shown it yet
    int m_grantQueued = 0;          // main.tx_grant waits for the request in flight
    bool m_grantAnswered = false;
    bool m_wasUp = false;
    QString m_marker;               // an older arbiter's "fldigi_held.flag", beside the log file
    bool m_leftover = false;        // it was found at start-up and fldigi has not taken rx_tx yet
    bool m_leftoverSaid = false;
};
