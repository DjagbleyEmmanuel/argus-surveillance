#include "ui/main_window.h"

#include "core/paths.h"
#include "core/audio.h"
#include "ui/about_dialog.h"
#include "ui/face_manager_dialog.h"
#include "ui/recordings_dialog.h"
#include "ui/theme.h"

#include <QCheckBox>
#include <thread>
#include <QApplication>
#include <QCloseEvent>
#include <QElapsedTimer>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QSplitter>
#include <QStatusBar>
#include <QStringList>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <utility>

namespace ui {

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle(QString("Argus Tactical Vision Suite  —  v%1").arg(ARGUS_VERSION));
    setWindowIcon(QIcon(":/icons/app.png"));
    setMinimumSize(1024, 640);
    resize(1600, 950);

    object_detector_ = std::make_shared<core::ObjectDetector>(core::modelsDir());
    face_recognizer_ = std::make_shared<core::FaceRecognizer>("faces");

    setupUi();
    buildMenuBar();

    // Debounced settings writer. Every slider/checkbox used to call
    // saveSettings() directly, i.e. one full JSON serialise + fsync per tick of
    // every slider (20+ full writes during startup alone).
    save_timer_ = new QTimer(this);
    save_timer_->setSingleShot(true);
    save_timer_->setInterval(400);
    connect(save_timer_, &QTimer::timeout, this, &MainWindow::saveSettingsNow);

    // Nothing refreshed the status bar or the camera list on its own, so both
    // went stale the moment a camera dropped: the counts froze at whatever they
    // were when the feed last changed.
    status_timer_ = new QTimer(this);
    status_timer_->setInterval(1000);
    connect(status_timer_, &QTimer::timeout, this, [this] {
        refreshStatus();
        refreshCamList();
    });

    detectCameras();
    loadSavedSettings();  // UI state now; camera restore is deferred
    status_timer_->start();

    connect(this, &MainWindow::cameraOpened, this, &MainWindow::onCameraOpened);
    connect(this, &MainWindow::cameraOpenFailed, this, &MainWindow::onCameraOpenFailed);
}

// ---------------------------------------------------------------------------
// menu bar (keyboard-driven access to everything in the header + drawer)
// ---------------------------------------------------------------------------
void MainWindow::buildMenuBar() {
    QMenu* m_cam = menuBar()->addMenu("&Cameras");
    QAction* a_add = m_cam->addAction("&Add Camera…");
    a_add->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_A));
    connect(a_add, &QAction::triggered, this, &MainWindow::onAddCamera);
    QAction* a_phone = m_cam->addAction("📱 Connect &Phone Camera…");
    a_phone->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_P));
    connect(a_phone, &QAction::triggered, this, &MainWindow::onConnectPhone);
    QAction* a_rescan = m_cam->addAction("&Re-scan USB Devices");
    a_rescan->setShortcut(QKeySequence(Qt::Key_F5));
    connect(a_rescan, &QAction::triggered, this, [this] {
        detectCameras();
        statusBar()->showMessage("Re-scanning USB cameras…", 3000);
    });
    m_cam->addSeparator();
    QAction* a_stop = m_cam->addAction("Stop && Clear All");
    a_stop->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Delete));
    connect(a_stop, &QAction::triggered, this, [this] {
        for (auto& [cid, t] : timers_.toStdMap()) { t->stop(); t->deleteLater(); }
        timers_.clear();
        for (auto& [cid, cam] : cameras_.toStdMap()) cam->stop();
        for (auto& [cid, w] : workers_.toStdMap()) w->stop();
        closeAllDetached();
        for (auto& [cid, w] : widgets_.toStdMap()) w->deleteLater();
        cameras_.clear();
        workers_.clear();
        widgets_.clear();
        last_rec_state_.clear();
        rec_armed_.clear();
        known_unavailable_.clear();  // user asked for an empty list: honour it
        spotlight_cid_.clear();
        cached_media_bytes_ = -1;
        refreshGrid();
        refreshCamList();
        refreshStatus();
        scheduleSave();
    });

    QMenu* m_view = menuBar()->addMenu("&View");
    for (int i = 0; i < 3; ++i) {
        QAction* a = m_view->addAction(QString("Layout %1").arg(i + 1));
        a->setShortcut(QKeySequence(Qt::CTRL | Qt::Key(i + 1)));
        a->setCheckable(true);
        a->setChecked(grid_combo_->currentIndex() == i);
        connect(a, &QAction::triggered, this, [this, i] {
            grid_combo_->setCurrentIndex(i);  // drives grid_cols_ + refreshGrid()
        });
        layout_actions_.append(a);
    }
    m_view->addSeparator();
    QAction* a_toggle_drawer = m_view->addAction("Toggle &Controls Drawer");
    a_toggle_drawer->setShortcut(QKeySequence(Qt::Key_F6));
    connect(a_toggle_drawer, &QAction::triggered, this, [this] { drawer_handle_->click(); });
    QAction* a_spot = m_view->addAction("Toggle S&potlight (first feed)");
    a_spot->setShortcut(QKeySequence(Qt::Key_F11));
    connect(a_spot, &QAction::triggered, this, [this] {
        // Toggle, not enter-only: with a spotlight active the old code computed
        // an empty cid and returned, so F11 could never leave spotlight.
        if (!spotlight_cid_.isEmpty() && widgets_.contains(spotlight_cid_)) {
            toggleSpotlight(widgets_.value(spotlight_cid_));
        } else if (!widgets_.isEmpty()) {
            toggleSpotlight(widgets_.value(widgets_.keys().first()));
        }
    });

    QMenu* m_media = menuBar()->addMenu("&Media");
    QAction* a_gal = m_media->addAction("Recordings & Gallery…");
    a_gal->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_G));
    connect(a_gal, &QAction::triggered, this, &MainWindow::openRecordingsDialog);
    QAction* a_faces = m_media->addAction("&Face Database…");
    a_faces->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_F));
    connect(a_faces, &QAction::triggered, this, &MainWindow::openFaceManager);

    QMenu* m_help = menuBar()->addMenu("&Help");
    QAction* a_about = m_help->addAction("&About Argus");
    a_about->setShortcut(QKeySequence::HelpContents);
    connect(a_about, &QAction::triggered, this, [this] {
        AboutDialog dlg(this);
        dlg.exec();
    });
    QAction* a_cams = m_help->addAction("Camera &Diagnostics…");
    connect(a_cams, &QAction::triggered, this, &MainWindow::showCameraDiagnostics);
}

void MainWindow::openFaceManager() {    FaceManagerDialog dlg(face_recognizer_, [this]() -> cv::Mat {
        for (auto* w : widgets_) {
            cv::Mat f = w->latestFrame();
            if (!f.empty()) return f;
        }
        return cv::Mat();
    }, this);
    dlg.exec();
}

void MainWindow::openRecordingsDialog() {
    RecordingsDialog dlg(media_root_, this);
    dlg.exec();
    if (dlg.mediaRoot() != media_root_) {
        // The gallery's folder picker now actually redirects future clips,
        // snapshots and the status-bar storage count. It used to only relabel
        // the dialog while the recorder kept writing to the launch directory.
        media_root_ = dlg.mediaRoot();
        for (auto& [cid, w] : workers_.toStdMap())
            w->setRecordingDir(core::recordingsDir(media_root_).toStdString());
        for (auto* w : widgets_) w->setSnapshotDir(core::snapshotsDir(media_root_));
        scheduleSave();
    }
    cached_media_bytes_ = -1;
    refreshStatus();
}

void MainWindow::showCameraDiagnostics() {
    // Use the scan already cached by the add-camera flow. Running the stream
    // probe here froze the UI for seconds per node and contended with live
    // captures for the same single-owner V4L2 devices.
    const auto& detected = usb_cameras_;
    QStringList lines;
    lines << QString("Detected capture nodes: %1").arg(detected.size());
    for (const auto& c : detected)
        lines << QString("  • %1  →  index %2").arg(QString::fromStdString(c.label))
                     .arg(c.index);
    lines << QString();
    lines << QString("Active feeds:");
    if (cameras_.isEmpty()) {
        lines << QString("  (none)");
    } else {
        for (const auto& [cid, cam] : cameras_.toStdMap()) {
            auto res = cam->resolution();
            lines << QString("  • %1  [%2]  %3x%4 @ %5 fps — %6")
                         .arg(QString::fromStdString(cam->name()),
                              QString::fromStdString(cam->statusString()))
                         .arg(res.first).arg(res.second)
                         .arg(cam->fps(), 0, 'f', 1)
                         .arg(QString::fromStdString(cam->sourceUrl()));
        }
    }
    QMessageBox::information(this, "Camera Diagnostics",
                             lines.join('\n'));
}

// ===========================================================================
// UI construction
// ===========================================================================

