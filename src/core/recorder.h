#pragma once

#include <opencv2/opencv.hpp>

#include <QProcess>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace core {

// Event-triggered A/V clip recorder.
//
// Video: OpenCV VideoWriter with codec fallback (avc1 -> H264 -> mp4v -> MJPG),
//   the same proven path as Python core/recorder.py so H.264 clips are
//   produced without hard/soft decode issues on this host.
// Audio: the default Pulse source is captured to a raw PCM file by a `parec`
//   subprocess for the duration of the clip (no stdin feeding required).
// Mux: at clip finalize the writer thread runs `ffmpeg` over the two files
//   (video + raw audio) to produce the final clip with an AAC audio track.
//
// Threading: the *writer thread is the sole owner of the VideoWriter handle*.
// The producer (the per-camera pipeline main loop) only ever posts commands, so
// a clip can never be finalised while a frame write is in flight.
class Recorder {
public:
    Recorder(std::string camera_name, std::string output_dir = "recordings",
             int pre_sec = 2, int post_sec = 3, bool capture_audio = true);
    ~Recorder();

    void writeFrame(const cv::Mat& frame, bool motion_detected = false, double fps = 0.0);
    void stopRecording();
    void pause();
    void resume();
    void stop();  // full shutdown (drain + join writer thread)

    bool isRecording() const { return recording_.load(); }
    bool isPaused() const { return paused_.load(); }
    std::string currentFile() const;

private:
    enum class JobType { Open, Write, Close };

    struct Job {
        JobType type = JobType::Write;
        cv::Mat frame;                 // Write
        cv::VideoWriter writer;        // Open  (moved into the writer thread)
        std::vector<cv::Mat> pre;      // Open  (pre-roll frames, oldest first)
        // Close
        std::string video_tmp, audio_tmp, final, audio_fmt;
        int audio_rate = 0, audio_ch = 0;
        bool has_audio = false;
        double pre_roll_seconds = 0.0;  // video written before the trigger
    };

    void writerLoop();
    void muxClip(Job& clip);
    void startRecording(const cv::Mat& frame);

    std::string camera_name_;
    std::string output_dir_;
    int pre_sec_, post_sec_;
    bool capture_audio_ = true;
    // Effective capture rate: drives the VideoWriter tag and the pre/post-roll
    // frame counts (both used to assume 15/30 fps).
    double fps_ = 15.0;
    double pre_roll_seconds_ = 0.0;

    cv::VideoWriter writer_;         // producer side, only before it is handed off
    cv::Size record_size_;           // actual clip size (may be downscaled)
    bool writer_open_ = false;
    std::string current_file_;
    std::string video_tmp_path_;
    std::atomic<bool> recording_{false};
    std::atomic<bool> paused_{false};

    std::deque<cv::Mat> pre_buffer_;
    int max_pre_frames_, max_post_frames_;
    int post_frames_remaining_ = 0;

    // audio capture state (producer thread, its sole owner)
    std::unique_ptr<QProcess> audio_capture_;
    std::atomic<qint64> audio_capture_pid_{0};
    std::string audio_fmt_;
    int audio_rate_ = 0, audio_ch_ = 0;
    bool audio_ok_ = false;
    std::string audio_tmp_path_;

    std::deque<Job> jobs_;
    std::mutex queue_mutex_;
    std::atomic<bool> running_{true};
    std::thread writer_thread_;
};

}  // namespace core
