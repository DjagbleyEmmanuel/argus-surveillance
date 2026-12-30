#pragma once

#include <string>
#include <utility>
#include <vector>

namespace core {
namespace v4l2probe {

// Native V4L2 node introspection (VIDIOC_QUERYCAP / VIDIOC_ENUM_FMT /
// VIDIOC_ENUM_FRAMESIZES / VIDIOC_G_FMT).
//
// Why this exists instead of shelling out to `v4l2-ctl`:
//  * discovery ran on every launch / every camera add and cost seconds of GUI
//    freeze (`--list-formats-ext` has an 8 s timeout) plus a dependency on the
//    v4l-utils package being installed at all;
//  * the "is this node a capture node" test was a substring match on the card
//    name ("ir", "metadata"), which misfires on perfectly normal names like
//    "Firmware Hub" and silently hides real cameras;
//  * `device_caps` is the authoritative answer and costs one ioctl.
//
// Everything here is a fast, side-effect-free ioctl: safe to call from the GUI
// thread. Returns false (and leaves `out` untouched) when the node cannot be
// opened or does not speak V4L2 at all.

struct NodeInfo {
    std::string device;      // "/dev/videoN"
    std::string card;        // driver card name (e.g. "Integrated_Webcam_HD")
    std::string driver;      // e.g. "uvcvideo"
    std::string bus_info;    // e.g. "usb-0000:00:14.0-12"
    unsigned capabilities = 0;
    unsigned device_caps = 0;

    bool canCapture() const;      // real capture node (device_caps bit)
    bool isMetadataOnly() const;  // companion metadata/IR node of a UVC device
    bool canStream() const;
};

// Capabilities of a single node. Cheap enough for the GUI thread (~50 us).
bool queryNode(const std::string& device, NodeInfo& out);

struct FormatInfo {
    std::string fourcc;                        // 4 chars, e.g. "MJPG"
    std::vector<std::pair<int, int>> sizes;    // discrete frame sizes, largest last
    bool is_default = false;                   // the node's current format
};

// Every pixel format the node accepts plus the discrete frame sizes for each.
// `only_capture` restricts the walk to video-capture formats. Empty result =>
// the node is not a usable capture source (metadata node, output-only, ...).
std::vector<FormatInfo> listFormats(const std::string& device, bool only_capture = true);

// The node's live format: fourcc + current width/height.
bool currentFormat(const std::string& device, std::string& fourcc, int& width, int& height);

// Every /dev/videoN the kernel registered (fast sysfs walk, no subprocess).
std::vector<int> enumerateVideoNodes();

// All video nodes that can actually capture. Uses `device_caps` so companion
// metadata/IR nodes of a UVC device are never reported as cameras.
std::vector<int> captureNodes();

// Bounded stream pre-flight: opens DEV, negotiates its current format,
// requests one buffer and polls for a single frame for at most timeout_ms.
// Returns true when a frame arrived. On failure `why` is a short human reason
// ("in use by another application", "permission denied", "no frame within
// 1200 ms", ...). This is what lets a wedged or busy camera fail fast instead
// of blocking the capture-open path for tens of seconds.
bool probeStream(const std::string& device, int timeout_ms, std::string& why);

// sysfs card name for a node ("" when unreadable).
std::string sysName(int index);

// First /dev/v4l/by-path basename pointing at this node ("" when none).
std::string byPathName(int index);

// Resolve a saved by-path basename back to the node it points at now.
int resolveByPath(const std::string& bus_path);

}  // namespace v4l2probe
}  // namespace core
