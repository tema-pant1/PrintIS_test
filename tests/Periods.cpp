#include "../src/Service.h"
using namespace printis;

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir root;
    if (!root.isValid())
        return 1;
    qputenv("PRINTIS_HOME", root.path().toUtf8());
    Store store;
    store.open();
    store.query("INSERT INTO computers(ip,created_at,updated_at) VALUES('127.0.0.1',?,?)",
                {stamp(), stamp()});
    auto before = dt("2026-12-06T20:59:59.999Z");
    auto monday = before.addMSecs(1);
    auto tuesday = monday.addDays(1);
    auto expect = [&](QDateTime time, int day, int week, QString nextDay, QString nextWeek) {
        auto o = store.allowance(1, time);
        if (num(o, "dailyAvailable") != day || num(o, "weeklyAvailable") != week ||
            str(o, "dailyResetsAt") != nextDay + "T00:00:00+03:00" ||
            str(o, "weeklyResetsAt") != nextWeek + "T00:00:00+03:00") {
            qCritical() << time << o;
            return false;
        }
        return true;
    };
    store.query(R"(INSERT INTO jobs(id,computer_id,ip,created_at,status_changed_at,accepted_at,
        day,week,mode,status,estimated_sheets,reserved_sheets)
        VALUES(?,1,'127.0.0.1',?,?,?,'2026-12-06','2026-11-30','real','queued',4,4))",
                {newId(), stamp(before), stamp(before), stamp(before)});
    if (!expect(before, 2, 2, "2026-12-07", "2026-12-07") ||
        !expect(monday, 6, 6, "2026-12-08", "2026-12-14"))
        return 1;
    store.query(R"(UPDATE jobs SET status='printed',finished_at=?,reserved_sheets=0,
        charged_sheets=3,original_charged_sheets=3,accounting='actual')",
                {stamp(monday)});
    if (!expect(before, 3, 3, "2026-12-07", "2026-12-07") ||
        !expect(monday, 6, 6, "2026-12-08", "2026-12-14"))
        return 1;
    store.query("UPDATE jobs SET day='2026-12-07',week='2026-12-07',accepted_at=?,finished_at=?",
                {stamp(monday), stamp(tuesday)});
    return !expect(tuesday, 6, 3, "2026-12-09", "2026-12-14") ||
           !expect(dt("2026-12-31T21:00:00.000Z"), 6, 6, "2027-01-02", "2027-01-04");
}
