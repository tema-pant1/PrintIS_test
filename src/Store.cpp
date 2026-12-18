#include "Service.h"
namespace printis {
const QMap<QString, QString> defaults = {{"listen", "127.0.0.1"},     {"port", "8080"},
                                         {"max-jobs", "3"},           {"queue-timeout", "10"},
                                         {"fault-timeout", "10"},     {"print-stall-timeout", "300"},
                                         {"observe-seconds", "60"},   {"history-retention", "1m"},
                                         {"storage-gb", "10"},        {"reserve-gb", "2"},
                                         {"uploads", "10"},           {"checks", "4"},
                                         {"upload-wait", "30"},       {"connect-timeout", "5"},
                                         {"request-timeout", "10"},   {"upload-idle-timeout", "30"},
                                         {"pdf-check-timeout", "60"}, {"backup-count", "7"},
                                         {"backup-storage-gb", "5"}};
bool validConfig(QString key, QString v)
{
    if (!defaults.contains(key))
        return false;
    if (key == "listen")
        return ipValid(v);
    if (key == "history-retention")
        return v == "forever" ||
               (QRegularExpression("^[1-9][0-9]*[dmy]$").match(v).hasMatch() && v.chopped(1).toInt() > 0);
    return v.toInt() > 0 && QString::number(v.toInt()) == v && (key != "port" || v.toInt() <= 65535);
}
Paths::Paths()
{
    data = qEnvironmentVariable("PRINTIS_HOME");
    if (!data.isEmpty()) {
        data = QFileInfo(data).absoluteFilePath();
        backups = data + "/backups";
        socket = data + "/admin.sock";
        return;
    }
    data = "/var/lib/printis";
    backups = "/var/backups/printis";
    socket = "/run/printis/admin.sock";
    QSettings conf("/etc/printis/server.conf", QSettings::IniFormat);
    QString d = conf.value("data").toString(), b = conf.value("backups").toString();
    if (!d.startsWith('/') || !b.startsWith('/') || d == "/" || b == "/" || d == b ||
        conf.status() != QSettings::NoError)
        configError = "Повреждён /etc/printis/server.conf. Восстановите пути.";
    else {
        data = d;
        backups = b;
        verified = conf.value("verifiedCounterQueue").toString();
    }
}
QSqlQuery Store::query(QString sql, Args args) const
{
    QSqlQuery q(db);
    if (!q.prepare(sql))
        throw std::runtime_error(q.lastError().text().toStdString());
    for (auto &v : args)
        q.addBindValue(v);
    if (!q.exec())
        throw std::runtime_error(q.lastError().text().toStdString());
    return q;
}
static Obj row(QSqlQuery &q, const QSqlRecord &record)
{
    Obj o;
    for (int n = 0; n < record.count(); ++n)
        o[record.fieldName(n)] = q.isNull(n) ? QJsonValue() : QJsonValue::fromVariant(q.value(n));
    return o;
}
QList<Obj> Store::rows(QString sql, Args args) const
{
    auto q = query(sql, args);
    QList<Obj> out;
    const auto record = q.record();
    while (q.next())
        out << row(q, record);
    return out;
}
Obj Store::one(QString sql, Args args) const
{
    auto q = query(sql, args);
    return q.next() ? row(q, q.record()) : Obj();
}
QVariant Store::scalar(QString sql, Args args) const
{
    auto q = query(sql, args);
    return q.next() ? q.value(0) : QVariant();
}
qint64 Store::insert(QString table, Obj data)
{
    QStringList qs;
    Args a;
    for (auto v : data) {
        qs << "?";
        a << v.toVariant();
    }
    return query("INSERT INTO " + table + "(" + data.keys().join(',') + ") VALUES(" + qs.join(',') + ")", a)
        .lastInsertId()
        .toLongLong();
}
void Store::update(QString table, QString id, Obj data)
{
    QStringList fields;
    Args a;
    for (auto it = data.begin(); it != data.end(); ++it) {
        fields << it.key() + "=?";
        a << it.value().toVariant();
    }
    query("UPDATE " + table + " SET " + fields.join(',') + " WHERE id=?", a << id);
}
QString Store::setting(QString k) const
{
    return scalar("SELECT value FROM settings WHERE key=?", {k}).toString();
}
void Store::set(QString k, QString v)
{
    query("INSERT OR REPLACE INTO settings VALUES(?,?,?,?)",
          {k, v.isNull() ? QString("") : v, v.toInt() ? "integer" : "text", stamp()});
}
void Store::schema(bool old)
{
    Transaction tx(*this);
    if (old)
        for (QString t : {"limits", "computers", "jobs", "attempts"})
            query("ALTER TABLE " + t + " RENAME TO old_" + t);
    QFile schema(":/schema.sql");
    require(schema.open(QIODevice::ReadOnly), "Нет схемы базы");
    for (auto sql : QString::fromUtf8(schema.readAll()).split(';'))
        if (!sql.trimmed().isEmpty())
            query(sql);
    query("INSERT INTO schema_version VALUES(1,?)", {stamp()});
    for (auto it = defaults.begin(); it != defaults.end(); ++it)
        set(it.key(), it.value());
    set("paused", "0");
    set("mode", "real");
    set("printer", "");
    set("created", stamp());
    if (!old)
        query("INSERT INTO limits VALUES(1,6,6,?)", {stamp()});
    else {
        query("INSERT INTO limits SELECT id,daily,weekly,? FROM old_limits", {stamp()});
        query("INSERT INTO computers SELECT id,ip,alias,daily,weekly,?,?,NULL FROM old_computers",
              {stamp(), stamp()});
        for (auto j : rows("SELECT * FROM old_jobs ORDER BY seq")) {
            auto o = parse(str(j, "options").toUtf8());
            bool rejected = j["status"] == "rejected", active = !rejected && j["finished_at"].isNull();
            if (j["status"] == "printing")
                j["status"] = "processing";
            if (j["status"] == "completed")
                j["status"] = j["cups_id"].isNull() ? "simulated" : "submitted";
            Obj n{{"mode", j["status"] == "simulated" ? "simulation" : "real"},
                  {"pages", o["pages"]},
                  {"first_page", o["first"]},
                  {"last_page", o["last"]},
                  {"copies", o["copies"]},
                  {"duplex", o["duplex"].toBool() ? 1 : 0},
                  {"created_at", j["accepted_at"]},
                  {"estimated_sheets", j["sheets"]},
                  {"reserved_sheets", active ? j["sheets"] : QJsonValue(0)},
                  {"stage", active && j["stage"] == "new" ? "waiting" : "legacy"},
                  {"status_changed_at",
                   j["status_changed_at"].isString() ? j["status_changed_at"] : j["accepted_at"]}};
            for (QString k :
                 {"seq", "id", "computer_id", "ip", "alias", "file_name", "file", "status", "reason",
                  "cups_id", "finished_at", "handed_off_at", "user_reported_at", "cancel_requested"})
                n[k] = j[k];
            if (!rejected)
                for (QString k : {"day", "week", "accepted_at"})
                    n[k] = j[k];
            if (active && j["stage"] == "simulated") {
                n["mode"] = "simulation";
                n["stage"] = "processing";
                n["started_at"] = j["stage_at"];
                set("mode", "simulation");
            }
            if (active)
                n["queue_deadline"] = stamp(dt(str(j, "accepted_at")).addSecs(600));
            if (!active && !rejected) {
                n["charged_sheets"] = j["charged"].toInteger(num(j, "sheets"));
                n["original_charged_sheets"] = n.value("charged_sheets");
                n["accounting"] = j["accounting"] == "actual" ? "actual"
                                  : num(n, "charged_sheets")  ? "estimated"
                                                              : "none";
            }
            insert("jobs", n);
            insert("job_events", {{"job_id", n["id"]},
                                  {"new_status", n["status"]},
                                  {"created_at", n["status_changed_at"]},
                                  {"reason", "Перенос истории"}});
        }
        query("INSERT INTO "
              "attempts(actor,operation,key,request_hash,state,http_status,response,created_at,finished_at) "
              "SELECT actor,operation,key,'legacy',CASE WHEN status>=400 THEN 'failed' ELSE 'completed' "
              "END,status,response,?,? FROM old_attempts",
              {stamp(), stamp()});
        for (QString t : {"jobs", "computers", "limits", "attempts"})
            query("DROP TABLE old_" + t);
    }
    tx.finish();
}
void Store::validate()
{
    auto version = scalar("SELECT max(version) FROM schema_version").toInt();
    require(version == 1, QString("Несовместимая версия схемы %1. Поддерживается 1.").arg(version));
    for (auto k : defaults.keys())
        require(validConfig(k, setting(k)), "Исправьте настройку " + k);
    require((mode() == "real" || mode() == "simulation") &&
                (setting("paused") == "0" || setting("paused") == "1") &&
                scalar("SELECT count(*) FROM limits WHERE id=1").toInt() == 1,
            "Повреждены настройки учёта.");
    require(!query("PRAGMA foreign_key_check").next(), "Нарушена целостность связей базы.");
}
void Store::open()
{
    require(paths.configError.isEmpty(), paths.configError);
    db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(paths.db());
    db.setConnectOptions("QSQLITE_BUSY_TIMEOUT=3000");
    bool fresh = !QFileInfo::exists(paths.db());
    auto flag = paths.data + "/initialized";
    bool damaged = (fresh && QFile::exists(flag)) || (!fresh && QFileInfo(paths.db()).size() == 0);
    if (!damaged) {
        require(db.open(), db.lastError().text());
        QSqlQuery check(db);
        if (!check.exec("PRAGMA integrity_check")) {
            auto code = check.lastError().nativeErrorCode().toInt() & 255;
            require(code == 11 || code == 26, check.lastError().text());
            damaged = true;
        } else
            damaged = !check.next() || check.value(0) != "ok";
    }
    if (damaged) {
        db.close();
        restore();
        fresh = false;
    }
    query("PRAGMA foreign_keys=ON");
    query("PRAGMA journal_mode=WAL");
    if (fresh)
        schema(false);
    else if (!scalar("SELECT 1 FROM sqlite_master WHERE name='schema_version'").isValid()) {
        require(
            scalar(
                "SELECT count(*) FROM pragma_table_info('jobs') WHERE name IN ('sheets','charged','options')")
                    .toInt() == 3,
            "Схема базы неизвестна. Поддерживается версия 1.");
        schema(true);
    }
    validate();
    query("CREATE INDEX IF NOT EXISTS live_jobs ON jobs(mode,seq,computer_id,stage) WHERE reserved_sheets>0");
    query("CREATE INDEX IF NOT EXISTS live_pc ON jobs(computer_id,mode,seq) WHERE reserved_sheets>0");
    query("CREATE INDEX IF NOT EXISTS waiting_list ON jobs(mode,seq) WHERE reserved_sheets>0 AND "
          "stage='waiting'");
    QFile f(flag);
    require(f.open(QIODevice::WriteOnly), f.errorString());
}
Obj Store::allowance(qint64 pc, QDateTime time) const
{
    static const auto zone = msk();
    auto d = time.toTimeZone(zone).date(), m = d.addDays(1 - d.dayOfWeek());
    const auto currentMode = mode();
    auto l = one("SELECT coalesce(c.daily,l.daily) daily,coalesce(c.weekly,l.weekly) weekly FROM computers "
                 "c,limits l WHERE c.id=?",
                 {pc});
    Obj out;
    for (QString p : {"daily", "weekly"}) {
        bool day = p == "daily";
        auto date = day ? d : m;
        auto q = one("SELECT sum(charged_sheets) used,sum(reserved_sheets) reserved FROM jobs WHERE "
                     "computer_id=? AND mode=? AND " +
                         QString(day ? "day" : "week") + "=?",
                     {pc, currentMode, date.toString(Qt::ISODate)});
        out[p + "Limit"] = l[p];
        out[p + "Used"] = num(q, "used");
        out[p + "Reserved"] = num(q, "reserved");
        out[p + "Available"] = qMax<qint64>(0, num(l, p) - num(q, "used") - num(q, "reserved"));
        auto reset = date.addDays(day ? 1 : 7).startOfDay(zone);
        out[p + "ResetsAt"] = reset.toOffsetFromUtc(reset.offsetFromUtc()).toString(Qt::ISODate);
    }
    return out;
}

static QString checksum(QString path)
{
    QFile f(path);
    QCryptographicHash sha(QCryptographicHash::Sha256);
    if (!f.open(QIODevice::ReadOnly) || !sha.addData(&f))
        return {};
    return QString::fromLatin1(sha.result().toHex());
}
static bool verified(QString file)
{
    QString id = newId();
    bool ok = false;
    {
        auto db = QSqlDatabase::addDatabase("QSQLITE", id);
        db.setConnectOptions("QSQLITE_OPEN_READONLY");
        db.setDatabaseName(file);
        if (db.open()) {
            QSqlQuery q(db);
            ok = q.exec("PRAGMA integrity_check") && q.next() && q.value(0) == "ok" &&
                 q.exec("PRAGMA foreign_key_check") && !q.next() &&
                 q.exec("SELECT max(version) FROM schema_version") && q.next() && q.value(0) == 1;
        }
    }
    QSqlDatabase::removeDatabase(id);
    return ok;
}
QList<Obj> Store::copies() const
{
    QList<Obj> result;
    for (auto f : QDir(paths.backups)
                      .entryInfoList({"*.db"}, QDir::Files | QDir::NoSymLinks, QDir::Name | QDir::Reversed)) {
        QFile meta(f.filePath() + ".json");
        Obj o;
        if (meta.open(QIODevice::ReadOnly))
            o = parse(meta.readAll());
        o["path"] = f.filePath();
        o["size"] = f.size();
        if (!o.contains("checksum"))
            o["status"] = "нет контрольной суммы";
        result << o;
    }
    return result;
}
QString Store::backup(QString kind)
{
    QString file = paths.backups + "/" + QDateTime::currentDateTimeUtc().toString("yyyyMMddHHmmsszzz") + "-" +
                   kind + ".db";
    QString tmp = file + ".part";
    try {
        require(QDir().mkpath(paths.backups), "Недоступен каталог копий.");
        QFile::remove(tmp);
        query("VACUUM INTO ?", {tmp});
        auto sha = checksum(tmp);
        auto size = QFileInfo(tmp).size();
        require(!sha.isEmpty() && verified(tmp), "Проверка копии не пройдена.");
        auto list = copies();
        qint64 total = size;
        int daily = kind == "daily";
        for (auto o : list) {
            total += num(o, "size");
            if (str(o, "path").endsWith("-daily.db"))
                daily++;
        }
        QStringList remove;
        for (auto it = list.crbegin(); it != list.crend(); ++it) {
            auto p = str(*it, "path");
            bool d = p.endsWith("-daily.db");
            if (p.endsWith("-upgrade.db") && QFile::exists(paths.data + "/updating"))
                continue;
            if (total > cfg("backup-storage-gb") * GB || (d && daily > cfg("backup-count"))) {
                remove << p;
                total -= num(*it, "size");
                daily -= d;
            }
        }
        require(total <= cfg("backup-storage-gb") * GB,
                "Не хватает места для копий. Увеличьте backup-storage-gb.");
        Obj meta{{"path", file},          {"size", size},           {"checksum", sha},
                 {"created_at", stamp()}, {"verified_at", stamp()}, {"status", "проверена"}};
        QSaveFile out(file + ".json");
        auto bytes = json(meta);
        require(out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size() && out.commit() &&
                    QFile::rename(tmp, file),
                "Не удалось сохранить копию.");
        insert("backups", meta);
        set("last-backup", stamp());
        set("backup-warning", "");
        if (kind == "daily")
            set("last-daily", QDateTime::currentDateTimeUtc().toTimeZone(msk()).date().toString(Qt::ISODate));
        for (auto p : remove)
            if (QFile::remove(p)) {
                QFile::remove(p + ".json");
                query("DELETE FROM backups WHERE path=?", {p});
            }
        return file;
    } catch (const std::exception &e) {
        QFile::remove(tmp);
        set("backup-warning", e.what());
        throw;
    }
}
void Store::restore()
{
    for (auto o : copies()) {
        auto p = str(o, "path");
        auto hash = str(o, "checksum");
        if (hash.isEmpty() || hash != checksum(p) || !verified(p))
            continue;
        auto tmp = paths.db() + ".restored";
        QFile::remove(tmp);
        require(QFile::copy(p, tmp) && checksum(tmp) == hash, "Не удалось скопировать исправную базу.");
        auto bad = paths.db() + ".bad-" + newId();
        for (QString ext : {"-wal", "-shm", ""})
            if (QFile::exists(paths.db() + ext))
                require(QFile::rename(paths.db() + ext, bad + ext),
                        "Не удалось сохранить повреждённую базу.");
        require(QFile::rename(tmp, paths.db()) && db.open(), "Ошибка восстановления.");
        query("PRAGMA foreign_keys=ON");
        validate();
        Transaction tx(*this);
        set("restored", str(o, "created_at"));
        set("lost-until", stamp());
        set("reconcile-restore", "1");
        set("last-backup", str(o, "created_at"));
        query("DELETE FROM backups");
        for (auto item : copies())
            if (item.contains("checksum"))
                insert("backups", item);
        tx.finish();
        return;
    }
    throw std::runtime_error("База повреждена. Исправных копий нет. Печать заблокирована.");
}
void Store::cleanup()
{
    auto now = QDateTime::currentDateTimeUtc().toTimeZone(msk());
    auto ret = setting("history-retention");
    int count = ret.chopped(1).toInt();
    Transaction tx(*this);
    query("DELETE FROM attempts WHERE operation='print_check' AND finished_at<?", {later(-86400)});
    query("DELETE FROM attempts WHERE operation='chunk' AND state!='pending' AND upload_id NOT IN (SELECT id "
          "FROM uploads WHERE " +
          openUploads + ")");
    if (ret != "forever" && setting("clock-warning").isEmpty()) {
        auto cutoff = ret.endsWith('d')   ? now.addDays(-count)
                      : ret.endsWith('m') ? now.addMonths(-count)
                                          : now.addYears(-count);
        auto week = now.date().addDays(1 - now.date().dayOfWeek()).toString(Qt::ISODate);
        if (cutoff.isValid()) {
            query("DELETE FROM uploads WHERE last_activity<? AND NOT " + openUploads + " AND job_id IS NULL",
                  {stamp(cutoff)});
            for (QString m : {"real", "simulation"}) {
                auto q = query(
                    R"(DELETE FROM jobs WHERE mode=? AND finished_at<? AND (week IS NULL OR week<?) AND cups_reconciliation_pending=0 AND (observe_until IS NULL OR observe_until<?)
 AND id NOT IN (SELECT parent_job_id FROM jobs WHERE parent_job_id IS NOT NULL)
 AND NOT EXISTS(SELECT 1 FROM attempts WHERE state='pending' AND (source_id=jobs.id OR job_id=jobs.id)))",
                    {m, stamp(cutoff), week, stamp()});
                if (q.numRowsAffected())
                    set("cleared-" + m, stamp(cutoff));
            }
            query(
                R"(DELETE FROM attempts WHERE finished_at<? AND job_id IS NULL AND state!='pending' AND id NOT IN (SELECT attempt_id FROM uploads)
 AND NOT EXISTS(SELECT 1 FROM jobs WHERE id=attempts.source_id))",
                {stamp(cutoff)});
        }
    }
    tx.finish();
}
} // namespace printis