void MainWindow::setupUi() {
    auto* central = new QWidget;
    setCentralWidget(central);
    auto* main_layout = new QVBoxLayout(central);
    main_layout->setContentsMargins(0, 0, 0, 0);
    main_layout->setSpacing(0);

    // --- header ---
    auto* header = new QWidget;
    header->setFixedHeight(48);
    auto* h = new QHBoxLayout(header);
    h->setContentsMargins(16, 4, 16, 4);

    auto* title = new QLabel("◆ ARGUS TACTICAL");
    title->setObjectName("headerTitle");
    h->addWidget(title);
    h->addStretch();

    gpu_label_ = new QLabel("⚡ GPU OFF");
    gpu_label_->setStyleSheet("font-size: 11px; font-weight: 700; padding: 0 8px;");
    h->addWidget(gpu_label_);

    h->addWidget(new QLabel("Theme:"));
    theme_combo_ = new QComboBox;
    for (const auto& name : themeNames()) theme_combo_->addItem(name);
    theme_combo_->setCurrentText(current_theme_);
    connect(theme_combo_, QOverload<const QString&>::of(&QComboBox::currentTextChanged),
            this, [this](const QString& name) {
                current_theme_ = name;
                // Application-wide so parentless detached windows and dialogs
                // are themed too (they do not inherit MainWindow's stylesheet).
                qApp->setStyleSheet(buildStylesheet(name));
                scheduleSave();
            });

    h->addWidget(new QLabel("Layout:"));
    grid_combo_ = new QComboBox;
    grid_combo_->addItems({"1 Column", "2x2 Grid", "3x3 Grid"});
    grid_combo_->setCurrentIndex(1);
    connect(grid_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int idx) {
                grid_cols_ = (idx == 0) ? 1 : (idx == 1 ? 2 : 3);
                spotlight_cid_.clear();
                refreshGrid();
                for (int i = 0; i < layout_actions_.size(); ++i)
                    layout_actions_.at(i)->setChecked(i == idx);
            });

    auto* recordings_btn = new QPushButton("🎬 Gallery");
    recordings_btn->setObjectName("primaryBtn");
    connect(recordings_btn, &QPushButton::clicked, this, &MainWindow::openRecordingsDialog);

    auto* add_btn = new QPushButton("⊕ Add Camera");
    add_btn->setObjectName("addBtn");
    connect(add_btn, &QPushButton::clicked, this, &MainWindow::onAddCamera);

    auto* face_db_btn = new QPushButton("👤 Face DB");
    connect(face_db_btn, &QPushButton::clicked, this, &MainWindow::openFaceManager);

    auto* about_btn = new QPushButton("ℹ About");
    connect(about_btn, &QPushButton::clicked, this, [this] {
        AboutDialog dlg(this);
        dlg.exec();
    });

    h->addWidget(theme_combo_);
    h->addWidget(grid_combo_);
    h->addWidget(recordings_btn);
    h->addWidget(add_btn);
    h->addWidget(face_db_btn);
    h->addWidget(about_btn);
    main_layout->addWidget(header);

    // --- body splitter: grid + drawer ---
    body_splitter_ = new QSplitter(Qt::Horizontal);
    body_splitter_->setHandleWidth(2);

    grid_host_ = new QWidget;
    auto* grid_margin = new QVBoxLayout(grid_host_);
    grid_margin->setContentsMargins(4, 4, 4, 4);
    grid_margin->setSpacing(4);
    grid_layout_ = new QGridLayout;
    grid_layout_->setSpacing(4);
    grid_margin->addLayout(grid_layout_);
    grid_margin->addStretch();
    // Scrollable: a full 3x3 grid needs more room than the window can give at
    // its minimum size, and the tiles used to be clipped (footer buttons
    // unreachable). The scroll area only appears when the grid cannot shrink.
    auto* grid_scroll = new QScrollArea;
    grid_scroll->setWidgetResizable(true);
    grid_scroll->setFrameShape(QFrame::NoFrame);
    grid_scroll->setWidget(grid_host_);
    body_splitter_->addWidget(grid_scroll);

    // drawer with tabs
    drawer_ = new QWidget;
    drawer_->setMinimumWidth(300);
    drawer_tabs_ = new QTabWidget(drawer_);
    drawer_tabs_->addTab(wrapInScroll(buildControlPanel()), "🎛 CONTROLS");
    drawer_tabs_->addTab(wrapInScroll(buildEventLogPanel()), "🔔 ALERT LOG");

    auto* dl = new QVBoxLayout(drawer_);
    dl->setContentsMargins(0, 0, 0, 0);
    dl->addWidget(drawer_tabs_);
    body_splitter_->addWidget(drawer_);
    body_splitter_->setSizes({1200, 300});
    main_layout->addWidget(body_splitter_, 1);

    // floating slide-out drawer handle (for spotlight mode)
    drawer_handle_ = new QPushButton("◀ CONTROLS", central);
    drawer_handle_->setFixedHeight(32);
    drawer_handle_->setFixedWidth(95);
    drawer_handle_->setStyleSheet(
        "QPushButton { background: rgba(56,189,248,0.2); color: #38bdf8;"
        "border: 1px solid rgba(56,189,248,0.5);"
        "border-top-left-radius: 8px; border-bottom-left-radius: 8px;"
        "font-weight: 700; font-size: 10px; }"
        "QPushButton:hover { background: rgba(56,189,248,0.4); color: #ffffff; }");
    drawer_handle_->setVisible(false);
    connect(drawer_handle_, &QPushButton::clicked, this, [this] {
        const bool show = !drawer_->isVisible();
        drawer_->setVisible(show);
        // ▶ = the drawer is open (click to push it right); ◀ = closed (click
        // to pull it back in). The old text updated to the previous state.
        drawer_handle_->setText(show ? "▶ CONTROLS" : "◀ CONTROLS");
    });
    drawer_handle_->raise();

    statusBar()->showMessage("Ready.");
    auto* cam_count = new QLabel("Cameras: 0/0 Online");
    auto* storage_count = new QLabel("Disk: 0 MB");
    auto* rec_count = new QLabel("● Idle");
    rec_count->setStyleSheet("color: #f43f5e; font-size: 11px; font-weight: 700;");
    cam_count->setObjectName("camCountLabel");
    storage_count->setObjectName("storageCountLabel");
    rec_count->setObjectName("recCountLabel");
    statusBar()->addPermanentWidget(cam_count);
    statusBar()->addPermanentWidget(storage_count);
    statusBar()->addPermanentWidget(rec_count);

    // One stylesheet for the whole application: a window-level stylesheet would
    // shadow the app-wide one, so picking a theme updated qApp but the main
    // window kept rendering the startup theme.
    qApp->setStyleSheet(buildStylesheet(current_theme_));
}

