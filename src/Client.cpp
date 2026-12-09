#include "PrintOptions.h"

#include <QApplication>
#include <QCheckBox>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <functional>
#include <iterator>
#include <optional>

namespace {

using namespace printis;

constexpr int detailsColumn = 4;
constexpr int jobIdColumn = 5;

QString abbreviatedId(const QString &id, const QString &previous, const QString &next)
{
    auto length = qMin<qsizetype>(6, id.size());
    while (length < id.size() && (previous.startsWith(id.left(length)) || next.startsWith(id.left(length))))
        ++length;
    return id.left(length);
}

struct PendingUpload {
    QByteArray pdf;
    QByteArray metadata;
    QByteArray key;
};

enum class Notice { Info, Warning, Error };

void setNotice(QLabel *label, const QString &text, Notice level = Notice::Info)
{
    const auto style = level == Notice::Error
        ? "color: #881919; background: #fce8e7; border: 1px solid #c75650;"
        : level == Notice::Warning
        ? "color: #653800; background: #fff1d2; border: 1px solid #c18323;"
        : "color: #173c60; background: #e7f2ff; border: 1px solid #779abb;";
    const QString sheet = QString(style) + "border-radius: 5px; padding: 8px;";
    if (label->styleSheet() != sheet)
        label->setStyleSheet(sheet);
    label->setText(text);
    label->setVisible(!text.isEmpty());
}

QString rejectionMessage(const QJsonObject &body)
{
    const auto code = body.value("code").toString();
    const auto reason = body.value("reason").toString("Ошибка сервера. Попробуйте ещё раз.");
    if (code == "limit") {
        return "Задание отклонено. "
            + quotaMessage(body.value("required").toInteger(), body.value("dailyAvailable").toInteger(),
                           body.value("weeklyAvailable").toInteger());
    }
    if (code == "unregistered")
        return "Печать недоступна. " + reason;
    return "Задание отклонено. " + reason;
}

QString limitDescription(const QJsonObject &limits, const QString &period)
{
    const auto available = limits.value(period + "Available");
    const auto limit = limits.value(period + "Limit");
    const auto resets = QDateTime::fromString(limits.value(period + "ResetsAt").toString(), Qt::ISODate);
    if (!available.isDouble() || !limit.isDouble() || !resets.isValid())
        return "—";
    return QString("Осталось %1 из %2 · обновление %3 МСК")
        .arg(available.toInteger()).arg(limit.toInteger()).arg(resets.toString("dd.MM.yyyy HH:mm"));
}

class Window : public QWidget {
public:
    Window();

private:
    using Callback = std::function<void(int, const QJsonObject &)>;
    void connectServer();
    void chooseFile();
    PrintOptions options() const;
    void updateEstimate();
    void startPrint();
    void upload();
    void refresh();
    void displayLimits(const QJsonObject &limits);
    void queryFinished();
    void displayJobs();
    void showFault(const QJsonObject &selected);
    void action(const QString &command);
    void updateButtons();
    void remember();
    void request(const QString &route, bool post, Callback callback, const QByteArray &body = {},
                 const QByteArray &key = {}, const QByteArray &metadata = {});

