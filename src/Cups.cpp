#include "Cups.h"

#include <QDir>
#include <QFile>
#include <QStringList>
#include <QUrlQuery>
#include <cups/cups.h>
#include <memory>

namespace printis {
namespace {

using Response = std::unique_ptr<ipp_t, decltype(&ippDelete)>;

ipp_t *request(ipp_op_t operation, const QByteArray &uri)
{
    auto *data = ippNewRequest(operation);
    ippAddString(data, IPP_TAG_OPERATION, IPP_TAG_URI, "printer-uri", nullptr, uri.constData());
    ippAddString(data, IPP_TAG_OPERATION, IPP_TAG_NAME, "requesting-user-name", nullptr, cupsUser());
    return data;
}

Response send(const QByteArray &socket, const QByteArray &resource, ipp_t *data, const QString &file = {})
{
    std::unique_ptr<http_t, decltype(&httpClose)> connection(
        httpConnect2(socket.constData(), 0, nullptr, AF_UNSPEC, HTTP_ENCRYPTION_NEVER, 1, 1500, nullptr),
        &httpClose);
    if (!connection) {
        ippDelete(data);
        return {nullptr, &ippDelete};
    }
    httpSetTimeout(connection.get(), 5.0, nullptr, nullptr);
    return {file.isEmpty() ? cupsDoRequest(connection.get(), data, resource.constData())
                           : cupsDoFileRequest(connection.get(), data, resource.constData(),
                                               QFile::encodeName(file).constData()),
            &ippDelete};
}

bool successful(const Response &response)
{
    return response && ippGetStatusCode(response.get()) < IPP_STATUS_ERROR_BAD_REQUEST;
}

QStringList values(ipp_attribute_t *attribute)
{
    QStringList result;
    for (int i = 0; attribute && i < ippGetCount(attribute); ++i)
        result.append(QString::fromUtf8(ippGetString(attribute, i, nullptr)));
    return result;
}

void requestedJobAttributes(ipp_t *data)
{
    const char *names[] = {"job-id",
                           "job-name",
                           "job-state",
                           "job-state-reasons",
                           "time-at-processing",
                           "job-media-sheets-completed"};
    ippAddStrings(data, IPP_TAG_OPERATION, IPP_TAG_KEYWORD, "requested-attributes",
                  sizeof(names) / sizeof(*names), nullptr, names);
}

void readAttribute(CupsJob &job, ipp_attribute_t *attribute)
{
    const QByteArray name = ippGetName(attribute);
    if (name == "job-id")
        job.id = ippGetInteger(attribute, 0);
    else if (name == "job-state")
        job.state = ippGetInteger(attribute, 0);
    else if (name == "job-name")
        job.name = QString::fromUtf8(ippGetString(attribute, 0, nullptr));
    else if (name == "job-state-reasons")
        job.reasons = values(attribute).join(", ");
    else if (name == "time-at-processing")
        job.started = ippGetInteger(attribute, 0) > 0;
    else if (name == "job-media-sheets-completed" && ippGetValueTag(attribute) == IPP_TAG_INTEGER)
        job.sheets = ippGetInteger(attribute, 0);
}

QString printerFault(const QStringList &reasons, int state)
{
    QStringList faults;
    for (const auto &reason : reasons) {
        if (reason.startsWith("media-empty") || reason.startsWith("media-needed"))
            return "Добавьте бумагу в принтер.";
        if (reason.startsWith("media-jam"))
            return "Замятие бумаги. Проверьте принтер.";
        for (const auto *prefix :
             {"door-open", "cover-open", "offline", "toner-empty", "marker-supply-empty"}) {
            if (reason.startsWith(prefix)) {
                faults.append(reason);
                break;
            }
        }
    }
    if (!faults.isEmpty())
        return "Проверьте принтер. CUPS сообщает " + faults.join(", ") + ".";
    return state == IPP_PSTATE_STOPPED ? QString("Очередь CUPS остановлена. Обратитесь к администратору.")
                                       : QString{};
}

// A local USB queue can remain idle when the device has been unplugged.
// Check the Linux USB bus without opening the printer or claiming its interface.
bool missingUsbPrinter(const QString &uri)
{
    const QUrl device(uri);
    if (device.scheme() != "usb")
        return false;
    const QDir bus("/sys/bus/usb/devices");
    if (!bus.isReadable())
        return false;
    auto read = [](QString path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readLine()).trimmed() : QString();
    };
    const auto serial = QUrlQuery(device).queryItemValue("serial", QUrl::FullyDecoded);
    const auto model = device.path(QUrl::FullyDecoded).mid(1);
    for (const auto &entry : bus.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        auto base = bus.filePath(entry);
        if (entry.contains(':')) {
            if (read(base + "/bInterfaceClass") != "07")
                continue;
            base = bus.filePath(entry.section(':', 0, 0));
            const auto actual = read(base + "/serial");
            if (serial.isEmpty() || actual.isEmpty() || actual == serial)
                return false;
        } else if ((!model.isEmpty() && read(base + "/product").contains(model, Qt::CaseInsensitive)) ||
                   (!serial.isEmpty() && read(base + "/serial") == serial))
            return false;
    }
    return true;
}

} // namespace

