#include "ui/ptz_pad.h"

#include "ui/gamepad.h"

#include <QComboBox>
#include <QEvent>
#include <QGraphicsDropShadowEffect>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace ui {

namespace {

QString padButtonStyle(const QString& color, const QString& hover) {
    return QString(
        "QPushButton { background: rgba(30,41,59,0.85); border: 1px solid rgba(255,255,255,0.10);"
        "border-radius: 7px; color: %1; font-size: 11px; font-weight: 800; padding: 2px 4px; }"
        "QPushButton:hover { background: rgba(51,65,85,0.95); border-color: %1; color: %2; }"
        "QPushButton:pressed { background: rgba(56,189,248,0.30); }")
        .arg(color, hover);
}

}  // namespace

// ===========================================================================
// JoystickArea
// ===========================================================================
JoystickArea::JoystickArea(QWidget* parent) : QWidget(parent) {
    setFixedSize(132, 132);
    setCursor(Qt::OpenHandCursor);
    repeat_ = new QTimer(this);
    repeat_->setInterval(450);
    connect(repeat_, &QTimer::timeout, this, [this] {
        if (dir_ != 0) emit directionChanged(dir_);
    });
}

void JoystickArea::setDirection(int op) {
    if (op == dir_) return;
    dir_ = op;
    if (op != 0) {
        emit directionChanged(op);
        repeat_->start();
    } else {
        repeat_->stop();
        emit directionChanged(0);
    }
}

void JoystickArea::updateFromPoint(const QPointF& pos) {
    const QPointF center(width() / 2.0, height() / 2.0);
    const double ring_r = std::min(width(), height()) / 2.0 - 6.0;
    const double knob_r = 15.0;
    const double max_r = std::max(1.0, ring_r - knob_r);
    QPointF off = pos - center;
    const double len = std::hypot(off.x(), off.y());
    if (len > max_r) off *= max_r / len;
    knob_ = off;
    update();

    const double dead = ring_r * 0.28;
    if (std::hypot(off.x(), off.y()) < dead) {
        setDirection(0);
    } else if (std::abs(off.x()) >= std::abs(off.y())) {
        setDirection(off.x() < 0 ? 1 : 2);
    } else {
        setDirection(off.y() < 0 ? 3 : 4);
    }
}

void JoystickArea::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) return;
    dragging_ = true;
    setCursor(Qt::ClosedHandCursor);
    updateFromPoint(event->position());
}

void JoystickArea::mouseMoveEvent(QMouseEvent* event) {
    if (!dragging_) return;
    updateFromPoint(event->position());
}

void JoystickArea::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) return;
    dragging_ = false;
    setCursor(Qt::OpenHandCursor);
    knob_ = QPointF(0, 0);
    update();
    setDirection(0);
}

void JoystickArea::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QPointF c(width() / 2.0, height() / 2.0);
    const double ring_r = std::min(width(), height()) / 2.0 - 6.0;
    const double knob_r = 15.0;

    // base disc
    QRadialGradient g(c, ring_r);
    g.setColorAt(0.0, QColor(30, 41, 59, 240));
    g.setColorAt(1.0, QColor(10, 15, 28, 240));
    p.setPen(QPen(QColor(56, 189, 248, 150), 2.0));
    p.setBrush(g);
    p.drawEllipse(c, ring_r, ring_r);

    // dead-zone ring and direction marks
    p.setPen(QPen(QColor(148, 163, 184, 90), 1.0, Qt::DashLine));
    p.setBrush(Qt::NoBrush);
    p.drawEllipse(c, ring_r * 0.28, ring_r * 0.28);
    p.setPen(QPen(QColor(125, 211, 252, 200), 1.6));
    const double a = ring_r - 9.0;
    auto arrow = [&](double dx, double dy) {
        const QPointF tip(c.x() + dx * (a + 4), c.y() + dy * (a + 4));
        const QPointF base(c.x() + dx * a, c.y() + dy * a);
        QPointF px(-dy, dx);
        QPointF l = base + px * 5.0;
        QPointF r = base - px * 5.0;
        // base is between tip and center; put the wide part toward the centre
        QPainterPath path;
        path.moveTo(tip);
        path.lineTo(l - QPointF(dx, dy) * 0.0);
        path.lineTo(r);
        path.closeSubpath();
        p.drawPath(path);
    };
    arrow(-1, 0);
    arrow(1, 0);
    arrow(0, -1);
    arrow(0, 1);

    // knob
    const QPointF kc = c + knob_;
    QRadialGradient kg(kc - QPointF(4, 5), knob_r * 1.6);
    kg.setColorAt(0.0, QColor(186, 230, 253));
    kg.setColorAt(0.6, QColor(56, 189, 248));
    kg.setColorAt(1.0, QColor(14, 116, 144));
    p.setPen(QPen(QColor(224, 242, 254, 220), 1.5));
    p.setBrush(kg);
    p.drawEllipse(kc, knob_r, knob_r);
}