    QLineEdit *address_;
    QPushButton *connect_;
    QLabel *fileLabel_;
    QPushButton *choose_;
    QCheckBox *allPages_;
    QSpinBox *first_;
    QSpinBox *last_;
    QSpinBox *copies_;
    QCheckBox *duplex_;
    QLabel *estimate_;
    QPushButton *print_;
    QLabel *message_;
    QLabel *faultMessage_;
    QLabel *printerMessage_;
    QLabel *actionMessage_;
    QLabel *connection_;
    QLabel *dailyLimit_;
    QLabel *weeklyLimit_;
    QTableWidget *table_;
    QPushButton *wait_;
    QPushButton *cancel_;
    QPushButton *retry_;
    QPushButton *reportNoOutput_;
    QNetworkAccessManager network_;
    QTimer timer_;
    QUrl server_;
    QString path_;
    int pages_ = 0;
    bool submitting_ = false;
    bool refreshing_ = false;
    bool checkingJob_ = false;
    bool sendingAction_ = false;
    std::optional<PendingUpload> pending_;
    QMap<QString, QJsonObject> jobs_;
    QMap<QString, QByteArray> actionKeys_;
    QStringList activeIds_;
};

bool isActive(const QJsonObject &job)
{
    const auto status = job.value("status").toString();
    return status == "queued" || status == "printing" || status == "fault";
}

QString historyDescription(const QJsonObject &job)
{
    const auto status = job.value("status").toString();
    QString text;
    if (status == "fault" || status == "rejected" || status == "failed" || status == "canceled")
        text = job.value("reason").toString();
    if (job.value("cancel_requested").toInt() != 0)
        text = "Ожидается подтверждение отмены.";
    if (!job.value("user_reported_at").toString().isEmpty())
        text += " Пользователь сообщил, что листы не вышли.";
    if (job.value("charged").isDouble()) {
        const auto method = job.value("accounting").toString();
        QString suffix;
        if (method == "actual")
            suffix = " (фактически)";
        else if (method == "estimated")
            suffix = " (расчётно)";
        text += QString(" Списано: %1%2.").arg(job.value("charged").toInt()).arg(suffix);
    }
    return text.trimmed();
}

Window::Window()
{
    setWindowTitle("PrintIS — печать PDF");
    resize(920, 550);
    auto *layout = new QVBoxLayout(this);
    auto *serverRow = new QHBoxLayout;
    address_ = new QLineEdit(QSettings().value("server", "http://127.0.0.1:8443").toString());
    address_->setAccessibleName("Адрес сервера");
    connect_ = new QPushButton("Подключиться");
    serverRow->addWidget(new QLabel("Сервер"));
    serverRow->addWidget(address_, 1);
    serverRow->addWidget(connect_);
    layout->addLayout(serverRow);
    connection_ = new QLabel;
    connection_->setTextFormat(Qt::PlainText);
    layout->addWidget(connection_);

    auto *limits = new QGroupBox("Лимиты этого компьютера в листах");
    auto *limitsForm = new QFormLayout(limits);
    dailyLimit_ = new QLabel;
    weeklyLimit_ = new QLabel;
    for (auto *label : {dailyLimit_, weeklyLimit_}) {
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
    }
    limitsForm->addRow("Суточный", dailyLimit_);
    limitsForm->addRow("Недельный", weeklyLimit_);
    displayLimits({});
    layout->addWidget(limits);

    auto *fileRow = new QHBoxLayout;
    choose_ = new QPushButton("Выбрать PDF…");
    fileLabel_ = new QLabel("Файл не выбран");
    fileLabel_->setTextFormat(Qt::PlainText);
    fileRow->addWidget(choose_);
    fileRow->addWidget(fileLabel_, 1);
    layout->addLayout(fileRow);

    auto *form = new QFormLayout;
    allPages_ = new QCheckBox("Все страницы");
    allPages_->setChecked(true);
    first_ = new QSpinBox;
    first_->setAccessibleName("Первая страница");
    last_ = new QSpinBox;
    last_->setAccessibleName("Последняя страница");
    auto *range = new QHBoxLayout;
    range->addWidget(allPages_);
    range->addWidget(first_);
    range->addWidget(new QLabel("–"));
    range->addWidget(last_);
    range->addStretch();
    form->addRow("Страницы", range);
    copies_ = new QSpinBox;
    copies_->setRange(1, 999);
    form->addRow("Копии", copies_);
    duplex_ = new QCheckBox("Двусторонняя печать, переворот по длинному краю");
    form->addRow("Режим", duplex_);
    layout->addLayout(form);

    auto *sendRow = new QHBoxLayout;
    estimate_ = new QLabel;
    print_ = new QPushButton("Печать");
    sendRow->addWidget(estimate_, 1);
    sendRow->addWidget(print_);
    layout->addLayout(sendRow);
    message_ = new QLabel;
    message_->setObjectName("printMessage");
    message_->setTextFormat(Qt::PlainText);
    message_->setWordWrap(true);
    message_->hide();
    layout->addWidget(message_);

    faultMessage_ = new QLabel;
    faultMessage_->setObjectName("faultMessage");
    faultMessage_->setTextFormat(Qt::PlainText);
    faultMessage_->setWordWrap(true);
    faultMessage_->hide();
    layout->addWidget(faultMessage_);

    printerMessage_ = new QLabel;
    printerMessage_->setObjectName("printerMessage");
    printerMessage_->setTextFormat(Qt::PlainText);
    printerMessage_->setWordWrap(true);
    printerMessage_->hide();
    layout->addWidget(printerMessage_);

    table_ = new QTableWidget(0, jobIdColumn + 1);
    table_->setHorizontalHeaderLabels({"Файл", "Статус", "Время", "Листы", "Подробности", "ID"});
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(detailsColumn, QHeaderView::Stretch);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(table_, 1);
    auto *controls = new QHBoxLayout;
    wait_ = new QPushButton("Подождать");
    cancel_ = new QPushButton("Отменить");
    retry_ = new QPushButton("Повторить заново");
    reportNoOutput_ = new QPushButton("Не напечаталось");
    controls->addStretch();
    controls->addWidget(wait_);
    controls->addWidget(cancel_);
    controls->addWidget(retry_);
    controls->addWidget(reportNoOutput_);
    layout->addLayout(controls);
    actionMessage_ = new QLabel;
    actionMessage_->setTextFormat(Qt::PlainText);
    actionMessage_->setWordWrap(true);
    actionMessage_->hide();
    layout->addWidget(actionMessage_);

    connect(connect_, &QPushButton::clicked, this, [this] { connectServer(); });
    connect(address_, &QLineEdit::returnPressed, this, [this] { connectServer(); });
    connect(choose_, &QPushButton::clicked, this, [this] { chooseFile(); });
    connect(allPages_, &QCheckBox::toggled, this, [this] { updateEstimate(); });
    connect(duplex_, &QCheckBox::toggled, this, [this] { updateEstimate(); });
    for (auto *spin : {first_, last_, copies_})
        connect(spin, &QSpinBox::valueChanged, this, [this] { updateEstimate(); });
    connect(print_, &QPushButton::clicked, this, [this] { startPrint(); });
    connect(table_, &QTableWidget::itemSelectionChanged, this, [this] { updateButtons(); });
    connect(wait_, &QPushButton::clicked, this, [this] {
        setNotice(actionMessage_, "Задание остаётся в очереди. Устраните причину сбоя, чтобы печать продолжилась.");
        refresh();
    });
    connect(cancel_, &QPushButton::clicked, this, [this] { action("cancel"); });
    connect(retry_, &QPushButton::clicked, this, [this] { action("retry"); });
    connect(reportNoOutput_, &QPushButton::clicked, this, [this] { action("report-no-output"); });
    connect(&timer_, &QTimer::timeout, this, [this] { refresh(); });
    timer_.start(2000);
    connectServer();
    updateEstimate();
}

void Window::connectServer()
{
    if (submitting_ || pending_ || sendingAction_)
        return;
    auto server = QUrl(address_->text().trimmed(), QUrl::StrictMode);
    const bool loopback = server.host() == "localhost" || QHostAddress(server.host()).isLoopback();
    if (!server.isValid() || server.host().isEmpty() || !server.userInfo().isEmpty()
        || server.hasQuery() || server.hasFragment()
        || (!server.path().isEmpty() && server.path() != "/")
        || (server.scheme() != "https" && !(server.scheme() == "http" && loopback))) {
        connection_->setText("Введите адрес вида https://IP:8443. HTTP доступен для локальной отладки.");
        return;
    }
    server.setPath({});
    if (server != server_) {
        server_ = server;
        displayLimits({});
        setNotice(message_, {});
        setNotice(actionMessage_, {});
        setNotice(printerMessage_, {});
        jobs_.clear();
        activeIds_ = QSettings().value("tracked/" + server_.toString()).toStringList();
        for (const auto &id : activeIds_)
            jobs_[id] = {};
        actionKeys_.clear();
        refreshing_ = false;
        checkingJob_ = false;
        QSettings().setValue("server", server_.toString());
        displayJobs();
    }
    connection_->setText("Проверка соединения…");
    refresh();
    updateButtons();
}

void Window::chooseFile()
{
    const auto selected = QFileDialog::getOpenFileName(this, "Выберите PDF", {}, "PDF (*.pdf)");
    if (selected.isEmpty())
        return;
    const auto count = pdfPageCount(selected);
    path_ = selected;
    pages_ = count;
    fileLabel_->setText(QFileInfo(path_).fileName());
    first_->setRange(1, qMax(1, pages_));
    last_->setRange(1, qMax(1, pages_));
    first_->setValue(1);
    last_->setValue(qMax(1, pages_));
    if (count <= 0)
        setNotice(message_, "PDF не удалось открыть. Выберите другой файл.", Notice::Error);
    updateEstimate();
}

PrintOptions Window::options() const
{
    return {QFileInfo(path_).fileName(), pages_, allPages_->isChecked() ? 0 : first_->value(),
            allPages_->isChecked() ? 0 : last_->value(), copies_->value(), duplex_->isChecked()};
}

void Window::updateEstimate()
{
    const auto parameters = options();
    estimate_->setText(parameters.valid() ? QString("Потребуется листов: %1").arg(parameters.sheets())
                                          : QString("Потребуется листов: —"));
    updateButtons();
}

void Window::startPrint()
{
    if (pending_) {
        upload();
        return;
    }
    const auto parameters = options();
    if (!parameters.valid()) {
        const auto range = parameters.rangeError();
        setNotice(message_, range.isEmpty() ? QString("Проверьте имя и число страниц PDF.") : range,
                  Notice::Error);
        return;
    }
    const auto json = QJsonDocument(parameters.json()).toJson(QJsonDocument::Compact);
    const auto key = newId().toLatin1();
    QFile file(path_);
    if (!file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > maxPdfBytes) {
        setNotice(message_, "Проверьте доступность файла. Максимальный размер PDF — 20 МиБ.", Notice::Error);
        return;
    }
    auto bytes = file.read(maxPdfBytes + 1);
    if (bytes.isEmpty() || bytes.size() > maxPdfBytes || file.error() != QFileDevice::NoError) {
        setNotice(message_, "PDF не удалось прочитать или он превышает 20 МиБ.", Notice::Error);
        return;
    }
    submitting_ = true;
    setNotice(message_, "Проверяем параметры и лимиты…");
    updateButtons();
    request("/print-checks", true, [this, key, json, bytes = std::move(bytes)](int status, const QJsonObject &body) {
        if (status != 200 || !body.value("allowed").toBool()) {
            submitting_ = false;
            const auto text = status == 0
                ? QString("Сервер недоступен. Проверьте подключение и снова нажмите «Печать».")
                : rejectionMessage(body);
            setNotice(message_, text, Notice::Error);
            updateButtons();
            return;
        }
        pending_ = PendingUpload{bytes, json.toBase64(QByteArray::Base64UrlEncoding
                                                     | QByteArray::OmitTrailingEquals), key};
        upload();
    }, json, key);
}

void Window::upload()
{
    submitting_ = true;
    setNotice(message_, "Отправляем PDF…");
    updateButtons();
    request("/jobs", true, [this](int status, const QJsonObject &body) {
        submitting_ = false;
        const auto job = body.value("job").toObject();
        const auto id = job.value("id").toString();
        if (status == 201 && !id.isEmpty()) {
            pending_.reset();
            jobs_[id] = job;
            setNotice(message_, "Задание принято. Оно появилось в таблице.");
            remember();
            displayJobs();
            refresh();
        } else if (body.contains("attemptId") || (status >= 400 && status < 500 && status != 429)) {
            pending_.reset();
            setNotice(message_, rejectionMessage(body), Notice::Error);
        } else {
            setNotice(message_, "Сервер мог принять задание. Нажмите «Повторить отправку», "
                                 "чтобы проверить ту же попытку без создания дубликата.", Notice::Warning);
        }
        updateButtons();
    }, pending_->pdf, pending_->key, pending_->metadata);
}

void Window::refresh()
{
    if (!server_.isValid() || server_.isEmpty() || refreshing_)
        return;
    refreshing_ = true;
    request("/jobs?active=true", false, [this](int status, const QJsonObject &body) {
        refreshing_ = false;
        if (status != 200) {
            displayLimits({});
            setNotice(printerMessage_, {});
            connection_->setText(body.value("reason").toString("Сервер недоступен."));
            return;
        }
        connection_->setText("Подключено к " + server_.toString());
        displayLimits(body.value("limits").toObject());
        const auto warning = body.value("printerWarning").toString();
        setNotice(printerMessage_, warning.isEmpty() ? QString{} : "Состояние принтера. " + warning
                  + " Проверьте последние задания.", Notice::Warning);
        for (const auto &value : body.value("recent").toArray()) {
            const auto job = value.toObject();
            jobs_[job.value("id").toString()] = job;
        }
        activeIds_.clear();
        for (const auto &value : body.value("jobs").toArray()) {
            const auto job = value.toObject();
            const auto id = job.value("id").toString();
            activeIds_.append(id);
            jobs_[id] = job;
        }
        remember();
        displayJobs();
        queryFinished();
    });
}

void Window::displayLimits(const QJsonObject &limits)
{
    dailyLimit_->setText(limitDescription(limits, "daily"));
    weeklyLimit_->setText(limitDescription(limits, "weekly"));
}

void Window::queryFinished()
{
    if (checkingJob_)
        return;
    for (auto it = jobs_.cbegin(); it != jobs_.cend(); ++it) {
        const auto id = it.key();
        if (activeIds_.contains(id) || (!it.value().isEmpty() && !isActive(it.value())))
            continue;
        checkingJob_ = true;
        request("/jobs/" + id, false, [this, id](int status, const QJsonObject &body) {
            checkingJob_ = false;
            if (status == 200) {
                const auto job = body.value("job").toObject();
                jobs_[id] = job;
                const auto replacement = job.value("replacement").toObject();
                if (!replacement.isEmpty()) {
                    jobs_[replacement.value("id").toString()] = replacement;
                    if (replacement.value("status").toString() == "rejected")
                        setNotice(actionMessage_, "Повтор отклонён. " + replacement.value("reason").toString(),
                                  Notice::Error);
                    else
                        setNotice(actionMessage_, "Повтор принят. Новое задание появилось в таблице.");
                }
            } else if (status == 404) {
                jobs_.remove(id);
            }
            remember();
            displayJobs();
        });
        return;
    }
}

void Window::displayJobs()
{
    struct Row {
        QMap<QString, QJsonObject>::const_iterator job;
        QString shortId;
        QDateTime changed;
    };
    QList<Row> rows;
    rows.reserve(jobs_.size());
    for (auto it = jobs_.cbegin(); it != jobs_.cend(); ++it) {
        // Adjacent keys in the ID map determine the unique prefix, regardless of display order.
        const auto next = std::next(it);
        const auto previousId = it == jobs_.cbegin() ? QString{} : std::prev(it).key();
        const auto nextId = next == jobs_.cend() ? QString{} : next.key();
        rows.append(Row{it, abbreviatedId(it.key(), previousId, nextId),
                        QDateTime::fromString(it.value().value("status_changed_at").toString(), Qt::ISODateWithMs)});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row &left, const Row &right) {
        if (left.changed.isValid() != right.changed.isValid())
            return left.changed.isValid();
        return left.changed.isValid() && left.changed > right.changed;
    });

