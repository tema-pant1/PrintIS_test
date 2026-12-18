#include <QtCore>
#include <QtNetwork>
#include <unistd.h>
using Obj = QJsonObject;
static QTextStream out(stdout), in(stdin), err(stderr);
static QString home, server;
static void check(bool valid, QString message = "Проверьте аргументы. Выполните sudo pis help <команда>.")
{
    if (!valid)
        throw std::runtime_error(message.toStdString());
}
struct Usage {
    QString syntax, description, example;
};
static const QMap<QString, Usage> help = {
    {"setup", {"", "Выбрать адрес, порт, принтер и лимиты.", ""}},
    {"status", {"", "Проверить службу, API, принтер и резервные копии.", ""}},
    {"start", {"", "Запустить службу.", ""}},
    {"stop", {"", "Остановить службу.", ""}},
    {"restart", {"", "Перезапустить службу.", ""}},
    {"pause", {"", "Приостановить приём и выдачу.", ""}},
    {"resume", {"", "Продолжить печать PrintIS.", ""}},
    {"register", {"IP [--alias ИМЯ]", "Зарегистрировать IPv4.", "192.168.56.12 --alias \"Аудитория 305\""}},
    {"update", {"ID [--ip IP] [--alias ИМЯ]", "Изменить IPv4 или псевдоним ПК.", "7 --alias Иванов"}},
    {"remove", {"ID [--yes]", "Снять регистрацию. --yes пропускает подтверждение.", "7"}},
    {"computers", {"[ID]", "Показать список ПК или карточку.", "7"}},
    {"limits",
     {"[ID] [--daily N] [--weekly N]",
      "Показать или задать общие и индивидуальные лимиты. N от 0, с ID также default.",
      "7 --daily 10 --weekly 40"}},
    {"history", {"[--computer ID] [--json]", "Просмотреть задания и отказы.", "--limit 5"}},
    {"queue", {"[--computer ID]", "Показать активные задания.", "--computer 7"}},
    {"job", {"НОМЕР [--events]", "Показать карточку и события по номеру PrintIS.", "154 --events"}},
    {"adjust",
     {"НОМЕР --sheets N --reason ТЕКСТ", "Установить итоговое число листов от 0.",
      "154 --sheets 3 --reason \"Замятие\""}},
    {"cancel",
     {"НОМЕР | --all [--yes]", "Отменить одно или все задания. --yes пропускает подтверждение.", "154"}},
    {"stats", {"[--computer ID] [--today | --week | --month]", "Показать статистику бумаги.", "--month"}},
    {"printers", {"", "Перечислить очереди CUPS.", ""}},
    {"printer",
     {"[ОЧЕРЕДЬ | --jobs | --resume]",
      "Выбрать или проверить очередь. --jobs показывает задания, --resume запускает CUPS-очередь.",
      "--jobs"}},
    {"simulate", {"on | off", "Включить или выключить имитацию.", "on"}},
    {"config",
     {"[ИМЯ [ЗНАЧЕНИЕ]]",
      "Показать или изменить параметр. Числа положительные, порт 1–65535, срок Nd, Nm, Ny или forever.",
      "queue-timeout 10"}},
    {"backups", {"", "Показать резервные копии.", ""}},
    {"backup", {"", "Создать и проверить резервную копию.", ""}}};