// ===========================================================================
// PtzPad
// ===========================================================================
PtzPad::PtzPad(QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint) {
    setAttribute(Qt::WA_TranslucentBackground);
    setWindowTitle(QStringLiteral("PTZ Control"));
    setObjectName(QStringLiteral("ptzPad"));

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(10, 10, 10, 10);

    auto* panel = new QWidget;
    panel->setObjectName(QStringLiteral("ptzPanel"));
    panel->setStyleSheet(
        "#ptzPanel { background: rgba(15,23,42,0.97);"
        " border: 1px solid rgba(56,189,248,0.55); border-radius: 12px; }");
    auto* shadow = new QGraphicsDropShadowEffect(panel);
    shadow->setBlurRadius(22);
    shadow->setOffset(0, 4);
    shadow->setColor(QColor(0, 0, 0, 180));
    panel->setGraphicsEffect(shadow);
    outer->addWidget(panel);

    auto* lay = new QVBoxLayout(panel);
    lay->setContentsMargins(10, 6, 10, 10);
    lay->setSpacing(6);

    // ---- draggable title bar ----
    title_bar_ = new QWidget;
    title_bar_->setStyleSheet("background: transparent;");
    title_bar_->setCursor(Qt::SizeAllCursor);
    auto* trow = new QHBoxLayout(title_bar_);
    trow->setContentsMargins(2, 0, 0, 0);
    trow->setSpacing(6);

    auto* title = new QLabel(QStringLiteral("PTZ  ⠿"));
    title->setStyleSheet(
        "color: #38bdf8; font-size: 11px; font-weight: 800; background: transparent;");
    title->setToolTip(QStringLiteral("Drag this bar to move the pad anywhere"));
    title->setCursor(Qt::SizeAllCursor);
    trow->addWidget(title);

    pad_lbl_ = new QLabel(QStringLiteral("🎮"));
    pad_lbl_->setToolTip(QStringLiteral(
        "Xbox controller ready: left stick or D-pad moves the camera"));
    pad_lbl_->setStyleSheet("color: #4ade80; font-size: 12px; background: transparent;");
    pad_lbl_->setVisible(Gamepad::instance()->available());
    trow->addWidget(pad_lbl_);
    trow->addStretch();

    pos_ = new QLabel(QStringLiteral("–"));
    pos_->setToolTip(QStringLiteral("Where the camera points (angle / elevation)"));
    pos_->setStyleSheet(
        "color: #94a3b8; font-size: 10px; font-weight: 700; background: transparent;");
    pos_->setMinimumWidth(64);
    trow->addWidget(pos_);

    auto* close_btn = new QPushButton(QStringLiteral("✕"));
    close_btn->setToolTip(QStringLiteral("Close the PTZ pad"));
    close_btn->setStyleSheet(padButtonStyle("#f43f5e", "#fda4af"));
    close_btn->setFixedSize(24, 22);
    close_btn->setCursor(Qt::ArrowCursor);
    trow->addWidget(close_btn);
    lay->addWidget(title_bar_);

    // ---- thumbstick ----
    auto* joy = new JoystickArea;
    lay->addWidget(joy, 0, Qt::AlignHCenter);
    connect(joy, &JoystickArea::directionChanged, this, [this](int op) {
        if (op != 0) emit moveRequested(op);
    });

    // ---- hold-to-repeat arrow buttons ----
    auto* arow = new QHBoxLayout;
    arow->setSpacing(4);
    arow->addStretch();
    auto make_arrow = [&](const QString& text, const QString& tip, int op) {
        auto* b = new QPushButton(text);
        b->setToolTip(tip);
        b->setStyleSheet(padButtonStyle("#38bdf8", "#7dd3fc"));
        b->setFixedSize(34, 24);
        b->setAutoRepeat(true);
        b->setAutoRepeatDelay(300);
        b->setAutoRepeatInterval(450);
        connect(b, &QPushButton::clicked, this, [this, op] { emit moveRequested(op); });
        return b;
    };
    arow->addWidget(make_arrow(QStringLiteral("◀"), QStringLiteral("Pan left"), 1));
    arow->addWidget(make_arrow(QStringLiteral("▲"), QStringLiteral("Tilt up"), 3));
    arow->addWidget(make_arrow(QStringLiteral("▼"), QStringLiteral("Tilt down"), 4));
    arow->addWidget(make_arrow(QStringLiteral("▶"), QStringLiteral("Pan right"), 2));
    arow->addStretch();
    lay->addLayout(arow);

    // ---- presets ----
    auto* prow = new QHBoxLayout;
    prow->setSpacing(4);
    preset_ = new QComboBox;
    preset_->setFixedHeight(24);
    preset_->setMinimumWidth(90);
    preset_->setToolTip(QStringLiteral("Saved camera positions (presets)"));
    prow->addWidget(preset_, 1);

    auto make_small = [&](const QString& text, const QString& tip, const QString& color) {
        auto* b = new QPushButton(text);
        b->setToolTip(tip);
        b->setStyleSheet(padButtonStyle(color, "#e2e8f0"));
        b->setFixedSize(32, 24);
        return b;
    };
    auto* go_btn = make_small(QStringLiteral("Go"),
                              QStringLiteral("Turn to the selected preset"), "#38bdf8");
    auto* save_btn = make_small(QStringLiteral("＋"),
                                QStringLiteral("Save the current position as a preset"),
                                "#4ade80");
    auto* del_btn = make_small(QStringLiteral("✕"),
                               QStringLiteral("Delete the selected preset"), "#f43f5e");
    prow->addWidget(go_btn);
    prow->addWidget(save_btn);
    prow->addWidget(del_btn);
    lay->addLayout(prow);

    connect(close_btn, &QPushButton::clicked, this, &PtzPad::closeRequested);
    connect(go_btn, &QPushButton::clicked, this, [this] {
        const QString name = currentPreset();
        if (!name.isEmpty()) emit presetRequested("POST", name, true);
    });
    connect(save_btn, &QPushButton::clicked, this, [this] {
        emit savePresetRequested();
    });
    connect(del_btn, &QPushButton::clicked, this, [this] {
        const QString name = currentPreset();
        if (!name.isEmpty()) emit presetRequested("DELETE", name, false);
    });

    // Drag from the title bar, its labels, or the empty panel background.
    title_bar_->installEventFilter(this);
    title->installEventFilter(this);
    pad_lbl_->installEventFilter(this);
    pos_->installEventFilter(this);
    panel->installEventFilter(this);
}

