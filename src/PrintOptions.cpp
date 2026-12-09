#include "PrintOptions.h"

#include <QPdfDocument>
#include <QUuid>

namespace printis {

bool PrintOptions::valid() const
{
    return !fileName.trimmed().isEmpty() && fileName.size() <= 255
        && pages > 0 && pages <= 100000 && copies >= 1 && copies <= 999
        && rangeError().isEmpty();
}

QString PrintOptions::rangeError() const
{
    if ((first == 0 && last == 0) || (first >= 1 && last >= first && last <= pages))
        return {};
    if (first > last && last >= 1)
        return "Первая страница должна быть меньше последней или совпадать с ней. Исправьте диапазон.";
    if (first >= 1 && last > pages)
        return QString("Указаны страницы %1–%2, а в PDF только %3. Исправьте диапазон.")
            .arg(first).arg(last).arg(pages);
    return QString("Укажите диапазон от 1 до %1.").arg(pages);
}

int PrintOptions::sheets() const
{
    const int selected = first == 0 ? pages : last - first + 1;
    return (duplex ? (selected + 1) / 2 : selected) * copies;
}

QJsonObject PrintOptions::json() const
{
    return {{"fileName", fileName}, {"pages", pages}, {"first", first},
            {"last", last}, {"copies", copies}, {"duplex", duplex}};
}

PrintOptions PrintOptions::fromJson(const QJsonObject &object)
{
    PrintOptions result{object.value("fileName").toString(), object.value("pages").toInt(),
                        object.value("first").toInt(-1), object.value("last").toInt(-1),
                        object.value("copies").toInt(), object.value("duplex").toBool()};
    if (!object.value("duplex").isBool())
        result.pages = 0;
    return result;
}

int pdfPageCount(const QString &path)
{
    QPdfDocument document(nullptr);
    if (document.load(path) != QPdfDocument::Error::None)
        return 0;
    return document.status() == QPdfDocument::Status::Ready ? document.pageCount() : 0;
}

QString normalizedIp(const QHostAddress &address)
{
    bool ipv4 = false;
    const auto value = address.toIPv4Address(&ipv4);
    return ipv4 ? QHostAddress(value).toString() : address.toString();
}

QString newId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QString statusLabel(const QString &status)
{
    if (status == "queued") return "В очереди";
    if (status == "printing") return "Печатается";
    if (status == "fault") return "Ожидает устранения сбоя";
    if (status == "completed") return "Напечатано";
    if (status == "submitted") return "Отправлено на печать";
    if (status == "simulated") return "Завершено (имитация)";
    if (status == "canceled") return "Отменено";
    if (status == "failed") return "Ошибка печати";
    if (status == "rejected") return "Отклонено";
    return status;
}

QString quotaMessage(qint64 required, qint64 daily, qint64 weekly)
{
    return QString("Требуется листов — %1. Доступно сегодня — %2. Остаток на этой неделе — %3. "
                   "Уменьшите диапазон или число копий.").arg(required).arg(daily).arg(weekly);
}

}
