#include "ui/add_camera_dialog.h"

#include "core/phone_server.h"

#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidgetItem>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QPushButton>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace ui {

namespace {

// Optional QR rendering through the `qrencode` CLI. Absent tool => no QR,
// the URL line edit still works, so nothing is lost functionally.
QPixmap makeQrPixmap(const QString& text, int scale = 5) {
    if (text.isEmpty()) return {};
    QProcess p;
    p.start("qrencode", {"-t", "PNG", "-s", QString::number(scale), "-m", "1",
                         "-o", "-", text});
    if (!p.waitForFinished(3000) || p.exitCode() != 0) return {};
    QPixmap pm;
    if (!pm.loadFromData(p.readAllStandardOutput(), "PNG")) return {};
    return pm;
}

}  // namespace

AddCameraDialog::AddCameraDialog(std::vector<core::UsbCamera> usb_cameras,
                                 std::set<int> exclude_indices, QWidget* parent,
                                 core::PhoneCameraServer* phone_server, int initial_tab)
    : QDialog(parent),
      usb_cameras_(std::move(usb_cameras)),
      exclude_indices_(std::move(exclude_indices)),
      phone_server_(phone_server) {
    setWindowTitle("Connect Surveillance Camera Feed");
    resize(560, 720);
    setMinimumSize(460, 500);

    auto* tabs = new QTabWidget(this);

    // ---- USB tab ----
    auto* usb_tab = new QWidget;
    auto* uv = new QVBoxLayout(usb_tab);
    auto* header = new QHBoxLayout;
    header->addWidget(new QLabel("📹 Detected USB Cameras:"));
    refresh_btn_ = new QPushButton("🔄 Refresh");
    connect(refresh_btn_, &QPushButton::clicked, this, &AddCameraDialog::onRefreshUsb);
    header->addStretch();
    header->addWidget(refresh_btn_);
    uv->addLayout(header);

    usb_list_ = new QListWidget;
    populateList(usb_cameras_);
    connect(usb_list_, &QListWidget::currentRowChanged, this, &AddCameraDialog::onUsbSelected);
    uv->addWidget(usb_list_);
    tabs->addTab(usb_tab, "📹 STANDARD FEED");

    // ---- manual tab ----
    auto* manual_tab = new QWidget;
    auto* form = new QFormLayout(manual_tab);
    type_combo_ = new QComboBox;
    type_combo_->addItem("USB", "usb");
    type_combo_->addItem("RTSP", "rtsp");
    type_combo_->addItem("HTTP", "http");
    name_input_ = new QLineEdit;
    url_input_ = new QLineEdit;
    pixel_combo_ = new QComboBox;
    for (const auto& [label, code] : core::PixelFormats())
        pixel_combo_->addItem(QString::fromStdString(label), QString::fromStdString(code));
    form->addRow("Type:", type_combo_);
    form->addRow("Name:", name_input_);
    form->addRow("URL / Index:", url_input_);
    form->addRow("Pixel Format:", pixel_combo_);
    tabs->addTab(manual_tab, "⚙ MANUAL CONFIG");

    // ---- go2rtc (local stream server) tab ----
    buildGo2rtcTab(tabs);

    // ---- phone / wireless tab ----
    if (phone_server_) buildPhoneTab(tabs);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(tabs);
    if (initial_tab > 0 && initial_tab < tabs->count())
        tabs->setCurrentIndex(initial_tab);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, [this, tabs] {
        std::string url = url_input_->text().toStdString();
        std::string name = name_input_->text().toStdString();
        std::string type = type_combo_->currentData().toString().toStdString();
        if (type == "usb" && name.empty())
            name = url.empty() ? "USB Camera" : "USB Camera " + url;
        if (url.empty()) {
            // Never just ignore OK: show where the missing value belongs.
            tabs->setCurrentIndex(1);
            url_input_->setFocus();
            url_input_->setStyleSheet("border: 1px solid #f87171;");
            url_input_->setPlaceholderText("URL / device index is required");
            return;
        }
        result_ = AddCameraDialog::Result{
            name, type, url, pixel_combo_->currentText().toStdString()};
        accept();
    });
    connect(url_input_, &QLineEdit::textEdited, this,
            [this] { url_input_->setStyleSheet(QString()); });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