QWidget* MainWindow::buildControlPanel() {
    auto* panel = new QWidget;
    auto* l = new QVBoxLayout(panel);
    l->setContentsMargins(10, 10, 10, 10);
    l->setSpacing(8);

    // --- Detection Modules ---
    auto* det = new QGroupBox("Detection Modules");
    auto* d = new QVBoxLayout(det);
    motion_cb_ = new QCheckBox("Motion Detection");
    motion_cb_->setChecked(true);
    connect(motion_cb_, &QCheckBox::toggled, this, [this](bool v) { setGlobalModule("motion", v); });
    human_cb_ = new QCheckBox("Human Recognition");
    human_cb_->setChecked(true);
    connect(human_cb_, &QCheckBox::toggled, this, [this](bool v) { setGlobalModule("human", v); });
    face_cb_ = new QCheckBox("Face Recognition");
    face_cb_->setChecked(true);
    connect(face_cb_, &QCheckBox::toggled, this, [this](bool v) { setGlobalModule("face", v); });
    object_cb_ = new QCheckBox("🎯 YOLOv4 Object Detection");
    object_cb_->setChecked(true);
    connect(object_cb_, &QCheckBox::toggled, this, [this](bool v) { setGlobalModule("objects", v); });
    record_cb_ = new QCheckBox("Auto-Record on Event");
    record_cb_->setChecked(false);
    connect(record_cb_, &QCheckBox::toggled, this, [this](bool v) {
        setGlobalModule("recording", v);
        refreshStatus();
        scheduleSave();
    });
    d->addWidget(motion_cb_);
    d->addWidget(human_cb_);
    d->addWidget(face_cb_);
    d->addWidget(object_cb_);
    d->addWidget(record_cb_);
    l->addWidget(det);

    // --- YOLO Tuning ---
    auto* yolo_grp = new QGroupBox("🎯 YOLO Tuning & Model");
    auto* yl = new QVBoxLayout(yolo_grp);
    yl->setSpacing(6);
    yolo_model_label_ = new QLabel("");
    yolo_model_label_->setWordWrap(true);
    yolo_model_label_->setStyleSheet("font-size: 11px; color: #94a3b8;");
    yl->addWidget(yolo_model_label_);

    auto* model_btns = new QHBoxLayout;
    auto* yolo_custom_btn = new QPushButton("Load Custom Weights…");
    connect(yolo_custom_btn, &QPushButton::clicked, this, [this] {
        QString weights = QFileDialog::getOpenFileName(
            this, "Select Custom YOLO Weights (.weights)",
            QDir::homePath(), "Darknet Weights (*.weights)");
        if (weights.isEmpty()) return;
        QString base = weights;
        if (base.endsWith(".weights")) base.chop(8);
        QString cfg = base + ".cfg";
        if (!QFileInfo::exists(cfg)) {
            cfg = QFileDialog::getOpenFileName(
                this, "Select matching .cfg architecture file",
                QFileInfo(weights).absolutePath(), "Darknet Config (*.cfg)");
            if (cfg.isEmpty()) return;
        }
        QString names = base + ".names";
        if (!QFileInfo::exists(names)) names = "";
        bool ok = object_detector_->loadModel(cfg.toStdString(), weights.toStdString(),
                                              names.toStdString());
        if (!ok) {
            QMessageBox::warning(this, "YOLO Model Failed",
                                 "Failed to load model. The bundled YOLOv4-tiny model is still active.");
            object_detector_->loadModel();
        }
        refreshYoloLabel();
    });
    yolo_reset_btn_ = new QPushButton("Reset Bundled");
    yolo_reset_btn_->setEnabled(false);
    connect(yolo_reset_btn_, &QPushButton::clicked, this, [this] {
        object_detector_->loadModel();
        object_cb_->setChecked(true);
        refreshYoloLabel();
    });
    model_btns->addWidget(yolo_custom_btn);
    model_btns->addWidget(yolo_reset_btn_);
    yl->addLayout(model_btns);

    auto add_yolo_slider = [&](const QString& label, const QString& name,
                               QSlider*& slider, QLabel*& val_lbl, int lo, int hi,
                               int val, const std::function<QString(int)>& fmt) {
        yl->addWidget(new QLabel(label));
        slider = new QSlider(Qt::Horizontal);
        slider->setObjectName(name);
        slider->setRange(lo, hi);
        slider->setValue(val);
        val_lbl = new QLabel(fmt(val));
        val_lbl->setStyleSheet("font-size: 11px;");
        QLabel* value_label = val_lbl;
        connect(slider, &QSlider::valueChanged, this, [this, fmt, value_label](int v) {
            value_label->setText(fmt(v));
            refreshYoloLabel();
            scheduleSave();
        });
        yl->addWidget(slider);
        yl->addWidget(val_lbl);
    };
    QLabel* yolo_conf_val = nullptr;
    add_yolo_slider("Confidence Threshold:", "yolo_conf",
                    yolo_conf_slider_, yolo_conf_val, 5, 95, 50,
                    [](int v) { return QString("%1%").arg(v); });
    connect(yolo_conf_slider_, &QSlider::valueChanged, this, [this](int v) {
        object_detector_->setConfThreshold(v / 100.0f);
    });
    QLabel* yolo_nms_val = nullptr;
    add_yolo_slider("NMS Overlap:", "yolo_nms",
                    yolo_nms_slider_, yolo_nms_val, 10, 90, 45,
                    [](int v) { return QString("%1%").arg(v); });
    connect(yolo_nms_slider_, &QSlider::valueChanged, this, [this](int v) {
        object_detector_->setNmsThreshold(v / 100.0f);
    });

    yl->addWidget(new QLabel("Inference Input Size:"));
    yolo_size_combo_ = new QComboBox;
    yolo_size_combo_->addItems({"160", "192", "224", "256", "288", "320", "384", "416"});
    yolo_size_combo_->setCurrentText("288");
    connect(yolo_size_combo_, QOverload<const QString&>::of(&QComboBox::currentTextChanged),
            this, [this](const QString& t) {
                bool ok = false;
                int v = t.toInt(&ok);
                if (ok) object_detector_->setInputSize(v);
                refreshYoloLabel();
                scheduleSave();
            });
    yl->addWidget(yolo_size_combo_);

    QLabel* yolo_min_val = nullptr;
    add_yolo_slider("Minimum Object Size (% of frame):", "yolo_min",
                    yolo_min_slider_, yolo_min_val, 2, 100, 2,
                    [](int v) { return QString("%1%").arg(v); });
    connect(yolo_min_slider_, &QSlider::valueChanged, this, [this](int v) {
        object_detector_->setMinSizePercent(v / 100.0f);
    });
    QLabel* yolo_dark_val = nullptr;
    add_yolo_slider("Dark-Frame Noise Gate:", "yolo_dark",
                    yolo_dark_slider_, yolo_dark_val, 0, 80, 20,
                    [](int v) { return QString::number(v); });
    connect(yolo_dark_slider_, &QSlider::valueChanged, this, [this](int v) {
        object_detector_->setDarkGate(v);
    });
    l->addWidget(yolo_grp);
    refreshYoloLabel();

    // --- HUD & Visuals ---
    auto* hud_grp = new QGroupBox("Sci-Fi HUD & Visuals");
    auto* h_box = new QVBoxLayout(hud_grp);
    hud_cb_ = new QCheckBox("Target Reticles & HUD");
    hud_cb_->setChecked(true);
    connect(hud_cb_, &QCheckBox::toggled, this, [this](bool v) {
        for (auto* w : widgets_) w->setShowHud(v);
    });
    night_cb_ = new QCheckBox("🌙 Digital Night Vision (CLAHE)");
    connect(night_cb_, &QCheckBox::toggled, this, [this](bool v) {
        for (auto* w : widgets_) w->setShowNightVision(v);
    });
    obj_cb_ = new QCheckBox("🎯 YOLO Object Labels");
    obj_cb_->setChecked(true);
    connect(obj_cb_, &QCheckBox::toggled, this, [this](bool v) {
        for (auto* w : widgets_) w->setShowObjectLabels(v);
    });
    scan_cb_ = new QCheckBox("CRT Scanline Filter");
    connect(scan_cb_, &QCheckBox::toggled, this, [this](bool v) {
        for (auto* w : widgets_) w->setShowScanlines(v);
    });
    h_box->addWidget(hud_cb_);
    h_box->addWidget(night_cb_);
    h_box->addWidget(obj_cb_);
    h_box->addWidget(scan_cb_);
    l->addWidget(hud_grp);

    // --- Lighting & Color ---
    auto* light_grp = new QGroupBox("Lighting & Color");
    auto* lg = new QVBoxLayout(light_grp);
    auto* mode_row = new QHBoxLayout;
    mode_row->addWidget(new QLabel("Light Mode:"));
    light_mode_combo_ = new QComboBox;
    light_mode_combo_->addItem("Auto", "auto");
    light_mode_combo_->addItem("Day", "day");
    light_mode_combo_->addItem("Night", "night");
    connect(light_mode_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onLightModeChanged);
    mode_row->addWidget(light_mode_combo_);
    lg->addLayout(mode_row);

    auto add_light_row = [&](const QString& label, QSlider*& slider, int lo, int hi, int val) {
        auto* row = new QHBoxLayout;
        row->addWidget(new QLabel(label));
        slider = new QSlider(Qt::Horizontal);
        slider->setRange(lo, hi);
        slider->setValue(val);
        connect(slider, &QSlider::valueChanged, this, &MainWindow::onLightingChange);
        row->addWidget(slider);
        lg->addLayout(row);
    };
    add_light_row("Brightness:", light_brightness_, -100, 100, 0);
    add_light_row("Contrast:", light_contrast_, 50, 180, 100);
    add_light_row("Saturation:", light_saturation_, 0, 200, 100);
    add_light_row("Warmth:", light_warmth_, -100, 100, 0);
    l->addWidget(light_grp);

    // --- Night Vision CLAHE (Task 2) ---
    auto* clahe_grp = new QGroupBox("🌙 Night Vision CLAHE");
    auto* clh = new QVBoxLayout(clahe_grp);
    clh->setSpacing(6);

    auto add_clahe_row = [&](const QString& label, QSlider*& slider,
                             QLabel*& val_lbl, int lo, int hi, int val,
                             const QString& suffix) {
        auto* row = new QHBoxLayout;
        row->addWidget(new QLabel(label));
        slider = new QSlider(Qt::Horizontal);
        slider->setRange(lo, hi);
        slider->setValue(val);
        val_lbl = new QLabel(QString("%1%2").arg(val).arg(suffix));
        val_lbl->setStyleSheet("font-size: 11px; min-width: 40px;");
        row->addWidget(slider);
        row->addWidget(val_lbl);
        clh->addLayout(row);
    };
    QLabel* clip_val = nullptr;
    add_clahe_row("CLAHE Clip:", clahe_clip_slider_, clip_val, 10, 80, 35, " (3.5)");
    connect(clahe_clip_slider_, &QSlider::valueChanged, this,
            [this, clip_val](int v) {
                clip_val->setText(QString("%1 (%2)").arg(v).arg(v / 10.0, 0, 'f', 1));
                applyClaheToAll();
                scheduleSave();
            });
    QLabel* tile_val = nullptr;
    add_clahe_row("Tile Size:", clahe_tile_slider_, tile_val, 2, 16, 8, "");
    connect(clahe_tile_slider_, &QSlider::valueChanged, this,
            [this, tile_val](int v) {
                tile_val->setText(QString::number(v));
                applyClaheToAll();
                scheduleSave();
            });

    auto add_clahe_cb = [&](const QString& label, QCheckBox*& cb, bool checked) {
        cb = new QCheckBox(label);
        cb->setChecked(checked);
        clh->addWidget(cb);
    };
    add_clahe_cb("Pre-CLAHE Denoise", clahe_denoise_cb_, true);
    add_clahe_cb("Reactive Gamma Lift", clahe_gamma_cb_, true);
    add_clahe_cb("Auto-Desaturate in Low Light", clahe_desat_cb_, true);
    for (auto* cb : {clahe_denoise_cb_, clahe_gamma_cb_, clahe_desat_cb_}) {
        connect(cb, &QCheckBox::toggled, this, [this](bool) {
            applyClaheToAll();
            scheduleSave();
        });
    }
    l->addWidget(clahe_grp);

    // --- Master Recording Controls ---
    auto* rec_grp = new QGroupBox("Master Recording Controls");
    auto* rc = new QVBoxLayout(rec_grp);
    auto* global_stop_btn = new QPushButton("⏹ Stop All Recordings");
    global_stop_btn->setObjectName("dangerBtn");
    connect(global_stop_btn, &QPushButton::clicked, this, [this] {
        int stopped = 0;
        for (auto& [cid, w] : workers_.toStdMap()) {
            if (w->isRecording()) { w->stopRecording(); ++stopped; }
        }
        refreshStatus();
    });
    rc->addWidget(global_stop_btn);

    global_pause_btn_ = new QPushButton("⏸ Pause All Streams");
    connect(global_pause_btn_, &QPushButton::clicked, this, [this] {
        if (workers_.isEmpty()) return;
        int paused = 0;
        for (auto& [cid, w] : workers_.toStdMap()) paused += w->isPaused() ? 1 : 0;
        const bool resume_all = paused == workers_.size();
        for (auto& [cid, w] : workers_.toStdMap()) {
            if (resume_all ? w->isPaused() : !w->isPaused()) w->togglePause();
        }
        global_pause_btn_->setText(resume_all ? "⏸ Pause All Streams"
                                              : "⏸ Resume Streams");
        refreshStatus();
    });
    rc->addWidget(global_pause_btn_);
    l->addWidget(rec_grp);

    // --- Detection Sensitivity ---
    auto* sens_grp = new QGroupBox("Detection Sensitivity");
    auto* sg = new QVBoxLayout(sens_grp);
    sg->addWidget(new QLabel("Motion Threshold:"));
    sens_slider_ = new QSlider(Qt::Horizontal);
    sens_slider_->setRange(500, 25000);
    sens_slider_->setValue(5000);
    auto* sens_val = new QLabel("5000 px");
    sens_val->setStyleSheet("font-size: 11px;");
    connect(sens_slider_, &QSlider::valueChanged, this, [this, sens_val](int v) {
        sens_val->setText(QString("%1 px").arg(v));
        for (const auto& cid : workers_.keys()) applyWorkerSettings(cid);
    });
    sg->addWidget(sens_slider_);
    sg->addWidget(sens_val);
    l->addWidget(sens_grp);

    // --- Refresh & Performance ---
    auto* perf_grp = new QGroupBox("Refresh & Performance");
    auto* pg = new QVBoxLayout(perf_grp);
    pg->addWidget(new QLabel("Target Poll Rate (FPS):"));
    poll_combo_ = new QComboBox;
    poll_combo_->addItems({"15", "30", "60"});
    poll_combo_->setCurrentText("30");
    connect(poll_combo_, QOverload<const QString&>::of(&QComboBox::currentTextChanged),
            this, [this](const QString& t) {
                bool ok = false;
                int v = t.toInt(&ok);
                if (!ok) return;
                polls_per_sec_ = v;
                for (auto& [cid, timer] : timers_.toStdMap()) timer->setInterval(1000 / v);
                scheduleSave();
            });
    pg->addWidget(poll_combo_);

    auto* gpu_cb = new QCheckBox("Hardware Acceleration");
    gpu_cb->setChecked(true);
    gpu_cb->setEnabled(false);
    pg->addWidget(gpu_cb);
    l->addWidget(perf_grp);

    // --- Active Camera Feeds ---
    auto* cam_grp = new QGroupBox("Active Camera Feeds");
    auto* cl = new QVBoxLayout(cam_grp);
    auto* cam_list_host = new QWidget;
    cam_list_layout_ = new QVBoxLayout(cam_list_host);
    cam_list_layout_->setContentsMargins(0, 0, 0, 0);
    cam_list_layout_->setSpacing(2);
    auto* cam_scroll = new QScrollArea;
    cam_scroll->setWidgetResizable(true);
    cam_scroll->setWidget(cam_list_host);
    cam_scroll->setMinimumHeight(100);
    cam_scroll->setMaximumHeight(160);
    cam_scroll->setStyleSheet("QScrollArea { border: none; }");
    cl->addWidget(cam_scroll);
    l->addWidget(cam_grp);

    l->addStretch();

    auto* stop_btn = new QPushButton("⏻ Stop & Clear All");
    stop_btn->setObjectName("dangerBtn");
    connect(stop_btn, &QPushButton::clicked, this, [this] {
        QMessageBox::StandardButton reply = QMessageBox::question(
            this, "Confirm Stop All",
            "Stop all camera feeds and terminate active workers?",
            QMessageBox::Yes | QMessageBox::No);
        if (reply != QMessageBox::Yes) return;
        for (auto& [cid, t] : timers_.toStdMap()) { t->stop(); t->deleteLater(); }
        timers_.clear();
        for (auto& [cid, w] : workers_.toStdMap()) w->stop();
        for (auto& [cid, cam] : cameras_.toStdMap()) cam->stop();
        closeAllDetached();
        for (auto& [cid, w] : widgets_.toStdMap()) w->deleteLater();
        cameras_.clear();
        workers_.clear();
        widgets_.clear();
        last_rec_state_.clear();
        rec_armed_.clear();
        known_unavailable_.clear();  // user asked for an empty list: honour it
        spotlight_cid_.clear();
        cached_media_bytes_ = -1;
        refreshGrid();
        refreshCamList();
        refreshStatus();
        scheduleSave();
    });
    l->addWidget(stop_btn);

    return panel;
}

