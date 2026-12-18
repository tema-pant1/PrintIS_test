#pragma once

#include "PrintOptions.h"

#include <optional>

namespace printis {

struct Printer {
    bool available = false;
    bool duplex = false;
    bool ranges = false;
    int maxCopies = 1;
    QString fault;
    QString error;
    QString name;
    bool reachable = false;
    int state = 0;

    QString validate(const PrintOptions &options) const;
};

struct CupsJob {
    int id = 0;
    int state = 0;
    bool started = false;
    std::optional<int> sheets;
    QString name;
    QString reasons;
};

struct Submission {
    int id = 0;
    bool rejected = false;
    QString reason;
};

class Cups {
  public:
    Cups(QString queue, QString socket);

    Printer printer() const;
    Submission submitHeld(const QString &name, const QString &path, const PrintOptions &options) const;
    std::optional<CupsJob> findJob(int id) const;
    std::optional<QList<CupsJob>> findByName(const QString &name) const;
    void release(int id) const;
    void cancel(int id) const;

  private:
    QByteArray socket_;
    QByteArray resource_;
    QByteArray uri_;
};

} // namespace printis
