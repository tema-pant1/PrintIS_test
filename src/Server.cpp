#include "PrintQueue.h"
#include "Store.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QHttpServer>
#include <QHttpServerConfiguration>
#include <QLockFile>
#include <QRegularExpression>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QTemporaryFile>
#include <QThread>
#include <memory>
#include <stdexcept>
#include <sys/stat.h>

namespace printis {
namespace {

using Method = QHttpServerRequest::Method;
using HttpStatus = QHttpServerResponse::StatusCode;

struct Reply {
    int status;
    QJsonObject body;
};

Reply error(int status, const QString &reason, const QString &code = {})
{
    return {status, {{"reason", reason}, {"code", code}}};
}

Reply unregistered(const QString &ip)
{
    auto reply = error(403, QString("Компьютер с IP %1 не зарегистрирован. "
                                   "Передайте этот адрес администратору.").arg(ip), "unregistered");
    reply.body["ip"] = ip;
    return reply;
}

QHttpServerResponse response(const Reply &reply)
{
    return QHttpServerResponse(reply.body, static_cast<HttpStatus>(reply.status));
}

bool validKey(const QString &key)
{
    static const QRegularExpression pattern("^[A-Za-z0-9._-]{1,100}$");
    return pattern.match(key).hasMatch();
}

template<class Handler>
QHttpServerResponse guarded(Handler &&handler)
{
    try {
        return response(handler());
    } catch (const std::exception &exception) {
        qWarning("API: %s", exception.what());
        return response(error(500, "Ошибка сервера. Повторите запрос позже.", "server_error"));
    }
}

class Api {
public:
    Api(Store &store, PrintQueue &queue, QString spool, int watchOutputSeconds)
        : store_(store), queue_(queue), spool_(std::move(spool)), watchOutputSeconds_(watchOutputSeconds)
    {
        server_.route("/api/v1/health", Method::Get, [] {
            return QHttpServerResponse(QJsonObject{{"status", "ok"}});
        });
        server_.route("/api/v1/print-checks", Method::Post, [this](const QHttpServerRequest &request) {
            return guarded([&] { return submit(request, false); });
        });
        server_.route("/api/v1/jobs", Method::Post, [this](const QHttpServerRequest &request) {
            return guarded([&] { return submit(request, true); });
        });
        server_.route("/api/v1/jobs", Method::Get, [this](const QHttpServerRequest &request) {
            return guarded([&] { return list(request); });
        });
        server_.route("/api/v1/jobs/<arg>", Method::Get,
                      [this](const QString &id, const QHttpServerRequest &request) {
            return guarded([&] { return get(request, id); });
        });
        server_.route("/api/v1/jobs/<arg>/cancel", Method::Post,
                      [this](const QString &id, const QHttpServerRequest &request) {
            return guarded([&] { return action(request, id, false); });
        });
        server_.route("/api/v1/jobs/<arg>/retry", Method::Post,
                      [this](const QString &id, const QHttpServerRequest &request) {
            return guarded([&] { return action(request, id, true); });
        });
        server_.route("/api/v1/jobs/<arg>/report-no-output", Method::Post,
                      [this](const QString &id, const QHttpServerRequest &request) {
            return guarded([&] { return reportNoOutput(request, id); });
        });
    }

    bool bind(QTcpServer *listener)
    {
        QHttpServerConfiguration configuration;
        configuration.setRateLimitPerSecond(20);
        configuration.setKeepAliveTimeout(std::chrono::seconds(10));
        server_.setConfiguration(configuration);
        return server_.bind(listener);
    }

private:
    Reply submit(const QHttpServerRequest &request, bool upload);
    Reply list(const QHttpServerRequest &request) const;
    Reply get(const QHttpServerRequest &request, const QString &id) const;
    Reply action(const QHttpServerRequest &request, const QString &id, bool retry);
    Reply reportNoOutput(const QHttpServerRequest &request, const QString &id);
    std::optional<Reply> attempt(const QString &actor, const QString &operation, const QString &key) const;
    void saveAttempt(const QString &actor, const QString &operation, const QString &key, const Reply &reply);

