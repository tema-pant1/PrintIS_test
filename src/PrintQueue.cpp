#include "PrintQueue.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QStringList>
#include <QThread>
#include <cups/ipp.h>
#include <exception>

namespace printis {
namespace {

void setStatus(const Store &store, const QString &id, const QString &status,
               const QString &reason = {}, bool started = false)
{
    store.execute(R"(UPDATE jobs SET status = ?, reason = COALESCE(?, reason),
                    status_changed_at = CASE WHEN status <> ? THEN ? ELSE status_changed_at END,
                    started = MAX(started, ?) WHERE id = ?)",
                  {status, reason, status, timestamp(), started, id});
}

bool enough(const QJsonObject &balances, int sheets)
{
    return sheets <= balances.value("dailyAvailable").toInteger()
        && sheets <= balances.value("weeklyAvailable").toInteger();
}

bool completedWithErrors(const CupsJob &job)
{
    return job.reasons.split(", ").contains("job-completed-with-errors");
}

}

PrintQueue::PrintQueue(QueueSettings settings)
    : settings_(std::move(settings)), cups_(settings_.queue, settings_.cupsSocket)
{
    if (settings_.simulate)
        printer_ = {true, true, true, 999, {}, {}, {}};
}

Printer PrintQueue::printer() const
{
    const std::lock_guard<std::mutex> lock(mutex_);
    return printer_;
}

