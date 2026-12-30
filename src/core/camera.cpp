#include "core/camera.h"
#include "core/v4l2_ctl.h"
#include "core/v4l2_probe.h"

#include <QFileInfo>
#include <QDir>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>

#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <thread>

namespace core {

using namespace std::chrono_literals;

namespace {

// Network connect / per-frame read budget. OpenCV's own defaults for FFmpeg
// are effectively unbounded, which lets one dead RTSP URL wedge a capture
// thread (and its CPU) forever with no chance of the reconnect path running.
constexpr int kNetworkOpenTimeoutMs = 5000;
constexpr int kNetworkReadTimeoutMs = 3000;

// v4l2-ctl presence, resolved once. Camera discovery must degrade gracefully
// when v4l-utils is not installed instead of reporting "no cameras at all".
bool haveV4l2Ctl() {
    static const bool ok = !QStandardPaths::findExecutable(QStringLiteral("v4l2-ctl")).isEmpty();
    return ok;
}

// Run a v4l2-ctl child, draining both pipes while we wait. waitForFinished()
// alone can deadlock when the child fills the stdout buffer before exiting,
// which turns a slow probe into a bogus "no camera".
int runV4l2Ctl(const QStringList& args, int timeout_ms, QString* out = nullptr) {
    QProcess p;
    p.setProcessChannelMode(QProcess::SeparateChannels);
    p.start(QStringLiteral("v4l2-ctl"), args);
    // Every exit path must reap the child: destroying a QProcess with a live
    // child prints "QProcess: Destroyed while process is still running".
    auto reap = [&p] {
        if (p.state() != QProcess::NotRunning) {
            p.kill();
            p.waitForFinished(500);
        }
    };
    if (!p.waitForStarted(timeout_ms)) {
        reap();
        return -1;
    }
    if (!p.waitForFinished(timeout_ms)) {
        reap();
        return -1;
    }
    // Read the output ONCE, after the child finished: the old code drained
    // stdout before this and then read again into `out`, so `out` was always
    // empty and every v4l2-ctl parsing fallback was dead code.
    const QByteArray so = p.readAllStandardOutput();
    p.readAllStandardError();
    if (out) *out = QString::fromLocal8Bit(so);
    return p.exitCode();
}

// Open the device handle with timeouts already in place (they are only
// honoured if set before open()). Shared by open() and reconnect() so both
// paths behave identically — including network sources, where OpenCV's own
// defaults can block for minutes on a dead RTSP node.
bool openHandle(cv::VideoCapture& cap, CameraType type, const std::string& url) {
    if (type == CameraType::USB) {
        const int idx = std::stoi(url);
        cap.set(cv::CAP_PROP_OPEN_TIMEOUT_MSEC, 2500);
        cap.set(cv::CAP_PROP_READ_TIMEOUT_MSEC, 2500);
        cap.open(idx, cv::CAP_V4L2);
        return cap.isOpened();
    }
    // RTSP / HTTP: bound both the connect and the per-frame read so a dead or
    // hung node drops to the reconnect path instead of pinning a CPU core.
    cap.set(cv::CAP_PROP_OPEN_TIMEOUT_MSEC, kNetworkOpenTimeoutMs);
    cap.set(cv::CAP_PROP_READ_TIMEOUT_MSEC, kNetworkReadTimeoutMs);
    cap.open(url, cv::CAP_FFMPEG);
    if (cap.isOpened()) return true;
    cap.open(url);  // fall back to the build default for exotic URL schemes
    return cap.isOpened();
}

}  // namespace

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

static std::string fourccOf(const std::string& label) {
    for (const auto& [lbl, code] : PixelFormats()) {
        if (lbl == label) return code;
    }
    return "";
}

static std::string labelForFourcc(const std::string& code) {
    for (const auto& [label, c] : PixelFormats()) {
        if (c == code) return label;
    }
    return code;
}

static std::string fourccString(int fourcc) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i)
        s[i] = static_cast<char>((fourcc >> (8 * i)) & 0xFF);
    return s;
}

