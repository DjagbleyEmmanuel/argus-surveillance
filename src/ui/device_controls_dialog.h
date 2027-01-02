#pragma once

#include <QDialog>
#include <QString>

class QLabel;
class QNetworkAccessManager;
class QVBoxLayout;

namespace ui {

// Catalog-driven local MiOT control panel. Reads /api/xiaomi/miot?src=...&values=1
// from go2rtc and renders every readable/writable property and action for the
// camera model, with no hardcoded siid/piid tables in the client.
class DeviceControlsDialog : public QDialog {
    Q_OBJECT
public:
    DeviceControlsDialog(const QString& baseUrl, const QString& src,
                         QWidget* parent = nullptr);

private slots:
    void refresh();

private:
    QString base_url_;
    QString src_;
    QNetworkAccessManager* net_ = nullptr;
    QVBoxLayout* root_ = nullptr;
    QLabel* status_ = nullptr;
};

}  // namespace ui
