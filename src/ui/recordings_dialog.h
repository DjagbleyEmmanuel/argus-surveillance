#pragma once

#include <QDialog>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QTabWidget>
#include <QWidget>

namespace ui {

// Media & Snapshot gallery. Mirrors ui/recordings_dialog.py.
class RecordingsDialog : public QDialog {
    Q_OBJECT
public:
    // media_root holds recordings/ and snapshots/ subfolders.
    explicit RecordingsDialog(QString media_root, QWidget* parent = nullptr);

    // Current root after the user may have changed it.
    QString mediaRoot() const { return media_root_; }

private slots:
    void refreshClips();
    void refreshSnapshots();
    void refreshAll();

private:
    void buildUi();
    void updateSummary();
    void playFile(const QString& path);
    void deleteFile(const QString& path, bool snapshot);
    void openFolder();
    void chooseStorageDirectory();

    QString media_root_;
    QString output_dir_;
    QString snapshot_dir_;

    QLabel* summary_label_ = nullptr;
    QListWidget* video_list_ = nullptr;
    QListWidget* snap_list_ = nullptr;
    QTabWidget* tabs_ = nullptr;
};

}  // namespace ui
