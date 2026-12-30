#include "core/phone_server.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QProcess>
#include <QRandomGenerator>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

#include <opencv2/opencv.hpp>

#include <algorithm>
#include <functional>

namespace core {

namespace {

constexpr int kMaxHeaderBytes = 16 * 1024;
constexpr int kMaxFrameBytes = 4 * 1024 * 1024;
constexpr int kMaxBuffered = kMaxHeaderBytes + kMaxFrameBytes + 64 * 1024;
constexpr int kMaxSessions = 16;
constexpr qint64 kSessionIdleMs = 10 * 60 * 1000;
constexpr qint64 kLiveWindowMs = 3000;

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

// Width/height straight from the JPEG SOF marker: no decode, sub-microsecond.
bool jpegSize(const QByteArray& d, int& w, int& h) {
    if (d.size() < 4 || static_cast<quint8>(d[0]) != 0xFF ||
        static_cast<quint8>(d[1]) != 0xD8)
        return false;
    int i = 2;
    while (i + 9 < d.size()) {
        if (static_cast<quint8>(d[i]) != 0xFF) {
            ++i;
            continue;
        }
        const quint8 marker = static_cast<quint8>(d[i + 1]);
        i += 2;
        if (marker == 0xD8 || marker == 0xD9 || (marker >= 0xD0 && marker <= 0xD7))
            continue;
        if (i + 2 > d.size()) break;
        const int len = (static_cast<quint8>(d[i]) << 8) | static_cast<quint8>(d[i + 1]);
        if (len < 2) break;
        if (marker >= 0xC0 && marker <= 0xC3 && i + 7 < d.size()) {
            h = (static_cast<quint8>(d[i + 3]) << 8) | static_cast<quint8>(d[i + 4]);
            w = (static_cast<quint8>(d[i + 5]) << 8) | static_cast<quint8>(d[i + 6]);
            return w > 0 && h > 0;
        }
        i += len;
    }
    return false;
}

QByteArray queryValue(const QByteArray& query, const QByteArray& key) {
    for (const QByteArray& part : query.split('&')) {
        const int eq = part.indexOf('=');
        if (eq <= 0) continue;
        if (part.left(eq) == key) return QUrl::fromPercentEncoding(part.mid(eq + 1)).toLatin1();
    }
    return {};
}

// The capture page. Self-contained: no CDN, no external asset, works offline.
const char* kCapturePage = R"ARGUSPAGE(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#08111f">
<title>Argus Phone Camera</title>
<style>
:root{--bg:#08111f;--panel:#0f1b2d;--line:rgba(148,163,184,.18);--fg:#e2e8f0;--dim:#94a3b8;--accent:#38bdf8;--ok:#4ade80;--bad:#f87171}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;height:100%;background:var(--bg);color:var(--fg);font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
body{display:flex;flex-direction:column;min-height:100dvh}
header{display:flex;align-items:center;gap:8px;padding:10px 14px;border-bottom:1px solid var(--line);font-weight:800;letter-spacing:.08em;font-size:12px}
header .dot{width:8px;height:8px;border-radius:50%;background:var(--bad)}
header .dot.on{background:var(--ok);box-shadow:0 0 8px var(--ok)}
header .sp{flex:1}
header .sid{color:var(--dim);font-weight:600;letter-spacing:0;font-size:11px;max-width:42vw;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.stage{position:relative;flex:1;min-height:0;background:#000;display:flex;align-items:center;justify-content:center;overflow:hidden}
video{width:100%;height:100%;object-fit:contain;background:#000}
.overlay{position:absolute;inset:0;display:flex;flex-direction:column;gap:10px;align-items:center;justify-content:center;text-align:center;padding:24px;color:var(--dim);font-size:14px;background:radial-gradient(circle at 50% 40%,rgba(56,189,248,.12),transparent 60%)}
.overlay b{color:var(--fg);font-size:18px}
.panel{padding:12px 14px calc(14px + env(safe-area-inset-bottom));border-top:1px solid var(--line);background:var(--panel)}
.row{display:flex;gap:8px;margin-bottom:10px;flex-wrap:wrap}
button{flex:1;min-width:120px;padding:12px 14px;border-radius:10px;border:1px solid var(--line);background:#16263d;color:var(--fg);font-weight:700;font-size:14px}
button.primary{background:linear-gradient(180deg,#0ea5e9,#0369a1);border-color:#38bdf8;color:#fff}
button.danger{background:#3b1620;border-color:#7f1d1d;color:#fecaca}
button:disabled{opacity:.4}
button.on{border-color:var(--accent);color:var(--accent);background:rgba(56,189,248,.15)}
select{width:100%;padding:9px 10px;border-radius:8px;background:#0b1626;color:var(--fg);border:1px solid var(--line);font-size:13px}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:8px}
label{display:flex;flex-direction:column;gap:4px;font-size:10px;text-transform:uppercase;letter-spacing:.08em;color:var(--dim)}
.stats{display:flex;justify-content:space-between;gap:8px;margin-top:10px;font-size:11px;color:var(--dim);font-variant-numeric:tabular-nums}
.stats b{color:var(--fg)}
.banner{margin:10px 14px 0;padding:9px 12px;border-radius:8px;background:rgba(251,191,36,.1);border:1px solid rgba(251,191,36,.35);color:#fcd34d;font-size:12px;line-height:1.4}
.banner:empty{display:none}
</style>
</head>
<body>
<header><span class="dot" id="dot"></span>&#9670; ARGUS PHONE CAM<span class="sp"></span><span class="sid" id="sidLabel"></span></header>
<div class="banner" id="banner"></div>
<div class="stage">
  <video id="preview" autoplay playsinline muted></video>
  <div class="overlay" id="overlay"><b>Ready</b><span>Start streaming to send this camera to Argus.</span></div>
</div>
<div class="panel">
  <div class="row">
    <button class="primary" id="startBtn">&#9654; Start Streaming</button>
    <button class="danger" id="stopBtn" disabled>&#9632; Stop</button>
  </div>
  <div class="row">
    <button id="flipBtn">&#10227; Flip Camera</button>
    <button id="torchBtn" disabled>&#128294; Torch</button>
  </div>
  <div class="grid">
    <label>Capture resolution
      <select id="sizeSel">
        <option value="1920">1080p</option>
        <option value="1280" selected>720p</option>
        <option value="960">540p</option>
        <option value="640">480p</option>
      </select>
    </label>
    <label>Frame rate
      <select id="fpsSel"><option>5</option><option selected>10</option><option>15</option><option>20</option><option>24</option></select>
    </label>
    <label>JPEG quality
      <select id="qualitySel"><option value="0.9">High</option><option value="0.75" selected>Medium</option><option value="0.55">Low</option></select>
    </label>
    <label>Camera
      <select id="facingSel"><option value="environment" selected>Rear</option><option value="user">Front</option></select>
    </label>
  </div>
  <div class="stats">
    <span>sent <b id="sent">0</b></span>
    <span>dropped <b id="dropped">0</b></span>
    <span><b id="rate">0</b> fps</span>
    <span><b id="kbps">0</b> kbit/s</span>
  </div>
</div>
<script>
(() => {
  const $ = id => document.getElementById(id);
  const qs = new URLSearchParams(location.search);
  const sid = qs.get('sid') || ('demo-' + Math.random().toString(36).slice(2, 10));
  $('sidLabel').textContent = sid;

  const video = $('preview'), overlay = $('overlay'), torchBtn = $('torchBtn');
  // Fixed outgoing geometry: changing capture resolution (or flipping the
  // camera) must not change the JPEG size mid-stream. A size change split the
  // tile in the desktop app, because the decoder kept the first frame's stride.
  const canvas = document.createElement('canvas');
  canvas.width = 1280;
  canvas.height = 720;
  const ctx = canvas.getContext('2d', { alpha: false, desynchronized: true });

  let stream = null, timer = null, inflight = false, facing = 'environment';
  let torchOn = false, sent = 0, dropped = 0;
  let winBytes = 0, winFrames = 0, winStart = performance.now();

  if (!window.isSecureContext || !navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
    $('banner').textContent = 'Camera access requires a secure (HTTPS) page. Open the link shown in Argus and accept the certificate warning once.';
    $('startBtn').disabled = true;
  }

  function activeTrack() {
    return stream && stream.getVideoTracks().length ? stream.getVideoTracks()[0] : null;
  }

  function stopTracks() {
    if (stream) { stream.getTracks().forEach(t => t.stop()); stream = null; }
  }

  function refreshTorch() {
    const track = activeTrack();
    const caps = track && track.getCapabilities ? track.getCapabilities() : {};
    torchBtn.disabled = !caps.torch;
    torchBtn.classList.toggle('on', !!torchOn);
    torchBtn.textContent = torchOn ? '\u{1F526} Torch ON' : '\u{1F526} Torch';
  }

  async function start() {
    try {
      stopTracks();
      torchOn = false;
      const size = +$('sizeSel').value;
      stream = await navigator.mediaDevices.getUserMedia({
        audio: false,
        video: {
          facingMode: { ideal: facing },
          width: { ideal: size },
          height: { ideal: Math.round(size * 9 / 16) }
        }
      });
      video.srcObject = stream;
      await video.play();
      overlay.style.display = 'none';
      $('dot').classList.add('on');
      $('startBtn').disabled = true;
      $('stopBtn').disabled = false;
      clearInterval(timer);
      timer = setInterval(tick, Math.max(20, 1000 / +$('fpsSel').value));
      refreshTorch();
      if ('wakeLock' in navigator) navigator.wakeLock.request('screen').catch(() => {});
    } catch (e) {
      overlay.style.display = 'flex';
      overlay.innerHTML = '<b>Camera unavailable</b><span>' + (e.message || e) + '</span>';
    }
  }

  function stop() {
    clearInterval(timer); timer = null;
    stopTracks();
    torchOn = false;
    refreshTorch();
    video.srcObject = null;
    overlay.style.display = 'flex';
    overlay.innerHTML = '<b>Stopped</b><span>Start streaming to send this camera to Argus.</span>';
    $('dot').classList.remove('on');
    $('startBtn').disabled = false;
    $('stopBtn').disabled = true;
  }

  function tick() {
    if (inflight || !stream || video.readyState < 2 || !video.videoWidth) return;
    // Letterbox into the fixed 1280x720 stream canvas.
    const s = Math.min(canvas.width / video.videoWidth, canvas.height / video.videoHeight);
    const dw = Math.round(video.videoWidth * s), dh = Math.round(video.videoHeight * s);
    ctx.fillStyle = '#000';
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    ctx.drawImage(video, (canvas.width - dw) / 2, (canvas.height - dh) / 2, dw, dh);
    canvas.toBlob(async blob => {
      if (!blob) return;
      inflight = true;
      try {
        const res = await fetch('/frame?sid=' + encodeURIComponent(sid), {
          method: 'POST',
          headers: { 'Content-Type': 'image/jpeg' },
          body: blob,
          cache: 'no-store'
        });
        if (res.ok) { sent++; winFrames++; winBytes += blob.size; }
        else dropped++;
      } catch (e) { dropped++; }
      finally { inflight = false; }
    }, 'image/jpeg', +$('qualitySel').value);
  }

  setInterval(() => {
    const now = performance.now(), dt = (now - winStart) / 1000;
    if (dt >= 1) {
      $('rate').textContent = (winFrames / dt).toFixed(1);
      $('kbps').textContent = Math.round(winBytes * 8 / 1000 / dt);
      winFrames = 0; winBytes = 0; winStart = now;
    }
    $('sent').textContent = sent;
    $('dropped').textContent = dropped;
  }, 500);

  $('startBtn').onclick = start;
  $('stopBtn').onclick = stop;
  $('flipBtn').onclick = () => {
    facing = facing === 'environment' ? 'user' : 'environment';
    $('facingSel').value = facing;
    if (stream) start();
  };
  $('facingSel').onchange = e => { facing = e.target.value; if (stream) start(); };
  $('sizeSel').onchange = async () => {
    const track = activeTrack();
    if (!track) return;
    const size = +$('sizeSel').value;
    try {
      await track.applyConstraints({ width: { ideal: size }, height: { ideal: Math.round(size * 9 / 16) } });
    } catch (e) { /* keep the current capture size */ }
  };
  $('fpsSel').onchange = () => {
    if (!timer) return;
    clearInterval(timer);
    timer = setInterval(tick, Math.max(20, 1000 / +$('fpsSel').value));
  };
  torchBtn.onclick = async () => {
    const track = activeTrack();
    if (!track) return;
    const want = !torchOn;
    try {
      await track.applyConstraints({ advanced: [{ torch: want }] });
      torchOn = want;
    } catch (e) {
      torchBtn.disabled = true;
    }
    refreshTorch();
  };
  document.addEventListener('visibilitychange', () => { if (document.hidden && stream) stop(); });
  window.addEventListener('pagehide', stop);
})();
</script>
</body>
</html>
)ARGUSPAGE";

}  // namespace

// A plain QTcpServer that upgrades each accepted socket to TLS itself.
// Qt 6.4's QSslServer never emitted newConnection() for clients that completed
// the handshake, so the HTTPS side of the receiver silently accepted and then
// ignored every request. Driving QSslSocket directly also lets us put a hard
// timeout on a connection that never finishes its handshake.
namespace {

class SslListener : public QTcpServer {
public:
    SslListener(const QSslConfiguration& cfg, std::function<void(QSslSocket*)> on_ready,
                QObject* parent)
        : QTcpServer(parent), cfg_(cfg), on_ready_(std::move(on_ready)) {}

protected:
    void incomingConnection(qintptr fd) override {
        auto* sock = new QSslSocket(this);
        if (!sock->setSocketDescriptor(fd)) {
            sock->deleteLater();
            return;
        }
        sock->setSslConfiguration(cfg_);
        sock->setPeerVerifyMode(QSslSocket::VerifyNone);
        connect(sock, &QSslSocket::sslErrors, sock,
                [](const QList<QSslError>&) { /* self-signed is expected */ });
        connect(sock, &QSslSocket::encrypted, this, [this, sock] {
            if (!sock->isEncrypted()) return;
            on_ready_(sock);
        });
        connect(sock, &QSslSocket::disconnected, sock, &QObject::deleteLater);
        connect(sock, &QSslSocket::errorOccurred, sock,
                [sock](QAbstractSocket::SocketError) { sock->deleteLater(); });
        // A peer that connects and then never handshakes must not hold a
        // socket (and its TLS buffers) for the whole session.
        auto* handshake = new QTimer(sock);
        handshake->setSingleShot(true);
        handshake->setInterval(10000);
        connect(handshake, &QTimer::timeout, sock, [sock] {
            if (!sock->isEncrypted()) sock->abort();
        });
        handshake->start();
        sock->startServerEncryption();
    }

private:
    QSslConfiguration cfg_;
    std::function<void(QSslSocket*)> on_ready_;
};

}  // namespace

// ---------------------------------------------------------------------------
// PhoneCameraServer
// ---------------------------------------------------------------------------

PhoneCameraServer::PhoneCameraServer(QObject* parent) : QObject(parent) {
    http_ = new QTcpServer(this);
    connect(http_, &QTcpServer::newConnection, this,
            [this] { onNewConnection(http_); });
}

PhoneCameraServer::~PhoneCameraServer() { stop(); }

bool PhoneCameraServer::isListening() const {
    return http_ && http_->isListening();
}

bool PhoneCameraServer::ensureCertificate(QSslConfiguration* out) {
    const QString dir =
        QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/argus";
    QDir().mkpath(dir);
    const QString cert = dir + "/phone_cert.pem";
    const QString key = dir + "/phone_key.pem";

    if (!QFile::exists(cert) || !QFile::exists(key)) {
        QStringList sans{"IP:127.0.0.1"};
        for (const auto& ep : lanEndpoints()) sans << "IP:" + ep.address;
        QProcess p;
        p.start("openssl", {"req", "-x509", "-newkey", "rsa:2048", "-nodes",
                            "-keyout", key, "-out", cert, "-days", "3650",
                            "-subj", "/CN=Argus Phone Camera",
                            "-addext", "subjectAltName=" + sans.join(',')});
        if (!p.waitForFinished(30000) || p.exitCode() != 0) return false;
        QFile::setPermissions(key, QFile::ReadOwner | QFile::WriteOwner);
    }

    QFile cf(cert), kf(key);
    if (!cf.open(QIODevice::ReadOnly) || !kf.open(QIODevice::ReadOnly)) return false;
    const QSslCertificate certificate(cf.readAll(), QSsl::Pem);
    const QSslKey ssl_key(kf.readAll(), QSsl::Rsa, QSsl::Pem);
    if (certificate.isNull() || ssl_key.isNull()) return false;

    *out = QSslConfiguration::defaultConfiguration();
    out->setLocalCertificate(certificate);
    out->setPrivateKey(ssl_key);
    out->setPeerVerifyMode(QSslSocket::VerifyNone);
    out->setProtocol(QSsl::TlsV1_2OrLater);
    return true;
}

bool PhoneCameraServer::start(quint16 preferred, quint16 secure_preferred) {
    stop();

    for (quint16 p = preferred; p < preferred + 10 && p != 0; ++p) {
        if (http_->listen(QHostAddress::LocalHost, p)) { port_ = p; break; }
    }
    if (port_ == 0) return false;

    // The phone page needs TLS (getUserMedia only exists in a secure context).
    // If the certificate cannot be produced, keep the loopback consumer alive
    // and let the UI explain that phone capture is unavailable.
    QSslConfiguration cfg;
    if (ensureCertificate(&cfg)) {
        auto* secure = new SslListener(cfg,
                                       [this](QSslSocket* sock) { setupSocket(sock); }, this);
        for (quint16 p = secure_preferred; p < secure_preferred + 10 && p != 0; ++p) {
            if (secure->listen(QHostAddress::Any, p)) { secure_port_ = p; break; }
        }
        if (secure_port_ != 0) {
            secure_ = secure;
        } else {
            delete secure;
        }
    }

    heartbeat_ = new QTimer(this);
    heartbeat_->setInterval(500);
    connect(heartbeat_, &QTimer::timeout, this, &PhoneCameraServer::heartbeat);
    heartbeat_->start();

    prune_ = new QTimer(this);
    prune_->setInterval(60 * 1000);
    connect(prune_, &QTimer::timeout, this, &PhoneCameraServer::prune);
    prune_->start();
    return true;
}

void PhoneCameraServer::stop() {
    if (heartbeat_) { heartbeat_->stop(); heartbeat_->deleteLater(); heartbeat_ = nullptr; }
    if (prune_) { prune_->stop(); prune_->deleteLater(); prune_ = nullptr; }
    // Abort accepted sockets before forgetting them: closing the listeners does
    // not close established connections, and a restarted server must not have
    // old clients feeding its bookkeeping.
    const auto socks = clients_.keys();
    for (QTcpSocket* sock : socks) {
        sock->disconnect(this);
        sock->abort();
        sock->deleteLater();
    }
    clients_.clear();
    sessions_.clear();
    if (http_) http_->close();
    if (secure_) { secure_->close(); secure_->deleteLater(); secure_ = nullptr; }
    port_ = 0;
    secure_port_ = 0;
}

QString PhoneCameraServer::newSessionId() {
    static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    QString id;
    id.reserve(14);
    for (int i = 0; i < 14; ++i)
        id += QLatin1Char(alphabet[QRandomGenerator::system()->bounded(
            static_cast<int>(sizeof(alphabet) - 1))]);
    return id;
}

QString PhoneCameraServer::streamUrl(const QString& sid) const {
    return QString("http://127.0.0.1:%1/s/%2.mjpg").arg(port_).arg(sid);
}

QString PhoneCameraServer::phoneUrl(const QString& sid) const {
    const auto eps = lanEndpoints();
    if (eps.isEmpty()) return {};
    const QString& addr = eps.first().address;
    const QString host = addr.contains(':') ? "[" + addr + "]" : addr;
    if (secure_port_ != 0)
        return QString("https://%1:%2/?sid=%3").arg(host).arg(secure_port_).arg(sid);
    return QString("http://%1:%2/?sid=%3").arg(host).arg(port_).arg(sid);
}

QString PhoneCameraServer::retargetLoopbackUrl(const QString& url, quint16 port) {
    QUrl u(url);
    if (u.host() != "127.0.0.1" && u.host() != "localhost") return url;
    if (u.port() == port) return url;
    u.setPort(port);
    return u.toString();
}

QString PhoneCameraServer::sessionFromUrl(const QString& url) {
    const int marker = url.indexOf(QStringLiteral("/s/"));
    if (marker < 0) return {};
    const int end = url.indexOf(QStringLiteral(".mjpg"), marker + 3);
    if (end < 0) return {};
    return url.mid(marker + 3, end - marker - 3);
}

void PhoneCameraServer::disconnectConsumers(const QString& sid) {
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) return;
    dropConsumers(*it);
    emit sessionsChanged();
}

void PhoneCameraServer::dropConsumers(Session& session) {
    for (Consumer& c : session.consumers) {
        if (!c.sock) continue;
        // The socket's disconnected handler is disconnected below, so erase its
        // bookkeeping here: otherwise clients_ keeps a dangling pointer and the
        // next server access (e.g. stop()) touches freed memory.
        clients_.remove(c.sock);
        c.sock->disconnect(this);  // no re-entry into dropSocket
        c.sock->abort();
        c.sock->deleteLater();
    }
    session.consumers.clear();
}

PhoneCameraServer::SessionInfo PhoneCameraServer::sessionInfo(const QString& sid) const {
    SessionInfo info;
    info.sid = sid;
    info.lastFrameMs = -1;
    auto it = sessions_.constFind(sid);
    if (it == sessions_.constEnd()) return info;
    const Session& s = *it;
    info.live = s.lastFrameMs > 0 && nowMs() - s.lastFrameMs < kLiveWindowMs;
    info.width = s.width;
    info.height = s.height;
    info.fps = s.fps;
    info.lastFrameMs = s.lastFrameMs > 0 ? nowMs() - s.lastFrameMs : -1;
    info.bytes = s.bytes;
    info.consumers = s.consumers.size();
    info.peer = s.peer;
    return info;
}

QStringList PhoneCameraServer::sessions() const {
    return sessions_.keys();
}

QVector<PhoneCameraServer::Endpoint> PhoneCameraServer::lanEndpoints() {
    QVector<Endpoint> out;
    for (const QNetworkInterface& ni : QNetworkInterface::allInterfaces()) {
        const auto flags = ni.flags();
        if (!(flags & QNetworkInterface::IsUp) || (flags & QNetworkInterface::IsLoopBack))
            continue;
        const QString name = ni.name().toLower();
        // Virtual/container bridges are reachable only from the host itself.
        if (name.startsWith("docker") || name.startsWith("veth") ||
            name.startsWith("br-") || name.startsWith("virbr"))
            continue;
        for (const QNetworkAddressEntry& e : ni.addressEntries()) {
            if (e.ip().protocol() != QAbstractSocket::IPv4Protocol) continue;
            Endpoint ep;
            ep.address = e.ip().toString();
            ep.iface = ni.name();
            const QString human = ni.humanReadableName().toLower();
            if (name.startsWith("bnep") || name.startsWith("bt") || human.contains("bluetooth"))
                ep.kind = "Bluetooth";
            else if (name.startsWith("wl") || human.contains("wi-fi") || human.contains("wifi") ||
                     human.contains("wireless"))
                ep.kind = "Wi-Fi";
            else if (name.startsWith("en") || name.startsWith("eth"))
                ep.kind = "Ethernet";
            else
                ep.kind = "Other";
            out.push_back(ep);
        }
    }
    // Wi-Fi first (the usual phone link), then Bluetooth PAN, then the rest.
    auto rank = [](const Endpoint& e) {
        if (e.kind == "Wi-Fi") return 0;
        if (e.kind == "Bluetooth") return 1;
        if (e.kind == "Ethernet") return 2;
        return 3;
    };
    std::stable_sort(out.begin(), out.end(),
                     [&](const Endpoint& a, const Endpoint& b) { return rank(a) < rank(b); });
    return out;
}

// ---------------------------------------------------------------------------
// sockets + HTTP
// ---------------------------------------------------------------------------

void PhoneCameraServer::onNewConnection(QTcpServer* server) {
    while (QTcpSocket* sock = server->nextPendingConnection()) setupSocket(sock);
}

void PhoneCameraServer::setupSocket(QTcpSocket* sock) {
    clients_.insert(sock, Client{});
    connect(sock, &QTcpSocket::readyRead, this, [this, sock] { process(sock); });
    connect(sock, &QTcpSocket::disconnected, this, [this, sock] { dropSocket(sock); });
}

void PhoneCameraServer::dropSocket(QTcpSocket* sock) {
    if (auto it = clients_.find(sock); it != clients_.end()) {
        if (it->streaming) {
            auto sit = sessions_.find(it->sid);
            if (sit != sessions_.end()) {
                auto& consumers = sit->consumers;
                consumers.erase(std::remove_if(consumers.begin(), consumers.end(),
                                               [sock](const Consumer& c) {
                                                   return c.sock == sock;
                                               }),
                                consumers.end());
            }
            emit sessionsChanged();
        }
        clients_.erase(it);
    }
    sock->deleteLater();
}

void PhoneCameraServer::process(QTcpSocket* sock) {
    auto it = clients_.find(sock);
    if (it == clients_.end()) return;
    Client& c = *it;
    if (c.streaming) {
        // A streaming response has no request body; discard anything the
        // client sends so the buffer cannot grow.
        sock->readAll();
        return;
    }

    c.in += sock->readAll();
    if (c.in.size() > kMaxBuffered) {
        sock->abort();
        return;
    }

    while (true) {
        const int hdr_end = c.in.indexOf("\r\n\r\n");
        if (hdr_end < 0) {
            if (c.in.size() > kMaxHeaderBytes) sock->abort();
            return;
        }
        const QByteArray head = c.in.left(hdr_end);
        const QList<QByteArray> lines = head.split('\n');
        const QByteArray request_line = lines.value(0).trimmed();
        const int sp1 = request_line.indexOf(' ');
        if (sp1 <= 0) {
            sock->abort();
            return;
        }
        const int sp2 = request_line.indexOf(' ', sp1 + 1);
        const QByteArray method = request_line.left(sp1);
        const QByteArray target =
            sp2 > sp1 ? request_line.mid(sp1 + 1, sp2 - sp1 - 1) : request_line.mid(sp1 + 1);

        qint64 content_length = 0;
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines[i].trimmed();
            const int colon = line.indexOf(':');
            if (colon <= 0) continue;
            if (line.left(colon).trimmed().toLower() == "content-length") {
                bool ok = false;
                content_length = line.mid(colon + 1).trimmed().toLongLong(&ok);
                if (!ok) content_length = 0;
            }
        }
        if (content_length < 0 || content_length > kMaxFrameBytes) {
            sock->abort();
            return;
        }
        if (c.in.size() < hdr_end + 4 + content_length) return;  // body still arriving

        const QByteArray body = c.in.mid(hdr_end + 4, content_length);
        c.in.remove(0, hdr_end + 4 + content_length);
        handleRequest(sock, method, target, body);
        if (c.streaming || sock->state() != QAbstractSocket::ConnectedState) {
            c.in.clear();
            return;
        }
        if (c.in.isEmpty()) return;
    }
}

void PhoneCameraServer::handleRequest(QTcpSocket* sock, const QByteArray& method,
                                      const QByteArray& target, const QByteArray& body) {
    QByteArray path = target, query;
    const int q = target.indexOf('?');
    if (q >= 0) {
        path = target.left(q);
        query = target.mid(q + 1);
    }
    const QByteArray sid_raw = queryValue(query, "sid");
    const QString sid = QString::fromLatin1(sid_raw);

    if (method == "GET" && (path == "/" || path == "/index.html")) {
        respond(sock, 200, "OK", "text/html; charset=utf-8", QByteArray(kCapturePage));
        return;
    }
    if (method == "POST" && path == "/frame") {
        if (sid.isEmpty() || body.size() < 4 ||
            static_cast<quint8>(body[0]) != 0xFF || static_cast<quint8>(body[1]) != 0xD8) {
            respond(sock, 400, "Bad Request", "text/plain", "bad frame");
            return;
        }
        ingest(sid, body, sock->peerAddress().toString());
        respond(sock, 204, "No Content", {}, {});
        return;
    }
    if (method == "GET" && path.startsWith("/s/") && path.endsWith(".mjpg")) {
        startMjpeg(sock, QString::fromLatin1(
                            path.mid(3, path.size() - 3 - static_cast<int>(qstrlen(".mjpg")))));
        return;
    }
    if (method == "GET" && path == "/status") {
        // Aggregate only: session ids are capability tokens for /frame, so
        // listing them here would let anyone on the LAN inject into a feed.
        QJsonObject root;
        root.insert("listening", isListening());
        root.insert("sessions", sessions_.size());
        int consumers = 0;
        for (const auto& s : sessions_) consumers += s.consumers.size();
        root.insert("consumers", consumers);
        respond(sock, 200, "OK", "application/json",
                QJsonDocument(root).toJson(QJsonDocument::Compact));
        return;
    }
    if (method == "GET" && path == "/favicon.ico") {
        respond(sock, 204, "No Content", {}, {});
        return;
    }
    respond(sock, 404, "Not Found", "text/plain", "not found");
}

void PhoneCameraServer::respond(QTcpSocket* sock, int code, const char* reason,
                                const QByteArray& content_type, const QByteArray& body) {
    if (!sock || sock->state() != QAbstractSocket::ConnectedState) return;
    QByteArray head;
    head += "HTTP/1.1 " + QByteArray::number(code) + ' ' + reason + "\r\n";
    if (!content_type.isEmpty()) head += "Content-Type: " + content_type + "\r\n";
    head += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: keep-alive\r\n\r\n";
    sock->write(head);
    if (!body.isEmpty()) sock->write(body);
}

void PhoneCameraServer::startMjpeg(QTcpSocket* sock, const QString& sid) {
    Session& session = sessions_[sid];
    const QByteArray head =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=argusframe\r\n"
        "Cache-Control: no-store, no-cache, must-revalidate\r\n"
        "Pragma: no-cache\r\n"
        "Connection: close\r\n\r\n";
    sock->write(head);

    Consumer consumer;
    consumer.sock = sock;
    session.consumers.push_back(consumer);

    auto it = clients_.find(sock);
    if (it != clients_.end()) {
        it->streaming = true;
        it->sid = sid;
        it->in.clear();
    }
    pushFrame(session, true);
    emit sessionsChanged();
}

void PhoneCameraServer::ingest(const QString& sid, const QByteArray& jpeg,
                               const QString& peer) {
    Session& s = sessions_[sid];
    const qint64 now = nowMs();

    // A frame whose dimensions differ from the running stream cannot be spliced
    // into it: the consumer's decoder keeps the first frame's stride and draws a
    // sheared, split image (the "two cameras with a green line" symptom). Cut
    // the stream so the capture pipeline reopens it at the new size.
    int nw = 0, nh = 0;
    const bool sized = jpegSize(jpeg, nw, nh);
    if (sized && s.width > 0 && s.height > 0 && (nw != s.width || nh != s.height) &&
        now - s.lastResizeMs > 3000 && !s.consumers.isEmpty()) {
        qInfo("phone: stream %s changed size %dx%d -> %dx%d; resetting consumers",
              qPrintable(sid), s.width, s.height, nw, nh);
        dropConsumers(s);
        s.lastResizeMs = now;
    }

    s.jpeg = jpeg;  // implicit share: only the refcount moves
    ++s.seq;
    s.lastFrameMs = now;
    s.bytes += jpeg.size();
    s.peer = peer;
    if (sized) {
        s.width = nw;
        s.height = nh;
    }

    if (s.fpsStartMs == 0) s.fpsStartMs = s.lastFrameMs;
    ++s.fpsFrames;
    const qint64 span = s.lastFrameMs - s.fpsStartMs;
    if (span >= 1000) {
        s.fps = s.fpsFrames * 1000.0 / span;
        s.fpsFrames = 0;
        s.fpsStartMs = s.lastFrameMs;
    }
    pushFrame(s, false);
}

const QByteArray& PhoneCameraServer::placeholder() {
    if (placeholder_.isEmpty()) {
        cv::Mat img(360, 640, CV_8UC3, cv::Scalar(11, 18, 32));
        cv::putText(img, "PHONE CAMERA", {188, 168}, cv::FONT_HERSHEY_SIMPLEX, 0.9,
                    cv::Scalar(210, 190, 120), 2, cv::LINE_AA);
        cv::putText(img, "waiting for phone...", {200, 204}, cv::FONT_HERSHEY_SIMPLEX,
                    0.6, cv::Scalar(140, 120, 90), 1, cv::LINE_AA);
        std::vector<uchar> buf;
        cv::imencode(".jpg", img, buf, {cv::IMWRITE_JPEG_QUALITY, 80});
        placeholder_ = QByteArray(reinterpret_cast<const char*>(buf.data()),
                                  static_cast<int>(buf.size()));
    }
    return placeholder_;
}

void PhoneCameraServer::pushFrame(Session& session, bool force) {
    const qint64 now = nowMs();
    // A phone that vanished must not leave its last frame frozen on screen
    // forever: after 3 s without an upload, switch the stream to the "waiting
    // for phone" card. The stream itself stays open, so reconnecting needs no
    // reopen of the capture pipeline.
    const bool stale = session.lastFrameMs == 0 || now - session.lastFrameMs > 3000;
    const QByteArray& data = stale ? placeholder() : session.jpeg;
    if (data.isEmpty()) return;
    for (int i = session.consumers.size() - 1; i >= 0; --i) {
        Consumer& c = session.consumers[i];
        if (!c.sock || c.sock->state() != QAbstractSocket::ConnectedState) {
            session.consumers.removeAt(i);
            continue;
        }
        const bool fresh = c.lastSeq != session.seq;
        if (!fresh && !force && now - c.lastSendMs < 500) continue;
        // Backpressure: a stalled consumer must never make the server buffer
        // unbounded video. Drop the frame instead; it will get the next one.
        if (c.sock->bytesToWrite() > 1024 * 1024) continue;
        const QByteArray head = "--argusframe\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                                QByteArray::number(data.size()) + "\r\n\r\n";
        c.sock->write(head);
        c.sock->write(data);
        c.sock->write("\r\n");
        c.lastSeq = session.seq;
        c.lastSendMs = now;
    }
}

void PhoneCameraServer::heartbeat() {
    const qint64 now = nowMs();
    for (auto& s : sessions_) {
        if (s.consumers.isEmpty()) continue;
        // Keep the MJPEG consumer alive between phone frames: CameraSource's
        // read timeout is 3 s, so a silent stream would be treated as dead.
        bool stale = s.lastFrameMs == 0 || now - s.lastFrameMs >= 500;
        if (stale) pushFrame(s, true);
    }
}

void PhoneCameraServer::prune() {
    const qint64 now = nowMs();
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        const Session& s = it.value();
        const bool idle = s.consumers.isEmpty() &&
                          (s.lastFrameMs == 0 || now - s.lastFrameMs > kSessionIdleMs);
        if (idle)
            it = sessions_.erase(it);
        else
            ++it;
    }
    // Bound memory even if somebody keeps minting fresh session ids.
    while (sessions_.size() > kMaxSessions) {
        auto oldest = sessions_.begin();
        for (auto it = sessions_.begin(); it != sessions_.end(); ++it)
            if (it->lastFrameMs < oldest->lastFrameMs) oldest = it;
        sessions_.erase(oldest);
    }
}

}  // namespace core