    const auto *item = table_->item(table_->currentRow(), jobIdColumn);
    const auto selected = item ? item->data(Qt::UserRole).toString() : QString{};
    const QSignalBlocker blockSelection(table_);
    table_->setRowCount(rows.size());
    int index = 0;
    int selectedRow = -1;
    for (const auto &row : rows) {
        const auto &job = row.job.value();
        const auto time = row.changed.isValid() ? row.changed.toLocalTime().toString("dd.MM.yyyy HH:mm:ss")
                                                : QString("—");
        const QStringList values{job.value("file_name").toString(),
                                 statusLabel(job.value("status").toString("Уточняется")),
                                 time,
                                 job.value("sheets").isDouble() ? QString::number(job.value("sheets").toInt()) : "—",
                                 historyDescription(job), row.shortId};
        for (int column = 0; column < values.size(); ++column)
            table_->setItem(index, column, new QTableWidgetItem(values.at(column)));
        auto *idItem = table_->item(index, jobIdColumn);
        idItem->setData(Qt::UserRole, row.job.key());
        idItem->setToolTip(row.job.key());
        if (row.job.key() == selected)
            selectedRow = index;
        ++index;
    }
    if (selectedRow >= 0)
        table_->selectRow(selectedRow);
    else
        table_->setCurrentCell(-1, -1);
    updateButtons();
}