void AddCameraDialog::buildPhoneTab(QTabWidget* tabs) {
    auto* tab = new QWidget;
    auto* v = new QVBoxLayout(tab);
    v->setSpacing(10);

    auto* intro = new QLabel(
        "<b>📱 Phone / Wireless Camera</b><br>"
        "Open the link below on a phone that is on the same network, accept the "
        "certificate warning once, then tap <b>Start Streaming</b>. The phone's "
        "camera then appears in Argus as a normal feed.");
    intro->setWordWrap(true);
    v->addWidget(intro);

    if (!phone_server_->isListening()) {
        auto* warn = new QLabel("⚠ The phone receiver is not running (port conflict?). "
                                "Restart Argus or free the configured port.");
        warn->setWordWrap(true);
        warn->setStyleSheet("color:#fbbf24;");
        v->addWidget(warn);
    } else if (phone_server_->securePort() == 0) {
        auto* warn = new QLabel("⚠ HTTPS could not be set up (openssl missing?), so a "
                                "phone browser will refuse camera access. RTSP/HTTP "
                                "devices still work through the manual tab.");
        warn->setWordWrap(true);
        warn->setStyleSheet("color:#fbbf24;");
        v->addWidget(warn);
    }

    auto* url_row = new QHBoxLayout;
    phone_url_ = new QLineEdit;
    phone_url_->setReadOnly(true);
    phone_url_->setPlaceholderText("No LAN address found");
    auto* copy_btn = new QPushButton("Copy");
    connect(copy_btn, &QPushButton::clicked, this, [this] {
        QGuiApplication::clipboard()->setText(phone_url_->text());
    });
    url_row->addWidget(phone_url_, 1);
    url_row->addWidget(copy_btn);
    v->addLayout(url_row);

    // Reuse an already-connected phone instead of forcing a new QR scan.
    phone_existing_ = new QComboBox;
    phone_existing_->setToolTip("Attach an existing phone link, or create a new one.");
    connect(phone_existing_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
                const QString sid = phone_existing_->currentData().toString();
                if (sid.isEmpty() || sid == phone_sid_) return;
                phone_sid_ = sid;
                updatePhoneLink();
            });
    v->addWidget(phone_existing_);

    phone_qr_ = new QLabel;
    phone_qr_->setAlignment(Qt::AlignCenter);
    phone_qr_->setMinimumHeight(190);
    v->addWidget(phone_qr_);

    phone_status_ = new QLabel;
    phone_status_->setWordWrap(true);
    phone_status_->setStyleSheet("font-size: 12px;");
    v->addWidget(phone_status_);

    auto* btn_row = new QHBoxLayout;
    auto* new_btn = new QPushButton("⟳ New Link");
    connect(new_btn, &QPushButton::clicked, this, &AddCameraDialog::newPhoneLink);
    auto* add_btn = new QPushButton("➕ Add This Phone Camera");
    add_btn->setObjectName("primaryBtn");
    add_btn->setEnabled(phone_server_->isListening());
    connect(add_btn, &QPushButton::clicked, this, [this] {
        if (!phone_server_ || !phone_server_->isListening()) return;
        result_ = AddCameraDialog::Result{
            "Phone Camera", "http",
            phone_server_->streamUrl(phone_sid_).toStdString(), ""};
        accept();
    });
    btn_row->addWidget(new_btn);
    btn_row->addWidget(add_btn);
    v->addLayout(btn_row);

    auto* bt = new QLabel(
        "Bluetooth: video itself cannot run over Bluetooth, but a phone tethered "
        "over Bluetooth PAN reaches this same receiver — every network address "
        "the app is listening on is shown above.");
    bt->setWordWrap(true);
    bt->setStyleSheet("color:#94a3b8; font-size: 11px;");
    v->addWidget(bt);
    v->addStretch();

    tabs->addTab(tab, "📱 PHONE / WIRELESS");

    phone_timer_ = new QTimer(tab);
    connect(phone_timer_, &QTimer::timeout, this, &AddCameraDialog::refreshPhoneInfo);
    phone_timer_->start(1000);
    newPhoneLink();
}

