#include "core/recorder.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QStringList>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <sys/types.h>
#include <thread>

#include "core/audio.h"

namespace core {

Recorder::Recorder(std::string camera_name, std::string output_dir,
                   int pre_sec, int post_sec, bool capture_audio)
    : camera_name_(std::move(camera_name)),
      output_dir_(std::move(output_dir)),
      pre_sec_(pre_sec),
      post_sec_(post_sec),
      capture_audio_(capture_audio),
      max_pre_frames_(std::max(1, pre_sec * 30)),
      max_post_frames_(std::max(1, post_sec * 30)) {
    std::replace(camera_name_.begin(), camera_name_.end(), ' ', '_');
    // Strip anything that would break the output path.
    for (char& c : camera_name_)
        if (c == '/' || c == '\\') c = '_';
    QDir().mkpath(QString::fromStdString(output_dir_));
    writer_thread_ = std::thread(&Recorder::writerLoop, this);
}

Recorder::~Recorder() { stop(); }

void Recorder::writerLoop() {
    // Sole owner of the VideoWriter handle. Commands are consumed in FIFO
    // order, so a clip's frames are always written before its Close is
    // processed and the handle released.
    cv::VideoWriter active;
    for (;;) {
        Job job;
        bool got = false;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!jobs_.empty()) {
                job = std::move(jobs_.front());
                jobs_.pop_front();
                got = true;
            }
        }
        if (!got) {
            // Only leave once the queue is drained: quitting the moment
            // running_ went false dropped every pending clip on the floor
            // (left behind as *_v.mp4 temporaries that never got muxed).
            if (!running_.load()) {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                if (!jobs_.empty()) continue;
                if (active.isOpened()) active.release();
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }

        switch (job.type) {
            case JobType::Open:
                if (active.isOpened()) active.release();
                active = std::move(job.writer);
                for (const auto& f : job.pre)
                    if (active.isOpened()) {
                        try { active.write(f); } catch (...) {}
                    }
                break;
            case JobType::Write:
                if (active.isOpened() && !job.frame.empty()) {
                    try { active.write(job.frame); } catch (...) {}
                }
                break;
            case JobType::Close:
                if (active.isOpened()) active.release();
                muxClip(job);
                break;
        }
    }
}

void Recorder::muxClip(Job& clip) {
    static const QString ffmpeg_path =
        QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    const bool has_ffmpeg = !ffmpeg_path.isEmpty();

    const bool audio_ok = clip.has_audio && has_ffmpeg &&
        QFileInfo(QString::fromStdString(clip.audio_tmp)).size() > 0;

    if (!audio_ok) {
        // video-only clip (no mic / no ffmpeg): just rename
        std::rename(clip.video_tmp.c_str(), clip.final.c_str());
        std::remove(clip.audio_tmp.c_str());
        return;
    }

    QProcess ff;
    ff.setProgram(ffmpeg_path);
    QStringList args{
        "-hide_banner", "-loglevel", "error", "-y",
        "-i", QString::fromStdString(clip.video_tmp)};
    // parec starts at the trigger frame, but the video begins pre_roll seconds
    // earlier. Shift the audio by that offset so lip movement matches sound.
    if (clip.pre_roll_seconds > 0.05) {
        args << "-itsoffset" << QString::number(clip.pre_roll_seconds, 'f', 3);
    }
    args << "-f" << QString::fromStdString(clip.audio_fmt)
         << "-ar" << QString::number(clip.audio_rate)
         << "-ac" << QString::number(clip.audio_ch)
         << "-i" << QString::fromStdString(clip.audio_tmp)
         << "-map" << "0:v:0" << "-map" << "1:a:0"
         << "-c:v" << "copy" << "-c:a" << "aac" << "-b:a" << "96k"
         // apad + shortest: keep the post-roll video tail even when parec
         // stopped before the video did, without an audio-only tail.
         << "-af" << "apad" << "-shortest"
         << QString::fromStdString(clip.final);
    ff.setArguments(args);
    ff.start();
    if (ff.waitForFinished(15000) && ff.exitCode() == 0) {
        std::remove(clip.video_tmp.c_str());
        std::remove(clip.audio_tmp.c_str());
    } else {
        ff.kill();
        ff.waitForFinished(1000);
        // keep a valid video-only clip instead of the mux failure
        qWarning("recorder: ffmpeg mux failed for %s", clip.final.c_str());
        std::rename(clip.video_tmp.c_str(), clip.final.c_str());
        std::remove(clip.audio_tmp.c_str());
    }
}

