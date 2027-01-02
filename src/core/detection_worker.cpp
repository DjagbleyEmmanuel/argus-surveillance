#include "core/detection_worker.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>

#include <QDebug>

namespace core {

using namespace std::chrono_literals;

DetectionWorker::DetectionWorker(std::shared_ptr<CameraSource> camera,
                                 std::string worker_id, bool recording_enabled,
                                 std::shared_ptr<FaceRecognizer> face_recognizer,
                                 std::shared_ptr<ObjectDetector> object_detector)
    : camera_(std::move(camera)),
      worker_id_(std::move(worker_id)),
      recording_enabled_(recording_enabled),
      face_recognizer_(std::move(face_recognizer)),
      object_detector_(std::move(object_detector)) {}

DetectionWorker::~DetectionWorker() { stop(); }

void DetectionWorker::start() {
    if (running_.exchange(true)) return;
    stop_event_ = false;

    motion_detector_ = std::make_unique<MotionDetector>(motion_threshold_.load());
    problem_detector_ = std::make_unique<ProblemDetector>();
    // No HumanDetector here on purpose: HOG + CascadeClassifier are not
    // thread-safe, so each side thread owns its own instance (see hogLoop).
    // Building a throwaway one here just re-read the cascade file per camera.
    if (recording_enabled_) {
        std::lock_guard<std::mutex> lock(rec_mutex_);
        recorder_ = std::make_shared<Recorder>(camera_->name(), recording_dir_);
    }

    // A C++ exception escaping a std::thread entry point calls
    // std::terminate(). Individual stages can throw (cv::resize with a 0 size,
    // cvtColor on an unexpected channel count, blobFromImage on a bad input),
    // so every worker thread is guarded here instead of hoping each stage is
    // exception-free.
    auto guard = [](const char* name, std::function<void()> fn) {
        return [name, fn = std::move(fn)] {
            try {
                fn();
            } catch (const std::exception& e) {
                qWarning("DetectionWorker %s thread stopped: %s", name, e.what());
            } catch (...) {
                qWarning("DetectionWorker %s thread stopped: unknown exception", name);
            }
        };
    };

    main_thread_ = std::thread(guard("main", [this] { mainLoop(); }));
    hog_thread_ = std::thread(guard("hog", [this] { hogLoop(); }));
    yolo_thread_ = std::thread(guard("yolo", [this] { yoloLoop(); }));
    face_thread_ = std::thread(guard("face", [this] { faceLoop(); }));
}
void DetectionWorker::stop() {
    running_ = false;
    stop_event_ = true;
    if (main_thread_.joinable()) main_thread_.join();
    if (hog_thread_.joinable()) hog_thread_.join();
    if (yolo_thread_.joinable()) yolo_thread_.join();
    if (face_thread_.joinable()) face_thread_.join();
    // Always finalise the recorder, even when start() was never reached or the
    // worker was already stopped: otherwise an in-flight clip keeps a raw VideoWriter
    // (and a locked .tmp) alive until the process dies.
    std::lock_guard<std::mutex> lock(rec_mutex_);
    if (recorder_) {
        recorder_->stop();
        recorder_.reset();
    }
}

// ---------------------------------------------------------------------------
// main pipeline
// ---------------------------------------------------------------------------

void DetectionWorker::mainLoop() {
    int health_skip = 25;
    int frame_count = 0;
    double last_process_t = 0.0;
    const double min_frame_gap = 1.0 / kMaxProcessFps;
    fps_time_ = std::chrono::duration<double>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();

    // scene-change gate state (main-loop thread only)
    cv::Mat gate_prev;
    int gate_active = kGateCooldownFrames;  // run detectors from startup
    bool prev_gate_on = true;

    while (running_ && !stop_event_) {
        cv::Mat frame;
        if (!camera_->readLatest(frame)) {
            std::this_thread::sleep_for(5ms);
            continue;
        }
        auto t0 = std::chrono::steady_clock::now();
        double now = std::chrono::duration<double>(t0.time_since_epoch()).count();
        // Cap per-camera processing (detection + GUI frame handoff). A 30-60 FPS
        // feed multiplied by 3 cameras used to drive 180+ Qt repaints/second.
        if (last_process_t > 0.0 && now - last_process_t < min_frame_gap) {
            std::this_thread::sleep_for(4ms);
            continue;
        }
        last_process_t = now;

        frame_count++;
        frame_count_++;

        if (now - fps_time_ >= 1.0) {
            current_fps_ = frame_count_ / (now - fps_time_);
            frame_count_ = 0;
            fps_time_ = now;
            dropped_last_sec_ = static_cast<int>(camera_->frameDrops());
            camera_->resetFrameDrops();
        }

        // ---- scene-change gate -------------------------------------------
        // Cheap downscaled consecutive-frame diff. A static scene means there
        // is nothing new to detect, so the expensive detectors are skipped
        // (this is where most idle CPU goes). Cooldown keeps the gate open for
        // a few frames after each change so slow motion never blinks it.
        if (!frame.empty()) {
            try {
                const int gw = kGateRefWidth;
                const int gh = std::max(
                    1, static_cast<int>(static_cast<double>(frame.rows) * gw /
                                        std::max(frame.cols, 1)));
                cv::Mat small;
                cv::resize(frame, small, cv::Size(gw, gh), 0, 0,
                           cv::INTER_NEAREST);
                cv::cvtColor(small, small, cv::COLOR_BGR2GRAY);
                bool changed = gate_prev.empty();
                if (!changed && small.size() == gate_prev.size()) {
                    cv::Mat diff;
                    cv::absdiff(small, gate_prev, diff);
                    changed = cv::mean(diff)[0] > kGateDiffMean;
                }
                gate_prev = small;
                if (changed) gate_active = kGateCooldownFrames;
                else gate_active = std::max(0, gate_active - 1);
            } catch (...) {
                gate_active = kGateCooldownFrames;  // never gate off a bad frame
            }
        }
        const bool gate_on = gate_active > 0;
        if (gate_on && !prev_gate_on) {
            // Scene just became active: run heavy detection immediately.
            hog_skip_ = kHogInterval;
            yolo_skip_ = kYoloInterval;
            face_skip_ = kFaceInterval;
        }
        prev_gate_on = gate_on;

        std::vector<DetectedObject> motion_boxes;
        std::vector<Problem> problems;

        // motion (fast MOG2)
        if (motion_enabled_ && motion_detector_) {
            motion_detector_->detect(frame);
            motion_boxes = motion_detector_->motionBoxes();
        }

        // HOG human feed (async side thread)
        std::vector<DetectedObject> human_boxes;
        if (human_enabled_) {
            if (gate_on) {
                hog_skip_++;
                if (hog_skip_ >= kHogInterval) {
                    hog_skip_ = 0;
                    {
                        std::lock_guard<std::mutex> lock(hog_lock_);
                        hog_frame_ = frame;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(hog_lock_);
                    human_boxes = human_boxes_;
                }
            } else {
                // static scene: drop stale overlays, stop submitting
                std::lock_guard<std::mutex> lock(hog_lock_);
                human_boxes_.clear();
            }
        }

        // YOLO object feed (async side thread)
        std::vector<DetectedObject> object_boxes;
        if (object_enabled_ && object_detector_ && object_detector_->isEnabled()) {
            if (gate_on) {
                yolo_skip_++;
                if (yolo_skip_ >= kYoloInterval) {
                    yolo_skip_ = 0;
                    {
                        std::lock_guard<std::mutex> lock(yolo_lock_);
                        yolo_frame_ = frame;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(yolo_lock_);
                    object_boxes = object_boxes_;
                }
            } else {
                std::lock_guard<std::mutex> lock(yolo_lock_);
                object_boxes_.clear();
            }
        }

        // face feed (async side thread)
        std::vector<DetectedObject> face_boxes;
        if (face_enabled_ && face_recognizer_) {
            if (gate_on) {
                face_skip_++;
                if (face_skip_ >= kFaceInterval) {
                    face_skip_ = 0;
                    {
                        std::lock_guard<std::mutex> lock(face_lock_);
                        face_frame_ = frame;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(face_lock_);
                    face_boxes = face_boxes_;
                }
            } else {
                std::lock_guard<std::mutex> lock(face_lock_);
                face_boxes_.clear();
            }
        }

        // health check
        if (problem_detector_ && frame_count % health_skip == 0)
            problems = problem_detector_->checkFrame(frame);

        // recording
        bool is_recording = false, is_paused = false;
        std::shared_ptr<Recorder> rec;
        {
            std::lock_guard<std::mutex> lock(rec_mutex_);
            if (recording_enabled_ && recorder_) rec = recorder_;
        }
        if (rec) {
            // Deliberately outside rec_mutex_: writeFrame can open a codec,
            // probe PulseAudio and (on clip end) wait for the mux. Holding the
            // lock across that froze the GUI's isRecording()/isPaused() calls.
            // A manual arm records continuously; detection events still keep
            // the clip alive when recording is not armed.
            const bool any_event = recording_enabled_.load() ||
                                   !motion_boxes.empty() || !human_boxes.empty() ||
                                   !face_boxes.empty() || !object_boxes.empty();
            rec->writeFrame(frame, any_event, camera_->fps());
            is_recording = rec->isRecording();
            is_paused = rec->isPaused();
        }
        // Reap on this thread when recording was disarmed: Recorder owns a
        // QProcess created here, and stop() joins the writer (possibly an
        // ffmpeg mux). The GUI only flips recording_enabled_.
        if (!recording_enabled_.load()) {
            std::shared_ptr<Recorder> dead;
            {
                std::lock_guard<std::mutex> lock(rec_mutex_);
                dead = std::move(recorder_);
            }
            if (dead) dead->stop();
        }

        DetectionResult result;
        result.frame = nightEnhance(frame);  // shared handle (clone only when enhanced)
        result.motion_boxes = std::move(motion_boxes);
        result.human_boxes = std::move(human_boxes);
        result.face_boxes = std::move(face_boxes);
        result.object_boxes = std::move(object_boxes);
        result.problems = std::move(problems);
        result.fps = current_fps_;
        result.recording = is_recording;
        result.paused = is_paused;
        result.frame_count = frame_count;
        result.timestamp = now;
        result.process_ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0).count();
        result.dropped_frames = dropped_last_sec_;
        result.gate_idle = !gate_on;

        {
            std::lock_guard<std::mutex> lock(result_mutex_);
            result_ = std::move(result);  // overwrite oldest (ring of 1 latest)
        }
    }

    // Leave no recorder behind: its audio QProcess belongs to this thread, so
    // it must be finalised here, not by the GUI after joining us.
    std::shared_ptr<Recorder> last;
    {
        std::lock_guard<std::mutex> lock(rec_mutex_);
        last = std::move(recorder_);
    }
    if (last) last->stop();
}

// ---------------------------------------------------------------------------
// side threads
// ---------------------------------------------------------------------------

void DetectionWorker::hogLoop() {
    auto local_hog = std::make_unique<HumanDetector>(300);
    while (running_ && !stop_event_) {
        if (!human_enabled_) {
            std::this_thread::sleep_for(300ms);
            continue;
        }
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(hog_lock_);
            if (!hog_frame_.empty()) {
                frame = hog_frame_.clone();
                hog_frame_.release();
            }
        }
        if (!frame.empty()) {
            local_hog->detect(frame);
            std::lock_guard<std::mutex> lock(hog_lock_);
            human_boxes_ = local_hog->humans();
        }
        std::this_thread::sleep_for(200ms);
    }
}

void DetectionWorker::yoloLoop() {
    while (running_ && !stop_event_) {
        if (!object_enabled_ || !object_detector_) {
            std::this_thread::sleep_for(400ms);
            continue;
        }
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(yolo_lock_);
            if (!yolo_frame_.empty()) {
                frame = yolo_frame_.clone();
                yolo_frame_.release();
            }
        }
        if (!frame.empty()) {
            auto boxes = object_detector_->detect(frame);
            std::lock_guard<std::mutex> lock(yolo_lock_);
            object_boxes_ = std::move(boxes);
        }
        std::this_thread::sleep_for(250ms);
    }
}

void DetectionWorker::faceLoop() {
    int retest_pending = 0;
    while (running_ && !stop_event_) {
        if (!face_enabled_ || !face_recognizer_) {
            retest_pending = 0;
            std::this_thread::sleep_for(300ms);
            continue;
        }
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(face_lock_);
            if (!face_frame_.empty()) {
                frame = face_frame_.clone();
                face_frame_.release();
            }
        }
        if (!frame.empty()) {
            if (retest_pending > 0) {
                --retest_pending;
            } else {
                auto boxes = face_recognizer_->recognizeFaces(frame, 320);
                bool any = false;
                {
                    std::lock_guard<std::mutex> lock(face_lock_);
                    face_boxes_ = std::move(boxes);
                    any = !face_boxes_.empty();
                }
                // Read the count under the lock: the main loop clears
                // face_boxes_ when the scene-change gate closes, and testing it
                // here outside the lock was a data race.
                if (any) retest_pending = kFaceRetestGap;
            }
        }
        std::this_thread::sleep_for(120ms);
    }
}