QString Printer::validate(const PrintOptions &options) const
{
    if (!available)
        return error.isEmpty() ? QString("Очередь печати пока недоступна.") : error;
    if (options.duplex && !duplex)
        return QString("Для принтера%1 недоступна двусторонняя печать с переворотом по длинному краю. "
                       "Снимите галочку «Двусторонняя печать» и снова нажмите «Печать».")
            .arg(name.isEmpty() ? QString{} : " «" + name + "»");
    if (options.copies > maxCopies)
        return QString("Принтер принимает до %1 копий. Уменьшите число копий.").arg(maxCopies);
    if (options.first && !ranges)
        return "Очередь печати не поддерживает диапазон страниц. Выберите «Все страницы».";
    return {};
}

Cups::Cups(QString queue, QString socket)
    : socket_(socket.toUtf8()), resource_("/printers/" + queue.toUtf8()), uri_("ipp://localhost" + resource_)
{
}

Printer Cups::printer() const
{
    auto *data = request(IPP_OP_GET_PRINTER_ATTRIBUTES, uri_);
    const char *names[] = {"sides-supported", "copies-supported",      "page-ranges-supported",
                           "printer-state",   "printer-state-reasons", "printer-is-accepting-jobs",
                           "printer-info",    "printer-name",          "device-uri"};
    ippAddStrings(data, IPP_TAG_OPERATION, IPP_TAG_KEYWORD, "requested-attributes",
                  sizeof(names) / sizeof(*names), nullptr, names);
    const auto response = send(socket_, resource_, data);
    Printer printer;
    if (!successful(response)) {
        printer.error = "Не удалось получить возможности настроенной очереди CUPS.";
        return printer;
    }
    auto *attributes = response.get();
    printer.reachable = true;
    printer.state = ippGetInteger(ippFindAttribute(attributes, "printer-state", IPP_TAG_ENUM), 0);
    printer.name = values(ippFindAttribute(attributes, "printer-info", IPP_TAG_ZERO)).value(0);
    if (printer.name.isEmpty())
        printer.name = values(ippFindAttribute(attributes, "printer-name", IPP_TAG_NAME)).value(0);
    auto *accepting = ippFindAttribute(attributes, "printer-is-accepting-jobs", IPP_TAG_BOOLEAN);
    printer.available = !accepting || ippGetBoolean(accepting, 0);
    printer.error = "Очередь CUPS отклонила приём новых заданий.";
    printer.duplex = values(ippFindAttribute(attributes, "sides-supported", IPP_TAG_KEYWORD))
                         .contains("two-sided-long-edge");
    printer.ranges = ippGetBoolean(ippFindAttribute(attributes, "page-ranges-supported", IPP_TAG_BOOLEAN), 0);
    int upper = 0;
    if (auto *copies = ippFindAttribute(attributes, "copies-supported", IPP_TAG_RANGE)) {
        ippGetRange(copies, 0, &upper);
        printer.maxCopies = qMax(1, upper);
    }
    printer.fault =
        printerFault(values(ippFindAttribute(attributes, "printer-state-reasons", IPP_TAG_KEYWORD)),
                     ippGetInteger(ippFindAttribute(attributes, "printer-state", IPP_TAG_ENUM), 0));
    if (printer.fault.isEmpty() &&
        missingUsbPrinter(values(ippFindAttribute(attributes, "device-uri", IPP_TAG_URI)).value(0)))
        printer.fault = "USB-принтер не обнаружен. Проверьте питание и подключение.";
    return printer;
}