static std::optional<CameraType> typeOf(const std::string& url) {
    if (url.rfind("rtsp://", 0) == 0 || url.rfind("rtsps://", 0) == 0)
        return CameraType::RTSP;
    if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0)
        return CameraType::HTTP;
    try {
        (void)std::stoi(url);
        return CameraType::USB;
    } catch (...) {
        return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// CameraSource
// ---------------------------------------------------------------------------

CameraSource::CameraSource(std::string name, CameraType type, std::string url,
                           std::string camera_id, std::string pixel_format)
    : name_(std::move(name)),
      type_(type),
      source_url_(std::move(url)),
      camera_id_(camera_id.empty() ? "cam_" + std::to_string(reinterpret_cast<uintptr_t>(this))
                                   : std::move(camera_id)),
      pixel_format_(std::move(pixel_format)) {}

CameraSource::~CameraSource() { stop(); }

std::optional<CameraType> CameraSource::detectType(const std::string& source_url) {
    return typeOf(source_url);
}

bool CameraSource::open() {
    status_ = CameraStatus::CONNECTING;
    last_error_.clear();
    std::lock_guard<std::mutex> lock(cap_mutex_);
    try {
        auto cap = std::make_unique<cv::VideoCapture>();

        if (type_ == CameraType::USB) {
            // Stable identity BEFORE opening, so restore can find the device.
            const UsbIdentity ident = getUsbIdentity(std::stoi(source_url_));
            usb_sys_name_ = ident.sys_name;
            usb_bus_path_ = ident.bus_path;

            // Bounded pre-flight. OpenCV's V4L2 read timeout is not honoured on
            // every driver, so a wedged node could block this open for tens of
            // seconds (and the app's close joins this thread). One poll with a
            // hard timeout gives a fast, explicable failure instead.
            std::string why;
            if (!v4l2probe::probeStream(devicePath(), 2000, why)) {
                last_error_ = "stream test failed: " + why;
                status_ = CameraStatus::ERROR;
                return false;
            }
        }

        if (!openHandle(*cap, type_, source_url_)) {
            last_error_ = "the device could not be opened (busy, missing or permission denied)";
            status_ = CameraStatus::ERROR;
            return false;  // cap stays local; no half-open handle is published
        }
        cap_ = std::move(cap);

        applyPixelFormat();

        cv::Mat frame;
        if (!cap_->read(frame) || frame.empty()) {
            cap_.reset();
            last_error_ = "the device opened but delivered no frame (driver or hardware error)";
            status_ = CameraStatus::ERROR;
            return false;
        }

        int w = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_WIDTH));
        int h = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_HEIGHT));
        {
            std::lock_guard<std::mutex> meta(meta_mutex_);
            resolution_ = (w > 0 && h > 0) ? std::make_pair(w, h)
                                          : std::make_pair(frame.cols, frame.rows);
        }
        status_ = CameraStatus::ONLINE;
        last_frame_time_ =
            std::chrono::duration<double>(std::chrono::steady_clock::now()
                                              .time_since_epoch()).count();
        // Probe night-control capability + re-apply saved pref on startup /
        // every reconnect (covers both open() and reconnect()).
        if (type_ == CameraType::USB) refreshDynamicFramerate(true);
        return true;
    } catch (const std::exception& e) {
        cap_.reset();
        last_error_ = e.what();
        status_ = CameraStatus::ERROR;
        return false;
    }
}

bool CameraSource::reconnect() {
    // Re-open without the double-lock (open() takes cap_mutex_).
    try {
        std::unique_lock<std::mutex> lock(cap_mutex_);
        auto cap = std::make_unique<cv::VideoCapture>();
        if (!openHandle(*cap, type_, source_url_)) {
            cap_.reset();
            return false;
        }
        // Swap only after a successful open so the capture loop never observes
        // a null handle mid-flight.
        cap_ = std::move(cap);
        // Re-apply the requested capture format (FOURCC) on reconnect.
        // Without this, a live format change reopens the device at its
        // default format and only takes effect after an app restart.
        applyPixelFormat();
        status_ = CameraStatus::ONLINE;
        if (type_ == CameraType::USB) refreshDynamicFramerate(true);
        return true;
    } catch (...) {
        std::lock_guard<std::mutex> lock(cap_mutex_);
        cap_.reset();
        return false;
    }
}