cv::Mat DetectionWorker::nightEnhance(const cv::Mat& frame) {
    if (frame.empty()) return frame;

    int lm = light_mode_.load();
    if (lm == 0) {  // auto: brightness hysteresis on the raw frame
        try {
            // Probe a thumbnail. The previous full-resolution cvtColor+mean ran
            // on every frame of every camera purely to pick a threshold, and
            // the mean of a 64 px downscale is statistically identical.
            const int probe_w = 64;
            if (frame.cols > probe_w) {
                const int probe_h = std::max(1, frame.rows * probe_w / frame.cols);
                cv::resize(frame, luma_probe_, cv::Size(probe_w, probe_h), 0, 0,
                           cv::INTER_AREA);
            } else {
                luma_probe_ = frame;
            }
            cv::cvtColor(luma_probe_, luma_probe_, cv::COLOR_BGR2GRAY);
            double mean = cv::mean(luma_probe_)[0];
            if (mean < 40) auto_night_.store(true);
            else if (mean > 90) auto_night_.store(false);
        } catch (...) {
            auto_night_.store(false);
        }
    }
    bool night = (lm == 2) || night_vision_.load() ||
                 (lm == 0 && auto_night_.load());
    if (!night) return frame;

    try {
        // 1) pre-CLAHE denoise — CLAHE amplifies sensor noise in the dark, so
        //    a median filter first is the single biggest quality win.
        cv::Mat work;
        if (clahe_denoise_.load()) cv::medianBlur(frame, work, 3);
        else work = frame;

        // 2) CLAHE on the LAB luma channel (preserves color).
        cv::cvtColor(work, lab_, cv::COLOR_BGR2Lab);
        cv::split(lab_, planes_);
        // Pre-CLAHE luma mean: the gamma and desat thresholds must read the
        // un-enhanced luma (mirrors core/detection_worker.py exactly).
        const double luma_mean = cv::mean(planes_[0])[0];
        const int tile = std::max(2, clahe_tile_.load());
        const double clip = std::max(0.5, clahe_clip_.load());
        if (clahe_.empty() || clahe_dirty_.exchange(false))
            clahe_ = cv::createCLAHE(clip, {tile, tile});
        clahe_->apply(planes_[0], planes_[0]);

        // 3) reactive gamma on the CLAHE'd luma, EMA-smoothed so auto-exposure
        //    bouncing never flickers frame-to-frame.
        if (clahe_gamma_.load()) {
            double g = std::min(1.8, std::max(0.35, 110.0 / std::max(luma_mean, 1.0)));
            gamma_smooth_ = gamma_smooth_ * 0.7 + g * 0.3;
            g = gamma_smooth_;
            // Rebuild the 256-entry LUT only when gamma actually moved. The old
            // code evaluated 256 std::pow() calls and allocated a fresh Mat on
            // every single frame.
            if (gamma_lut_gamma_ < 0.0 || std::abs(g - gamma_lut_gamma_) > 0.004) {
                uchar lut[256];
                for (int i = 0; i < 256; ++i)
                    lut[i] = cv::saturate_cast<uchar>(
                        std::min(255.0, std::pow(i / 255.0, 1.0 / g) * 255.0));
                gamma_lut_.create(1, 256, CV_8UC1);
                std::memcpy(gamma_lut_.data, lut, sizeof(lut));
                gamma_lut_gamma_ = g;
            }
            cv::LUT(planes_[0], gamma_lut_, planes_[0]);
        } else {
            gamma_smooth_ = 1.0;
            gamma_lut_gamma_ = -1.0;
        }

        cv::merge(planes_, lab_);
        cv::cvtColor(lab_, enhanced_, cv::COLOR_Lab2BGR);

        // 4) auto-desaturate in very low light — chroma noise reads much
        //    cleaner when nearly black; saturation scales with ambient luma.
        if (clahe_desat_.load() && luma_mean < 30.0) {
            const double s_factor = std::max(0.25, luma_mean / 30.0);
            cv::cvtColor(enhanced_, hsv_work_, cv::COLOR_BGR2HSV);
            cv::split(hsv_work_, hsv_planes_);
            hsv_planes_[1].convertTo(s32_, CV_32F);
            s32_ = cv::min(s32_ * s_factor, 255.0);
            s32_.convertTo(hsv_planes_[1], CV_8U);
            cv::merge(hsv_planes_, hsv_work_);
            cv::cvtColor(hsv_work_, enhanced_, cv::COLOR_HSV2BGR);
        }
        // Hand out a private copy: the caller's frame is a shared capture
        // buffer that must not be mutated.
        return enhanced_.clone();
    } catch (...) {
        return frame;
    }
}

