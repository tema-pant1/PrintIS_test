#include "Store.h"

#include <QJsonDocument>
#include <QSqlError>
#include <QSqlRecord>
#include <QStringList>
#include <QTimeZone>
#include <stdexcept>

namespace printis {
namespace {

void require(bool ok, const QSqlError &error)
{
    if (!ok)
        throw std::runtime_error(error.text().toStdString());
}

}

Store::Store(const QString &path) : connection_(newId())
{
    database_ = QSqlDatabase::addDatabase("QSQLITE", connection_);
    database_.setConnectOptions("QSQLITE_BUSY_TIMEOUT=3000");
    database_.setDatabaseName(path);
    try {
        require(database_.open(), database_.lastError());
        execute("PRAGMA foreign_keys = ON");
    } catch (...) {
        database_ = QSqlDatabase();
        QSqlDatabase::removeDatabase(connection_);
        throw;
    }
}

Store::~Store()
{
    database_.close();
    database_ = QSqlDatabase();
    QSqlDatabase::removeDatabase(connection_);
}

QSqlQuery Store::query(const QString &sql, const QVariantList &args) const
{
    QSqlQuery result(database_);
    require(result.prepare(sql), result.lastError());
    for (const auto &arg : args)
        result.addBindValue(arg);
    require(result.exec(), result.lastError());
    return result;
}

void Store::execute(const QString &sql, const QVariantList &args) const
{
    query(sql, args).finish();
}

void Store::initialize() const
{
    execute("PRAGMA journal_mode = WAL");
    Transaction transaction(*this);
    execute(R"(CREATE TABLE IF NOT EXISTS limits (
        id INTEGER PRIMARY KEY CHECK(id = 1),
        daily INTEGER NOT NULL, weekly INTEGER NOT NULL
    ))");
    execute("INSERT OR IGNORE INTO limits VALUES (1, 0, 0)");
    execute(R"(CREATE TABLE IF NOT EXISTS computers (
        id INTEGER PRIMARY KEY, ip TEXT UNIQUE NOT NULL, alias TEXT NOT NULL DEFAULT '',
        daily INTEGER, weekly INTEGER
    ))");
    execute(R"(CREATE TABLE IF NOT EXISTS jobs (
        seq INTEGER PRIMARY KEY, id TEXT UNIQUE NOT NULL,
        computer_id INTEGER REFERENCES computers(id),
        ip TEXT NOT NULL, alias TEXT NOT NULL, file_name TEXT NOT NULL,
        options TEXT NOT NULL, file TEXT,
        accepted_at TEXT NOT NULL, finished_at TEXT, day TEXT NOT NULL, week TEXT NOT NULL,
        status TEXT NOT NULL, reason TEXT, sheets INTEGER, charged INTEGER, accounting TEXT,
        stage TEXT NOT NULL DEFAULT 'new', cups_id INTEGER, started INTEGER NOT NULL DEFAULT 0,
        cancel_requested INTEGER NOT NULL DEFAULT 0, retry_key TEXT, retry_job TEXT,
        stage_at TEXT
    ))");
    auto columns = query("PRAGMA table_info(jobs)");
    QStringList names;
    while (columns.next())
        names.append(columns.value(1).toString());
    columns.finish();
    if (!names.contains("handed_off_at")) {
        execute("ALTER TABLE jobs ADD COLUMN handed_off_at TEXT");
        execute(R"(UPDATE jobs SET status = 'submitted', handed_off_at = finished_at
                    WHERE status = 'completed' AND cups_id IS NOT NULL)");
        execute("UPDATE jobs SET status = 'simulated' WHERE status = 'completed' AND cups_id IS NULL");
    }
    if (!names.contains("user_reported_at"))
        execute("ALTER TABLE jobs ADD COLUMN user_reported_at TEXT");
    if (!names.contains("status_changed_at")) {
        execute("ALTER TABLE jobs ADD COLUMN status_changed_at TEXT");
        execute(R"(UPDATE jobs SET status_changed_at = COALESCE(finished_at, CASE
            WHEN status = 'queued' AND stage = 'new' AND reason IS NULL THEN accepted_at END))");
    }
    execute("CREATE INDEX IF NOT EXISTS jobs_day ON jobs(computer_id, day)");
    execute("CREATE INDEX IF NOT EXISTS jobs_week ON jobs(computer_id, week)");
    execute("CREATE INDEX IF NOT EXISTS jobs_status ON jobs(status, seq)");
    execute("CREATE INDEX IF NOT EXISTS jobs_recent ON jobs(computer_id, handed_off_at)");
    execute(R"(CREATE TABLE IF NOT EXISTS attempts (
        actor TEXT NOT NULL, operation TEXT NOT NULL, key TEXT NOT NULL,
        status INTEGER NOT NULL, response TEXT NOT NULL,
        PRIMARY KEY(actor, operation, key)
    ))");
    transaction.commit();
}

QJsonObject Store::computerByIp(const QString &ip) const
{
    auto result = query("SELECT * FROM computers WHERE ip = ?", {ip});
    return result.next() ? rowObject(result) : QJsonObject{};
}

