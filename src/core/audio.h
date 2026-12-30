#pragma once

#include <string>

namespace core {

// Live microphone helper (PulseAudio via `pactl` / `parec`).
//
// Two independent consumers share the capture source:
//   * live monitoring: a module-loopback carries the mic to the default sink
//     so it is heard in the speakers (per-camera module id, startMonitor/
//     stopMonitor).
//   * recording: during a clip the Recorder runs `parec` against the default
//     source and muxes the resulting PCM into the clip, so the recorded clip
//     contains the mic audio track.
//
// Volume / mute are applied at the capture-source level, which is shared by
// both paths — one knob controls exactly "how loud is this mic".
//
// Everything here is best-effort: if PulseAudio is not running (or no capture
// source exists) all functions fail cleanly and the UI hides the mic controls
// rather than erroring.
namespace audio {

// True when PulseAudio exposes at least one recordable source.
bool captureAvailable();

// Canonical capture device name ("" if none), e.g.
// "alsa_input.pci-0000_00_1f.3.analog-stereo".
std::string defaultSourceName();

// Sample specification of the default capture source (fallback s16le/48k/2ch
// on probe failure or absence). Used to capture and mux the mic track.
void sourceSpec(int* rate, int* channels, std::string* fmt);

// Map a PulseAudio sample format (as reported by sourceSpec) to the ffmpeg
// demuxer name used when muxing the recorded PCM track.
std::string ffmpegFormat(const std::string& pulse_format);

// Start a live mic->speaker loopback. Returns a module id (>0) or -1 on
// failure.
int startMonitor();

// Stop a loopback created by startMonitor(). True on success.
bool stopMonitor(int module_id);

// Capture-source volume (0..150 %, >100 tolerated) and mute. Global across
// the source, so monitor and recording are both affected — that is intended.
bool setSourceVolume(int percent);
bool setSourceMute(bool mute);

// Track a live `parec` capture started by a Recorder so a hard-killed app can
// still terminate it (best-effort — never rely on this for normal shutdown).
void registerCapturePid(long pid);
void unregisterCapturePid(long pid);

// Play a remote source's audio (e.g. an RTSP camera stream) through the
// default PulseAudio sink using an ffmpeg subprocess. Keyed by URL and
// idempotent: calling start twice for the same URL is a no-op. GUI thread only.
bool startRemotePlayback(const std::string& url);
void stopRemotePlayback(const std::string& url);
bool remotePlaybackActive(const std::string& url);
void stopAllRemotePlayback();

// Best-effort hard cleanup: unload every loopback this app loaded and
// terminate any tracked capture. Idempotent; safe to call repeatedly.
void cleanupAll();

// Register cleanupAll() for normal exit (atexit) and for SIGTERM/SIGINT/SIGHUP
// so the mic never outlives the app even when it is killed.
void installCleanupHandlers();

}  // namespace audio
}  // namespace core