QWidget* MainWindow::buildEventLogPanel() {
    auto* panel = new QWidget;
    auto* l = new QVBoxLayout(panel);
    l->setContentsMargins(8, 8, 8, 8);
    l->setSpacing(8);

    auto* hdr = new QHBoxLayout;
    hdr->setContentsMargins(2, 2, 2, 4);
    auto* lbl = new QLabel("Live Security Triggers");
    lbl->setStyleSheet("font-weight: 700; font-size: 12px; color: #f8fafc;");
    auto* clear_btn = new QPushButton("🗑 Clear Log");
    clear_btn->setObjectName("dangerBtn");
    clear_btn->setStyleSheet(
        "QPushButton#dangerBtn { padding: 4px 10px; font-size: 11px; font-weight: 600; border-radius: 6px; }");
    connect(clear_btn, &QPushButton::clicked, this, [this] {
        event_list_->clear();
        recent_events_.clear();
    });
    hdr->addWidget(lbl);
    hdr->addStretch();
    hdr->addWidget(clear_btn);
    l->addLayout(hdr);

    event_list_ = new QListWidget;
    event_list_->setMinimumHeight(240);
    l->addWidget(event_list_, 1);
    return panel;
}

QScrollArea* MainWindow::wrapInScroll(QWidget* w) {
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setWidget(w);
    scroll->setStyleSheet("QScrollArea { border: none; background: transparent; }");
    return scroll;
}

// ===========================================================================
// camera lifecycle
// ===========================================================================

void MainWindow::detectCameras() {
    if (usb_scan_thread_) {
        if (usb_scan_thread_->isRunning()) {
            // Never block the GUI (or delete a running QThread) on a re-scan:
            // the running scan will report its own results.
            statusBar()->showMessage("USB scan already running…", 2000);
            return;
        }
        // A finished-but-undelivered finishedScan would otherwise hit the NEW
        // thread object and wait on it. Drop the stale connection first.
        usb_scan_thread_->disconnect(this);
        usb_scan_thread_->deleteLater();
        usb_scan_thread_ = nullptr;
    }
    usb_cameras_.clear();
    usb_scan_thread_ = new UsbScanWorker(this);
    connect(usb_scan_thread_, &UsbScanWorker::finishedScan,
            this, &MainWindow::onUsbScanFinished);
    usb_scan_thread_->start();
}

void MainWindow::onUsbScanFinished(std::vector<core::UsbCamera> cams) {
    usb_cameras_ = std::move(cams);
    if (usb_scan_thread_) {        // finishedScan is emitted from run(); the thread is still winding down.
        usb_scan_thread_->wait();
        usb_scan_thread_->deleteLater();
        usb_scan_thread_ = nullptr;
    }
    // Restore the saved feeds only now. The scan stream-probes each node with
    // v4l2-ctl, and doing that concurrently with our own VideoCapture::open()
    // on the same node makes one of the two fail ("can't open camera by
    // index") — the device is single-owner.
    if (!cameras_restored_) {
        cameras_restored_ = true;
        restoreCameras();
    }
}

void MainWindow::onAddCamera() {
    std::set<int> active;
    auto note_usb = [&active](const core::CameraConfig& cfg) {
        if (cfg.type != "usb") return;
        try { active.insert(std::stoi(cfg.url)); } catch (...) {}
    };
    for (const auto& [cid, cam] : cameras_.toStdMap()) {
        if (cam->sourceType() == core::CameraType::USB) {
            try { active.insert(std::stoi(cam->sourceUrl())); } catch (...) {}
        }
    }
    // A device still opening is not in cameras_ yet but is just as busy.
    for (const auto& cfg : std::as_const(pending_cfgs_)) note_usb(cfg);
    AddCameraDialog dialog(usb_cameras_, active, this, phone_server_);
    if (dialog.exec() == QDialog::Accepted) {
        auto res = dialog.getResult();
        if (res) {
            core::CameraConfig cfg;
            cfg.name = res->name;
            cfg.type = res->type;
            cfg.url = res->url;
            cfg.pixel_format = res->pixel_format;
            addCamera(cfg, false);
        }
    }
}

void MainWindow::onConnectPhone() {
    AddCameraDialog dialog(usb_cameras_, {}, this, phone_server_, 2);
    if (dialog.exec() != QDialog::Accepted) return;
    auto res = dialog.getResult();
    if (!res) return;
    core::CameraConfig cfg;
    cfg.name = res->name;
    cfg.type = res->type;
    cfg.url = res->url;
    cfg.pixel_format = res->pixel_format;
    addCamera(cfg, false);
}

void MainWindow::addCamera(const core::CameraConfig& cfg, bool silent) {
    core::CameraType type = core::CameraType::USB;
    if (cfg.type == "rtsp") type = core::CameraType::RTSP;
    else if (cfg.type == "http") type = core::CameraType::HTTP;

    // Never add the same source twice while it is opening or open. The pending
    // check matters for USB: the device is not in cameras_ until open()
    // succeeds, so it used to be offered again and two handles raced for the
    // same single-owner V4L2 node.
    for (const auto& pc : std::as_const(pending_cfgs_)) {
        if (pc.type == cfg.type && pc.url == cfg.url) {
            if (!silent)
                QMessageBox::warning(this, "Camera Already Connecting",
                    QString("'%1' is already being connected.")
                        .arg(QString::fromStdString(cfg.name)));
            return;
        }
    }
    for (const auto& [cid, cam] : cameras_.toStdMap()) {
        if (cam->sourceUrl() == cfg.url) {
            if (silent) return;
            QMessageBox::warning(this, "Camera In Use",
                QString("'%1' is already streaming.\n\nRe-connecting it would break the existing feed.")
                    .arg(QString::fromStdString(cfg.name)));
            return;
        }
    }

    if (type == core::CameraType::USB) {
        int idx = -1;
        try { idx = std::stoi(cfg.url); } catch (...) {}
        if (idx >= 0) {
            // Identity comparison, not just index: the same physical device can
            // come back at a different /dev/videoN after a replug, and the old
            // check let a second handle onto the same hardware through.
            const auto ident = core::CameraSource::getUsbIdentity(idx);
            for (const auto& [cid, cam] : cameras_.toStdMap()) {
                if (cam->sourceType() != core::CameraType::USB) continue;
                bool same = cam->sourceUrl() == cfg.url;
                if (!cam->usbSysName().empty() || !cam->usbBusPath().empty()) {
                    if (!cam->usbBusPath().empty() && cam->usbBusPath() == ident.bus_path)
                        same = true;
                    if (!cam->usbSysName().empty() && cam->usbSysName() == ident.sys_name)
                        same = true;
                }
                if (same) {
                    if (silent) return;
                    QMessageBox::warning(this, "Camera In Use",
                        QString("'%1' is already streaming.\n\nRe-connecting it would break the existing feed.")
                            .arg(QString::fromStdString(cfg.name)));
                    return;
                }
            }
        }
    }

    // Unique camera id. The previous id came from a millisecond timestamp,
    // which collides whenever two feeds are added inside the same millisecond
    // (exactly what happens when restoring a saved config): the second
    // addCamera() overwrote the first one's pending/worker/widget/timer entries
    // and one feed was silently lost.
    static std::atomic<quint64> cam_seq{0};
    const quint64 seq = ++cam_seq;
    const QString cid =
        QStringLiteral("cam_%1_%2")
            .arg(QString::number(
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count()))
            .arg(seq);

    auto camera = std::make_shared<core::CameraSource>(cfg.name, type, cfg.url,
                                                       cid.toStdString(),
                                                       cfg.pixel_format);
    // Restore per-camera night-control pref BEFORE open so it is re-applied.
    camera->setDynamicFrameratePref(cfg.edf_value);
    // Open + start on a background thread. camera->open() (and OpenCV's V4L2
    // device open with its timeouts/first-frame read) can block for seconds, so
    // doing it on the GUI thread would freeze the whole app. The worker/widget
    // are created only once the device is actually online.
    pending_cameras_.insert(cid, camera);
    pending_cfgs_.insert(cid, cfg);
    // Open on an owned, joinable thread. start() (which spawns the capture
    // thread) is done on the main thread once the device is confirmed online.
    auto* worker = new CameraOpenWorker(cid, camera, silent, this);
    connect(worker, &CameraOpenWorker::opened, this, &MainWindow::cameraOpened);
    connect(worker, &CameraOpenWorker::failed, this, &MainWindow::cameraOpenFailed);
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    open_workers_.append(worker);
    qInfo("  opening '%s' (%s) on worker thread", cfg.name.c_str(), cfg.url.c_str());
    worker->start();
    refreshStatus();
}

void MainWindow::forgetOpenWorker(const QString& cid) {
    for (int i = 0; i < open_workers_.size();) {
        if (open_workers_.at(i)->cameraId() == cid)
            open_workers_.removeAt(i);
        else
            ++i;
    }
}

void MainWindow::onCameraOpened(QString cid, bool silent) {
    forgetOpenWorker(cid);
    auto camera = pending_cameras_.take(cid);
    auto cfg = pending_cfgs_.take(cid);
    if (!camera) return;
    if (cfg.url.empty()) {
        // Invalid saved config. Say so instead of silently dropping the feed.
        qWarning("Camera '%s' has an empty URL; not adding it.", cfg.name.c_str());
        return;
    }

    if (cfg.resolution_w > 0 && cfg.resolution_h > 0)
        camera->setResolutionAsync(cfg.resolution_w, cfg.resolution_h);
    if (cfg.fps > 0.0)
        camera->setFpsAsync(cfg.fps);
    camera->start();
    cameras_.insert(cid, camera);

    auto worker = std::make_shared<core::DetectionWorker>(camera, camera->cameraId(),
                                                          record_cb_->isChecked(),
                                                          face_recognizer_,
                                                          object_detector_);
    worker->setRecordingDir(core::recordingsDir(media_root_).toStdString());
    worker->start();
    workers_.insert(cid, worker);
    rec_armed_[cid] = record_cb_->isChecked();
    applyWorkerSettings(cid);
    applyClaheToAll();

    createWidget(cid, cfg);

    auto* timer = new QTimer(this);
    timer->setInterval(1000 / polls_per_sec_);
    connect(timer, &QTimer::timeout, this, [this, cid] { pollCamera(cid); });
    timer->start();
    timers_.insert(cid, timer);

    refreshGrid();
    refreshCamList();
    refreshStatus();
    scheduleSave();
}

void MainWindow::onCameraOpenFailed(QString cid, bool silent) {
    forgetOpenWorker(cid);
    const auto cam = pending_cameras_.take(cid);
    const bool have_cfg = pending_cfgs_.contains(cid);
    const auto cfg = pending_cfgs_.take(cid);
    if (cam)
        qWarning("Camera '%s' (%s) failed to open: %s", cam->name().c_str(),
                 cam->sourceUrl().c_str(), cam->lastError().c_str());
    // Keep the entry so a camera that is merely unplugged / busy at launch
    // comes back on the next start instead of being silently forgotten.
    if (silent && have_cfg) known_unavailable_.push_back(cfg);
    refreshStatus();
    if (!silent) {
        QString msg = QString("Failed to connect to <b>%1</b> (%2).")
                          .arg(QString::fromStdString(cfg.name),
                               QString::fromStdString(cfg.url));
        const QString reason = cam ? QString::fromStdString(cam->lastError()) : QString();
        if (!reason.isEmpty()) msg += "<br><br>" + reason;
        msg += "<br><br>If the camera is listed but keeps failing, unplug and replug it "
               "(or make sure no other application is using it).";
        QMessageBox::warning(this, "Connection Error", msg);
    }
}

