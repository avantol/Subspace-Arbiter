#include "XmlRpcClient.h"
#include "Log.h"

#include <QDateTime>
#include <QNetworkRequest>
#include <QUrl>
#include <QVariantMap>
#include <QXmlStreamReader>

static double nowS() { return QDateTime::currentMSecsSinceEpoch() / 1000.0; }

// one scalar <value> child, by its type tag (bare text = string)
static QVariant coerce(const QString &type, const QString &text) {
    if (type == "i4" || type == "int") return text.trimmed().toLongLong();
    if (type == "boolean") return QVariant(text.trimmed() == "1" || text.trimmed().toLower() == "true");
    if (type == "double") return text.trimmed().toDouble();
    return text;
}

// a <struct> (the reader is on its start element) -> QVariantMap. Its members'
// values are scalars (HF Courier's ask_state: state, waiting, granted, who);
// a member that is itself a struct or array is not expected and is skipped.
static QVariant parseStruct(QXmlStreamReader &x) {
    QVariantMap m;
    QString name;
    while (!x.atEnd()) {
        x.readNext();
        if (x.isStartElement()) {
            QString n = x.name().toString();
            if (n == "name") {
                name = x.readElementText().trimmed();
            } else if (n == "value") {
                QString text, type = "string";
                while (!x.atEnd()) {   // the typed child, or bare text
                    x.readNext();
                    if (x.isStartElement()) {
                        type = x.name().toString();
                        text = x.readElementText(QXmlStreamReader::IncludeChildElements);
                        break;
                    }
                    if (x.isCharacters() && !x.isWhitespace()) text = x.text().toString();
                    if (x.isEndElement()) break;   // </value>, empty
                }
                if (!name.isEmpty()) m.insert(name, coerce(type, text));
                name.clear();
            }
        } else if (x.isEndElement() && x.name().toString() == "struct") {
            break;
        }
    }
    return m;
}

XmlRpcClient::XmlRpcClient(const QString &name, const QString &host, int port, int timeoutMs,
                           double reconnectS, Log &log, QObject *parent)
    : QObject(parent), m_name(name), m_host(host), m_port(port), m_timeoutMs(timeoutMs),
      m_reconnectS(reconnectS), m_log(log) {}

QByteArray XmlRpcClient::build(const QString &method, const QVariantList &args) {
    QByteArray b = "<?xml version=\"1.0\"?><methodCall><methodName>";
    b += method.toUtf8() + "</methodName><params>";
    for (const QVariant &a : args) {
        b += "<param><value>";
        switch (a.typeId()) {
        case QMetaType::Bool: b += QByteArray("<boolean>") + (a.toBool() ? "1" : "0") + "</boolean>"; break;
        case QMetaType::Int: case QMetaType::LongLong: case QMetaType::UInt:
            b += "<i4>" + QByteArray::number(a.toLongLong()) + "</i4>"; break;
        case QMetaType::Double: b += "<double>" + QByteArray::number(a.toDouble()) + "</double>"; break;
        default: b += "<string>" + a.toString().toHtmlEscaped().toUtf8() + "</string>"; break;
        }
        b += "</value></param>";
    }
    b += "</params></methodCall>";
    return b;
}

bool XmlRpcClient::parse(const QByteArray &xml, QVariant &value, QString &fault) {
    QXmlStreamReader x(xml);
    bool inFault = false, inValue = false;
    while (!x.atEnd()) {
        x.readNext();
        if (x.isStartElement()) {
            QString n = x.name().toString();
            if (n == "fault") inFault = true;
            else if (n == "value" && !inValue) {
                inValue = true;
                // the typed child, or bare text (= string)
                QString text;
                QString type = "string";
                while (!x.atEnd()) {
                    x.readNext();
                    if (x.isStartElement()) {
                        type = x.name().toString();
                        if (type == "struct") {        // a structured reply (HF Courier's ask_state)
                            QVariant const m = parseStruct(x);
                            if (inFault) { fault = m.toString(); return false; }
                            value = m;
                            return true;
                        }
                        text = x.readElementText(QXmlStreamReader::IncludeChildElements);
                        break;
                    }
                    if (x.isCharacters() && !x.isWhitespace()) { text = x.text().toString(); }
                    if (x.isEndElement()) break;
                }
                if (inFault) { fault = text; return false; }
                value = coerce(type, text);
                return true;
            }
        }
    }
    if (inFault) { fault = "fault"; return false; }
    value = QString();   // an empty <params/> response (fldigi's rx_only answers nothing)
    return !x.hasError();
}

bool XmlRpcClient::call(const QString &method, const QVariantList &args, Reply cb, bool faultIsAnswer) {
    if (m_inflight) return false;
    double now = nowS();
    if (!m_up && now < m_downUntil) return false;
    QNetworkRequest req(QUrl(QString("http://%1:%2/RPC2").arg(m_host).arg(m_port)));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "text/xml");
    req.setTransferTimeout(m_timeoutMs);
    m_inflight = m_nam.post(req, build(method, args));
    connect(m_inflight, &QNetworkReply::finished, this,
            [this, cb, faultIsAnswer]() { finished(m_inflight, cb, faultIsAnswer); });
    return true;
}

void XmlRpcClient::finished(QNetworkReply *r, Reply cb, bool faultIsAnswer) {
    m_inflight = nullptr;
    r->deleteLater();
    QVariant value;
    QString fault;
    bool netOk = r->error() == QNetworkReply::NoError;
    QByteArray body = netOk ? r->readAll() : QByteArray();
    bool ok = netOk && parse(body, value, fault);
    if (!ok && netOk && faultIsAnswer && body.contains("<fault>")) {
        if (cb) cb(false, QVariant(QStringLiteral("fault: ") + fault));
        return;
    }
    if (ok) {
        if (!m_up) {
            m_up = true;
            m_log(QString("%1: connected on %2:%3").arg(m_name, m_host).arg(m_port));
        }
    } else {
        QString why = r->error() != QNetworkReply::NoError ? r->errorString() : ("fault " + fault);
        if (m_up) m_log(QString("%1: not answering (%2)").arg(m_name, why.left(80)));
        m_up = false;
        m_downUntil = nowS() + m_reconnectS;
    }
    if (cb) cb(ok, value);
}
