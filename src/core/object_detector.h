#pragma once

#include <opencv2/opencv.hpp>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "core/detector.h"

namespace core {

// YOLOv4 (-tiny) object detector via cv::dnn. 80 COCO classes.
//
// Port notes vs. Python:
//  - cv::dnn::Net is NOT thread-safe -> one std::mutex serialises inference.
//  - Temporal stability filter (hits>=2, misses<=2) suppresses flicker.
//  - dark_gate skips frames that are too dark to avoid hallucinated detections.
//  - CUDA selected at load if cv::cuda reports a device; verified with a tiny
//    forward pass; falls back to OpenVINO then OpenCV CPU.
class ObjectDetector {
public:
    ObjectDetector(std::string models_dir = "assets/models",
                   float conf_threshold = 0.50f, float nms_threshold = 0.45f,
                   int input_size = 288, float min_size_percent = 0.02f,
                   float dark_gate = 20.0f);

    // Loads bundled yolov4.cfg/.weights/coco.names (or a custom set).
    bool loadModel(const std::string& cfg_path = "", const std::string& weights_path = "",
                   const std::string& names_path = "");
    void releaseNet();  // frees the net (CUDA VRAM) before a replacement loads

    std::vector<DetectedObject> detect(const cv::Mat& frame);

    // ---- tuning ----
    void setConfThreshold(float v) { conf_threshold_ = v; }
    void setNmsThreshold(float v) { nms_threshold_ = v; }
    void setInputSize(int v) { input_size_ = v; }
    void setMinSizePercent(float v) { min_size_percent_ = v; }
    void setDarkGate(float v) { dark_gate_ = v; }

    float confThreshold() const { return conf_threshold_; }
    float nmsThreshold() const { return nms_threshold_; }
    int inputSize() const { return input_size_; }
    float minSizePercent() const { return min_size_percent_; }
    float darkGate() const { return dark_gate_; }

    bool isEnabled() const {
        // net_ is swapped wholesale by loadModel(); reading it unsynchronised
        // from a worker thread while the GUI loads custom weights is a race.
        std::lock_guard<std::mutex> lock(infer_lock_);
        return enabled_.load() && !net_.empty() && !output_layers_.empty();
    }
    bool isBundled() const { return is_bundled_; }
    const std::string& modelName() const { return model_name_; }
    const std::vector<std::string>& classes() const { return classes_; }
    std::string backendName() const { return backend_name_; }

private:
    // Tiny forward pass to confirm a backend/target pair works.
    // Callers must hold infer_lock_.
    bool verifyBackendLocked();
    std::vector<DetectedObject> filterStable(std::vector<DetectedObject>&& raw);

    cv::dnn::Net net_;
    mutable std::mutex infer_lock_;  // serialises inference + model swaps

    std::vector<std::string> classes_;
    std::vector<cv::String> output_layers_;

    std::string models_dir_;
    std::string model_name_ = "yolov4-tiny";
    std::string backend_name_ = "CPU";

    float conf_threshold_;
    float nms_threshold_;
    int input_size_;
    float min_size_percent_;
    float dark_gate_;

    std::atomic<bool> enabled_{false};
    bool is_bundled_ = true;

    struct StableEntry {
        DetectedObject obj;
        std::string label;
        int hits = 0, misses = 0;
    };
    std::vector<StableEntry> stable_;
};

}  // namespace core
