#pragma once

#include "Cups.h"
#include "Store.h"

#include <mutex>

namespace printis {

struct QueueSettings {
    QString database;
    QString spool;
    QString queue;
    QString cupsSocket;
    bool simulate = false;
    bool trustCupsSheets = false;
    bool confirmCupsOutput = false;
    int watchOutputSeconds = 60;
};

class PrintQueue {
public:
    explicit PrintQueue(QueueSettings settings);
    void run();
    Printer printer() const;
    void cleanSpool(const Store &store) const;

private:
    void process(const Store &store, const QJsonObject &job, const Printer &printer);
    void watchOutput(const Store &store);
    QString completedStatus(const CupsJob &job, int expected) const;
    void finish(const Store &store, const QString &id, const QString &status,
                const QString &reason, bool started = false, std::optional<int> actual = {}) const;
    void removeUnused(const Store &store, const QString &file) const;

    QueueSettings settings_;
    Cups cups_;
    mutable std::mutex mutex_;
    Printer printer_;
    qint64 watchedSequence_ = 0;
};

}
