#pragma once

#include <QComboBox>
#include <QDialog>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QString>
#include <QThread>

#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "core/camera.h"

class QLabel;
class QTabWidget;
class QTimer;

namespace core {
class PhoneCameraServer;
}

namespace ui {

// Background USB re-scan so the GUI never blocks on sequential v4l2-ctl probes.
class UsbScanWorker : public QThread {
    Q_OBJECT
public:
    explicit UsbScanWorker(QObject* parent = nullptr) : QThread(parent) {}
    ~UsbScanWorker() override {
        requestInterruption();
        wait();
    }

signals:
    void finishedScan(std::vector<core::UsbCamera>);

protected:
    void run() override {
        try {
            emit finishedScan(core::CameraSource::detectUsbCameras());
        } catch (...) {
            emit finishedScan({});
        }
    }
};

// Background device open. CameraSource::open() can block for seconds on a dead
// RTSP node, so it must not run on the GUI thread.
//
// This deliberately replaces a detached std::thread that emitted a signal
// through `this`: closing the window mid-open meant the thread touched a
// destroyed MainWindow. A QThread is owned, joined in closeEvent() and dies
// with the window, so the failure mode is gone.
class CameraOpenWorker : public QThread {
    Q_OBJECT
public:
    CameraOpenWorker(QString cid, std::shared_ptr<core::CameraSource> camera,
                     bool silent, QObject* parent = nullptr)
        : QThread(parent), cid_(std::move(cid)), camera_(std::move(camera)),
          silent_(silent) {}
    ~CameraOpenWorker() override {
        requestInterruption();
        wait();
    }

    QString cameraId() const { return cid_; }

signals:
    void opened(QString cid, bool silent);
    void failed(QString cid, bool silent);

protected:
    void run() override {
        bool ok = false;
        try {
            ok = camera_->open();
        } catch (...) {
            ok = false;
        }
        // requestInterruption() is only honoured by the GUI side; emit anyway so
        // a pending camera is either added or reported, never silently lost.
        if (ok) emit opened(cid_, silent_);
        else emit failed(cid_, silent_);
    }

private:
    QString cid_;
    std::shared_ptr<core::CameraSource> camera_;
    bool silent_ = false;
};

// "Connect Surveillance Camera Feed" dialog.
// Port notes vs. Python: the USB list excludes indices already streaming
// (excludeIndices), and selection stores the index on the item so a skipped
// row can never yield a stale name.
class AddCameraDialog : public QDialog {
    Q_OBJECT
public:
    explicit AddCameraDialog(std::vector<core::UsbCamera> usb_cameras = {},
                             std::set<int> exclude_indices = {},
                             QWidget* parent = nullptr,
                             core::PhoneCameraServer* phone_server = nullptr,
                             int initial_tab = 0);

    struct Result {
        std::string name;
        std::string type;   // "usb" | "rtsp" | "http"
        std::string url;
        std::string pixel_format;
    };
    std::optional<Result> getResult() const { return result_; }

private slots:
    void onUsbSelected(int row);
    void onRefreshUsb();
    void onScanFinished(std::vector<core::UsbCamera> cams);

private:
    void populateList(const std::vector<core::UsbCamera>& cams);
    void buildPhoneTab(QTabWidget* tabs);
    void buildGo2rtcTab(QTabWidget* tabs);
    void refreshGo2rtc();
    void refreshPhoneInfo();
    void newPhoneLink();
    void updatePhoneLink();

    std::vector<core::UsbCamera> usb_cameras_;
    std::set<int> exclude_indices_;
    std::optional<Result> result_;

    QListWidget* usb_list_ = nullptr;
    QListWidget* go2rtc_list_ = nullptr;
    QLineEdit* url_input_ = nullptr;
    QLineEdit* name_input_ = nullptr;
    QComboBox* type_combo_ = nullptr;
    QComboBox* pixel_combo_ = nullptr;
    QPushButton* refresh_btn_ = nullptr;
    UsbScanWorker* scan_thread_ = nullptr;

    core::PhoneCameraServer* phone_server_ = nullptr;
    QString phone_sid_;
    QStringList phone_known_sids_;
    QComboBox* phone_existing_ = nullptr;
    QLineEdit* phone_url_ = nullptr;
    QLabel* phone_qr_ = nullptr;
    QLabel* phone_status_ = nullptr;
    QTimer* phone_timer_ = nullptr;
};

}  // namespace ui
