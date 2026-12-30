#include "core/object_detector.h"

#include <QDebug>
#include <QFileInfo>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace core {

namespace {

// Deterministic per-class color, like the Python helper.
cv::Scalar classColor(int cid) {
    unsigned h = cid * 2654435761u;
    cv::Scalar c;
    c[0] = 60 + (h & 0xFF) % 160;
    c[1] = 60 + ((h >> 8) & 0xFF) % 160;
    c[2] = 60 + ((h >> 16) & 0xFF) % 160;
    return c;
}

float boxIoU(const cv::Rect& a, const cv::Rect& b) {
    cv::Rect inter = a & b;
    float inter_area = static_cast<float>(inter.area());
    float union_area = static_cast<float>(a.area() + b.area()) - inter_area;
    return union_area > 0 ? inter_area / union_area : 0.0f;
}

}  // namespace

ObjectDetector::ObjectDetector(std::string models_dir, float conf_threshold,
                               float nms_threshold, int input_size,
                               float min_size_percent, float dark_gate)
    : models_dir_(std::move(models_dir)),
      conf_threshold_(conf_threshold),
      nms_threshold_(nms_threshold),
      input_size_(input_size),
      min_size_percent_(min_size_percent),
      dark_gate_(dark_gate) {
    loadModel();
}

bool ObjectDetector::loadModel(const std::string& cfg_path,
                               const std::string& weights_path,
                               const std::string& names_path) {
    // The whole swap runs under infer_lock_. loadModel() is called from the GUI
    // thread (custom weights / "Reset Bundled") while worker threads may be
    // mid-detect(); mutating net_/output_layers_/enabled_ outside the lock was
    // a data race that could crash or silently disable detection.
    std::lock_guard<std::mutex> lock(infer_lock_);

    enabled_ = false;
    net_ = cv::dnn::Net();  // drops references; OpenCV frees GPU buffers
    generation_.fetch_add(1);  // per-thread trackers clear on their next call
    is_bundled_ = cfg_path.empty() && weights_path.empty() && names_path.empty();

    std::string cfg = cfg_path.empty() ? models_dir_ + "/yolov4-tiny.cfg" : cfg_path;
    std::string weights = weights_path.empty() ? models_dir_ + "/yolov4-tiny.weights" : weights_path;
    std::string names = names_path.empty() ? models_dir_ + "/coco.names" : names_path;

    model_name_ = QFileInfo(QString::fromStdString(weights)).completeBaseName().toStdString();

    if (!QFileInfo::exists(QString::fromStdString(cfg)) ||
        !QFileInfo::exists(QString::fromStdString(weights)) ||
        !QFileInfo::exists(QString::fromStdString(names))) {
        return false;
    }

    // class names
    std::vector<std::string> classes;
    {
        std::ifstream f(names);
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty()) classes.push_back(line);
        }
    }
    classes_ = std::move(classes);

    try {
        net_ = cv::dnn::readNetFromDarknet(cfg, weights);
        if (net_.empty()) {
            net_ = cv::dnn::readNet(weights, cfg);
        }
        if (net_.empty()) return false;
        // output layer names
        std::vector<cv::String> layer_names = net_.getLayerNames();
        std::vector<int> unconnected = net_.getUnconnectedOutLayers();
        output_layers_.clear();
        for (int u : unconnected) {
            if (u - 1 >= 0 && u - 1 < static_cast<int>(layer_names.size()))
                output_layers_.push_back(layer_names[u - 1]);
        }
        if (output_layers_.empty()) return false;

        // CUDA -> OpenVINO -> CPU (each verified with a tiny forward pass)
        bool backend_set = false;
        int cuda_count = 0;
        try { cuda_count = cv::cuda::getCudaEnabledDeviceCount(); } catch (...) { cuda_count = 0; }

        struct Candidate {
            int backend;
            int target;
            const char* label;
        };
        std::vector<Candidate> candidates;
        if (cuda_count > 0) {
            candidates.push_back({cv::dnn::DNN_BACKEND_CUDA, cv::dnn::DNN_TARGET_CUDA,
                                  "CUDA GPU"});
        }
#if CV_VERSION_MAJOR > 4 || CV_VERSION_MINOR >= 7
        try {
            // DNN_TARGET_OPENVINO throws on builds without OpenVINO support.
            net_.setPreferableBackend(cv::dnn::DNN_BACKEND_INFERENCE_ENGINE);
            net_.setPreferableTarget(cv::dnn::DNN_TARGET_OPENVINO);
            if (verifyBackendLocked()) {
                backend_name_ = "OpenVINO";
                backend_set = true;
            }
        } catch (...) {}
#endif
        if (!backend_set)
            candidates.push_back({cv::dnn::DNN_BACKEND_OPENCV, cv::dnn::DNN_TARGET_CPU,
                                  "CPU"});

        for (const auto& c : candidates) {
            if (backend_set) break;
            try {
                net_.setPreferableBackend(c.backend);
                net_.setPreferableTarget(c.target);
                if (verifyBackendLocked()) {
                    backend_name_ = c.label;
                    backend_set = true;
                }
            } catch (...) {}
        }
        if (!backend_set) {
            net_ = cv::dnn::Net();
            return false;
        }

        enabled_ = true;
        qInfo("YOLO model loaded: %s (%s)", model_name_.c_str(), backend_name_.c_str());
        return true;
    } catch (...) {
        net_ = cv::dnn::Net();
        enabled_ = false;
        return false;
    }
}

