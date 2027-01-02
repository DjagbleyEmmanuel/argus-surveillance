#include "ui/camera_widget.h"

#include <QDateTime>
#include <QDir>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QFontMetrics>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSignalBlocker>
#include <QSlider>
#include <QTimer>
#include <QToolTip>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <functional>

#include "core/audio.h"
#include "core/detector.h"
#include "ui/gamepad.h"
#include "ui/ptz_pad.h"
#include "ui/device_controls_dialog.h"

namespace ui {

namespace {

// The camera whose PTZ pad is open: the gamepad moves this one.
CameraWidget* g_ptz_active = nullptr;

// Rounded-header helper for the camera card top bar (keeps the paint area for
// the video canvas below it, matching the Python header widget).
QString toolButtonStyle(const QString& color, const QString& hover) {
    return QString(
        "QPushButton { background: rgba(30,41,59,0.7); border: 1px solid rgba(255,255,255,0.08);"
        "border-radius: 6px; color: %1; font-size: 10px; font-weight: 700; padding: 2px 4px; }"
        "QPushButton:hover { background: rgba(51,65,85,0.9); border-color: %1; color: %2; }"
        "QPushButton:pressed { background: rgba(15,23,42,0.9); }"
        "QPushButton:checked { background: rgba(56,189,248,0.25); border-color: #38bdf8; color: #ffffff; }")
        .arg(color, hover);
}

// go2rtc API base + stream name from a camera's RTSP URL:
// rtsp://127.0.0.1:8554/camera1_lens2 -> http://127.0.0.1:1984 + camera1_lens2
bool parseGo2rtcUrl(const std::string& raw, QString* base, QString* src) {
    const QUrl u(QString::fromStdString(raw));
    if (!u.isValid() || u.scheme() != QLatin1String("rtsp")) return false;
    const QString path = u.path();
    const QString name = path.startsWith('/') ? path.mid(1) : path;
    if (name.isEmpty() || u.host().isEmpty()) return false;
    *src = name;
    *base = QStringLiteral("http://%1:1984").arg(u.host());
    return true;
}

}  // namespace

// ===========================================================================
// VideoCanvas — paints the frame with all visual effects + overlays, and owns
// the zoom/pan physics + snapshot capture.
//
// Render budget: every repaint used to `clone()` the full-resolution capture
// and then clone it AGAIN inside drawTacticalBox() for every single detection
// box. On a 4-tile 1080p grid that is hundreds of MB/s of memcpy plus a fresh
// allocation per box, on the GUI thread, 30-60x/second.
//
// Now the pipeline is:
//   1. resize + light the frame ONCE, into a cache keyed by
//      (frame identity, target size, lighting)   -> base_
//   2. wrap base_ in a QImage that shares its buffer (zero copy)
//   3. draw HUD boxes / labels / scanlines with QPainter on top (vector, no
//      per-frame Mat allocation at all)
// So the per-paint cost is proportional to the widget's own size, not the
// camera's resolution.
// ===========================================================================
class VideoCanvas : public QWidget {
public:
    explicit VideoCanvas(QWidget* parent = nullptr) : QWidget(parent) {
        setMinimumSize(240, 150);
        // Derive the tile height from its width (4:3) instead of letting the
        // widget collapse to its bare minimum or expand to fill a whole pane.
        // With one feed in a 2x2/3x3 grid this keeps it a normal camera-shaped
        // tile; with a full grid the rows still compress to fit the pane.
        QSizePolicy pol = sizePolicy();
        pol.setHeightForWidth(true);
        setSizePolicy(pol);
        setMouseTracking(true);
        snap_timer_ = new QTimer(this);
        snap_timer_->setSingleShot(true);
        snap_timer_->setInterval(1200);
        connect(snap_timer_, &QTimer::timeout, this, [this] { show_snap_overlay_ = false; update(); });
        // Drives the eased zoom/pan to its target. Easing used to advance only
        // inside paintEvent(), so a frozen or very slow feed left the camera
        // stranded at an intermediate zoom instead of finishing the move.
        anim_timer_ = new QTimer(this);
        anim_timer_->setInterval(16);
        connect(anim_timer_, &QTimer::timeout, this, [this] {
            if (advanceAnimation()) update();
        });
        // Slow blink for the "no signal" badge; only runs while a feed is down.
        pulse_timer_ = new QTimer(this);
        pulse_timer_->setInterval(650);
        connect(pulse_timer_, &QTimer::timeout, this, [this] {
            pulse_on_ = !pulse_on_;
            update();
        });
    }

    void updateFrame(core::DetectionResult result) {
        // Frozen: keep both the frozen image AND its detection overlays. The
        // old code assigned the new result first, so boxes/labels drifted over
        // a still image.
        if (frozen_) return;
        result_ = std::move(result);
        have_frame_ = !result_.frame.empty();
        if (!have_frame_) {
            invalidateCache();
            update();
            return;
        }
        invalidateCache();
        // Throttle GUI repaints to ~15 FPS per tile so 3 feeds don't push
        // 180+ full-widget paints/second through Qt on the main thread.
        const qint64 now_ms = QDateTime::currentMSecsSinceEpoch();
        const qint64 gap = 66 - (now_ms - last_paint_ms_);
        if (gap <= 0) {
            last_paint_ms_ = now_ms;
            update();
        } else if (!paint_pending_) {
            paint_pending_ = true;
            QTimer::singleShot(static_cast<int>(gap), this, [this] {
                paint_pending_ = false;
                last_paint_ms_ = QDateTime::currentMSecsSinceEpoch();
                update();
            });
        }
    }

    bool hasFrame() const { return have_frame_; }

    cv::Mat latestRawFrame() const { return result_.frame; }

    void setShowNightVision(bool v) {
        if (show_night_vision_ == v) return;
        show_night_vision_ = v;
        invalidateCache();
        update();
    }
    bool nightVision() const { return show_night_vision_; }
    const std::string& lightMode() const { return light_mode_; }
    void setShowHud(bool v) { show_hud_ = v; update(); }
    void setShowObjectLabels(bool v) { show_object_labels_ = v; update(); }
    void setShowScanlines(bool v) { show_scanlines_ = v; update(); }
    void setLighting(int b, int c, int s, int w) {
        if (brightness_ == b && contrast_ == c && saturation_ == s && warmth_ == w)
            return;
        brightness_ = b; contrast_ = c; saturation_ = s; warmth_ = w;
        invalidateCache();
        update();
    }
    void setLightMode(const std::string& mode) { light_mode_ = mode; }

    void setFrozen(bool v) {
        frozen_ = v;
        if (v && have_frame_) frozen_source_ = result_.frame.clone();
        else frozen_source_.release();
        invalidateCache();
        update();
    }
    bool frozen() const { return frozen_; }

    void takeSnapshot() {
        if (!have_frame_ || result_.frame.empty()) return;
        QDir().mkpath(snapshot_dir_);
        cv::Mat img = result_.frame.clone();
        int h = img.rows, w = img.cols;
        if (h <= 30) return;  // degenerate frame: nothing to watermark

        QString dt = QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss");
        // Milliseconds: two snapshots in the same second used to overwrite
        // each other. Camera names are sanitised so a '/' cannot escape the
        // snapshot folder.
        QString ts = QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss_zzz");
        QString cam_clean = QString::fromStdString(camera_name_);
        for (QChar& ch : cam_clean)
            if (!ch.isLetterOrNumber() && ch != '-' && ch != '_') ch = '_';
        QString path = QString("%1/%2_%3.png").arg(snapshot_dir_, cam_clean, ts);

        // bottom watermark bar
        cv::rectangle(img, {0, h - 30}, {w, h}, cv::Scalar(10, 10, 20), cv::FILLED);
        QString watermark = QString("ARGUS SNAPSHOT | %1 | %2")
                                .arg(QString::fromStdString(camera_name_).toUpper(), dt);
        cv::putText(img, watermark.toStdString(), {12, h - 9},
                    cv::FONT_HERSHEY_SIMPLEX, 0.45, cv::Scalar(250, 204, 21), 1);

        if (cv::imwrite(path.toStdString(), img)) {
            show_snap_overlay_ = true;
            snap_timer_->start();
            update();
        }
    }

    void setZoomActive(bool v) {
        zoom_active_ = v;
        if (!v) {
            target_zoom_ = 1.0;
            target_pan_x_ = 0.0;
            target_pan_y_ = 0.0;
            anim_timer_->start();
        }
        setCursor(v ? Qt::CrossCursor : Qt::ArrowCursor);
    }
    bool zoomActive() const { return zoom_active_; }

    void setCameraName(const std::string& n) { camera_name_ = n; }
    void setSnapshotDir(const QString& d) { if (!d.isEmpty()) snapshot_dir_ = d; }

    // Feed state comes from the device status, NOT from a frame-arrival timer:
    // deriving it from liveness let the badge claim "NO SIGNAL" while the status
    // still read ONLINE, which is self-contradictory and flickered during
    // startup. Now the badge is a pure function of the status string.
    void setFeedState(const std::string& status) {
        if (feed_status_ == status) return;
        feed_status_ = status;
        const bool pulse = status != feedStatusOnline();
        if (pulse) {
            pulse_timer_->start();
        } else {
            pulse_timer_->stop();
            pulse_on_ = false;
        }
        update();
    }
    // A feed is only dead once the source says so; "connecting" is not a fault.
    bool feedDead() const {
        return !feed_status_.empty() && feed_status_ != feedStatusOnline() &&
               feed_status_ != "connecting" && feed_status_ != "unknown";
    }
    bool feedConnecting() const {
        return feed_status_ == "connecting" || feed_status_ == "unknown";
    }
    static const char* feedStatusOnline() { return "online"; }