void Recorder::startRecording(const cv::Mat& frame) {
    if (recording_.load()) return;

    const double fps = fps_ > 0.5 ? fps_ : 15.0;
    std::string timestamp =
        QDateTime::currentDateTime().toString("yyyyMMdd_HHmmsszzz").toStdString();
    std::string base = camera_name_ + "_" + timestamp;
    std::string video_tmp = output_dir_ + "/" + base + "_v.mp4";
    std::string audio_tmp = output_dir_ + "/" + base + "_a.raw";
    std::string filepath = output_dir_ + "/" + base + ".mp4";
    const int h = frame.rows, w = frame.cols;

    // codec fallback selection (avoids Intel iHD / VAAPI decode errors).
    // High-resolution IP cameras (3K and up) exceed what the local encoders
    // accept, so retry at reduced sizes instead of silently refusing to record.
    const char* codecs[] = {"avc1", "H264", "mp4v", "MJPG"};
    const cv::Size candidates[] = {cv::Size(w, h), cv::Size(w / 2, h / 2), cv::Size(w / 4, h / 4)};
    cv::VideoWriter writer;
    record_size_ = cv::Size();
    for (const cv::Size& size : candidates) {
        if (size.width < 320 || size.height < 240) break;
        for (const char* codec : codecs) {
            cv::VideoWriter trial;
            const int fourcc = cv::VideoWriter::fourcc(codec[0], codec[1], codec[2], codec[3]);
            if (trial.open(video_tmp, fourcc, fps, size)) {
                writer = std::move(trial);
                record_size_ = size;
                break;
            }
        }
        if (record_size_.width > 0) break;
    }
    if (!writer.isOpened()) return;  // no codec worked; stay disarmed

    // start mic capture for this clip BEFORE frames are written so the audio
    // begins at (or just before) the start of the video
    audio_fmt_ = "s16le";
    audio_rate_ = 48000;
    audio_ch_ = 2;
    audio_ok_ = false;
    audio_tmp_path_.clear();
    audio_capture_pid_ = 0;
    if (audio_capture_) audio_capture_.reset();
    if (capture_audio_) {
        audio::sourceSpec(&audio_rate_, &audio_ch_, &audio_fmt_);
        audio_capture_ = std::make_unique<QProcess>();
        audio_capture_->setProgram("parec");
        audio_capture_->setArguments({
            "--raw",
            QString("--format=%1").arg(QString::fromStdString(audio_fmt_)),
            QString("--rate=%1").arg(audio_rate_),
            QString("--channels=%1").arg(audio_ch_),
            QString("--device=@DEFAULT_SOURCE@"),
        });
        audio_capture_->setStandardOutputFile(QString::fromStdString(audio_tmp));
        audio_capture_->start();
        if (audio_capture_->waitForStarted(2000)) {
            audio_ok_ = true;
            audio_tmp_path_ = audio_tmp;
            audio_capture_pid_ = audio_capture_->processId();
            if (audio_capture_pid_ > 0) audio::registerCapturePid(audio_capture_pid_);
        } else {
            audio_capture_.reset();
        }
    }

    video_tmp_path_ = video_tmp;
    current_file_ = filepath;
    recording_ = true;
    post_frames_remaining_ = max_post_frames_;

    // Hand the writer plus the pre-roll to the writer thread. The triggering
    // frame is the last pre_buffer_ entry and is posted separately by
    // writeFrame(); including it here duplicated it at the head of every clip.
    Job open;
    open.type = JobType::Open;
    open.writer = std::move(writer);
    open.pre.reserve(pre_buffer_.size());
    for (size_t i = 0; i < pre_buffer_.size(); ++i) {
        if (i + 1 == pre_buffer_.size()) break;  // == current frame
        const cv::Mat& f = pre_buffer_[i];
        if (record_size_.width > 0 &&
            (f.cols != record_size_.width || f.rows != record_size_.height)) {
            cv::Mat scaled;
            cv::resize(f, scaled, record_size_, 0, 0, cv::INTER_AREA);
            open.pre.push_back(std::move(scaled));
        } else {
            open.pre.push_back(f);
        }
    }
    pre_roll_seconds_ = open.pre.size() / fps;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (jobs_.size() > 900) {
            // Writer is hopelessly behind; drop queued frames rather than grow
            // without bound (each is a full-resolution copy). Close jobs are
            // kept: dropping one would lose the clip and orphan its temporaries.
            for (auto it = jobs_.begin(); it != jobs_.end();) {
                if (it->type == JobType::Write) it = jobs_.erase(it);
                else ++it;
            }
        }
        jobs_.push_back(std::move(open));
    }
    writer_open_ = true;
}

