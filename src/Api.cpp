#include "Service.h"
namespace printis {
using Method = QHttpServerRequest::Method;
Reply error(int status, QString code, QString reason, Obj details)
{
    return {status,
            {{"code", code},
             {"reason", reason},
             {"retryable", status >= 500 || status == 408 || code == "queue_limit_exceeded"},
             {"details", details}}};
}
Reply invalid()
{
    return error(400, "invalid_request", "Проверьте обязательные поля, заголовки и параметры запроса.");
}
Reply notFound(QString type)
{
    return error(404, type + "_not_found", "Запись не найдена. Обновите список.");
}
Reply busy(QString key, QString state)
{
    return {202, {{"attemptId", key}, {"state", state}}};
}
Reply diskError()
{
    return error(507, "storage_full",
                 "Сервер временно не может принять документ из-за нехватки свободного места. Повторите "
                 "попытку позже.");
}
bool uuid(QString s)
{
    return !QUuid(s).isNull() && QUuid(s).toString(QUuid::WithoutBraces) == s.toLower();
}
Obj uploadView(Obj u)
{
    Obj o{{"uploadId", u["id"]},
          {"state", u["state"]},
          {"chunkSize", chunkSize},
          {"nextChunk", u["next_chunk"]},
          {"receivedBytes", u["received_size"]},
          {"expectedBytes", u["expected_size"]}};
    if (u["job_id"].isString())
        o["jobId"] = u["job_id"];
    return merge(o, parse(str(u, "error").toUtf8()));
}
bool Service::handleRequest(const QHttpServerRequest &r, QHttpServerResponder &responder)
{
    Reply result;
    try {
        result = api(r);
    } catch (const std::exception &e) {
        qWarning() << e.what();
        result = error(503, "database_unavailable",
                       "Сервис печати временно недоступен. Обратитесь к администратору.");
    }
    responder.write(json(result.body), "application/json", QHttpServerResponder::StatusCode(result.status));
    return true;
}
void Service::saveResult(QString actor, QString key, Reply result)
{
    QString id = str(result.body.value("job").toObject(), "id");
    if (result.body.contains("_rejected"))
        id = result.body.take("_rejected").toString();
    bool pending = result.status == 202;
    query(R"(UPDATE attempts SET state=?,http_status=?,response=?,finished_at=?,job_id=coalesce(?,job_id)
 WHERE actor=? AND key=?)",
          {pending                ? "pending"
           : result.status >= 400 ? "failed"
                                  : "completed",
           result.status, QString::fromUtf8(json(result.body)), pending ? QString() : stamp(), id, actor,
           key});
}
Reply Service::api(const QHttpServerRequest &r)
{
    auto full = r.url().path();
    if (!full.startsWith("/api/v1/"))
        return invalid();
    auto path = full.mid(8);
    auto method = r.method();
    if (method == Method::Get && path == "health")
        return {200, {{"status", "ok"}}};
    auto ip = normalizedIp(r.remoteAddress());
    auto pc = one("SELECT * FROM computers WHERE ip=? AND deleted_at IS NULL", {ip});
    bool registered = !pc.isEmpty();
    pc["ip"] = ip;
    if (method == Method::Get && path == "info") {
        Obj info{
            {"name", "PrintIS"}, {"apiVersion", 1}, {"version", PRINTIS_VERSION}, {"registered", registered}};
        if (registered)
            info = merge(info, {{"mode", mode()},
                                {"paused", paused() || upgrading},
                                {"maxActiveJobs", cfg("max-jobs")},
                                {"chunkSize", chunkSize},
                                {"connectTimeout", cfg("connect-timeout")},
                                {"requestTimeout", cfg("request-timeout")},
                                {"uploadIdleTimeout", cfg("upload-idle-timeout")}});
        return {200, info};
    }
    Reply blocked;
    if (!registered)
        blocked = error(403, "computer_not_registered",
                        "Печать недоступна. Компьютер с IP " + ip +
                            " не зарегистрирован. Передайте этот адрес администратору.");
    else if (r.value("X-PrintIS-Version") != PRINTIS_VERSION)
        blocked = error(409, "version_mismatch", "Версия приложения не соответствует версии сервера.");
    else if (!r.value("Accept").contains("application/json") && !r.value("Accept").contains("*/*"))
        blocked = invalid();
    if (method == Method::Get)
        return blocked.status != 200 ? blocked : read(path, pc, r.query());
    auto parts = path.split('/');
    auto uid = parts.value(1);
    QString op;
    if (method == Method::Post) {
        if (path == "print-checks")
            op = "print_check";
        if (path == "uploads")
            op = "create_upload";
        if (path == "jobs")
            op = "create_job";
        if (parts.size() == 3 && parts[0] == "jobs" && uuid(uid) &&
            QStringList{"cancel", "retry", "report-no-output"}.contains(parts[2]))
            op = parts[2];
    }
    if (method == Method::Delete && parts.size() == 2 && parts[0] == "uploads" && uuid(uid))
        op = "delete_upload";
    if (method == Method::Put && parts.size() == 4 && parts[0] == "uploads" && uuid(uid) &&
        parts[2] == "chunks")
        op = "chunk";
    if (op.isEmpty())
        return blocked.status != 200 ? blocked : invalid();
    QString key = QString::fromLatin1(r.value("Idempotency-Key")).toLower();
    if (!uuid(key))
        return blocked.status != 200 ? blocked : error(400, "invalid_attempt", "Укажите UUID операции.");
    auto bytes = r.body();
    auto body = op == "chunk" ? Obj() : parse(bytes);
    auto actor = registered ? QString::number(num(pc, "id")) : "ip:" + ip;
    auto hash = digest(QByteArray::number(int(method)) + ' ' + r.url().toEncoded() + '\n' +
                       (body.isEmpty() ? bytes : json(body)));
    if (op == "create_job")
        uid = str(body, "uploadId");
    Transaction tx(*this);
    auto previous = one("SELECT * FROM attempts WHERE actor=? AND key=?", {actor, key});
    if (!previous.isEmpty()) {
        if (blocked.status != 200)
            return blocked;
        if (str(previous, "request_hash") != hash)
            return error(409, "idempotency_conflict", "Для этого ключа уже переданы другие данные.");
        if (str(previous, "mode") != mode())
            return notFound("attempt");
        auto out = parse(str(previous, "response").toUtf8());
        if (op == "chunk" && num(previous, "http_status") == 200) {
            auto u = one("SELECT * FROM uploads WHERE id=?", {uid});
            if (!u.isEmpty())
                out = merge(out, uploadView(u));
        }
        return {int(num(previous, "http_status")), out};
    }
    bool forJob = parts[0] == "jobs" && parts.size() > 1;
    auto aid = insert("attempts", {{"actor", actor},
                                   {"computer_id", pc.value("id")},
                                   {"operation", op},
                                   {"key", key},
                                   {"request_hash", hash},
                                   {"state", "pending"},
                                   {"created_at", stamp()},
                                   {"upload_id", forJob ? QString() : uid},
                                   {"source_id", forJob ? uid : QString()},
                                   {"mode", mode()}});
    pc["attempt"] = aid;
    Reply result = blocked;
    auto type = r.value("Content-Type").split(';').first().trimmed().toLower();
    if (result.status == 200) {
        if (op == "chunk" && bytes.size() > chunkSize)
            result = error(413, "chunk_too_large", "Размер блока превышает 4 МиБ.");
        else if (!bytes.isEmpty() &&
                 (op == "chunk" ? type != "application/octet-stream"
                                : type != "application/json" || !QJsonDocument::fromJson(bytes).isObject()))
            result = invalid();
        else
            result = write(path, pc, body, key, bytes, op);
    }
    if (result.status >= 400 &&
        (op == "print_check" || op == "create_upload" || (!registered && op == "create_job")))
        result = reject(pc, body, result);
    saveResult(actor, key, result);
    result.body.remove("_rejected");
    tx.finish();
    return result;
}
int Service::active(qint64 pc)
{
    if (!pc)
        return scalar("SELECT count(*) FROM jobs WHERE reserved_sheets>0 AND mode=?", {mode()}).toInt();
    return scalar("SELECT count(*) FROM jobs WHERE reserved_sheets>0 AND mode=? AND computer_id=?",
                  {mode(), pc})
        .toInt();
}
int Service::position(Obj j)
{
    if (!j.isEmpty() && (j["stage"] != "waiting" || !num(j, "reserved_sheets")))
        return 0;
    return scalar("SELECT count(*) FROM jobs WHERE mode=? AND reserved_sheets>0 AND stage='waiting' AND (?=0 "
                  "OR seq<=?)",
                  {mode(), num(j, "seq"), num(j, "seq")})
        .toInt();
}
// Keep the projection shared by job cards and lists. List polling should not
// fetch the private fields or query SQLite metadata for every column.
static const QList<QPair<QString, QString>> fields = {{"id", "id"},
                                                      {"status", "status"},
                                                      {"copies", "copies"},
                                                      {"pages", "pages"},
                                                      {"reason", "reason"},
                                                      {"accounting", "accounting"},
                                                      {"number", "seq"},
                                                      {"parentJobId", "parent_job_id"},
                                                      {"fileName", "file_name"},
                                                      {"first", "first_page"},
                                                      {"last", "last_page"},
                                                      {"sheets", "estimated_sheets"},
                                                      {"reserved", "reserved_sheets"},
                                                      {"charged", "charged_sheets"},
                                                      {"errorCode", "error_code"},
                                                      {"queueDeadline", "queue_deadline"},
                                                      {"faultDeadline", "fault_deadline"},
                                                      {"createdAt", "created_at"},
                                                      {"acceptedAt", "accepted_at"},
                                                      {"startedAt", "started_at"},
                                                      {"finishedAt", "finished_at"},
                                                      {"statusChangedAt", "status_changed_at"},
                                                      {"handedOffAt", "handed_off_at"},
                                                      {"userReportedAt", "user_reported_at"},
                                                      {"queueRemainingMs", "queue_remaining_ms"}};
