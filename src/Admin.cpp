#include "Store.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QTextStream>
#include <stdexcept>
#include <sys/stat.h>

namespace {

using namespace printis;

QString ipAddress(const QString &value)
{
    const QHostAddress address(value);
    if (address.isNull() || !address.scopeId().isEmpty())
        throw std::runtime_error("Укажите допустимый IP без идентификатора интерфейса.");
    return normalizedIp(address);
}

qint64 integer(const QString &value, qint64 minimum = 0)
{
    bool ok = false;
    const auto number = value.toLongLong(&ok);
    if (!ok || number < minimum)
        throw std::runtime_error("Укажите допустимое целое число.");
    return number;
}

QVariant limitValue(const QString &value, bool individual)
{
    if (individual && value == "default")
        return {};
    return integer(value);
}

QVariant storedLimit(const QJsonValue &value)
{
    return value.isNull() ? QVariant{} : QVariant(value.toInteger());
}

QJsonArray rows(QSqlQuery query)
{
    QJsonArray output;
    while (query.next())
        output.append(rowObject(query));
    return output;
}

void print(const QJsonDocument &document)
{
    QTextStream(stdout) << QString::fromUtf8(document.toJson(QJsonDocument::Indented));
}

}

int main(int argc, char **argv)
{
    using namespace printis;
    umask(0077);
    QCoreApplication app(argc, argv);
    app.setApplicationName("printis-admin");
    QCommandLineParser cli;
    cli.setApplicationDescription("Локальное администрирование PrintIS");
    cli.addHelpOption();
    cli.addPositionalArgument("command", "init, register, computers, update, limits, override, history");
    cli.addPositionalArgument("arguments", "Аргументы команды.", "[IP или ID]");
    cli.addOptions({
        {"data-dir", "Каталог данных сервера.", "path", "./data"},
        {"ip", "Новый IP компьютера.", "ip"},
        {"alias", "Псевдоним компьютера.", "name"},
        {"daily", "Суточный лимит. Для override допустимо default.", "sheets"},
        {"weekly", "Недельный лимит. Для override допустимо default.", "sheets"},
        {"computer", "Фильтр истории по ID компьютера.", "id"},
        {"limit", "Количество записей истории.", "rows", "100"}
    });
    cli.process(app);

    try {
        const auto args = cli.positionalArguments();
        if (args.isEmpty())
            cli.showHelp(1);
        const auto command = args.first();
        const bool takesArgument = command == "register" || command == "update" || command == "override";
        if (args.size() != (takesArgument ? 2 : 1))
            throw std::runtime_error("Проверьте число аргументов команды. Справка: --help.");
        const auto dir = QDir(cli.value("data-dir")).absolutePath();
        const auto database = QDir(dir).filePath("printis.sqlite");

        if (command == "init") {
            if (!QDir().mkpath(dir))
                throw std::runtime_error("Не удалось создать каталог данных.");
            Store store(database);
            store.initialize();
            QTextStream(stdout) << database << '\n';
            return 0;
        }
        if (!QFile::exists(database))
            throw std::runtime_error("База отсутствует. Выполните printis-admin init или запустите сервер.");
        Store store(database);

        if (command == "register") {
            QString alias = cli.value("alias");
            if (alias.isNull())
                alias = "";
            const auto ip = ipAddress(args.at(1));
            store.execute("INSERT INTO computers (ip, alias) VALUES (?, ?)", {ip, alias});
            print(QJsonDocument(store.computerByIp(ip)));
        } else if (command == "computers") {
            print(QJsonDocument(rows(store.query("SELECT * FROM computers ORDER BY id"))));
        } else if (command == "update" || command == "override") {
            const auto computerId = integer(args.at(1), 1);
            Transaction transaction(store);
            auto found = store.query("SELECT * FROM computers WHERE id = ?", {computerId});
            if (!found.next())
                throw std::runtime_error("Компьютер с таким ID не найден.");
            const auto known = rowObject(found);
            found.finish();
            if (command == "update") {
                if (!cli.isSet("ip") && !cli.isSet("alias"))
                    throw std::runtime_error("Укажите --ip или --alias.");
                store.execute("UPDATE computers SET ip = ?, alias = ? WHERE id = ?",
                    {cli.isSet("ip") ? ipAddress(cli.value("ip")) : known.value("ip").toString(),
                     cli.isSet("alias") ? cli.value("alias") : known.value("alias").toString(), computerId});
            } else {
                if (!cli.isSet("daily") && !cli.isSet("weekly"))
                    throw std::runtime_error("Укажите --daily или --weekly.");
                store.execute("UPDATE computers SET daily = ?, weekly = ? WHERE id = ?",
                    {cli.isSet("daily") ? limitValue(cli.value("daily"), true) : storedLimit(known.value("daily")),
                     cli.isSet("weekly") ? limitValue(cli.value("weekly"), true) : storedLimit(known.value("weekly")),
                     computerId});
            }
            transaction.commit();
            print(QJsonDocument(rows(store.query("SELECT * FROM computers WHERE id = ?", {computerId})).first().toObject()));
        } else if (command == "limits") {
            auto result = store.query("SELECT daily, weekly FROM limits WHERE id = 1");
            result.next();
            if (!cli.isSet("daily") && !cli.isSet("weekly")) {
                print(QJsonDocument(rowObject(result)));
                return 0;
            }
            result.finish();
            store.execute("UPDATE limits SET daily = COALESCE(?, daily), weekly = COALESCE(?, weekly) WHERE id = 1",
                {cli.isSet("daily") ? limitValue(cli.value("daily"), false) : QVariant{},
                 cli.isSet("weekly") ? limitValue(cli.value("weekly"), false) : QVariant{}});
            print(QJsonDocument(rows(store.query("SELECT daily, weekly FROM limits WHERE id = 1")).first().toObject()));
        } else if (command == "history") {
            auto result = cli.isSet("computer")
                ? store.query("SELECT * FROM jobs WHERE computer_id = ? ORDER BY seq DESC LIMIT ?",
                              {integer(cli.value("computer"), 1), integer(cli.value("limit"), 1)})
                : store.query("SELECT * FROM jobs ORDER BY seq DESC LIMIT ?", {integer(cli.value("limit"), 1)});
            QJsonArray history;
            while (result.next())
                history.append(publicJob(rowObject(result)));
            print(QJsonDocument(history));
        } else {
            throw std::runtime_error("Неизвестная команда. Справка: --help.");
        }
        return 0;
    } catch (const std::exception &error) {
        QTextStream(stderr) << error.what() << '\n';
        return 1;
    }
}
