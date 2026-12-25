#include "CourierLink.h"
#include "Settings.h"
#include "Log.h"

#include <QVariantMap>

CourierLink::CourierLink(const Settings &s, Log &log, QObject *parent)
    : QObject(parent),
      m_link("HF Courier", s.courierHost, s.courierPort, int(s.xmlrpcTimeoutS * 1000), s.reconnectS, log),
      m_log(log), m_askLeaseMs(s.courierAskLeaseMs) {}

void CourierLink::grant(int id) {
    if (id == 0 || m_grantSent != 0) return;
    m_grantSent = id;
    m_grantAnswered = false;
    if (m_link.busy()) m_grantQueued = id;
    else sendGrant(id);
}

void CourierLink::sendGrant(int id) {
    bool sent = m_link.call("grant", {id}, [this](bool ok, const QVariant &v) {
        // the next state query shows what HF Courier did with it
        m_grantAnswered = true;
        if (!ok || !v.toBool()) m_log("HF Courier: grant not taken (the start no longer waits)");
    }, true);
    if (!sent) m_grantSent = 0;   // not sent: the start still waits, granted again
}

void CourierLink::askAnswer(bool ok, const QVariant &v) {
    QString const state = m_state;
    int const waiting = m_waiting, granted = m_granted;
    if (ok) {
        // the struct {state, waiting, granted, who}
        QVariantMap const m = v.toMap();
        m_state = m.value("state").toString().trimmed().toUpper();
        m_waiting = m.value("waiting").toInt();
        m_granted = m.value("granted").toInt();
        m_who = m.value("who").toString();
        if (m_askSupport != 1) m_log("HF Courier: asks before it transmits");
        m_askSupport = 1;
        if (m_grantSent != 0 && m_grantAnswered) m_grantSent = 0;
    } else {
        if (v.toString().startsWith("fault")) {
            m_askSupport = 0;
            // the same shape as the fldigi / Subspace fault lines, so CAT Watch finds a
            // program that cannot ask by "has no ask / grant"
            m_log("HF Courier: this build has no ask / grant (ask_state): FAULT, it is NOT held and "
                  "transmits unchecked. HF Courier 2.0.1 or later is needed");
        } else {
            m_state.clear();   // not answering
            m_who.clear();
        }
        m_waiting = m_granted = m_grantSent = m_grantQueued = 0;
    }
    if (state != m_state || waiting != m_waiting || granted != m_granted) emit changed();
}

void CourierLink::poll() {
    if (m_wasUp && !m_link.up()) {       // HF Courier may come back as another build
        m_askSupport = -1;
        m_waiting = m_granted = m_grantSent = m_grantQueued = 0;
    }
    m_wasUp = m_link.up();
    if (m_link.busy()) return;
    if (m_grantQueued != 0) {            // a grant goes before the next query
        int id = m_grantQueued;
        m_grantQueued = 0;
        sendGrant(id);
        return;
    }
    if (m_askWanted && m_askSupport != 0) {
        bool sent = m_link.call("ask_state", {m_askLeaseMs},
                                [this](bool ok, const QVariant &v) { askAnswer(ok, v); }, true);
        if (!sent && !m_link.up()) { m_state.clear(); m_who.clear(); }
        return;
    }
    // Asking is switched off here, or this HF Courier cannot ask. There is no read-only
    // state method (ask_state is the only call and it renews the lease), so the arbiter
    // stops polling: HF Courier's lease lapses and it transmits as usual, and the arbiter
    // is blind to it (the others are not held for it). Clear any stale wait / grant.
    if (m_waiting != 0 || m_granted != 0 || m_grantSent != 0 || m_grantQueued != 0 || !m_state.isEmpty()) {
        m_waiting = m_granted = m_grantSent = m_grantQueued = 0;
        m_state.clear();
        emit changed();
    }
}