static Obj card(Obj o, bool duplex, bool canceling, int pos)
{
    o["duplex"] = duplex;
    o["position"] = pos ? QJsonValue(pos) : QJsonValue();
    Array actions;
    if (num(o, "reserved") && !canceling)
        actions.append("cancel");
    if (o["status"] == "fault") {
        actions.append("wait");
        actions.append("retry");
    }
    if (o["status"] == "submitted" && o["userReportedAt"].isNull())
        actions.append("report-no-output");
    o["actions"] = actions;
    return o;
}
Obj Service::view(Obj j)
{
    Obj o;
    for (const auto &[key, column] : fields)
        o[key] = j.value(column);
    return card(o, num(j, "duplex"), num(j, "cancel_requested"), position(j));
}
static Array cards(Service &service, QString filter, Args args)
{
    static const QString select = [] {
        QStringList columns;
        for (const auto &field : fields)
            columns << "j." + field.second;
        return "SELECT " + columns.join(',') + R"(,j.duplex,j.cancel_requested,
        CASE WHEN j.stage='waiting' AND j.reserved_sheets>0 THEN
            (SELECT count(*) FROM jobs w WHERE w.mode=j.mode AND w.reserved_sheets>0
                AND w.stage='waiting' AND w.seq<=j.seq)
        ELSE 0 END FROM jobs j WHERE j.computer_id=? AND j.mode=? AND )";
    }();
    auto q = service.query(select + filter + " LIMIT ? OFFSET ?", args);
    Array result;
    while (q.next()) {
        Obj o;
        int n = 0;
        for (const auto &field : fields) {
            o[field.first] = q.isNull(n) ? QJsonValue() : QJsonValue::fromVariant(q.value(n));
            ++n;
        }
        result.append(card(o, q.value(n).toBool(), q.value(n + 1).toBool(), q.value(n + 2).toInt()));
    }
    return result;
}
Reply Service::read(QString path, Obj pc, QUrlQuery params)
{
    auto id = num(pc, "id");
    auto parts = path.split('/');
    QString uid = parts.value(1);
    if (path == "limits")
        return {200, allowance(id)};
    if (path == "printer")
        return {200, printer()};
    if (parts.size() == 2) {
        if (parts[0] == "attempts") {
            auto a = one("SELECT * FROM attempts WHERE actor=? AND key=? AND mode=?",
                         {QString::number(id), uid.toLower(), mode()});
            if (a.isEmpty())
                return notFound("attempt");
            Obj r{{"state", a["state"]},
                  {"operation", a["operation"]},
                  {"httpStatus", a["http_status"]},
                  {"jobId", a["job_id"]},
                  {"response", parse(str(a, "response").toUtf8())}};
            if (a["state"] == "failed")
                r["error"] = r.value("response");
            return {200, r};
        }
        if (parts[0] == "uploads") {
            auto u = one("SELECT * FROM uploads WHERE id=? AND computer_id=? AND mode=?", {uid, id, mode()});
            return u.isEmpty() ? notFound("upload") : Reply{200, uploadView(u)};
        }
        if (parts[0] == "jobs") {
            auto j = job(uid);
            if (num(j, "computer_id") != id || j["mode"] != mode())
                return notFound("job");
            return {200, {{"job", view(j)}}};
        }
    }
    if (path != "jobs")
        return invalid();
    bool a = params.hasQueryItem("active"), r = params.hasQueryItem("recent");
    if (a && r)
        return invalid();
    QSet<QString> seen;
    for (auto pair : params.queryItems()) {
        if (seen.contains(pair.first) ||
            !QStringList{"active", "recent", "page", "limit"}.contains(pair.first))
            return invalid();
        seen.insert(pair.first);
        if (pair.first == "active" || pair.first == "recent") {
            if (pair.second != "true")
                return invalid();
        } else if (!QRegularExpression("^[1-9][0-9]*$").match(pair.second).hasMatch())
            return invalid();
    }
    int limit = params.hasQueryItem("limit") ? params.queryItemValue("limit").toInt() : r ? 10 : 100;
    int page = params.hasQueryItem("page") ? params.queryItemValue("page").toInt() : 1;
    if (limit < 1 || limit > 100 || page < 1)
        return invalid();
    auto start = qint64(page - 1) * limit;
    int count = active(id);
    auto recent = scalar("SELECT count(*) FROM jobs WHERE mode=? AND computer_id=? AND finished_at IS NOT "
                         "NULL AND accepted_at IS NOT NULL",
                         {mode(), id})
                      .toInt();
    int total = (r ? 0 : count) + (a ? 0 : r ? recent : qMin(10, recent));
    Array ongoing, closed;
    if (start < total) {
        const auto m = mode();
        if (!r)
            ongoing = cards(*this, "reserved_sheets>0 ORDER BY seq", {id, m, limit, start});
        if (!a && ongoing.size() < limit && start + ongoing.size() < total)
            closed = cards(
                *this,
                "finished_at IS NOT NULL AND accepted_at IS NOT NULL ORDER BY finished_at DESC,seq DESC",
                {id, m, qMin<qint64>(limit, total - start) - ongoing.size(),
                 qMax<qint64>(0, start - (r ? 0 : count))});
    }
    auto p = printer();
    return {200,
            {{"jobs", ongoing},
             {"recent", closed},
             {"page", page},
             {"limit", limit},
             {"total", total},
             {"hasMore", start + limit < total},
             {"activeCount", count},
             {"queueSize", p["queueSize"]},
             {"maxActiveJobs", cfg("max-jobs")},
             {"paused", paused() || upgrading},
             {"printerWarning", p["reason"]},
             {"printer", p},
             {"limits", allowance(id)}}};
}
} // namespace printis