void PrintQueue::run()
{
    try {
        Store store(settings_.database);
        while (!QThread::currentThread()->isInterruptionRequested()) {
            try {
                const auto capabilities = settings_.simulate ? printer() : cups_.printer();
                {
                    const std::lock_guard<std::mutex> lock(mutex_);
                    printer_ = capabilities;
                }
                auto result = store.query(R"(SELECT * FROM jobs
                    WHERE status IN ('queued', 'printing', 'fault')
                    ORDER BY CASE WHEN stage = 'new' AND cancel_requested THEN 0
                                  WHEN stage <> 'new' THEN 1 ELSE 2 END, seq LIMIT 1)");
                if (result.next()) {
                    const auto job = rowObject(result);
                    result.finish();
                    process(store, job, capabilities);
                }
                result.finish();
                if (capabilities.reachable && settings_.watchOutputSeconds > 0)
                    watchOutput(store);
            } catch (const std::exception &error) {
                qWarning("Queue: %s", error.what());
            }
            QThread::msleep(450);
        }
    } catch (const std::exception &error) {
        qCritical("Queue stopped: %s", error.what());
        auto *application = QCoreApplication::instance();
        QMetaObject::invokeMethod(application, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    }
}

void PrintQueue::process(const Store &store, const QJsonObject &job, const Printer &capabilities)
{
    const auto id = job.value("id").toString();
    const auto stage = job.value("stage").toString();
    const bool cancelRequested = job.value("cancel_requested").toInt() != 0;
    const auto path = QDir(settings_.spool).filePath(job.value("file").toString());
    const auto options = PrintOptions::fromJson(parseObject(job.value("options").toString().toUtf8()));

    if (cancelRequested && (stage == "new" || settings_.simulate)) {
        finish(store, id, "canceled", "Отменено пользователем.",
               job.value("started").toInt() != 0);
        return;
    }
    if (settings_.simulate) {
        if (stage == "new") {
            store.execute("UPDATE jobs SET stage = 'simulated', stage_at = ? WHERE id = ?",
                          {timestamp(), id});
            return;
        }
        const auto began = QDateTime::fromString(job.value("stage_at").toString(), Qt::ISODateWithMs);
        const auto elapsed = began.msecsTo(QDateTime::currentDateTimeUtc());
        if (elapsed >= 4500)
            finish(store, id, "simulated", {}, true);
        else if (elapsed >= 900)
            setStatus(store, id, "printing", {}, true);
        return;
    }

    const auto title = QString("PrintIS-") + id;
    if (stage == "new") {
        if (!QFile::exists(path)) {
            finish(store, id, "failed", "Рабочий PDF недоступен.");
            return;
        }
        const auto error = capabilities.validate(options);
        if (!error.isEmpty()) {
            if (capabilities.available)
                finish(store, id, "failed", error);
            else
                setStatus(store, id, "fault", error);
            return;
        }
        // Persist the dispatch intent before the first CUPS call. A held job
        // cannot print until its CUPS ID has been recorded in SQLite.
        store.execute("UPDATE jobs SET stage = 'submitting', stage_at = ? WHERE id = ?",
                      {timestamp(), id});
        const auto result = cups_.submitHeld(title, path, options);
        if (result.id)
            store.execute("UPDATE jobs SET stage = 'held', cups_id = ? WHERE id = ?", {result.id, id});
        else if (result.rejected)
            finish(store, id, "failed", "CUPS отклонил задание: " + result.reason);
        return;
    }

    if (stage == "submitting") {
        const auto matches = cups_.findByName(title);
        if (!matches || matches->size() > 1) {
            setStatus(store, id, "fault", "Не удалось однозначно сверить отправку с CUPS.");
        } else if (matches->size() == 1) {
            store.execute("UPDATE jobs SET stage = 'held', cups_id = ? WHERE id = ?",
                          {matches->first().id, id});
        } else {
            const auto sent = QDateTime::fromString(job.value("stage_at").toString(), Qt::ISODateWithMs);
            if (sent.secsTo(QDateTime::currentDateTimeUtc()) < 15)
                return;
            if (cancelRequested)
                finish(store, id, "canceled", "Задание не найдено в очереди и истории CUPS.");
            else
                store.execute("UPDATE jobs SET stage = 'new' WHERE id = ?", {id});
        }
        return;
    }

    const int cupsId = job.value("cups_id").toInt();
    const auto recorded = cups_.findJob(cupsId);
    if (!recorded || recorded->name != title) {
        setStatus(store, id, "fault", "Не удалось подтвердить состояние задания в CUPS.");
        return;
    }

    const auto state = recorded->state;
    const bool started = job.value("started").toInt() != 0 || recorded->started
        || state == IPP_JSTATE_PROCESSING || state == IPP_JSTATE_COMPLETED;
    if (state >= IPP_JSTATE_CANCELED) {
        std::optional<int> actual;
        if (settings_.trustCupsSheets && recorded->sheets && *recorded->sheets >= 0)
            actual = recorded->sheets;
        if (state == IPP_JSTATE_COMPLETED && !completedWithErrors(*recorded))
            finish(store, id, completedStatus(*recorded, job.value("sheets").toInt()), {}, started, actual);
        else if (state == IPP_JSTATE_CANCELED)
            finish(store, id, "canceled", "CUPS подтвердил отмену.", started, actual);
        else
            finish(store, id, "failed", "CUPS завершил задание: " + recorded->reasons, started, actual);
        return;
    }

    if (started && job.value("started").toInt() == 0)
        store.execute("UPDATE jobs SET started = 1 WHERE id = ?", {id});
    if (cancelRequested) {
        cups_.cancel(cupsId);
        return;
    }

    if (stage == "held" || stage == "releasing") {
        // Reissuing Release-Job for this ID is safe after a lost response.
        if (state == IPP_JSTATE_HELD) {
            store.execute("UPDATE jobs SET stage = 'releasing' WHERE id = ?", {id});
            cups_.release(cupsId);
            return;
        }
        store.execute("UPDATE jobs SET stage = 'released' WHERE id = ?", {id});
    }

    if (!capabilities.fault.isEmpty()) {
        setStatus(store, id, "fault", capabilities.fault, started);
    } else if (state == IPP_JSTATE_STOPPED || state == IPP_JSTATE_HELD) {
        const auto reasons = recorded->reasons;
        const auto message = reasons.contains("media-empty") || reasons.contains("media-needed")
            ? QString("Добавьте бумагу в принтер.")
            : "Проверьте принтер. CUPS сообщает " + reasons + ".";
        setStatus(store, id, "fault", message, started);
    } else {
        setStatus(store, id, state == IPP_JSTATE_PROCESSING ? "printing" : "queued", {}, started);
    }
}

QString PrintQueue::completedStatus(const CupsJob &job, int expected) const
{
    const auto reasons = job.reasons.split(", ");
    if (settings_.confirmCupsOutput && job.state == IPP_JSTATE_COMPLETED
        && reasons.contains("job-completed-successfully") && !reasons.contains("queued-in-device")
        && !completedWithErrors(job) && job.sheets && *job.sheets == expected)
        return "completed";
    return "submitted";
}

void PrintQueue::watchOutput(const Store &store)
{
    const auto since = timestamp(QDateTime::currentDateTimeUtc().addSecs(-settings_.watchOutputSeconds));
    auto result = store.query(R"(SELECT seq, id, cups_id, sheets FROM jobs
        WHERE status = 'submitted' AND handed_off_at >= ? AND seq > ? ORDER BY seq LIMIT 1)",
        {since, watchedSequence_});
    if (!result.next()) {
        watchedSequence_ = 0;
        return;
    }
    watchedSequence_ = result.value(0).toLongLong();
    const auto id = result.value(1).toString();
    const int cupsId = result.value(2).toInt();
    const int expected = result.value(3).toInt();
    result.finish();

    const auto job = cups_.findJob(cupsId);
    if (!job || job->name != "PrintIS-" + id)
        return;
    QString status;
    QString reason;
    if (job->state == IPP_JSTATE_ABORTED || completedWithErrors(*job)) {
        status = "failed";
        reason = "CUPS подтвердил ошибку задания. " + job->reasons;
    } else if (job->state == IPP_JSTATE_CANCELED) {
        status = "canceled";
        reason = "CUPS подтвердил отмену.";
    } else if (completedStatus(*job, expected) == "completed") {
        status = "completed";
    } else {
        return;
    }
    const bool actual = settings_.trustCupsSheets && job->sheets && *job->sheets >= 0;
    const auto finished = timestamp();
    store.execute(R"(UPDATE jobs SET status = ?, reason = COALESCE(?, reason), finished_at = ?, status_changed_at = ?,
        charged = COALESCE(?, charged), accounting = COALESCE(?, accounting)
        WHERE id = ? AND status = 'submitted')",
        {status, reason, finished, finished, actual ? QVariant(*job->sheets) : QVariant{},
         actual ? QVariant(QString("actual")) : QVariant{}, id});
}

