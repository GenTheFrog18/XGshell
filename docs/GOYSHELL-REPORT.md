# `goyshell` branch report

> Quick briefing from `constantines` for `GenTheFrog`.

I fixed invisible video in `mpv` and SDL2/OpenGL apps, added safe window resize limits with a 4K-capable private display, hardened 60 Hz web bursts (like `0x40.mon.im` in Firefox), and rebuilt the virtual mic with real-time clocking and soft peak limiting. Everything stays 100% compatible with `main`.

## Resize limits, 60 Hz burst crashes, and loud mic fixes (root cause review)

Real-world testing hit three bugs. Some apps refused to resize properly and users could shrink windows into a 1-pixel line. Opening `0x40.mon.im` in Firefox could drop or crash the session. Loud claps and screams failed to register cleanly on `--mic`.

Each bug had a clear root cause:

1. `Xvfb` locked its max RandR screen size to the startup `--size`, Openbox kept maximized or fullscreen state active during resize, and Qt windows had no minimum floor.
2. Fast 60 Hz full-screen strobes plus WebAudio and rapid title changes could fill the 64-frame control queue, collide with fenced transfers, or drain capture memory without backpressure, while Firefox EGL inside `Xvfb` risked driver crashes.
3. The remote mic used `mkfifo` + `module-pipe-source` with non-blocking writes that dropped loud bursts on `EAGAIN`, a 1-frame silence gate that chopped sharp clap attacks, and hard 16-bit clipping on screams.

I fixed all three root causes cleanly:

- Private `Xvfb` now matches your native display resolution (`RANDR`, `GLX`, `RENDER`) instead of forcing 4K, and sets `XCURSOR_SIZE=24` so cursors stay normal size on every display. The server clears maximized and fullscreen flags and honors app `WM_NORMAL_HINTS` (`PMinSize`, `PMaxSize`, `PResizeInc`). Desktop windows enforce a `160x120` floor, cap max size to your active monitor (updating live on monitor or scaling changes), and run a 500 ms post-resize settle sync.
- The control queue now holds 256 frames (32 reserved for critical control), audio sends yield under queue pressure, stale fenced offers settle cleanly, `CaptureBridge` pauses reads when pool headroom gets low, GPU PBO uploads enforce rect bounds and a `32 MiB` ceiling, and remote apps set `MOZ_X11_EGL=0` and `MOZ_ENABLE_WAYLAND=0`. Live Firefox `0x40.mon.im` runs cleanly in both CPU and GPU modes.
- Remote `--mic` now uses a real-time clocked PulseAudio virtual mic (`module-null-sink` + `module-remap-source`) fed by a shared lock-free `SpscPcmRing<Channels>`. Client capture uses 96 kbps fullband Opus VOIP mode, a 10 ms pre-roll wake to keep clap attacks intact, and a `-2.5 dBFS` smooth `tanh` soft limiter (`soft_limit_pcm`) that prevents clipping while unloading all PulseAudio modules cleanly on stop.

## Why `mpv` played audio with no video (root cause review)

Playing a video file in `mpv` sent sound to the client while showing no video window. Three separate gaps caused this:

1. `mpv` fell back to SDL2 inside `Xvfb`, which created a 24-bit `DirectColor` window. Capture only allowed `TrueColor`, so every frame failed silently.
2. OpenGL and media apps often open 32-bit windows with zero or non-premultiplied alpha, which capture also dropped as unsupported.
3. Remote apps could probe inherited `WAYLAND_DISPLAY` or try the server's physical monitor (`/dev/dri/card0`) instead of staying inside private `Xvfb`.

I fixed all three causes. Capture now handles `DirectColor` colormaps natively (with a universal `XRender` fallback for exotic depths), auto-repairs non-premultiplied 32-bit alpha into valid premultiplied frames, and pins remote apps cleanly to X11 inside `Xvfb`. Live `mpv` playback now renders at full frame rate (`32.5x` shrink, `0.63 ms` client decode, zero drops).

## Why audio, damage boxes, and 60 fps video broke (root cause review)

Real use after commit `196e6aa` hit three bugs. Audio sounded like a wind tunnel. Green boxes stuck on screen. 60 fps 1080p video froze and flashed the whole screen.