void MainWindow::createWidget(const QString& cid, const core::CameraConfig& cfg) {
    auto camera = cameras_.value(cid);
    auto* widget = new CameraWidget(camera, mic_volume_);
    widget->setSnapshotDir(core::snapshotsDir(media_root_));
    connect(widget, &CameraWidget::micVolumeChanged, this, [this](int v) {
        mic_volume_ = std::clamp(v, 0, 150);
        scheduleSave();
    });
    connect(widget, &CameraWidget::removeRequested, this, [this, cid] { removeCamera(cid); });
    connect(widget, &CameraWidget::spotlightRequested, this, [this, widget] { toggleSpotlight(widget); });
    connect(widget, &CameraWidget::popoutRequested, this, [this, widget] { detachCamera(widget); });
    connect(widget, &CameraWidget::recordingToggled, this, [this, cid](bool v) {
        rec_armed_[cid] = v;
        applyWorkerSettings(cid, v ? 1 : 0);
        refreshStatus();
        scheduleSave();
    });
    connect(widget, &CameraWidget::stopRecordingRequested, this, [this, cid] {
        if (auto w = workers_.value(cid)) w->stopRecording();
        rec_armed_[cid] = false;
        refreshStatus();
    });
    connect(widget, &CameraWidget::pauseRecordingRequested, this, [this, cid] {
        if (auto w = workers_.value(cid)) w->togglePause();
        refreshStatus();
    });
    connect(widget, &CameraWidget::resolutionChanged, this, [this, cid](int w, int h) {
        // Queue the V4L2 renegotiation to the capture thread so the GUI
        // stays responsive.
        if (auto cam = cameras_.value(cid)) cam->setResolutionAsync(w, h);
        scheduleSave();
    });
    connect(widget, &CameraWidget::fpsChanged, this, [this, cid](int fps) {
        if (auto cam = cameras_.value(cid)) cam->setFpsAsync(fps);
        scheduleSave();
    });
    connect(widget, &CameraWidget::pixelFormatChanged, this, [this, cid](const QString& fmt) {
        // FOURCC change reopens the device on the capture thread.
        auto cam = cameras_.value(cid);
        if (cam) cam->requestPixelFormat(fmt.toStdString());
        // Repopulate the Res combo with the new format's valid sizes and
        // renegotiate so the stream matches the selected format immediately.
        auto w = widgets_.value(cid);
        if (cam && w && cam->sourceType() == core::CameraType::USB) {
            for (const auto& f : cam->enumerateFormats()) {
                if (f.label == fmt.toStdString() && !f.sizes.empty()) {
                    w->setResolutions(f.sizes);
                    auto sz = w->selectedResolution();
                    cam->setResolutionAsync(sz.first, sz.second);
                    break;
                }
            }
        }
        scheduleSave();
    });
    connect(widget, &CameraWidget::dynamicFramerateToggled, this, [this](int) {
        scheduleSave();
    });

    widget->setShowHud(hud_cb_->isChecked());
    widget->setShowNightVision(night_cb_->isChecked());
    widget->setShowObjectLabels(obj_cb_->isChecked());
    widget->setShowScanlines(scan_cb_->isChecked());
    applyLightingTo(widget);
    widget->setLightMode(light_mode_combo_->currentData().toString().toStdString());
    if (auto worker = workers_.value(cid)) widget->setDetectionWorker(worker);

    std::vector<std::string> fmt_labels;
    std::vector<std::pair<int, int>> res_sizes = camera->enumerateResolutions();
    if (camera->sourceType() == core::CameraType::USB) {
        const std::string cur_fmt = camera->pixelFormat();
        auto fmts = camera->enumerateFormats();
        for (const auto& f : fmts) fmt_labels.push_back(f.label);
        for (const auto& f : fmts) {
            if (f.sizes.empty()) continue;
            if (cur_fmt.empty() || f.label == cur_fmt) {
                res_sizes = f.sizes;
                break;
            }
        }
    }
    widget->setResolutions(res_sizes);
    widget->setPixelFormats(fmt_labels, camera->pixelFormat());

    // restore saved per-camera resolution / fps
    if (cfg.resolution_w > 0 && cfg.resolution_h > 0)
        widget->selectResolution(cfg.resolution_w, cfg.resolution_h);
    if (cfg.fps > 0.0)
        widget->setFps(static_cast<int>(std::round(cfg.fps)));

    widgets_.insert(cid, widget);
}

void MainWindow::pollCamera(const QString& cid) {
    auto worker = workers_.value(cid);
    auto widget = widgets_.value(cid);
    if (!worker || !widget) return;
    auto result = worker->getResult();
    if (!result) return;

    const auto& cam_name = QString::fromStdString(worker->camera()->name());

    // Build the (allocating) timestamp string only once we know an event will
    // actually be logged. This runs up to 60x/second per camera.
    auto stamp = [this] { return QDateTime::currentDateTime().toString("HH:mm:ss"); };

    if (!result->face_boxes.empty()) {
        const auto& label = QString::fromStdString(result->face_boxes[0].label);
        const QString color = label.contains("KNOWN") ? "#4ade80" : "#38bdf8";
        addEventLog(QString("[%1] 👤 FACE: %2 — %3").arg(stamp(), label, cam_name), color);
    } else if (!result->human_boxes.empty()) {
        addEventLog(QString("[%1] 👤 HUMAN TARGET: %2").arg(stamp(), cam_name), "#4ade80");
    } else if (!result->object_boxes.empty()) {
        std::set<QString> labels;
        for (size_t i = 0; i < result->object_boxes.size() && i < 3; ++i)
            labels.insert(QString::fromStdString(result->object_boxes[i].label));
        QStringList list;
        for (const auto& s : labels) list << s;
        addEventLog(QString("[%1] 🎯 OBJECTS: %2 — %3").arg(stamp(), list.join(", "), cam_name), "#fb923c");
    } else if (result->motion_boxes.size() > 2) {
        addEventLog(QString("[%1] ⚡ MOTION: %2").arg(stamp(), cam_name), "#fbbf24");
    }

    // Recording state changes come from the worker, not the button.
    const bool rec = result->recording;
    if (rec != last_rec_state_[cid]) {
        last_rec_state_[cid] = rec;
        if (auto* w = widgets_.value(cid)) w->setRecordingState(rec);
    }

    widget->updateFrame(std::move(*result));
}

void MainWindow::addEventLog(const QString& text, const QString& color_hex) {
    const qint64 now = QDateTime::currentDateTime().toMSecsSinceEpoch();
    // Dedup on the message, not the rendered line: the text starts with a
    // HH:mm:ss timestamp, so a continuously detected target produced a new
    // string every second and the 3 s window never matched.
    QString key = text;
    if (key.startsWith('[')) {
        const int end = key.indexOf("] ");
        if (end > 0) key = key.mid(end + 2);
    }
    if (!recent_events_.empty() && recent_events_.back().text == key &&
        (now - recent_events_.back().when) < 3000)
        return;
    recent_events_.push_back({key, now});
    if (static_cast<int>(recent_events_.size()) > 50) recent_events_.erase(recent_events_.begin());

    auto* item = new QListWidgetItem(text);
    item->setForeground(QColor(color_hex));
    event_list_->insertItem(0, item);
    while (event_list_->count() > 80) delete event_list_->takeItem(event_list_->count() - 1);
}

void MainWindow::removeCamera(const QString& cid) {
    if (!cameras_.contains(cid)) {
        // Still opening: cancel it so it cannot pop back up after removal.
        pending_cameras_.remove(cid);
        pending_cfgs_.remove(cid);
        return;
    }
    if (auto* t = timers_.take(cid)) { t->stop(); t->deleteLater(); }
    // Worker first: it owns the frame ring and the recorder for this feed.
    if (auto w = workers_.take(cid)) w->stop();
    if (auto c = cameras_.value(cid)) {
        // A phone camera reads from our own MJPEG server. Abort that one
        // stream first, otherwise the capture join waits for a network
        // timeout while the GUI thread cannot feed the server.
        if (phone_server_) {
            const QString sid = core::PhoneCameraServer::sessionFromUrl(
                QString::fromStdString(c->sourceUrl()));
            if (!sid.isEmpty()) phone_server_->disconnectConsumers(sid);
        }
        c->stop();
    }
    if (auto* win = detached_.take(cid)) {
        win->disconnect(this);
        win->close();
        win->deleteLater();
    }
    if (auto* w = widgets_.take(cid)) w->deleteLater();
    last_rec_state_.remove(cid);
    rec_armed_.remove(cid);
    cameras_.remove(cid);
    if (spotlight_cid_ == cid) spotlight_cid_.clear();
    cached_media_bytes_ = -1;
    refreshGrid();
    refreshCamList();
    refreshStatus();
    scheduleSave();
}

// ===========================================================================
// detach / spotlight / grid
// ===========================================================================

void MainWindow::detachCamera(CameraWidget* widget) {
    QString cid = QString::fromStdString(widget->camera()->cameraId());
    if (detached_.contains(cid)) return;
    auto* win = new DetachedCameraWindow(widget, this);
    connect(win, &DetachedCameraWindow::closed, this, [this, widget, cid] {
        auto* w = detached_.take(cid);
        if (!w) return;
        // Give the card back to the grid before the window dies: otherwise the
        // window owns (and deletes) a widget that is still tracked in
        // widgets_, and every close/re-detach leaked a top-level window.
        widget->setParent(nullptr);
        w->deleteLater();
        refreshGrid();
    });
    detached_.insert(cid, win);
    win->show();
    refreshGrid();
}

void MainWindow::toggleSpotlight(CameraWidget* widget) {
    QString cid = QString::fromStdString(widget->camera()->cameraId());
    spotlight_cid_ = (spotlight_cid_ == cid) ? QString() : cid;
    refreshGrid();
}

