#include "core/audio.h"

#include <QProcess>
#include <QHash>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <mutex>
#include <unistd.h>
#include <vector>

namespace core {
namespace audio {

namespace {

// Run a pulse command; returns exit code (-1 on timeout / launch failure).
int runPulse(const QStringList& args, QString* out = nullptr, int timeout_ms = 2000) {
    QProcess p;
    p.start(QStringLiteral("pactl"), args);
    if (!p.waitForFinished(timeout_ms)) {
        p.kill();
        p.waitForFinished(500);
        return -1;
    }
    if (out) *out = QString::fromLocal8Bit(p.readAllStandardOutput());
    return p.exitCode();
}

// Registry of everything this app started in PulseAudio, so cleanup can undo
// it even when the process is killed (no destructors run in that case).
std::mutex g_reg_mutex;
std::vector<int> g_monitors;      // module-loopback ids
std::vector<long> g_capture_pids;  // live `parec` child processes
std::atomic<bool> g_cleaned{false};

void doCleanup() {
    bool expected = false;
    if (!g_cleaned.compare_exchange_strong(expected, true)) return;

    std::vector<int> monitors;
    std::vector<long> pids;
    {
        std::lock_guard<std::mutex> lk(g_reg_mutex);
        monitors = std::move(g_monitors);
        pids = std::move(g_capture_pids);
    }
    for (int mid : monitors)
        runPulse({QStringLiteral("unload-module"), QString::number(mid)});
    for (long pid : pids)
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    stopAllRemotePlayback();
}

void onExit() { doCleanup(); }

extern "C" void onTermSignal(int sig) {
    // Async-signal-safe only: doCleanup() locks a mutex, allocates and starts
    // QProcess children, any of which can deadlock or corrupt the heap if the
    // signal interrupted it. Restore the default action and re-raise instead;
    // the Qt handler in main() covers shutdown once the event loop exists.
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

// Cached once per process. This spawns a `pactl info` child (up to 2 s), and it
// is queried from every CameraWidget constructor plus MainWindow startup — so
// with N cameras it used to freeze the GUI for up to 2*N seconds.
bool probeCaptureAvailable() {
    QString out;
    // PulseAudio (or a PipeWire-compatible server) must answer and expose a
    // default source. No "default" source => nothing to capture => hide mic UI.
    if (runPulse({QStringLiteral("info")}, &out) != 0) return false;
    for (const QString& line : out.split('\n')) {
        if (line.startsWith(QStringLiteral("Default Source:"))) {
            const QString src = line.section(':', 1).trimmed();
            if (!src.isEmpty() && src != QLatin1String("auto_null"))
                return true;
        }
    }
    return false;
}

}  // namespace

bool captureAvailable() {
    static const bool ok = probeCaptureAvailable();
    return ok;
}

std::string defaultSourceName() {
    QProcess p;
    p.start(QStringLiteral("pactl"), {QStringLiteral("get-default-source")});
    if (!p.waitForFinished(2000)) return "";
    const QString name = QString::fromLocal8Bit(p.readAllStandardOutput()).trimmed();
    if (name.isEmpty() || name == QLatin1String("auto_null")) return "";
    return name.toStdString();
}

void sourceSpec(int* rate, int* channels, std::string* fmt) {
    *rate = 48000;
    *channels = 2;
    *fmt = "s16le";

    QString out;
    if (runPulse({QStringLiteral("list"), QStringLiteral("sources")}, &out, 3000) != 0)
        return;

    const std::string def = defaultSourceName();
    if (def.empty()) return;

    // Find the "Sample Specification: fmt Nch RATEHz" of the default source.
    bool in_block = false;
    for (const QString& line : out.split('\n')) {
        const QString t = line.trimmed();
        if (t.startsWith(QLatin1String("Name: "))) {
            in_block = (t.mid(6).trimmed().toStdString() == def);
            continue;
        }
        if (!in_block) continue;
        if (t.startsWith(QLatin1String("Sample Specification: "))) {
            const QStringList tok = t.mid(22).trimmed().split(' ');
            if (tok.size() < 3) return;
            if (tok[0] == QLatin1String("s16le") ||
                tok[0] == QLatin1String("s24le") ||
                tok[0] == QLatin1String("s32le") ||
                tok[0] == QLatin1String("s24-32le") ||
                tok[0] == QLatin1String("float32le") ||
                tok[0] == QLatin1String("u8") ||
                tok[0] == QLatin1String("s8")) {
                *fmt = tok[0].toStdString();
            }
            bool ch_ok = false, rate_ok = false;
            const int ch = tok[1].chopped(2).toInt(&ch_ok);   // "2ch"
            const int rt = tok[2].chopped(2).toInt(&rate_ok); // "48000Hz"
            if (ch_ok && ch >= 1 && ch <= 8) *channels = ch;
            if (rate_ok && rt >= 8000 && rt <= 192000) *rate = rt;
            return;
        }
    }
}

int startMonitor() {
    // A module-loopback carries the live mic straight to the default sink.
    QString out;
    const int rc = runPulse({QStringLiteral("load-module"),
                             QStringLiteral("module-loopback"),
                             QStringLiteral("latency_msec=30")}, &out);
    if (rc != 0) return -1;
    bool ok = false;
    const int module_id = out.trimmed().toInt(&ok);
    if (!ok || module_id <= 0) return -1;
    {
        std::lock_guard<std::mutex> lk(g_reg_mutex);
        g_monitors.push_back(module_id);
    }
    return module_id;
}

bool stopMonitor(int module_id) {
    if (module_id <= 0) return false;
    const bool ok = runPulse({QStringLiteral("unload-module"),
                              QString::number(module_id)}) == 0;
    std::lock_guard<std::mutex> lk(g_reg_mutex);
    // Keep a failed unload registered so exit cleanup can retry; erasing it
    // here leaked the loopback module for good.
    if (ok)
        g_monitors.erase(std::remove(g_monitors.begin(), g_monitors.end(), module_id),
                         g_monitors.end());
    return ok;
}

void registerCapturePid(long pid) {
    if (pid <= 0) return;
    std::lock_guard<std::mutex> lk(g_reg_mutex);
    g_capture_pids.push_back(pid);
}

void unregisterCapturePid(long pid) {
    std::lock_guard<std::mutex> lk(g_reg_mutex);
    g_capture_pids.erase(std::remove(g_capture_pids.begin(), g_capture_pids.end(), pid),
                         g_capture_pids.end());
}

void cleanupAll() { doCleanup(); }

// PulseAudio sample formats are not ffmpeg demuxer names: parec may report
// float32le or s24-32le while ffmpeg only knows f32le/s32le. Using the Pulse
// name for `-f` made the mux fail silently (video-only clips).
std::string ffmpegFormat(const std::string& pulse_format) {
    if (pulse_format == "float32le") return "f32le";
    if (pulse_format == "s24-32le") return "s32le";
    if (pulse_format == "float32be") return "f32be";
    return pulse_format;
}

void installCleanupHandlers() {
    std::atexit(&onExit);
    struct sigaction sa{};
    sa.sa_handler = &onTermSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
}

bool setSourceVolume(int percent) {
    const int v = std::clamp(percent, 0, 150);  // allow >100 for loud sources
    return runPulse({QStringLiteral("set-source-volume"),
                     QStringLiteral("@DEFAULT_SOURCE@"),
                     QStringLiteral("%1%").arg(v)}) == 0;
}

bool setSourceMute(bool mute) {
    return runPulse({QStringLiteral("set-source-mute"),
                     QStringLiteral("@DEFAULT_SOURCE@"),
                     mute ? QStringLiteral("1") : QStringLiteral("0")}) == 0;
}

// ---- remote audio playback (camera stream -> speakers) ---------------------
// Argus reads video through OpenCV, which never carries audio, so camera sound
// needs its own path: a small ffmpeg child per source that demuxes the stream,
// decodes only the audio track and writes PCM to the default Pulse sink.

namespace {
QHash<QString, QProcess*> g_remote;
}

bool startRemotePlayback(const std::string& url) {
    const QString key = QString::fromStdString(url);
    if (key.isEmpty()) return false;
    if (g_remote.contains(key)) return true;

    auto* proc = new QProcess;
    proc->setProgram(QStringLiteral("ffmpeg"));
    proc->setArguments({
        QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"),
        QStringLiteral("-rtsp_transport"), QStringLiteral("tcp"),
        QStringLiteral("-i"), key,
        QStringLiteral("-vn"),
        QStringLiteral("-ac"), QStringLiteral("1"),
        QStringLiteral("-ar"), QStringLiteral("48000"),
        QStringLiteral("-f"), QStringLiteral("pulse"),
        QStringLiteral("default"),
    });
    QObject::connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                     [key](int, QProcess::ExitStatus) {
                         if (QProcess* p = g_remote.take(key)) p->deleteLater();
                     });
    g_remote.insert(key, proc);
    proc->start();
    if (!proc->waitForStarted(3000)) {
        g_remote.remove(key);
        delete proc;
        return false;
    }
    return true;
}

void stopRemotePlayback(const std::string& url) {
    if (QProcess* proc = g_remote.take(QString::fromStdString(url))) {
        proc->terminate();
        if (!proc->waitForFinished(1500)) {
            proc->kill();
            proc->waitForFinished(500);
        }
        delete proc;
    }
}

bool remotePlaybackActive(const std::string& url) {
    return g_remote.contains(QString::fromStdString(url));
}

void stopAllRemotePlayback() {
    const auto procs = g_remote;
    g_remote.clear();
    for (QProcess* proc : procs) {
        proc->terminate();
        if (!proc->waitForFinished(800)) {
            proc->kill();
            proc->waitForFinished(300);
        }
        delete proc;
    }
}

}  // namespace audio
}  // namespace core