void DetectionWorker::updateClahe(double clip, int tile, bool denoise,
                                  bool gamma, bool desat) {
    clahe_clip_.store(clip);
    clahe_tile_.store(tile);
    clahe_denoise_.store(denoise);
    clahe_gamma_.store(gamma);
    clahe_desat_.store(desat);
    clahe_dirty_.store(true);
}

std::optional<DetectionResult> DetectionWorker::getResult() {
    std::lock_guard<std::mutex> lock(result_mutex_);
    // Move, don't copy: the GUI polls this 30-60x per second per camera and
    // the box vectors were being deep-copied for nothing.
    std::optional<DetectionResult> out = std::move(result_);
    result_.reset();
    return out;
}

void DetectionWorker::setRecordingDir(const std::string& dir) {
    std::lock_guard<std::mutex> lock(rec_mutex_);
    if (!dir.empty()) recording_dir_ = dir;
}

void DetectionWorker::updateSettings(bool motion, bool human, bool face, bool objects,
                                     bool recording, int threshold) {
    motion_enabled_ = motion;
    human_enabled_ = human;
    face_enabled_ = face;
    object_enabled_ = objects;
    motion_threshold_ = threshold;
    if (motion_detector_) motion_detector_->setThreshold(threshold);

    if (recording != recording_enabled_) {
        std::lock_guard<std::mutex> lock(rec_mutex_);
        recording_enabled_ = recording;
        if (recording && !recorder_) {
            recorder_ = std::make_shared<Recorder>(camera_->name(), recording_dir_);
        }
        // Disarming is reaped by the main loop, on the thread that owns the
        // recorder's audio process; stop() here would block the GUI.
    }
}

void DetectionWorker::updateNightVision(bool night_vision, const std::string& light_mode) {    night_vision_ = night_vision;
    int m = 0;  // auto
    if (light_mode == "day") m = 1;
    else if (light_mode == "night") m = 2;
    light_mode_ = m;
}

void DetectionWorker::stopRecording() {
    // Disarm only: the main loop owns the recorder (and its QProcess) and
    // finalises the clip on its own thread.
    recording_enabled_ = false;
}

void DetectionWorker::togglePause() {
    std::shared_ptr<Recorder> rec;
    {
        std::lock_guard<std::mutex> lock(rec_mutex_);
        rec = recorder_;
    }
    if (!rec) return;
    if (rec->isPaused())
        rec->resume();
    else
        rec->pause();
}

bool DetectionWorker::isRecording() const {
    std::shared_ptr<Recorder> rec;
    {
        std::lock_guard<std::mutex> lock(rec_mutex_);
        rec = recorder_;
    }
    return rec && rec->isRecording();
}

bool DetectionWorker::isPaused() const {
    std::shared_ptr<Recorder> rec;
    {
        std::lock_guard<std::mutex> lock(rec_mutex_);
        rec = recorder_;
    }
    return rec && rec->isPaused();
}

}  // namespace core
