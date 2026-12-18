#include "Service.h"
#include <unistd.h>
namespace printis {

static Obj snapshot(Obj pc, Obj b, QString mode)
{
    Obj o{{"id", newId()},
          {"computer_id", pc.value("id")},
          {"ip", pc["ip"]},
          {"alias", pc.value("alias")},
          {"mode", mode},
          {"created_at", stamp()},
          {"status_changed_at", stamp()}};
    auto opt = PrintOptions::fromJson(b);
    if (opt.valid())
        o = merge(o, {{"file_name", opt.fileName},
                      {"pages", opt.pages},
                      {"first_page", opt.first},
                      {"last_page", opt.last},
                      {"copies", opt.copies},
                      {"duplex", int(opt.duplex)},
                      {"estimated_sheets", opt.sheets()}});
    else if (!opt.fileName.contains(QRegularExpression(R"([/\\:\x00-\x1f])")))
        o["file_name"] = opt.fileName.left(255);
    return o;
}
Reply Service::reject(Obj pc, Obj body, Reply result, QString m)
{
    auto j = snapshot(pc, body, m.isEmpty() ? mode() : m);
    insert("jobs", merge(j, {{"status", "rejected"},
                             {"finished_at", stamp()},
                             {"reason", result.body["reason"]},
                             {"error_code", result.body["code"]}}));
    event(str(j, "id"), {}, "rejected", str(result.body, "reason"));
    result.body["_rejected"] = j["id"];
    result.body["allowed"] = false;
    return result;
}
Reply Service::check(Obj pc, Obj b, bool allocated)
{
    if (paused() || upgrading)
        return error(503, "printing_paused", "Печать временно приостановлена администратором.");
    auto opt = PrintOptions::fromJson(b);
    auto size = num(b, "fileSize");
    for (QString k : {"pages", "fileName", "fileSize", "copies", "first", "last", "duplex"})
        if (!b.contains(k))
            return invalid();
    if (!opt.rangeError().isEmpty() && opt.pages > 0)
        return error(400, "invalid_range", opt.rangeError());
    if (!opt.valid() || size <= 0)
        return error(400, "invalid_options", "Проверьте имя PDF, размер, число страниц и копий.");
    if (b.contains("parentJobId")) {
        auto parent = job(str(b, "parentJobId"));
        if (num(parent, "computer_id") != num(pc, "id") || parent["mode"] != mode())
            return notFound("job");
        if (parent["accepted_at"].isNull() || num(parent, "reserved_sheets"))
            return error(409, "invalid_job_state", "Дождитесь завершения задания.");
    }
    if (mode() == "real") {
        if (setting("printer").isEmpty())
            return error(503, "printer_unavailable", "Принтер не настроен. Обратитесь к администратору.");
        if (!device.reachable)
            return error(503, "cups_unavailable",
                         "Локальная служба CUPS не отвечает. Повторите попытку позже.");
        if (!device.fault.isEmpty() || !device.available)
            return error(503, "printer_unavailable", device.fault.isEmpty() ? device.error : device.fault);
        if (auto msg = device.validate(opt); !msg.isEmpty())
            return error(422, opt.duplex && !device.duplex ? "duplex_unsupported" : "invalid_options", msg);
    }
    if (active(num(pc, "id")) >= cfg("max-jobs"))
        return error(409, "queue_limit_exceeded",
                     QString("Достигнуто максимальное количество активных заданий (%1). Дождитесь завершения "
                             "печати одного из документов.")
                         .arg(cfg("max-jobs")));
    auto l = allowance(num(pc, "id"));
    auto d = num(l, "dailyAvailable"), w = num(l, "weeklyAvailable");
    auto n = opt.sheets();
    Obj rest{{"requiredSheets", n}, {"dailyAvailable", d}, {"weeklyAvailable", w}};
    if (n > d || n > w) {
        auto result = error(409,
                            n > d && n > w ? "both_limits_exceeded"
                            : n > d        ? "daily_limit_exceeded"
                                           : "weekly_limit_exceeded",
                            quotaMessage(n, d, w));
        result.body = merge(result.body, rest);
        return result;
    }
    auto holding =
        one("SELECT sum(expected_size) total,sum(expected_size-received_size) remaining FROM uploads WHERE " +
            openUploads);
    auto used = scalar("SELECT sum(file_size) FROM jobs WHERE reserved_sheets>0").toLongLong();
    auto extra = allocated ? 0 : size;
    if (extra > cfg("storage-gb") * GB - used - num(holding, "total") ||
        extra >
            QStorageInfo(paths.data).bytesAvailable() - cfg("reserve-gb") * GB - num(holding, "remaining"))
        return diskError();
    rest["allowed"] = true;
    return {200, rest};
}
Reply Service::accept(Obj pc, Obj b, QString file, QString hash)
{
    auto result = check(pc, b, true);
    if (result.status != 200)
        return reject(pc, b, result);
    auto j = snapshot(pc, b, mode());
    auto time = QDateTime::currentDateTimeUtc();
    auto day = time.toTimeZone(msk()).date();
    auto id = str(j, "id");
    auto l = allowance(num(pc, "id"), time);
    if (num(j, "estimated_sheets") > qMin(num(l, "dailyAvailable"), num(l, "weeklyAvailable")))
        return reject(pc, b, check(pc, b, true));
    insert("jobs", merge(j, {{"status", "queued"},
                             {"file", file},
                             {"file_size", b["fileSize"]},
                             {"file_hash", hash},
                             {"parent_job_id", b.value("parentJobId")},
                             {"accepted_at", stamp(time)},
                             {"day", day.toString(Qt::ISODate)},
                             {"week", day.addDays(1 - day.dayOfWeek()).toString(Qt::ISODate)},
                             {"reserved_sheets", j["estimated_sheets"]},
                             {"queue_deadline", stamp(time.addSecs(60LL * cfg("queue-timeout")))}}));
    event(id, {}, "queued", QString("Резерв %1 листов").arg(num(j, "estimated_sheets")));
    return {201, {{"job", view(job(id))}}};
}
Reply Service::write(QString path, Obj pc, Obj body, QString key, QByteArray bytes, QString op)
{
    auto parts = path.split('/');
    auto id = parts.value(1);
    auto cid = num(pc, "id");
    if (op == "print_check" || op == "create_upload") {
        auto checkResult = check(pc, body);
        if (checkResult.status != 200 || op == "print_check")
            return checkResult;
        QString hash = str(body, "sha256").toLower();
        if (!QRegularExpression("^[a-f0-9]{64}$").match(hash).hasMatch())
            return invalid();
        bool wait = scalar("SELECT count(*) FROM uploads WHERE state IN ('waiting','uploading')").toInt() >=
                    cfg("uploads");
        auto uid = newId();
        Obj u{{"id", uid},
              {"computer_id", cid},
              {"ip", pc["ip"]},
              {"attempt_id", pc["attempt"]},
              {"file_name", body["fileName"]},
              {"file_path", paths.dir(mode()) + "/uploads/" + uid + ".part"},
              {"expected_size", body["fileSize"]},
              {"sha256", hash},
              {"options", QString::fromUtf8(json(body))},
              {"state", wait ? "waiting" : "uploading"},
              {"created_at", stamp()},
              {"last_activity", stamp()},
              {"mode", mode()},
              {"deadline", later(cfg(wait ? "upload-wait" : "upload-idle-timeout"))},
              {"next_chunk", 0},
              {"received_size", 0}};
        insert("uploads", u);
        query("UPDATE attempts SET upload_id=? WHERE id=?", {uid, num(pc, "attempt")});
        auto out = uploadView(u);
        if (wait)
            out["attemptId"] = key;
        return {wait ? 202 : 201, out};
    }
    if (op == "cancel" || op == "retry" || op == "report-no-output") {
        auto j = job(id);
        if (num(j, "computer_id") != cid || j["mode"] != mode())
            return notFound("job");
        if (op == "report-no-output" && j["status"] == "submitted") {
            if (j["user_reported_at"].isNull()) {
                update("jobs", id, {{"user_reported_at", stamp()}});
                event(id, "submitted", "submitted", "Пользователь сообщил, что листы не вышли");
            }
            return {200, {{"job", view(job(id))}}};
        }
        if (!num(j, "reserved_sheets") || op == "report-no-output" ||
            (op == "retry" && j["status"] != "fault"))
            return error(409, "invalid_job_state", "Действие недоступно. Обновите список заданий.");
        auto result = cancel(j, op == "retry" ? "Повтор по запросу пользователя" : "Отмена пользователем",
                             op == "retry");
        if (result.status == 202)
            result.body["attemptId"] = key;
        return result;
    }
    if (op == "create_job") {
        id = str(body, "uploadId");
        if (!uuid(id))
            return invalid();
    }
    auto u = one("SELECT * FROM uploads WHERE id=? AND computer_id=?", {id, cid});
    if (u.isEmpty() || u["mode"] != mode())
        return notFound("upload");
    if (u["ip"] != pc["ip"] && u["state"] != "completed") {
        auto r = error(409, "registration_changed", "Регистрация изменилась. Выберите документ заново.");
        failUpload(u, r);
        return r;
    }
    if (u["state"] == "completed") {
        if (op == "create_job")
            return {201, {{"job", view(job(str(u, "job_id")))}}};
        auto r = error(409, "invalid_job_state", "Документ уже принят.", {{"jobId", u["job_id"]}});
        r.body["jobId"] = u["job_id"];
        return r;
    }
    if (u["state"] == "failed" || u["state"] == "expired" || u["state"] == "canceled")
        return error(409, "invalid_job_state", "Сессия закрыта. Начните загрузку заново.");
    if (op == "delete_upload") {
        failUpload(u, error(409, "invalid_job_state", "Загрузка отменена."), "canceled");
        return {200, {{"state", "canceled"}}};
    }
    if (expired(str(u, "deadline")) && u["state"] != "validating") {
        auto e = error(408, "upload_timeout", "Срок загрузки истёк.");
        failUpload(u, e, "expired");
        return e;
    }
    if (op == "create_job") {
        if (u["state"] != "uploaded" && u["state"] != "validating")
            return error(409, "invalid_job_state", "Передайте все блоки документа.");
        if (u["state"] == "uploaded")
            update("uploads", id,
                   {{"state", "validating"}, {"deadline", QJsonValue()}, {"last_activity", stamp()}});
        return busy(key, "validating");
    }
    auto next = num(u, "next_chunk"), received = num(u, "received_size"), size = num(u, "expected_size");
    auto order = error(409, "invalid_chunk_order", "Проверьте номер и размер блока.", {{"nextChunk", next}});
    bool ok;
    auto n = parts[3].toLongLong(&ok);
    if (!ok || n < 0 || n > next || QString::number(n) != parts[3] || u["state"] == "waiting" ||
        bytes.isEmpty())
        return order;
    QFile f(str(u, "file_path"));
    if (n < next) {
        if (!f.open(QIODevice::ReadOnly) || !f.seek(n * chunkSize) ||
            bytes.size() != qMin(chunkSize, size - n * chunkSize) || f.read(bytes.size()) != bytes)
            return order;
    } else {
        if (u["state"] != "uploading" || bytes.size() != qMin(chunkSize, size - received))
            return order;
        if (QStorageInfo(paths.data).bytesAvailable() - bytes.size() < cfg("reserve-gb") * GB ||
            !f.open(QIODevice::ReadWrite) || f.size() < received || !f.resize(received) ||
            !f.seek(received) || f.write(bytes) != bytes.size() || !f.flush() || fdatasync(f.handle()) != 0) {
            failUpload(u, diskError());
            return diskError();
        }
        received += bytes.size();
        ++next;
        update("uploads", id,
               {{"received_size", received},
                {"next_chunk", next},
                {"state", received == size ? "uploaded" : "uploading"},
                {"last_activity", stamp()},
                {"deadline", later(cfg("upload-idle-timeout"))}});
    }
    return {200, {{"received", true}, {"nextChunk", next}, {"receivedBytes", received}}};
}
void Service::failUpload(Obj u, Reply result, QString state)
{
    auto id = str(u, "id");
    Obj publicError = result.body;
    publicError.remove("_rejected");
    update("uploads", id,
           {{"state", state}, {"last_activity", stamp()}, {"error", QString::fromUtf8(json(publicError))}});
    for (auto a : rows("SELECT * FROM attempts WHERE upload_id=? AND state='pending' AND operation IN "
                       "('create_job','create_upload')",
                       {id}))
        saveResult(str(a, "actor"), str(a, "key"), result);
    if (auto worker = workers.value(id))
        worker->kill();
}
void Service::uploads()
{
    auto list = rows("SELECT * FROM uploads WHERE " + openUploads + " ORDER BY attempt_id");
    int free = cfg("uploads") - scalar("SELECT count(*) FROM uploads WHERE state='uploading'").toInt();
    for (auto u : list) {
        auto id = str(u, "id");
        bool wait = u["state"] == "waiting";
        if (u["mode"] != mode()) {
            Transaction tx(*this);
            failUpload(
                u, error(409, "registration_changed", "Режим печати изменился. Начните отправку заново."));
            tx.finish();
            continue;
        }
        if (u["state"] != "validating") {
            if (expired(str(u, "deadline"))) {
                Transaction tx(*this);
                auto e = wait ? error(503, "server_overloaded", "Сервер перегружен. Повторите попытку позже.")
                              : error(408, "upload_timeout", "Загрузка прервана из-за отсутствия данных.");
                if (wait)
                    e = reject(one("SELECT * FROM computers WHERE id=?", {num(u, "computer_id")}),
                               parse(str(u, "options").toUtf8()), e, str(u, "mode"));
                failUpload(u, e, "expired");
                tx.finish();
            } else if (wait && free > 0) {
                Transaction tx(*this);
                --free;
                u["state"] = "uploading";
                update("uploads", id,
                       {{"state", "uploading"},
                        {"deadline", later(cfg("upload-idle-timeout"))},
                        {"last_activity", stamp()}});
                auto a = one("SELECT * FROM attempts WHERE id=?", {num(u, "attempt_id")});
                saveResult(str(a, "actor"), str(a, "key"), {201, uploadView(u)});
                tx.finish();
            }
            continue;
        }
        if (workers.contains(id) || workers.size() >= cfg("checks"))
            continue;
        auto worker = new QProcess(this);
        workers[id] = worker;
        auto done = [this, worker, id]() {
            if (workers.take(id) != worker)
                return;
            worker->deleteLater();
            auto result = parse(worker->readAllStandardOutput());
            if (worker->property("timeout").toBool())
                result = {{"code", "pdf_check_timeout"}, {"reason", "Истекло время проверки документа."}};
            try {
                validated(id, result);
            } catch (const std::exception &e) {
                qWarning() << e.what();
            }
        };
        connect(worker, &QProcess::finished, this, done);
        connect(worker, &QProcess::errorOccurred, this, [done](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart)
                done();
        });
        QTimer::singleShot(std::chrono::seconds(cfg("pdf-check-timeout")), worker, [worker] {
            worker->setProperty("timeout", true);
            worker->kill();
        });
        worker->start(QCoreApplication::applicationFilePath(),
                      {"--inspect", str(u, "file_path"), str(u, "sha256")});
    }
}
void Service::validated(QString id, Obj result)
{
    Transaction tx(*this);
    auto u = one("SELECT * FROM uploads WHERE id=? AND state='validating'", {id});
    if (u.isEmpty())
        return;
    auto pc = one("SELECT * FROM computers WHERE id=?", {num(u, "computer_id")});
    auto b = parse(str(u, "options").toUtf8());
    Reply r;
    if (!pc["deleted_at"].isNull() || pc["ip"] != u["ip"] || mode() != u["mode"])
        r = error(409, "registration_changed",
                  "Регистрация или режим печати изменились. Проверьте подключение.");
    else if (result.contains("code"))
        r = error(422, str(result, "code"), str(result, "reason"));
    else if (result.isEmpty() || num(result, "pages") != num(b, "pages"))
        r = error(422, "invalid_pdf", "Не удалось подтвердить число страниц PDF. Выберите документ заново.");
    else if (num(result, "fileSize") != num(u, "expected_size") || result["sha256"] != u["sha256"])
        r = error(422, "checksum_mismatch", "Размер или SHA-256 не совпадает. Выберите документ заново.");
    auto path = paths.dir(str(u, "mode")) + "/jobs/" + id + ".pdf";
    // Hard link preserves the acknowledged upload across a transaction rollback.
    if (r.status == 200 && ::link(QFile::encodeName(str(u, "file_path")), QFile::encodeName(path)) != 0 &&
        errno != EEXIST)
        r = diskError();
    if (r.status != 200)
        r = reject(pc, b, r, str(u, "mode"));
    else
        r = accept(pc, b, path, str(u, "sha256"));
    if (r.status == 201) {
        update(
            "uploads", id,
            {{"state", "completed"}, {"job_id", r.body["job"].toObject()["id"]}, {"last_activity", stamp()}});
        for (auto a :
             rows("SELECT * FROM attempts WHERE upload_id=? AND state='pending' AND operation='create_job'",
                  {id}))
            saveResult(str(a, "actor"), str(a, "key"), r);
    } else
        failUpload(u, r);
    tx.finish();
    if (r.status != 201)
        QFile::remove(path);
}
} // namespace printis