static bool paged(QString name)
{
    return QStringList{"history", "queue", "computers", "backups", "printers", "printer"}.contains(name);
}
static QString run(QString app, QStringList args, bool ignore = false)
{
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(app, args);
    check(process.waitForFinished(15000), "Не удалось выполнить " + app);
    QString text = QString::fromUtf8(process.readAll()).trimmed();
    check(ignore || process.exitCode() == 0, "Ошибка " + app + ". " + text);
    return text;
}
static Obj request(Obj a, bool offline = false)
{
    auto bytes = QJsonDocument(a).toJson(QJsonDocument::Compact) + '\n';
    QLocalSocket sock;
    sock.connectToServer(home.isEmpty() ? "/run/printis/admin.sock" : home + "/admin.sock");
    QByteArray response;
    if (sock.waitForConnected(500)) {
        sock.write(bytes);
        sock.flush();
        while (!sock.canReadLine() && sock.waitForReadyRead(60000)) {
        }
        response = sock.readAll();
    } else if (offline) {
        QProcess p;
        if (home.isEmpty())
            p.start("/usr/sbin/runuser", {"-u", "printis", "--", server, "--offline"});
        else
            p.start(server, {"--offline"});
        p.write(bytes);
        p.closeWriteChannel();
        check(p.waitForFinished(60000), "Не удалось прочитать базу.");
        response = p.readAllStandardOutput();
    } else
        check(false, "Служба остановлена или недоступна. Выполните sudo pis start.");
    auto r = QJsonDocument::fromJson(response).object();
    check(!r.isEmpty(), "Нет ответа от службы. Проверьте sudo pis status.");
    check(!r.contains("error"), r.value("error").toString());
    return r;
}
static QString ask(QString label, QString def)
{
    out << label << " [" << def << "] " << Qt::flush;
    auto text = in.readLine();
    check(!text.isNull(), "Настройка прервана.");
    return text.trimmed().isEmpty() ? def : text.trimmed();
}
static QStringList printers()
{
    QStringList result;
    for (auto l : run("/usr/bin/lpstat", {"-v"}, true).split('\n')) {
        auto m = QRegularExpression("^device for ([^ :]+):").match(l);
        if (m.hasMatch())
            result << m.captured(1);
    }
    return result;
}
static void setup()
{
    auto a = request({{"cmd", "defaults"}}, true);
    a["cmd"] = "setup";
    QStringList ips;
    for (auto ip : QNetworkInterface::allAddresses())
        if (ip.protocol() == QAbstractSocket::IPv4Protocol && !ip.isLoopback())
            ips << ip.toString();
    ips << "127.0.0.1";
    out << "Доступные адреса · " << ips.join(", ") << "\n";
    QString ip;
    do {
        ip = ask("IP сервера", a["configured"].toInt() ? a["ip"].toString() : ips.first());
    } while (!ips.contains(ip));
    auto port = a["port"].toInt();
    Obj live;
    try {
        live = request({{"cmd", "status"}});
    } catch (...) {
    }
    while (true) {
        int chosen = ask("Порт от 1 до 65535", QString::number(port)).toInt();
        if (chosen < 1 || chosen > 65535)
            continue;
        QTcpServer test;
        if ((live["ip"] == ip && live["port"] == chosen) || test.listen(QHostAddress(ip), chosen)) {
            port = chosen;
            break;
        }
        if (test.listen(QHostAddress(ip), 0)) {
            port = test.serverPort();
            out << "Порт занят. Подтвердите предложенный свободный порт или укажите другой.\n";
        } else
            out << "Освободите порт и повторите проверку.\n";
    }
    a["ip"] = ip;
    a["port"] = port;
    auto list = printers();
    auto current = a["printer"].toString();
    if (!list.contains(current))
        current = list.contains("PrintIS_USB") ? "PrintIS_USB" : "-";
    out << (list.isEmpty() ? "Очередей нет. Проверьте USB и драйвер CUPS. Настройку можно отложить."
                           : "Очереди CUPS · " + list.join(", "))
        << "\n";
    while (true) {
        auto p = ask("Имя очереди (отложить — символ -)", current);
        if (p == "-" || list.contains(p)) {
            a["printer"] = p == "-" ? "" : p;
            break;
        }
        out << "Нет такой очереди.\n";
    }
    for (QString k : {"daily", "weekly"})
        while (true) {
            auto text = ask(k == "daily" ? "Листов в сутки" : "Листов в неделю", a[k].toVariant().toString());
            if (QRegularExpression("^[0-9]{1,15}$").match(text).hasMatch()) {
                a[k] = text.toLongLong();
                break;
            }
            out << "Введите целое число от нуля.\n";
        }
    request(a, true);
    if (home.isEmpty())
        run("/usr/bin/systemctl", {"restart", "printis.service"});
    out << "Для клиентов · " << ip << ":" << port << " · PrintIS " << PRINTIS_VERSION << "\n";
}
static void status()
{
    QString state;
    if (home.isEmpty()) {
        state = run("/usr/bin/systemctl", {"is-active", "printis.service"}, true);
        out << "systemd · " << state << "\n";
    }
    Obj r;
    try {
        r = request({{"cmd", "status"}});
    } catch (const std::exception &e) {
        if (!QString::fromUtf8(e.what()).contains("остановлена"))
            throw;
        check(state != "active" && state != "activating", "Служба запускается. Повторите sudo pis status.");
        out << "Служба остановлена. API недоступен. Принтер и очередь неизвестны.\n";
        try {
            auto d = request({{"cmd", "defaults"}}, true);
            out << "PrintIS " << PRINTIS_VERSION << " · " << d["ip"].toString() << ":" << d["port"].toInt()
                << " · " << d["printer"].toString() << "\n";
        } catch (...) {
        }
        return;
    }
    QTcpSocket s;
    s.connectToHost(r["ip"].toString(), r["port"].toInt());
    bool ok = s.waitForConnected(2000);
    if (ok) {
        s.write("GET /api/v1/health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        ok = s.waitForReadyRead(3000) && s.readLine().contains(" 200 ");
    }
    out << r["text"].toString() << "\nЛокальный API · " << (ok ? "доступен" : "нет ответа") << "\n";
    check(ok, "Проверьте адрес и порт.");
}
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    home = qEnvironmentVariable("PRINTIS_HOME");
    server = app.applicationDirPath() + "/printis-server";
    qputenv("LC_ALL", "C.UTF-8");
    auto args = app.arguments().mid(1);
    QString cmd = args.value(0);
    try {
        if (cmd == "--version" && args.size() == 1) {
            out << "PrintIS " << PRINTIS_VERSION << "\n";
            return 0;
        }
        if (args.isEmpty() || cmd == "help" || cmd == "--help" || args.value(1) == "--help") {
            check(args.size() <= 2);
            QString filter = cmd == "help" ? args.value(1) : args.value(1) == "--help" ? cmd : QString();
            check(filter.isEmpty() || help.contains(filter), "Команда не найдена. Выполните sudo pis help.");
            out << "PrintIS · sudo pis <команда> [параметры] · sudo pis help <команда> · --version\n";
            for (auto it = help.begin(); it != help.end(); ++it)
                if (filter.isEmpty() || filter == it.key()) {
                    out << it.key() << " " << it->syntax << (paged(it.key()) ? " [--page N] [--limit N]" : "")
                        << "   " << it->description << "\n";
                    if (!filter.isEmpty())
                        out << "Пример · sudo pis " << it.key() << " " << it->example << "\n";
                }
            out << "ID, номер и страница начинаются с 1. Размер страницы от 1 до 100.\n";
            return 0;
        }
        check(!home.isEmpty() || geteuid() == 0, "Запустите команду через sudo pis.");
        check(help.contains(cmd), "Неизвестная команда. Выполните sudo pis help.");
        Obj a{{"cmd", cmd}};
        QStringList pos;
        for (int i = 1; i < args.size(); ++i) {
            auto k = args[i];
            if (!k.startsWith("--")) {
                pos << k;
                continue;
            }
            k = k.mid(2);
            check(!k.isEmpty() && !a.contains(k) &&
                  ((paged(cmd) && (k == "page" || k == "limit")) ||
                   help[cmd].syntax.contains(
                       QRegularExpression("--" + QRegularExpression::escape(k) + "\\b"))));
            if (QStringList{"json", "yes", "events", "all", "week", "month", "today", "jobs", "resume"}
                    .contains(k))
                a[k] = true;
            else {
                check(++i < args.size() && !args[i].startsWith("--"));
                a[k] = args[i];
            }
        }
        for (QString k : {"page", "limit", "computer", "sheets"})
            if (a.contains(k)) {
                auto v = a[k].toString();
                check(QRegularExpression("^[0-9]{1,15}$").match(v).hasMatch() &&
                          (k == "sheets" || v.toLongLong() > 0) && (k != "limit" || v.toLongLong() <= 100) &&
                          (k != "page" || v.toLongLong() <= INT_MAX),
                      "Номер от 1, размер страницы 1–100, листы от 0.");
                a[k] = v.toLongLong();
            }
        if (!a.contains("page"))
            a["page"] = 1;
        if (!a.contains("limit"))
            a["limit"] = cmd == "history" ? 20 : 100;
        bool optional = QStringList{"computers", "limits", "printer", "config"}.contains(cmd);
        bool required =
            QStringList{"job", "adjust", "register", "update", "remove", "simulate"}.contains(cmd) ||
            (cmd == "cancel" && !a.contains("all"));
        check(pos.size() >= (required ? 1 : 0) && pos.size() <= (cmd == "config"        ? 2
                                                                 : optional || required ? 1
                                                                                        : 0));
        if (!pos.isEmpty()) {
            check(!pos.first().isEmpty());
            a["arg"] = pos[0];
        }
        if (pos.size() == 2)
            a["value"] = pos[1];
        if (!pos.isEmpty() &&
            QStringList{"job", "adjust", "update", "remove", "computers", "limits", "cancel"}.contains(cmd)) {
            check(QRegularExpression("^[1-9][0-9]{0,14}$").match(pos[0]).hasMatch());
            a["number"] = pos.first().toLongLong();
        }
        if (cmd == "adjust")
            check(a.contains("sheets") && !a["reason"].toString().trimmed().isEmpty());
        if (cmd == "update")
            check(a.contains("ip") || a.contains("alias"));
        if (cmd == "cancel")
            check(!a.contains("yes") || a.contains("all"));
        if (cmd == "stats")
            check(int(a.contains("today")) + a.contains("week") + a.contains("month") <= 1);
        if (cmd == "start" || cmd == "stop" || cmd == "restart") {
            check(home.isEmpty(), "Изолированный экземпляр не управляется systemd.");
            out << run("/usr/bin/systemctl", {cmd, "printis.service"}) << "PrintIS · " << cmd << "\n";
            return 0;
        }
        if (cmd == "setup") {
            setup();
            if (home.isEmpty()) {
                for (int i = 0; i < 50; ++i) {
                    if (QFileInfo::exists("/run/printis/admin.sock"))
                        break;
                    QThread::msleep(200);
                }
            }
        }
        if (cmd == "status" || cmd == "setup") {
            status();
            return 0;
        }
        if (cmd == "printer" || cmd == "printers") {
            check(pos.size() + int(a.contains("jobs")) + a.contains("resume") <= 1);
            if (!pos.isEmpty())
                check(printers().contains(pos.first()), "Нет такой очереди. Выполните sudo pis printers.");
            if (cmd == "printers" || a.contains("jobs") || a.contains("resume")) {
                auto selected = request({{"cmd", "defaults"}})["printer"].toString();
                if (cmd != "printers")
                    check(!selected.isEmpty(), "Сначала выберите очередь.");
                if (a.contains("resume"))
                    out << run("/usr/sbin/cupsenable", {selected}) << "Очередь включена.\n";
                else {
                    auto lines =
                        run("/usr/bin/lpstat",
                            cmd == "printers" ? QStringList{"-p"} : QStringList{"-o", selected}, true)
                            .split('\n', Qt::SkipEmptyParts);
                    int page = a["page"].toInt(), limit = a["limit"].toInt();
                    auto start = qint64(page - 1) * limit;
                    for (auto line : lines.mid(start, limit))
                        out << (line.split(' ').value(1) == selected ? "* " : "  ") << line << "\n";
                    out << "Страница " << page << " · записей " << lines.size() << " · дальше "
                        << (start + limit < lines.size() ? "да" : "нет") << "\n";
                }
                if (cmd == "printers")
                    return 0;
            }
        }
        auto r = request(a, cmd == "backups");
        if (r.contains("confirm")) {
            check(isatty(STDIN_FILENO), "Без терминала подтвердите операцию параметром --yes.");
            out << r["confirm"].toString() << " [да/Нет] " << Qt::flush;
            if (!QStringList{"да", "yes", "y"}.contains(in.readLine().trimmed().toLower()))
                return 0;
            if (cmd == "remove")
                a["revision"] = r["revision"];
            else
                a["yes"] = true;
            r = request(a);
        }
        out << r["text"].toString() << "\n";
        return 0;
    } catch (const std::exception &e) {
        err << e.what() << "\n";
        return 1;
    }
}