    Store &store_;
    PrintQueue &queue_;
    QString spool_;
    int watchOutputSeconds_;
    QHttpServer server_;
};

std::optional<Reply> Api::attempt(const QString &actor, const QString &operation, const QString &key) const
{
    auto result = store_.query("SELECT status, response FROM attempts WHERE actor=? AND operation=? AND key=?",
                               {actor, operation, key});
    if (result.next())
        return Reply{result.value(0).toInt(), parseObject(result.value(1).toByteArray())};
    return std::nullopt;
}

void Api::saveAttempt(const QString &actor, const QString &operation, const QString &key, const Reply &reply)
{
    store_.execute("INSERT INTO attempts VALUES (?, ?, ?, ?, ?)",
                   {actor, operation, key, reply.status, jsonText(reply.body)});
}

Reply Api::submit(const QHttpServerRequest &request, bool upload)
{
    const auto ip = normalizedIp(request.remoteAddress());
    const auto computer = store_.computerByIp(ip);
    const auto computerId = computer.value("id").toInteger();
    const QString actor = computerId ? QString::number(computerId) : "ip:" + ip;
    const QString operation = upload ? "upload" : "check";
    const auto key = QString::fromLatin1(request.value("Idempotency-Key"));
    if (!validKey(key))
        return error(400, "Укажите корректный Idempotency-Key.", "invalid_attempt");
    if (const auto previous = attempt(actor, operation, key))
        return *previous;

    QJsonObject metadata;
    const QByteArray body = request.body();
    if (upload) {
        const auto header = request.value("X-PrintIS-Options");
        if (header.size() <= 4096) {
            const auto decoded = QByteArray::fromBase64Encoding(header,
                QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
            if (decoded)
                metadata = parseObject(decoded.decoded);
        }
    } else if (body.size() <= 4096) {
        metadata = parseObject(body);
    }

    auto options = PrintOptions::fromJson(metadata);
    Reply result{200, {}};
    int estimate = options.valid() ? options.sheets() : -1;
    QTemporaryFile temporary(QDir(spool_).filePath("upload-XXXXXX.incoming"));
    if (computer.isEmpty()) {
        result = unregistered(ip);
    } else if (!options.valid()) {
        const auto range = options.pages > 0 ? options.rangeError() : QString{};
        result = range.isEmpty()
            ? error(400, "Проверьте имя PDF, число копий и режим печати.", "invalid_options")
            : error(400, range, "invalid_range");
    } else if (upload) {
        if (body.isEmpty() || body.size() > maxPdfBytes) {
            result = error(413, "Размер PDF должен быть от 1 байта до 20 МиБ.", "pdf_size");
        } else {
            if (!temporary.open() || temporary.write(body) != body.size() || !temporary.flush())
                throw std::runtime_error("Cannot save working PDF");
            temporary.close();
            options.pages = pdfPageCount(temporary.fileName());
            if (options.pages == 0) {
                result = error(422, "PDF не удалось открыть. Выберите другой файл.", "invalid_pdf");
            } else if (const auto range = options.rangeError(); !range.isEmpty()) {
                result = error(422, range, "invalid_range");
            } else if (!options.valid()) {
                result = error(422, "В PDF слишком много страниц. Выберите файл до 100 000 страниц.", "invalid_pdf");
            } else {
                estimate = options.sheets();
            }
        }
    }
    if (result.status == 200) {
        const auto printer = queue_.printer();
        const auto reason = printer.validate(options);
        if (!reason.isEmpty())
            result = error(printer.available ? 422 : 503, reason,
                           printer.available ? "unsupported_options" : "printer_unavailable");
    }

    Transaction transaction(store_);
    const auto current = store_.computerByIp(ip);
    if (current.value("id").toInteger() != computerId)
        return error(409, "Регистрация изменилась. Отправьте новый запрос.", "registration_changed");

    const auto now = QDateTime::currentDateTimeUtc();
    if (result.status == 200) {
        result.body = store_.allowance(computerId, now);
        result.body["required"] = estimate;
        if (estimate > result.body.value("dailyAvailable").toInteger()
            || estimate > result.body.value("weeklyAvailable").toInteger()) {
            result.status = 409;
            result.body["code"] = "limit";
            result.body["reason"] = "Недостаточно листов по одному или обоим лимитам.";
        }
    }

    bool keepFile = false;
    if (result.status != 200) {
        const auto rejected = store_.insertJob(current, ip, options, {}, now,
                                               result.body.value("reason").toString(), estimate);
        result.body["attemptId"] = rejected;
    } else if (upload) {
        const auto file = newId() + ".pdf";
        if (!temporary.rename(QDir(spool_).filePath(file)))
            throw std::runtime_error("Cannot move PDF to spool");
        const auto id = store_.insertJob(current, ip, options, file, now, {}, estimate);
        result = {201, {{"job", publicJob(store_.job(id))}}};
        keepFile = true;
    } else {
        result.body["allowed"] = true;
    }
    saveAttempt(actor, operation, key, result);
    transaction.commit();
    if (keepFile)
        temporary.setAutoRemove(false);
    return result;
}

Reply Api::list(const QHttpServerRequest &request) const
{
    Transaction transaction(store_, Transaction::Mode::Read);
    const auto ip = normalizedIp(request.remoteAddress());
    const auto current = store_.computerByIp(ip);
    if (current.isEmpty())
        return unregistered(ip);
    const auto computerId = current.value("id").toInteger();
    const auto now = QDateTime::currentDateTimeUtc();
    const auto limits = store_.allowance(computerId, now);
    const auto jobs = store_.history("computer_id = ? AND status IN ('queued', 'printing', 'fault')",
                                     {computerId}, "seq ASC");
    const auto recent = store_.history(R"(computer_id = ? AND (handed_off_at >= ? OR seq IN (
        SELECT seq FROM jobs WHERE computer_id = ? AND handed_off_at IS NOT NULL
        ORDER BY seq DESC LIMIT 10))
    )", {computerId, timestamp(now.addSecs(-watchOutputSeconds_)), computerId});
    transaction.commit();
    return {200, {{"jobs", jobs}, {"limits", limits}, {"recent", recent},
                  {"printerWarning", queue_.printer().fault}}};
}

Reply Api::get(const QHttpServerRequest &request, const QString &id) const
{
    const auto ip = normalizedIp(request.remoteAddress());
    const auto current = store_.computerByIp(ip);
    if (current.isEmpty())
        return unregistered(ip);
    const auto job = store_.job(id);
    if (job.value("computer_id").toInteger() != current.value("id").toInteger())
        return error(404, "Задание не найдено.", "not_found");
    auto output = publicJob(job);
    if (!job.value("retry_job").toString().isEmpty())
        output["replacement"] = publicJob(store_.job(job.value("retry_job").toString()));
    return {200, {{"job", output}}};
}

Reply Api::action(const QHttpServerRequest &request, const QString &id, bool retry)
{
    const auto key = QString::fromLatin1(request.value("Idempotency-Key"));
    if (!validKey(key))
        return error(400, "Укажите корректный Idempotency-Key.", "invalid_attempt");

    Transaction transaction(store_);
    const auto ip = normalizedIp(request.remoteAddress());
    const auto current = store_.computerByIp(ip);
    if (current.isEmpty())
        return unregistered(ip);
    const auto computerId = current.value("id").toInteger();
    const auto job = store_.job(id);
    if (job.value("computer_id").toInteger() != computerId)
        return error(404, "Задание не найдено.", "not_found");

    const auto actor = QString::number(computerId);
    const auto operation = (retry ? "retry:" : "cancel:") + id;
    if (const auto previous = attempt(actor, operation, key))
        return *previous;

    Reply result{202, {{"job", publicJob(job)}}};
    if (!activeJob(job) || job.value("cancel_requested").toInt() != 0) {
        result = error(409, "Задание завершено или отмена уже запрошена.", "inactive_job");
    } else {
        store_.execute("UPDATE jobs SET cancel_requested = 1, retry_key = ? WHERE id = ?",
                       {retry ? QVariant(key) : QVariant{}, id});
        result.body["job"] = publicJob(store_.job(id));
    }
    saveAttempt(actor, operation, key, result);
    transaction.commit();
    return result;
}

Reply Api::reportNoOutput(const QHttpServerRequest &request, const QString &id)
{
    Transaction transaction(store_);
    const auto ip = normalizedIp(request.remoteAddress());
    const auto computer = store_.computerByIp(ip);
    if (computer.isEmpty())
        return unregistered(ip);
    const auto job = store_.job(id);
    if (job.value("computer_id").toInteger() != computer.value("id").toInteger())
        return error(404, "Задание не найдено.", "not_found");
    if (job.value("user_reported_at").toString().isEmpty()) {
        if (job.value("status").toString() != "submitted")
            return error(409, "Отметка доступна для заданий со статусом «Отправлено на печать».", "inactive_job");
        store_.execute("UPDATE jobs SET user_reported_at = ? WHERE id = ?", {timestamp(), id});
    }
    const auto updated = publicJob(store_.job(id));
    transaction.commit();
    return {200, {{"job", updated}}};
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error(file.errorString().toStdString());
    return file.readAll();
}

std::unique_ptr<QTcpServer> listenerFor(const QString &certificate, const QString &key)
{
    if (certificate.isEmpty())
        return std::make_unique<QTcpServer>();

    const auto chain = QSslCertificate::fromData(readFile(certificate));
    const auto data = readFile(key);
    QSslKey privateKey(data, QSsl::Rsa);
    if (privateKey.isNull())
        privateKey = QSslKey(data, QSsl::Ec);
    if (chain.isEmpty() || privateKey.isNull())
        throw std::runtime_error("Cannot load PEM certificate or unencrypted RSA/EC key");
    auto listener = std::make_unique<QSslServer>();
    auto config = QSslConfiguration::defaultConfiguration();
    config.setLocalCertificateChain(chain);
    config.setPrivateKey(privateKey);
    config.setProtocol(QSsl::TlsV1_2OrLater);
    config.setPeerVerifyMode(QSslSocket::VerifyNone);
    listener->setSslConfiguration(config);
    return listener;
}

void verifyBackend(const Store &store, const QueueSettings &settings)
{
    Transaction transaction(store);
    store.execute("CREATE TABLE IF NOT EXISTS backend (id INTEGER PRIMARY KEY, name TEXT NOT NULL)");
    const auto backend = settings.simulate ? QString("simulation") : settings.cupsSocket + ":" + settings.queue;
    auto previous = store.query("SELECT name FROM backend WHERE id = 1");
    if (previous.next() && previous.value(0).toString() != backend) {
        auto jobs = store.query("SELECT 1 FROM jobs WHERE status IN ('queued','printing','fault') LIMIT 1");
        if (jobs.next())
            throw std::runtime_error("Finish active jobs before changing the print backend");
    }
    previous.finish();
    store.execute("INSERT OR REPLACE INTO backend VALUES (1, ?)", {backend});
    transaction.commit();
}

}
}

