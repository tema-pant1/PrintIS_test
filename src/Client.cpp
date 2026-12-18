#include "PrintOptions.h"
#include <QtWidgets>
#include <QtNetwork>
#ifdef Q_OS_WIN
#include <windows.h>
#endif
using namespace printis;
using Obj = QJsonObject;
using Callback = std::function<void(int, Obj)>;
static QByteArray encode(Obj o)
{
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}
static Obj decode(QByteArray b)
{
    return QJsonDocument::fromJson(b).object();
}
static QString text(Obj o, QString k)
{
    return o.value(k).toString();
}
static qint64 number(Obj o, QString k)
{
    return o.value(k).toInteger();
}
static bool address(QString ip, QString port)
{
    auto a = QHostAddress(ip);
    return a.protocol() == QAbstractSocket::IPv4Protocol && a.toString() == ip && !a.isMulticast() &&
           a != QHostAddress::AnyIPv4 && a != QHostAddress::Broadcast && port.toUInt() > 0 &&
           port.toUInt() < 65536 && QRegularExpression("^[0-9]+$").match(port).hasMatch();
}
static QString endpoint(QString ip, int port)
{
    return QString("http://%1:%2/api/v1/").arg(ip).arg(port);
}
static QString displayTime(QString t)
{
    return QDateTime::fromString(t, Qt::ISODate).toOffsetFromUtc(10800).toString("dd.MM.yyyy HH:mm");
}
static QString sizeLabel(qint64 bytes)
{
    return QLocale(QLocale::Russian)
        .formattedDataSize(bytes, 1, QLocale::DataSizeIecFormat)
        .replace("MiB", "МиБ")
        .replace("KiB", "КиБ")
        .replace("GiB", "ГиБ");
}
static QString maxError(int max)
{
    return QString("Достигнуто максимальное количество активных заданий (%1). Дождитесь завершения печати "
                   "одного из документов.")
        .arg(max);
}
static const QString mismatch = "Версия приложения не соответствует версии сервера.";
static const QString uncertain = "Сервер мог принять задание. Нажмите «Повторить отправку», чтобы проверить "
                                 "ту же попытку без создания дубликата.";
