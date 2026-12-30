#include "ui/gamepad.h"

#include <QSocketNotifier>
#include <QTimer>

#include <cmath>
#include <cstdio>
#include <fcntl.h>
#include <linux/joystick.h>
#include <unistd.h>

namespace ui {

namespace {
constexpr int kStickDeadzone = 10000;  // of 32767
constexpr int kHatThreshold = 16000;
constexpr int kRepeatMs = 450;  // same cadence as the on-screen arrow keys
}  // namespace

Gamepad* Gamepad::instance() {
    static Gamepad* inst = new Gamepad;
    return inst;
}

Gamepad::Gamepad(QObject* parent) : QObject(parent) {
    repeat_ = new QTimer(this);
    repeat_->setInterval(kRepeatMs);
    connect(repeat_, &QTimer::timeout, this, [this] {
        if (dir_ != 0) emit directionChanged(dir_);
    });
    openDevice();
}

void Gamepad::openDevice() {
    for (int i = 0; i < 4; ++i) {
        const QString path = QStringLiteral("/dev/input/js%1").arg(i);
        const int fd = ::open(path.toLocal8Bit().constData(), O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        fd_ = fd;
        path_ = path;
        notifier_ = new QSocketNotifier(fd_, QSocketNotifier::Read, this);
        connect(notifier_, &QSocketNotifier::activated, this, &Gamepad::onReadable);
        // Drain the initial state events so a held stick at startup is seen.
        QTimer::singleShot(0, this, &Gamepad::onReadable);
        qInfo("gamepad: opened %s", path.toLocal8Bit().constData());
        return;
    }
    qInfo("gamepad: no readable /dev/input/js* device (controller offline or no permission)");
}

void Gamepad::onReadable() {
    if (fd_ < 0) return;
    struct js_event ev;
    bool changed = false;
    for (;;) {
        const ssize_t n = ::read(fd_, &ev, sizeof(ev));
        if (n != static_cast<ssize_t>(sizeof(ev))) break;
        if ((ev.type & 0x7f) == JS_EVENT_AXIS) {
            const int num = ev.number;
            if (num == 6) {
                hat_x_ = ev.value;
                changed = true;
            } else if (num == 7) {
                hat_y_ = ev.value;
                changed = true;
            } else if (num >= 0 && num < 8) {
                axes_[num] = ev.value;
                changed = true;
            }
        }
    }
    if (changed) recompute();
}

void Gamepad::recompute() {
    int op = 0;
    const int lx = axes_[0];
    const int ly = axes_[1];
    if (std::abs(lx) >= kStickDeadzone || std::abs(ly) >= kStickDeadzone) {
        if (std::abs(lx) >= std::abs(ly)) {
            op = lx < 0 ? 1 : 2;
        } else {
            op = ly < 0 ? 3 : 4;  // axis 1 is negative when the stick goes up
        }
    } else if (std::abs(hat_x_) >= kHatThreshold || std::abs(hat_y_) >= kHatThreshold) {
        if (std::abs(hat_x_) >= std::abs(hat_y_)) {
            op = hat_x_ < 0 ? 1 : 2;
        } else {
            op = hat_y_ < 0 ? 3 : 4;
        }
    }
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

}  // namespace ui
