#pragma once

#include <QPointF>
#include <QWidget>

class QComboBox;
class QLabel;
class QTimer;

namespace ui {

// Round thumbstick: drag away from the centre to pan / tilt. The dominant axis
// picks the motor direction, and it repeats while the knob stays outside the
// dead zone. Release to recentre.
class JoystickArea : public QWidget {
    Q_OBJECT
public:
    explicit JoystickArea(QWidget* parent = nullptr);

signals:
    // 1 = left, 2 = right, 3 = up, 4 = down, 0 = centred.
    void directionChanged(int operation);

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    void updateFromPoint(const QPointF& pos);
    void setDirection(int op);

    QPointF knob_{0.0, 0.0};
    bool dragging_ = false;
    int dir_ = 0;
    QTimer* repeat_ = nullptr;
};

// Floating, frameless PTZ panel. Drag its title bar to place it anywhere over
// the app UI. Has a thumbstick, hold-to-repeat arrow buttons, a position
// readout and the preset controls.
class PtzPad : public QWidget {
    Q_OBJECT
public:
    explicit PtzPad(QWidget* parent = nullptr);

    void showPad();
    void setPositionText(const QString& text);
    void setPresets(const QStringList& names);
    QString currentPreset() const;

signals:
    void moveRequested(int operation);
    void presetRequested(const QByteArray& verb, const QString& name,
                         bool thenRefreshPos);
    void savePresetRequested();
    void closeRequested();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    void beginDrag(const QPoint& global_pos);
    void dragTo(const QPoint& global_pos);

    QLabel* pos_ = nullptr;
    QComboBox* preset_ = nullptr;
    QLabel* pad_lbl_ = nullptr;
    QWidget* title_bar_ = nullptr;
    bool dragging_ = false;
    QPoint drag_offset_;
    bool placed_ = false;
    QPoint last_pos_;
};

}  // namespace ui
