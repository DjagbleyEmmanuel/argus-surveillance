#include "ui/device_controls_dialog.h"

#include <QComboBox>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QJsonObject>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QUrl>
#include <QUrlQuery>

namespace ui {

DeviceControlsDialog::DeviceControlsDialog(const QString& baseUrl,
                                           const QString& src, QWidget* parent)
    : QDialog(parent), base_url_(baseUrl), src_(src),
      net_(new QNetworkAccessManager(this)) {
    setWindowTitle(QString("Device Controls — %1").arg(src));
    resize(620, 720);

    auto* outer = new QVBoxLayout(this);
    auto* bar = new QHBoxLayout;
    auto* title = new QLabel(QString("Local MiOT controls for %1 (LAN, no cloud)").arg(src));
    status_ = new QLabel;
    status_->setStyleSheet("color:#f87171;");
    auto* reload = new QPushButton("Refresh");
    auto* close = new QPushButton("Close");
    bar->addWidget(title, 1);
    bar->addWidget(status_, 2);
    bar->addWidget(reload);
    bar->addWidget(close);
    outer->addLayout(bar);

    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    auto* holder = new QWidget;
    root_ = new QVBoxLayout(holder);
    root_->addStretch(1);
    scroll->setWidget(holder);
    outer->addWidget(scroll);

    connect(reload, &QPushButton::clicked, this, &DeviceControlsDialog::refresh);
    connect(close, &QPushButton::clicked, this, &QDialog::accept);
    refresh();
}

void DeviceControlsDialog::refresh() {
    while (root_->count() > 1) {
        QLayoutItem* item = root_->takeAt(0);
        delete item->widget();
        delete item;
    }
    QUrl url(base_url_ + "/api/xiaomi/miot");
    QUrlQuery q;
    q.addQueryItem("src", src_);
    q.addQueryItem("values", "1");
    url.setQuery(q);
    QNetworkReply* reply = net_->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        const QByteArray body = reply->readAll();
        const QString err = reply->errorString();
        reply->deleteLater();
        const QJsonObject doc = QJsonDocument::fromJson(body).object();
        if (doc.isEmpty()) {
            const QString detail = QString::fromUtf8(body).trimmed();
            status_->setText(detail.isEmpty() ? err : detail);
            auto* lb = new QLabel(QString("Could not load controls: %1")
                                      .arg(detail.isEmpty() ? err : detail));
            root_->insertWidget(0, lb);
            return;
        }
        status_->clear();
        auto* head = new QLabel(QString("DID %1 · %2%3").arg(
            QString::number(doc.value("did").toInt()),
            doc.value("model").toString(),
            doc.value("valuesError").toString().isEmpty()
                ? QString() : " · " + doc.value("valuesError").toString()));
        root_->insertWidget(0, head);

        const QJsonArray vals = doc.value("values").toArray();
        auto findValue = [&](int siid, int piid) -> QJsonValue {
            for (const auto& v : vals) {
                const QJsonObject o = v.toObject();
                if (o.value("siid").toInt() == siid && o.value("piid").toInt() == piid)
                    return o.value("value");
            }
            return QJsonValue::Null;
        };

        const QJsonArray controls = doc.value("controls").toArray();
        // Group controls preserving catalog order.
        QVector<QString> groups;
        QHash<QString, QJsonArray> byGroup;
        for (const auto& c : controls) {
            const QString g = c.toObject().value("group").toString("Other");
            if (!byGroup.contains(g)) groups.append(g);
            byGroup[g].append(c);
        }
        int pos = 0;
        for (const QString& g : groups) {
            auto* box = new QGroupBox(g);
            auto* grid = new QVBoxLayout(box);
            for (const auto& cv : byGroup.value(g)) {
                const QJsonObject c = cv.toObject();
                const int siid = c.value("siid").toInt();
                const int iid = c.value("iid").toInt();
                const QString name = c.value("name").toString();
                const QString fmt = c.value("format").toString();
                const QString access = c.value("access").toString();
                const bool writable = access.contains("write");
                auto* row = new QHBoxLayout;
                row->addWidget(new QLabel(name.isEmpty() ? QString("siid %1 / iid %2").arg(siid).arg(iid) : name), 1);

                auto setProp = [this, siid, iid, name](QJsonValue value) {
                    QUrl u(base_url_ + "/api/xiaomi/miot");
                    QUrlQuery q;
                    q.addQueryItem("src", src_);
                    q.addQueryItem("siid", QString::number(siid));
                    q.addQueryItem("piid", QString::number(iid));
                    q.addQueryItem("value", QString::fromUtf8(
                        QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact).mid(1).chopped(1)));
                    u.setQuery(q);
                    QNetworkRequest req(u);
                    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
                    QNetworkReply* r = net_->post(req, QByteArray());
                    connect(r, &QNetworkReply::finished, this, [this, r, name = name] {
                        const QByteArray body = r->readAll();
                        const QString err = r->error() == QNetworkReply::NoError
                                                ? QString() : QString::fromUtf8(body).trimmed();
                        r->deleteLater();
                        status_->setText(err.isEmpty()
                            ? QString("Set %1 OK").arg(name)
                            : QString("Set %1 failed: %2").arg(name, err));
                    });
                };

                const QJsonValue val = findValue(siid, iid);
                if (c.value("kind").toString() == "action") {
                    auto* btn = new QPushButton(name.isEmpty() ? QString("Run %1").arg(iid) : "Run");
                    btn->setMaximumWidth(120);
                    connect(btn, &QPushButton::clicked, this, [this, siid, iid, name] {
                        QUrl u(base_url_ + "/api/xiaomi/miot/action");
                        QUrlQuery q;
                        q.addQueryItem("src", src_);
                        q.addQueryItem("siid", QString::number(siid));
                        q.addQueryItem("aiid", QString::number(iid));
                        u.setQuery(q);
                        QNetworkRequest req(u);
                        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
                        QNetworkReply* r = net_->post(req, QByteArray());
                        connect(r, &QNetworkReply::finished, this, [this, r, name = name] {
                            const QByteArray body = r->readAll();
                            const QString err = r->error() == QNetworkReply::NoError
                                                    ? QString() : QString::fromUtf8(body).trimmed();
                            r->deleteLater();
                            status_->setText(err.isEmpty()
                                ? QString("Action %1 OK").arg(name)
                                : QString("Action %1 failed: %2").arg(name, err));
                        });
                    });
                    row->addWidget(btn);
                } else if (fmt == "bool" && writable) {
                    const bool known = !val.isNull();
                    const bool on = val.toBool(false);
                    auto* btn = new QPushButton(known ? (on ? "ON" : "OFF") : "—");
                    btn->setEnabled(known);
                    btn->setMaximumWidth(120);
                    btn->setStyleSheet(on ? "background:#16a34a;color:white;"
                                          : "background:#475569;color:white;");
                    connect(btn, &QPushButton::clicked, this, [btn, setProp, on] {
                        setProp(!on);
                        btn->setText(on ? "OFF" : "ON");
                    });
                    row->addWidget(btn);
                } else if (writable && (fmt == "uint8" || fmt == "uint16" ||
                                       fmt == "uint32" || fmt == "int" || fmt == "string")) {
                    auto* edit = new QLineEdit(val.isNull() ? QString() : val.toVariant().toString());
                    edit->setMaximumWidth(160);
                    auto* btn = new QPushButton("Set");
                    btn->setMaximumWidth(70);
                    connect(btn, &QPushButton::clicked, this, [edit, setProp, fmt] {
                        if (fmt == "string") setProp(edit->text());
                        else setProp(edit->text().toInt());
                    });
                    row->addWidget(edit);
                    row->addWidget(btn);
                } else {
                    auto* lb = new QLabel(val.isNull() ? "—" : val.toVariant().toString());
                    lb->setStyleSheet("color:#94a3b8;");
                    row->addWidget(lb);
                }
                grid->addLayout(row);
            }
            root_->insertWidget(pos++, box);
        }
    });
}

}  // namespace ui
