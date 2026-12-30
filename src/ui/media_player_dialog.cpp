#include "ui/media_player_dialog.h"

#include <QAudioOutput>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QResizeEvent>
#include <QPixmap>
#include <QUrl>
#include <QVBoxLayout>

#include <QTime>

namespace ui {

MediaPlayerDialog::MediaPlayerDialog(const QString& file_path, QWidget* parent)
    : QDialog(parent), file_path_(file_path) {
    setWindowTitle(QFileInfo(file_path).fileName());
    resize(900, 620);
    setMinimumSize(560, 420);

    QFileInfo info(file_path);
    QString ext = info.suffix().toLower();
    is_video_ = (ext == "mp4" || ext == "avi" || ext == "mkv" || ext == "mov");

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);

    if (is_video_) {
        video_widget_ = new QVideoWidget;
        video_widget_->setStyleSheet("background: #020208;");
        layout->addWidget(video_widget_, 1);

        player_ = new QMediaPlayer(this);
        auto* audio = new QAudioOutput(this);
        audio->setVolume(0.5);
        player_->setAudioOutput(audio);
        player_->setVideoOutput(video_widget_);
        player_->setSource(QUrl::fromLocalFile(file_path));

        // A codec the backend cannot handle used to leave a silent black area.
        error_label_ = new QLabel;
        error_label_->setWordWrap(true);
        error_label_->setStyleSheet("color:#f87171; font-weight:700; padding:4px 8px;");
        error_label_->hide();
        layout->addWidget(error_label_);
        connect(player_, &QMediaPlayer::errorOccurred, this,
                [this](QMediaPlayer::Error, const QString& err) {
                    error_label_->setText("Playback error: " +
                                          (err.isEmpty() ? QStringLiteral("unsupported codec?") : err));
                    error_label_->show();
                });

        auto* controls = new QHBoxLayout;
        play_btn_ = new QPushButton("⏸");
        play_btn_->setFixedWidth(56);
        seek_slider_ = new QSlider(Qt::Horizontal);
        time_label_ = new QLabel("00:00 / 00:00");
        time_label_->setStyleSheet("color: #94a3b8; font-size: 11px; font-weight: 700;");

        connect(play_btn_, &QPushButton::clicked, this, [this] {
            if (player_->playbackState() == QMediaPlayer::PlayingState)
                player_->pause();
            else
                player_->play();
        });
        connect(player_, &QMediaPlayer::playbackStateChanged, this, [this](QMediaPlayer::PlaybackState s) {
            play_btn_->setText(s == QMediaPlayer::PlayingState ? "⏸" : "▶");
        });
        connect(player_, &QMediaPlayer::positionChanged, this, &MediaPlayerDialog::onPositionChanged);
        connect(player_, &QMediaPlayer::durationChanged, this, &MediaPlayerDialog::onDurationChanged);
        // Three seek paths, each needed: dragging, releasing, and clicking the
        // groove (which only emits valueChanged). Click-to-seek did nothing
        // before because only sliderMoved was wired.
        connect(seek_slider_, &QSlider::sliderMoved, player_, &QMediaPlayer::setPosition);
        connect(seek_slider_, &QSlider::sliderReleased, this,
                [this] { player_->setPosition(seek_slider_->value()); });
        connect(seek_slider_, &QSlider::valueChanged, this, [this](int v) {
            if (!seek_slider_->isSliderDown()) player_->setPosition(v);
        });

        controls->addWidget(play_btn_);
        controls->addWidget(seek_slider_, 1);
        controls->addWidget(time_label_);
        layout->addLayout(controls);

        player_->play();
    } else {
        image_label_ = new QLabel;
        image_label_->setAlignment(Qt::AlignCenter);
        image_label_->setStyleSheet("background: #020208;");
        image_pixmap_ = QPixmap(file_path);
        if (!image_pixmap_.isNull())
            scaleImage();
        else
            image_label_->setText("Could not load image.");
        layout->addWidget(image_label_, 1);

        auto* close_btn = new QPushButton("Close");
        close_btn->setFixedWidth(100);
        auto* row = new QHBoxLayout;
        row->addStretch();
        row->addWidget(close_btn);
        connect(close_btn, &QPushButton::clicked, this, &QDialog::accept);
        layout->addLayout(row);
    }
}

void MediaPlayerDialog::onPositionChanged(qint64 pos) {
    if (!seek_slider_ || !player_) return;
    qint64 dur = player_->duration();
    if (dur > 0) seek_slider_->setMaximum(static_cast<int>(dur));
    // Do not fight the user while they drag the handle.
    if (!seek_slider_->isSliderDown()) {
        seek_slider_->blockSignals(true);
        seek_slider_->setValue(static_cast<int>(pos));
        seek_slider_->blockSignals(false);
    }

    auto fmt = [](qint64 ms) {
        return QTime(0, 0, 0, 0).addMSecs(static_cast<int>(ms)).toString("mm:ss");
    };
    time_label_->setText(QString("%1 / %2").arg(fmt(pos), fmt(dur)));
}

void MediaPlayerDialog::onDurationChanged(qint64 duration) {
    if (seek_slider_) seek_slider_->setMaximum(static_cast<int>(duration));
}

void MediaPlayerDialog::scaleImage() {
    if (!image_label_ || image_pixmap_.isNull()) return;
    image_label_->setPixmap(image_pixmap_.scaled(image_label_->size(),
                                                Qt::KeepAspectRatio,
                                                Qt::SmoothTransformation));
}

void MediaPlayerDialog::resizeEvent(QResizeEvent* event) {
    QDialog::resizeEvent(event);
    scaleImage();
}

}  // namespace ui