    std::function<void()> on_spotlight;

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.fillRect(rect(), QColor(8, 10, 18));

        if (!have_frame_) {
            p.setPen(QColor(148, 163, 184));
            p.drawText(rect(), Qt::AlignCenter,
                       QString("Connecting…\n%1")
                           .arg(QString::fromStdString(feed_status_).toUpper()));
            return;
        }

        // --- eased zoom / pan -------------------------------------------
        advanceAnimation();

        const cv::Mat& base = cachedBase();
        if (base.empty()) return;

        // Scale factor from detection coordinates (source frame) to base.
        const double sx = static_cast<double>(base.cols) /
                          std::max(1, result_.frame.cols);
        const double sy = static_cast<double>(base.rows) /
                          std::max(1, result_.frame.rows);

        QImage qimg(base.data, base.cols, base.rows, static_cast<int>(base.step),
                    QImage::Format_BGR888);
        if (qimg.isNull()) return;

        // --- visible source rect within the (already scaled) base image ---
        const double z = std::max(1.0, current_zoom_);
        int cw = std::clamp(static_cast<int>(std::lround(base.cols / z)), 1, base.cols);
        int ch = std::clamp(static_cast<int>(std::lround(base.rows / z)), 1, base.rows);
        int cx = static_cast<int>(std::lround(
            std::clamp(current_pan_x_ * sx, 0.0, static_cast<double>(base.cols - cw))));
        int cy = static_cast<int>(std::lround(
            std::clamp(current_pan_y_ * sy, 0.0, static_cast<double>(base.rows - ch))));
        const QRectF src_rect(cx, cy, cw, ch);

        // keep aspect ratio, centered
        const double scale = std::min(double(width()) / cw, double(height()) / ch);
        QRect target(0, 0, static_cast<int>(std::lround(cw * scale)),
                     static_cast<int>(std::lround(ch * scale)));
        target.moveCenter(rect().center());
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.drawImage(target, qimg, src_rect);

        // --- vector overlays --------------------------------------------
        // Box coordinates live in source-frame space; map through the zoom
        // window so overlays track the image exactly.
        const double kx = static_cast<double>(target.width()) / cw;
        const double ky = static_cast<double>(target.height()) / ch;
        auto mapRect = [&](const core::DetectedObject& b) {
            const QRectF in_src(b.x * sx, b.y * sy, b.w * sx, b.h * sy);
            const QRectF in_view(in_src.x() - cx, in_src.y() - cy, in_src.width(),
                                 in_src.height());
            return QRectF(target.x() + in_view.x() * kx, target.y() + in_view.y() * ky,
                          in_view.width() * kx, in_view.height() * ky);
        };

        if (show_hud_) {
            for (const auto& b : result_.motion_boxes)
                drawTacticalBox(p, mapRect(b), b.color, "MOTION", b.confidence);
            for (const auto& b : result_.human_boxes)
                drawTacticalBox(p, mapRect(b), b.color, "TARGET-HUMAN", b.confidence);
            for (const auto& b : result_.face_boxes)
                drawTacticalBox(p, mapRect(b), b.color, b.label, b.confidence);
        }
        if (show_object_labels_) {
            for (const auto& b : result_.object_boxes)
                drawTacticalBox(p, mapRect(b), b.color, b.label, b.confidence);
        }

        // --- feed health warnings (ProblemDetector output) ---------------
        // These were computed and then thrown away: only the corner dot
        // hinted at them. Surface them where the operator is already looking.
        // Start below the FPS/resolution readout so the two never overlap.
        int warn_y = 46;
        for (const auto& pr : result_.problems) {
            const QColor fg = pr.severity == "error" ? QColor(248, 113, 113)
                                                      : QColor(251, 191, 36);
            drawChip(p, QPointF(10, warn_y),
                     QString("⚠ %1").arg(QString::fromStdString(pr.message)), fg,
                     QColor(15, 23, 42, 205), QFont());
            warn_y += 20;
        }

        // --- HUD text overlay --------------------------------------------
        const bool has_motion = !result_.motion_boxes.empty();
        const bool has_humans = !result_.human_boxes.empty();
        const bool has_faces = !result_.face_boxes.empty();
        const bool has_objects = !result_.object_boxes.empty();
        const bool has_problems = !result_.problems.empty();

        QColor status_color(56, 189, 248);
        if (has_humans || has_faces) status_color = QColor(74, 222, 128);
        else if (has_objects) status_color = QColor(251, 146, 60);
        else if (has_motion) status_color = QColor(251, 191, 36);
        else if (has_problems) status_color = QColor(244, 63, 94);

        p.setPen(QColor(0, 255, 204));
        p.drawText(10, 18, QString("FPS %1").arg(result_.fps, 0, 'f', 1));
        p.setPen(QColor(100, 116, 139));
        p.drawText(10, 32, QString("%1x%2").arg(result_.frame.cols).arg(result_.frame.rows));

        if (result_.recording) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(244, 63, 94));
            p.drawEllipse(rect().width() - 70, 14, 8, 8);
            p.setPen(QColor(244, 63, 94));
            p.drawText(rect().width() - 58, 22, "REC");
        }

        if (show_scanlines_) drawScanlines(p, target);

        // --- overlays ---
        if (result_.paused) drawCenteredText(p, "⏸ PAUSED", QColor(251, 191, 36), 26, QColor(15, 23, 42, 220));
        if (frozen_) drawCenteredText(p, "❄ STREAM FROZEN", QColor(56, 189, 248), 20, QColor(56, 189, 248, 40));
        if (show_snap_overlay_) drawCenteredText(p, "📸 SNAPSHOT SAVED", QColor(250, 204, 21), 20, QColor(250, 204, 21, 50));
        if (!feed_status_.empty() && feed_status_ != feedStatusOnline()) {
            if (feedDead()) {
                // Dim the stale image so it is unmistakable that it is not live...
                p.fillRect(target, QColor(2, 6, 23, 150));
            }
            // Previous full-width translucent red bar was unreadable (dark red
            // on dark red, and it covered the feed). This is a compact badge.
            drawFeedBadge(p, feed_status_, feedDead());
        }

        p.setPen(status_color);
        p.setBrush(status_color);
        p.drawEllipse(rect().width() - 26, 12, 12, 12);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(rect().width() - 24, 14, 8, 8);
    }

    void wheelEvent(QWheelEvent* event) override {
        if (!zoom_active_) { event->ignore(); return; }
        const double delta = event->angleDelta().y();
        if (delta > 0) target_zoom_ = std::min(6.0, target_zoom_ * 1.06);
        else target_zoom_ = std::max(1.0, target_zoom_ / 1.06);
        if (advanceAnimation()) update();
        event->accept();
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            pan_start_ = event->pos();
            dragging_ = false;
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (zoom_active_ && pan_start_ && event->buttons() & Qt::LeftButton) {
            dragging_ = true;
            if (have_frame_) {
                const double z = std::max(1.0, current_zoom_);
                const int dx = event->pos().x() - pan_start_->x();
                const int dy = event->pos().y() - pan_start_->y();
                // Convert a pixel drag in view space into source-frame pixels.
                const double view_per_src_x = static_cast<double>(width()) /
                    std::max(1.0, result_.frame.cols / z);
                const double view_per_src_y = static_cast<double>(height()) /
                    std::max(1.0, result_.frame.rows / z);
                const double max_px = std::max(0.0, result_.frame.cols - result_.frame.cols / z);
                const double max_py = std::max(0.0, result_.frame.rows - result_.frame.rows / z);
                target_pan_x_ = std::clamp(target_pan_x_ - dx / std::max(1e-6, view_per_src_x),
                                           0.0, max_px);
                target_pan_y_ = std::clamp(target_pan_y_ - dy / std::max(1e-6, view_per_src_y),
                                           0.0, max_py);
                pan_start_ = event->pos();
                if (advanceAnimation()) update();
            }
        }
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            if (!dragging_ && on_spotlight) on_spotlight();
            pan_start_.reset();
            dragging_ = false;
        }
    }

    // 4:3 keeps the tile camera-shaped. Overridable for cameras that report a
    // different aspect: VideoCanvas cannot know the source ratio until the
    // first frame arrives, and a stable default avoids the grid resizing every
    // time a stream renegotiates its resolution.
    int heightForWidth(int w) const override {
        return std::max(minimumHeight(), (w * 3) / 4);
    }

