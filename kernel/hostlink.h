// SPDX-License-Identifier: GPL-3.0-or-later

// The host's end of the device's panel. The phone has a display and a touch sensor wired
// to the SoC; here both end at a TCP socket on the loopback interface, where host programs
// (the Android app showing the screen, a tool beside it) take the frames the framebuffer
// presents and send the touches the digitizer reports.
//
// Server to client, 16-byte headers:
//   a frame: u32 'IDFB', u32 width, u32 height, u32 sequence, then width * height * 4
//     bytes of RGBA (sent when the picture is not the one sent last);
//   tile damage (VNC-style): u32 'IDFT', u32 width, u32 height, u32 sequence, u32 ntiles,
//     then per tile: u32 x, u32 y, u32 w, u32 h, then w * h * 4 bytes of RGBA. The
//     frame is split into 128x128 tiles (right/bottom edges may be smaller) and only
//     the tiles whose pixels changed since the last frame are sent. The client keeps
//     the last full frame and paints each tile over it at (x, y). The first frame for
//     a client, and any frame after a resize, is a whole 'IDFB', never 'IDFT'.
//   the panel's power: u32 'IDPW', u32 on, u32 refresh rate, u32 0 (off: the screen is dark
//     whatever the last frame was; the rate, in Hz, is how often iOS draws at most, which
//     is what the client's screen should refresh at: 0 from a server that does not say).
// Client to server, 20 bytes each:
//   a touch change: u32 'IDTC', u32 finger, u32 phase (0 down, 1 move, 2 up, 3 cancel), f32 x,
//     f32 y (0..1 across the panel, origin top left);
//   when the touch changes that follow happened: u32 'IDTM', u64 nanoseconds of the
//     host's monotonic clock (CLOCK_MONOTONIC, which Android's input events are stamped
//     with), u64 0. A screen gives a frame's samples all at once: without their times iOS
//     sees them bunched, and a finger's speed is taken from the times. 0, and a client
//     that never says: each happened when it arrived;
//   a button change: u32 'IDKY', u32 HID usage page, u32 usage, u32 down, u32 0;
//   a wheel's turn: u32 'IDCR', f32 how far (a watch's Digital Crown: positive scrolls
//     down, in the units of a scroll event, about a point each), then zeros;
//   which pictures it takes: u32 'IDNP', u32 1, then zeros: none that the GPU's host shows
//     itself (the display link, kernel/display_link.h), which the app that shows those has
//     no use for. With u32 0, every picture again.
//   tiles instead of full frames: u32 'IDTL', u32 1, then zeros: tile damage ('IDFT')
//     instead of full frames. The server sends every client tiles already, so
//     this changes nothing on its end; it only says the client speaks them.
// All little-endian. The process whose framebuffer or digitizer client comes first
// (backboardd) serves the socket.
//
// Shared-memory display (step 2 of the tile work, same drawing as the GPU's ring):
// instead of the whole frame over TCP, a client can take the frames from a memfd and
// only be told about them over a Unix socket. The socket is at <shm_dir>/panel.sock
// (path::shm_dir(); the app knows it: it is <scratch>/.ikernel-shm, the same directory
// the app passes with --scratch). Input still goes over the TCP link above; this
// socket is display-only. The server listens on it whenever the TCP panel link is up.
//   On connect the server sends a hello and the memfd, in one sendmsg:
//     u32 'IDPH', u32 tile size (128), u32 slot bytes, u32 memfd bytes,
//     plus the memfd fd attached with SCM_RIGHTS.
//   The memfd holds two slots of slot bytes each (16 MiB per slot, 32 MiB total):
//   slot 0 at offset 0, slot 1 at offset slot bytes. Each slot starts with a u64
//   generation, then the frame's pixels at offset 8. The client maps the whole
//   memfd read-only and never writes it.
//   Per frame the server writes the changed tiles (or the whole frame) into slot
//   sequence % 2, bumps that slot's generation, then sends a notification:
//     u32 'IDFM', u32 width, u32 height, u32 sequence, u64 generation, u32 ntiles
//     (28 bytes), then per tile: u32 x, u32 y, u32 w, u32 h, u32 offset (20 bytes;
//     offset of the tile's RGBA pixels inside the slot, counting the 8-byte
//     generation header).
//   Sequence is per client, 0, 1, 2, ... — one per frame actually sent to that
//   client, NOT the global change counter: a change with no pixel delta sends
//   no frame, so the change counter can jump by two between two frames sent
//   and would put them in the same slot. Keyed on frames sent, consecutive
//   frames always alternate slots.
//   ntiles 0 means the whole frame is in the slot at offset 8 (w * h * 4 bytes).
//   The client reads the tiles from the slot and checks the slot's generation
//   against the notification's: a mismatch means the server lapped it (it was
//   more than two frames behind), and it must resync.
//   To resync the client sends u32 'IDFR' (4 bytes); the server answers with a
//   whole frame in the memfd (ntiles 0) and re-seeds its tile hashes.
//   The power message 'IDPW' (same 16-byte shape as on TCP) is sent here too.
//   A frame bigger than a slot (w * h * 4 > slot bytes - 8) is sent inline as a
//   plain 'IDFB' over this socket instead, header + pixels, like on TCP.
//
// The speaker ends at a second socket, on the port after the panel's. The audio driver in
// the guest (guest/audio) writes what the audio server mixes for the built-in speaker to
// /dev/idroid-audio: 16 bytes that say what the samples are (u32 'IDAU', u32 sample rate,
// u32 channels, u32 bits per sample), then interleaved PCM, one write per IO cycle while
// there is sound. The process that opens the device (audiomxd) serves the socket: a client
// gets the 16 bytes, then the samples as they are played. One that does not keep up loses
// whole cycles, never part of one.
//
// The battery's fuel gauge uses a Unix socket in the Android app's private directory.
// The host's battery (Android's BatteryManager) is the phone's. The client writes one 40-byte
// record whenever it changes: u32 'IDBT', then i32 each: percent, BatteryManager status,
// plugged (BatteryManager.BATTERY_PLUGGED_* bits), present, temperature (0.1 degrees
// Celsius), millivolts, milliamps (into the battery: negative while it discharges), the
// charge left in mAh and the charge cycles (-1 each: not known). The first process (launchd)
// serves it from the start: a process reads whether there is a battery once (MobileGestalt's
// gas-gauge-battery, from BatteryInstalled), so the first reading must come before them.
#pragma once
#include <cstdint>

