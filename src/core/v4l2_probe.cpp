#include "core/v4l2_probe.h"

#include <QDir>
#include <QFile>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace core {
namespace v4l2probe {

namespace {

// The videodev2.h shipped by older distros predates `struct v4l2_capable`
// (kernel >= 5.2 headers). The ABI has been frozen since 2.6.x, so declare the
// layout ourselves instead of depending on the uapi header vintage.
#ifndef V4L2_CAP_META_CAPTURE
#define V4L2_CAP_META_CAPTURE 0x00800000
#endif
#ifndef V4L2_CAP_DEVICE_CAPS
#define V4L2_CAP_DEVICE_CAPS 0x80000000
#endif
#ifndef V4L2_CAP_VIDEO_CAPTURE_MPLANE
#define V4L2_CAP_VIDEO_CAPTURE_MPLANE 0x00001000
#endif
#ifndef V4L2_FRMSIZE_TYPE_DISCRETE
#define V4L2_FRMSIZE_TYPE_DISCRETE 1
#endif
#ifndef V4L2_FRMSIZE_TYPE_STEPWISE
#define V4L2_FRMSIZE_TYPE_STEPWISE 3
#endif

struct QueryCap {
    __u8 driver[16];
    __u8 card[32];
    __u8 bus_info[32];
    __u32 version;
    __u32 capabilities;
    __u32 device_caps;
    __u32 reserved[3];
};

std::string trimmed(const __u8* buf, size_t len) {
    const char* p = reinterpret_cast<const char*>(buf);
    size_t n = 0;
    while (n < len && p[n] != '\0') ++n;
    std::string s(p, n);
    // v4l2 pads card/driver with trailing spaces.
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

std::string fourccOf(unsigned int v) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i)
        s[i] = static_cast<char>((v >> (8 * i)) & 0xFF);
    for (char& c : s)
        if (c < 32 || c > 126) c = '?';
    return s;
}

// RAII fd so every early return closes the node.
class Fd {
public:
    explicit Fd(const std::string& path) : fd_(-1) {
        // O_NONBLOCK: a wedged node must never hang the caller.
        fd_ = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    }
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }

private:
    int fd_;
};

}  // namespace

bool NodeInfo::canCapture() const {
    const unsigned caps = device_caps ? device_caps : capabilities;
    return (caps & V4L2_CAP_VIDEO_CAPTURE) != 0;
}

bool NodeInfo::isMetadataOnly() const {
    const unsigned caps = device_caps ? device_caps : capabilities;
    return (caps & V4L2_CAP_META_CAPTURE) != 0 && (caps & V4L2_CAP_VIDEO_CAPTURE) == 0;
}

bool NodeInfo::canStream() const {
    const unsigned caps = device_caps ? device_caps : capabilities;
    return (caps & V4L2_CAP_STREAMING) != 0;
}

bool queryNode(const std::string& device, NodeInfo& out) {
    if (device.empty()) return false;
    Fd fd(device);
    if (!fd) return false;

    QueryCap cap;
    std::memset(&cap, 0, sizeof(cap));
    if (::ioctl(fd.get(), VIDIOC_QUERYCAP, &cap) != 0) return false;

    out.device = device;
    out.card = trimmed(cap.card, sizeof(cap.card));
    out.driver = trimmed(cap.driver, sizeof(cap.driver));
    out.bus_info = trimmed(cap.bus_info, sizeof(cap.bus_info));
    out.capabilities = cap.capabilities;
    out.device_caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps
                                                                 : cap.capabilities;
    return true;
}

bool currentFormat(const std::string& device, std::string& fourcc, int& width,
                   int& height) {
    Fd fd(device);
    if (!fd) return false;

    v4l2_format fmt;
    std::memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (::ioctl(fd.get(), VIDIOC_G_FMT, &fmt) != 0) return false;

    fourcc = fourccOf(fmt.fmt.pix.pixelformat);
    width = static_cast<int>(fmt.fmt.pix.width);
    height = static_cast<int>(fmt.fmt.pix.height);
    return true;
}

