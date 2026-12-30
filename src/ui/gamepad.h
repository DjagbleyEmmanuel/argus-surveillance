#pragma once

#include <QObject>

class QSocketNotifier;
class QTimer;

namespace ui {

// Reads a Linux joystick device (/dev/input/js*) directly, so no extra library
// is needed. An Xbox 360 pad shows up as /dev/input/js0 (xpad driver): left
// stick axes 0/1, D-pad hat axes 6/7. Emits one direction change when the stick
// leaves the dead zone and repeats while it stays held.
class Gamepad : public QObject {
    Q_OBJECT
public:
    static Gamepad* instance();
    bool available() const { return fd_ >= 0; }
    QString devicePath() const { return path_; }

signals:
    // 1 = left, 2 = right, 3 = up, 4 = down, 0 = released / centred.
    void directionChanged(int operation);

private:
    explicit Gamepad(QObject* parent = nullptr);
    void openDevice();
    void onReadable();
    void recompute();

    int fd_ = -1;
    QString path_;
    QSocketNotifier* notifier_ = nullptr;
    QTimer* repeat_ = nullptr;
    int axes_[8] = {0};
    int hat_x_ = 0;
    int hat_y_ = 0;
    int dir_ = 0;
};

}  // namespace ui