private:
    // Corners are expressed in source-frame pixels, pan/zoom in source-frame
    // pixels too, so they are mapped directly (no extra zoom division).
    void drawTacticalBox(QPainter& p, const QRectF& r, const cv::Scalar& color,
                         const std::string& label, float conf) {
        if (r.width() <= 1 || r.height() <= 1) return;
        const QColor c(qBound(0, static_cast<int>(color[2]), 255),
                       qBound(0, static_cast<int>(color[1]), 255),
                       qBound(0, static_cast<int>(color[0]), 255));
        const double lw = std::max(1.0, std::min(r.width(), r.height()) / 60.0);

        int line_len = static_cast<int>(std::min(18.0, std::max(1.0, r.width() / 4.0)));
        line_len = static_cast<int>(std::min<double>(line_len,
                                                     std::max(1.0, r.height() / 4.0)));
        const double l = std::min<double>(line_len, std::min(r.width(), r.height()) / 2.0);

        p.setPen(QPen(c, lw, Qt::SolidLine, Qt::SquareCap, Qt::MiterJoin));
        // 8 corner brackets
        p.drawLine(r.topLeft(), r.topLeft() + QPointF(l, 0));
        p.drawLine(r.topLeft(), r.topLeft() + QPointF(0, l));
        p.drawLine(r.topRight(), r.topRight() - QPointF(l, 0));
        p.drawLine(r.topRight(), r.topRight() + QPointF(0, l));
        p.drawLine(r.bottomLeft(), r.bottomLeft() + QPointF(l, 0));
        p.drawLine(r.bottomLeft(), r.bottomLeft() - QPointF(0, l));
        p.drawLine(r.bottomRight(), r.bottomRight() - QPointF(l, 0));
        p.drawLine(r.bottomRight(), r.bottomRight() - QPointF(0, l));

        // centre crosshair
        const QPointF ctr = r.center();
        p.setPen(QPen(c, 1.0));
        p.drawLine(QPointF(ctr.x() - 4, ctr.y()), QPointF(ctr.x() + 4, ctr.y()));
        p.drawLine(QPointF(ctr.x(), ctr.y() - 4), QPointF(ctr.x(), ctr.y() + 4));

        // label chip, kept inside the box so edge detections stay readable
        const double fs = std::clamp(r.height() / 26.0, 8.0, 13.0);
        QFont f = p.font();
        f.setPixelSize(static_cast<int>(std::lround(fs)));
        f.setBold(true);
        p.setFont(f);
        const QString tag = conf > 0
                                ? QString("[%1] LOCK %2%")
                                      .arg(QString::fromStdString(label))
                                      .arg(static_cast<int>(conf * 100))
                                : QString("[%1]").arg(QString::fromStdString(label));
        const QFontMetricsF fm(f);
        const double pad = 4.0;
        const double tw = fm.horizontalAdvance(tag) + pad * 2;
        const double th = fm.height() + 2.0;
        double cx = r.left();
        double cy = r.top() - th;
        if (cy < 0) cy = r.top();                       // flip below the top edge
        if (cx + tw > rect().width()) cx = std::max(0.0, rect().width() - tw);
        drawChip(p, QPointF(cx, cy), tag, c, QColor(10, 10, 20, 190), f);
    }

    void drawChip(QPainter& p, const QPointF& pos, const QString& text,
                  const QColor& fg, const QColor& bg, const QFont& font) {
        const bool use_font = font.pointSize() > 0 || !font.family().isEmpty();
        const QFontMetricsF fm(use_font ? font : p.font());
        const double tw = fm.horizontalAdvance(text) + 8.0;
        const double th = fm.height() + 2.0;
        QRectF box(pos.x(), pos.y(), tw, th);
        if (bg.alpha() > 0) {
            p.setPen(Qt::NoPen);
            p.setBrush(bg);
            p.drawRoundedRect(box, 3.0, 3.0);
        }
        if (use_font) p.setFont(font);
        p.setPen(fg);
        p.drawText(box, Qt::AlignCenter, text);
    }

    // CRT scanlines as a cached 1x2 pattern brush: the old cv::line loop drew
    // height/3 separate lines per repaint on the pixel buffer.
    void drawScanlines(QPainter& p, const QRect& area) {
        if (scanline_brush_.style() == Qt::NoBrush) {
            QPixmap pm(1, 3);
            pm.fill(Qt::transparent);
            QPainter pp(&pm);
            pp.setPen(QColor(0, 0, 0, 70));
            pp.drawLine(0, 2, 0, 2);
            pp.end();
            scanline_brush_ = QBrush(pm);
        }
        p.save();
        p.setClipRect(area);
        p.fillRect(area, scanline_brush_);
        p.restore();
    }

    // Compact feed-state badge: warning triangle + one short word, top right.
    // Text is derived from the device status, and "ONLINE" is never shown --
    // a badge that reads "NO SIGNAL  ONLINE" (which is what an earlier version
    // produced when liveness and status disagreed) tells the operator nothing.
    void drawFeedBadge(QPainter& p, const std::string& status, bool dead) {
        const QString title = dead ? QStringLiteral("NO SIGNAL")
                                   : QStringLiteral("CONNECTING");
        // Detail line: the reason, and only when it adds something.
        QString sub = QString::fromStdString(status).toUpper();
        if (sub == title || sub == QLatin1String("ONLINE") || sub.isEmpty())
            sub.clear();

        QFont f = p.font();
        f.setPixelSize(11);
        f.setBold(true);
        f.setLetterSpacing(QFont::PercentageSpacing, 105);
        const QFontMetrics fm(f);

        const int tri_w = 20, pad = 8, gap = 7;
        const int tw = fm.horizontalAdvance(title);
        const int sw = sub.isEmpty() ? 0 : fm.horizontalAdvance(sub) + gap;
        const int box_w = pad + tri_w + gap + tw + sw + pad;
        const int box_h = 30;
        const QRectF box(width() - box_w - 10, 32, box_w, box_h);

        // Soft pulse so a dead feed is noticeable in peripheral vision.
        const int pulse = 190 + (pulse_on_ ? 45 : 0);
        const QColor accent = dead ? QColor(248, 113, 113)   // red
                                   : QColor(251, 191, 36);  // amber

        p.setPen(QPen(QColor(accent.red(), accent.green(), accent.blue(), 210), 1));
        p.setBrush(QColor(dead ? 24 : 28, dead ? 8 : 18, dead ? 12 : 6, 225));
        p.drawRoundedRect(box, 7, 7);

        // Warning triangle
        const QPointF c(box.left() + pad + tri_w / 2.0, box.center().y());
        QPainterPath tri;
        tri.moveTo(c.x(), c.y() - 9);
        tri.lineTo(c.x() + 8.5, c.y() + 6.5);
        tri.lineTo(c.x() - 8.5, c.y() + 6.5);
        tri.closeSubpath();
        p.setPen(QPen(accent, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(QColor(accent.red(), accent.green(), accent.blue(), pulse / 3));
        p.drawPath(tri);
        // exclamation mark
        p.setPen(QPen(accent, 1.8, Qt::SolidLine, Qt::RoundCap));
        p.drawLine(QPointF(c.x(), c.y() - 3.5), QPointF(c.x(), c.y() + 1.0));
        p.drawPoint(QPointF(c.x(), c.y() + 4.2));

        p.setFont(f);
        p.setPen(accent);
        p.drawText(QRectF(box.left() + pad + tri_w + gap, box.top(), tw + 2, box_h),
                   Qt::AlignVCenter | Qt::AlignLeft, title);
        if (!sub.isEmpty()) {
            p.setPen(QColor(203, 213, 225, 210));
            p.drawText(QRectF(box.left() + pad + tri_w + gap + tw + gap, box.top(),
                              sw, box_h),
                       Qt::AlignVCenter | Qt::AlignLeft, sub);
        }
    }

    void drawCenteredText(QPainter& p, const QString& text, const QColor& fg,
                          int font_size, const QColor& bg) {
        QRect box(0, 0, width() - 80, 60);
        box.moveCenter(rect().center());
        if (bg.alpha() > 0) {
            p.setPen(Qt::NoPen);
            p.setBrush(bg);
            p.drawRoundedRect(box, 8, 8);
        }
        QFont f = p.font();
        f.setPixelSize(font_size);
        f.setBold(true);
        p.setFont(f);
        p.setPen(fg);
        p.drawText(box, Qt::AlignCenter, text);
    }

    void applyLighting(cv::Mat& img) {
        if (brightness_ != 0 || contrast_ != 100)
            cv::convertScaleAbs(img, img, contrast_ / 100.0, brightness_);
        if (saturation_ != 100) {
            cv::cvtColor(img, hsv_buf_, cv::COLOR_BGR2HSV);
            cv::Mat chan;
            cv::extractChannel(hsv_buf_, chan, 1);
            cv::multiply(chan, saturation_ / 100.0, chan);
            cv::insertChannel(chan, hsv_buf_, 1);
            cv::cvtColor(hsv_buf_, img, cv::COLOR_HSV2BGR);
        }
        if (warmth_ != 0) {
            const double wv = warmth_;
            const double r_gain = 1.0 + std::max(0.0, wv) / 200.0;
            const double b_gain = 1.0 + std::max(0.0, -wv) / 200.0;
            // Rebuild the 3-channel LUT only when warmth changes.
            if (warmth_lut_w_ != wv) {
                cv::Mat lut(1, 256, CV_8UC3);
                for (int i = 0; i < 256; ++i) {
                    lut.at<cv::Vec3b>(0, i) = cv::Vec3b(
                        cv::saturate_cast<uchar>(i * b_gain),
                        cv::saturate_cast<uchar>(i),
                        cv::saturate_cast<uchar>(i * r_gain));
                }
                warmth_lut_ = lut;
                warmth_lut_w_ = wv;
            }
            cv::LUT(img, warmth_lut_, img);
        }
    }

    // Size we actually need to render: the widget size in device pixels,
    // never more. A 4096x2160 feed into a 300 px tile gets scaled once.
    QSize displaySize(double dpr) const {
        const int tw = std::max(64, static_cast<int>(std::lround(width() * dpr)));
        const int th = std::max(48, static_cast<int>(std::lround(height() * dpr)));
        return {tw, th};
    }

    // Largest size with the source aspect ratio that fits inside `box`.
    // The cache MUST preserve aspect: paintEvent() aspect-fits the cached image
    // into the widget, so a cache already stretched to the widget's exact size
    // makes that fit a no-op and visibly distorts the feed (very obvious when a
    // single tile is wide and short).
    static cv::Size fitInside(const cv::Size& src, const cv::Size& box) {
        if (src.width <= 0 || src.height <= 0) return {1, 1};
        if (box.width <= 0 || box.height <= 0) return src;
        const double s = std::min(double(box.width) / src.width,
                                  double(box.height) / src.height);
        return {std::max(1, static_cast<int>(std::lround(src.width * s))),
                std::max(1, static_cast<int>(std::lround(src.height * s)))};
    }

    cv::Mat buildBase(const cv::Mat& frame, const cv::Size& box) {
        cv::Mat out;
        if (frame.empty() || box.width <= 0 || box.height <= 0) return out;
        const cv::Size fit = fitInside(cv::Size(frame.cols, frame.rows), box);
        if (fit.width <= frame.cols && fit.height <= frame.rows)
            cv::resize(frame, out, fit, 0, 0, cv::INTER_AREA);
        else
            cv::resize(frame, out, fit, 0, 0, cv::INTER_LINEAR);
        applyLighting(out);
        return out;
    }

    void invalidateCache() {
        cached_src_ = nullptr;
        cached_w_ = 0;
        cached_h_ = 0;
    }

    // Returns true while the eased zoom/pan is still moving.
    bool advanceAnimation() {
        const bool moving =
            std::abs(current_zoom_ - target_zoom_) > 0.002 ||
            std::abs(current_pan_x_ - target_pan_x_) > 0.5 ||
            std::abs(current_pan_y_ - target_pan_y_) > 0.5;
        if (!moving) {
            current_zoom_ = std::abs(target_zoom_ - 1.0) < 0.002 ? 1.0 : current_zoom_;
            if (anim_timer_->isActive()) anim_timer_->stop();
            return false;
        }
        current_zoom_ += (target_zoom_ - current_zoom_) * 0.15;
        current_pan_x_ += (target_pan_x_ - current_pan_x_) * 0.12;
        current_pan_y_ += (target_pan_y_ - current_pan_y_) * 0.12;
        if (!anim_timer_->isActive()) anim_timer_->start();
        return true;
    }

    // Cached resize+light pass, rebuilt only when its inputs change (new frame,
    // resize, or a lighting change). Everything downstream is proportional to
    // the widget size.
    const cv::Mat& cachedBase() {
        const QSize want = displaySize(devicePixelRatioF());
        const cv::Mat& src = frozen_ && !frozen_source_.empty() ? frozen_source_
                                                                : result_.frame;
        if (src.empty()) return base_;
        if (cached_src_ == src.data && cached_w_ == want.width() &&
            cached_h_ == want.height() && !base_.empty())
            return base_;
        base_ = buildBase(src, cv::Size(want.width(), want.height()));
        cached_src_ = src.data;
        cached_w_ = want.width();
        cached_h_ = want.height();
        return base_;
    }

    core::DetectionResult result_;
    bool have_frame_ = false;
    cv::Mat base_;                 // resize + lit, cached
    cv::Mat frozen_source_;        // full-res snapshot taken at freeze time
    const void* cached_src_ = nullptr;
    int cached_w_ = 0, cached_h_ = 0;
    cv::Mat hsv_buf_;
    cv::Mat warmth_lut_;
    double warmth_lut_w_ = 1e9;
    std::string camera_name_;
    QString snapshot_dir_ = QStringLiteral("snapshots");

    bool show_night_vision_ = false;
    bool show_hud_ = true;
    bool show_object_labels_ = true;
    bool show_scanlines_ = false;
    bool pulse_on_ = false;
    std::string feed_status_ = "online";
    std::string light_mode_ = "auto";

    int brightness_ = 0;
    int contrast_ = 100;
    int saturation_ = 100;
    int warmth_ = 0;

    bool frozen_ = false;
    bool zoom_active_ = false;
    double target_zoom_ = 1.0, current_zoom_ = 1.0;
    double target_pan_x_ = 0.0, target_pan_y_ = 0.0;
    double current_pan_x_ = 0.0, current_pan_y_ = 0.0;
    std::optional<QPoint> pan_start_;
    bool dragging_ = false;

    bool show_snap_overlay_ = false;
    qint64 last_paint_ms_ = 0;
    bool paint_pending_ = false;
    QTimer* snap_timer_ = nullptr;
    QTimer* anim_timer_ = nullptr;
    QTimer* pulse_timer_ = nullptr;
    QBrush scanline_brush_;
};

// ===========================================================================
// CameraWidget
// ===========================================================================

class CameraWidget::HeaderWidget : public QWidget {
public:
    QLabel* status_icon = nullptr;
    QLabel* name_label = nullptr;
    QLabel* rec_indicator = nullptr;
    QPushButton* snap_btn = nullptr;
    QPushButton* night_btn = nullptr;
    QPushButton* freeze_btn = nullptr;
    QPushButton* rec_btn = nullptr;
    QPushButton* pause_btn = nullptr;
    QPushButton* stop_btn = nullptr;
    QPushButton* mic_btn = nullptr;
    QPushButton* remote_audio_btn = nullptr;
    QPushButton* hud_btn = nullptr;
    QPushButton* obj_btn = nullptr;
    QPushButton* scan_btn = nullptr;
    QPushButton* zoom_btn = nullptr;
    QPushButton* popout_btn = nullptr;
    QPushButton* spotlight_btn = nullptr;
    QPushButton* settings_btn = nullptr;
    QPushButton* remove_btn = nullptr;
    QPushButton* edf_btn = nullptr;
    QPushButton* ptz_btn = nullptr;
    QPushButton* miot_btn = nullptr;
    // Priority order (highest first) per row, plus the rows themselves, so each
    // strip can drop its tail when the card is too narrow to fit it.
    QList<QPushButton*> tool_order;
    QHBoxLayout* hdr_layout = nullptr;
    QWidget* toggle_bar = nullptr;
    QHBoxLayout* toggle_layout = nullptr;
    QList<QPushButton*> toggle_order;


    // collapsible mic monitor row (sits under the toggle strip)
    QWidget* mic_bar = nullptr;
    QPushButton* mic_mute_btn = nullptr;
    QSlider* mic_vol_slider = nullptr;
    QLabel* mic_vol_label = nullptr;
};

void CameraWidget::onMicToggled(bool enabled) {
    if (enabled) {
        const int id = core::audio::startMonitor();
        if (id <= 0) {
            // Never fail silently: revert the button.
            QSignalBlocker blocker(header_->mic_btn);
            header_->mic_btn->setChecked(false);
            header_->mic_btn->setToolTip("Microphone unavailable: PulseAudio loopback failed");
            QToolTip::showText(header_->mic_btn->mapToGlobal(QPoint(0, 0)),
                              "Microphone unavailable: PulseAudio loopback failed",
                              header_->mic_btn);
            qWarning("camera_widget: pulse loopback failed for %s",
                     camera_->name().c_str());
            return;
        }
        mic_module_id_ = id;
        mic_enabled_ = true;
        header_->mic_bar->show();
        // Apply the knob so the perceived "mic volume" matches the UI.
        core::audio::setSourceMute(false);
        core::audio::setSourceVolume(header_->mic_vol_slider->value());
        header_->mic_mute_btn->blockSignals(true);
        header_->mic_mute_btn->setChecked(false);
        header_->mic_mute_btn->blockSignals(false);
        header_->mic_mute_btn->setText("🔊");
    } else {
        if (mic_module_id_ > 0) core::audio::stopMonitor(mic_module_id_);
        mic_module_id_ = -1;
        mic_enabled_ = false;
        header_->mic_bar->hide();
    }
}

CameraWidget::CameraWidget(std::shared_ptr<core::CameraSource> camera,
                           int mic_volume, QWidget* parent)
    : QWidget(parent), camera_(std::move(camera)), mic_volume_(mic_volume) {
    setMinimumSize(320, 220);
    setObjectName("cameraWidget");
    net_ = new QNetworkAccessManager(this);
    buildUi();

    // Xbox controller: moves whichever camera's PTZ pad was opened last.
    connect(Gamepad::instance(), &Gamepad::directionChanged, this, [this](int op) {
        if (op != 0 && g_ptz_active == this) ptzMove(op);
    });

    // Periodic mirror of the real on-device control (never a cached guess).
    // Also re-probes support on unsupported models so a hotplugged camera that
    // now exposes the control picks it up.
    edf_timer_ = new QTimer(this);
    edf_timer_->setInterval(4000);
    connect(edf_timer_, &QTimer::timeout, this, &CameraWidget::refreshDynamicFramerate);
    edf_timer_->start();
    QTimer::singleShot(0, this, &CameraWidget::refreshDynamicFramerate);

    // Low-rate feed health. The frame poll stops entirely when a camera dies,
    // so without this the card would keep showing its last frame and a healthy
    // green corner dot indefinitely.
    health_timer_ = new QTimer(this);
    health_timer_->setInterval(1000);
    connect(health_timer_, &QTimer::timeout, this, &CameraWidget::refreshHealth);
    health_timer_->start();
    QTimer::singleShot(0, this, &CameraWidget::refreshHealth);

    // pactl is a subprocess (up to 2 s): dragging the mic slider must not spawn
    // one per tick. The label updates immediately, the device follows once the
    // user settles.
    mic_vol_timer_ = new QTimer(this);
    mic_vol_timer_->setSingleShot(true);
    mic_vol_timer_->setInterval(200);
    connect(mic_vol_timer_, &QTimer::timeout, this, [this] {
        if (mic_enabled_) core::audio::setSourceVolume(header_->mic_vol_slider->value());
    });
}

void CameraWidget::refreshHealth() {
    const bool live = camera_->isOnline();
    const std::string status = camera_->statusString();
    // The badge is driven by the device status only. isOnline() additionally
    // requires a frame in the last 5 s, which made the two disagree during
    // startup and produced a "NO SIGNAL / ONLINE" badge on a live feed.
    canvas_->setFeedState(status);

    const bool rec = recording_ || (worker_ && worker_->isRecording());
    if (rec != recording_shown_) setRecordingState(rec);
    if (live != online_shown_) {
        online_shown_ = live;
        header_->status_icon->setStyleSheet(
            live ? "color: #00ffcc; font-size: 13px; background: transparent;"
                 : "color: #f43f5e; font-size: 13px; background: transparent;");
        header_->status_icon->setToolTip(
            live ? QStringLiteral("Online — %1").arg(QString::fromStdString(status))
                 : QStringLiteral("Feed %1").arg(QString::fromStdString(status)));
    }
}

CameraWidget::~CameraWidget() {
    // Never leave the live mic loopback behind when the window closes.
    if (mic_module_id_ > 0) core::audio::stopMonitor(mic_module_id_);
    mic_module_id_ = -1;
    mic_enabled_ = false;
    core::audio::stopRemotePlayback(camera_->sourceUrl());
}

void CameraWidget::buildUi() {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    buildHeader();  // creates header_ and the bottom toggle strip
    layout->addWidget(header_);

    buildSettingsPanel();
    layout->addWidget(settings_panel_);

    canvas_ = new VideoCanvas(this);
    canvas_->setObjectName("videoCanvas");
    canvas_->setCameraName(camera_->name());
    canvas_->on_spotlight = [this] { emit spotlightRequested(); };
    layout->addWidget(canvas_, 1);

    // Display/overlay toggles live in their own strip under the picture. They
    // used to share the header row with the per-camera actions, which made a
    // 38 px strip hold 12 tiny buttons and left nothing for the camera name on
    // a narrow (e.g. detached) card.
    layout->addWidget(header_->toggle_bar);
    layout->addWidget(header_->mic_bar);

    buildFooter();
    layout->addWidget(footer_);
}

void CameraWidget::buildHeader() {
    header_ = new HeaderWidget;
    header_->setFixedHeight(38);
    header_->setStyleSheet(
        "background: rgba(15,23,42,0.85); border-top-left-radius: 10px; border-top-right-radius: 10px;"
        "border-bottom: 1px solid rgba(255,255,255,0.08);");
    auto* outer = new QVBoxLayout(header_);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    auto* hdr = new QHBoxLayout;
    hdr->setContentsMargins(8, 2, 6, 2);
    hdr->setSpacing(2);
    outer->addLayout(hdr);
    header_->hdr_layout = hdr;

    header_->status_icon = new QLabel("●");
    header_->status_icon->setStyleSheet("color: #00ffcc; font-size: 13px; background: transparent;");
    header_->status_icon->setFixedWidth(16);

    header_->name_label = new QLabel(QString::fromStdString(camera_->name()));
    header_->name_label->setObjectName("camName");
    header_->name_label->setStyleSheet(
        "color: #f8fafc; font-size: 13px; font-weight: 700; letter-spacing: 0.5px; background: transparent;");
    // Long device names ("Integrated_Webcam_HD: Integrate (video0)") used to
    // squeeze the 15 tool buttons into nothing; elide and keep the full name
    // in the tooltip.
    header_->name_label->setMinimumWidth(32);
    header_->name_label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    header_->name_label->setText(elideName(32));
    header_->name_label->setToolTip(
        QStringLiteral("%1\n%2 %3")
            .arg(QString::fromStdString(camera_->name()),
                 QString::fromStdString(camera_->sourceType() == core::CameraType::USB
                                             ? "USB" : "Network"),
                 QString::fromStdString(camera_->sourceUrl())));

    header_->rec_indicator = new QLabel("● REC");
    header_->rec_indicator->setStyleSheet(
        "color: #f43f5e; font-size: 10px; font-weight: 800; background: rgba(244,63,94,0.15);"
        "border: 1px solid rgba(244,63,94,0.4); border-radius: 6px; padding: 2px 6px;");
    header_->rec_indicator->setVisible(false);

    hdr->addWidget(header_->status_icon);
    // Stretch factor on the name (instead of a trailing addStretch) so it
    // absorbs whatever width the tool buttons do not need, while the buttons
    // themselves stay flush right.
    hdr->addWidget(header_->name_label, 1);
    hdr->addWidget(header_->rec_indicator);

    // ---- bottom strip: display / overlay toggles (not per-camera actions) ----
    header_->toggle_bar = new QWidget;
    header_->toggle_bar->setFixedHeight(26);
    header_->toggle_bar->setStyleSheet(
        "background: rgba(15,23,42,0.85); border-top: 1px solid rgba(255,255,255,0.08);");
    auto* tl = new QHBoxLayout(header_->toggle_bar);
    tl->setContentsMargins(6, 2, 6, 2);
    tl->setSpacing(2);
    header_->toggle_layout = tl;

    auto add_tool = [&](QPushButton*& btn, const QString& text, const QString& tip,
                        const QString& color, const QString& hover) {
        btn = new QPushButton(text);
        btn->setToolTip(tip);
        btn->setStyleSheet(toolButtonStyle(color, hover));
        btn->setFixedHeight(22);
        // icon-only buttons stay compact; text buttons (labels) get a bit more
        btn->setFixedWidth((text == QLatin1String("REC") || text == QLatin1String("HUD") ||
                            text == QLatin1String("OBJ") || text == QLatin1String("CRT"))
                               ? 36 : 26);
    };
    auto to_header = [&](QPushButton* btn) { hdr->addWidget(btn); };
    auto to_toggle = [&](QPushButton* btn) { tl->addWidget(btn); };

    // --- header row: identity + per-camera actions only ---
    add_tool(header_->snap_btn, "📸", "Capture HD Snapshot Watermark", "#facc15", "#fde047");
    to_header(header_->snap_btn);
    add_tool(header_->freeze_btn, "❄", "Freeze/Unfreeze frame stream", "#38bdf8", "#7dd3fc");
    to_header(header_->freeze_btn);
    add_tool(header_->rec_btn, "REC", "Record clips on motion (with mic audio)", "#f43f5e", "#fda4af");
    to_header(header_->rec_btn);
    // pause/stop appear only while armed, next to REC
    add_tool(header_->pause_btn, "⏸", "Pause / Resume armed recording", "#fbbf24", "#fde047");
    to_header(header_->pause_btn);
    add_tool(header_->stop_btn, "■", "Stop recording now", "#f43f5e", "#fda4af");
    to_header(header_->stop_btn);
    add_tool(header_->spotlight_btn, "⛶", "Full Application Screen (Spotlight)", "#38bdf8", "#7dd3fc");
    to_header(header_->spotlight_btn);
    add_tool(header_->popout_btn, "⧉", "Detach stream to Multi-Monitor Window", "#38bdf8", "#7dd3fc");
    to_header(header_->popout_btn);
    add_tool(header_->settings_btn, "⚙", "Resolution/FPS Settings", "#94a3b8", "#cbd5e1");
    to_header(header_->settings_btn);
    add_tool(header_->miot_btn, "🎛", "Xiaomi device controls (lights, siren, night vision, AI, cruise…)",
             "#38bdf8", "#7dd3fc");
    to_header(header_->miot_btn);
    add_tool(header_->remove_btn, "✕", "Remove camera module", "#f43f5e", "#fda4af");
    to_header(header_->remove_btn);

    // --- bottom strip: how the feed is displayed ---
    add_tool(header_->night_btn, "🌙", "Toggle Digital Night Vision (CLAHE Enhancer)", "#c084fc", "#e879f9");
    to_toggle(header_->night_btn);
    add_tool(header_->hud_btn, "HUD", "Toggle Sci-Fi Tactical Reticles", "#38bdf8", "#7dd3fc");
    to_toggle(header_->hud_btn);
    add_tool(header_->obj_btn, "OBJ", "Toggle YOLO Object Labels", "#fb923c", "#fdba74");
    to_toggle(header_->obj_btn);
    add_tool(header_->scan_btn, "CRT", "Toggle CRT Scanlines", "#4ade80", "#86efac");
    to_toggle(header_->scan_btn);
    add_tool(header_->zoom_btn, "🔍", "Toggle Smooth Pan / Zoom", "#38bdf8", "#7dd3fc");
    to_toggle(header_->zoom_btn);
    add_tool(header_->ptz_btn, "🕹", "Pan / Tilt this camera (go2rtc motor)", "#38bdf8", "#7dd3fc");
    to_toggle(header_->ptz_btn);
    add_tool(header_->mic_btn, "🎤", "Live-monitor this microphone", "#4ade80", "#86efac");
    to_toggle(header_->mic_btn);
    add_tool(header_->remote_audio_btn, "🔈", "Play this camera's audio", "#38bdf8", "#7dd3fc");
    to_toggle(header_->remote_audio_btn);
    // exposure_dynamic_framerate: per-camera night control. Hidden unless the
    // device actually exposes it (runtime-probed, never assumed). Value is
    // mirrored from the device on an interval.
    add_tool(header_->edf_btn, "DR", "Toggle dynamic framerate (exposure_dynamic_framerate)", "#34d399", "#6ee7b7");
    to_toggle(header_->edf_btn);
    header_->edf_btn->setCheckable(true);
    connect(header_->edf_btn, &QPushButton::toggled, this,
            &CameraWidget::onDynamicFramerateToggled);
    tl->addStretch();

    // Priority order per strip: when a card is too narrow to hold a row, the
    // tail is dropped instead of letting the buttons overlap the camera name.
    // Both strips can be reached from the CONTROLS drawer except remove /
    // settings / snapshot, which head the header list and never get dropped.
    header_->tool_order = {
        header_->remove_btn, header_->settings_btn, header_->snap_btn,
        header_->miot_btn,   header_->freeze_btn, header_->rec_btn,
        header_->pause_btn,
        header_->stop_btn,    header_->spotlight_btn, header_->popout_btn,
    };
    header_->toggle_order = {
        header_->zoom_btn,  header_->ptz_btn,     header_->night_btn,
        header_->hud_btn,   header_->mic_btn,     header_->remote_audio_btn,
        header_->obj_btn,   header_->scan_btn,    header_->edf_btn,
    };

    // ---- collapsible mic monitor row (hidden until 🎤 on) ----
    header_->mic_bar = new QWidget;
    header_->mic_bar->setStyleSheet(
        "background: rgba(15,23,42,0.95); border-top: 1px solid rgba(255,255,255,0.06);");
    auto* mrow = new QHBoxLayout(header_->mic_bar);
    mrow->setContentsMargins(10, 1, 8, 3);
    mrow->setSpacing(8);

    auto* mic_lab = new QLabel("LIVE MIC");
    mic_lab->setStyleSheet(
        "color: #4ade80; font-size: 10px; font-weight: 800; background: transparent;");

    header_->mic_mute_btn = new QPushButton("🔊");
    header_->mic_mute_btn->setToolTip("Mute / unmute this microphone");
    header_->mic_mute_btn->setStyleSheet(toolButtonStyle("#4ade80", "#86efac"));
    header_->mic_mute_btn->setCheckable(true);
    header_->mic_mute_btn->setFixedWidth(28);

    header_->mic_vol_slider = new QSlider(Qt::Horizontal);
    header_->mic_vol_slider->setRange(0, 150);
    header_->mic_vol_slider->setValue(std::clamp(mic_volume_, 0, 150));
    header_->mic_vol_slider->setFixedWidth(120);
    header_->mic_vol_slider->setFixedHeight(16);
    header_->mic_vol_slider->setToolTip("Microphone input volume (capture)");
    header_->mic_vol_slider->setStyleSheet(
        "QSlider::groove:horizontal { height: 3px; background: rgba(255,255,255,0.15); border-radius: 2px; }"
        "QSlider::handle:horizontal { width: 8px; height: 12px; margin: -5px 0; border-radius: 3px;"
        " background: #4ade80; }");

    header_->mic_vol_label = new QLabel(QString("%1%").arg(mic_volume_));
    header_->mic_vol_label->setStyleSheet(
        "color: #86efac; font-size: 10px; font-weight: 700; background: transparent;");
    header_->mic_vol_label->setMinimumWidth(32);

    mrow->addWidget(mic_lab);
    mrow->addWidget(header_->mic_mute_btn);
    mrow->addWidget(header_->mic_vol_slider);
    mrow->addWidget(header_->mic_vol_label);
    mrow->addStretch();
    header_->mic_bar->hide();

    // ---- floating, draggable PTZ joystick pad (hidden until 🕹 on) ----
    ptz_pad_ = new PtzPad(this);
    connect(ptz_pad_, &PtzPad::moveRequested, this, &CameraWidget::ptzMove);
    connect(ptz_pad_, &PtzPad::presetRequested, this,
            [this](const QByteArray& verb, const QString& name, bool thenMove) {
                ptzPresetRequest(verb, name, thenMove);
            });
    connect(ptz_pad_, &PtzPad::savePresetRequested, this, [this] {
        bool ok = false;
        const QString name = QInputDialog::getText(
            this, QStringLiteral("Save Preset"),
            QStringLiteral("Preset name for %1:").arg(QString::fromStdString(camera_->name())),
            QLineEdit::Normal, ptz_pad_->currentPreset(), &ok).trimmed();
        if (ok && !name.isEmpty()) ptzPresetRequest("PUT", name, false);
    });
    connect(ptz_pad_, &PtzPad::closeRequested, this, [this] {
        header_->ptz_btn->setChecked(false);
    });

    // PTZ panel opens on demand; only RTSP (go2rtc) feeds can move.
    header_->ptz_btn->setCheckable(true);
    connect(header_->ptz_btn, &QPushButton::toggled, this, [this](bool on) {
        if (on) {
            g_ptz_active = this;
            ptz_pad_->showPad();
            ptzRefreshPosition();
            ptzRefreshPresets();
        } else {
            if (g_ptz_active == this) g_ptz_active = nullptr;
            ptz_pad_->hide();
        }
    });

    // ---- connections ----
    connect(header_->snap_btn, &QPushButton::clicked, this, [this] { canvas_->takeSnapshot(); });

    header_->night_btn->setCheckable(true);
    connect(header_->night_btn, &QPushButton::toggled, this,
            [this](bool v) { setShowNightVision(v); });

    header_->freeze_btn->setCheckable(true);
    connect(header_->freeze_btn, &QPushButton::toggled, this,
            [this](bool v) { canvas_->setFrozen(v); });

    header_->rec_btn->setCheckable(true);
    connect(header_->rec_btn, &QPushButton::toggled, this, [this](bool v) {
        recording_ = v;
        updateHeaderLayout();  // pause/stop only apply while armed
        if (v) {
            header_->pause_btn->blockSignals(true);
            header_->pause_btn->setChecked(false);
            header_->pause_btn->blockSignals(false);
            header_->pause_btn->setText("⏸");
        }
        emit recordingToggled(v);
    });

    header_->pause_btn->setCheckable(true);
    header_->pause_btn->setVisible(false);
    header_->stop_btn->setVisible(false);
    connect(header_->pause_btn, &QPushButton::toggled, this, [this](bool v) {
        header_->pause_btn->setText(v ? "▶" : "⏸");
        emit pauseRecordingRequested();
    });

    connect(header_->stop_btn, &QPushButton::clicked, this, [this] {
        recording_ = false;
        header_->rec_btn->blockSignals(true);
        header_->rec_btn->setChecked(false);
        header_->rec_btn->blockSignals(false);
        updateHeaderLayout();  // pause/stop go away again
        emit stopRecordingRequested();
    });

    audio_available_ = core::audio::captureAvailable();
    header_->mic_btn->setCheckable(true);
    connect(header_->mic_btn, &QPushButton::toggled, this, &CameraWidget::onMicToggled);
    header_->remote_audio_btn->setCheckable(true);
    connect(header_->remote_audio_btn, &QPushButton::toggled, this, [this](bool v) {
        const std::string url = camera_->sourceUrl();
        if (v) {
            if (!core::audio::startRemotePlayback(url)) {
                QSignalBlocker blocker(header_->remote_audio_btn);
                header_->remote_audio_btn->setChecked(false);
                header_->remote_audio_btn->setToolTip("Remote audio unavailable for this feed");
                qWarning("camera_widget: remote audio failed for %s", camera_->name().c_str());
            }
        } else {
            core::audio::stopRemotePlayback(url);
        }
    });
    // USB feeds carry no audio track; hide the control there.
    if (camera_->sourceType() == core::CameraType::USB)
        header_->remote_audio_btn->hide();
    connect(header_->mic_mute_btn, &QPushButton::toggled, this,
            [this](bool m) {
                core::audio::setSourceMute(m);
                header_->mic_mute_btn->setText(m ? "🔇" : "🔊");
                header_->mic_mute_btn->setToolTip(m ? "Unmute this microphone"
                                                    : "Mute this microphone");
            });
    connect(header_->mic_vol_slider, &QSlider::valueChanged, this,
            [this](int v) {
                mic_volume_ = v;
                header_->mic_vol_label->setText(QString("%1%").arg(v));
                emit micVolumeChanged(v);
                if (mic_enabled_ && mic_vol_timer_) mic_vol_timer_->start();
            });

    header_->hud_btn->setCheckable(true);
    header_->hud_btn->setChecked(true);
    connect(header_->hud_btn, &QPushButton::toggled, this,
            [this](bool v) { canvas_->setShowHud(v); });

    header_->obj_btn->setCheckable(true);
    header_->obj_btn->setChecked(true);
    connect(header_->obj_btn, &QPushButton::toggled, this,
            [this](bool v) { canvas_->setShowObjectLabels(v); });

    header_->scan_btn->setCheckable(true);
    connect(header_->scan_btn, &QPushButton::toggled, this,
            [this](bool v) { canvas_->setShowScanlines(v); });

    header_->zoom_btn->setCheckable(true);
    connect(header_->zoom_btn, &QPushButton::toggled, this,
            [this](bool v) { canvas_->setZoomActive(v); });

    connect(header_->popout_btn, &QPushButton::clicked, this, [this] { emit popoutRequested(); });
    connect(header_->spotlight_btn, &QPushButton::clicked, this, [this] { emit spotlightRequested(); });
    connect(header_->settings_btn, &QPushButton::clicked, this, &CameraWidget::toggleSettingsPanel);
    connect(header_->miot_btn, &QPushButton::clicked, this, [this] {
        QString base, src;
        if (!parseGo2rtcUrl(camera_->sourceUrl(), &base, &src)) return;
        auto* dlg = new ui::DeviceControlsDialog(base, src, this);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->show();
    });
    connect(header_->remove_btn, &QPushButton::clicked, this, [this] { emit removeRequested(); });

    // First responsive pass: drop whatever does not fit at the current width.
    updateHeaderLayout();
}

void CameraWidget::buildSettingsPanel() {
    settings_panel_ = new QWidget;
    settings_panel_->setFixedHeight(0);
    settings_panel_->setStyleSheet(
        "background: rgba(15,23,42,0.95); border-bottom: 1px solid rgba(255,255,255,0.08);");
    auto* sl = new QHBoxLayout(settings_panel_);
    sl->setContentsMargins(8, 2, 8, 2);
    sl->setSpacing(6);

    auto* res_lbl = new QLabel("Res:");
    res_combo_ = new QComboBox;
    res_combo_->setFixedHeight(24);
    res_combo_->setMinimumWidth(90);

    auto* fps_lbl = new QLabel("FPS:");
    fps_combo_ = new QComboBox;
    fps_combo_->setFixedHeight(24);
    fps_combo_->setMinimumWidth(60);
    fps_combo_->addItems({"5", "10", "15", "20", "25", "30"});
    fps_combo_->setCurrentText("15");

    fmt_label_ = new QLabel("Fmt:");
    fmt_combo_ = new QComboBox;
    fmt_combo_->setFixedHeight(24);
    fmt_combo_->setMinimumWidth(110);
    fmt_combo_->setToolTip("Capture output format (USB webcams only)");

    sl->addWidget(res_lbl);
    sl->addWidget(res_combo_);
    sl->addWidget(fps_lbl);
    sl->addWidget(fps_combo_);
    sl->addWidget(fmt_label_);
    sl->addWidget(fmt_combo_);
    sl->addStretch();

    connect(res_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
                auto r = selectedResolution();
                emit resolutionChanged(r.first, r.second);
            });
    connect(fps_combo_, QOverload<const QString&>::of(&QComboBox::currentTextChanged),
            this, [this](const QString& t) {
                bool ok = false;
                int v = t.toInt(&ok);
                if (ok) emit fpsChanged(v);
            });
    connect(fmt_combo_, QOverload<const QString&>::of(&QComboBox::currentTextChanged),
            this, [this](const QString& t) { emit pixelFormatChanged(t); });
}

