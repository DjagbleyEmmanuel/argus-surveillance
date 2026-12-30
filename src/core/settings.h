#pragma once

#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace core {

// Persistent JSON settings at ~/.config/argus/settings.json.
// Mirrors core/settings.py (deep-merge over defaults, never throws on save).
struct CameraConfig {
    std::string name;
    std::string type;         // "usb" | "rtsp" | "http"
    std::string url;
    std::string pixel_format;
    int resolution_w = 0, resolution_h = 0;
    double fps = 0.0;
    std::string usb_sys_name;
    std::string usb_bus_path;
    int edf_value = -1;       // exposure_dynamic_framerate pref (0/1, -1=none)
};

struct Settings {
    std::string theme = "Cyberpunk Neon";
    int grid_index = 1;
    int poll_rate = 30;
    int motion_threshold = 5000;

    bool module_motion = true;
    bool module_human = true;
    bool module_face = true;
    bool module_objects = true;
    bool module_recording = false;

    double yolo_conf = 0.50;
    double yolo_nms = 0.45;
    int yolo_input_size = 288;
    double yolo_min_size_percent = 0.02;
    double yolo_dark_gate = 20.0;

    bool visual_hud = true;
    bool visual_night = false;
    bool visual_object_labels = true;
    bool visual_scanlines = false;

    std::string light_mode = "auto";
    int brightness = 0;
    int contrast = 100;
    int saturation = 100;
    int warmth = 0;

    // Live-monitor capture volume (0..150 %) for the default Pulse source.
    // First-launch default is 20 %; mic_volume_set turns true once a value has
    // been persisted so the one-time apply is not repeated on every launch.
    int mic_volume = 20;
    bool mic_volume_set = false;

    // Task 2 CLAHE night-vision tuning
    double clahe_clip = 3.5;
    int clahe_tile = 8;
    bool clahe_denoise = true;
    bool clahe_gamma = true;
    bool clahe_desat = true;

    std::vector<CameraConfig> cameras;

    // Phone-camera receiver ports (loopback MJPEG + LAN HTTPS). Persisted so a
    // saved phone feed's localhost URL survives a restart.
    int phone_http_port = 8777;
    int phone_https_port = 8778;

    // Root folder for recorded clips and snapshots ("" = platform default,
    // resolved through core::paths.h).
    std::string media_dir;

    // Clamp everything into the range the UI/workers actually support. A
    // hand-edited or truncated settings file used to be able to push the app
    // into states no control could reach (0 fps timers, NaN thresholds,
    // negative resolutions).
    void sanitize() {
        // std::clamp propagates NaN (every comparison is false), which would
        // survive a load/save round-trip and poison the detectors.
        auto sane = [](double v, double lo, double hi, double fallback) {
            return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
        };
        grid_index = std::clamp(grid_index, 0, 2);
        poll_rate = std::clamp(poll_rate, 5, 60);
        motion_threshold = std::clamp(motion_threshold, 500, 25000);
        yolo_conf = sane(yolo_conf, 0.05, 0.95, 0.50);
        yolo_nms = sane(yolo_nms, 0.10, 0.90, 0.45);
        yolo_input_size = std::clamp(yolo_input_size, 160, 416);
        yolo_min_size_percent =
            sane(yolo_min_size_percent, 0.02, 1.0, 0.02);
        yolo_dark_gate = sane(yolo_dark_gate, 0.0, 80.0, 20.0);
        brightness = std::clamp(brightness, -100, 100);
        contrast = std::clamp(contrast, 50, 180);
        saturation = std::clamp(saturation, 0, 200);
        warmth = std::clamp(warmth, -100, 100);
        mic_volume = std::clamp(mic_volume, 0, 150);
        clahe_clip = sane(clahe_clip, 1.0, 8.0, 3.5);
        clahe_tile = std::clamp(clahe_tile, 2, 16);
        if (light_mode != "auto" && light_mode != "day" && light_mode != "night")
            light_mode = "auto";
        auto sane_port = [](int p, int fallback) {
            return (p >= 1024 && p <= 65535) ? p : fallback;
        };
        phone_http_port = sane_port(phone_http_port, 8777);
        phone_https_port = sane_port(phone_https_port, 8778);
        for (auto& c : cameras) {
            if (c.resolution_w < 0) c.resolution_w = 0;
            if (c.resolution_h < 0) c.resolution_h = 0;
            if (!(c.fps > 0.0) || c.fps > 240.0) c.fps = 0.0;
            if (c.edf_value != 0 && c.edf_value != 1) c.edf_value = -1;
            if (c.type != "usb" && c.type != "rtsp" && c.type != "http")
                c.type = "usb";
            if (c.type != "usb") {
                // Identity only makes sense for a V4L2 node.
                c.usb_sys_name.clear();
                c.usb_bus_path.clear();
            }
        }
    }
};

class SettingsStore {
public:
    static std::string configPath();
    Settings load();
    void save(const Settings& s);
};

}  // namespace core
