#include "Service.h"
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/file.h>
#include <unistd.h>
namespace printis {
void Service::listenAdmin()
{
    QLocalServer::removeServer(paths.socket);
    admin.setSocketOptions(QLocalServer::UserAccessOption);
    require(admin.listen(paths.socket), admin.errorString());
    connect(&admin, &QLocalServer::newConnection, this, [this] {
        auto s = admin.nextPendingConnection();
        connect(s, &QLocalSocket::disconnected, s, &QObject::deleteLater);
        ucred cred{};
        socklen_t n = sizeof cred;
        if (getsockopt(s->socketDescriptor(), SOL_SOCKET, SO_PEERCRED, &cred, &n) ||
            (cred.uid != 0 && cred.uid != geteuid())) {
            s->abort();
            return;
        }
        QTimer::singleShot(30000, s, &QLocalSocket::disconnectFromServer);
        connect(s, &QLocalSocket::readyRead, s, [this, s] {
            if (!s->canReadLine())
                return;
            Obj out;
            try {
                out = command(parse(s->readLine()));
            } catch (const std::exception &e) {
                out = {{"error", QString::fromUtf8(e.what())}};
            }
            s->write(json(out) + '\n');
            s->disconnectFromServer();
        });
    });
}
void Service::recover()
{
    QFile f("/proc/sys/kernel/random/boot_id");
    if (f.open(QIODevice::ReadOnly))
        boot = QString::fromLatin1(f.readAll().trimmed());
    Transaction tx(*this);
    auto restored = cfg("reconcile-restore");
    if (!setting("clock-warning").isEmpty())
        set("clock-warning", "");
    for (auto u : rows("SELECT * FROM uploads WHERE " + openUploads)) {
        QFile file(str(u, "file_path"));
        if (restored || file.size() != num(u, "received_size"))
            failUpload(u, error(422, "checksum_mismatch",
                                "Невозможно продолжить загрузку. Проверьте результат у администратора."));
    }
    for (auto j : rows("SELECT * FROM jobs WHERE reserved_sheets>0")) {
        auto id = str(j, "id");
        if (restored && j["mode"] == "real") {
            if (j["stage"] == "waiting") {
                update("jobs", id,
                       {{"cups_tag", "PrintIS-" + id},
                        {"cups_queue", setting("printer")},
                        {"stage", "unknown"}});
                closeJob(job(id), "failed", "После восстановления нельзя исключить прежнюю передачу.",
                         "print_timeout", -1, false, true);
            } else
                cancel(j, "Сверка после восстановления базы.");
        } else if (j["stage"] == "legacy") {
            update("jobs", id, {{"cups_tag", "PrintIS-" + id}, {"cups_queue", setting("printer")}});
            closeJob(j, "failed", "Результат прежней передачи неизвестен.", "print_timeout", -1, false, true);
        } else if (j["mode"] == "real" && j["stage"] != "waiting" && j["boot"] != boot) {
            cancel(j, "Печать прервана перезагрузкой сервера.");
            update("jobs", id, {{"error_code", "power_loss"}});
        }
    }
    if (restored)
        set("reconcile-restore", "0");
    tx.finish();
}
void Service::sweep()
{
    for (auto m : {"real", "simulation"})
        for (QString kind : {"uploads", "jobs"}) {
            QDir dir(paths.dir(m) + "/" + kind);
            bool jobDir = kind == "jobs";
            for (auto f : dir.entryInfoList({jobDir ? "*.pdf" : "*.part"}, QDir::Files | QDir::NoSymLinks)) {
                if (!uuid(f.completeBaseName()))
                    continue;
                auto sql = jobDir ? QString("SELECT 1 FROM jobs WHERE file=? AND reserved_sheets>0")
                                  : "SELECT 1 FROM uploads WHERE file_path=? AND " + openUploads;
                if (!scalar(sql, {f.filePath()}).toBool())
                    QFile::remove(f.filePath());
            }
        }
}
void Service::tick()
{
    try {
        static int cycle = 0;
        static QElapsedTimer clock;
        static auto last = QDateTime::currentDateTimeUtc();
        auto now = QDateTime::currentDateTimeUtc();
        if (clock.isValid() && qAbs(last.msecsTo(now) - clock.elapsed()) > 60000)
            set("clock-warning",
                "Обнаружен скачок часов. Очистка приостановлена до перезапуска после проверки времени.");
        clock.start();
        last = now;
        if (!upgrading) {
            uploads();
            queue();
            if (cycle % 4 == 0)
                probe();
        }
        // Files are unlinked only after SQLite has committed the final state.
        for (auto j : rows("SELECT id,file FROM jobs WHERE file IS NOT NULL AND finished_at IS NOT NULL")) {
            auto p = str(j, "file");
            bool shared = scalar("SELECT 1 FROM jobs WHERE file=? AND reserved_sheets>0", {p}).toBool();
            if (shared || !QFileInfo::exists(p) || QFile::remove(p))
                update("jobs", str(j, "id"), {{"file", QJsonValue()}});
        }
        for (auto u : rows("SELECT id,file_path FROM uploads WHERE file_path!='' AND NOT " + openUploads)) {
            auto p = str(u, "file_path");
            if (!QFileInfo::exists(p) || QFile::remove(p)) {
                update("uploads", str(u, "id"), {{"file_path", ""}});
                query("DELETE FROM attempts WHERE upload_id=? AND operation='chunk' AND state!='pending'",
                      {str(u, "id")});
            }
        }
        if (cycle++ % 240 == 0 && !upgrading) {
            auto date = now.toTimeZone(msk()).date().toString(Qt::ISODate);
            if (lastClean != date) {
                cleanup();
                sweep();
                lastClean = date;
            }
            if (setting("last-daily") != date)
                backup("daily");
        }
    } catch (const std::exception &e) {
        qWarning() << e.what();
    }
}
void Service::start()
{
    upgrading = QFile::exists(paths.data + "/updating");
    recover();
    sweep();
    tcp = new QTcpServer(this);
    // Allow all clients to reconnect together after a service restart.
    tcp->setListenBacklogSize(512);
    tcp->setMaxPendingConnections(256);
    if (!cfg("configured") && setting("listen") == "127.0.0.1" && cfg("port") == 8080) {
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost, 8080) && probe.listen(QHostAddress::LocalHost, 0))
            set("port", QString::number(probe.serverPort()));
    }
    require(tcp->listen(QHostAddress(setting("listen")), cfg("port")),
            "Не удалось открыть порт. Выполните sudo pis setup.");
    require(bind(tcp), "Ошибка HTTP.");
    auto timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &Service::tick);
    timer->start(250);
    tick();
}
} // namespace printis
using namespace printis;
int main(int argc, char **argv)
{
    umask(0077);
    QCoreApplication app(argc, argv);
    auto args = app.arguments();
    if (args.value(1) == "--inspect") {
        auto path = args.value(2);
        QFile f(path);
        QCryptographicHash sha(QCryptographicHash::Sha256);
        Obj result;
        if (!f.open(QIODevice::ReadOnly) || !sha.addData(&f) ||
            sha.result().toHex() != args.value(3).toLatin1())
            result = {{"code", "checksum_mismatch"},
                      {"reason", "Контрольная сумма документа не совпала. Выберите PDF заново."}};
        else {
            result = inspectPdf(path, false);
            result["sha256"] = args.value(3);
        }
        QTextStream(stdout) << json(result) << Qt::endl;
        return 0;
    }
    bool offline = args.value(1) == "--offline";
    Service service;
    auto &p = service.paths;
    if (!QDir().mkpath(p.data))
        return 2;
    // The kernel releases this lock even when systemd terminates the process.
    QFile lock(p.data + "/service.lock");
    if (!lock.open(QIODevice::ReadWrite) || ::flock(lock.handle(), LOCK_EX | LOCK_NB) != 0) {
        qCritical() << "Каталог данных уже занят другим экземпляром PrintIS.";
        return 2;
    }
    try {
        for (QString m : {"real", "simulation"})
            for (QString d : {"/jobs", "/uploads"})
                require(QDir().mkpath(p.dir(m) + d), "Нет доступа к рабочему каталогу.");
        service.open();
        if (!offline)
            service.start();
    } catch (const std::exception &e) {
        service.problem = e.what();
        qCritical().noquote() << e.what();
    }
    if (offline) {
        Obj out;
        try {
            out = service.command(parse(QTextStream(stdin).readLine().toUtf8()));
        } catch (const std::exception &e) {
            out = {{"error", e.what()}};
        }
        QTextStream(stdout) << json(out) << Qt::endl;
        return out.contains("error");
    }
    try {
        service.listenAdmin();
    } catch (const std::exception &e) {
        qCritical() << e.what();
        return 1;
    }
    return app.exec();
}