void CameraWidget::buildFooter() {
    footer_ = new QWidget;
    footer_->setFixedHeight(24);
    footer_->setStyleSheet(
        "background: rgba(15,23,42,0.85); border-bottom-left-radius: 10px; border-bottom-right-radius: 10px;"
        "border-top: 1px solid rgba(255,255,255,0.08);");
    auto* ftr = new QHBoxLayout(footer_);
    ftr->setContentsMargins(10, 0, 10, 0);
    ftr->setSpacing(6);

    footer_fps_ = new QLabel("0.0 FPS");
    footer_fps_->setObjectName("camFooterFps");
    footer_fps_->setStyleSheet("color: #4ade80; font-size: 11px; font-weight: 700; background: transparent;");
    perf_label_ = new QLabel("");
    perf_label_->setObjectName("camFooterPerf");
    perf_label_->setStyleSheet("color: #94a3b8; font-size: 10px; font-weight: 700; background: transparent;");
    auto* info = new QLabel("");
    info->setObjectName("camFooterInfo");
    info->setStyleSheet("color: #fbbf24; font-size: 10px; font-weight: 700; background: transparent;");
    auto* res = new QLabel("");
    res->setObjectName("camFooterRes");
    res->setStyleSheet("color: #64748b; font-size: 10px; background: transparent;");
    footer_info_ = info;
    footer_res_ = res;

    ftr->addWidget(footer_fps_);
    ftr->addWidget(perf_label_);
    ftr->addStretch();
    ftr->addWidget(info);
    ftr->addStretch();
    ftr->addWidget(res);
}