Each bug came from a clear cause:

1. Audio playback wrote to PulseAudio inside a tight loop with no wait. When the buffer ran dry, it poured thousands of fake sound frames per second. That made loud wind noise.
2. The green `--damage-overlay` timer only called `widget.update(dirty)`. On GPU mode, the OpenGL canvas never redrew. Cleared boxes stayed stuck on screen. Resize zoom on GPU had the same bug.
3. 1080p video hit four stalls in a row. Large frames locked the link to one frame per ping. Pausing video flashed a full-screen redraw. Region JPEG ran on one core (`8.72 ms`) instead of four (`2.60 ms`). Big box bursts collapsed into the whole screen, and the overlay stacked 512 copies of the same box.

I fixed every root cause cleanly:

- Audio now waits for PulseAudio callbacks and writes straight into shared buffers. Fake fill stops after 30 ms, so silence stays quiet.
- Green boxes now trigger GPU redraws when they clear. Matching boxes update in place, video strips merge into one box, and GPU mode skips `QPainter` when overlays are off.
- Video now keeps up to 3 frames moving at once and lowers JPEG quality slightly under load. Large video boxes split into 4 strips for 4 cores. Pausing video sharpens only that box.
- Pixel scan now uses fast bitmasks and skips already-dirty tiles. The box planner uses a fast grid instead of merging big bursts into the whole screen.
- I replaced three copy-pasted thread pools with one shared `src/common/work_pool.hpp` (~280 lines cut).

## Why shutdown took 28 seconds (root cause review)

Pressing `Ctrl+C` used to stall for 28 to 33 seconds and then exit with a cleanup error. Closing the last app window also took over 3 seconds.

Four separate delays stacked up on exit:

1. `SurfaceWidget::closeEvent()` always called `event->ignore()` so remote apps could show save prompts. When the session ended, Qt's `QApplication::quit()` asked every window to close, hit that ignore call, and canceled shutdown. The launcher then waited out its 15-second worker timeout and forced a kill.
2. The remote audio layer used blocking `pa_simple` calls and spawned `pactl unload-module` twice. Worse, `run_pactl()` used `WNOWAIT` without `waitpid`, leaving zombie `pactl` processes behind.
3. The server waited 3 seconds after the last window closed, then stopped the app, Openbox, and Xvfb one by one with 5-second timers (up to 15 seconds total). It also held back `Exit` until queued frames drained.
4. Process shutdown polled every 10 ms instead of waking on kernel exit events.

I fixed all four causes directly. The worker now closes widgets first and calls `QCoreApplication::exit(0)`. Audio runs on async `libpulse` (`pa_threaded_mainloop`) with zero `pactl` spawns. Server grace is now 500 ms, and Openbox and Xvfb get 400 ms. `Exit` sends right away when stopping, and Linux `pidfd_open` wakes the instant a child exits.