void MainWindow::refreshGrid() {
    // clear
    while (grid_layout_->count()) {
        auto* item = grid_layout_->takeAt(0);
        if (item->widget()) item->widget()->setParent(nullptr);
        delete item;  // takeAt transfers ownership to the caller
    }
    // Drop stretch factors from the previous layout before deciding the new
    // one. They used to survive into the spotlight / placeholder branches,
    // where a lone widget then occupied only one column of a still-stretched
    // grid instead of the full pane.
    for (int c = 0; c < grid_cols_stretched_; ++c) grid_layout_->setColumnStretch(c, 0);
    for (int r = 0; r < grid_rows_stretched_; ++r) grid_layout_->setRowStretch(r, 0);
    grid_cols_stretched_ = 0;
    grid_rows_stretched_ = 0;

    std::vector<CameraWidget*> attached;
    for (const auto& cid : widgets_.keys()) {
        if (!detached_.contains(cid)) attached.push_back(widgets_.value(cid));
    }

    if (attached.empty()) {
        // Reuse a single placeholder. It used to be allocated on every refresh
        // and then simply unparented, leaking a QLabel each time the grid
        // emptied and refilled.
        if (!grid_placeholder_) {
            grid_placeholder_ = new QLabel("No active camera feeds.\n"
                                           "Click ⊕ Add Camera (Ctrl+A) to connect a feed,\n"
                                           "or connect a phone from Cameras → 📱 Connect Phone Camera (Ctrl+P).");
            grid_placeholder_->setAlignment(Qt::AlignCenter);
            grid_placeholder_->setStyleSheet(
                "font-size: 16px; font-weight: 800; padding: 80px; background: transparent;");
        }
        grid_layout_->addWidget(grid_placeholder_, 0, 0);
        drawer_handle_->setVisible(false);
        return;
    }
    if (grid_placeholder_) grid_placeholder_->setParent(nullptr);

    // spotlight mode
    if (!spotlight_cid_.isEmpty() && widgets_.contains(spotlight_cid_) &&
        !detached_.contains(spotlight_cid_)) {
        grid_layout_->addWidget(widgets_.value(spotlight_cid_), 0, 0);
        body_splitter_->setSizes({width(), 0});
        drawer_->setVisible(false);
        drawer_handle_->setVisible(true);
        drawer_handle_->setText("◀ CONTROLS");
        return;
    }

    drawer_handle_->setVisible(false);
    drawer_->setVisible(true);
    // Proportional, not hardcoded pixels: 1200/300 was wrong on any window
    // that was not 1500 px wide.
    const int dw = std::clamp(width() * 22 / 100, 260, 460);
    body_splitter_->setSizes({std::max(1, width() - dw), dw});

    // Reserve every column of the chosen layout, including the ones no tile
    // occupies yet. Without this a lone camera absorbed the entire pane (a
    // single tile stretched to ~1200 px wide and short) because QGridLayout
    // only shares leftover width between columns that actually contain items.
    // Empty slots now stay empty, so one feed is a normal tile at one side and
    // later feeds fill in beside it.
    const int cols = std::clamp(grid_cols_, 1, 3);
    const int n = static_cast<int>(attached.size());
    const int rows = (n + cols - 1) / cols;
    for (int c = 0; c < cols; ++c) grid_layout_->setColumnStretch(c, 1);
    for (int c = cols; c < grid_cols_stretched_; ++c) grid_layout_->setColumnStretch(c, 0);
    grid_cols_stretched_ = cols;
    for (int r = 0; r < rows; ++r) grid_layout_->setRowStretch(r, 1);
    for (int r = rows; r < grid_rows_stretched_; ++r) grid_layout_->setRowStretch(r, 0);
    grid_rows_stretched_ = rows;

    for (int i = 0; i < n; ++i) {
        grid_layout_->addWidget(attached[i], i / cols, i % cols);
    }
}

