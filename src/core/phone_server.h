#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

class QTcpServer;
class QTcpSocket;
class QTimer;
class QSslConfiguration;

namespace core {

// Receives camera frames from a phone (or any device) over the local network
// and republishes them as an MJPEG stream that CameraSource opens like any
// other HTTP camera.
//
// Two listeners, on purpose:
//   * loopback plain HTTP  (127.0.0.1:<port>)  -> /s/<sid>.mjpg for the app
//   * LAN HTTPS            (0.0.0.0:<secure>)  -> capture page + /frame upload
//
// The phone page needs a secure context: Chrome/Safari only expose
// getUserMedia() over HTTPS (or localhost). Serving the page over HTTPS with a
// self-signed certificate (accepted once on the phone) is what makes
// browser-based phone capture possible at all. The app's own consumer stays on
// loopback plain HTTP so FFmpeg/OpenCV does not have to negotiate a
// self-signed certificate.
//
// Everything runs on the GUI thread: frames are passed through as the JPEG the
// phone already encoded (no decode/re-encode), so the work per frame is a
// bounded memcpy plus a handful of socket writes.
class PhoneCameraServer : public QObject {
    Q_OBJECT
public:
    static constexpr quint16 kDefaultPort = 8777;
    static constexpr quint16 kDefaultSecurePort = 8778;

    explicit PhoneCameraServer(QObject* parent = nullptr);
    ~PhoneCameraServer() override;

    // Binds both listeners, walking forward up to 10 ports on conflict.
    // Returns true when the loopback MJPEG listener is up; securePort() is 0
    // if TLS could not be configured.
    bool start(quint16 preferred = kDefaultPort,
               quint16 secure_preferred = kDefaultSecurePort);
    void stop();

    bool isListening() const;
    quint16 port() const { return port_; }              // loopback MJPEG
    quint16 securePort() const { return secure_port_; }  // LAN HTTPS

    // Random, unguessable capability token that identifies one phone feed.
    static QString newSessionId();

    // URL the app's CameraSource opens (loopback, plain HTTP).
    QString streamUrl(const QString& sid) const;
    // URL to open on the phone (LAN, HTTPS). Empty when no LAN address exists.
    QString phoneUrl(const QString& sid) const;
    // Rewrite a saved loopback phone URL onto the port actually bound now.
    static QString retargetLoopbackUrl(const QString& url, quint16 port);
    // Session id embedded in a loopback stream URL (/s/<sid>.mjpg), or "".
    static QString sessionFromUrl(const QString& url);
    // Abort the MJPEG consumers of one session. A capture thread blocked
    // reading that stream wakes immediately (used before removing the camera).
    void disconnectConsumers(const QString& sid);

    struct SessionInfo {
        QString sid;
        bool live = false;
        int width = 0;
        int height = 0;
        double fps = 0.0;
        qint64 lastFrameMs = 0;  // ms since the last frame (-1: never)
        qint64 bytes = 0;
        int consumers = 0;
        QString peer;
    };
    SessionInfo sessionInfo(const QString& sid) const;
    QStringList sessions() const;

    // Every usable LAN address, Wi-Fi / Bluetooth PAN first. Bluetooth video
    // is not realistic, but a phone tethered over Bluetooth PAN reaches the
    // same listener, so the URL is equally valid there.
    struct Endpoint {
        QString address;
        QString iface;
        QString kind;  // "Wi-Fi" | "Bluetooth" | "Ethernet" | "Other"
    };
    static QVector<Endpoint> lanEndpoints();

signals:
    // Emitted when a phone starts/stops delivering frames or a stream is
    // consumed, so the UI can refresh its status line.
    void sessionsChanged();

private:
    struct Consumer {
        QTcpSocket* sock = nullptr;
        quint64 lastSeq = 0;
        qint64 lastSendMs = 0;
    };
    struct Session {
        QByteArray jpeg;      // latest frame exactly as received
        quint64 seq = 0;
        qint64 lastFrameMs = 0;
        qint64 bytes = 0;
        int width = 0;
        int height = 0;
        QString peer;
        QVector<Consumer> consumers;
        qint64 lastResizeMs = 0;  // cooldown for consumer resets on size change
        // 1-second fps window
        qint64 fpsStartMs = 0;
        int fpsFrames = 0;
        double fps = 0.0;
    };
    struct Client {
        QByteArray in;
        bool streaming = false;
        QString sid;
    };

    void onNewConnection(QTcpServer* server);
    void setupSocket(QTcpSocket* sock);
    void process(QTcpSocket* sock);
    void dropSocket(QTcpSocket* sock);
    void handleRequest(QTcpSocket* sock, const QByteArray& method,
                       const QByteArray& target, const QByteArray& body);
    void startMjpeg(QTcpSocket* sock, const QString& sid);
    void ingest(const QString& sid, const QByteArray& jpeg, const QString& peer);
    void pushFrame(Session& session, bool force);
    void dropConsumers(Session& session);
    void heartbeat();
    void prune();

    void respond(QTcpSocket* sock, int code, const char* reason,
                 const QByteArray& contentType, const QByteArray& body);
    const QByteArray& placeholder();

    static bool ensureCertificate(QSslConfiguration* out);

    QTcpServer* http_ = nullptr;
    QTcpServer* secure_ = nullptr;
    quint16 port_ = 0;
    quint16 secure_port_ = 0;
    QTimer* heartbeat_ = nullptr;
    QTimer* prune_ = nullptr;

    QHash<QString, Session> sessions_;
    QHash<QTcpSocket*, Client> clients_;
    QByteArray placeholder_;
};

}  // namespace core