void CameraWidget::toggleSettingsPanel() {
    settings_open_ = !settings_open_;
    settings_panel_->setFixedHeight(settings_open_ ? 28 : 0);
}

void CameraWidget::refreshDynamicFramerate() {
    // The probe spawns v4l2-ctl (up to 2 s): hand it to the capture thread and
    // only mirror the cached result here. Running it on the GUI thread froze
    // the whole window every few seconds on cameras without the control.
    camera_->requestDynamicFramerateProbe();
    if (!camera_->edfSupported()) {
        if (edf_supported_) {
            edf_supported_ = false;
            updateHeaderLayout();
        }
        return;
    }
    const int val = camera_->edfValue();
    if (val < 0) return;
    if (!edf_supported_) {
        edf_supported_ = true;
        updateHeaderLayout();  // the DR button only exists on some cameras
    }
    edf_value_ = val;
    QSignalBlocker blocker(header_->edf_btn);
    // Visibility belongs to the responsive pass: forcing it visible here made
    // the DR button reappear on a narrow card after updateHeaderLayout() had
    // deliberately dropped it, overflowing the toggle strip again.
    header_->edf_btn->setChecked(val == 1);
    header_->edf_btn->setText(val == 1 ? "DR●" : "DR");
}

void CameraWidget::onDynamicFramerateToggled(bool checked) {
    const int want = checked ? 1 : 0;
    const int rc = camera_->setDynamicFramerate(want);
    header_->edf_btn->setText(checked ? "DR●" : "DR");
    if (rc == 0) {
        edf_value_ = want;
        emit dynamicFramerateToggled(want);
        return;
    }
    // Never fail silently: revert the button and explain why.
    QSignalBlocker blocker(header_->edf_btn);
    header_->edf_btn->setChecked(!checked);
    header_->edf_btn->setText(!checked ? "DR●" : "DR");
    QString why;
    switch (rc) {
        case 1: why = QStringLiteral("the device is busy — try again"); break;
        case 2: why = QStringLiteral("permission denied on the video device"); break;
        default: why = QStringLiteral("control not supported on this camera"); break;
    }
    QMessageBox::warning(this, QStringLiteral("Dynamic Framerate"),
        QStringLiteral("Could not set exposure_dynamic_framerate=%1 on %2.\n%3")
            .arg(want).arg(QString::fromStdString(camera_->name())).arg(why));
}

