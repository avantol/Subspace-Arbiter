#include "FldigiLink.h"
#include "Settings.h"
#include "Log.h"

#include <QFile>
#include <QFileInfo>

FldigiLink::FldigiLink(const Settings &s, Log &log, QObject *parent)
    : QObject(parent),
      m_link("fldigi", s.fldigiHost, s.fldigiPort, int(s.xmlrpcTimeoutS * 1000), s.reconnectS, log),
      m_log(log), m_askLeaseMs(s.fldigiAskLeaseMs) {
    if (!log.path().isEmpty()) {
        m_marker = QFileInfo(log.path()).absolutePath() + "/fldigi_held.flag";
        m_leftover = QFileInfo::exists(m_marker);
    }
}

bool FldigiLink::sendCmd(const QString &cmd, const QVariantList &args) {
    bool sent = m_link.call(cmd, args, [this, cmd](bool ok, const QVariant &v) {
        if (cmd == "main.rx_tx") {
            // an older arbiter's leftover (see the header): gone once fldigi takes this
            if (!ok) {
                if (!m_leftoverSaid) m_log("fldigi: rx_tx not accepted; sent again until fldigi answers");
                m_leftoverSaid = true;
                return;
            }
            m_log("fldigi: restored to transmit (left receive-only by an arbiter before 1.0.12 that did not close)");
            m_leftover = false;
            QFile::remove(m_marker);
        } else if (cmd == "main.tx_grant") {
            // the next state query shows what fldigi did with it
            m_grantAnswered = true;
            if (!ok || v.toString().trimmed() != "granted")
                m_log("fldigi: grant not taken (the start no longer waits)");
        }
    }, cmd == "main.tx_grant");
    if (!sent && cmd == "main.tx_grant") m_grantSent = 0;  // not sent: the start still waits, granted again
    return sent;
}

void FldigiLink::grant(int serial) {
    if (serial == 0 || m_grantSent != 0) return;
    m_grantSent = serial;
    m_grantAnswered = false;
    if (m_link.busy()) m_grantQueued = serial;
    else sendCmd("main.tx_grant", {serial});
}

void FldigiLink::askAnswer(bool ok, const QVariant &v) {
    QString const state = m_state;
    int const waiting = m_waiting, granted = m_granted;
    if (ok) {
        // "RX 7 0": state, the serial of a start that waits, the serial of the granted one
        QStringList const f = v.toString().trimmed().toUpper().split(' ', Qt::SkipEmptyParts);
        m_state = f.value(0);
        m_waiting = f.value(1).toInt();
        m_granted = f.value(2).toInt();
        if (m_askSupport != 1) m_log("fldigi: asks before it transmits");
        m_askSupport = 1;
        if (m_grantSent != 0 && m_grantAnswered) m_grantSent = 0;
    } else {
        if (v.toString().startsWith("fault")) {
            m_askSupport = 0;
            // the line begins as it did before 1.0.12: CAT Watch finds a program that cannot
            // ask by "this fldigi has no ask / grant"
            m_log("fldigi: this fldigi has no ask / grant (main.get_tx_ask): FAULT, it is NOT held and transmits "
                  "unchecked. fldigi-subspace is needed");
        } else {
            m_state.clear();   // not answering
        }
        m_waiting = m_granted = m_grantSent = m_grantQueued = 0;
    }
    if (state != m_state || waiting != m_waiting || granted != m_granted) emit changed();
}

void FldigiLink::poll() {
    if (m_wasUp && !m_link.up()) {       // fldigi may come back as another version
        m_askSupport = -1;
        m_waiting = m_granted = m_grantSent = m_grantQueued = 0;
    }
    m_wasUp = m_link.up();
    if (m_link.busy()) return;
    if (m_grantQueued != 0) {            // a grant goes before the next query
        int serial = m_grantQueued;
        m_grantQueued = 0;
        sendCmd("main.tx_grant", {serial});
        return;
    }
    if (m_leftover && sendCmd("main.rx_tx")) return;
    if (m_askWanted && m_askSupport != 0) {
        bool sent = m_link.call("main.get_tx_ask", {m_askLeaseMs},
                                [this](bool ok, const QVariant &v) { askAnswer(ok, v); }, true);
        if (!sent && !m_link.up()) m_state.clear();
        return;
    }
    if (m_waiting != 0 || m_granted != 0 || m_grantSent != 0) {   // asking was switched off here
        m_waiting = m_granted = m_grantSent = m_grantQueued = 0;
        emit changed();
    }
    bool sent = m_link.call("main.get_trx_state", {}, [this](bool ok, const QVariant &v) {
        m_state = ok ? v.toString().trimmed().toUpper() : QString();
    });
    if (!sent && !m_link.up()) m_state.clear();
}
