#pragma once

#include <QComboBox>
#include <QLabel>
#include <QWidget>

#include <memory>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "core/camera.h"
#include "core/detection_worker.h"

class QNetworkAccessManager;

namespace ui {

class VideoCanvas;

// One camera feed card: header (tool buttons) + collapsible Res/FPS/Fmt panel +
// video canvas + footer status. Mirrors ui/camera_widget.py.
class CameraWidget : public QWidget {
    Q_OBJECT
public:
    explicit CameraWidget(std::shared_ptr<core::CameraSource> camera,
                          int mic_volume = 20,
                          QWidget* parent = nullptr);
    ~CameraWidget() override;

    std::shared_ptr<core::CameraSource> camera() const { return camera_; }

    // Slots (GUI thread, from the poll loop)
    void updateFrame(core::DetectionResult result);

    // ---- visual toggles (global controls drive these) ----
    void setShowNightVision(bool v);
    void setShowHud(bool v);
    void setShowObjectLabels(bool v);
    void setShowScanlines(bool v);

    // Night-vision CLAHE is applied on the worker thread; this wires the worker
    // so per-widget toggles/modes reach it (keeps the GUI paint path cheap).
    void setDetectionWorker(std::shared_ptr<core::DetectionWorker> worker);

    // ---- lighting & light mode ----
    void setLighting(int brightness, int contrast, int saturation, int warmth);
    void setLightMode(const std::string& mode);

    // ---- resolution / fps / pixel-format combos ----
    void setResolutions(const std::vector<std::pair<int, int>>& sizes);
    std::pair<int, int> selectedResolution() const;
    void selectResolution(int width, int height);
    // Labels of formats the device ACTUALLY supports; empty list hides the
    // combo (non-USB sources). Only supported formats may be offered.
    void setPixelFormats(const std::vector<std::string>& labels,
                         const std::string& current);
    void setCurrentPixelFormat(const std::string& fmt);
    void setFps(int fps);
    int selectedFps() const;

    // ---- recording / pause state (from worker results) ----
    void setRecordingState(bool rec);
    void setPausedState(bool paused);

    // ---- actions ----
    void takeSnapshot();

    // Folder for snapshot PNGs (absolute path from the persisted media root).
    void setSnapshotDir(const QString& dir);

    // Latest raw frame (shared handle, cheap). Empty if no frame yet.
    cv::Mat latestFrame() const;

signals:
    void removeRequested();
    void spotlightRequested();
    void popoutRequested();
    void recordingToggled(bool);
    void stopRecordingRequested();
    void pauseRecordingRequested();
    void resolutionChanged(int width, int height);
    void fpsChanged(int fps);
    void pixelFormatChanged(const QString& fmt);
    void dynamicFramerateToggled(int value);
    void micVolumeChanged(int percent);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    void buildUi();
    void buildHeader();
    void buildSettingsPanel();
    void buildFooter();
    void toggleSettingsPanel();
    void refreshDynamicFramerate();
    void refreshHealth();
    // Fit as many tool buttons as the current card width allows, dropping the
    // lowest-priority ones instead of letting them overlap the camera name.
    void updateHeaderLayout();
    QString elideName(int width) const;
    void onDynamicFramerateToggled(bool checked);

    std::shared_ptr<core::CameraSource> camera_;
    std::shared_ptr<core::DetectionWorker> worker_;
    VideoCanvas* canvas_ = nullptr;

    // header widgets
    class HeaderWidget;
    HeaderWidget* header_ = nullptr;
    QWidget* settings_panel_ = nullptr;
    QWidget* footer_ = nullptr;
    QComboBox* res_combo_ = nullptr;
    QComboBox* fps_combo_ = nullptr;
    QComboBox* fmt_combo_ = nullptr;
    QLabel* fmt_label_ = nullptr;
    QLabel* footer_fps_ = nullptr;
    QLabel* footer_res_ = nullptr;
    QLabel* footer_info_ = nullptr;
    QLabel* perf_label_ = nullptr;

    // exposure_dynamic_framerate toggle state
    bool edf_supported_ = false;
    int edf_value_ = -1;
    QTimer* edf_timer_ = nullptr;
    QTimer* health_timer_ = nullptr;
    QTimer* mic_vol_timer_ = nullptr;
    bool online_shown_ = true;

    bool settings_open_ = false;
    bool recording_ = false;
    // Last values pushed to the footer / state buttons, so updateFrame() can
    // skip redundant widget updates.
    QString footer_text_;
    QString perf_text_;
    QString res_text_;
    QString info_text_;
    bool recording_shown_ = false;
    bool paused_shown_ = false;

    // PulseAudio live-monitor state (loopback module id, -1 when off)
    int mic_module_id_ = -1;
    bool audio_available_ = false;
    bool mic_enabled_ = false;
    int mic_volume_ = 20;
    void onMicToggled(bool enabled);

    // PTZ via the local go2rtc motor API.
    void ptzMove(int operation);
    void ptzRefreshPosition();
    void ptzRefreshPresets();
    void ptzPresetRequest(const QByteArray& verb, const QString& name,
                          bool thenRefreshPos);
    class PtzPad* ptz_pad_ = nullptr;
    QNetworkAccessManager* net_ = nullptr;
};

}  // namespace ui