void Recorder::stopRecording() {
    if (!recording_.load()) return;

    // Stop the mic first so the raw capture stops growing while ffmpeg reads it.
    if (audio_capture_) {
        // A paused capture is SIGSTOPped; wake it so terminate/kill are handled.
        const qint64 pid = audio_capture_pid_.load();
        if (paused_.load() && pid > 0) ::kill(static_cast<pid_t>(pid), SIGCONT);
        paused_ = false;
        if (pid > 0) audio::unregisterCapturePid(pid);
        audio_capture_pid_ = 0;
        audio_capture_->terminate();
        if (!audio_capture_->waitForFinished(2000)) {
            audio_capture_->kill();
            audio_capture_->waitForFinished(1000);
        }
        audio_capture_.reset();
    }

    Job close;
    close.type = JobType::Close;
    close.video_tmp = video_tmp_path_;
    close.audio_tmp = audio_tmp_path_;
    close.final = current_file_;
    close.audio_fmt = audio::ffmpegFormat(audio_fmt_);  // ffmpeg name, not Pulse's
    close.audio_rate = audio_rate_;
    close.audio_ch = audio_ch_;
    close.has_audio = audio_ok_;
    close.pre_roll_seconds = pre_roll_seconds_;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        // Any Write jobs still queued for this clip are dropped on purpose:
        // their writer handle has already been released by the writer thread.
        while (!jobs_.empty() && jobs_.back().type == JobType::Write) jobs_.pop_back();
        jobs_.push_back(std::move(close));
    }

    writer_open_ = false;
    recording_ = false;
    paused_ = false;
    current_file_.clear();
    video_tmp_path_.clear();
    audio_tmp_path_.clear();
    audio_ok_ = false;
    post_frames_remaining_ = 0;
}

void Recorder::pause() {
    paused_ = true;
    // Freeze the audio capture with the video: a raw PCM stream has no
    // timestamps, so letting parec run through a pause would shift every later
    // sample against its frame.
    const qint64 pid = audio_capture_pid_.load();
    if (pid > 0) ::kill(static_cast<pid_t>(pid), SIGSTOP);
}

void Recorder::resume() {
    paused_ = false;
    const qint64 pid = audio_capture_pid_.load();
    if (pid > 0) ::kill(static_cast<pid_t>(pid), SIGCONT);
}

void Recorder::writeFrame(const cv::Mat& frame, bool motion_detected, double fps) {
    if (frame.empty()) return;

    // Track the real capture rate: pre/post-roll lengths and the VideoWriter
    // tag were all pinned to 15/30 fps, so a 30 fps camera produced clips that
    // played at double speed.
    if (fps > 0.5 && fps < 240.0) {
        fps_ = fps;
        max_pre_frames_ = std::max(1, static_cast<int>(pre_sec_ * fps_));
        max_post_frames_ = std::max(1, static_cast<int>(post_sec_ * fps_));
    }

    // Pre-buffer: keep a private copy (the capture ring is shared) but recycle
    // the allocations. This used to `clone()` a full-resolution frame on every
    // single frame — at 1080p that is a 6 MB alloc + memcpy 30x/second per
    // camera, i.e. hundreds of MB/s of churn for a 2-second ring.
    if (static_cast<int>(pre_buffer_.size()) >= max_pre_frames_)
        pre_buffer_.pop_front();
    // The pre-roll ring is only replayed, never analysed: cap its resolution so
    // a 3K feed doesn't memcpy ~14 MB per frame into the ring at full rate.
    pre_buffer_.emplace_back();
    if (frame.cols > 1280) {
        const double scale = 1280.0 / frame.cols;
        cv::resize(frame, pre_buffer_.back(), cv::Size(), scale, scale, cv::INTER_AREA);
    } else {
        frame.copyTo(pre_buffer_.back());
    }

    if (paused_.load()) return;

    if (motion_detected) {
        post_frames_remaining_ = max_post_frames_;
        if (!recording_.load()) startRecording(frame);
    }

    if (!recording_.load() || !writer_open_) return;

    Job write;
    write.type = JobType::Write;
    if (record_size_.width > 0 &&
        (frame.cols != record_size_.width || frame.rows != record_size_.height)) {
        cv::resize(frame, write.frame, record_size_, 0, 0, cv::INTER_AREA);
    } else {
        write.frame.create(frame.size(), frame.type());
        frame.copyTo(write.frame);
    }
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (jobs_.size() < 300) jobs_.push_back(std::move(write));
    }

    if (!motion_detected) {
        post_frames_remaining_--;
        if (post_frames_remaining_ <= 0) stopRecording();
    }
}

void Recorder::stop() {
    stopRecording();
    running_ = false;
    if (writer_thread_.joinable()) writer_thread_.join();
}

std::string Recorder::currentFile() const { return current_file_; }

}  // namespace core