void AddCameraDialog::newPhoneLink() {
    if (!phone_server_) return;
    phone_sid_ = core::PhoneCameraServer::newSessionId();
    updatePhoneLink();
}

void AddCameraDialog::updatePhoneLink() {
    if (!phone_server_) return;
    const QString url = phone_server_->phoneUrl(phone_sid_);
    phone_url_->setText(url);

    const QPixmap qr = makeQrPixmap(url);
    if (url.isEmpty()) {
        phone_qr_->setText("No LAN network interface found.\nConnect Wi-Fi or Bluetooth tethering.");
        phone_qr_->setStyleSheet("color:#fbbf24; font-size: 11px;");
    } else if (qr.isNull()) {
        phone_qr_->setText("(install qrencode for a scannable QR code)");
        phone_qr_->setStyleSheet("color:#64748b; font-size: 11px;");
    } else {
        phone_qr_->setPixmap(qr);
        phone_qr_->setText("");
    }
    refreshPhoneInfo();
}

void AddCameraDialog::refreshPhoneInfo() {
    if (!phone_server_ || !phone_status_) return;
    if (!phone_server_->isListening()) {
        phone_status_->setText("Receiver offline.");
        phone_status_->setStyleSheet("font-size:12px; color:#f87171;");
        return;
    }
    const auto info = phone_server_->sessionInfo(phone_sid_);
    if (info.lastFrameMs < 0) {
        phone_status_->setText("○ Waiting for the phone to open the link…");
        phone_status_->setStyleSheet("font-size:12px; color:#94a3b8;");
        return;
    }
    const QString age = info.lastFrameMs < 1000
                            ? QStringLiteral("just now")
                            : QString("%1 s ago").arg(info.lastFrameMs / 1000);
    if (info.live) {
        phone_status_->setText(QString("● Live · %1×%2 · %3 fps · last frame %4")
                                   .arg(info.width)
                                   .arg(info.height)
                                   .arg(info.fps, 0, 'f', 1)
                                   .arg(age));
        phone_status_->setStyleSheet("font-size:12px; color:#4ade80; font-weight:700;");
    } else {
        phone_status_->setText(QString("○ Phone disconnected · last frame %1").arg(age));
        phone_status_->setStyleSheet("font-size:12px; color:#fbbf24;");
    }
}

void AddCameraDialog::populateList(const std::vector<core::UsbCamera>& cams) {
    usb_list_->clear();
    for (const auto& c : cams) {
        if (exclude_indices_.count(c.index)) continue;
        auto* item = new QListWidgetItem(QString::fromStdString("📹 " + c.label));
        item->setData(Qt::UserRole, c.index);
        usb_list_->addItem(item);
    }
}

void AddCameraDialog::onUsbSelected(int row) {
    auto* item = usb_list_->item(row);
    if (!item) return;
    bool ok = false;
    int idx = item->data(Qt::UserRole).toInt(&ok);
    if (!ok) return;
    type_combo_->setCurrentIndex(0);  // USB
    url_input_->setText(QString::number(idx));
    // label already contains the stable device name
    for (const auto& c : usb_cameras_) {
        if (c.index == idx) {
            name_input_->setText(QString::fromStdString(c.label));
            break;
        }
    }
}

void AddCameraDialog::onRefreshUsb() {
    if (scan_thread_ && scan_thread_->isRunning()) return;
    refresh_btn_->setEnabled(false);
    refresh_btn_->setText("Scanning…");
    // Parentless on purpose: the dialog may close mid-scan, and a QThread
    // child would then make ~QThread wait() for the whole v4l2 probe on the GUI
    // thread. It deletes itself once run() returns.
    scan_thread_ = new UsbScanWorker;
    connect(scan_thread_, &UsbScanWorker::finishedScan,
            this, &AddCameraDialog::onScanFinished);
    connect(scan_thread_, &QThread::finished, scan_thread_, &QObject::deleteLater);
    scan_thread_->start();
}