void CameraSource::applyPixelFormat() {
    // Assumes cap_mutex_ is held and cap_ is a freshly opened device.
    if (type_ != CameraType::USB) return;
    std::string current;
    {
        std::lock_guard<std::mutex> meta(meta_mutex_);
        current = pixel_format_;
    }
    if (current.empty()) return;
    const std::string code = fourccOf(current);
    if (code.size() != 4) return;
    const int want = cv::VideoWriter::fourcc(code[0], code[1], code[2], code[3]);
    cap_->set(cv::CAP_PROP_FOURCC, want);
    // The device may reject the format and fall back to its default. Reconcile
    // so internal state and the UI reflect what is actually streaming.
    const int actual = static_cast<int>(cap_->get(cv::CAP_PROP_FOURCC));
    if (actual != want) {
        const std::string actual_code = fourccString(actual);
        if (!actual_code.empty() && actual_code != code) {
            std::lock_guard<std::mutex> meta(meta_mutex_);
            pixel_format_ = labelForFourcc(actual_code);
        }
    }
}

void CameraSource::captureLoop() {
    int fail_count = 0;
    auto last_wall = std::chrono::steady_clock::now();
    int frames = 0;

    while (running_ && !stop_event_) {
        // Apply any queued resolution/fps changes, and honor a pending
        // pixel-format change (which reopens the device). Runs here on the
        // capture thread so the GUI never blocks on V4L2 renegotiation.
        applyPending();

        // Night-control capability probe, requested by the GUI timer. Runs
        // here because v4l2-ctl is a blocking child process.
        if (edf_probe_requested_.exchange(false)) refreshDynamicFramerate(false);

        bool is_opened = false;
        {
            std::lock_guard<std::mutex> lock(cap_mutex_);
            is_opened = cap_ && cap_->isOpened();
        }

        if (!is_opened) {
            status_ = CameraStatus::OFFLINE;
            if (stop_event_.load()) break;
            // reconnect backoff
            for (int i = 0; i < static_cast<int>(reconnect_delay_ * 10) && running_ && !stop_event_; ++i)
                std::this_thread::sleep_for(100ms);
            if (reconnect())
                reconnect_delay_ = 2.0;
            else  // a permanently dead source must not retry every 2 s forever
                reconnect_delay_ = std::min(reconnect_delay_ * 1.5, 30.0);
            fail_count = 0;
            continue;
        }

        cv::Mat frame;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(cap_mutex_);
            if (cap_ && cap_->isOpened()) {
                try {
                    ok = cap_->read(frame);
                } catch (...) {
                    ok = false;
                }
            }
        }

        if (!ok || frame.empty()) {
            fail_count++;
            if (fail_count > 5) {
                status_ = CameraStatus::OFFLINE;
                reconnect_delay_ = std::min(reconnect_delay_ * 1.5, 30.0);
                for (int i = 0; i < static_cast<int>(reconnect_delay_ * 10) && running_ && !stop_event_; ++i)
                    std::this_thread::sleep_for(100ms);
                if (reconnect()) reconnect_delay_ = 2.0;
                fail_count = 0;
            } else {
                std::this_thread::sleep_for(10ms);
            }
            continue;
        }

        fail_count = 0;
        reconnect_delay_ = 2.0;
        frame_count_++;
        frames++;

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - last_wall).count() >= 1.5) {
            fps_ = frames / std::chrono::duration<double>(now - last_wall).count();
            frames = 0;
            last_wall = now;
        }

        last_frame_time_ = std::chrono::duration<double>(now.time_since_epoch()).count();
        status_ = CameraStatus::ONLINE;

        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (frame_queue_.size() >= 2) {
                frame_queue_.pop_front();
                frame_drops_++;  // bounded drop-oldest: consumer is behind
            }
            frame_queue_.push_back(frame);
        }
        queue_cv_.notify_all();
    }
}

