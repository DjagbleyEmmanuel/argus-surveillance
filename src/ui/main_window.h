#pragma once

#include <QCheckBox>
#include <QComboBox>
#include <QGridLayout>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QMap>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QSplitter>
#include <QTimer>
#include <QTabWidget>

#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/camera.h"
#include "core/detection_worker.h"
#include "core/face_recognizer.h"
#include "core/object_detector.h"
#include "core/phone_server.h"
#include "core/settings.h"
#include "ui/add_camera_dialog.h"
#include "ui/camera_widget.h"
#include "ui/detached_camera_window.h"

namespace ui {

// Main application window. Mirrors ui/main_window.py:
//  - header (theme / layout / gallery / face-db / about / add)
//  - grid view + side drawer with two tabs: CONTROLS + ALERT LOG
//  - full control panel: detection modules, YOLO tuning, HUD visuals, lighting,
//    master recording, sensitivity, poll rate, GPU label, cam list, stop-all
//  - spotlight mode + floating slide-out drawer handle
//  - per-camera widget wiring (popout / spotlight / recording / res/fps/fmt)
//  - persistent settings (theme, modules, yolo, visuals, lighting, cameras)
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);

    // regression self-test (drives the YOLO tuning sliders offscreen)
    int selftestYoloSliders();
    // regression self-test (exercises zoom/night/wheel/fps on live camera cards)
    int selftestCanvas();
    // regression self-test (writes a synthetic clip and checks its fps tag)
    int selftestRecord();
    // regression self-test (every theme must actually apply, no shadowing)
    int selftestTheme();

 signals:
    // Emitted from the background open-thread so adding a camera never blocks
    // the GUI. The slots run on the main thread (auto-queued).
    void cameraOpened(QString cid, bool silent);
    void cameraOpenFailed(QString cid, bool silent);

 protected:
    void closeEvent(QCloseEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

 private slots:
    void onAddCamera();
    void onConnectPhone();
    void onUsbScanFinished(std::vector<core::UsbCamera> cams);
    void pollCamera(const QString& cid);
    void onLightingChange(int value);
    void onLightModeChanged(int index);
    void onCameraOpened(QString cid, bool silent);
    void onCameraOpenFailed(QString cid, bool silent);
    void forgetOpenWorker(const QString& cid);

private:
    void setupUi();
    void buildMenuBar();
    void openFaceManager();
    void openRecordingsDialog();
    void showCameraDiagnostics();
    void closeAllDetached();
    void detectCameras();  // async USB scan
    void loadSavedSettings();
    void restoreCameras();
    // Debounced: every control writes here, so the JSON is only touched once
    // the user stops dragging instead of once per slider tick.
    void saveSettings();
    void saveSettingsNow();
    void scheduleSave();

    QWidget* buildControlPanel();
    QWidget* buildEventLogPanel();
    QScrollArea* wrapInScroll(QWidget* w);

    void addCamera(const core::CameraConfig& cfg, bool silent = false);
    void removeCamera(const QString& cid);
    void refreshGrid();
    void refreshCamList();
    void refreshStatus();
    void createWidget(const QString& cid, const core::CameraConfig& cfg = {});
    void applyLightingTo(CameraWidget* w);
    void applyClaheToAll();
    void detachCamera(CameraWidget* widget);
    void toggleSpotlight(CameraWidget* widget);

    // wiring helpers
    void setGlobalModule(const QString& key, bool enabled);
    // Push every global control value into one worker, using that camera's own
    // armed-record state (a card's REC button must survive a global toggle).
    void applyWorkerSettings(const QString& cid, int rec_override = -1);
    void refreshYoloLabel();
    void addEventLog(const QString& text, const QString& color_hex);

    // header
    QComboBox* theme_combo_ = nullptr;
    QComboBox* grid_combo_ = nullptr;
    QLabel* gpu_label_ = nullptr;
    QList<QAction*> layout_actions_;

    // drawer
    QTabWidget* drawer_tabs_ = nullptr;
    QWidget* drawer_ = nullptr;
    QPushButton* drawer_handle_ = nullptr;
    QSplitter* body_splitter_ = nullptr;

    // detection modules
    QCheckBox* motion_cb_ = nullptr;
    QCheckBox* human_cb_ = nullptr;
    QCheckBox* face_cb_ = nullptr;
    QCheckBox* object_cb_ = nullptr;
    QCheckBox* record_cb_ = nullptr;

    // yolo tuning
    QLabel* yolo_model_label_ = nullptr;
    QPushButton* yolo_reset_btn_ = nullptr;
    QSlider* yolo_conf_slider_ = nullptr;
    QSlider* yolo_nms_slider_ = nullptr;
    QComboBox* yolo_size_combo_ = nullptr;
    QSlider* yolo_min_slider_ = nullptr;
    QSlider* yolo_dark_slider_ = nullptr;

    // visuals
    QCheckBox* hud_cb_ = nullptr;
    QCheckBox* night_cb_ = nullptr;
    QCheckBox* obj_cb_ = nullptr;
    QCheckBox* scan_cb_ = nullptr;

    // lighting
    QComboBox* light_mode_combo_ = nullptr;
    QSlider* light_brightness_ = nullptr;
    QSlider* light_contrast_ = nullptr;
    QSlider* light_saturation_ = nullptr;
    QSlider* light_warmth_ = nullptr;
    int light_brightness_val_ = 0;
    int light_contrast_val_ = 100;
    int light_saturation_val_ = 100;
    int light_warmth_val_ = 0;

    // Task 2 CLAHE night-vision tuning
    QSlider* clahe_clip_slider_ = nullptr;
    QSlider* clahe_tile_slider_ = nullptr;
    QCheckBox* clahe_denoise_cb_ = nullptr;
    QCheckBox* clahe_gamma_cb_ = nullptr;
    QCheckBox* clahe_desat_cb_ = nullptr;

    // recording / performance
    QPushButton* global_pause_btn_ = nullptr;
    QSlider* sens_slider_ = nullptr;
    QComboBox* poll_combo_ = nullptr;

    // cam list + event log + status
    QVBoxLayout* cam_list_layout_ = nullptr;
    QMap<QString, QLabel*> cam_list_labels_;
    QListWidget* event_list_ = nullptr;

    std::vector<core::UsbCamera> usb_cameras_;
    UsbScanWorker* usb_scan_thread_ = nullptr;
    // Saved camera configs, replayed once the USB discovery scan is done.
    std::vector<core::CameraConfig> pending_camera_cfgs_;
    bool cameras_restored_ = false;
    // Saved feeds that could not be opened at launch. Kept in the config so a
    // camera that is merely unplugged/busy is not erased.
    std::vector<core::CameraConfig> known_unavailable_;
    bool settings_loaded_once_ = false;

    QMap<QString, std::shared_ptr<core::CameraSource>> cameras_;
    QMap<QString, std::shared_ptr<core::DetectionWorker>> workers_;
    QMap<QString, CameraWidget*> widgets_;
    QMap<QString, DetachedCameraWindow*> detached_;
    QMap<QString, QTimer*> timers_;
    // Cameras whose open() is still running on a background thread. Kept out of
    // cameras_ until the device is actually online so the GUI never blocks.
    QMap<QString, std::shared_ptr<core::CameraSource>> pending_cameras_;
    QMap<QString, core::CameraConfig> pending_cfgs_;
    // Owned, joinable open threads. Replaced a detached std::thread that
    // emitted through `this` and could outlive the window.
    QList<CameraOpenWorker*> open_workers_;

    QTimer* status_timer_ = nullptr;
    QTimer* save_timer_ = nullptr;
    // Cached recording-directory size; a directory walk per status refresh is
    // wasted work at 1 Hz. The cache has a short TTL so new clips show up.
    qint64 cached_media_bytes_ = -1;
    qint64 cached_media_at_ms_ = 0;

    std::shared_ptr<core::ObjectDetector> object_detector_;
    std::shared_ptr<core::FaceRecognizer> face_recognizer_;

    // LAN receiver for phone cameras (page + frame upload over HTTPS,
    // loopback MJPEG for the in-app CameraSource).
    core::PhoneCameraServer* phone_server_ = nullptr;
    int phone_http_port_ = 8777;
    int phone_https_port_ = 8778;

    // Root for recordings/ and snapshots/ (persisted; "" in settings = auto).
    QString media_root_;

    QString current_theme_ = "Cyberpunk Neon";
    int grid_cols_ = 2;
    int polls_per_sec_ = 30;
    int mic_volume_ = 20;   // live-monitor capture volume (persisted)
    QString spotlight_cid_;

    // event-log dedup
    struct EventStamp { QString text; qint64 when; };
    std::vector<EventStamp> recent_events_;
    // Last recording flag seen per feed, so pollCamera() only touches the
    // header button on an actual transition.
    QMap<QString, bool> last_rec_state_;
    // Armed-record state per feed, independent of the global auto-record box.
    QMap<QString, bool> rec_armed_;

    QWidget* grid_host_ = nullptr;
    QGridLayout* grid_layout_ = nullptr;
    QLabel* grid_placeholder_ = nullptr;
    // How many columns/rows of the grid layout currently carry stretch factors,
    // so shrinking the layout can clear the leftovers.
    int grid_cols_stretched_ = 0;
    int grid_rows_stretched_ = 0;
};

}  // namespace ui