void Window::showFault(const QJsonObject &selected)
{
    auto fault = selected;
    if (fault.value("status").toString() != "fault") {
        fault = {};
        for (const auto &id : activeIds_) {
            const auto job = jobs_.value(id);
            if (job.value("status").toString() == "fault") {
                fault = job;
                break;
            }
        }
    }
    if (fault.isEmpty()) {
        setNotice(faultMessage_, {});
        return;
    }
    const auto reason = fault.value("reason").toString("Проверьте принтер.");
    setNotice(faultMessage_, "Печать приостановлена. " + reason + " Задание остаётся в очереди.", Notice::Warning);
}

void Window::action(const QString &command)
{
    const auto *item = table_->item(table_->currentRow(), jobIdColumn);
    if (!item || sendingAction_)
        return;
    const auto id = item->data(Qt::UserRole).toString();
    const auto operation = id + "/" + command;
    if (!actionKeys_.contains(operation))
        actionKeys_[operation] = newId().toLatin1();
    sendingAction_ = true;
    updateButtons();
    const bool report = command == "report-no-output";
    request("/jobs/" + operation, true, [this, id, operation, report](int status, const QJsonObject &body) {
        sendingAction_ = false;
        if (status > 0 && status < 500)
            actionKeys_.remove(operation);
        if (status == (report ? 200 : 202)) {
            jobs_[id] = body.value("job").toObject();
            setNotice(actionMessage_, report ? "Отметка сохранена в истории задания."
                                             : "Запрос принят. Сервис ожидает подтверждения отмены.");
            displayJobs();
            refresh();
        } else {
            setNotice(actionMessage_, body.value("reason").toString("Сервер не ответил."), Notice::Error);
        }
        updateButtons();
    }, {}, actionKeys_.value(operation));
}