Periods periodsAt(const QDateTime &time)
{
    static const QTimeZone moscow("Europe/Moscow");
    const QDate day = time.toTimeZone(moscow).date();
    const QDate monday = day.addDays(1 - day.dayOfWeek());
    return {day.toString(Qt::ISODate), monday.toString(Qt::ISODate),
            day.addDays(1).startOfDay(moscow), monday.addDays(7).startOfDay(moscow)};
}

QString timestamp(const QDateTime &time)
{
    return time.toUTC().toString(Qt::ISODateWithMs);
}

QJsonObject Store::allowance(qint64 computerId, const QDateTime &accepted) const
{
    const auto periods = periodsAt(accepted);
    auto result = query(R"(
        SELECT COALESCE(c.daily, l.daily), COALESCE(c.weekly, l.weekly),
            COALESCE(SUM(CASE WHEN j.day = ? THEN COALESCE(j.charged, j.sheets) ELSE 0 END), 0),
            COALESCE(SUM(COALESCE(j.charged, j.sheets)), 0)
        FROM computers c CROSS JOIN limits l
        LEFT JOIN jobs j ON j.computer_id = c.id AND j.week = ? AND j.status <> 'rejected'
        WHERE c.id = ?
        GROUP BY c.id
    )", {periods.day, periods.week, computerId});
    if (!result.next())
        throw std::runtime_error("Computer does not exist");
    const auto daily = result.value(0).toLongLong();
    const auto weekly = result.value(1).toLongLong();
    return {{"dailyLimit", daily}, {"weeklyLimit", weekly},
            {"dailyAvailable", qMax<qint64>(0, daily - result.value(2).toLongLong())},
            {"weeklyAvailable", qMax<qint64>(0, weekly - result.value(3).toLongLong())},
            {"dailyResetsAt", periods.dailyReset.toString(Qt::ISODate)},
            {"weeklyResetsAt", periods.weeklyReset.toString(Qt::ISODate)}};
}

QJsonObject Store::job(const QString &id) const
{
    auto result = query("SELECT * FROM jobs WHERE id = ?", {id});
    return result.next() ? rowObject(result) : QJsonObject{};
}

QJsonArray Store::history(const QString &where, const QVariantList &args, const QString &order) const
{
    auto result = query("SELECT * FROM jobs WHERE " + where + " ORDER BY " + order, args);
    QJsonArray records;
    while (result.next())
        records.append(publicJob(rowObject(result)));
    return records;
}

QString Store::insertJob(const QJsonObject &computer, const QString &ip, const PrintOptions &options,
                         const QString &file, const QDateTime &now, const QString &reason,
                         int estimatedSheets) const
{
    const QString id = newId();
    const auto periods = periodsAt(now);
    const bool rejected = !reason.isEmpty();
    const auto accepted = timestamp(now);
    const QString alias = computer.value("alias").toString("");
    const QString fileName = options.fileName.left(255);
    execute(R"(INSERT INTO jobs
        (id, computer_id, ip, alias, file_name, options, file, accepted_at, finished_at,
         day, week, status, reason, sheets, status_changed_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?))",
        {id, computer.value("id").toVariant(), ip, alias,
         fileName.isNull() ? QString("") : fileName, jsonText(options.json()),
         file.isEmpty() ? QVariant{} : QVariant(file), accepted,
         rejected ? QVariant(accepted) : QVariant{}, periods.day, periods.week,
         rejected ? "rejected" : "queued", reason,
         estimatedSheets < 0 ? QVariant{} : QVariant(estimatedSheets), accepted});
    return id;
}

Transaction::Transaction(const Store &store, Mode mode) : store_(store)
{
    store_.execute(mode == Mode::Write ? "BEGIN IMMEDIATE" : "BEGIN DEFERRED");
}

Transaction::~Transaction()
{
    if (!committed_) {
        try {
            store_.execute("ROLLBACK");
        } catch (const std::exception &error) {
            qCritical("SQLite rollback: %s", error.what());
        }
    }
}

void Transaction::commit()
{
    store_.execute("COMMIT");
    committed_ = true;
}

QJsonObject rowObject(const QSqlQuery &query)
{
    const auto record = query.record();
    QJsonObject object;
    for (int i = 0; i < record.count(); ++i)
        object.insert(record.fieldName(i), query.isNull(i) ? QJsonValue(QJsonValue::Null)
                                                           : QJsonValue::fromVariant(query.value(i)));
    return object;
}

QJsonObject parseObject(const QByteArray &json)
{
    return QJsonDocument::fromJson(json).object();
}

QString jsonText(const QJsonObject &object)
{
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

QJsonObject publicJob(QJsonObject job)
{
    for (const auto *key : {"seq", "file", "stage", "started", "retry_key", "stage_at"})
        job.remove(key);
    job["options"] = parseObject(job.value("options").toString().toUtf8());
    return job;
}

bool activeJob(const QJsonObject &job)
{
    const auto status = job.value("status").toString();
    return status == "queued" || status == "printing" || status == "fault";
}

}
