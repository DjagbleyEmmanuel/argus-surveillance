#include "core/recorder.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QStringList>

#include <chrono>
#include <cstdio>
#include <thread>

#include "core/audio.h"

namespace core {

Recorder::Recorder(std::string camera_name, std::string output_dir,
                   int pre_sec, int post_sec)
    : camera_name_(std::move(camera_name)),
      output_dir_(std::move(output_dir)),
      pre_sec_(pre_sec),
      post_sec_(post_sec),
      max_pre_frames_(pre_sec * 30),
      max_post_frames_(post_sec * 30) {
    std::replace(camera_name_.begin(), camera_name_.end(), ' ', '_');
    QDir().mkpath(QString::fromStdString(output_dir_));
    writer_thread_ = std::thread(&Recorder::writerLoop, this);
}

Recorder::~Recorder() { stop(); }

void Recorder::writerLoop() {
    while (running_) {
        cv::Mat frame;
        ClipClose clip;
        bool have = false;
        int cmd = -1;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!write_queue_.empty()) {
                cmd = 0;
                frame = write_queue_.front().second;
                write_queue_.pop_front();
                have = true;
            } else if (!close_queue_.empty()) {
                cmd = 1;
                clip = std::move(close_queue_.front());
                close_queue_.pop_front();
                have = true;
            }
        }

        if (!have) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        if (cmd == 0) {
            if (writer_open_) {
                try { writer_.write(frame); } catch (...) {}
            }
        } else {
            try { clip.writer.release(); } catch (...) {}
            muxClip(std::move(clip));
        }
    }
}

void Recorder::muxClip(ClipClose clip) {
    static const bool has_ffmpeg =
        QFileInfo("/usr/bin/ffmpeg").exists();

    const auto audio_ok = clip.has_audio && has_ffmpeg &&
        QFileInfo(QString::fromStdString(clip.audio_tmp)).size() > 0;

    if (!audio_ok) {
        // video-only clip (no mic / no ffmpeg): just rename
        std::rename(clip.video_tmp.c_str(), clip.final.c_str());
        std::remove(clip.audio_tmp.c_str());
        return;
    }

    QProcess ff;
    ff.setProgram("ffmpeg");
    ff.setArguments({
        "-hide_banner", "-loglevel", "error", "-y",
        "-i", QString::fromStdString(clip.video_tmp),
        "-f", QString::fromStdString(clip.audio_fmt),
        "-ar", QString::number(clip.audio_rate),
        "-ac", QString::number(clip.audio_ch),
        "-i", QString::fromStdString(clip.audio_tmp),
        "-map", "0:v:0", "-map", "1:a:0",
        "-c:v", "copy", "-c:a", "aac", "-b:a", "96k", "-shortest",
        QString::fromStdString(clip.final),
    });
    ff.start();
    if (ff.waitForFinished(15000) && ff.exitCode() == 0) {
        std::remove(clip.video_tmp.c_str());
        std::remove(clip.audio_tmp.c_str());
    } else {
        ff.kill();
        ff.waitForFinished(1000);
        // keep a valid video-only clip instead of the mux failure
        qWarning("recorder: ffmpeg mux failed for %s",
                 clip.final.c_str());
        std::rename(clip.video_tmp.c_str(), clip.final.c_str());
        std::remove(clip.audio_tmp.c_str());
    }
}

