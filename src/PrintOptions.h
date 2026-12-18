#pragma once

#include <QHostAddress>
#include <QJsonObject>
#include <QString>

namespace printis {

constexpr qint64 chunkSize = 4 * 1024 * 1024;

struct PrintOptions {
    QString fileName;
    int pages = 0;
    int first = 0;
    int last = 0;
    int copies = 1;
    bool duplex = false;

    bool valid() const;
    QString rangeError() const;
    int sheets() const;
    QJsonObject json() const;

    static PrintOptions fromJson(const QJsonObject &object);
};

QJsonObject inspectPdf(const QString &path, bool hash = true);
QString normalizedIp(const QHostAddress &address);
QString newId();
QString statusLabel(const QString &status);
QString quotaMessage(qint64 required, qint64 daily, qint64 weekly);

} // namespace printis