int main(int argc, char **argv)
{
    using namespace printis;
    umask(0077);
    QCoreApplication app(argc, argv);
    app.setApplicationName("printis-server");
    QCommandLineParser cli;
    cli.setApplicationDescription("Сервер контролируемой печати PrintIS");
    cli.addHelpOption();
    cli.addOptions({
        {"data-dir", "Каталог SQLite и рабочих PDF.", "path", "./data"},
        {"listen", "IP для прослушивания.", "ip", "127.0.0.1"},
        {"port", "Порт API.", "port", "8443"},
        {"printer", "Имя локальной очереди CUPS.", "queue"},
        {"cups-socket", "Путь к локальному сокету CUPS.", "path", "/run/cups/cups.sock"},
        {"cert", "TLS-сертификат и цепочка PEM.", "pem"},
        {"key", "Приватный ключ TLS в PEM.", "pem"},
        {"simulate", "Имитировать печать."},
        {"trust-cups-sheets", "Использовать проверенный счётчик физических листов CUPS."},
        {"confirm-cups-output", "Показывать «Напечатано» при проверенном подтверждении от CUPS."},
        {"watch-output-seconds", "Время наблюдения за заданием после передачи (0–600).", "seconds", "60"}
    });
    cli.process(app);

    try {
        const QHostAddress address(cli.value("listen"));
        bool portOk = false;
        const auto port = cli.value("port").toUShort(&portOk);
        if (address.isNull() || !portOk || port == 0)
            throw std::runtime_error("Укажите допустимые IP и порт.");
        if (cli.isSet("cert") != cli.isSet("key") || (!address.isLoopback() && !cli.isSet("cert")))
            throw std::runtime_error("Для HTTPS требуются --cert и --key. HTTP разрешён на loopback.");
        if (!cli.isSet("simulate") && !QRegularExpression("^[A-Za-z0-9._-]+$")
                                         .match(cli.value("printer")).hasMatch())
            throw std::runtime_error("Укажите --printer ИМЯ_ОЧЕРЕДИ или --simulate.");
        if (cli.isSet("simulate") && cli.isSet("printer"))
            throw std::runtime_error("Выберите один режим: --printer или --simulate.");
        bool watchOk = false;
        const int watch = cli.value("watch-output-seconds").toInt(&watchOk);
        if (!watchOk || watch < 0 || watch > 600)
            throw std::runtime_error("Для --watch-output-seconds укажите число от 0 до 600.");
        if (cli.isSet("confirm-cups-output") && (!cli.isSet("trust-cups-sheets") || cli.isSet("simulate")))
            throw std::runtime_error("--confirm-cups-output требует проверенной очереди и --trust-cups-sheets.");

        const auto data = QDir(cli.value("data-dir")).absolutePath();
        const QueueSettings settings{QDir(data).filePath("printis.sqlite"), QDir(data).filePath("spool"),
                                     cli.value("printer"), cli.value("cups-socket"), cli.isSet("simulate"),
                                     cli.isSet("trust-cups-sheets"), cli.isSet("confirm-cups-output"), watch};
        if (!QDir().mkpath(settings.spool))
            throw std::runtime_error("Не удалось создать каталог данных.");
        QLockFile lock(QDir(data).filePath("server.lock"));
        lock.setStaleLockTime(0);
        if (!lock.tryLock())
            throw std::runtime_error("Каталог уже используется другим экземпляром сервера.");

        Store store(settings.database);
        store.initialize();
        verifyBackend(store, settings);
        PrintQueue queue(settings);
        queue.cleanSpool(store);

        auto listener = listenerFor(cli.value("cert"), cli.value("key"));
        Api api(store, queue, settings.spool, watch);
        if (!listener->listen(address, port))
            throw std::runtime_error(listener->errorString().toStdString());
        if (!api.bind(listener.get()))
            throw std::runtime_error("Не удалось привязать HTTP API.");
        // Qt takes ownership of the listener after a successful bind.
        (void)listener.release();

        std::unique_ptr<QThread> worker(QThread::create([&queue] { queue.run(); }));
        worker->start();
        qInfo("PrintIS %s %s:%hu", cli.isSet("cert") ? "HTTPS" : "HTTP", qPrintable(address.toString()), port);
        const int result = app.exec();
        worker->requestInterruption();
        worker->wait();
        return result;
    } catch (const std::exception &exception) {
        qCritical("%s", exception.what());
        return 1;
    }
}
