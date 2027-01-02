#include <QApplication>
#include <QFont>
#include <QIcon>
#include <QSocketNotifier>
#include <QTextStream>
#include <QTimer>

#include <opencv2/core.hpp>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <functional>
#include <memory>
#include <thread>
#include <unistd.h>

#include "core/audio.h"
#include "core/camera.h"
#include "core/v4l2_probe.h"
#include "ui/main_window.h"

namespace {

// --- graceful shutdown on SIGINT/SIGTERM/SIGHUP ---------------------------
// The handlers in core/audio.cpp _exit() straight out of the process, which
// skipped MainWindow::closeEvent entirely: the last settings change, the
// "stop all feeds" teardown and the recorder's clip muxing were all lost when
// the app was killed. Route the signals through the event loop instead so a
// Ctrl+C behaves exactly like closing the window.
int g_sig_pipe[2] = {-1, -1};

void unixSignalForwarder(int sig) {
    const unsigned char token = static_cast<unsigned char>(sig);
    const ssize_t n = ::write(g_sig_pipe[1], &token, 1);
    (void)n;
}

void installSignalShutdown(QCoreApplication& app, QWidget& window) {
    if (::pipe(g_sig_pipe) != 0) return;
    auto* notifier = new QSocketNotifier(g_sig_pipe[0], QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app,
                     [&app, &window, notifier] {
        notifier->setEnabled(false);
        unsigned char token = 0;
        if (::read(g_sig_pipe[0], &token, 1) < 0) { /* nothing to do */ }
        window.close();  // flush settings + finalize recordings
        app.quit();
    });

    struct sigaction sa {};
    sa.sa_handler = unixSignalForwarder;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
}

// `argus --list-cameras`: enumerate every V4L2 node with its capabilities,
// identity and supported formats. Useful when a camera "is not detected"
// without having to guess at v4l2-ctl invocations.
int listCameras() {
    QTextStream out(stdout);
    int capture = 0;
    out << "V4L2 capture nodes\n===================\n";
    for (int idx : core::v4l2probe::enumerateVideoNodes()) {
        core::v4l2probe::NodeInfo info;
        const std::string dev = "/dev/video" + std::to_string(idx);
        if (!core::v4l2probe::queryNode(dev, info)) {
            out << QStringLiteral("  %1  <not a V4L2 node / no permission>\n")
                       .arg(QString::fromStdString(dev));
            continue;
        }
        out << QStringLiteral("  %1  %2  %3\n")
                   .arg(QString::fromStdString(dev).rightJustified(13),
                        QString::fromStdString(info.card),
                        info.canCapture() ? QStringLiteral("[CAPTURE]")
                                          : QStringLiteral("[%1]")
                                                .arg(info.isMetadataOnly() ? QStringLiteral("metadata")
                                                                        : QStringLiteral("other")))
            << QStringLiteral("        driver=%1 bus=%2 by-path=%3\n")
                   .arg(QString::fromStdString(info.driver),
                        QString::fromStdString(info.bus_info),
                        QString::fromStdString(core::v4l2probe::byPathName(idx)));
        if (!info.canCapture()) continue;
        ++capture;
        std::string live;
        int lw = 0, lh = 0;
        core::v4l2probe::currentFormat(dev, live, lw, lh);
        out << QStringLiteral("        live: '%1' %2x%3\n")
                   .arg(QString::fromStdString(live)).arg(lw).arg(lh);
        for (const auto& f : core::v4l2probe::listFormats(dev)) {
            out << QStringLiteral("        %1%2 :")
                       .arg(QString::fromStdString(f.fourcc),
                            f.is_default ? QStringLiteral(" (current)") : QString())
                   ;
            for (const auto& s : f.sizes) out << QStringLiteral(" %1x%2").arg(s.first).arg(s.second);
            out << QStringLiteral("\n");
        }
    }
    out << QStringLiteral("\n%1 capture-capable node(s).\n").arg(capture);
    out.flush();

    // Same probe the Add-Camera dialog performs, for comparison.
    out << QStringLiteral("\nStream probe (as used by the Add-Camera dialog)\n"
                          "---------------------------------------------------\n");
    for (const auto& c : core::CameraSource::detectUsbCameras())
        out << QStringLiteral("  + %1\n").arg(QString::fromStdString(c.label));
    if (capture == 0)
        return 1;
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    // The mic must not outlive the app even if it is killed: unload loopbacks
    // and terminate any in-flight parec capture on exit / SIGTERM/SIGINT/SIGHUP.
    core::audio::installCleanupHandlers();

    if (argc > 1 && (QString::fromLocal8Bit(argv[1]) == "--list-cameras" ||
                     QString::fromLocal8Bit(argv[1]) == "--cameras")) {
        QCoreApplication app(argc, argv);  // QDir/QFile only; no GUI needed
        return listCameras();
    }

    QApplication app(argc, argv);
    app.setApplicationName("Argus");
    app.setOrganizationName("Argus");
    app.setWindowIcon(QIcon(":/icons/app.png"));
    // Detached camera windows are parentless by design, so "close the last
    // window" must not be what ends the session.
    app.setQuitOnLastWindowClosed(false);

    // Cap OpenCV's internal thread pool and FFmpeg's per-stream decoder threads.
    // With 4 cores and 3+ feeds, the default 4 decoder threads per RTSP stream
    // plus per-camera detection threads oversubscribed the CPU badly at launch
    // (3 feeds = 12 HEVC threads + 12 detection threads + shared TBB pool).
    const unsigned cores = std::thread::hardware_concurrency();
    const int n = static_cast<int>(std::max(1u, std::min(2u, cores / 4)));
    cv::setNumThreads(n);
    qputenv("OPENCV_FFMPEG_CAPTURE_OPTIONS", "threads;1");
    qInfo("OpenCV thread pool limited to %d threads; FFmpeg decoder threads=1.", n);

    QFont font("Segoe UI", 10);
    font.setStyleStrategy(QFont::PreferAntialias);
    app.setFont(font);

    ui::MainWindow window;
    window.show();
    installSignalShutdown(app, window);
    QObject::connect(&app, &QApplication::lastWindowClosed, &app,
                     [&app] { app.quit(); });

    if (app.arguments().contains("--selftest-sliders")) {
        QTimer::singleShot(2500, [&] {
            int tested = window.selftestYoloSliders();
            qInfo("SELFTEST: exercised %d YOLO sliders, no crash.", tested);
            window.close();
            app.quit();
        });
    }

    if (app.arguments().contains("--selftest-canvas")) {
        // Wait for a real feed rather than a fixed delay: the USB discovery
        // scan plus the device open takes several seconds on a multi-camera
        // host, so the old fixed 3.5 s almost always tested an empty grid.
        auto tries = std::make_shared<std::atomic<int>>(0);
        QTimer::singleShot(500, &window, [&window, &app, tries] {
            // Raw self-reference instead of a shared_ptr captured by its own
            // std::function: that cycle leaked both the closure and the counter
            // on every run.
            auto* tick = new std::function<void()>;
            *tick = [&window, &app, tries, tick] {
                const int rc = window.selftestCanvas();
                if (rc != 0 && ++*tries < 200) {  // up to ~50 s for slow hosts
                    QTimer::singleShot(250, &window, [tick] { (*tick)(); });
                    return;  // feeds still connecting
                }
                qInfo("SELFTEST-CANVAS: rc=%d", rc);
                window.close();
                app.quit();
                delete tick;
            };
            (*tick)();
        });
    }

    if (app.arguments().contains("--selftest-record")) {
        QTimer::singleShot(500, &window, [&window, &app] {
            const int rc = window.selftestRecord();
            qInfo("SELFTEST-RECORD: rc=%d", rc);
            window.close();
            app.quit();
        });
    }

    if (app.arguments().contains("--selftest-theme")) {
        QTimer::singleShot(500, &window, [&window, &app] {
            const int rc = window.selftestTheme();
            qInfo("SELFTEST-THEME: rc=%d", rc);
            window.close();
            app.quit();
        });
    }

    const int rc = app.exec();
    window.close();  // idempotent: flushes settings if quit came from elsewhere
    // Run the Pulse cleanup while Qt is still alive: the atexit fallback fires
    // after QApplication is destroyed, where QProcess is no longer safe.
    core::audio::cleanupAll();
    return rc;
}