void PrintQueue::finish(const Store &store, const QString &id, const QString &status,
                        const QString &reason, bool started, std::optional<int> actual) const
{
    Transaction transaction(store);
    const auto job = store.job(id);
    started = started || job.value("started").toInt() != 0;
    const int estimate = job.value("sheets").toInt();
    const bool factual = actual.has_value() && (started || *actual > 0);
    const int charged = factual ? *actual : started ? estimate : 0;
    const auto accounting = factual ? "actual" : started ? "estimated" : "none";
    const auto now = QDateTime::currentDateTimeUtc();
    const auto finished = timestamp(now);
    const bool handedOff = status == "submitted" || status == "completed";
    store.execute(R"(UPDATE jobs SET status = ?, reason = COALESCE(?, reason), charged = ?,
        accounting = ?, finished_at = ?, status_changed_at = ?, handed_off_at = ?,
        stage = 'finished', cancel_requested = 0 WHERE id = ?)",
                  {status, reason, charged, accounting, finished, finished,
                   handedOff ? QVariant(finished) : QVariant{}, id});

    const auto file = job.value("file").toString();
    if (!job.value("retry_key").toString().isEmpty()) {
        const auto computerId = job.value("computer_id").toInteger();
        auto result = store.query("SELECT * FROM computers WHERE id = ?", {computerId});
        result.next();
        const auto computer = rowObject(result);
        result.finish();
        const auto options = PrintOptions::fromJson(parseObject(job.value("options").toString().toUtf8()));
        QString rejection;
        const auto balances = store.allowance(computerId, now);
        if (!enough(balances, estimate)) {
            rejection = "Для повтора недостаточно листов. "
                + quotaMessage(estimate, balances.value("dailyAvailable").toInteger(),
                               balances.value("weeklyAvailable").toInteger());
        } else if (!QFile::exists(QDir(settings_.spool).filePath(file))) {
            rejection = "Рабочий PDF для повтора недоступен.";
        }
        const auto retryId = store.insertJob(computer, computer.value("ip").toString(), options,
                                             rejection.isEmpty() ? file : QString{}, now, rejection, estimate);
        store.execute("UPDATE jobs SET retry_job = ? WHERE id = ?", {retryId, id});
    }
    transaction.commit();
    removeUnused(store, file);
}

void PrintQueue::removeUnused(const Store &store, const QString &file) const
{
    if (file.isEmpty())
        return;
    auto reference = store.query(
        "SELECT 1 FROM jobs WHERE file = ? AND status IN ('queued', 'printing', 'fault') LIMIT 1",
        {file});
    if (!reference.next()) {
        QFile workingFile(QDir(settings_.spool).filePath(file));
        if (workingFile.exists() && !workingFile.remove())
            qWarning("Cannot remove %s: %s", qPrintable(workingFile.fileName()),
                     qPrintable(workingFile.errorString()));
    }
}

void PrintQueue::cleanSpool(const Store &store) const
{
    const QDir spool(settings_.spool);
    for (const auto &file : spool.entryList({"*.pdf", "*.incoming"}, QDir::Files))
        removeUnused(store, file);
}

}