void PtzPad::showPad() {
    if (!placed_) {
        QPoint origin(80, 100);
        if (QWidget* pw = parentWidget())
            origin = pw->mapToGlobal(QPoint(40, 70));
        last_pos_ = origin;
        placed_ = true;
    }
    move(last_pos_);
    pad_lbl_->setVisible(Gamepad::instance()->available());
    show();
    raise();
}

void PtzPad::setPositionText(const QString& text) {
    pos_->setText(text);
    pos_->adjustSize();
}

void PtzPad::setPresets(const QStringList& names) {
    const QString keep = currentPreset();
    preset_->clear();
    preset_->addItems(names);
    const int idx = preset_->findText(keep);
    if (idx >= 0) preset_->setCurrentIndex(idx);
}

QString PtzPad::currentPreset() const {
    return preset_->currentText().trimmed();
}

void PtzPad::beginDrag(const QPoint& global_pos) {
    dragging_ = true;
    drag_offset_ = global_pos - frameGeometry().topLeft();
}

void PtzPad::dragTo(const QPoint& global_pos) {
    if (!dragging_) return;
    last_pos_ = global_pos - drag_offset_;
    move(last_pos_);
}

void PtzPad::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) beginDrag(event->globalPosition().toPoint());
}

void PtzPad::mouseMoveEvent(QMouseEvent* event) {
    dragTo(event->globalPosition().toPoint());
}

void PtzPad::mouseReleaseEvent(QMouseEvent*) {
    dragging_ = false;
}

bool PtzPad::eventFilter(QObject* watched, QEvent* event) {
    switch (event->type()) {
    case QEvent::MouseButtonPress: {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            beginDrag(me->globalPosition().toPoint());
            return true;
        }
        break;
    }
    case QEvent::MouseMove: {
        auto* me = static_cast<QMouseEvent*>(event);
        dragTo(me->globalPosition().toPoint());
        if (dragging_) return true;
        break;
    }
    case QEvent::MouseButtonRelease: {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton && dragging_) {
            dragging_ = false;
            return true;
        }
        break;
    }
    default:
        break;
    }
    return QWidget::eventFilter(watched, event);
}

}  // namespace ui