namespace idroid::hostlink {

inline constexpr int kDefaultPort = 27042;
extern int g_port;        // --panel-port; 0: no socket
extern int g_refresh_hz;  // --refresh: the panel's refresh rate

struct Input {
  enum Kind : uint32_t { kTouch, kKey, kDisconnected, kWheel } kind;
  int source;  // panel connection that owns the contact until lift or disconnect
  uint32_t a, b;  // touch: finger, phase; key: usage page << 16 | usage, down
  float x, y;     // touch; wheel: y, how far
  uint64_t time_ns;  // touch: when, on the host's monotonic clock (0: now)
};
using InputSink = void (*)(const Input&);

// Starts serving (once per process). Input goes to the sink, on the link's thread.
void start();
void set_input_sink(InputSink sink);

// Serves the battery link from the first process, which lives as long as the system: the
// gauge has its first reading before the processes that read it start. Readings go to
// kernel/battery.h.
bool serve_battery(const char* path);
void battery_before_fork();
void battery_after_fork(bool child);

// The panel is switched on or off (it starts on).
void power(bool on);

// The picture: what the framebuffer shows now, BGRA8 or RGBA16F rows. The link
// reads it between lock and unlock (lock: false if there is none), when it is told the
// picture changed and has a client to send it to: at most kMaxFps times a second, and
// not at all if what it reads is what it sent last.
struct Picture {
  const uint8_t* pixels;
  uint32_t width, height;
  uint64_t bytes_per_row;
  uint64_t alloc_size;  // bytes of pixels behind `pixels` (#21)
  bool rgba16f;  // pixels are 16-bit float RGBA (8 bytes each), not BGRA8
};
// Whether the picture's pixels fit in its allocation (#21): the last byte
// scan() / scan_tiles() read is (height-1)*bytes_per_row + width*bpp - 1, so
// the span (height-1)*bytes_per_row + width*bpp must not exceed alloc_size.
// Overflow-safe: a span that does not fit in a u64 does not fit.
inline bool span_fits(uint32_t width, uint32_t height, uint64_t bytes_per_row, uint64_t alloc_size,
                      uint64_t bpp) {
  uint64_t row = static_cast<uint64_t>(width) * bpp;
  if (height <= 1) return row <= alloc_size;  // one row (or none) — no stride step
  if (bytes_per_row > (UINT64_MAX - row) / (height - 1)) return false;
  return (static_cast<uint64_t>(height) - 1) * bytes_per_row + row <= alloc_size;
}
inline constexpr int kMaxFps = 30;
void set_scanout(bool (*lock)(Picture*), void (*unlock)());
// The picture changed. `shown_by_host`: the GPU's host shows this one itself, so only a client
// that takes those too reads it.
void changed(bool shown_by_host = false);

// Opens the speaker (kAudioDevice in devfs): the descriptor the guest writes to, with
// O_CLOEXEC if asked. Writes never wait. -1 with errno on failure.
inline constexpr char kAudioDevice[] = "/dev/idroid-audio";
int audio_open(bool cloexec);
// The audio hub thread did not survive a fork: the child forgets it and
// starts its own on the next open (V49).
void reset_after_fork();

// /dev/fsevents: a deaf stub of the FSEvents device (CarbonCore's file watcher).
// open returns a valid descriptor; the FSEVENTS_CLONE ioctl (0x80187301) hands
// back a second descriptor that never delivers an event, so the watcher's
// read blocks forever. Enough to get past coreservicesd's fmod_watching,
// which aborts when open fails; real events are a follow-up (inotify-backed).
inline constexpr char kFseventsDevice[] = "/dev/fsevents";
int fsevents_open(bool cloexec);
bool fsevents_is_fd(int fd);
void fsevents_closed(int fd);
void fsevents_note_dup(int from, int to);
int fsevents_clone_fd(int fd);  // -1 with errno when fd is not an fsevents fd

// The speaker's volume, from the driver in the guest to the app that plays its sound:
// /dev/idroid-volume, 8-byte records, u32 'IDVL' and f32 (0..1), one when iOS's volume
// changes. The app reads them from a socket beside the root (g_volume_socket).
inline constexpr char kVolumeDevice[] = "/dev/idroid-volume";
inline constexpr uint32_t kVolumeMagic = 0x4C564449;  // 'IDVL'
extern const char* g_volume_socket;
int volume_open(bool cloexec);
void volume_before_fork();
void volume_after_fork(bool child);

}  // namespace idroid::hostlink