// Greedily keep buttons in priority order while they fit `avail`.
static int fitRow(const QList<QPushButton*>& order, int avail,
                  const std::function<bool(QPushButton*)>& applicable) {
    int used = 0;
    for (QPushButton* b : order) {
        if (!applicable(b)) { b->setVisible(false); continue; }
        const int w = b->sizeHint().width() + 2 /*spacing*/;
        if (used + w > avail) { b->setVisible(false); continue; }
        used += w;
        b->setVisible(true);
    }
    return used;
}

void CameraWidget::updateHeaderLayout() {
    if (!header_) return;

    // A button that does not apply right now is not a layout candidate at all.
    auto applicable = [&](QPushButton* b) {
        if (b == header_->pause_btn || b == header_->stop_btn) return recording_;
        if (b == header_->edf_btn) return edf_supported_;
        if (b == header_->mic_btn) return audio_available_;
        if (b == header_->remote_audio_btn)
            return camera_->sourceType() != core::CameraType::USB;
        if (b == header_->ptz_btn || b == header_->miot_btn) {
            QString base, src;
            return camera_->sourceType() == core::CameraType::RTSP &&
                   parseGo2rtcUrl(camera_->sourceUrl(), &base, &src);
        }
        return true;
    };

    // Inside resizeEvent these rows have not been re-laid-out yet, so their
    // widths can still be the pre-resize ones. Never trust a row width above
    // our own: a stale (larger) value keeps every button visible and they
    // overflow the card.
    const int self_w = std::max(1, width());

    // --- header row: status dot + name + REC chip + actions ---
    int avail = std::min(header_->width() > 0 ? header_->width() : self_w, self_w) -
                14 /*margins*/ - 16 /*dot*/ - 2 - 10 /*tail*/ -
                header_->name_label->minimumWidth();
    if (header_->rec_indicator->isVisible())
        avail -= header_->rec_indicator->sizeHint().width() + 2;
    fitRow(header_->tool_order, std::max(0, avail), applicable);

    // --- bottom strip: display toggles (no name to protect, so the whole
    //     card width is theirs) ---
    const int t_avail = std::min(header_->toggle_bar->width() > 0
                                     ? header_->toggle_bar->width() : self_w,
                                 self_w) - 14 - 2;
    fitRow(header_->toggle_order, std::max(0, t_avail), applicable);

    // Let both rows re-flow, then elide the name to what it actually got.
    if (header_->hdr_layout) header_->hdr_layout->activate();
    if (header_->toggle_layout) header_->toggle_layout->activate();
    header_->name_label->setText(elideName(std::max(0, header_->name_label->width())));
}

