#pragma once
#include "Cups.h"
#include <QtCore>
#include <QtNetwork>
#include <QtSql>
#include <QAbstractHttpServer>
#include <QHttpServerRequest>
#include <QHttpServerResponder>

namespace printis {
using Obj = QJsonObject;
using Array = QJsonArray;
using Args = QVariantList;
inline QString str(Obj o, QString k)
{
    return o.value(k).toString();
}
inline qint64 num(Obj o, QString k)
{
    return o.value(k).toInteger();
}
inline QByteArray json(Obj o)
{
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}
inline Obj parse(QByteArray b)
{
    return QJsonDocument::fromJson(b).object();
}
inline QString stamp(QDateTime when = QDateTime::currentDateTimeUtc())
{
    return when.toUTC().toString(Qt::ISODateWithMs);
}
inline QDateTime dt(QString v)
{
    return QDateTime::fromString(v, Qt::ISODateWithMs);
}
inline QTimeZone msk()
{
    return QTimeZone("Europe/Moscow");
}
inline QString local(QString v)
{
    return v.isEmpty() ? "—" : dt(v).toTimeZone(msk()).toString("dd.MM.yyyy HH:mm:ss");
}
inline QString later(qint64 sec)
{
    return stamp(QDateTime::currentDateTimeUtc().addSecs(sec));
}
inline void require(bool b, QString why)
{
    if (!b)
        throw std::runtime_error(why.toStdString());
}
inline QString digest(QByteArray bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}
inline Obj merge(Obj a, Obj b)
{
    for (auto i = b.begin(); i != b.end(); ++i)
        a[i.key()] = i.value();
    return a;
}
inline bool expired(QString time)
{
    return !time.isEmpty() && time <= stamp();
}
inline bool ipValid(QString s)
{
    auto a = QHostAddress(s);
    return a.protocol() == QAbstractSocket::IPv4Protocol && a.toString() == s && !a.isMulticast() &&
           a != QHostAddress::AnyIPv4 && a != QHostAddress::Broadcast;
}
const qint64 GB = 1024LL * 1024 * 1024;
const QString openUploads = "state IN ('waiting','uploading','uploaded','validating')";
struct Reply {
    int status = 200;
    Obj body;
};
Reply error(int status, QString code, QString reason, Obj details = {});
Reply invalid();
Reply notFound(QString);
Reply busy(QString, QString);
Reply diskError();
bool uuid(QString);
Obj uploadView(Obj);
struct Paths {
    QString data, backups, socket, verified, configError;
    Paths();
    QString db() const { return data + "/printis.db"; }
    QString dir(QString m) const { return data + (m == "simulation" ? "/simulation" : ""); }
};
struct Store {
    Paths paths;
    QSqlDatabase db;
    QString problem;
    QSqlQuery query(QString sql, Args args = {}) const;
    QList<Obj> rows(QString sql, Args args = {}) const;
    Obj one(QString sql, Args args = {}) const;
    QVariant scalar(QString sql, Args args = {}) const;
    qint64 insert(QString table, Obj data);
    void update(QString table, QString id, Obj data);
    void begin() { query("BEGIN IMMEDIATE"); }
    void commit() { query("COMMIT"); }
    void rollback() { db.rollback(); }
    void open();
    void schema(bool old);
    void validate();
    QString setting(QString k) const;
    int cfg(QString k) const { return setting(k).toInt(); }
    void set(QString k, QString v);
    QString mode() const { return setting("mode"); }
    bool paused() const { return cfg("paused"); }
    Obj allowance(qint64 pc, QDateTime time = QDateTime::currentDateTimeUtc()) const;
    QString backup(QString kind);
    void restore();
    void cleanup();
    QList<Obj> copies() const;
};
struct Transaction {
    Store &s;
    bool done = false;
    explicit Transaction(Store &s) : s(s) { s.begin(); }
    void finish()
    {
        s.commit();
        done = true;
    }
    ~Transaction()
    {
        if (!done)
            s.rollback();
    }
};
extern const QMap<QString, QString> defaults;
bool validConfig(QString key, QString value);
struct Service : QAbstractHttpServer, Store {
    QLocalServer admin;
    QTcpServer *tcp = nullptr;
    Printer device;
    bool cupsBusy = false, upgrading = false;
    QString boot;
    QHash<QString, QProcess *> workers;
    QString lastClean;
    bool handleRequest(const QHttpServerRequest &, QHttpServerResponder &) override;
    void missingHandler(const QHttpServerRequest &, QHttpServerResponder &) override {}
    void start();
    void tick();
    void recover();
    void sweep();
    void listenAdmin();
    Obj command(Obj input);
    QString describe();
    Reply api(const QHttpServerRequest &r);
    Reply read(QString path, Obj pc, QUrlQuery params);
    Reply write(QString path, Obj pc, Obj body, QString key, QByteArray bytes, QString operation);
    Reply check(Obj pc, Obj body, bool allocated = false);
    Reply accept(Obj pc, Obj body, QString file, QString hash);
    Reply reject(Obj pc, Obj body, Reply result, QString m = {});
    void saveResult(QString actor, QString key, Reply result);
    void failUpload(Obj upload, Reply result, QString state = "failed");
    void uploads();
    void validated(QString id, Obj result);
    Obj printer();
    Obj view(Obj job);
    Obj job(QString id) { return one("SELECT * FROM jobs WHERE id=?", {id}); }
    int active(qint64 id = 0);
    int position(Obj j = {});
    void event(QString id, QString oldStatus, QString status, QString reason);
    void transition(Obj j, QString status, QString reason = {}, QString code = {}, Obj fields = {});
    void closeJob(Obj j, QString status, QString reason, QString code = {}, int actual = -1,
                  bool noOutput = false, bool pending = false);
    void adjust(Obj j, qint64 total, QString reason, bool manual);
    Reply cancel(Obj j, QString reason, bool retry = false);
    void queue();
    void reconcile(Obj j, std::optional<CupsJob> current);
    void probe();
    void submit(Obj j);
    QString history(QString name, Obj args);
};
} // namespace printis
