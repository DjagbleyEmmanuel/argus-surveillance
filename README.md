# Argus Tactical Vision Suite — C++/Qt6 Port

Native rewrite of the Python `surveillance_app` project (v1.3.0). Same features,
same semantics, but compiled C++20 with Qt6 Widgets and OpenCV (CUDA-capable).
Completely renamed/rebranded so it never collides with the installed Python
build (`sentinel-surveillance`): binary `argus`, window "Argus Tactical Vision
Suite", settings at `~/.config/argus/settings.json`, own icon.

![Argus main window](screenshots/argus-main.png)

Install the ready-made `.deb` from
[Releases](https://github.com/DjagbleyEmmanuel/argus-surveillance/releases):

```bash
sudo dpkg -i argus-1.6.0-Linux.deb
argus
```

Then check that your cameras are actually visible to the app:

```bash
argus --list-cameras
```

If a feed you expected is missing, the output tells you whether the node exists at
all and whether it is a capture node or a companion metadata node. Optional
helpers (`v4l2-ctl` for camera controls, `ffmpeg` for audio muxing,
`pulseaudio-utils` for the mic monitor) are detected at runtime and simply
disable the matching feature when absent.

## Class map (Python → C++)

| Python | C++ (this repo) | Thread | Notes |
|---|---|---|---|
| `CameraType` / `CameraStatus` | `core/camera.h` `enum class` | — | USB/RTSP/HTTP, status machine |
| `CameraSource` | `core/CameraSource` | capture thread | two-step `VideoCapture` open w/ timeouts; `usb_sys_name`/`usb_bus_path` identity; `detect_usb_cameras()` sequential v4l2-ctl probe; `resolve_usb_index()` stable re-connect |
| — | `core/v4l2_probe.*` | — | native `VIDIOC_QUERYCAP`/`ENUM_FMT`/`ENUM_FRAMESIZES`; no subprocess, no v4l-utils dependency |
| `MotionDetector` | `core::MotionDetector` | worker main loop | MOG2 + morphological cleanup + contours; `setThreshold()` is now actually applied |
| `HumanDetector` | `core::HumanDetector` | HOG side-thread | HOG w/ cascade fallback |
| `ObjectDetector` (YOLOv4) | `core::ObjectDetector` | YOLO side-thread | CUDA/OpenVINO/CPU backend, tuning (conf/nms/input/dark_gate) |
| `FaceRecognizer` | `core::FaceRecognizer` | face side-thread | LBPH + Haar, `recognize_faces()`, deferred retrain |
| `Recorder` | `core::Recorder` | writer thread | pre/post buffers, codec fallback avc1→H264→mp4v→MJPG |
| `DetectionWorker` | `core::DetectionWorker` | main + 3 side | `QThread`-less plain `std::thread` pipeline |
| `DetectionResult` | `core::DetectionResult` | — | plain struct, moved (no per-frame copy) |
| `Settings` | `core::Settings` | — | JSON at `~/.config/argus/settings.json`, deep-merge, atomic write |
| — | `core::PhoneCameraServer` | GUI event loop | Wi-Fi/Bluetooth phone camera receiver: HTTPS capture page + JPEG upload, loopback MJPEG for `CameraSource` |
| `CameraWidget` | `ui::CameraWidget` | GUI | `updateFrame()`, lighting/Night/scanlines/HUD, QSG-friendly paint |
| `AddCameraDialog` | `ui::AddCameraDialog` | GUI | exclude active indices, background `QThread` USB scan |
| `DetachedCameraWindow` | `ui::DetachedCameraWindow` | GUI | independent top-level window (never minimizes w/ main) |
| `MainWindow` | `ui::MainWindow` | GUI | owns cameras/workers/widgets, control panel, grid, menu bar |
| `Theme` | `ui::Theme` | GUI | 5 themes (Cyberpunk Neon / Matrix Emerald / Obsidian OLED / Deep Space Purple / Stealth Red Alert), QSS builder |
| `RecordingsDialog` | `ui::RecordingsDialog` | GUI | tabs clips/snapshots, storage summary, delete/change-folder/open-folder |
| `MediaPlayerDialog` | `ui::MediaPlayerDialog` | GUI | QMediaPlayer/QVideoWidget playback + image viewer |
| `FaceManagerDialog` | `ui::FaceManagerDialog` | GUI | live preview, auto-capture, file enroll, delete, per-identity sample counts |
| `AboutDialog` | `ui::AboutDialog` | GUI | about/credits dialog |

## UI/UX surface

- **Menu bar**: Cameras (Add `Ctrl+A`, Re-scan `F5`, Stop & Clear), View (Layout 1/2/3
  `Ctrl+1..3`, drawer `F6`, spotlight `F11`), Media (Gallery `Ctrl+G`, Face DB `Ctrl+F`),
  Help (About, Camera Diagnostics).
- **Header**: theme selector, grid layout (1/4/9/16), recordings gallery, add camera, face DB, about.
- **Per-camera card**: snapshot, night vision, freeze, record, HUD, object labels, CRT scanlines, zoom, popout, spotlight, live mic, settings, remove.
- **Collapsible per-camera settings**: resolution / FPS / pixel-format combos, driven by the
  device's *real* supported formats.
- **CONTROLS tab**: YOLO tuning (confidence/NMS/input/min-size/dark gate + custom weights), HUD toggles, lighting panel, master record/pause, motion sensitivity, poll rate, camera list.
- **ALERT LOG tab**: deduplicated (3 s) event stream.
- **Grid layout**: the chosen layout reserves *all* of its columns, so a single
  feed is a normal camera-shaped tile at one side with the remaining slots left
  empty, instead of stretching across the whole pane. Each tile derives its
  height from its width (4:3) so the feed fills the tile without distortion or
  letterboxing; full grids still compress to fit. `Ctrl+1` is full-bleed.
- **Spotlight mode**: full-bleed focus camera + floating drawer handle.
- **VideoCanvas**: aspect-fit draw, cached resize+lighting (aspect-preserving), lighting (convertScaleAbs / HSV / LUT), CLAHE night vision, tactical HUD boxes and labels drawn as vector overlays, CRT scanlines, eased zoom/pan, snapshot watermark, and a `NO SIGNAL` banner when the feed dies.
- **Camera Diagnostics** (Help menu): lists every `/dev/videoN` with its capability flags,
  driver/bus/by-path identity, live format and every supported format + frame size.

## Camera detection

Discovery no longer shells out to `v4l2-ctl`:

- `v4l2probe::captureNodes()` walks `/sys/class/video4linux` and keeps only nodes whose
  `device_caps` include `V4L2_CAP_VIDEO_CAPTURE`. The previous test was a substring match on the
  *card name* ("ir", "metadata"), which both hid real cameras and relied on
  `/dev/v4l/by-path` index naming.
- `enumerateFormats()` returns the device's real formats **and** frame sizes in ~50 µs,
  replacing an 8 s `v4l2-ctl --list-formats-ext` subprocess that ran on the GUI thread.
- `detectUsbCameras()` still stream-probes sequentially (USB controllers cannot take two
  streams), but degrades gracefully when `v4l2-ctl` is not installed instead of reporting
  "no cameras", and labels nodes another process is holding as `[in use]`.
- Startup sequences discovery *before* restoring saved feeds: the two used to race for the
  same single-owner V4L2 node, and the restore lost.
- A camera that cannot be opened at launch is kept in `settings.json` (it used to be erased).
- `--list-cameras` prints the whole picture and exits.

```bash
argus --list-cameras
```

## Threading model (must stay identical to Python)

```
                    ┌─────────────────────────────── GUI thread ──────────────┐
 CameraSource.read  │   MainWindow (owns all)                                  │
 (dedicated capture │    ├─ CameraWidget.updateFrame(result)  ← poll timer      │
  thread, pushes    │    ├─ grid/detached windows render                        │
  latest frame)     │    ├─ status bar + camera list ← 1 Hz health timer        │
        │           │    └─ settings writer        ← 400 ms debounce           │
        │  (cv::Mat shared_ptr, no deep copy)                                 │
        ▼                                                                   │
 DetectionWorker  (std::thread per camera)                                  │
   ├─ main loop: read_latest → motion (MOG2) → health → pack DetectionResult → queue(1)
   ├─ hog thread   (skips every 15 frames)
   ├─ yolo thread  (skips every 20 frames, CUDA)
   └─ face thread  (skips every 8 frames)
        │  (mutex-protected latest-boxes + frame handoff)
        ▼
 Recorder (std::thread, sole owner of the VideoWriter handle)
        OPEN(pre-roll frames) → WRITE… → CLOSE(mux) command queue
```

Key invariants preserved from the Python build:
- **V4L2 probing is sequential** and only from a worker thread (never blocks the GUI).
- **Two-step camera open** (`VideoCapture` then set open/read timeouts *before* `open()`),
  including for RTSP/HTTP where OpenCV's defaults are effectively unbounded.
- **Stable USB identity** via sysfs `name` + `/dev/v4l/by-path` so index changes don't break restores.
- **No re-add of a live camera** — a single capture handle per device on this OpenCV build.
- **Detached windows are parentless** `Qt::Window` so they survive main-window minimize.

## Wireless phone camera

Any smartphone with a browser can become a camera feed, over Wi-Fi or a
Bluetooth-tethered network:

1. **Cameras → 📱 Connect Phone Camera…** (`Ctrl+P`) opens the phone tab.
2. Scan the QR code (or type the shown URL) on the phone. The phone must be on
   the same network as this machine.
3. Accept the self-signed certificate warning once, then tap **Start
   Streaming** and allow camera access.

What happens under the hood:

- The receiver listens twice: **HTTPS on the LAN** (`0.0.0.0:8778`) for the
  capture page and JPEG uploads, and **plain HTTP on loopback**
  (`127.0.0.1:8777`) for the in-app MJPEG consumer. The phone page needs a
  secure context because browsers only expose `getUserMedia()` over HTTPS; the
  app's own consumer avoids TLS so OpenCV/FFmpeg does not have to trust a
  self-signed certificate.
- The phone encodes frames once (`canvas.toBlob('image/jpeg')`) and POSTs them
  back-to-back (one request in flight; a slow link drops frames instead of
  queueing them). The server never decodes or re-encodes: the JPEG is passed
  through to the MJPEG stream, and `CameraSource` decodes it once in its normal
  capture thread like any other HTTP camera.
- Backpressure is by construction: each session keeps only the latest frame,
  a stalled consumer is skipped when its socket buffer grows past 1 MB, and the
  stream re-sends the last frame twice a second so the read timeout never kills
  an idle-but-healthy feed.
- The page always streams a fixed 1280×720 canvas: changing capture resolution
  (or flipping between front/rear camera) renegotiates the phone's camera but
  never changes the JPEG geometry mid-stream. A size change used to split the
  desktop tile in two (the decoder kept the first frame's stride); the receiver
  also resets the stream's consumers if any client ever does change size.
- A torch button drives the phone's LED where the active camera exposes it
  (rear cameras usually do, front cameras usually do not).
- Ports are persisted (`phone_http_port` / `phone_https_port`) and a saved
  phone feed's loopback URL is retargeted if the preferred port was taken.

**Bluetooth:** video cannot run over Bluetooth itself (bandwidth is a few
Mbit/s at best). What works is Bluetooth *tethering/PAN*: pair the phone and
enable Bluetooth tethering, and the same page is reachable over the `bnep0`
address the dialog lists. The receiver binds all interfaces, so nothing else
is needed.

Other devices that already expose a stream (IP cameras, apps like IP Webcam)
can be added directly in the **MANUAL CONFIG** tab as RTSP or HTTP sources.

## Media storage

Clips and snapshots live under one media root (`recordings/` + `snapshots/`):
`$ARGUS_MEDIA_DIR`, else the historical cwd/home folders if they already exist,
else `~/Videos/Argus`. The gallery's **Change Storage Folder** now persists the
choice to `settings.json` and redirects new clips, snapshots and the status-bar
usage count immediately (it used to only relabel the dialog).

## Build

```bash
cmake -S . -B /tmp/surv_cpp_build -GNinja -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/surv_cpp_build -j"$(nproc)"
# (CUDA enabled only if OpenCV was built with CUDA; system opencv4 is CPU-only)
```

Run from a directory containing `assets/models/` (yolov4.cfg/.weights, cascades).

## Status

- [x] Workspace + CMake + class map
- [x] core: camera (V4L2 probe, identity, two-step open, reconnects, network timeouts)
- [x] core: native V4L2 introspection (capabilities, formats, frame sizes)
- [x] core: detector (Motion / Human / Problem) with a working sensitivity threshold
- [x] core: object_detector (CUDA/OpenVINO/CPU + stability filter, race-free model swap)
- [x] core: face_recognizer (LBPH + Haar, deferred retrain) / recorder (event clips, drained on exit)
- [x] core: detection_worker (4-thread pipeline) / settings (JSON, atomic + sanitised)
- [x] ui: widget / add-camera dialog / detached window / main window / menu bar
- [x] ui: theme engine (5 themes), recordings / media player / face manager / about dialogs
- [x] ui: spotlight mode, per-camera settings panel, event log, YOLO tuning, lighting panel
- [x] Compiles warning-free (Qt6 6.4.2 + OpenCV 4.6) + smoke test + USB identity verified
- [x] Debian package (`argus-1.6.0-Linux.deb`) builds and resolves its bundled models

## Verification notes (this machine)

- `cmake --build` clean with zero warnings; binary stays ~0.5 MB (vs 1.4 GB PyInstaller bundle).
- Offscreen launch restores saved cameras from `~/.config/argus/settings.json`
  (same path/format as the Python app) and exits cleanly on SIGINT/SIGTERM.
- `--list-cameras` reports capture vs metadata nodes from `device_caps`, with the live format
  and every supported frame size.
- `resolveUsbIndex()` maps a saved physical identity back to the current `/dev/videoN`
  (verified: a saved index 0 reappeared as `/dev/video4` after re-plugging).
- FaceRecognizer cascade / LBPH compile against system `opencv_face`.
- `--selftest-sliders` drives all four YOLO tuning sliders through their range.
- `--selftest-canvas` waits for a live frame, then exercises zoom + wheel-zoom + night toggle.

## Live run (this machine)

- Launch: `setsid nohup ./argus > /tmp/argus_run.log 2>&1 &` from the build dir.
- Multiple USB cameras restore from saved settings with stable sysfs identity and stream
  simultaneously.
- Settings persist on every change to `~/.config/argus/settings.json` (debounced 400 ms,
  written atomically).