void CameraWidget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    updateHeaderLayout();
    // Run again on the next event-loop turn, once the header has its real
    // geometry. Shrinking a detached window fires one resizeEvent, so a single
    // pass based on pre-layout state is not enough.
    QTimer::singleShot(0, this, &CameraWidget::updateHeaderLayout);
    if (canvas_) canvas_->update();
}

QString CameraWidget::elideName(int width) const {
    const QString full = QString::fromStdString(camera_->name());
    if (width <= 0) return full;
    return QFontMetrics(header_->name_label->font())
        .elidedText(full, Qt::ElideRight, width);
}

void CameraWidget::updateFrame(core::DetectionResult result) {
    // Footer text only changes when the numbers do: this runs 30-60x/second
    // per camera and each setText() dirties the widget for a repaint.
    const QString fps_text = QString("%1 FPS").arg(result.fps, 0, 'f', 1);
    if (fps_text != footer_text_) {
        footer_text_ = fps_text;
        footer_fps_->setText(fps_text);
    }

    QString t;
    t += QString("%1ms").arg(result.process_ms, 0, 'f', 1);
    if (result.dropped_frames > 0) t += QString(" · %1drp").arg(result.dropped_frames);
    if (result.gate_idle) t += " · idle";
    if (t != perf_text_) {
        perf_text_ = t;
        perf_label_->setText(t);
        perf_label_->setStyleSheet(
            result.dropped_frames > 0
                ? "color: #f87171; font-size: 10px; font-weight: 700; background: transparent;"
                : "color: #94a3b8; font-size: 10px; font-weight: 700; background: transparent;");
    }

    const bool recording = result.recording;
    const bool paused = result.paused;
    // Footer readouts that used to be empty labels forever.
    const QString res_text = result.frame.empty()
                                 ? QString()
                                 : QString("%1x%2").arg(result.frame.cols).arg(result.frame.rows);
    if (res_text != res_text_) {
        res_text_ = res_text;
        if (footer_res_) footer_res_->setText(res_text);
    }
    const QString info_text = result.problems.empty()
                                  ? QString()
                                  : QString("⚠ %1").arg(result.problems.size());
    if (info_text != info_text_) {
        info_text_ = info_text;
        if (footer_info_) footer_info_->setText(info_text);
    }
    canvas_->updateFrame(std::move(result));
    if (recording != recording_shown_) setRecordingState(recording);
    if (paused != paused_shown_) setPausedState(paused);
}

