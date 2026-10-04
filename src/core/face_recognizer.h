#pragma once

#include <opencv2/opencv.hpp>
#ifdef HAVE_OPENCV_FACE
#include <opencv2/face.hpp>
#endif

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "core/detector.h"

namespace core {

// LBPH face recognition + Haar detection. Runs on a dedicated side-thread.
// Mirrors core/face_recognizer.py (label map, 100x100 LBPH, confidence gate).
class FaceRecognizer {
public:
    static constexpr int LBPH_CONF_THRESHOLD = 65;

    explicit FaceRecognizer(std::string faces_dir = "faces");

    // Detects faces (Haar) and recognises them (LBPH). target_width mirrors the
    // Python downscale for speed.
    std::vector<DetectedObject> recognizeFaces(const cv::Mat& frame, int target_width = 320);

    bool enrollFace(const std::string& name, const cv::Mat& face_bgr);
    bool enrollFromFrame(const std::string& name, const cv::Mat& frame_bgr,
                         std::string& message);
    bool deletePerson(const std::string& name);
    std::vector<std::string> listEnrolled();
    int sampleCount(const std::string& name);

    // Enrollment writes the sample and then retrains LBPH over the whole
    // faces/ tree, which is O(all samples). Auto-capture taps this N times in a
    // row, so batch the work: defer_retrain(false) before the burst and
    // retrain() once when it is done. The recogniser keeps serving the previous
    // model in the meantime instead of being rebuilt N times.
    void deferRetrain(bool defer);
    void retrainNow();
    bool retrainPending() const { return retrain_pending_; }

private:
    void buildRecognizer();  // train LBPH from faces/ dir (caller holds model_lock_)
    void initCascade();
    void maybeRetrain();

    std::string faces_dir_;
    cv::CascadeClassifier face_cascade_;
    cv::Ptr<cv::face::LBPHFaceRecognizer> recognizer_;

    std::mutex cascade_lock_;   // guards face_cascade_ (Haar is not thread-safe)
    // Guards recognizer_ / label_map_ / name_map_ / trained_. Recognition runs
    // on the per-camera face thread while enrollment + retraining run on the
    // GUI thread, so this used to be an unsynchronised data race.
    mutable std::mutex model_lock_;
    std::map<int, std::string> label_map_;
    std::map<std::string, int> name_map_;
    int next_label_ = 0;
    bool trained_ = false;
    bool retrain_deferred_ = false;
    bool retrain_pending_ = false;
};

}  // namespace core