void AddCameraDialog::onScanFinished(std::vector<core::UsbCamera> cams) {
    refresh_btn_->setEnabled(true);
    refresh_btn_->setText("🔄 Refresh");
    if (scan_thread_) {
        scan_thread_->wait();  // run() has only just returned
        scan_thread_->deleteLater();
        scan_thread_ = nullptr;
    }

    int cur = usb_list_->currentRow();
    usb_cameras_ = std::move(cams);
    populateList(usb_cameras_);
    if (cur >= 0 && cur < usb_list_->count())
        usb_list_->setCurrentRow(cur);
}

// ---------------------------------------------------------------- go2rtc ----
// Lists the streams published by the local go2rtc server (API on :1984) and
// imports them as regular RTSP sources (go2rtc re-serves every stream on
// rtsp://127.0.0.1:8554/<name>). This is how the Xiaomi/IMILAB camera reaches
// the app: go2rtc owns the camera-specific P2P protocol, Argus just consumes
// standard RTSP.
void AddCameraDialog::buildGo2rtcTab(QTabWidget* tabs) {
    auto* tab = new QWidget;
    auto* v = new QVBoxLayout(tab);
    v->addWidget(new QLabel("📡 Streams published by the local go2rtc server:"));

    go2rtc_list_ = new QListWidget;
    v->addWidget(go2rtc_list_);

    auto* row = new QHBoxLayout;
    auto* refresh = new QPushButton("🔄 Refresh");
    row->addStretch();
    row->addWidget(refresh);
    v->addLayout(row);
    v->addWidget(new QLabel("Double-click a stream to import it (RTSP via 127.0.0.1:8554)."));

    connect(refresh, &QPushButton::clicked, this, &AddCameraDialog::refreshGo2rtc);
    auto import = [this](QListWidgetItem* item) {
        if (!item || item->data(Qt::UserRole).toString().isEmpty()) return;
        const QString name = item->data(Qt::UserRole).toString();
        name_input_->setText(name);
        url_input_->setText(QString("rtsp://127.0.0.1:8554/%1").arg(name));
        type_combo_->setCurrentIndex(type_combo_->findData("rtsp"));
    };
    connect(go2rtc_list_, &QListWidget::itemClicked, this, import);
    connect(go2rtc_list_, &QListWidget::itemDoubleClicked, this,
            [this, import](QListWidgetItem* item) {
                import(item);
                if (!url_input_->text().isEmpty()) accept();
            });

    tabs->addTab(tab, "📡 GO2RTC");
    refreshGo2rtc();
}

void AddCameraDialog::refreshGo2rtc() {
    if (!go2rtc_list_) return;
    go2rtc_list_->clear();
    auto* mgr = new QNetworkAccessManager(this);
    auto* reply = mgr->get(QNetworkRequest(QUrl("http://127.0.0.1:1984/api/streams")));
    connect(reply, &QNetworkReply::finished, this, [this, reply, mgr] {
        reply->deleteLater();
        mgr->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            auto* item = new QListWidgetItem("go2rtc not reachable on 127.0.0.1:1984");
            item->setFlags(Qt::NoItemFlags);
            go2rtc_list_->addItem(item);
            return;
        }
        const QJsonObject streams = QJsonDocument::fromJson(reply->readAll()).object();
        if (streams.isEmpty()) {
            auto* item = new QListWidgetItem("no streams configured in go2rtc");
            item->setFlags(Qt::NoItemFlags);
            go2rtc_list_->addItem(item);
            return;
        }
        for (auto it = streams.begin(); it != streams.end(); ++it) {
            auto* item = new QListWidgetItem(it.key());
            item->setData(Qt::UserRole, it.key());
            go2rtc_list_->addItem(item);
        }
    });
}

}  // namespace ui