void MainWindow::refreshCamList() {
    // Incremental: this runs at 1 Hz, and rebuilding every label each tick
    // churned allocations (and the widget tree) for no visual change.
    for (auto it = cam_list_labels_.begin(); it != cam_list_labels_.end();) {
        if (!cameras_.contains(it.key())) {
            it.value()->deleteLater();
            it = cam_list_labels_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& [cid, cam] : cameras_.toStdMap()) {
        const bool ok = cam->isOnline();
        const QString color = ok ? "#38bdf8" : "#f43f5e";
        const QString text = QString("%1 %2%3")
                                 .arg(ok ? "●" : "○")
                                 .arg(QString::fromStdString(cam->name()),
                                      detached_.contains(cid) ? " ⧉" : "");
        QLabel* lbl = cam_list_labels_.value(cid);
        if (!lbl) {
            lbl = new QLabel;
            cam_list_layout_->addWidget(lbl);
            cam_list_labels_.insert(cid, lbl);
        }
        if (lbl->text() != text) lbl->setText(text);
        if (lbl->property("tone").toString() != color) {
            lbl->setProperty("tone", color);
            lbl->setStyleSheet(QString("color: %1; font-size: 11px; font-weight: "
                                       "700; padding: 2px 4px;")
                                   .arg(color));
        }
    }
}

void MainWindow::refreshStatus() {
    int online = 0;
    for (const auto& [cid, cam] : cameras_.toStdMap()) if (cam->isOnline()) ++online;
    const int total = cameras_.size();
    int recording = 0;
    for (const auto& [cid, w] : workers_.toStdMap()) if (w->isRecording()) ++recording;

    // Cache the directory walk: it runs on every status refresh (1 Hz) plus
    // every settings write, and it scales with the clip count.
    if (cached_media_bytes_ < 0 ||
        QDateTime::currentMSecsSinceEpoch() - cached_media_at_ms_ > 10000) {
        qint64 total_bytes = 0;
        for (const QString& d : {core::recordingsDir(media_root_),
                                 core::snapshotsDir(media_root_)}) {
            QDir dir(d);
            if (!dir.exists()) continue;
            for (const auto& fi : dir.entryInfoList(QDir::Files | QDir::Hidden))
                total_bytes += fi.size();
        }
        cached_media_bytes_ = total_bytes;
        cached_media_at_ms_ = QDateTime::currentMSecsSinceEpoch();
    }
    const double mb = cached_media_bytes_ / (1024.0 * 1024.0);

    auto* cam_count = statusBar()->findChild<QLabel*>("camCountLabel");
    auto* storage_count = statusBar()->findChild<QLabel*>("storageCountLabel");
    auto* rec_count = statusBar()->findChild<QLabel*>("recCountLabel");
    if (cam_count) cam_count->setText(QString("Cameras: %1/%2 Online").arg(online).arg(total));
    if (storage_count) storage_count->setText(QString("Disk: %1 MB").arg(mb, 0, 'f', 1));
    if (rec_count) {
        rec_count->setText(recording > 0 ? QString("● %1 Recording").arg(recording) : "● Idle");
        rec_count->setStyleSheet(
            recording > 0
                ? "color: #f43f5e; font-size: 11px; font-weight: 700;"
                : "color: #64748b; font-size: 11px; font-weight: 700;");
    }
}

void MainWindow::setGlobalModule(const QString& key, bool enabled) {
    for (const auto& cid : workers_.keys()) {
        // The global auto-record box overrides every feed; other module
        // toggles must not clobber a card's own armed REC state.
        applyWorkerSettings(cid, key == "recording" ? (enabled ? 1 : 0) : -1);
    }
    refreshStatus();
    scheduleSave();
}

void MainWindow::applyWorkerSettings(const QString& cid, int rec_override) {
    auto w = workers_.value(cid);
    if (!w) return;
    const bool rec = rec_override >= 0 ? rec_override != 0
                                       : rec_armed_.value(cid, record_cb_->isChecked());
    rec_armed_[cid] = rec;
    w->updateSettings(motion_cb_->isChecked(), human_cb_->isChecked(),
                      face_cb_->isChecked(), object_cb_->isChecked(), rec,
                      sens_slider_->value());
}

void MainWindow::refreshYoloLabel() {
    if (!object_detector_) return;
    bool enabled = object_detector_->isEnabled();
    if (enabled) {
        yolo_model_label_->setText(
            QString("Model: %1\nBackend: %2\nConf %3 · NMS %4 · %5px · %6% min")
                .arg(QString::fromStdString(object_detector_->modelName()),
                     QString::fromStdString(object_detector_->backendName()))
                .arg(object_detector_->confThreshold(), 0, 'f', 2)
                .arg(object_detector_->nmsThreshold(), 0, 'f', 2)
                .arg(object_detector_->inputSize())
                .arg(object_detector_->minSizePercent() * 100.0, 0, 'f', 0));
        yolo_model_label_->setStyleSheet("font-size: 11px; color: #4ade80;");
    } else {
        yolo_model_label_->setText("YOLO model not loaded");
        yolo_model_label_->setStyleSheet("font-size: 11px; color: #f87171;");
    }
    yolo_reset_btn_->setEnabled(!object_detector_->isBundled());
    object_cb_->setToolTip(enabled ? "YOLO model loaded ✔"
                                   : "YOLO model not found — place yolov4.cfg/.weights in assets/models/");
}

int MainWindow::selftestYoloSliders() {
    const QStringList names = {"yolo_conf", "yolo_nms", "yolo_min", "yolo_dark"};
    int tested = 0;
    for (const QString& name : names) {
        const auto sliders = findChildren<QSlider*>(name);
        if (sliders.isEmpty()) continue;
        QSlider* s = sliders.first();
        const int span = qMax(1, s->maximum() - s->minimum());
        for (int v = s->minimum(); v <= s->maximum(); v += qMax(1, span / 8)) {
            s->setValue(v);              // fires valueChanged -> connect lambdas
            QCoreApplication::processEvents();
        }
        s->setValue(s->maximum());
        QCoreApplication::processEvents();
        ++tested;
    }
    return tested;
}

int MainWindow::selftestCanvas() {
    const auto widgets = widgets_.values();
    if (widgets.isEmpty()) {
        qInfo("SELFTEST-CANVAS: no camera widgets yet (feeds still connecting).");
        return 1;
    }
    // Also require a real frame: exercising the paint path against an empty
    // canvas proves nothing.
    for (auto* w : widgets) {
        if (w->latestFrame().empty()) {
            qInfo("SELFTEST-CANVAS: waiting for the first frame.");
            return 1;
        }
    }
    for (auto* w : widgets) {
        QPushButton* zoom = nullptr;
        QPushButton* night = nullptr;
        const auto btns = w->findChildren<QPushButton*>();
        for (auto* b : btns) {
            if (b->toolTip().contains("Smooth Pan / Zoom")) zoom = b;
            if (b->toolTip().contains("Digital Night Vision")) night = b;
        }
        if (!zoom || !night) {
            qInfo("SELFTEST-CANVAS: FAIL header buttons not found.");
            return 1;
        }

        zoom->click();                       // ZOOM ON
        QCoreApplication::processEvents();

        QWidget* canvas = w->findChild<QWidget*>("videoCanvas");
        if (!canvas) {
            qInfo("SELFTEST-CANVAS: FAIL video canvas not found.");
            return 1;
        }

        QWheelEvent in(QPointF(50, 50), QPointF(50, 50), QPoint(0, 0), QPoint(0, 120),
                       Qt::NoButton, Qt::NoModifier, Qt::ScrollBegin, false);
        QCoreApplication::sendEvent(canvas, &in);
        QCoreApplication::processEvents();
        QWheelEvent out(QPointF(50, 50), QPointF(50, 50), QPoint(0, 0), QPoint(0, -120),
                        Qt::NoButton, Qt::NoModifier, Qt::ScrollEnd, false);
        QCoreApplication::sendEvent(canvas, &out);
        QCoreApplication::processEvents();

        night->click();                      // toggle off
        QCoreApplication::processEvents();
        night->click();                      // toggle back on
        QCoreApplication::processEvents();

        zoom->click();                       // ZOOM OFF (resets target to 1.0)
        QCoreApplication::processEvents();

        if (auto* fps = w->findChild<QLabel*>("camFooterFps")) {
            qInfo("SELFTEST-CANVAS: footer fps label = \"%s\"",
                  qPrintable(fps->text()));
        }
    }

    // Detach/close cycle: closing a detached window must release the window
    // and hand the card back (it used to leak the window and leave a dangling
    // widget pointer), and a second detach must still work.
    {
        CameraWidget* w = widgets_.values().first();
        const QString cid = QString::fromStdString(w->camera()->cameraId());
        detachCamera(w);
        if (!detached_.contains(cid)) {
            qInfo("SELFTEST-CANVAS: FAIL detach did not open a window.");
            return 1;
        }
        // Shrink to the detached minimum and verify the responsive header:
        // no visible button may overlap the camera name or leave the card.
        detached_.value(cid)->resize(340, 240);
        QCoreApplication::processEvents();
        if (auto* name = w->findChild<QLabel*>("camName")) {
            const QRect nr(name->mapTo(w, QPoint(0, 0)), name->size());
            for (auto* b : w->findChildren<QPushButton*>()) {
                if (!b->isVisible()) continue;
                const QRect br(b->mapTo(w, QPoint(0, 0)), b->size());
                if (br.intersects(nr) || !w->rect().contains(br)) {
                    qInfo("SELFTEST-CANVAS: FAIL header overlap at 340px: '%s' "
                          "button (%d,%d %dx%d) name (%d,%d %dx%d)",
                          qPrintable(b->text()), br.x(), br.y(), br.width(),
                          br.height(), nr.x(), nr.y(), nr.width(), nr.height());
                    return 1;
                }
            }
        } else {
            qInfo("SELFTEST-CANVAS: FAIL camera name label not found.");
            return 1;
        }
        detached_.value(cid)->close();
        QCoreApplication::processEvents();
        if (detached_.contains(cid) || !widgets_.contains(cid)) {
            qInfo("SELFTEST-CANVAS: FAIL detached close lost the card or kept the window.");
            return 1;
        }
        detachCamera(w);  // must not touch a deleted window/widget
        if (!detached_.contains(cid)) {
            qInfo("SELFTEST-CANVAS: FAIL second detach failed.");
            return 1;
        }
        detached_.value(cid)->close();
        QCoreApplication::processEvents();
        qInfo("SELFTEST-CANVAS: detach/close cycle ok.");

        // Removing a feed that is served by our own phone receiver used to
        // deadlock the GUI for a 30 s network timeout. It must now return
        // promptly.
        core::CameraConfig keep;
        keep.name = w->camera()->name();
        keep.type = w->camera()->sourceType() == core::CameraType::RTSP ? "rtsp"
                    : w->camera()->sourceType() == core::CameraType::HTTP ? "http"
                                                                          : "usb";
        keep.url = w->camera()->sourceUrl();
        keep.pixel_format = w->camera()->pixelFormat();
        const auto res = w->camera()->resolution();
        keep.resolution_w = res.first;
        keep.resolution_h = res.second;
        keep.fps = w->camera()->fps();
        keep.usb_sys_name = w->camera()->usbSysName();
        keep.usb_bus_path = w->camera()->usbBusPath();
        keep.edf_value = w->camera()->dynamicFrameratePref();

        QElapsedTimer timer;
        timer.start();
        removeCamera(cid);
        const qint64 elapsed = timer.elapsed();
        if (elapsed > 5000 || cameras_.contains(cid) || widgets_.contains(cid)) {
            qInfo("SELFTEST-CANVAS: FAIL remove took %lld ms", static_cast<long long>(elapsed));
            return 1;
        }
        qInfo("SELFTEST-CANVAS: remove cycle ok (%lld ms).",
              static_cast<long long>(elapsed));
        // The selftest must not eat the user's saved feed list.
        addCamera(keep, true);
    }
    qInfo("SELFTEST-CANVAS: exercised %d camera widget(s) (zoom+wheel+night), no crash.",
          (int)widgets.size());
    return 0;
}

int MainWindow::selftestRecord() {
    // Clips used to be tagged 15 fps no matter the camera, so 30 fps footage
    // played at double speed. Write 60 synthetic frames at 30 fps and read the
    // tag back.
    const QString dir = core::recordingsDir(media_root_);
    core::Recorder rec("selftest", dir.toStdString(), 1, 1, /*capture_audio=*/false);
    cv::Mat frame(240, 320, CV_8UC3, cv::Scalar(10, 20, 30));
    for (int i = 0; i < 60; ++i) {
        frame.setTo(cv::Scalar(10 + i, 40, 60));
        rec.writeFrame(frame, /*motion_detected=*/true, /*fps=*/30.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    rec.stop();

    const auto files = QDir(dir).entryInfoList({QStringLiteral("selftest_*.mp4")},
                                              QDir::Files, QDir::Time);
    if (files.isEmpty()) {
        qInfo("SELFTEST-RECORD: no clip produced.");
        return 1;
    }
    cv::VideoCapture cap(files.first().absoluteFilePath().toStdString());
    const double fps = cap.get(cv::CAP_PROP_FPS);
    const double frames = cap.get(cv::CAP_PROP_FRAME_COUNT);
    qInfo("SELFTEST-RECORD: %s fps=%.2f frames=%.0f",
          qPrintable(files.first().fileName()), fps, frames);
    const bool ok = std::abs(fps - 30.0) < 1.5 && frames >= 40;
    QFile::remove(files.first().absoluteFilePath());
    return ok ? 0 : 1;
}

int MainWindow::selftestTheme() {
    // Regression: picking a theme once did nothing because the main window
    // kept its own startup stylesheet, which shadows the application one.
    if (!styleSheet().isEmpty()) {
        qInfo("SELFTEST-THEME: FAIL main window has a local stylesheet.");
        return 1;
    }
    int applied = 0;
    for (int i = 0; i < theme_combo_->count(); ++i) {
        // Move away first so selecting i always emits, even when i was current.
        theme_combo_->setCurrentIndex((i + 1) % theme_combo_->count());
        const QString before = qApp->styleSheet();
        theme_combo_->setCurrentIndex(i);
        if (qApp->styleSheet() == before) {
            qInfo("SELFTEST-THEME: FAIL theme %d did not change the stylesheet.", i);
            return 1;
        }
        ++applied;
    }
    qInfo("SELFTEST-THEME: applied %d themes, no window-level override.", applied);
    return 0;
}

// ===========================================================================
// lighting + persistence
// ===========================================================================

void MainWindow::applyLightingTo(CameraWidget* w) {
    w->setLighting(light_brightness_val_, light_contrast_val_,
                   light_saturation_val_, light_warmth_val_);
}

void MainWindow::applyClaheToAll() {
    const double clip = clahe_clip_slider_->value() / 10.0;
    const int tile = clahe_tile_slider_->value();
    const bool denoise = clahe_denoise_cb_->isChecked();
    const bool gamma = clahe_gamma_cb_->isChecked();
    const bool desat = clahe_desat_cb_->isChecked();
    for (auto& [cid, w] : workers_.toStdMap())
        w->updateClahe(clip, tile, denoise, gamma, desat);
}

void MainWindow::onLightingChange(int) {
    light_brightness_val_ = light_brightness_->value();
    light_contrast_val_ = light_contrast_->value();
    light_saturation_val_ = light_saturation_->value();
    light_warmth_val_ = light_warmth_->value();
    for (auto* w : widgets_) applyLightingTo(w);
    scheduleSave();
}

void MainWindow::onLightModeChanged(int) {
    QString mode = light_mode_combo_->currentData().toString();
    for (auto* w : widgets_) w->setLightMode(mode.toStdString());
    scheduleSave();
}

void MainWindow::loadSavedSettings() {
    core::SettingsStore store;
    core::Settings s = store.load();

    if (!s.theme.empty()) {
        current_theme_ = QString::fromStdString(s.theme);
        theme_combo_->setCurrentText(current_theme_);
        qApp->setStyleSheet(buildStylesheet(current_theme_));
    }

    media_root_ = s.media_dir.empty() ? core::defaultMediaRoot()
                                      : QString::fromStdString(s.media_dir);

    grid_combo_->setCurrentIndex(std::clamp(s.grid_index, 0, 2));
    grid_cols_ = (s.grid_index == 0) ? 1 : (s.grid_index == 1 ? 2 : 3);

    // Normalise saved values onto the items the combos actually offer; a
    // setCurrentText() for an absent item silently does nothing and left the
    // UI showing one value while the backend used another.
    {
        const QString t = QString::number(s.poll_rate);
        if (poll_combo_->findText(t) < 0) {
            int best = 0, best_diff = INT_MAX;
            for (int i = 0; i < poll_combo_->count(); ++i) {
                const int d = std::abs(poll_combo_->itemText(i).toInt() - s.poll_rate);
                if (d < best_diff) { best_diff = d; best = i; }
            }
            s.poll_rate = poll_combo_->itemText(best).toInt();
        }
        poll_combo_->setCurrentText(QString::number(s.poll_rate));
        polls_per_sec_ = s.poll_rate;
    }

    // Mic volume: restore the persisted value; a fresh install (no key) applies
    // the 20 % default and muting once so the capture level/state matches the
    // UI out of the box (privacy: nothing listens in before the user tunes in).
    mic_volume_ = std::clamp(s.mic_volume, 0, 150);
    if (!s.mic_volume_set && core::audio::captureAvailable()) {
        core::audio::setSourceVolume(mic_volume_);
        core::audio::setSourceMute(true);
    }

    sens_slider_->setValue(s.motion_threshold);

    motion_cb_->setChecked(s.module_motion);
    human_cb_->setChecked(s.module_human);
    face_cb_->setChecked(s.module_face);
    object_cb_->setChecked(s.module_objects);
    record_cb_->setChecked(s.module_recording);

    yolo_conf_slider_->setValue(static_cast<int>(std::round(s.yolo_conf * 100)));
    yolo_nms_slider_->setValue(static_cast<int>(std::round(s.yolo_nms * 100)));
    {
        const QString t = QString::number(s.yolo_input_size);
        if (yolo_size_combo_->findText(t) < 0) {
            int best = 0, best_diff = INT_MAX;
            for (int i = 0; i < yolo_size_combo_->count(); ++i) {
                const int d = std::abs(yolo_size_combo_->itemText(i).toInt() - s.yolo_input_size);
                if (d < best_diff) { best_diff = d; best = i; }
            }
            s.yolo_input_size = yolo_size_combo_->itemText(best).toInt();
        }
        yolo_size_combo_->setCurrentText(QString::number(s.yolo_input_size));
    }
    yolo_min_slider_->setValue(static_cast<int>(std::round(s.yolo_min_size_percent * 100)));
    yolo_dark_slider_->setValue(static_cast<int>(std::round(s.yolo_dark_gate)));
    object_detector_->setConfThreshold(static_cast<float>(s.yolo_conf));
    object_detector_->setNmsThreshold(static_cast<float>(s.yolo_nms));
    object_detector_->setInputSize(s.yolo_input_size);
    object_detector_->setMinSizePercent(static_cast<float>(s.yolo_min_size_percent));
    object_detector_->setDarkGate(static_cast<float>(s.yolo_dark_gate));

    hud_cb_->setChecked(s.visual_hud);
    night_cb_->setChecked(s.visual_night);
    obj_cb_->setChecked(s.visual_object_labels);
    scan_cb_->setChecked(s.visual_scanlines);

    int idx = light_mode_combo_->findData(QString::fromStdString(s.light_mode));
    if (idx >= 0) light_mode_combo_->setCurrentIndex(idx);
    light_brightness_->setValue(s.brightness);
    light_contrast_->setValue(s.contrast);
    light_saturation_->setValue(s.saturation);
    light_warmth_->setValue(s.warmth);
    onLightingChange(0);
    onLightModeChanged(0);

    // CLAHE night-vision tuning (mirrors core/settings.py "clahe")
    clahe_clip_slider_->setValue(static_cast<int>(std::round(s.clahe_clip * 10)));
    clahe_tile_slider_->setValue(s.clahe_tile);
    clahe_denoise_cb_->setChecked(s.clahe_denoise);
    clahe_gamma_cb_->setChecked(s.clahe_gamma);
    clahe_desat_cb_->setChecked(s.clahe_desat);
    applyClaheToAll();
    refreshYoloLabel();

    // Phone camera receiver: start it before saved feeds are restored so a
    // persisted phone URL has a listener to connect to. Ports are persisted so
    // those URLs keep working across restarts; a conflict walks forward and
    // restoreCameras() rewrites the saved loopback port.
    phone_http_port_ = s.phone_http_port;
    phone_https_port_ = s.phone_https_port;
    if (!phone_server_) phone_server_ = new core::PhoneCameraServer(this);
    if (phone_server_->start(static_cast<quint16>(phone_http_port_),
                             static_cast<quint16>(phone_https_port_))) {
        phone_http_port_ = phone_server_->port();
        phone_https_port_ = phone_server_->securePort();
        qInfo("Phone camera receiver: MJPEG http://127.0.0.1:%d, phone HTTPS port %d",
              phone_http_port_, phone_https_port_);
    } else {
        qWarning("Phone camera receiver could not bind a port.");
    }

    // GPU label
    std::string backend = object_detector_->backendName();
    if (backend != "CPU") {
        gpu_label_->setText(QString("⚡ AI: %1").arg(QString::fromStdString(backend)));
        gpu_label_->setStyleSheet("font-size: 11px; font-weight: 700; padding: 0 8px; color: #4ade80;");
    } else {
        gpu_label_->setText("⚡ AI: CPU");
        gpu_label_->setStyleSheet("font-size: 11px; font-weight: 700; padding: 0 8px; color: #fbbf24;");
    }

    // Cameras are restored later (see restoreCameras) so the USB discovery
    // stream-probe cannot contend with our own device opens.
    pending_camera_cfgs_ = s.cameras;
    settings_loaded_once_ = true;
}

void MainWindow::restoreCameras() {
    qInfo("Restoring %d saved camera feed(s)…", (int)pending_camera_cfgs_.size());
    for (const auto& cfg : std::as_const(pending_camera_cfgs_)) {
        if (cfg.type == "usb") {
            try {
                const int url = std::stoi(cfg.url);
                const int resolved_idx =
                    core::CameraSource::resolveUsbIndex(cfg.usb_bus_path,
                                                        cfg.usb_sys_name, url);
                if (resolved_idx != url)
                    qInfo("  '%s': %s -> /dev/video%d", cfg.name.c_str(),
                          cfg.url.c_str(), resolved_idx);
                core::CameraConfig resolved = cfg;
                resolved.url = std::to_string(resolved_idx);
                addCamera(resolved, true);
            } catch (...) {
                addCamera(cfg, true);
            }
        } else {
            // A saved phone feed points at the loopback MJPEG port, which can
            // move when the preferred port is taken. Rewrite it onto the port
            // actually bound before opening, or the feed silently dies.
            core::CameraConfig resolved = cfg;
            if (phone_server_ && phone_server_->isListening() &&
                cfg.url.rfind("http://127.0.0.1:", 0) == 0) {
                resolved.url = core::PhoneCameraServer::retargetLoopbackUrl(
                                   QString::fromStdString(cfg.url), phone_server_->port())
                                   .toStdString();
            }
            addCamera(resolved, true);
        }
    }
    pending_camera_cfgs_.clear();
    // Persist the (possibly re-indexed) list now that we know what is really
    // present, rather than leaving the pre-restore state to chance.
    scheduleSave();
}

void MainWindow::scheduleSave() {
    if (save_timer_) save_timer_->start();
}

void MainWindow::saveSettings() {
    if (save_timer_) save_timer_->stop();
    saveSettingsNow();
}

void MainWindow::saveSettingsNow() {
    core::SettingsStore store;
    core::Settings s;

    s.theme = current_theme_.toStdString();
    s.motion_threshold = sens_slider_->value();
    s.module_motion = motion_cb_->isChecked();
    s.module_human = human_cb_->isChecked();
    s.module_face = face_cb_->isChecked();
    s.module_objects = object_cb_->isChecked();
    s.module_recording = record_cb_->isChecked();

    s.yolo_conf = object_detector_->confThreshold();
    s.yolo_nms = object_detector_->nmsThreshold();
    s.yolo_input_size = object_detector_->inputSize();
    s.yolo_min_size_percent = object_detector_->minSizePercent();
    s.yolo_dark_gate = object_detector_->darkGate();

    s.visual_hud = hud_cb_->isChecked();
    s.visual_night = night_cb_->isChecked();
    s.visual_object_labels = obj_cb_->isChecked();
    s.visual_scanlines = scan_cb_->isChecked();

    s.light_mode = light_mode_combo_->currentData().toString().toStdString();
    s.brightness = light_brightness_val_;
    s.contrast = light_contrast_val_;
    s.saturation = light_saturation_val_;
    s.warmth = light_warmth_val_;

    s.mic_volume = mic_volume_;

    s.clahe_clip = clahe_clip_slider_->value() / 10.0;
    s.clahe_tile = clahe_tile_slider_->value();
    s.clahe_denoise = clahe_denoise_cb_->isChecked();
    s.clahe_gamma = clahe_gamma_cb_->isChecked();
    s.clahe_desat = clahe_desat_cb_->isChecked();

    s.poll_rate = polls_per_sec_;
    s.grid_index = grid_combo_->currentIndex();
    s.media_dir = media_root_.toStdString();
    s.phone_http_port = phone_server_ && phone_server_->port() ? phone_server_->port()
                                                               : phone_http_port_;
    s.phone_https_port = phone_server_ && phone_server_->securePort()
                             ? phone_server_->securePort()
                             : phone_https_port_;

    // Persist what the user configured, NOT what happens to be connected right
    // now. A camera that is unplugged, busy or briefly failing at launch used to
    // be erased from the config, so the feed silently vanished for good.
    for (const auto& [cid, cam] : cameras_.toStdMap()) {
        core::CameraConfig c;
        c.name = cam->name();
        c.type = (cam->sourceType() == core::CameraType::RTSP) ? "rtsp"
                 : (cam->sourceType() == core::CameraType::HTTP) ? "http" : "usb";
        c.url = cam->sourceUrl();
        c.pixel_format = cam->pixelFormat();
        auto res = cam->resolution();
        c.resolution_w = res.first;
        c.resolution_h = res.second;
        c.fps = cam->fps();
        c.usb_sys_name = cam->usbSysName();
        c.usb_bus_path = cam->usbBusPath();
        c.edf_value = cam->dynamicFrameratePref();
        s.cameras.push_back(std::move(c));
    }

    // Re-add saved feeds that are not live *right now*: those that failed to
    // open (unplugged / busy) and those whose restore has not been attempted
    // yet. Without these two lists, the debounced write that lands a few
    // hundred ms after launch — or any save taken while closing before the USB
    // scan reported back — replaces the configured feeds with an empty list and
    // the cameras are gone for good.
    auto already_known = [&](const core::CameraConfig& cfg) {
        for (const auto& c : s.cameras)
            if (c.type == cfg.type && c.url == cfg.url &&
                c.usb_bus_path == cfg.usb_bus_path)
                return true;
        return false;
    };
    for (const auto& cfg : std::as_const(known_unavailable_))
        if (!already_known(cfg)) s.cameras.push_back(cfg);
    for (const auto& cfg : std::as_const(pending_camera_cfgs_))
        if (!already_known(cfg)) s.cameras.push_back(cfg);
    // Feeds still opening: they are not in cameras_ yet, so without this a
    // camera added just before closing (or a slow network open) vanished from
    // settings for good.
    for (const auto& cfg : pending_cfgs_)
        if (!already_known(cfg)) s.cameras.push_back(cfg);
    // An empty list is only written when the user asked for one (Stop & Clear
    // All) or has never configured any camera.
    if (s.cameras.empty() && !settings_loaded_once_) return;

    store.save(s);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    // Persist synchronously: the debounce timer will never fire again once the
    // window is gone.
    saveSettings();
    // Teardown joins capture/detection threads; hide the window first so
    // closing never looks like a hang.
    hide();

    // Join the background open threads BEFORE anything else. They own a
    // CameraSource and emit through this object, so they must be quiesced while
    // it is still fully alive.
    for (auto* w : open_workers_) w->wait();
    open_workers_.clear();
    pending_cameras_.clear();
    pending_cfgs_.clear();

    closeAllDetached();
    for (auto& [cid, t] : timers_.toStdMap()) t->stop();
    // Stop the phone receiver BEFORE joining capture threads: a phone camera
    // reads its MJPEG stream from this server. With the server stopped, that
    // read returns immediately; while it kept running on the (blocked) GUI
    // thread, the capture join waited for a 30 s network timeout.
    if (phone_server_) phone_server_->stop();
    // Workers first: their main loops hold the camera frame ring; stopping the
    // camera underneath them can trip a reconnect storm on the way out.
    for (auto& [cid, w] : workers_.toStdMap()) w->stop();
    for (auto& [cid, cam] : cameras_.toStdMap()) cam->stop();
    event->accept();
}

void MainWindow::closeAllDetached() {
    const auto ids = detached_.keys();
    for (const QString& cid : ids) {
        auto* w = detached_.take(cid);
        if (!w) continue;
        // Reparent the card first: the window must not delete a widget that
        // widgets_ still points at (Stop & Clear All deletes those itself).
        if (auto* cw = widgets_.value(cid)) cw->setParent(nullptr);
        w->disconnect(this);
        w->close();
        // The windows are parentless by design (they must survive a main-window
        // minimize), so nothing else ever deletes them: without this explicit
        // delete every detach leaked a top-level window.
        w->deleteLater();
    }
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    if (drawer_handle_) {
        drawer_handle_->move(width() - drawer_handle_->width() - 12, 54);
        drawer_handle_->raise();
    }
}

}  // namespace ui
