#include "../src/Service.h"
#include <cups/ipp.h>
using namespace printis;

// Drive the same reconciliation logic as the live CUPS poller with recorded
// IPP states. This test never submits, cancels or releases a real document.
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir root;
    if (!root.isValid())
        return 1;
    qputenv("PRINTIS_HOME", root.path().toUtf8());
    Service s;
    s.open();
    s.query("INSERT INTO computers(ip,created_at,updated_at) VALUES('127.0.0.1',?,?)", {stamp(), stamp()});
    auto add = [&](QString stage) {
        auto id = newId();
        auto day = QDateTime::currentDateTimeUtc().toTimeZone(msk()).date();
        s.query(R"(INSERT INTO jobs(id,computer_id,ip,created_at,status_changed_at,accepted_at,
        day,week,mode,status,estimated_sheets,reserved_sheets,stage,queue_deadline,cups_queue,cups_reconciliation_pending)
        VALUES(?,1,'127.0.0.1',?,?,?,?,?,'real','queued',4,4,?,?,'test',?))",
                {id, stamp(), stamp(), stamp(), day.toString(Qt::ISODate),
                 day.addDays(1 - day.dayOfWeek()).toString(Qt::ISODate), stage, later(600),
                 int(stage != "waiting")});
        return id;
    };
    auto observe = [&](QString id, CupsJob state) {
        Transaction tx(s);
        s.reconcile(s.job(id), state);
        tx.finish();
    };
    s.device.reachable = true;
    s.device.available = true;
    s.set("printer", "test");
    auto id = add("pending");
    CupsJob state;
    state.state = IPP_JSTATE_PENDING;
    s.device.fault = "Добавьте бумагу в принтер.";
    observe(id, state);
    auto j = s.job(id);
    require(j["status"] == "fault" && j["error_code"] == "no_paper" && num(j, "reserved_sheets") == 4,
            "Сбой до запуска не сохранил резерв");
    auto deadline = j["fault_deadline"];
    QThread::msleep(3);
    observe(id, state);
    require(s.job(id)["fault_deadline"] == deadline, "Опрос продлил срок устранения сбоя");
    s.device.fault.clear();
    state.state = IPP_JSTATE_PROCESSING;
    state.started = true;
    observe(id, state);
    require(s.job(id)["status"] == "processing" && s.job(id)["fault_deadline"].isNull(),
            "Устранение сбоя не возобновило обработку");
    s.update("jobs", id, {{"last_progress_at", later(-400)}});
    observe(id, state);
    require(s.describe().contains("прогресс не подтверждён") && !num(s.job(id), "cancel_requested"),
            "Отсутствие счётчика не должно приводить к отмене");
    state.state = IPP_JSTATE_COMPLETED;
    state.sheets = 1;
    observe(id, state);
    require(s.job(id)["status"] == "submitted" && num(s.allowance(1), "dailyUsed") == 4 &&
                num(s.allowance(1), "dailyReserved") == 0,
            "Использовано непроверенное показание");
    s.paths.verified = "test";
    state.sheets = 2;
    observe(id, state);
    observe(id, state);
    require(num(s.allowance(1), "dailyUsed") == 2 &&
                s.scalar("SELECT count(*) FROM adjustments").toInt() == 1,
            "Повтор позднего показания изменил итог дважды");
    s.adjust(s.job(id), 1, "Ручной пересчёт", true);
    state.sheets = 4;
    observe(id, state);
    require(num(s.allowance(1), "dailyUsed") == 1 && num(s.job(id), "original_charged_sheets") == 4 &&
                s.job(id)["status"] == "printed" && num(s.job(id), "observed_sheets") == 4,
            "Ручной итог или первоначальный расход утрачен");
    id = add("waiting");
    s.update("jobs", id, {{"queue_deadline", later(-60)}});
    s.queue();
    require(s.job(id)["status"] == "canceled" && num(s.job(id), "charged_sheets") == 0,
            "Просроченная очередь списала бумагу");
    id = add("processing");
    s.update("jobs", id, {{"fault_deadline", later(-1)}, {"started_at", later(-100)}});
    s.queue();
    s.queue();
    require(s.job(id)["status"] == "failed" && num(s.allowance(1), "dailyUsed") == 5 &&
                num(s.job(id), "cups_reconciliation_pending") == 1,
            "Сбой с неизвестным результатом");
    state.state = IPP_JSTATE_CANCELED;
    state.sheets = 1;
    observe(id, state);
    require(num(s.allowance(1), "dailyUsed") == 2 && num(s.job(id), "cups_reconciliation_pending") == 0,
            "Поздняя частичная печать не учтена");
    return 0;
}
