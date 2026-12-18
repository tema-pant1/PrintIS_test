#include "Service.h"
#include <QtConcurrent/QtConcurrentRun>
#include <cups/cups.h>
namespace printis {
static const QString timeoutText = "Время ожидания печати истекло. Задание отменено.";
static const QString uncertain =
    "Не удалось подтвердить результат печати. Время ожидания истекло. Возможен поздний выход листов.";
static const QString missing =
    "Не удалось выполнить печать. Файл документа отсутствует на сервере. Отправьте документ повторно.";
static const QString cupsSocket = "/run/cups/cups.sock";
Obj Service::printer()
{
    const auto currentMode = mode();
    bool sim = currentMode == "simulation";
    const auto counts = one("SELECT count(*) active, count(*) FILTER(WHERE stage='waiting') waiting "
                            "FROM jobs WHERE reserved_sheets>0 AND mode=?",
                            {currentMode});
    const auto name = sim ? QString("Имитация") : setting("printer");
    QString reason, state = "idle";
    if (!sim) {
        if (name.isEmpty())
            reason = "Принтер не настроен.";
        else if (!device.reachable)
            reason = "Нет ответа от CUPS.";
        else if (!device.fault.isEmpty())
            reason = device.fault;
        else if (!device.available)
            reason = device.error;
        if (!reason.isEmpty())
            state = reason.contains("бумагу")            ? "no_paper"
                    : reason.contains("Замятие")         ? "paper_jam"
                    : device.state == IPP_PSTATE_STOPPED ? "stopped"
                                                         : "offline";
        else if (device.state == IPP_PSTATE_PROCESSING)
            state = "processing";
    } else if (num(counts, "active") > num(counts, "waiting"))
        state = "processing";
    return {{"name", name},
            {"state", state},
            {"available", reason.isEmpty()},
            {"reason", reason.isEmpty() ? QJsonValue() : QJsonValue(reason)},
            {"queueSize", counts["waiting"]},
            {"duplexSupported", sim || device.duplex},
            {"queuePaused", !sim && device.state == IPP_PSTATE_STOPPED}};
}
void Service::event(QString id, QString oldStatus, QString status, QString reason)
{
    query("INSERT INTO job_events(job_id,old_status,new_status,reason,created_at) VALUES(?,?,?,?,?)",
          {id, oldStatus, status, reason, stamp()});
}
void Service::transition(Obj j, QString status, QString reason, QString code, Obj fields)
{
    QString id = str(j, "id");
    if (j["status"] != status || str(j, "reason") != reason || str(j, "error_code") != code) {
        fields = merge(fields, {{"status", status},
                                {"reason", reason.isEmpty() ? QJsonValue() : QJsonValue(reason)},
                                {"error_code", code.isEmpty() ? QJsonValue() : QJsonValue(code)},
                                {"status_changed_at", stamp()}});
        event(id, str(j, "status"), status, reason);
    }
    if (!fields.isEmpty())
        update("jobs", id, fields);
}
void Service::adjust(Obj j, qint64 total, QString reason, bool manual)
{
    auto id = str(j, "id");
    auto old = num(j, "charged_sheets");
    require(!j["charged_sheets"].isNull() && total >= 0 && !reason.trimmed().isEmpty(),
            "Для исправления нужен завершённый документ, число листов и причина.");
    if (!manual && num(j, "manual_override")) {
        if (j["observed_sheets"].isNull() || num(j, "observed_sheets") != total)
            event(id, str(j, "status"), str(j, "status"),
                  QString("Показание %1. Сохранена ручная правка.").arg(total));
        return;
    }
    if (total != old || (manual && !num(j, "manual_override")) ||
        (!manual && j["accounting"] == "estimated" &&
         !scalar("SELECT 1 FROM adjustments WHERE job_id=?", {id}).toBool())) {
        query("INSERT INTO adjustments(job_id,old_sheets,new_sheets,source,reason,created_at) "
              "VALUES(?,?,?,?,?,?)",
              {id, old, total, manual ? "admin" : "automatic", reason, stamp()});
        update("jobs", id, {{"charged_sheets", total}, {"manual_override", int(manual)}});
    }
}
void Service::closeJob(Obj j, QString status, QString reason, QString code, int actual, bool noOutput,
                       bool pending)
{
    auto id = str(j, "id");
    if (!num(job(id), "reserved_sheets"))
        return;
    auto total = noOutput ? 0 : actual < 0 ? num(j, "estimated_sheets") : actual;
    QString basis = noOutput ? "none" : actual < 0 ? "estimated" : "actual";
    Obj changes{{"reserved_sheets", 0},
                {"finished_at", stamp()},
                {"charged_sheets", total},
                {"original_charged_sheets", total},
                {"accounting", basis},
                {"queue_deadline", QJsonValue()},
                {"queue_remaining_ms", QJsonValue()},
                {"fault_deadline", QJsonValue()},
                {"cups_reconciliation_pending", int(pending)}};
    if (status == "submitted" || status == "printed") {
        changes["handed_off_at"] = stamp();
        changes["observe_until"] = later(cfg("observe-seconds"));
    }
    if (actual >= 0)
        changes["observed_sheets"] = actual;
    transition(j, status, reason, code, changes);
    event(id, status, status,
          QString("Резерв снят. Списано %1 (%2).")
              .arg(total)
              .arg(noOutput     ? "печать не начиналась"
                   : actual < 0 ? "расчётно"
                                : "по показаниям"));
    for (auto a : rows("SELECT * FROM attempts WHERE source_id=? AND state='pending' AND operation IN "
                       "('cancel','retry') AND http_status=202",
                       {id})) {
        Reply r{200, {{"job", view(job(id))}}};
        if (a["operation"] == "retry") {
            if (status != "canceled")
                r = error(409, "invalid_job_state", "Отмена не подтверждена. Повтор не создан.");
            else {
                auto b = view(j);
                b["fileSize"] = j["file_size"];
                b["parentJobId"] = id;
                auto pc = one("SELECT * FROM computers WHERE id=?", {num(j, "computer_id")});
                if (!QFileInfo::exists(str(j, "file")))
                    r = reject(pc, b, error(409, "invalid_job_state", missing));
                else
                    r = accept(pc, b, str(j, "file"), str(j, "file_hash"));
            }
        }
        saveResult(str(a, "actor"), str(a, "key"), r);
    }
}
Reply Service::cancel(Obj j, QString reason, bool retry)
{
    QString id = str(j, "id");
    if (!num(j, "reserved_sheets"))
        return error(409, "invalid_job_state", "Задание уже завершено.");
    if (num(j, "cancel_requested"))
        return busy({}, "cancel_requested");
    if (j["stage"] == "waiting" || j["mode"] == "simulation") {
        closeJob(j, "canceled", reason, {}, -1, true);
        if (retry) {
            auto pc = one("SELECT * FROM computers WHERE id=?", {num(j, "computer_id")});
            auto b = view(j);
            b["fileSize"] = j["file_size"];
            b["parentJobId"] = id;
            if (!QFileInfo::exists(str(j, "file")))
                return reject(pc, b, error(409, "invalid_job_state", missing));
            return accept(pc, b, str(j, "file"), str(j, "file_hash"));
        }
        return {200, {{"job", view(job(id))}}};
    }
    transition(
        j, "cancel_requested", reason, {},
        {{"cancel_requested", 1},
         {"fault_deadline", j["fault_deadline"].isNull() ? QJsonValue(later(60LL * cfg("fault-timeout")))
                                                         : j["fault_deadline"]}});
    return busy({}, "cancel_requested");
}
// Only the event-loop thread mutates SQLite. Network operations return a snapshot.
template <class Work, class Done> static void background(Service *s, Work work, Done done)
{
    using Result = decltype(work());
    auto w = new QFutureWatcher<Result>(s);
    s->cupsBusy = true;
    QObject::connect(w, &QFutureWatcher<Result>::finished, s, [s, w, done]() {
        w->deleteLater();
        s->cupsBusy = false;
        try {
            Transaction tx(*s);
            done(w->result());
            tx.finish();
        } catch (const std::exception &e) {
            qWarning() << e.what();
        }
    });
    w->setFuture(QtConcurrent::run(work));
}
void Service::submit(Obj j)
{
    auto id = str(j, "id"), queue = setting("printer"), path = str(j, "file"), tag = "PrintIS-" + id;
    auto options = PrintOptions::fromJson(view(j));
    {
        Transaction tx(*this);
        j = job(id);
        if (paused() || upgrading || !num(j, "reserved_sheets") || j["stage"] != "waiting" ||
            expired(str(j, "queue_deadline")))
            return;
        update("jobs", id,
               {{"cups_tag", tag},
                {"cups_queue", queue},
                {"stage", "sending"},
                {"boot", boot},
                {"cups_reconciliation_pending", 1}});
        event(id, "queued", "queued", "Начата передача в CUPS.");
        tx.finish();
    }
    background(
        this, [=] { return Cups(queue, cupsSocket).submitHeld(tag, path, options); },
        [=](Submission result) {
            auto j = job(id);
            if (result.id > 0) {
                update("jobs", id, {{"cups_id", result.id}, {"stage", "held"}});
                event(id, str(j, "status"), str(j, "status"), "CUPS " + QString::number(result.id));
            } else if (result.rejected)
                closeJob(j, "failed", "CUPS отклонил документ. " + result.reason, "cups_rejected", -1, true);
            else
                reconcile(j, std::nullopt);
        });
}
void Service::reconcile(Obj j, std::optional<CupsJob> current)
{
    auto id = str(j, "id");
    auto expected = num(j, "estimated_sheets");
    bool live = num(j, "reserved_sheets") > 0;
    int actual = -1;
    if (current && paths.verified == str(j, "cups_queue") && !paths.verified.isEmpty())
        actual = current->sheets.value_or(-1);
    bool terminal = current && current->state >= IPP_JSTATE_CANCELED;
    if (!live) {
        if (!terminal)
            return;
        Obj fields{{"cups_reconciliation_pending", 0}};
        if (actual >= 0) {
            adjust(j, actual, "Подтверждённое показание CUPS", false);
            fields["observed_sheets"] = actual;
        }
        if (j["status"] == "submitted" && (current->state != IPP_JSTATE_COMPLETED || actual >= expected)) {
            bool ok = actual >= expected;
            transition(j, ok ? "printed" : "failed",
                       ok ? "Выход листов подтверждён." : "CUPS подтвердил сбой.", ok ? "" : "print_failed",
                       fields);
        } else
            update("jobs", id, fields);
        return;
    }
    if (terminal) {
        if (actual >= expected)
            closeJob(j, "printed",
                     num(j, "cancel_requested") ? "Не удалось отменить задание. Печать уже завершена."
                                                : "Выход листов подтверждён.",
                     {}, actual);
        else if (current->state == IPP_JSTATE_COMPLETED)
            closeJob(j, "submitted", "Передача принтеру завершена.", {}, actual);
        else {
            bool canceled = current->state == IPP_JSTATE_CANCELED && j["error_code"] != "power_loss";
            bool unused = !current->started && j["started_at"].isNull() && actual <= 0;
            closeJob(j, canceled ? "canceled" : "failed",
                     canceled ? str(j, "reason") + " Отмена подтверждена."
                              : "CUPS сообщил о сбое. " + current->reasons,
                     canceled ? "" : "print_failed", actual, unused);
        }
        return;
    }
    bool canceling = num(j, "cancel_requested");
    if (expired(str(j, "fault_deadline"))) {
        closeJob(j, "failed", uncertain, "print_timeout", -1, false, true);
        return;
    }
    if (expired(str(j, "queue_deadline")) && !canceling &&
        (!current || current->state < IPP_JSTATE_PROCESSING)) {
        cancel(j, "Истекло время ожидания. Запрошена отмена.");
        return;
    }
    if (canceling)
        return;
    if (!current || current->state == IPP_JSTATE_STOPPED || !device.fault.isEmpty() || !device.reachable) {
        auto reason = !current                 ? "Результат передачи в CUPS неизвестен."
                      : device.fault.isEmpty() ? "Обработка остановлена. Проверьте CUPS."
                                               : device.fault;
        auto code = !current ? QString("cups_unavailable") : str(printer(), "state");
        transition(
            j, "fault", reason, code,
            {{"fault_deadline", j["fault_deadline"].isNull() ? QJsonValue(later(60LL * cfg("fault-timeout")))
                                                             : j["fault_deadline"]}});
        return;
    }
    if (current->state == IPP_JSTATE_PROCESSING || current->started) {
        QString status = actual > 0 ? "printing" : "processing";
        Obj f{{"stage", "processing"}, {"queue_deadline", QJsonValue()}, {"fault_deadline", QJsonValue()}};
        if (j["started_at"].isNull())
            f["started_at"] = stamp();
        if (j["status"] != status || actual > num(j, "observed_sheets"))
            f["last_progress_at"] = stamp();
        if (actual >= 0)
            f["observed_sheets"] = actual;
        transition(j, status, {}, {}, f);
    } else if (j["status"] == "fault")
        transition(j, "queued", "Ожидает запуска в CUPS.", {}, {{"fault_deadline", QJsonValue()}});
}
void Service::probe()
{
    auto name = setting("printer");
    if (cupsBusy || name.isEmpty() || mode() != "real")
        return;
    auto list = rows("SELECT * FROM jobs WHERE mode='real' AND (cups_reconciliation_pending=1 OR "
                     "observe_until>?) ORDER BY cups_reconciliation_pending DESC,seq",
                     {stamp()});
    struct Snapshot {
        Printer printer;
        QMap<QString, CupsJob> jobs;
        QSet<QString> absent;
    };
    background(
        this,
        [=]() {
            Snapshot s;
            s.printer = Cups(name, cupsSocket).printer();
            for (auto j : list) {
                auto tag = str(j, "cups_tag"), q = str(j, "cups_queue");
                if (q.isEmpty() && j["stage"] == "legacy")
                    q = name;
                if (q.isEmpty() || tag.isEmpty())
                    continue;
                Cups cups(q, cupsSocket);
                auto n = num(j, "cups_id");
                std::optional<CupsJob> found;
                if (n)
                    found = cups.findJob(n);
                if ((!found || found->name != tag) && num(j, "cups_reconciliation_pending")) {
                    // A missing numeric ID is inconclusive. Require a successful query
                    // of the original queue, including jobs whose ID was never saved.
                    auto matches = cups.findByName(tag);
                    if (matches && matches->isEmpty() && s.printer.reachable && q == name)
                        s.absent.insert(str(j, "id"));
                    if (matches && matches->size() == 1)
                        found = matches->front();
                }
                if (!found || found->name != tag || found->id <= 0)
                    continue;
                s.jobs[str(j, "id")] = *found;
                if (found->state >= IPP_JSTATE_CANCELED)
                    continue;
                if (num(j, "cancel_requested") || expired(str(j, "fault_deadline")) ||
                    !num(j, "reserved_sheets"))
                    cups.cancel(found->id);
                else if (n && n == found->id && found->state == IPP_JSTATE_HELD && j["stage"] == "held" &&
                         !expired(str(j, "queue_deadline")) && s.printer.available &&
                         s.printer.fault.isEmpty())
                    cups.release(n);
            }
            return s;
        },
        [=](Snapshot snap) {
            if (name != setting("printer") || mode() != "real")
                return;
            device = snap.printer;
            for (auto old : list) {
                auto id = str(old, "id");
                auto j = job(id);
                if (j.isEmpty())
                    continue;
                if (snap.absent.contains(id) && !num(j, "reserved_sheets") &&
                    num(j, "cups_reconciliation_pending")) {
                    // The slot has been released. Absence cannot tell us whether
                    // paper was consumed. Preserve the charge and never resubmit.
                    update("jobs", id, {{"cups_reconciliation_pending", 0}});
                    event(id, str(j, "status"), str(j, "status"),
                          "Сверка завершена. В очереди CUPS задания с этой меткой нет. Расход сохранён.");
                    continue;
                }
                if (!snap.jobs.contains(id)) {
                    reconcile(j, std::nullopt);
                    continue;
                }
                auto found = snap.jobs[id];
                if (num(j, "cups_id") != found.id)
                    update("jobs", id, {{"cups_id", found.id}, {"stage", "held"}});
                else if (found.state == IPP_JSTATE_PENDING && j["stage"] == "held")
                    update("jobs", id, {{"stage", "pending"}});
                reconcile(job(id), found);
            }
        });
}
void Service::queue()
{
    bool sim = mode() == "simulation";
    auto now = QDateTime::currentDateTimeUtc();
    // A waiting document behind the head only needs work on expiry, file loss
    // or a device fault. Avoid materializing the full history fields every tick.
    QList<Obj> list;
    bool head = true;
    const auto time = stamp(now);
    const bool fault = !sim && !device.fault.isEmpty();
    auto activeRows = query("SELECT id,stage,status,queue_deadline,fault_deadline,file FROM jobs "
                            "WHERE mode=? AND reserved_sheets>0 ORDER BY seq",
                            {mode()});
    while (activeRows.next()) {
        if (activeRows.value(1) == "waiting") {
            bool needsUpdate = head || (activeRows.value(2) == "fault") != fault ||
                               (!activeRows.isNull(3) && activeRows.value(3).toString() <= time) ||
                               (!activeRows.isNull(4) && activeRows.value(4).toString() <= time) ||
                               !QFileInfo::exists(activeRows.value(5).toString());
            head = false;
            if (!needsUpdate)
                continue;
        }
        list.append(job(activeRows.value(0).toString()));
    }
    activeRows.finish();
    if (list.isEmpty())
        return;
    bool occupied =
        scalar("SELECT 1 FROM jobs WHERE cups_reconciliation_pending=1 AND mode=?", {mode()}).toBool();
    Obj next;
    {
        Transaction tx(*this);
        for (auto j : list) {
            auto id = str(j, "id");
            if (j["stage"] == "waiting") {
                if (expired(str(j, "queue_deadline")))
                    closeJob(j, "canceled", timeoutText, "queue_timeout", -1, true);
                else if (!QFileInfo::exists(str(j, "file")))
                    closeJob(j, "failed", missing, "file_missing", -1, true);
                else if (expired(str(j, "fault_deadline")))
                    closeJob(j, "failed", "Неисправность не устранена. Печать не начиналась.",
                             "print_timeout", -1, true);
                else if (!sim && !device.fault.isEmpty()) {
                    if (j["status"] != "fault")
                        transition(j, "fault", device.fault, str(printer(), "state"),
                                   {{"fault_deadline", later(60LL * cfg("fault-timeout"))}});
                } else {
                    if (j["status"] == "fault")
                        transition(j, "queued", {}, {}, {{"fault_deadline", QJsonValue()}});
                    if (next.isEmpty())
                        next = j;
                }
            } else if (sim) {
                occupied = true;
                if (dt(str(j, "started_at")).msecsTo(now) >= 2500)
                    closeJob(j, "simulated", "Имитация завершена.");
            } else if (expired(str(j, "fault_deadline")))
                closeJob(j, "failed", uncertain, "print_timeout", -1, false, true);
        }
        tx.finish();
    }
    if (next.isEmpty() || occupied || paused() || upgrading)
        return;
    if (sim) {
        Transaction tx(*this);
        transition(next, "processing", "Имитация печати", {},
                   {{"stage", "processing"},
                    {"started_at", stamp()},
                    {"queue_deadline", QJsonValue()},
                    {"last_progress_at", stamp()}});
        tx.finish();
    } else if (!cupsBusy && device.available && device.fault.isEmpty())
        submit(next);
}
} // namespace printis