| Shutdown case | Prior `goyshell` (`02383cd`) | Latest `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Normal `Ctrl+C` | 28,425 ms (exit 1 error) | **63.9 ms** (exit 0) | **445x faster** |
| Stubborn app `Ctrl+C` (ignores SIGTERM) | 33,410 ms (exit 1 error) | **1,269 ms** (exit 0) | **26.3x faster** |
| App closes last window | 3,094 ms | **580 ms** | **5.3x faster** |

## What I changed across both overhauls

- I fixed `mpv`, SDL2, and OpenGL missing-video bugs with `DirectColor` support, an `XRender` fallback, 32-bit alpha repair, and clean X11 app env defaults.
- I added a motion-bypass dirty-region path that skips redundant shadow diffing during steady video and encodes `BGRX32` straight into crisp `q=88` 4:2:2 JPEG on 4 cores.
- I rebuilt audio with a zero-allocation lock-free ring buffer, smooth PulseAudio clock-drift tuning, `-72 dBFS` quiet gating, and auto 20 ms 192 kbps Opus (10 ms when `--mic` is on).
- I made 60 fps 1080p video smooth: 3-frame pipelining, adaptive JPEG quality, 4-core video strips (-70.3%), box-only settle, and fast bitmask dirty checks (-48.5%).
- I fixed stuck GPU damage boxes, merged duplicate overlays, and skipped `QPainter` when overlays are off.
- I replaced three duplicate thread pools with `src/common/work_pool.hpp` and shared symbol loading in `src/common/posix_utils.hpp`.
- I replaced the `s01` to `s04` folders with six domain folders (`common`, `protocol`, `transport`, `audio`, `server`, `client`) and added `CMakePresets.json`. Old flags still work.
- I cut `Ctrl+C` stop from 28.4 seconds to 64 ms, fixed three safety bugs (`explicit_bzero`, zombie `pactl`, `EventFd::drain`), and added Linux `pidfd_open`.
- I kept Qt 6.2+ support on Ubuntu 22.04+, Debian 12+, Arch, and Fedora. `xgshell-server` still builds with zero Qt or OpenGL.

## Spec check

| Original goal | Status | Notes |
| --- | --- | --- |
| Split client and server | Upgraded | Server ships with zero Qt and zero OpenGL. Client builds on Qt 6.2+ with PIE and full RELRO. |
| Clean repo and layout | Upgraded | Six Pitchfork domain folders, `CMakePresets.json`, and zero scratch or `.gitignore` files. |
| Safe memory and cleanup | Upgraded | Fixed memory caps, 12 security and reliability fixes, `explicit_bzero`, `pidfd_open`, and 64 ms clean stop. |
| Compatible network format | Extended | All 40 original wire v1 tests pass. Optional features turn on only when both ends support them. |
| Automated tests | Pass | 27 Debug tests, 28 ASan+UBSan tests, 0 `cppcheck` errors, 5 security suites, and 32 speed/stress gates pass. |
| Desktop polish and media | Done | Live resize, browser popups, async audio, mic, GPU PBOs, Wayland, tray, Debug HUD, video, and reconnect ship. |

Before I merge into `main`, I need two quick calls from you. First, are you good keeping Qt 6.2+ as the client floor? Second, are you good locking the optional audio, video, and resume flags into the spec?

## Speed results

I ran `main`, prior `goyshell` (`196e6aa`), and latest `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` or `196e6aa` | Latest `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local (0 ms) p50 / p99 | 137.1 / 186.8 ms (`main`) | **2.11 / 3.82 ms** | **65x p50** (-26.0% p99 vs `196e6aa`) |
| Broadband (20 ms ping) | 181.9 ms (`main`) | **23.0 ms** | **7.9x faster**, 80% less data |
| Cross-country (100 ms ping) | 439.5 ms (`main`) | **103.1 ms** | **4.3x faster**, 58% less data |
| Mobile (400 ms ping) | 1,339.5 ms (`main`) | **403.2 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms (`main`) | **137.0 ms** | **3.5x faster**, 61% less data |
| 1080p video diff + box plan | 1.04 ms (`196e6aa`) | **0.54 ms** (0.63 ms p95) | **48.5% faster** (1.94x) |
| Live 1080p region video (enc + dec) | 8.72 ms (`196e6aa`) | **2.60 ms** | **70.3% faster** (3.36x on 4 cores) |
| 4K lossless compress p99 | 2.71 ms (`196e6aa`) | **2.11 ms** | **22.4% faster** than `196e6aa` |
| Terminal 12 px-gap precision p99 | 120.6 us (`196e6aa`) | **98.6 us** | **18.2% faster**, 30/30 exact |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB (`main`) | **1.7 KiB** | **99.97% less data** (2.7 ms) |
| Stereo 10 ms Opus audio round-trip | Not built | **0.072 ms** | **89.5% less data** (201 B), zero hiss |
| 1,500-update memory growth | 131.8 MiB (`main`) | **0.000 KiB/update** | No leak (128.9 MiB peak) |
| All speed, stress, and security gates | 17 / 24 (`main`) | **All PASS** | 27 Debug, 28 ASan, 5 Sec, 6 Chaos |

## What I want to build next

1. Opt-in copy-paste and file drag-and-drop with strict size limits so huge pastes never freeze either PC.
2. Ready-to-install packages for Debian, Ubuntu, and Arch Linux.

See [README.md](../README.md), my [speed walkthrough](BENCHMARK-WALKTHROUGH.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
