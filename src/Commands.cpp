#include "Service.h"
namespace printis {
static QString val(QJsonValue v)
{
    return v.isNull() || v.isUndefined() ? "—" : v.toVariant().toString();
}
static Obj output(QString text)
{
    return {{"text", text}};
}
static QString pageInfo(Obj a, int total)
{
    return QString("Страница %1 · записей %2 · дальше %3")
        .arg(num(a, "page"))
        .arg(total)
        .arg(num(a, "limit") * num(a, "page") < total ? "да" : "нет");
}
static QString pcLabel(Obj pc)
{
    return QString("ПК %1   %2   %3").arg(num(pc, "id")).arg(str(pc, "ip"), str(pc, "alias"));
}
static QString remaining(Obj j)
{
    auto t = str(j, "queue_deadline"), f = str(j, "fault_deadline");
    if (t.isEmpty() || (!f.isEmpty() && f < t))
        t = f;
    if (t.isEmpty() && j["queue_remaining_ms"].isNull())
        return "—";
    auto ms = t.isEmpty() ? num(j, "queue_remaining_ms") : QDateTime::currentDateTimeUtc().msecsTo(dt(t));
    return QString::number(qMax<qint64>(0, (ms + 999) / 1000)) + " с";
}
static QString basis(Obj j)
{
    return j["accounting"] == "actual"      ? "по факту"
           : j["accounting"] == "estimated" ? "расчётно"
           : j["accounting"] == "none"      ? "без списания"
                                            : "—";
}
QString Service::describe()
{
    auto p = printer();
    auto j = one("SELECT * FROM jobs WHERE cups_reconciliation_pending=1 ORDER BY seq LIMIT 1");
    QString t;
    QTextStream out(&t);
    out << "PrintIS " << PRINTIS_VERSION << " · "
        << (tcp && tcp->isListening() ? "служба работает" : "служба остановлена") << "\nАдрес "
        << setting("listen") << ":" << cfg("port") << " · база доступна · режим " << mode() << "\n";
    out << "CUPS " << (QFile::exists("/run/cups/cups.sock") ? "сокет доступен" : "нет связи") << " · принтер "
        << str(p, "name") << " · " << str(p, "state") << " " << str(p, "reason") << "\n";
    out << "Активных заданий " << active() << " · пауза " << (paused() ? "да" : "нет") << " · обновление "
        << (upgrading ? "да" : "нет") << "\n";
    if (!j.isEmpty()) {
        out << "Сверка CUPS · № " << num(j, "seq") << " · " << str(j, "reason") << " · последний прогресс "
            << local(str(j, "last_progress_at"));
        if (dt(str(j, "last_progress_at")).isValid() &&
            expired(stamp(dt(str(j, "last_progress_at")).addSecs(cfg("print-stall-timeout")))))
            out << " · прогресс не подтверждён, повторная диагностика";
        out << "\n";
    }
    out << "Последняя копия " << local(setting("last-backup")) << " МСК " << setting("backup-warning") << "\n"
        << setting("clock-warning");
    if (!setting("restored").isEmpty())
        out << "Восстановлено из копии " << local(setting("restored"))
            << ". Данные за выбранный период неполные.";
    return t.trimmed();
}
QString Service::history(QString name, Obj a)
{
    auto pc = num(a, "computer");
    auto n = num(a, "number");
    auto lim = num(a, "limit"), offset = (num(a, "page") - 1) * lim;
    QString where = " FROM jobs WHERE mode=? AND (?=0 OR computer_id=?)";
    Args args{mode(), pc, pc};
    auto c = one("SELECT * FROM computers WHERE id=?", {pc});
    require(!pc || !c.isEmpty(), "Нет такого ПК. Проверьте ID.");
    QString t;
    QTextStream out(&t);
    out << "Режим " << mode() << "\n";
    if (name == "stats") {
        auto d = QDateTime::currentDateTimeUtc().toTimeZone(msk()).date();
        QString begin;
        if (a.contains("today"))
            begin = d.toString(Qt::ISODate);
        if (a.contains("week"))
            begin = d.addDays(1 - d.dayOfWeek()).toString(Qt::ISODate);
        if (a.contains("month"))
            begin = QDate(d.year(), d.month(), 1).toString(Qt::ISODate);
        auto from =
            begin.isEmpty() ? QString("") : stamp(QDate::fromString(begin, Qt::ISODate).startOfDay(msk()));
        where += " AND coalesce(accepted_at,created_at) BETWEEN ? AND ?";
        args << from << stamp();
        auto r = one(
            R"(SELECT count(accepted_at) accepted,count(distinct case when accepted_at is not null then computer_id end) pcs,
 sum(status='rejected') rejected,sum(status='failed') failed,sum(status='canceled') canceled,sum(charged_sheets) total,
 sum(case when manual_override then charged_sheets else 0 end) manual,
 sum(case when manual_override=0 and (accounting='actual' or exists(select 1 from adjustments where job_id=jobs.id and source='automatic')) then charged_sheets else 0 end) actual,
 min(created_at) earliest)" +
                where,
            args);
        out << "Период · " << (begin.isEmpty() ? "вся история" : begin + " 00:00 МСК") << " — "
            << local(stamp()) << "\n";
        if (pc)
            out << pcLabel(c) << (c["deleted_at"].isNull() ? " · зарегистрирован" : " · снят с регистрации");
        else
            out << "Действующих регистраций "
                << scalar("SELECT count(*) FROM computers WHERE deleted_at IS NULL").toInt()
                << "\nПечатали с ПК " << num(r, "pcs");
        out << "\nПринято заданий " << num(r, "accepted") << "\nОтменено " << num(r, "canceled")
            << "\nЗавершено с ошибкой " << num(r, "failed") << "\nОтклонено попыток " << num(r, "rejected")
            << "\nСписано листов " << num(r, "total") << "\nПо факту " << num(r, "actual") << "\nРасчётно "
            << num(r, "total") - num(r, "manual") - num(r, "actual") << "\nПосле ручной правки "
            << num(r, "manual");
        if (setting("cleared-" + mode()) > from || setting("lost-until") > from)
            out << "\nДанные за выбранный период неполные. Доступно с " << local(str(r, "earliest")) << " по "
                << local(stamp()) << ". Возможный пропуск " << local(setting("restored")) << " — "
                << local(setting("lost-until"));
        return t;
    }
    if (name == "job") {
        auto j = one("SELECT * FROM jobs WHERE mode=? AND seq=?", {mode(), n});
        require(!j.isEmpty(), "Нет такого задания. Проверьте номер PrintIS.");
        out << "№ " << n << " · " << str(j, "id") << " · ПК " << val(j["computer_id"]) << " " << str(j, "ip")
            << " " << str(j, "alias") << "\n";
        if (j["parent_job_id"].isString())
            out << "Исходное задание № "
                << scalar("SELECT seq FROM jobs WHERE id=?", {str(j, "parent_job_id")}).toInt() << "\n";
        out << val(j["file_name"]) << " · страниц " << val(j["pages"]) << " · диапазон "
            << (num(j, "first_page") ? val(j["first_page"]) + "–" + val(j["last_page"]) : "все")
            << " · копий " << val(j["copies"]) << " · двусторонняя " << (num(j, "duplex") ? "да" : "нет")
            << "\n";
        out << statusLabel(str(j, "status")) << " · " << val(j["reason"]) << " · осталось " << remaining(j)
            << "\nCUPS " << val(j["cups_queue"]) << " · " << val(j["cups_id"]) << "\n";
        out << "Принято " << local(str(j, "accepted_at")) << " · завершено " << local(str(j, "finished_at"))
            << " МСК\nРасчёт " << val(j["estimated_sheets"]) << " · резерв " << num(j, "reserved_sheets")
            << " · итог " << (num(j, "reserved_sheets") ? "Ожидается результат" : val(j["charged_sheets"]))
            << "\n";
        out << "Исходное списание " << val(j["original_charged_sheets"]) << " · " << basis(j)
            << " · ручная правка " << (num(j, "manual_override") ? "да" : "нет") << "\nНе напечаталось · "
            << local(str(j, "user_reported_at")) << "\n";
        QString sql = "SELECT created_at,old_sheets,new_sheets,source,reason,NULL old_status,NULL "
                      "new_status,id FROM adjustments WHERE job_id=?";
        if (a.contains("events"))
            sql += " UNION ALL SELECT created_at,NULL,NULL,NULL,reason,old_status,new_status,id FROM "
                   "job_events WHERE job_id=?";
        Args bind{str(j, "id")};
        if (a.contains("events"))
            bind << str(j, "id");
        for (auto e : rows(sql + " ORDER BY created_at,id", bind)) {
            out << local(str(e, "created_at")) << " МСК  ";
            if (e["source"].isString())
                out << (e["source"] == "admin" ? "Администратор" : "Автоматически") << " · листы "
                    << num(e, "old_sheets") << " → " << num(e, "new_sheets");
            else
                out << statusLabel(str(e, "old_status")) << " → " << statusLabel(str(e, "new_status"));
            out << "  " << str(e, "reason") << "\n";
        }
        return t;
    }
    bool queue = name == "queue";
    if (queue)
        where += " AND reserved_sheets>0";
    int total = scalar("SELECT count(*)" + where, args).toInt();
    auto list = rows("SELECT *,estimated_sheets sheets,charged_sheets charged" + where + " ORDER BY seq " +
                         (queue ? "ASC" : "DESC") + " LIMIT ? OFFSET ?",
                     args << lim << offset);
    Array data;
    out << "№   Время МСК   ПК   IP   Псевдоним   PDF   Статус   Расчёт   Резерв   Списано   Учёт   "
           "Причина\n";
    for (auto j : list) {
        if (a.contains("json")) {
            j.remove("file");
            j.remove("file_hash");
            Array adjustments;
            for (auto e : rows("SELECT * FROM adjustments WHERE job_id=? ORDER BY id", {str(j, "id")}))
                adjustments << e;
            j["adjustments"] = adjustments;
            data << j;
            continue;
        }
        out << num(j, "seq") << "  " << local(str(j, "created_at")) << "  " << val(j["computer_id"]) << "  "
            << str(j, "ip") << "  " << str(j, "alias") << "  " << str(j, "file_name") << "  "
            << statusLabel(str(j, "status")) << "  " << val(j["sheets"]) << "  " << num(j, "reserved_sheets")
            << "  " << val(j["charged"]) << "  " << basis(j) << "  " << str(j, "reason");
        if (queue)
            out << " · позиция " << position(j) << " · осталось " << remaining(j);
        out << "\n";
    }
    if (a.contains("json"))
        return QString::fromUtf8(json({{"jobs", data},
                                       {"page", a["page"]},
                                       {"mode", mode()},
                                       {"limit", lim},
                                       {"total", total},
                                       {"hasMore", offset + lim < total}}));
    out << pageInfo(a, total);
    return t;
}
static void checkAddress(QString ip, int port, QTcpServer *tcp)
{
    require(ipValid(ip) && QNetworkInterface::allAddresses().contains(QHostAddress(ip)),
            "Выберите локальный IP сервера.");
    require(port > 0 && port <= 65535, "Допустим порт от 1 до 65535.");
    if (tcp && tcp->serverAddress() == QHostAddress(ip) && tcp->serverPort() == port)
        return;
    QTcpServer check;
    require(check.listen(QHostAddress(ip), port), "Порт занят. Выберите другой.");
}
Obj Service::command(Obj a)
{
    auto name = str(a, "cmd");
    auto arg = str(a, "arg");
    auto n = num(a, "number");
    auto count = num(a, "limit"), offset = count * (num(a, "page") - 1);
    QString t;
    QTextStream out(&t);
    if (name == "backups") {
        auto list = copies();
        for (auto o : list.sliced(qMin<qint64>(offset, list.size()),
                                  qMax<qint64>(0, qMin<qint64>(count, list.size() - offset))))
            out << local(str(o, "created_at")) << " МСК  " << num(o, "size") << " Б  " << str(o, "status")
                << " " << str(o, "path") << "\n";
        return output(t + pageInfo(a, list.size()));
    }
    if (name == "status" && !problem.isEmpty())
        return {{"error", "Печать заблокирована. " + problem}};
    require(problem.isEmpty() ||
                ((name == "setup" || name == "defaults") && db.isOpen() && problem.contains("порт")),
            problem);
    if (name == "status")
        return {{"text", describe()},
                {"ip", tcp ? tcp->serverAddress().toString() : setting("listen")},
                {"port", tcp ? tcp->serverPort() : cfg("port")}};
    if (name == "defaults")
        return merge(one("SELECT daily,weekly FROM limits"), {{"ip", setting("listen")},
                                                              {"port", cfg("port")},
                                                              {"printer", setting("printer")},
                                                              {"configured", cfg("configured")}});
    if (name == "backup")
        return output("Копия проверена · " + backup("manual"));
    if (name == "prepare-upgrade") {
        require(!active() && !scalar("SELECT 1 FROM jobs WHERE cups_reconciliation_pending=1").toBool(),
                "Остались активные задания или сверка CUPS. Обновление отложено.");
        auto p = backup("upgrade");
        upgrading = true;
        return output(p);
    }
    if (name == "finish-upgrade") {
        upgrading = false;
        return output("Проверка завершена.");
    }
    if (name == "history" || name == "queue" || name == "job" || name == "stats")
        return output(history(name, a));
    Transaction tx(*this);
    auto pc = one("SELECT * FROM computers WHERE id=? AND deleted_at IS NULL", {n});
    if (name == "setup") {
        checkAddress(str(a, "ip"), num(a, "port"), tcp);
        require(str(a, "printer") == setting("printer") || !active(),
                "Дождитесь завершения активных заданий.");
        set("listen", str(a, "ip"));
        set("port", QString::number(num(a, "port")));
        set("printer", str(a, "printer"));
        set("configured", "1");
        query("UPDATE limits SET daily=?,weekly=?,updated_at=?",
              {num(a, "daily"), num(a, "weekly"), stamp()});
        out << "Параметры сохранены.";
    } else if (name == "config") {
        require(arg.isEmpty() || defaults.contains(arg), "Неизвестный параметр. Выполните sudo pis config.");
        if (a.contains("value")) {
            auto v = str(a, "value");
            require(validConfig(arg, v), "Недопустимое значение. Нужны положительное целое, локальный IP или "
                                         "срок 30d, 1m, 1y, forever.");
            if (arg == "listen" || arg == "port")
                checkAddress(arg == "listen" ? v : setting("listen"), arg == "port" ? v.toInt() : cfg("port"),
                             tcp);
            set(arg, v);
        }
        for (auto k : defaults.keys())
            if (arg.isEmpty() || arg == k) {
                auto unit = k.endsWith("-gb")                                                       ? " ГБ"
                            : k == "queue-timeout" || k == "fault-timeout"                          ? " мин"
                            : k.endsWith("timeout") || k == "observe-seconds" || k == "upload-wait" ? " с"
                                                                                                    : "";
                out << k << " = " << setting(k) << unit;
                if (tcp && ((k == "listen" && tcp->serverAddress().toString() != setting(k)) ||
                            (k == "port" && tcp->serverPort() != cfg(k))))
                    out << " · ожидает sudo pis restart";
                out << "\n";
            }
    } else if (name == "pause" || name == "resume") {
        bool pause = name == "pause";
        if (paused() != pause) {
            auto when = QDateTime::currentDateTimeUtc();
            for (auto j : rows("SELECT * FROM jobs WHERE reserved_sheets>0 AND stage='waiting'")) {
                if (pause)
                    update(
                        "jobs", str(j, "id"),
                        {{"queue_remaining_ms", qMax<qint64>(0, when.msecsTo(dt(str(j, "queue_deadline"))))},
                         {"queue_deadline", QJsonValue()}});
                else
                    update("jobs", str(j, "id"),
                           {{"queue_remaining_ms", QJsonValue()},
                            {"queue_deadline", stamp(when.addMSecs(num(j, "queue_remaining_ms")))}});
            }
            set("paused", pause ? "1" : "0");
        }
        out << (pause ? "Печать приостановлена." : "Печать возобновлена.");
    } else if (name == "printer" || name == "simulate") {
        if (!arg.isEmpty()) {
            require(!active() && !scalar("SELECT 1 FROM jobs WHERE cups_reconciliation_pending=1").toBool(),
                    "Есть активные задания или сверка CUPS. Проверьте sudo pis queue.");
            if (name == "simulate") {
                require(arg == "on" || arg == "off", "Укажите on или off.");
                set("mode", arg == "on" ? "simulation" : "real");
            } else {
                set("printer", arg);
                device = {};
            }
        }
        auto p = printer();
        out << "Режим " << mode() << " · очередь " << setting("printer") << " · " << str(p, "state")
            << " · двусторонняя печать " << (p["duplexSupported"].toBool() ? "да" : "нет") << " "
            << str(p, "reason");
        for (auto j : rows("SELECT * FROM jobs WHERE cups_reconciliation_pending=1"))
            out << "\nСверка № " << num(j, "seq") << " · CUPS " << val(j["cups_id"]) << " · "
                << str(j, "reason");
    } else if (name == "register" || name == "update" || name == "remove") {
        if (name != "register")
            require(!pc.isEmpty(), "ПК не найден. Проверьте sudo pis computers.");
        auto ip = name == "register" ? arg : str(a, "ip");
        auto alias = str(a, "alias");
        require(!alias.contains(QRegularExpression("[\\x00-\\x1f\\x7f]")), "Проверьте псевдоним.");
        if (name == "register" || a.contains("ip")) {
            require(ipValid(ip), "Укажите корректный IP.");
            require(!scalar("SELECT id FROM computers WHERE ip=? AND deleted_at IS NULL AND id!=?", {ip, n})
                         .isValid(),
                    "IP уже зарегистрирован.");
        }
        if (name == "remove" || (a.contains("ip") && str(pc, "ip") != ip))
            require(!active(n), QString("Активных заданий — %1. Проверьте sudo pis queue --computer %2")
                                    .arg(active(n))
                                    .arg(n));
        if (name == "register") {
            n = insert("computers", {{"ip", ip},
                                     {"alias", alias.isNull() ? QString("") : alias},
                                     {"created_at", stamp()},
                                     {"updated_at", stamp()}});
        } else if (name == "remove") {
            auto rev = digest(json(pc));
            if (!a.contains("yes")) {
                if (!a.contains("revision"))
                    return {{"confirm", "Снять регистрацию " + pcLabel(pc) + "?"}, {"revision", rev}};
                require(rev == str(a, "revision"), "Запись изменилась. Проверьте ПК заново.");
            }
            update("computers", arg, {{"deleted_at", stamp()}, {"updated_at", stamp()}});
        } else {
            Obj change{{"updated_at", stamp()}};
            if (a.contains("ip"))
                change["ip"] = ip;
            if (a.contains("alias"))
                change["alias"] = alias;
            update("computers", arg, change);
        }
        out << pcLabel(one("SELECT * FROM computers WHERE id=?", {n}))
            << (name == "remove" ? " · регистрация снята" : " · зарегистрирован");
    } else if (name == "computers" && !n) {
        out << "ID   IP   Псевдоним   Сутки   Неделя   Активные\n";
        for (auto c : rows("SELECT * FROM computers WHERE deleted_at IS NULL ORDER BY id LIMIT ? OFFSET ?",
                           {count, offset}))
            out << pcLabel(c) << "   " << val(c["daily"]) << "   " << val(c["weekly"]) << "   "
                << active(num(c, "id")) << "\n";
        out << pageInfo(a, scalar("SELECT count(*) FROM computers WHERE deleted_at IS NULL").toInt());
    } else if (name == "limits" || name == "computers") {
        require(!n || !pc.isEmpty(), "ПК не зарегистрирован. Проверьте ID.");
        for (QString k : {"daily", "weekly"})
            if (a.contains(k)) {
                auto v = str(a, k);
                require((n && v == "default") || (QRegularExpression("^[0-9]+$").match(v).hasMatch() &&
                                                  v.toLongLong() >= 0 && v.size() <= 15),
                        "Укажите целое число от нуля или default для отдельного ПК.");
                update(n ? "computers" : "limits", n ? arg : "1",
                       {{k, v == "default" ? QJsonValue() : QJsonValue(v.toLongLong())},
                        {"updated_at", stamp()}});
            }
        if (!n) {
            auto l = one("SELECT * FROM limits");
            out << "Общие лимиты на ПК · сутки " << num(l, "daily") << " · неделя " << num(l, "weekly")
                << " листов";
        } else {
            pc = one("SELECT * FROM computers WHERE id=?", {n});
            auto l = allowance(n);
            out << pcLabel(pc) << " · активно " << active(n) << " · " << mode()
                << "\nПериод   Лимит   Списано   В резерве   Доступно   Источник   Обновление МСК\n";
            for (QString k : {"daily", "weekly"})
                out << (k == "daily" ? "Сутки" : "Неделя") << "   " << num(l, k + "Limit") << "   "
                    << num(l, k + "Used") << "   " << num(l, k + "Reserved") << "   "
                    << num(l, k + "Available") << "   " << (pc[k].isNull() ? "Общий" : "Индивидуальный")
                    << "   " << local(str(l, k + "ResetsAt")) << "\n";
        }
    } else if (name == "adjust") {
        auto j = one("SELECT * FROM jobs WHERE seq=? AND mode=?", {n, mode()});
        require(!j.isEmpty(), "Нет задания в этом режиме.");
        auto id = num(j, "computer_id");
        auto before = allowance(id);
        adjust(j, num(a, "sheets"), str(a, "reason"), true);
        auto after = allowance(id);
        out << "Задание № " << n << " · итог " << num(a, "sheets") << " · доступно за сутки "
            << num(before, "dailyAvailable") << " → " << num(after, "dailyAvailable") << " · за неделю "
            << num(before, "weeklyAvailable") << " → " << num(after, "weeklyAvailable");
    } else if (name == "cancel") {
        auto list =
            rows("SELECT * FROM jobs WHERE mode=? AND reserved_sheets>0 AND (?=0 OR seq=?) ORDER BY seq",
                 {mode(), n, n});
        require(!n || !list.isEmpty(), "Нет активного задания с таким номером.");
        if (list.isEmpty())
            return output("Нет активных заданий PrintIS");
        if (!n && !a.contains("yes"))
            return {{"confirm", QString("Активных %1, ожидают %2, переданы в обработку %3. Часть листов "
                                        "могла выйти. Отменить все?")
                                    .arg(list.size())
                                    .arg(position())
                                    .arg(list.size() - position())}};
        QStringList pending;
        int done = 0;
        for (auto j : list) {
            auto r = cancel(j, "Отмена администратором");
            if (r.status == 202)
                pending << val(j["seq"]);
            else
                ++done;
        }
        out << "Выбрано " << list.size() << " · отменено " << done
            << " · уже завершилось 0 · ожидается подтверждение " << pending.size() << " · ошибка 0";
        if (n)
            out << " · задание № " << n;
        if (!pending.isEmpty())
            out << " · № " << pending.join(", ");
    } else
        require(false, "Неизвестная команда. Выполните sudo pis help.");
    tx.finish();
    return output(t.trimmed());
}
} // namespace printis