void CameraWidget::setRecordingState(bool rec) {
    recording_shown_ = rec;
    recording_ = rec;  // pause/stop applicability is derived from this
    const bool changed = header_->rec_indicator->isVisible() != rec;
    header_->rec_indicator->setVisible(rec);
    header_->rec_btn->blockSignals(true);
    header_->rec_btn->setChecked(rec);
    header_->rec_btn->blockSignals(false);
    // The REC chip consumes header width; re-run the fit so it can never push
    // the action buttons over the camera name.
    if (changed) updateHeaderLayout();
}

void CameraWidget::setPausedState(bool paused) {
    paused_shown_ = paused;
    // Update even while the pause button is hidden: it becomes visible the
    // moment recording is armed and must not show a stale state then.
    header_->pause_btn->blockSignals(true);
    header_->pause_btn->setChecked(paused);
    header_->pause_btn->blockSignals(false);
    header_->pause_btn->setText(paused ? "▶" : "⏸");
}

void CameraWidget::setShowNightVision(bool v) {
    canvas_->setShowNightVision(v);
    header_->night_btn->setChecked(v);
    if (worker_) worker_->updateNightVision(v, canvas_->lightMode());
}
void CameraWidget::setShowHud(bool v) { canvas_->setShowHud(v); header_->hud_btn->setChecked(v); }
void CameraWidget::setShowObjectLabels(bool v) { canvas_->setShowObjectLabels(v); header_->obj_btn->setChecked(v); }
void CameraWidget::setShowScanlines(bool v) { canvas_->setShowScanlines(v); header_->scan_btn->setChecked(v); }
void CameraWidget::setLighting(int b, int c, int s, int w) { canvas_->setLighting(b, c, s, w); }
void CameraWidget::setLightMode(const std::string& m) {
    canvas_->setLightMode(m);
    if (worker_) worker_->updateNightVision(canvas_->nightVision(), m);
}
void CameraWidget::setDetectionWorker(std::shared_ptr<core::DetectionWorker> worker) {
    worker_ = std::move(worker);
    if (worker_) worker_->updateNightVision(canvas_->nightVision(), canvas_->lightMode());
}

void CameraWidget::setResolutions(const std::vector<std::pair<int, int>>& sizes) {
    res_combo_->blockSignals(true);
    res_combo_->clear();
    for (const auto& r : sizes)
        res_combo_->addItem(QString("%1x%2").arg(r.first).arg(r.second),
                            QVariant::fromValue<qint64>((qint64(r.first) << 32) | qint64(r.second)));
    res_combo_->blockSignals(false);
    if (res_combo_->count() > 0) res_combo_->setCurrentIndex(0);
}

std::pair<int, int> CameraWidget::selectedResolution() const {
    qint64 v = res_combo_->currentData().toLongLong();
    if (v > 0) {
        int w = static_cast<int>(v >> 32);
        int h = static_cast<int>(v & 0xFFFFFFFFLL);
        if (w > 0 && h > 0) return {w, h};
    }
    return {640, 480};
}

void CameraWidget::selectResolution(int width, int height) {
    qint64 target = (qint64(width) << 32) | qint64(height);
    res_combo_->blockSignals(true);
    for (int i = 0; i < res_combo_->count(); ++i) {
        if (res_combo_->itemData(i).toLongLong() == target) {
            res_combo_->setCurrentIndex(i);
            break;
        }
    }
    res_combo_->blockSignals(false);
}

void CameraWidget::setPixelFormats(const std::vector<std::string>& labels,
                                   const std::string& current) {
    fmt_combo_->blockSignals(true);
    fmt_combo_->clear();
    const bool visible = !labels.empty();
    if (visible) {
        for (const auto& label : labels)
            fmt_combo_->addItem(QString::fromStdString(label));
        if (!current.empty())
            fmt_combo_->setCurrentText(QString::fromStdString(current));
        if (fmt_combo_->currentText().isEmpty())
            fmt_combo_->setCurrentText(QString::fromStdString(labels.front()));
    }
    fmt_combo_->setEnabled(visible);
    fmt_combo_->setVisible(visible);
    fmt_label_->setVisible(visible);
    fmt_combo_->blockSignals(false);
}

void CameraWidget::setCurrentPixelFormat(const std::string& fmt) {
    fmt_combo_->blockSignals(true);
    if (!fmt.empty())
        fmt_combo_->setCurrentText(QString::fromStdString(fmt));
    fmt_combo_->blockSignals(false);
}

void CameraWidget::setFps(int fps) {
    fps_combo_->blockSignals(true);
    QString t = QString::number(fps);
    if (fps_combo_->findText(t) < 0) {
        // Insert numerically: model()->sort(0) sorted strings, so "5" landed
        // after "30".
        int pos = 0;
        while (pos < fps_combo_->count() && fps_combo_->itemText(pos).toInt() < fps) ++pos;
        fps_combo_->insertItem(pos, t);
    }
    fps_combo_->setCurrentText(t);
    fps_combo_->blockSignals(false);
}

int CameraWidget::selectedFps() const {
    bool ok = false;
    int v = fps_combo_->currentText().toInt(&ok);
    return ok ? v : 15;
}

void CameraWidget::takeSnapshot() { canvas_->takeSnapshot(); }

void CameraWidget::setSnapshotDir(const QString& dir) {
    if (canvas_) canvas_->setSnapshotDir(dir);
}

cv::Mat CameraWidget::latestFrame() const {
    if (!canvas_ || !canvas_->hasFrame()) return cv::Mat();
    return canvas_->latestRawFrame();
}

// ---- PTZ via the local go2rtc motor API ----

void CameraWidget::ptzMove(int operation) {
    QString base, src;
    if (!net_ || !parseGo2rtcUrl(camera_->sourceUrl(), &base, &src)) return;
    QUrl url(base + "/api/xiaomi/motor");
    QUrlQuery q;
    q.addQueryItem("src", src);
    q.addQueryItem("operation", QString::number(operation));
    url.setQuery(q);
    QNetworkReply* reply = net_->post(QNetworkRequest(url), QByteArray());
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        if (reply->error() != QNetworkReply::NoError) {
            const QString msg = QString::fromUtf8(reply->readAll()).trimmed();
            ptz_pad_->setPositionText(msg.isEmpty() ? QStringLiteral("move failed") : msg);
        }
        reply->deleteLater();
        // The camera needs a moment to finish the step before it reports the
        // new position.
        QTimer::singleShot(450, this, &CameraWidget::ptzRefreshPosition);
    });
}

void CameraWidget::ptzRefreshPosition() {
    QString base, src;
    if (!net_ || !parseGo2rtcUrl(camera_->sourceUrl(), &base, &src)) return;
    QUrl url(base + "/api/xiaomi/motor/position");
    QUrlQuery q;
    q.addQueryItem("src", src);
    url.setQuery(q);
    QNetworkReply* reply = net_->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        const QByteArray body = reply->readAll();
        if (reply->error() == QNetworkReply::NoError) {
            const QJsonObject o = QJsonDocument::fromJson(body).object();
            ptz_pad_->setPositionText(QStringLiteral("%1° / %2°")
                                          .arg(o.value("angle").toInt())
                                          .arg(o.value("elevation").toInt()));
        } else {
            const QString msg = QString::fromUtf8(body).trimmed();
            ptz_pad_->setPositionText(msg.isEmpty() ? QStringLiteral("PTZ n/a") : msg);
        }
        reply->deleteLater();
    });
}

void CameraWidget::ptzRefreshPresets() {
    QString base, src;
    if (!net_ || !parseGo2rtcUrl(camera_->sourceUrl(), &base, &src)) return;
    QUrl url(base + "/api/xiaomi/motor/presets");
    QUrlQuery q;
    q.addQueryItem("src", src);
    url.setQuery(q);
    QNetworkReply* reply = net_->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        if (reply->error() == QNetworkReply::NoError) {
            const QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
            ptz_pad_->setPresets(o.keys());
        }
        reply->deleteLater();
    });
}

void CameraWidget::ptzPresetRequest(const QByteArray& verb, const QString& name,
                                    bool thenRefreshPos) {
    QString base, src;
    if (!net_ || !parseGo2rtcUrl(camera_->sourceUrl(), &base, &src)) return;
    QUrl url(base + "/api/xiaomi/motor/presets");
    QUrlQuery q;
    q.addQueryItem("src", src);
    q.addQueryItem("name", name);
    url.setQuery(q);
    QNetworkReply* reply = net_->sendCustomRequest(QNetworkRequest(url), verb);
    connect(reply, &QNetworkReply::finished, this, [this, reply, thenRefreshPos] {
        if (reply->error() != QNetworkReply::NoError) {
            const QString msg = QString::fromUtf8(reply->readAll()).trimmed();
            ptz_pad_->setPositionText(msg.isEmpty() ? QStringLiteral("preset failed") : msg);
        }
        reply->deleteLater();
        ptzRefreshPresets();
        if (thenRefreshPos) ptzRefreshPosition();
    });
}

}  // namespace ui