void CameraSource::start() {
    std::lock_guard<std::mutex> lock(cap_mutex_);
    if (running_) return;
    running_ = true;
    stop_event_ = false;
    thread_ = std::thread(&CameraSource::captureLoop, this);
}

void CameraSource::stop() {
    running_ = false;
    stop_event_ = true;
    queue_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    {
        std::lock_guard<std::mutex> lock(cap_mutex_);
        if (cap_) {
            cap_->release();
            cap_.reset();
        }
        status_ = CameraStatus::OFFLINE;
    }
}

bool CameraSource::readLatest(cv::Mat& out) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (frame_queue_.empty()) return false;
    out = frame_queue_.back();
    frame_queue_.clear();
    return !out.empty();
}

bool CameraSource::setResolution(int width, int height) {
    std::lock_guard<std::mutex> lock(cap_mutex_);
    if (!cap_ || !cap_->isOpened()) return false;
    cap_->set(cv::CAP_PROP_FRAME_WIDTH, width);
    cap_->set(cv::CAP_PROP_FRAME_HEIGHT, height);
    std::this_thread::sleep_for(50ms);
    int rw = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_WIDTH));
    int rh = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_HEIGHT));
    if (rw > 0 && rh > 0) {
        std::lock_guard<std::mutex> meta(meta_mutex_);
        resolution_ = {rw, rh};
        return true;
    }
    return false;
}

bool CameraSource::setFps(double fps) {
    std::lock_guard<std::mutex> lock(cap_mutex_);
    if (!cap_ || !cap_->isOpened()) return false;
    cap_->set(cv::CAP_PROP_FPS, fps);
    return true;
}

bool CameraSource::setPixelFormat(const std::string& pixel_format) {
    std::lock_guard<std::mutex> lock(cap_mutex_);
    {
        std::lock_guard<std::mutex> meta(meta_mutex_);
        pixel_format_ = pixel_format;
    }
    if (!cap_ || !cap_->isOpened()) return true;  // applied on next open
    std::string code = fourccOf(pixel_format);
    if (code.size() != 4) return true;
    return cap_->set(cv::CAP_PROP_FOURCC, cv::VideoWriter::fourcc(code[0], code[1], code[2], code[3]));
}

void CameraSource::setResolutionAsync(int width, int height) {
    std::lock_guard<std::mutex> lk(cmd_mutex_);
    cmd_queue_.push([this, width, height] {
        cap_->set(cv::CAP_PROP_FRAME_WIDTH, width);
        cap_->set(cv::CAP_PROP_FRAME_HEIGHT, height);
        std::this_thread::sleep_for(50ms);
        int rw = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_WIDTH));
        int rh = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_HEIGHT));
        if (rw > 0 && rh > 0) {
            std::lock_guard<std::mutex> meta(meta_mutex_);
            resolution_ = {rw, rh};
        }
    });
}

void CameraSource::setFpsAsync(double fps) {
    std::lock_guard<std::mutex> lk(cmd_mutex_);
    cmd_queue_.push([this, fps] {
        cap_->set(cv::CAP_PROP_FPS, fps);
    });
}

void CameraSource::requestPixelFormat(const std::string& pixel_format) {
    {
        std::lock_guard<std::mutex> meta(meta_mutex_);
        pixel_format_ = pixel_format;
    }
    {
        std::lock_guard<std::mutex> lk(cmd_mutex_);
        need_reopen_ = true;  // honored by captureLoop() -> reconnect()
    }
}