std::vector<FormatInfo> listFormats(const std::string& device, bool only_capture) {
    std::vector<FormatInfo> out;
    Fd fd(device);
    if (!fd) return out;

    const __u32 want_type = only_capture ? V4L2_BUF_TYPE_VIDEO_CAPTURE
                                          : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    // Read the live format once, not once per format entry.
    std::string cur4cc;
    int live_w = 0, live_h = 0;
    const bool have_live = currentFormat(device, cur4cc, live_w, live_h);

    for (unsigned idx = 0;; ++idx) {
        v4l2_fmtdesc desc;
        std::memset(&desc, 0, sizeof(desc));
        desc.index = idx;
        desc.type = want_type;
        if (::ioctl(fd.get(), VIDIOC_ENUM_FMT, &desc) != 0) break;

        FormatInfo fi;
        fi.fourcc = fourccOf(desc.pixelformat);

        v4l2_frmsizeenum sz;
        std::memset(&sz, 0, sizeof(sz));
        sz.pixel_format = desc.pixelformat;
        for (unsigned si = 0;; ++si) {
            sz.index = si;
            // EINVAL/ERANGE here simply means "no more sizes"; a discontinuous
            // list is terminated the same way, not by a special type value.
            if (::ioctl(fd.get(), VIDIOC_ENUM_FRAMESIZES, &sz) != 0) break;
            if (sz.type == V4L2_FRMSIZE_TYPE_STEPWISE) {
                // Only synthesise a few steps for a sane range, otherwise the
                // Res combo would gain hundreds of entries.
                const long long sw = static_cast<long long>(sz.stepwise.step_width);
                const long long sh = static_cast<long long>(sz.stepwise.step_height);
                if (sw <= 0 || sh <= 0) continue;
                const long long max_w = static_cast<long long>(sz.stepwise.max_width);
                const long long max_h = static_cast<long long>(sz.stepwise.max_height);
                const long long min_w = static_cast<long long>(sz.stepwise.min_width);
                const long long min_h = static_cast<long long>(sz.stepwise.min_height);
                if (max_w - min_w > 4096 || max_h - min_h > 4096) continue;
                int added = 0;
                for (long long w = min_w; w <= max_w && added < 16; w += sw) {
                    for (long long h = min_h; h <= max_h && added < 16; h += sh) {
                        if (w > 0 && h > 0)
                            fi.sizes.emplace_back(static_cast<int>(w),
                                                  static_cast<int>(h));
                        ++added;
                    }
                }
                continue;
            }
            if (sz.type != V4L2_FRMSIZE_TYPE_DISCRETE) continue;
            const int w = static_cast<int>(sz.discrete.width);
            const int h = static_cast<int>(sz.discrete.height);
            if (w > 0 && h > 0) fi.sizes.emplace_back(w, h);
        }

        // Ascending by pixel count reads naturally in the Res combo.
        std::sort(fi.sizes.begin(), fi.sizes.end(),
                  [](const std::pair<int, int>& a, const std::pair<int, int>& b) {
                      const long long pa = static_cast<long long>(a.first) * a.second;
                      const long long pb = static_cast<long long>(b.first) * b.second;
                      return pa != pb ? pa < pb : a.first < b.first;
                  });
        fi.sizes.erase(std::unique(fi.sizes.begin(), fi.sizes.end()), fi.sizes.end());

        // Mark the format the node is actually streaming right now.
        if (have_live && cur4cc == fi.fourcc) {
            fi.is_default = true;
            // Surface the live size first: it is what the feed is really doing.
            const std::pair<int, int> live{live_w, live_h};
            auto it = std::find(fi.sizes.begin(), fi.sizes.end(), live);
            if (it != fi.sizes.end()) fi.sizes.erase(it);
            fi.sizes.insert(fi.sizes.begin(), live);
        }
        out.push_back(std::move(fi));

        if (idx > 64) break;  // hard stop against a misbehaving driver
    }
    return out;
}

std::vector<int> enumerateVideoNodes() {
    std::vector<int> nodes;
    QDir dir(QStringLiteral("/sys/class/video4linux"));
    if (dir.exists()) {
        const auto entries =
            dir.entryList({QStringLiteral("video*")}, QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString& name : entries) {
            bool ok = false;
            const int idx = name.mid(5).toInt(&ok);
            if (ok && idx >= 0) nodes.push_back(idx);
        }
    }
    // /dev scan as well: containers and unusual kernels may expose device
    // nodes without sysfs, which is exactly the case the discovery fallback
    // claimed to handle while returning nothing.
    const auto devs = QDir(QStringLiteral("/dev"))
                          .entryList({QStringLiteral("video*")}, QDir::System | QDir::Files);
    for (const QString& name : devs) {
        bool ok = false;
        const int idx = name.mid(5).toInt(&ok);
        if (ok && idx >= 0) nodes.push_back(idx);
    }
    std::sort(nodes.begin(), nodes.end());
    nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
    return nodes;
}