void ObjectDetector::releaseNet() {
    std::lock_guard<std::mutex> lock(infer_lock_);
    net_ = cv::dnn::Net();  // drops references; OpenCV frees GPU buffers
    enabled_ = false;
    generation_.fetch_add(1);
}

// Tiny forward pass to prove the backend/target pair actually works. Callers
// must hold infer_lock_.
bool ObjectDetector::verifyBackendLocked() {
    if (output_layers_.empty()) return false;
    try {
        // 64x64 keeps the probe cheap while staying a legal YOLO input size.
        cv::Mat blob(1, 3 * 64 * 64, CV_32F, cv::Scalar(0));
        blob = blob.reshape(1, {1, 3, 64, 64});
        net_.setInput(blob);
        std::vector<cv::Mat> outs;
        net_.forward(outs, output_layers_[0]);
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<DetectedObject> ObjectDetector::detect(const cv::Mat& frame) {
    if (frame.empty()) return {};
    std::vector<std::string> classes;
    {
        std::lock_guard<std::mutex> lock(infer_lock_);
        if (!enabled_ || net_.empty() || output_layers_.empty()) return {};
        classes = classes_;  // snapshot: loadModel() may swap them mid-detect
    }

    const int h = frame.rows, w = frame.cols;
    // Snapshot the tuning once: the GUI can change it mid-frame, and reading
    // input_size_ twice in one expression could even mix two values.
    const int input_size = input_size_.load();
    const float min_size_percent = min_size_percent_.load();
    const float conf_threshold = conf_threshold_.load();
    const float nms_threshold = nms_threshold_.load();
    const float dark_gate = dark_gate_.load();

    // Skip very dark frames (anti-hallucination). Measured on a thumbnail: the
    // mean is what matters, so a 64 px probe is indistinguishable from the
    // full-resolution mean and roughly 100x cheaper.
    try {
        cv::Mat gray_small;
        const int probe_w = 64;
        if (w > probe_w) {
            const int probe_h = std::max(1, h * probe_w / w);
            cv::resize(frame, gray_small, cv::Size(probe_w, probe_h), 0, 0,
                       cv::INTER_AREA);
        } else {
            gray_small = frame;
        }
        cv::cvtColor(gray_small, gray_small, cv::COLOR_BGR2GRAY);
        if (cv::mean(gray_small)[0] < dark_gate) return filterStable({});
    } catch (...) {}

    cv::Mat blob;
    try {
        blob = cv::dnn::blobFromImage(frame, 1.0 / 255.0,
                                     cv::Size(input_size, input_size),
                                     cv::Scalar(), true, false);
    } catch (...) {
        return {};  // malformed input must not kill the camera's yolo thread
    }

    std::vector<cv::Mat> outputs;
    {
        std::lock_guard<std::mutex> lock(infer_lock_);
        if (!enabled_ || net_.empty()) return {};
        try {
            net_.setInput(blob);
            net_.forward(outputs, output_layers_);
        } catch (...) {
            return {};
        }
    }

    int min_w = std::max(2, static_cast<int>(w * min_size_percent));
    int min_h = std::max(2, static_cast<int>(h * min_size_percent));
    double min_area = static_cast<double>(w) * h *
                      (min_size_percent * min_size_percent);

    std::vector<cv::Rect> boxes;
    std::vector<float> confidences;
    std::vector<int> class_ids;

    for (const cv::Mat& output : outputs) {
        if (output.empty() || output.type() != CV_32F) continue;
        for (int row = 0; row < output.rows; ++row) {
            const float* det = output.ptr<float>(row);
            int num_classes = output.cols - 5;
            if (num_classes <= 0) continue;
            int class_id = 0;
            float best = -1.0f;
            for (int c = 0; c < num_classes; ++c) {
                if (det[5 + c] > best) { best = det[5 + c]; class_id = c; }
            }
            float conf = best;
            if (!std::isfinite(conf) || conf < conf_threshold) continue;

            float cx = det[0] * w, cy = det[1] * h;
            float bw = det[2] * w, bh = det[3] * h;
            if (!std::isfinite(cx) || !std::isfinite(cy) ||
                !std::isfinite(bw) || !std::isfinite(bh)) continue;
            if (bw < min_w || bh < min_h || (bw * bh) < min_area) continue;

            int x = static_cast<int>(cx - bw / 2);
            int y = static_cast<int>(cy - bh / 2);
            int bw_i = static_cast<int>(bw);
            int bh_i = static_cast<int>(bh);
            if (bw_i <= 0 || bh_i <= 0) continue;

            boxes.emplace_back(x, y, bw_i, bh_i);
            confidences.push_back(conf);
            class_ids.push_back(class_id);
        }
    }

    // Always run the stability filter, even with nothing detected: it is what
    // ages out stale tracks. Returning early on an empty frame (as this used
    // to) left dead boxes latched on screen forever.
    if (boxes.empty()) return filterStable({});

    std::vector<int> indices;
    cv::dnn::NMSBoxes(boxes, confidences, conf_threshold, nms_threshold, indices);
    if (indices.empty()) return filterStable({});

    std::vector<DetectedObject> raw;
    raw.reserve(indices.size());
    for (int i : indices) {
        cv::Rect r = boxes[i];
        int cid = class_ids[i];
        std::string name = (cid >= 0 && cid < static_cast<int>(classes.size()))
                               ? classes[cid] : "UNIDENTIFIED OBJECT";
        std::string label = name.empty() ? "UNIDENTIFIED OBJECT" : name;
        std::transform(label.begin(), label.end(), label.begin(), ::toupper);
        cv::Scalar color = (cid >= 0 && cid < static_cast<int>(classes.size()))
                               ? classColor(cid) : cv::Scalar(180, 180, 180);
        raw.push_back({std::max(0, r.x), std::max(0, r.y), r.width, r.height,
                       label, confidences[i], color, 500 + i});
    }

    return filterStable(std::move(raw));
}

std::vector<DetectedObject> ObjectDetector::filterStable(std::vector<DetectedObject>&& raw) {
    // Per-thread track table. One ObjectDetector instance is shared by every
    // camera, so a single member table let one camera's detections mark another
    // camera's tracks as missed and age them out (and a dark frame from one
    // flushed everybody). Each yolo thread now has its own; a model swap bumps
    // the generation and clears them lazily.
    struct Tracker {
        uint64_t gen = 0;
        std::vector<StableEntry> entries;
    };
    thread_local Tracker tracker;
    const uint64_t gen = generation_.load();
    if (tracker.gen != gen) {
        tracker.entries.clear();
        tracker.gen = gen;
    }
    auto& stable = tracker.entries;

    const float iou_thresh = 0.30f;
    std::vector<bool> matched(stable.size(), false);

    for (const auto& cand : raw) {
        int best_idx = -1;
        float best_iou = 0.0f;
        cv::Rect cand_rect(cand.x, cand.y, cand.w, cand.h);
        for (size_t si = 0; si < stable.size(); ++si) {
            if (matched[si]) continue;
            if (stable[si].label != cand.label) continue;
            cv::Rect sr(stable[si].obj.x, stable[si].obj.y,
                        stable[si].obj.w, stable[si].obj.h);
            float iou = boxIoU(cand_rect, sr);
            if (iou > best_iou) { best_iou = iou; best_idx = static_cast<int>(si); }
        }

        if (best_idx >= 0 && best_iou >= iou_thresh) {
            matched[best_idx] = true;
            StableEntry& st = stable[best_idx];
            st.hits++;
            st.misses = 0;
            DetectedObject& obj = st.obj;
            const float a = 0.5f;
            obj.x = static_cast<int>(a * cand.x + (1 - a) * obj.x);
            obj.y = static_cast<int>(a * cand.y + (1 - a) * obj.y);
            obj.w = static_cast<int>(a * cand.w + (1 - a) * obj.w);
            obj.h = static_cast<int>(a * cand.h + (1 - a) * obj.h);
            obj.confidence = std::max(obj.confidence, cand.confidence);
        } else {
            stable.push_back({cand, cand.label, 1, 0});
            matched.push_back(false);
        }
    }

    for (size_t si = 0; si < stable.size(); ++si) {
        if (!matched[si]) stable[si].misses++;
    }
    stable.erase(std::remove_if(stable.begin(), stable.end(),
                                [](const StableEntry& e) { return e.misses > 2; }),
                 stable.end());
    // Backstop: a pathological scene (crowd, flickering detector) must not be
    // able to grow the track table without bound.
    constexpr size_t kMaxTracks = 64;
    if (stable.size() > kMaxTracks)
        stable.erase(stable.begin(), stable.begin() + (stable.size() - kMaxTracks));

    std::vector<DetectedObject> out;
    for (const auto& st : stable) {
        if (st.hits >= 2) out.push_back(st.obj);
    }
    return out;
}

}  // namespace core