void Window::updateButtons()
{
    const bool canEdit = !submitting_ && !pending_;
    address_->setEnabled(canEdit && !sendingAction_);
    connect_->setEnabled(canEdit && !sendingAction_);
    choose_->setEnabled(canEdit);
    allPages_->setEnabled(canEdit && pages_ > 0);
    first_->setEnabled(canEdit && pages_ > 0 && !allPages_->isChecked());
    last_->setEnabled(canEdit && pages_ > 0 && !allPages_->isChecked());
    copies_->setEnabled(canEdit);
    duplex_->setEnabled(canEdit);
    print_->setText(pending_ ? "Повторить отправку" : "Печать");
    print_->setEnabled(!server_.isEmpty() && !submitting_ && (pending_ || pages_ > 0));

    const auto *selected = table_->item(table_->currentRow(), jobIdColumn);
    const auto job = selected ? jobs_.value(selected->data(Qt::UserRole).toString()) : QJsonObject{};
    const bool enabled = !sendingAction_ && isActive(job) && job.value("cancel_requested").toInt() == 0;
    wait_->setEnabled(enabled && job.value("status").toString() == "fault");
    cancel_->setEnabled(enabled);
    retry_->setEnabled(enabled);
    reportNoOutput_->setEnabled(!sendingAction_ && job.value("status").toString() == "submitted"
                               && job.value("user_reported_at").toString().isEmpty());
    showFault(job);
}

