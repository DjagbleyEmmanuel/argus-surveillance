#include "core/audio.h"

#include <QProcess>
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
}

void onExit() { doCleanup(); }

extern "C" void onTermSignal(int sig) {
    // Best-effort in a signal context: best we can do without destructors is
    // tear down what we started before leaving for good.
    doCleanup();
    _exit(128 + sig);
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

}  // namespace audio
}  // namespace core