Submission Cups::submitHeld(const QString &name, const QString &path, const PrintOptions &options) const
{
    auto *data = request(IPP_OP_PRINT_JOB, uri_);
    const auto title = name.toUtf8();
    ippAddString(data, IPP_TAG_OPERATION, IPP_TAG_NAME, "job-name", nullptr, title.constData());
    ippAddString(data, IPP_TAG_OPERATION, IPP_TAG_MIMETYPE, "document-format", nullptr, "application/pdf");
    ippAddBoolean(data, IPP_TAG_OPERATION, "ipp-attribute-fidelity", 1);

    ippAddInteger(data, IPP_TAG_JOB, IPP_TAG_INTEGER, "copies", options.copies);
    ippAddInteger(data, IPP_TAG_JOB, IPP_TAG_INTEGER, "number-up", 1);
    ippAddString(data, IPP_TAG_JOB, IPP_TAG_KEYWORD, "sides", nullptr,
                 options.duplex ? "two-sided-long-edge" : "one-sided");
    ippAddString(data, IPP_TAG_JOB, IPP_TAG_KEYWORD, "job-hold-until", nullptr, "indefinite");
    ippAddString(data, IPP_TAG_JOB, IPP_TAG_NAME, "job-sheets", nullptr, "none");
    if (options.copies > 1)
        ippAddString(data, IPP_TAG_JOB, IPP_TAG_KEYWORD, "multiple-document-handling", nullptr,
                     "separate-documents-collated-copies");
    if (options.first)
        ippAddRange(data, IPP_TAG_JOB, "page-ranges", options.first, options.last);

    const auto response = send(socket_, resource_, data, path);
    if (successful(response))
        return {ippGetInteger(ippFindAttribute(response.get(), "job-id", IPP_TAG_INTEGER), 0), false, {}};
    if (response) {
        const auto code = ippGetStatusCode(response.get());
        if (code >= IPP_STATUS_ERROR_BAD_REQUEST && code < IPP_STATUS_ERROR_INTERNAL)
            return {0, true, QString::fromUtf8(ippErrorString(code))};
    }
    return {};
}

std::optional<CupsJob> Cups::findJob(int id) const
{
    auto *data = request(IPP_OP_GET_JOB_ATTRIBUTES, uri_);
    ippAddInteger(data, IPP_TAG_OPERATION, IPP_TAG_INTEGER, "job-id", id);
    requestedJobAttributes(data);
    const auto response = send(socket_, resource_, data);
    if (!successful(response))
        return std::nullopt;
    CupsJob job;
    for (auto *attribute = ippFirstAttribute(response.get()); attribute;
         attribute = ippNextAttribute(response.get()))
        readAttribute(job, attribute);
    return job.id == id ? std::optional<CupsJob>(job) : std::nullopt;
}

std::optional<QList<CupsJob>> Cups::findByName(const QString &name) const
{
    auto *data = request(IPP_OP_GET_JOBS, uri_);
    ippAddString(data, IPP_TAG_OPERATION, IPP_TAG_KEYWORD, "which-jobs", nullptr, "all");
    requestedJobAttributes(data);
    const auto response = send(socket_, resource_, data);
    if (!successful(response))
        return std::nullopt;

    QList<CupsJob> matches;
    CupsJob job;
    for (auto *attribute = ippFirstAttribute(response.get()); attribute;
         attribute = ippNextAttribute(response.get())) {
        if (ippGetGroupTag(attribute) == IPP_TAG_JOB) {
            readAttribute(job, attribute);
        } else {
            if (job.id && (name.isEmpty() || job.name == name))
                matches.append(job);
            job = {};
        }
    }
    if (job.id && (name.isEmpty() || job.name == name))
        matches.append(job);
    return matches;
}

void Cups::release(int id) const
{
    auto *data = request(IPP_OP_RELEASE_JOB, uri_);
    ippAddInteger(data, IPP_TAG_OPERATION, IPP_TAG_INTEGER, "job-id", id);
    send(socket_, resource_, data);
}

void Cups::cancel(int id) const
{
    auto *data = request(IPP_OP_CANCEL_JOB, uri_);
    ippAddInteger(data, IPP_TAG_OPERATION, IPP_TAG_INTEGER, "job-id", id);
    send(socket_, resource_, data);
}

} // namespace printis