static const QString changed = "Документ был изменён. Выберите его заново.";
static const QString networkError = "Не удаётся подключиться к серверу. Выполняется повторное подключение.";
static int probe(QString ip, QString port, bool validateOnly)
{
    if (!address(ip, port))
        return 2;
    if (validateOnly)
        return 0;
    QNetworkAccessManager net;
    net.setProxy(QNetworkProxy::NoProxy);
    QNetworkRequest req(QUrl(endpoint(ip, port.toInt()) + "info"));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    auto r = net.get(req);
    QEventLoop loop;
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    QObject::connect(r, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    if (!r->isFinished() || r->error() != QNetworkReply::NoError)
        return 3;
    auto o = decode(r->readAll());
    if (o["name"] != "PrintIS")
        return 3;
    if (o["version"] != PRINTIS_VERSION)
        return 4;
    return o["registered"].toBool() ? 0 : 5;
}
class Client : public QWidget {
    QSettings prefs{"PrintIS", "Client"};
    QNetworkAccessManager net;
    QTimer timer;
    QProcess *reader = nullptr;
    QPointer<QNetworkReply> sending;
    QString ip, base, scope, path, hash, parent, expectedHash, upload, key, jobKey, stage;
    int port = 8080, epoch = 0, serial = 0, active = 0, maximum = 3, backoff = 5, retries = 0, page = 1;
    QString deferredAction;
    int connectSeconds = 5, requestSeconds = 10, idleSeconds = 30;
    bool online = false, busy = false, polling = false, reading = false, hasMore = false;
    qint64 size = 0, modified = 0;
    Obj info, meta;
    PrintOptions opt;
    QLabel *connection, *daily, *weekly, *file, *estimate, *message, *device, *detail;
    QSpinBox *first, *last, *copies;
    QCheckBox *all, *duplex;
    QPushButton *send, *stop, *again, *choose, *swap, *actionCancel, *retry, *wait, *report, *prev, *next,
        *reconnect;
    QProgressBar *progress;
    QTabWidget *tabs;
    QTableWidget *ongoing, *recent;
    QGroupBox *options;
    QLocalServer single;

  public:
    Client();
    bool firstInstance();
    void settings();
    void configure(QString host, int number);
    void poll();
    void render(Obj o);
    void populate(QTableWidget *table, QJsonArray list);
    void selection();
    Obj selected();
    void selectFile(QString name = {}, Obj original = {});
    void inspect(QString name, std::function<void(Obj)> callback);
    void calculate();
    void start();
    void step(QString name);
    void transmit(bool recover = false);
    void finish(Obj answer);
    void cancelUpload();
    void action(QString name);
    void checkAction();
    void note(QString msg, bool error = true);
    void available();
    void closeEvent(QCloseEvent *e) override;
    void changeEvent(QEvent *e) override;
    QNetworkReply *request(QString method, QString route, QByteArray payload, QString id, Callback callback,
                           bool binary = false);
};
static QLabel *label(QString value = {})
{
    auto l = new QLabel(value);
    l->setTextFormat(Qt::PlainText);
    l->setWordWrap(true);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return l;
}
static QTableWidget *table()
{
    auto t = new QTableWidget(0, 6);
    t->setHorizontalHeaderLabels({"№", "Документ", "Статус", "Позиция", "Резерв", "Списано"});
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    t->setSelectionMode(QAbstractItemView::SingleSelection);
    t->verticalHeader()->hide();
    t->setAlternatingRowColors(true);
    t->setShowGrid(false);
    auto h = t->horizontalHeader();
    h->setSectionResizeMode(QHeaderView::ResizeToContents);
    h->setSectionResizeMode(1, QHeaderView::Stretch);
    h->setMinimumSectionSize(58);
    t->setMinimumHeight(126);
    return t;
}
Client::Client()
{
    net.setProxy(QNetworkProxy::NoProxy);
    setWindowTitle("PrintIS  ·  Печать PDF");
    resize(930, 760);
    setStyleSheet(R"(
 QWidget {font-family:"Segoe UI","DejaVu Sans";font-size:14px;color:#1b3247;background:#f2f6fa;}
 QLabel {background:transparent;}
 QGroupBox {background:white;border:1px solid #d5e0e9;border-radius:10px;margin-top:12px;padding:14px 8px 6px;}
 QGroupBox::title {subcontrol-origin:margin;left:15px;padding:0 6px;font-weight:bold;}
 QCheckBox {background:white;padding:6px 0;}
 QPushButton {border:1px solid #bed0dc;background:white;border-radius:6px;padding:7px 13px;font-weight:500;}
 QPushButton:hover {background:#e2eef9;border-color:#6292b8;}
 QPushButton:disabled {background:#eff2f5;color:#8291a1;}
 QPushButton#primary:enabled {background:#086a63;color:white;border:1px solid #086a63;font-weight:bold;padding:7px 13px;}
 QPushButton#primary:hover {background:#005750;}
 QSpinBox,QLineEdit {background:white;border:1px solid #b9c9d6;border-radius:5px;padding:5px;}
 QSpinBox:disabled {color:#96a5b3;}
 QTabBar::tab {padding:8px 18px;background:#e4edf4;}
 QTabBar::tab:selected {background:white;color:#086a63;border-top:3px solid #086a63;}
 QTableWidget {background:white;alternate-background-color:#f6fafc;border:none;selection-background-color:#d3edea;selection-color:#073c3b;}
 QHeaderView::section {background:#e8eff5;border:none;padding:7px;color:#3b5365;}
 QProgressBar {background:#dce7ec;border:none;border-radius:4px;}
 QProgressBar::chunk {background:#0e9084;border-radius:4px;}
 )");
    auto root = new QVBoxLayout(this);
    root->setContentsMargins(22, 16, 22, 18);
    root->setSpacing(10);
    auto line = [&]() {
        auto h = new QHBoxLayout;
        root->addLayout(h);
        return h;
    };
    auto button = [&](QString title, auto f) {
        auto b = new QPushButton(title);
        connect(b, &QPushButton::clicked, this, f);
        return b;
    };
    auto top = line();
    auto title = label("PrintIS");
    title->setStyleSheet("font-size:26px;font-weight:700;color:#0a665f");
    top->addWidget(title);
    top->addSpacing(12);
    top->addWidget(connection = label(), 1);
    top->addWidget(reconnect = button("Подключиться повторно", [this] { poll(); }));
    top->addWidget(button("Настройки", [this] { settings(); }));
    root->addWidget(device = label());
    auto limits = line();
    for (auto p : {&daily, &weekly}) {
        *p = label();
        (*p)->setStyleSheet(
            "background:#e0efef;padding:10px;border-radius:8px;color:#134c4a;font-weight:500");
        limits->addWidget(*p, 1);
    }
    options = new QGroupBox("Документ и параметры");
    root->addWidget(options);
    auto grid = new QGridLayout(options);
    grid->setHorizontalSpacing(12);
    grid->addWidget(choose = button("Выбрать PDF…", [this] { selectFile(); }), 0, 0, 1, 2);
    grid->addWidget(file = label("Выберите документ для печати"), 0, 2, 1, 7);
    all = new QCheckBox("Все страницы");
    all->setChecked(true);
    grid->addWidget(all, 1, 0);
    auto spin = [&](int limit) {
        auto b = new QSpinBox;
        b->setRange(1, limit);
        b->setKeyboardTracking(false);
        connect(b, &QSpinBox::valueChanged, this, [this] { calculate(); });
        return b;
    };
    grid->addWidget(label("С"), 1, 1);
    grid->addWidget(first = spin(100000), 1, 2);
    grid->addWidget(label("по"), 1, 3);
    grid->addWidget(last = spin(100000), 1, 4);
    grid->addWidget(swap = button("Поменять границы",
                                  [this] {
                                      int v = first->value();
                                      first->setValue(last->value());
                                      last->setValue(v);
                                  }),
                    1, 5);
    grid->setColumnStretch(6, 1);
    grid->addWidget(label("Копий"), 1, 7);
    grid->addWidget(copies = spin(999), 1, 8);
    grid->addWidget(duplex = new QCheckBox("Двусторонняя печать по длинному краю"), 2, 0, 1, 6);
    grid->addWidget(estimate = label(), 2, 6, 1, 3);
    estimate->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    estimate->setMinimumWidth(210);
    for (auto c : {duplex, all})
        connect(c, &QCheckBox::toggled, this, [this] { calculate(); });
    calculate();
    auto controls = line();
    controls->addWidget(send = button("Печать", [this] { start(); }));
    send->setObjectName("primary");
    send->setMinimumSize(148, 44);
    controls->addWidget(stop = button("Отменить", [this] { cancelUpload(); }));
    stop->hide();
    controls->addWidget(again = button("Повторить отправку", [this] {
                            retries = 0;
                            step("result");
                        }));
    again->hide();
    controls->addWidget(message = label(), 1);
    message->setMinimumHeight(44);
    root->addWidget(progress = new QProgressBar);
    progress->setTextVisible(false);
    progress->setFixedHeight(8);
    progress->hide();
    tabs = new QTabWidget;
    tabs->addTab(ongoing = table(), "Активные задания");
    tabs->addTab(recent = table(), "Последние задания");
    root->addWidget(tabs, 1);
    for (auto t : {ongoing, recent})
        connect(t, &QTableWidget::itemSelectionChanged, this, [this] { selection(); });
    connect(tabs, &QTabWidget::currentChanged, this, [this] { selection(); });
    root->addWidget(detail = label());
    auto tools = line();
    tools->addWidget(actionCancel = button("Отменить задание", [this] { action("cancel"); }));
    tools->addWidget(wait = button("Подождать", [this] {
                         detail->setText("Задание остаётся в очереди. Срок ожидания сохранён.");
                     }));
    tools->addWidget(retry = button("Повторить заново", [this] { action("retry"); }));
    tools->addWidget(report = button("Не напечаталось", [this] { action("report-no-output"); }));
    tools->addStretch();
    tools->addWidget(prev = button("Назад", [this] {
                         if (page > 1)
                             --page;
                         poll();
                     }));
    tools->addWidget(next = button("Далее", [this] {
                         ++page;
                         poll();
                     }));
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, this, &Client::poll);
    QSettings defaults("HKEY_LOCAL_MACHINE\\SOFTWARE\\PrintIS", QSettings::NativeFormat);
    configure(prefs.value("ip", defaults.value("Server")).toString(),
              prefs.value("port", defaults.value("Port", 8080)).toInt());
}
bool Client::firstInstance()
{
    QString session = qEnvironmentVariable("USER");
#ifdef Q_OS_WIN
    DWORD id = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &id);
    session = QString::number(id);
#endif
    QString name = "PrintIS.client." + session;
    QLocalSocket other;
    other.connectToServer(name);
    if (other.waitForConnected(350)) {
        other.write("show");
        other.waitForBytesWritten(200);
        return false;
    }
    QLocalServer::removeServer(name);
    single.listen(name);
    connect(&single, &QLocalServer::newConnection, this, [this] {
        auto s = single.nextPendingConnection();
        s->deleteLater();
        showNormal();
        raise();
        activateWindow();
    });
    return true;
}
void Client::settings()
{
    if (busy || reading) {
        note("Сначала завершите или отмените загрузку.");
        return;
    }
    QDialog d(this);
    d.setWindowTitle("Настройки подключения");
    d.setMinimumWidth(430);
    QFormLayout form(&d);
    auto host = new QLineEdit(ip);
    host->setPlaceholderText("192.168.1.10");
    auto p = new QSpinBox;
    p->setRange(1, 65535);
    p->setValue(port);
    form.addRow("IP сервера", host);
    form.addRow("Порт", p);
    form.addRow(
        label("PrintIS " PRINTIS_VERSION " · Подключение только к указанному адресу в локальной сети."));
    auto msg = label();
    form.addRow(msg);
    auto b = new QDialogButtonBox;
    auto save = b->addButton("Сохранить", QDialogButtonBox::AcceptRole);
    b->addButton("Отмена", QDialogButtonBox::RejectRole);
    form.addRow(b);
    connect(b, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    connect(save, &QPushButton::clicked, &d, [&] {
        auto h = host->text().trimmed();
        if (!address(h, p->text())) {
            msg->setText("Проверьте IPv4 и порт.");
            return;
        }
        prefs.setValue("ip", h);
        prefs.setValue("port", p->value());
        configure(h, p->value());
        d.accept();
    });
    d.exec();
}
void Client::configure(QString host, int number)
{
    ++epoch;
    ++serial;
    online = polling = false;
    backoff = 5;
    ip = host;
    port = number;
    page = 1;
    base = endpoint(ip, port);
    scope = ip + "-" + QString::number(port) + "/";
    deferredAction = prefs.value(scope + "action").toString();
    active = 0;
    parent.clear();
    info = {};
    for (auto t : {ongoing, recent})
        t->setRowCount(0);
    daily->setText("Сутки · ожидаем данные");
    weekly->setText("Неделя · ожидаем данные");
    device->clear();
    detail->clear();
    hasMore = false;
    selection();
    connectSeconds = 5;
    requestSeconds = 10;
    idleSeconds = 30;
    jobKey = prefs.value(scope + "jobKey").toString();
    upload = prefs.value(scope + "upload").toString();
    meta = decode(prefs.value(scope + "metadata").toByteArray());
    again->setVisible(!jobKey.isEmpty());
    note(jobKey.isEmpty() ? QString() : uncertain);
    connection->setText("Подключение…");
    available();
    timer.start(0);
}
QNetworkReply *Client::request(QString method, QString route, QByteArray bytes, QString id, Callback callback,
                               bool binary)
{
    QNetworkRequest r(QUrl(base + route));
    r.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    r.setRawHeader("Accept", "application/json");
    r.setRawHeader("X-PrintIS-Version", PRINTIS_VERSION);
    if (!id.isEmpty()) {
        r.setRawHeader("Idempotency-Key", id.toLatin1());
        prefs.setValue(scope + "operations/" + id, method + " " + route);
        prefs.sync();
    }
    if (!bytes.isEmpty())
        r.setHeader(QNetworkRequest::ContentTypeHeader,
                    binary ? "application/octet-stream" : "application/json");
    r.setTransferTimeout((binary ? idleSeconds : requestSeconds) * 1000);
    auto reply = net.sendCustomRequest(r, method.toLatin1(), bytes);
    auto timeout = new QTimer(reply);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
    timeout->start(connectSeconds * 1000);
    connect(reply, &QNetworkReply::requestSent, reply,
            [=] { timeout->start((binary ? idleSeconds : requestSeconds) * 1000); });
    connect(reply, &QNetworkReply::uploadProgress, reply, [=](qint64 sent, qint64) {
        if (sent > 0 && binary)
            timeout->start(idleSeconds * 1000);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, id, callback, generation = epoch, timeout] {
        timeout->stop();
        reply->deleteLater();
        if (generation != epoch)
            return;
        auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        auto o = reply->isOpen() ? decode(reply->readAll()) : Obj{};
        if (o.isEmpty())
            status = 0;
        if (status && status != 202 && !id.isEmpty())
            prefs.remove(scope + "operations/" + id);
        callback(status, o);
    });
    return reply;
}
void Client::poll()
{
    if (polling)
        return;
    if (!address(ip, QString::number(port))) {
        connection->setText("Укажите IP сервера в настройках.");
        return;
    }
    polling = true;
    timer.stop();
    auto fail = [this](QString msg) {
        online = polling = false;
        connection->setText(msg);
        available();
        timer.start(backoff * 1000);
        backoff = qMin(60, backoff * 2);
    };
    request("GET", "info", {}, {}, [this, fail](int code, Obj o) {
        if (code != 200 || o["name"] != "PrintIS") {
            fail(networkError);
            return;
        }
        if (o["version"] != PRINTIS_VERSION) {
            fail(mismatch);
            return;
        }
        if (!o["registered"].toBool()) {
            for (auto t : {ongoing, recent})
                t->setRowCount(0);
            daily->setText("Сутки · нет данных");
            weekly->setText("Неделя · нет данных");
            device->clear();
            QTcpSocket local;
            local.connectToHost(ip, port);
            local.waitForConnected(400);
            auto addr = normalizedIp(local.localAddress());
            fail("Печать недоступна. Компьютер с IP " + addr +
                 " не зарегистрирован. Передайте этот адрес администратору.");
            return;
        }
        info = o;
        connectSeconds = o["connectTimeout"].toInt(5);
        requestSeconds = o["requestTimeout"].toInt(10);
        idleSeconds = o["uploadIdleTimeout"].toInt(30);
        request("GET", page == 1 ? "jobs" : "jobs?active=true&page=" + QString::number(page), {}, {},
                [this, fail](int code, Obj o) {
                    if (code != 200) {
                        fail(code ? text(o, "reason") : networkError);
                        return;
                    }
                    polling = false;
                    online = true;
                    backoff = 5;
                    render(o);
                    timer.start(active ? 2000 : isMinimized() ? 60000 : 15000);
                });
    });
}
void Client::render(Obj o)
{
    maximum = o["maxActiveJobs"].toInt(3);
    active = o["activeCount"].toInt(o["jobs"].toArray().size());
    hasMore = o["hasMore"].toBool();
    connection->setText((info["mode"] == "simulation" ? "ИМИТАЦИЯ  ·  " : "Подключено  ·  ") + ip + ":" +
                        QString::number(port));
    auto p = o["printer"].toObject();
    QString state = p["state"] == "processing" ? "обрабатывает"
                    : p["state"] == "idle"     ? "готов"
                                               : text(p, "reason");
    if (p["state"] == "no_paper")
        state = "Печать приостановлена. Добавьте бумагу в принтер. Задание остаётся в очереди.";
    device->setText(
        (o["paused"].toBool() ? QString("Печать временно приостановлена администратором. ") : QString()) +
        text(p, "name") + " · " + state + QString(" · В очереди %1").arg(number(o, "queueSize")));
    auto l = o["limits"].toObject();
    for (QString k : {"daily", "weekly"}) {
        (k == "daily" ? daily : weekly)
            ->setText(QString("%1   ·   доступно %2 из %3 листов\nОбновление %4 МСК")
                          .arg(k == "daily" ? "Сутки" : "Неделя")
                          .arg(number(l, k + "Available"))
                          .arg(number(l, k + "Limit"))
                          .arg(displayTime(text(l, k + "ResetsAt"))));
    }
    populate(ongoing, o["jobs"].toArray());
    if (page == 1)
        populate(recent, o["recent"].toArray());
    else
        request("GET", "jobs?recent=true", {}, {}, [this](int c, Obj r) {
            if (c == 200)
                populate(recent, r["recent"].toArray());
        });
    available();
    selection();
    if (!deferredAction.isEmpty())
        checkAction();
}
void Client::populate(QTableWidget *table, QJsonArray list)
{
    QSignalBlocker block(table);
    auto old = table->currentRow();
    QString id;
    if (old >= 0)
        id = table->item(old, 0)->data(Qt::UserRole).toJsonObject()["id"].toString();
    table->setRowCount(0);
    int row = 0;
    for (auto v : list) {
        auto j = v.toObject();
        table->insertRow(row);
        int col = 0;
        for (QString k : {"number", "fileName", "status", "position", "reserved", "charged"}) {
            auto val = k == "status"   ? statusLabel(text(j, k))
                       : j[k].isNull() ? "—"
                                       : j[k].toVariant().toString();
            auto cell = new QTableWidgetItem(val);
            cell->setToolTip(val);
            if (col == 0)
                cell->setData(Qt::UserRole, j);
            table->setItem(row, col++, cell);
        }
        if (text(j, "id") == id)
            table->selectRow(row);
        ++row;
    }
    if (row && table->currentRow() < 0)
        table->selectRow(0);
}
Obj Client::selected()
{
    auto t = tabs->currentIndex() ? recent : ongoing;
    auto i = t->item(t->currentRow(), 0);
    return i ? i->data(Qt::UserRole).toJsonObject() : Obj();
}
void Client::selection()
{
    auto j = selected();
    auto a = j["actions"].toArray();
    for (auto p : {actionCancel, wait, retry, report})
        p->setEnabled(online && !busy && deferredAction.isEmpty());
    actionCancel->setVisible(a.contains("cancel"));
    wait->setVisible(a.contains("wait"));
    report->setVisible(a.contains("report-no-output"));
    retry->setVisible(a.contains("retry") || (!j.isEmpty() && tabs->currentIndex() == 1));
    prev->setVisible(page > 1 && tabs->currentIndex() == 0);
    next->setVisible(hasMore && tabs->currentIndex() == 0);
    QString deadline = text(j, "faultDeadline");
    if (deadline.isEmpty())
        deadline = text(j, "queueDeadline");
    detail->setText(text(j, "reason") +
                    (deadline.isEmpty() ? "" : "  Ожидание до " + displayTime(deadline) + " МСК"));
}
void Client::available()
{
    send->setEnabled(online && !busy && !reading && jobKey.isEmpty());
    options->setEnabled(!busy && !reading);
    reconnect->setVisible(!online);
    again->setEnabled(online && !busy);
    stop->setVisible(busy);
}
void Client::note(QString msg, bool error)
{
    message->setStyleSheet(error ? "color:#a22d1e;font-weight:500" : "color:#086a63;font-weight:500");
    message->setText(msg);
}

void Client::inspect(QString name, std::function<void(Obj)> callback)
{
    if (reader) {
        reader->disconnect(this);
        reader->kill();
        reader->deleteLater();
    }
    reader = new QProcess(this);
    auto p = reader;
    reading = true;
    available();
    connect(p, &QProcess::finished, this, [this, p, callback] {
        auto o = decode(p->readAllStandardOutput());
        p->deleteLater();
        reader = nullptr;
        reading = false;
        available();
        if (o.isEmpty())
            o = {{"reason", "Не удалось открыть PDF. Возможно, файл повреждён."}};
        callback(o);
    });
    connect(p, &QProcess::errorOccurred, this, [this, p, callback](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        p->deleteLater();
        reader = nullptr;
        reading = false;
        available();
        callback({{"reason", "Ошибка запуска проверки PDF."}});
    });
    p->start(QCoreApplication::applicationFilePath(), {"--inspect", name});
}
void Client::selectFile(QString name, Obj original)
{
    if (name.isEmpty())
        name = QFileDialog::getOpenFileName(this, "Выберите документ", {}, "Документы PDF (*.pdf)");
    if (name.isEmpty())
        return;
    if (!name.endsWith(".pdf", Qt::CaseInsensitive)) {
        note("Поддерживаются только файлы PDF.");
        return;
    }
    path.clear();
    parent.clear();
    file->setText("Проверка документа…");
    opt = {};
    calculate();
    inspect(name, [this, name, original](Obj o) {
        if (o.contains("reason")) {
            file->setText("Выберите документ");
            note(text(o, "reason"));
            return;
        }
        if (!original.isEmpty() && text(o, "sha256") != expectedHash) {
            file->setText("Выберите документ");
            note(changed);
            return;
        }
        path = name;
        hash = text(o, "sha256");
        size = number(o, "fileSize");
        modified = QFileInfo(name).lastModified().toMSecsSinceEpoch();
        opt.fileName = QFileInfo(path).fileName();
        opt.pages = o["pages"].toInt();
        file->setText(
            QString("%1   ·   %2   ·   страниц %3").arg(opt.fileName, sizeLabel(size)).arg(opt.pages));
        all->setChecked(!number(original, "first"));
        first->setValue(original.value("first").toInt(1));
        last->setValue(number(original, "last") ? number(original, "last") : opt.pages);
        if (!original.isEmpty()) {
            parent = text(original, "id");
            copies->setValue(number(original, "copies"));
            duplex->setChecked(original.value("duplex").toBool());
        }
        calculate();
    });
}
void Client::calculate()
{
    bool range = !all->isChecked();
    first->setEnabled(range);
    last->setEnabled(range);
    opt.first = range ? first->value() : 0;
    opt.last = range ? last->value() : 0;
    opt.copies = copies->value();
    opt.duplex = duplex->isChecked();
    swap->setVisible(opt.first > opt.last);
    estimate->setText(opt.valid()      ? QString("Потребуется листов · %1").arg(opt.sheets())
                      : path.isEmpty() ? ""
                                       : opt.rangeError());
}
void Client::start()
{
    if (!online || busy || reading || !jobKey.isEmpty())
        return;
    if (active >= maximum) {
        note(maxError(maximum));
        return;
    }
    calculate();
    if (!opt.valid()) {
        note(opt.rangeError().isEmpty() ? "Выберите PDF и проверьте параметры." : opt.rangeError());
        return;
    }
    QFileInfo f(path);
    if (!f.exists()) {
        note("Файл не найден. Выберите документ заново.");
        return;
    }
    if (!f.isReadable()) {
        note("Отсутствуют права на чтение файла.");
        return;
    }
    if (f.size() != size || f.lastModified().toMSecsSinceEpoch() != modified) {
        note(changed);
        return;
    }
    ++serial;
    retries = 0;
    upload.clear();
    meta = opt.json();
    meta["fileSize"] = size;
    if (!parent.isEmpty())
        meta["parentJobId"] = parent;
    busy = true;
    available();
    selection();
    progress->setRange(0, 100);
    progress->setValue(0);
    progress->show();
    note("Предварительная проверка · " + opt.fileName + " · " + sizeLabel(size), false);
    inspect(path, [this, g = serial](Obj o) {
        if (g != serial)
            return;
        if (text(o, "sha256") != hash) {
            finish({{"reason", o.contains("reason") ? text(o, "reason") : changed}});
            return;
        }
        step("check");
    });
}
void Client::step(QString name)
{
    stage = name;
    busy = true;
    available();
    again->hide();
    key = newId();
    if (name == "commit") {
        jobKey = key;
        prefs.setValue(scope + "jobKey", key);
        prefs.setValue(scope + "upload", upload);
        prefs.setValue(scope + "metadata", encode(meta));
        prefs.setValue(scope + "source", path);
        prefs.sync();
    }
    transmit();
}
void Client::transmit(bool recover)
{
    if (!busy)
        return;
    auto later = [this, g = serial](QString s, int ms) {
        QTimer::singleShot(ms, this, [this, g, s] {
            if (g == serial && busy)
                step(s);
        });
    };
    auto done = [this, g = serial, later, recover](int code, Obj o) {
        if (g != serial || !busy)
            return;
        if (!code) {
            if (++retries >= 3) {
                if (!jobKey.isEmpty())
                    finish({{"unknown", true}});
                else {
                    if (!upload.isEmpty())
                        request("DELETE", "uploads/" + upload, {}, newId(), [](int, Obj) {});
                    finish({{"reason", "Не удалось загрузить документ на сервер. Проверьте подключение к "
                                       "сети и повторите отправку."}});
                }
                return;
            }
            note("Восстановление соединения…", false);
            QTimer::singleShot(900, this, [this, g] {
                if (g == serial && busy)
                    transmit(true);
            });
            return;
        }
        if (stage == "result" || (recover && stage == "commit")) {
            if (code != 200) {
                if (code == 404 && !upload.isEmpty()) {
                    sending = request("GET", "uploads/" + upload, {}, {}, [this, g](int status, Obj u) {
                        if (g != serial || !busy)
                            return;
                        if (status == 200 && u["state"] == "completed" && u.contains("jobId"))
                            finish({{"job", Obj{{"id", u["jobId"]}}}});
                        else if (status == 200 && (u["state"] == "failed" || u["state"] == "canceled" ||
                                                   u["state"] == "expired"))
                            finish(u);
                        else if (status == 200 && u["state"] == "uploaded") {
                            stage = "commit";
                            key = jobKey;
                            transmit();
                        } else
                            finish({{"unknown", true}});
                    });
                    return;
                }
                finish({{"unknown", true}});
                return;
            }
            if (o["state"] == "pending") {
                later("result", 650);
                return;
            }
            finish(o["response"].toObject());
            return;
        }
        if (recover && (stage == "check" || stage == "open")) {
            if (code == 404) {
                transmit(false);
                return;
            }
            if (code != 200) {
                finish(o);
                return;
            }
            code = o["httpStatus"].toInt();
            o = o["response"].toObject();
        }
        if (code >= 400) {
            if (stage == "commit" && code >= 500 && o["code"] == "database_unavailable")
                finish({{"unknown", true}});
            else
                finish(o);
            return;
        }
        if (stage == "check") {
            meta["sha256"] = hash;
            step("open");
            return;
        }
        if (stage == "commit") {
            if (code == 202) {
                later("result", 500);
                return;
            }
            finish(o);
            return;
        }
        if (stage == "open")
            upload = text(o, "uploadId");
        if (stage == "query" && o["state"] == "expired" && jobKey.isEmpty() && retries > 0 && retries < 3) {
            note("Предыдущая сессия истекла. Загрузка начнётся заново.", false);
            upload.clear();
            retries++;
            later("check", 1000);
            return;
        }
        if (o["state"] == "waiting") {
            note("Сервер занят. Ожидание отправки документа…", false);
            later("query", 700);
            return;
        }
        if (o["state"] == "failed" || o["state"] == "expired" || o["state"] == "canceled") {
            finish(o);
            return;
        }
        if (o["state"] == "completed") {
            finish({{"job", Obj{{"id", o["jobId"]}}}});
            return;
        }
        auto received = number(o, "receivedBytes");
        auto next = number(o, "nextChunk");
        if (received < 0 || received > size || upload.isEmpty()) {
            finish({{"reason", "Ошибка ответа сервера. Проверьте подключение."}});
            return;
        }
        int percent = int((100.L * received) / size);
        progress->setValue(percent);
        note(QString("Загрузка документа · %1 · %2 из %3 · %4%")
                 .arg(opt.fileName, sizeLabel(received), sizeLabel(size))
                 .arg(percent),
             false);
        if (received == size) {
            step("commit");
            return;
        }
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly) || !f.seek(received) || f.size() != size ||
            QFileInfo(path).lastModified().toMSecsSinceEpoch() != modified) {
            cancelUpload();
            note(changed);
            return;
        }
        auto block = f.read(qMin(chunkSize, size - received));
        if (block.size() != qMin(chunkSize, size - received)) {
            cancelUpload();
            note("Не удалось прочитать файл. Выберите документ заново.");
            return;
        }
        QString chunkKey = scope + "chunk/" + upload + "/" + QString::number(next);
        key = prefs.value(chunkKey, newId()).toString();
        prefs.setValue(chunkKey, key);
        stage = "chunk";
        // Every block is read only after the previous offset is confirmed.
        sending = request(
            "PUT", "uploads/" + upload + "/chunks/" + QString::number(next), block, key,
            [this, g, chunkKey](int c, Obj result) {
                if (g != serial || !busy)
                    return;
                if (!c) {
                    if (++retries >= 3) {
                        cancelUpload();
                        note("Не удалось загрузить документ на сервер. Проверьте подключение к сети и "
                             "повторите отправку.");
                    } else
                        transmit(true);
                    return;
                }
                if (c != 200) {
                    finish(result);
                    return;
                }
                prefs.remove(chunkKey);
                auto bytes = number(result, "receivedBytes");
                progress->setValue(int((100.L * bytes) / size));
                if (bytes == size)
                    step("commit");
                else
                    step("query");
            },
            true);
    };
    if (stage == "result" || stage == "commit") {
        progress->setRange(0, 0);
        progress->show();
        note("Проверка документа на сервере · " + text(meta, "fileName"), false);
        if (stage == "result" || recover)
            sending = request("GET", "attempts/" + jobKey, {}, {}, done);
        else
            sending = request("POST", "jobs", encode({{"uploadId", upload}}), key, done);
    } else if (stage == "query" || stage == "chunk")
        sending = request("GET", "uploads/" + upload, {}, {}, done);
    else if (recover)
        sending = request("GET", "attempts/" + key, {}, {}, done);
    else
        sending = request("POST", stage == "open" ? "uploads" : "print-checks", encode(meta), key, done);
}
void Client::finish(Obj answer)
{
    busy = false;
    progress->hide();
    sending = nullptr;
    auto j = answer["job"].toObject();
    if (answer["unknown"].toBool()) {
        note(uncertain);
        again->show();
    } else {
        if (!j.isEmpty()) {
            auto id = text(j, "id");
            prefs.setValue(scope + "files/" + id, prefs.value(scope + "source", path));
            prefs.setValue(scope + "hash/" + id, text(meta, "sha256"));
            note("Документ добавлен в очередь · " +
                     (number(j, "number") ? "№ " + QString::number(number(j, "number")) : id),
                 false);
            tabs->setCurrentIndex(0);
            page = 1;
        } else {
            auto why = text(answer, "reason");
            if (text(answer, "code").contains("limit") && answer.contains("requiredSheets"))
                why = quotaMessage(number(answer, "requiredSheets"), number(answer, "dailyAvailable"),
                                   number(answer, "weeklyAvailable"));
            note("Задание отклонено. " + why);
        }
        if (!jobKey.isEmpty())
            prefs.remove(scope + "operations/" + jobKey);
        prefs.remove(scope + "jobKey");
        prefs.remove(scope + "upload");
        prefs.remove(scope + "metadata");
        prefs.remove(scope + "source");
        prefs.remove(scope + "chunk/" + upload);
        jobKey.clear();
        upload.clear();
        again->hide();
        prefs.sync();
    }
    available();
    selection();
    poll();
}
void Client::cancelUpload()
{
    ++serial;
    if (sending)
        sending->abort();
    if (reader)
        reader->kill();
    busy = false;
    available();
    progress->hide();
    note("Отправка остановлена.", false);
    if (!upload.isEmpty()) {
        auto id = upload;
        request("DELETE", "uploads/" + id, {}, newId(), [this, id, g = serial](int c, Obj o) {
            if (g != serial)
                return;
            if (c == 409 && o.contains("jobId")) {
                finish({{"job", Obj{{"id", o["jobId"]}}}});
                note("Сервер принял документ. Выберите его в таблице и нажмите «Отменить задание».", false);
            } else if (c == 200) {
                prefs.remove(scope + "jobKey");
                jobKey.clear();
                again->hide();
                available();
            } else if (!jobKey.isEmpty()) {
                again->show();
                note(uncertain);
            }
        });
    }
    selection();
}
void Client::action(QString name)
{
    auto j = selected();
    if (j.isEmpty() || busy)
        return;
    auto id = text(j, "id");
    if (name == "retry" && tabs->currentIndex()) {
        if (j["errorCode"] == "print_timeout" &&
            QMessageBox::warning(this, "Возможен дубликат", "Листы могут выйти позднее. Повторить печать?",
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;
        auto source = prefs.value(scope + "files/" + id).toString();
        expectedHash = prefs.value(scope + "hash/" + id).toString();
        if (!QFileInfo::exists(source) || expectedHash.isEmpty()) {
            note("Выберите исходный PDF и проверьте параметры.");
            selectFile();
            return;
        }
        selectFile(source, j);
        note("Проверьте параметры и нажмите «Печать».", false);
        return;
    }
    deferredAction = newId();
    prefs.setValue(scope + "action", deferredAction);
    selection();
    request("POST", "jobs/" + id + "/" + name, {}, deferredAction, [this](int code, Obj o) {
        if (!code || code == 202) {
            checkAction();
            return;
        }
        prefs.remove(scope + "action");
        deferredAction.clear();
        if (code >= 400)
            detail->setText(text(o, "reason"));
        else
            poll();
    });
}
void Client::checkAction()
{
    detail->setText("Ожидается подтверждение сервера.");
    request("GET", "attempts/" + deferredAction, {}, {}, [this, k = deferredAction](int c, Obj result) {
        if (k != deferredAction)
            return;
        if (!c || result["state"] == "pending") {
            timer.start(2000);
            return;
        }
        prefs.remove(scope + "action");
        prefs.remove(scope + "operations/" + k);
        deferredAction.clear();
        if (c != 200)
            detail->setText("Результат неизвестен. Проверьте очередь перед повтором.");
        else if (result["state"] == "failed")
            detail->setText(text(result["error"].toObject(), "reason"));
        else
            timer.start(200);
    });
}
void Client::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange && online && !busy && !active)
        timer.start(isMinimized() ? 60000 : 0);
}
void Client::closeEvent(QCloseEvent *e)
{
    if (busy) {
        QMessageBox q(QMessageBox::Warning, "PrintIS",
                      "Отправка документа ещё не завершена. Закрытие приложения прервёт передачу файла.",
                      QMessageBox::NoButton, this);
        auto stay = q.addButton("Продолжить отправку", QMessageBox::RejectRole);
        q.addButton("Закрыть приложение", QMessageBox::AcceptRole);
        q.setDefaultButton(stay);
        q.exec();
        if (q.clickedButton() == stay) {
            e->ignore();
            return;
        }
        cancelUpload();
        if (upload.size()) {
            QEventLoop loop;
            QTimer::singleShot(700, &loop, &QEventLoop::quit);
            loop.exec();
        }
    }
    if (reader) {
        reader->kill();
        reader->waitForFinished(1000);
    }
    e->accept();
}
int main(int argc, char **argv)
{
    if (argc > 1 && QByteArray(argv[1]).startsWith("--") && QByteArray(argv[1]) != "--minimized") {
        QCoreApplication app(argc, argv);
        auto args = app.arguments();
        if (args[1] == "--inspect") {
            auto bytes = encode(inspectPdf(args.value(2)));
            fwrite(bytes.constData(), 1, bytes.size(), stdout);
            return 0;
        }
        return probe(args.value(2), args.value(3), args[1] == "--validate");
    }
    QApplication app(argc, argv);
    QTranslator ru;
    if (ru.load("qtbase_ru", app.applicationDirPath() + "/translations"))
        app.installTranslator(&ru);
    Client w;
    if (!w.firstInstance())
        return 0;
    if (app.arguments().contains("--minimized"))
        w.showMinimized();
    else
        w.show();
    return app.exec();
}
