#pragma once

#include "PrintOptions.h"

#include <QDateTime>
#include <QJsonArray>
#include <QSqlDatabase>
#include <QSqlQuery>

namespace printis {

class Store {
public:
    explicit Store(const QString &path);
    ~Store();
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;

    QSqlQuery query(const QString &sql, const QVariantList &args = {}) const;
    void execute(const QString &sql, const QVariantList &args = {}) const;
    void initialize() const;
    QJsonObject computerByIp(const QString &ip) const;
    QJsonObject allowance(qint64 computerId, const QDateTime &accepted) const;
    QJsonObject job(const QString &id) const;
    QJsonArray history(const QString &where, const QVariantList &args = {},
                       const QString &order = "seq DESC") const;
    QString insertJob(const QJsonObject &computer, const QString &ip, const PrintOptions &options,
                      const QString &file, const QDateTime &now, const QString &reason = {},
                      int estimatedSheets = -1) const;

private:
    QString connection_;
    QSqlDatabase database_;
};

class Transaction {
public:
    enum class Mode { Read, Write };
    explicit Transaction(const Store &store, Mode mode = Mode::Write);
    ~Transaction();
    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;
    void commit();

private:
    const Store &store_;
    bool committed_ = false;
};

struct Periods {
    QString day;
    QString week;
    QDateTime dailyReset;
    QDateTime weeklyReset;
};

Periods periodsAt(const QDateTime &time);
QString timestamp(const QDateTime &time = QDateTime::currentDateTimeUtc());
QJsonObject rowObject(const QSqlQuery &query);
QJsonObject parseObject(const QByteArray &json);
QString jsonText(const QJsonObject &object);
QJsonObject publicJob(QJsonObject job);
bool activeJob(const QJsonObject &job);

}