void CameraSource::applyPending() {
    // Pixel-format change requires a full device reopen (FOURCC can't be
    // changed on a live V4L2 handle). Do it here on the capture thread, with
    // no locks held, so the GUI never blocks.
    bool do_reopen = false;
    {
        std::lock_guard<std::mutex> lk(cmd_mutex_);
        if (need_reopen_) {
            do_reopen = true;
            need_reopen_ = false;
        }
    }
    if (do_reopen) {
        reconnect();  // reopens cap_ (and re-applies the new pixel_format_)
    }

    // Drain queued resolution/fps changes (executed under cap_mutex_).
    std::queue<std::function<void()>> q;
    {
        std::lock_guard<std::mutex> lk(cmd_mutex_);
        std::swap(q, cmd_queue_);
    }
    while (!q.empty()) {
        std::lock_guard<std::mutex> lk(cap_mutex_);
        auto cmd = std::move(q.front());
        q.pop();
        // A reopen may have failed and left no handle behind.
        if (cap_ && cap_->isOpened()) cmd();
    }
}

// ---------------------------------------------------------------------------
// exposure_dynamic_framerate (per-camera night frame-rate control)
// ---------------------------------------------------------------------------
std::string CameraSource::devicePath() const {
    if (type_ != CameraType::USB) return "";
    try {
        return "/dev/video" + std::to_string(std::stoi(source_url_));
    } catch (...) {
        return "";
    }
}

void CameraSource::refreshDynamicFramerate(bool apply_pref) {
    // Native VIDIOC_QUERYCTRL/G_CTRL/S_CTRL ioctls (see v4l2_ctl.cpp): a few
    // microseconds, so no subprocess, no capture-thread stall and no backoff.
    // The result is published only at the end: writing "unsupported" first made
    // the GUI hide the DR button between a probe request and its completion.
    const std::string dev = devicePath();
    if (dev.empty() || !v4l2ctl::controlSupported(dev, v4l2ctl::kExposureDynamicFramerate)) {
        edf_supported_ = false;
        edf_value_ = -1;
        return;
    }
    int value = -1;
    if (auto val = v4l2ctl::getControl(dev, v4l2ctl::kExposureDynamicFramerate))
        value = *val;
    if (apply_pref && edf_pref_.load() >= 0) {
        const int want = edf_pref_.load();
        if (value != want &&
            v4l2ctl::setControl(dev, v4l2ctl::kExposureDynamicFramerate, want) == 0) {
            value = want;
        }
    }
    edf_value_ = value;
    edf_supported_ = true;
}

int CameraSource::setDynamicFramerate(int value) {
    const std::string dev = devicePath();
    if (dev.empty()) return -1;
    const int rc = v4l2ctl::setControl(dev, v4l2ctl::kExposureDynamicFramerate, value);
    if (rc == 0) {
        edf_value_ = value;
        edf_pref_ = value;
    }
    return rc;
}

bool CameraSource::isOnline() const {
    if (status_ != CameraStatus::ONLINE) return false;
    double now = std::chrono::duration<double>(
                     std::chrono::steady_clock::now().time_since_epoch()).count();
    return (now - last_frame_time_.load()) < 5.0;
}

std::pair<int, int> CameraSource::resolution() const {
    std::lock_guard<std::mutex> lock(meta_mutex_);
    return resolution_;
}

std::string CameraSource::pixelFormat() const {
    std::lock_guard<std::mutex> lock(meta_mutex_);
    return pixel_format_;
}

double CameraSource::uptime() const {
    if (!isOnline()) return 0.0;
    double now = std::chrono::duration<double>(
                     std::chrono::steady_clock::now().time_since_epoch()).count();
    return now - last_frame_time_.load();
}

std::string CameraSource::statusString() const {
    switch (status_) {
        case CameraStatus::UNKNOWN:   return "unknown";
        case CameraStatus::CONNECTING:return "connecting";
        case CameraStatus::ONLINE:    return "online";
        case CameraStatus::OFFLINE:   return "offline";
        case CameraStatus::ERROR:     return "error";
    }
    return "unknown";
}

