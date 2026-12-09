#include "../src/Store.h"

#include <QCoreApplication>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    struct Example {
        const char *utc;
        const char *day;
        const char *week;
        const char *dailyReset;
        const char *weeklyReset;
    };
    const Example examples[] = {
        {"2026-12-06T20:59:59Z", "2026-12-06", "2026-11-30", "2026-12-07", "2026-12-07"},
        {"2026-12-06T21:00:00Z", "2026-12-07", "2026-12-07", "2026-12-08", "2026-12-14"},
        {"2026-12-07T20:59:59Z", "2026-12-07", "2026-12-07", "2026-12-08", "2026-12-14"},
        {"2026-12-07T21:00:00Z", "2026-12-08", "2026-12-07", "2026-12-09", "2026-12-14"},
        {"2026-12-31T21:00:00Z", "2027-01-01", "2026-12-28", "2027-01-02", "2027-01-04"},
    };
    for (const auto &example : examples) {
        const auto period = printis::periodsAt(QDateTime::fromString(example.utc, Qt::ISODate));
        if (period.day != example.day || period.week != example.week
            || period.dailyReset.toString(Qt::ISODate) != QString(example.dailyReset) + "T00:00:00+03:00"
            || period.weeklyReset.toString(Qt::ISODate) != QString(example.weeklyReset) + "T00:00:00+03:00") {
            qCritical("Incorrect Moscow accounting periods for %s", example.utc);
            return 1;
        }
    }
}