std::vector<int> captureNodes() {
    std::vector<int> nodes;
    for (int idx : enumerateVideoNodes()) {
        NodeInfo info;
        const std::string dev = "/dev/video" + std::to_string(idx);
        if (queryNode(dev, info) && info.canCapture() && info.canStream())
            nodes.push_back(idx);
    }
    return nodes;
}

bool probeStream(const std::string& device, int timeout_ms, std::string& why) {
    why.clear();
    Fd fd(device);
    if (!fd) {
        const int err = errno;
        why = err == EBUSY ? "in use by another application"
              : (err == EACCES || err == EPERM) ? "permission denied"
                                               : std::strerror(err);
        return false;
    }

    v4l2_capability cap {};
    if (::ioctl(fd.get(), VIDIOC_QUERYCAP, &cap) != 0) {
        why = "not a V4L2 device";
        return false;
    }
    const unsigned caps =
        (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE)) {
        why = "not a video capture node";
        return false;
    }

    const auto buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    v4l2_format fmt {};
    fmt.type = buf_type;
    if (::ioctl(fd.get(), VIDIOC_G_FMT, &fmt) != 0) {
        why = "cannot read the stream format";
        return false;
    }

    v4l2_requestbuffers req {};
    req.count = 1;
    req.type = buf_type;
    req.memory = V4L2_MEMORY_MMAP;
    if (::ioctl(fd.get(), VIDIOC_REQBUFS, &req) != 0) {
        const int err = errno;
        why = err == EBUSY ? "in use by another application" : std::strerror(err);
        return false;
    }

    v4l2_buffer buf {};
    buf.type = buf_type;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = 0;
    void* mem = MAP_FAILED;
    bool streaming = false;
    auto cleanup = [&] {
        if (streaming) {
            int t = buf_type;
            ::ioctl(fd.get(), VIDIOC_STREAMOFF, &t);
        }
        if (mem != MAP_FAILED) ::munmap(mem, buf.length);
        v4l2_requestbuffers zero {};
        zero.type = buf_type;
        zero.memory = V4L2_MEMORY_MMAP;
        ::ioctl(fd.get(), VIDIOC_REQBUFS, &zero);
    };

    if (::ioctl(fd.get(), VIDIOC_QUERYBUF, &buf) != 0) {
        why = std::strerror(errno);
        cleanup();
        return false;
    }
    mem = ::mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), buf.m.offset);
    if (mem == MAP_FAILED) {
        why = "cannot map the capture buffer";
        cleanup();
        return false;
    }
    if (::ioctl(fd.get(), VIDIOC_QBUF, &buf) != 0) {
        why = std::strerror(errno);
        cleanup();
        return false;
    }
    int t = buf_type;
    if (::ioctl(fd.get(), VIDIOC_STREAMON, &t) != 0) {
        const int err = errno;
        why = err == EBUSY ? "in use by another application" : std::strerror(err);
        cleanup();
        return false;
    }
    streaming = true;

    pollfd pfd {fd.get(), POLLIN, 0};
    const int pr = ::poll(&pfd, 1, timeout_ms);
    bool ok = false;
    if (pr > 0) {
        if (::ioctl(fd.get(), VIDIOC_DQBUF, &buf) == 0) {
            ok = true;
        } else {
            why = std::string("no frame: ") + std::strerror(errno);
        }
    } else if (pr == 0) {
        why = "no frame within timeout (device error or in use)";
    } else {
        why = std::strerror(errno);
    }
    cleanup();
    return ok;
}

std::string sysName(int index) {
    QFile f(QStringLiteral("/sys/class/video4linux/video%1/name").arg(index));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(f.readAll()).trimmed().toStdString();
}

std::string byPathName(int index) {
    const QString target = QStringLiteral("/dev/video%1").arg(index);
    QDir by_path(QStringLiteral("/dev/v4l/by-path"));
    if (!by_path.exists()) return {};
    const auto entries =
        by_path.entryInfoList(QDir::Files | QDir::System | QDir::NoDotAndDotDot);
    for (const QFileInfo& e : entries) {
        if (e.symLinkTarget() == target) return e.fileName().toStdString();
    }
    return {};
}

int resolveByPath(const std::string& bus_path) {
    if (bus_path.empty()) return -1;
    const QFileInfo link(QStringLiteral("/dev/v4l/by-path/") +
                         QString::fromStdString(bus_path));
    const QString target = link.symLinkTarget();
    if (!target.startsWith(QLatin1String("/dev/video"))) return -1;
    bool ok = false;
    const int idx = target.mid(10).toInt(&ok);
    return ok ? idx : -1;
}

}  // namespace v4l2probe
}  // namespace core