std::vector<std::pair<int, int>> CameraSource::enumerateResolutions() const {
    // Offer what the device actually supports for its live format, not a
    // hardcoded guess list that silently asks for sizes the camera rejects.
    if (type_ == CameraType::USB) {
        std::vector<std::pair<int, int>> sizes;
        try {
            const std::string dev = "/dev/video" + std::to_string(std::stoi(source_url_));
            std::string live;
            int lw = 0, lh = 0;
            const bool have_live = v4l2probe::currentFormat(dev, live, lw, lh);
            for (const auto& f : v4l2probe::listFormats(dev)) {
                if (have_live && !f.fourcc.empty() && f.fourcc != live) continue;
                sizes = f.sizes;
                break;
            }
        } catch (...) {}
        if (!sizes.empty()) {
            const auto cur = resolution();
            if (cur.first > 0 && cur.second > 0) {
                auto it = std::find(sizes.begin(), sizes.end(), cur);
                if (it != sizes.end()) sizes.erase(it);
                sizes.insert(sizes.begin(), cur);
            }
            return sizes;
        }
    }

    // Non-USB source (or the node refused to enumerate): keep the portable
    // candidate list, current resolution first.
    std::vector<std::pair<int, int>> sizes = {
        {160, 120}, {320, 240}, {640, 480}, {800, 600},
        {1024, 768}, {1280, 720}, {1280, 1024}, {1920, 1080}};
    auto cur = resolution();
    if (cur.first > 0 && cur.second > 0) {
        auto it = std::find(sizes.begin(), sizes.end(), cur);
        if (it != sizes.end()) sizes.erase(it);
        sizes.insert(sizes.begin(), cur);
    }
    return sizes;
}

std::vector<CameraFormat> CameraSource::enumerateFormats(int index) {
    std::vector<CameraFormat> result;
    const std::string dev = "/dev/video" + std::to_string(index);

    // Native ioctl walk: exact, ~50 us, and no dependency on v4l-utils (which
    // used to cost up to 8 s of GUI freeze on this path).
    std::vector<CameraFormat> formats;
    const auto probed = v4l2probe::listFormats(dev);
    if (!probed.empty()) {
        std::vector<std::pair<int, int>> default_sizes;
        for (const auto& f : probed) {
            formats.push_back({labelForFourcc(f.fourcc), f.fourcc, f.sizes});
            if (f.is_default && !f.sizes.empty()) default_sizes = f.sizes;
        }
        if (default_sizes.empty() && !formats.empty()) default_sizes = formats.front().sizes;
        result.push_back({"Auto (Default)", "", std::move(default_sizes)});
        result.insert(result.end(), formats.begin(), formats.end());
        return result;
    }

    // Fallback for exotic nodes: parse v4l2-ctl if it happens to be installed.
    if (!haveV4l2Ctl()) return result;
    QString out;
    if (runV4l2Ctl({QStringLiteral("-d"), QString::fromStdString(dev),
                    QStringLiteral("--list-formats-ext")}, 8000, &out) != 0)
        return result;

    static const QRegularExpression re(R"(\[\d+\]:\s*'([A-Za-z0-9]+)'\s*\()");
    static const QRegularExpression re2(R"((\d+)x(\d+))");
    for (const QString& line : out.split('\n')) {
        const QString s = line.trimmed();
        const auto m = re.match(s);
        if (m.hasMatch()) {
            const std::string code = m.captured(1).toStdString();
            formats.push_back({labelForFourcc(code), code, {}});
        } else if (s.startsWith(QLatin1String("Size: Discrete")) && !formats.empty()) {
            const auto m2 = re2.match(s);
            if (m2.hasMatch())
                formats.back().sizes.push_back(
                    {m2.captured(1).toInt(), m2.captured(2).toInt()});
        }
    }
    if (formats.empty()) return result;

    // The device default format, so "Auto (Default)" shows valid sizes.
    std::string default_fourcc;
    QString go;
    if (runV4l2Ctl({QStringLiteral("-d"), QString::fromStdString(dev),
                    QStringLiteral("--get-fmt-video")}, 5000, &go) == 0) {
        static const QRegularExpression re3(R"(Pixel Format\s*:\s*'([A-Za-z0-9]+)')");
        const auto m3 = re3.match(go);
        if (m3.hasMatch()) default_fourcc = m3.captured(1).toStdString();
    }
    std::vector<std::pair<int, int>> default_sizes;
    for (const auto& f : formats)
        if (f.fourcc == default_fourcc) { default_sizes = f.sizes; break; }
    if (default_sizes.empty()) default_sizes = formats.front().sizes;

    result.push_back({"Auto (Default)", "", std::move(default_sizes)});
    result.insert(result.end(), formats.begin(), formats.end());
    return result;
}