void Window::remember()
{
    QStringList ids;
    for (auto it = jobs_.cbegin(); it != jobs_.cend(); ++it) {
        if (it.value().isEmpty() || isActive(it.value()))
            ids.append(it.key());
    }
    QSettings().setValue("tracked/" + server_.toString(), ids);
}

void Window::request(const QString &route, bool post, Callback callback, const QByteArray &body,
                     const QByteArray &key, const QByteArray &metadata)
{
    const auto base = server_;
    QNetworkRequest request(QUrl(base.toString() + "/api/v1" + route));
    request.setTransferTimeout(15000);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    if (post) {
        request.setRawHeader("Idempotency-Key", key);
        request.setHeader(QNetworkRequest::ContentTypeHeader, metadata.isEmpty() ? "application/json" : "application/pdf");
        if (!metadata.isEmpty())
            request.setRawHeader("X-PrintIS-Options", metadata);
    }
    auto *reply = post ? network_.post(request, body) : network_.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, base, callback = std::move(callback)] {
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto decoded = QJsonDocument::fromJson(reply->readAll());
        auto object = decoded.object();
        if (object.isEmpty())
            object["reason"] = reply->errorString();
        reply->deleteLater();
        if (server_ == base)
            callback(status, object);
    });
}

}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setOrganizationName("PrintIS");
    app.setApplicationName("PrintIS");
    Window window;
    window.show();
    return app.exec();
}
