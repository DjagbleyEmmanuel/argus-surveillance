#include "core/v4l2_ctl.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cctype>
#include <cstring>
#include <cstdint>

namespace core {
namespace v4l2ctl {

namespace {

// Drivers return human names ("Exposure, Dynamic Framerate") while the rest of
// the app uses v4l2-ctl's canonical form ("exposure_dynamic_framerate"). Lower-
// case, non-alphanumerics to '_', collapsed and trimmed.
std::string normalizeControlName(const std::string& raw) {
    std::string out;
    bool last_sep = false;
    for (char ch : raw) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c)) {
            out += static_cast<char>(std::tolower(c));
            last_sep = false;
        } else if (!last_sep && !out.empty()) {
            out += '_';
            last_sep = true;
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

// Control ioctls work on a second fd while the camera is streaming. Read-write
// is preferred (S_CTRL needs it); a read-only fd still answers QUERY/G_CTRL.
int openDevice(const std::string& device, bool writable) {
    int fd = -1;
    if (writable) fd = ::open(device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) fd = ::open(device.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return fd;
}

const char* typeName(uint32_t type) {
    switch (type) {
        case V4L2_CTRL_TYPE_INTEGER: return "int";
        case V4L2_CTRL_TYPE_BOOLEAN: return "bool";
        case V4L2_CTRL_TYPE_MENU:
        case V4L2_CTRL_TYPE_INTEGER_MENU: return "menu";
        case V4L2_CTRL_TYPE_BUTTON: return "button";
        case V4L2_CTRL_TYPE_BITMASK: return "bitmask";
        case V4L2_CTRL_TYPE_STRING: return "string";
        default: return "other";
    }
}

// Walks the driver's control list through VIDIOC_QUERYCTRL. Calls fn once per
// enabled control; stops at the first error (EINVAL after the last control).
template <typename Fn>
void forEachControl(int fd, Fn&& fn) {
    v4l2_queryctrl qc {};
    qc.id = V4L2_CTRL_FLAG_NEXT_CTRL;
    uint32_t last = 0;
    while (::ioctl(fd, VIDIOC_QUERYCTRL, &qc) == 0) {
        if (qc.id <= last) break;  // misbehaving driver would loop forever
        last = qc.id;
        if (!(qc.flags & V4L2_CTRL_FLAG_DISABLED)) fn(qc);
        qc.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
    }
}

int findControlId(int fd, const std::string& name, uint32_t* type = nullptr) {
    int id = -1;
    const std::string want = normalizeControlName(name);
    forEachControl(fd, [&](const v4l2_queryctrl& qc) {
        if (id >= 0) return;
        if (want == normalizeControlName(reinterpret_cast<const char*>(qc.name))) {
            id = static_cast<int>(qc.id);
            if (type) *type = qc.type;
        }
    });
    return id;
}

}  // namespace

bool listControls(const std::string& device,
                  std::map<std::string, ControlInfo>& out) {
    out.clear();
    const int fd = openDevice(device, false);
    if (fd < 0) return false;
    forEachControl(fd, [&](const v4l2_queryctrl& qc) {
        ControlInfo ci;
        ci.id = static_cast<int>(qc.id);
        ci.type = typeName(qc.type);
        v4l2_control ctl {};
        ctl.id = qc.id;
        if (::ioctl(fd, VIDIOC_G_CTRL, &ctl) == 0) ci.value = ctl.value;
        out[normalizeControlName(reinterpret_cast<const char*>(qc.name))] = ci;
    });
    ::close(fd);
    return !out.empty();
}

bool controlSupported(const std::string& device, const std::string& name) {
    const int fd = openDevice(device, false);
    if (fd < 0) return false;
    const bool found = findControlId(fd, name) >= 0;
    ::close(fd);
    return found;
}

std::optional<int> getControl(const std::string& device,
                              const std::string& name) {
    const int fd = openDevice(device, false);
    if (fd < 0) return std::nullopt;
    const int id = findControlId(fd, name);
    if (id < 0) {
        ::close(fd);
        return std::nullopt;
    }
    v4l2_control ctl {};
    ctl.id = static_cast<__u32>(id);
    const int rc = ::ioctl(fd, VIDIOC_G_CTRL, &ctl);
    ::close(fd);
    if (rc != 0) return std::nullopt;
    return std::optional<int>(ctl.value);
}

int setControl(const std::string& device, const std::string& name, int value) {
    const int fd = openDevice(device, true);
    if (fd < 0) return -1;
    uint32_t type = 0;
    const int id = findControlId(fd, name, &type);
    if (id < 0) {
        ::close(fd);
        return -1;
    }

    v4l2_control ctl {};
    ctl.id = static_cast<__u32>(id);
    ctl.value = value;
    int rc = ::ioctl(fd, VIDIOC_S_CTRL, &ctl);
    int err = errno;

    // Menu/bitmask/64-bit controls reject the legacy ioctl; the extended
    // variant is the modern path for those.
    if (rc != 0 && (err == EINVAL || err == ENOTTY)) {
        v4l2_ext_control ec {};
        ec.id = static_cast<__u32>(id);
        ec.value = value;
        v4l2_ext_controls ecs {};
        ecs.ctrl_class = V4L2_CTRL_ID2CLASS(id);
        ecs.count = 1;
        ecs.controls = &ec;
        rc = ::ioctl(fd, VIDIOC_S_EXT_CTRLS, &ecs);
        err = errno;
    }
    ::close(fd);
    if (rc == 0) return 0;
    if (err == EBUSY) return 1;
    if (err == EACCES || err == EPERM) return 2;
    return -1;
}

}  // namespace v4l2ctl
}  // namespace core