std::vector<CameraFormat> CameraSource::enumerateFormats() const {
    if (type_ != CameraType::USB) return {};
    try {
        return enumerateFormats(std::stoi(source_url_));
    } catch (...) {
        return {};
    }
}

// ---------------------------------------------------------------------------
// static discovery
// ---------------------------------------------------------------------------

std::vector<int> CameraSource::usbCaptureIndices() {
    // sysfs walk + one QUERYCAP per node. No subprocess, no name heuristics:
    // `device_caps & V4L2_CAP_VIDEO_CAPTURE` is the authoritative answer, so
    // companion metadata/IR nodes of a UVC device are never offered as cameras
    // (the previous "does the card name contain 'ir'/'metadata'" test hid real
    // cameras whose names merely contained those letters).
    std::vector<int> nodes = v4l2probe::captureNodes();
    if (!nodes.empty()) return nodes;

    // No /sys/class/video4linux (containers, unusual kernels): fall back to a
    // scan of the device nodes we can actually open.
    for (int idx : v4l2probe::enumerateVideoNodes()) {
        v4l2probe::NodeInfo info;
        if (v4l2probe::queryNode("/dev/video" + std::to_string(idx), info) &&
            info.canCapture())
            nodes.push_back(idx);
    }
    std::sort(nodes.begin(), nodes.end());
    return nodes;
}

UsbIdentity CameraSource::getUsbIdentity(int idx) {
    UsbIdentity info;
    info.index = idx;
    info.sys_name = v4l2probe::sysName(idx);
    info.bus_path = v4l2probe::byPathName(idx);
    return info;
}

int CameraSource::resolveUsbIndex(const std::string& bus_path,
                                  const std::string& sys_name, int fallback) {
    // Bus path first: it is the only identity that is stable across reboots
    // when two identical cameras are plugged in.
    const int by_bus = v4l2probe::resolveByPath(bus_path);
    if (by_bus >= 0) return by_bus;

    if (!sys_name.empty()) {
        // Fall back to the card name. Prefer an exact match; if several nodes
        // share it, take the first capture node so a restore still works.
        for (int idx : usbCaptureIndices()) {
            if (getUsbIdentity(idx).sys_name == sys_name) return idx;
        }
    }
    return fallback;
}

std::vector<UsbCamera> CameraSource::detectUsbCameras() {
    // Sequential, bounded, native stream probe (poll with a hard timeout).
    // MUST stay sequential: streaming several USB cameras at once can wedge the
    // controller. A failed probe is only a hint - the node is still a camera
    // (busy, wedged or flaky devices may work after a replug) - so every
    // capture node is listed with an annotation instead of being hidden.
    std::vector<UsbCamera> result;
    for (int idx : usbCaptureIndices()) {
        std::string why;
        const bool ok =
            v4l2probe::probeStream("/dev/video" + std::to_string(idx), 1200, why);
        QString note;
        if (!ok) {
            const QString w = QString::fromStdString(why).toLower();
            if (w.contains(QStringLiteral("in use")))
                note = QStringLiteral(" [in use]");
            else if (w.contains(QStringLiteral("permission")))
                note = QStringLiteral(" [no permission]");
            else if (w.contains(QStringLiteral("no frame")))
                note = QStringLiteral(" [no signal]");
            else
                note = QStringLiteral(" [%1]").arg(QString::fromStdString(why));
        }

        const UsbIdentity ident = getUsbIdentity(idx);
        std::string name = ident.sys_name.empty() ? "USB Camera " + std::to_string(idx)
                                                  : ident.sys_name;
        result.push_back({idx, name + note.toStdString() + " (video" +
                                   std::to_string(idx) + ")"});
    }
    return result;
}

}  // namespace core