void Recorder::startRecording(const cv::Mat& frame, double fps) {
    if (recording_.load()) return;

    std::string timestamp =
        QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss").toStdString();
    std::string base = camera_name_ + "_" + timestamp;
    std::string video_tmp = output_dir_ + "/" + base + "_v.mp4";
    std::string audio_tmp = output_dir_ + "/" + base + "_a.raw";
    std::string filepath = output_dir_ + "/" + base + ".mp4";
    int h = frame.rows, w = frame.cols;

    // codec fallback selection (avoids Intel iHD / VAAPI decode errors)
    const char* codecs[] = {"avc1", "H264", "mp4v", "MJPG"};
    writer_open_ = false;
    for (const char* codec : codecs) {
        cv::VideoWriter trial;
        int fourcc = cv::VideoWriter::fourcc(codec[0], codec[1], codec[2], codec[3]);
        if (trial.open(video_tmp, fourcc, fps, cv::Size(w, h))) {
            writer_ = std::move(trial);
            writer_open_ = true;
            break;
        }
    }
    if (!writer_open_) {
        writer_ = cv::VideoWriter();
        return;
    }

    // start mic capture for this clip BEFORE frames are written so the audio
    // begins at (or just before) the start of the video
    audio_fmt_ = "s16le";
    audio_rate_ = 48000;
    audio_ch_ = 2;
    audio::sourceSpec(&audio_rate_, &audio_ch_, &audio_fmt_);
    audio_ok_ = false;
    audio_tmp_path_.clear();
    audio_capture_pid_ = 0;
    if (audio_capture_) audio_capture_.reset();
    audio_capture_ = std::make_unique<QProcess>();
    audio_capture_->setProgram("parec");
    audio_capture_->setArguments({
        "--raw",
        QString("--format=%1").arg(QString::fromStdString(audio_fmt_)),
        "--device=@DEFAULT_SOURCE@",
    });
    audio_capture_->setStandardOutputFile(QString::fromStdString(audio_tmp));
    audio_capture_->start();
    if (audio_capture_->waitForStarted(2000)) {
        audio_ok_ = true;
        audio_tmp_path_ = audio_tmp;
        audio_capture_pid_ = audio_capture_->processId();
        if (audio_capture_pid_ > 0)
            audio::registerCapturePid(audio_capture_pid_);
    } else {
        audio_capture_.reset();
    }

    video_tmp_path_ = video_tmp;
    current_file_ = filepath;
    recording_ = true;
    post_frames_remaining_ = max_post_frames_;

    // flush pre-buffer into the writer
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (const auto& buf : pre_buffer_) {
            if (write_queue_.size() >= 300) break;
            write_queue_.emplace_back(0, buf);
        }
    }
}

void Recorder::stopRecording() {
    if (!recording_.load()) return;

    ClipClose clip;
    clip.writer = std::move(writer_);
    clip.video_tmp = video_tmp_path_;
    clip.audio_tmp = audio_tmp_path_;
    clip.final = current_file_;
    clip.audio_fmt = audio_fmt_;
    clip.audio_rate = audio_rate_;
    clip.audio_ch = audio_ch_;
    clip.has_audio = audio_ok_;

    writer_ = cv::VideoWriter();
    writer_open_ = false;
    recording_ = false;
    paused_ = false;
    current_file_.clear();
    video_tmp_path_.clear();
    audio_tmp_path_.clear();
    audio_ok_ = false;
    post_frames_remaining_ = 0;

    // stop mic capture
    if (audio_capture_) {
        if (audio_capture_pid_ > 0) audio::unregisterCapturePid(audio_capture_pid_);
        audio_capture_pid_ = 0;
        audio_capture_->terminate();
        if (!audio_capture_->waitForFinished(2000)) {
            audio_capture_->kill();
            audio_capture_->waitForFinished(1000);
        }
        audio_capture_.reset();
    }

    if (clip.writer.isOpened()) {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        close_queue_.push_back(std::move(clip));
    }
}

void Recorder::pause() { paused_ = true; }
void Recorder::resume() { paused_ = false; }

void Recorder::writeFrame(const cv::Mat& frame, bool motion_detected) {
    if (frame.empty()) return;

    if (static_cast<int>(pre_buffer_.size()) >= max_pre_frames_)
        pre_buffer_.pop_front();
    pre_buffer_.push_back(frame.clone());

    if (paused_.load()) return;

    if (motion_detected) {
        post_frames_remaining_ = max_post_frames_;
        if (!recording_.load()) startRecording(frame);
    }

    if (recording_.load() && writer_open_) {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (write_queue_.size() < 300)
                write_queue_.emplace_back(0, frame.clone());
        }
        if (!motion_detected) {
            post_frames_remaining_--;
            if (post_frames_remaining_ <= 0) stopRecording();
        }
    }
}

void Recorder::stop() {
    stopRecording();
    running_ = false;
    if (writer_thread_.joinable()) writer_thread_.join();
}

std::string Recorder::currentFile() const { return current_file_; }

}  // namespace core