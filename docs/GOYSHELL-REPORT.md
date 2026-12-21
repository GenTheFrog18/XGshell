# `goyshell` branch report

> Quick briefing from `constantines` for `GenTheFrog`.

I cut `Ctrl+C` shutdown from 28.4 seconds to 64 ms (445x faster). Local screen lag also dropped from 137.1 ms to 2.09 ms (65.6x faster). I moved the code into a clean Pitchfork layout and built an async `libpulse` audio engine. I also added `pidfd_open` process reaping, color terminal logs, and an optional Debug HUD. Everything still works with `main`.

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

## What I changed in this overhaul

- I replaced the numbered `s01` to `s04` folders with six domain folders (`common`, `protocol`, `transport`, `audio`, `server`, `client`). I also added `CMakePresets.json` (`release`, `client`, `server`, `debug`, `asan`, `bench`). Old CMake and CLI flags still work as aliases.
- I cut `Ctrl+C` shutdown from 28.4 seconds to 64 ms. I fixed the Qt `closeEvent` veto, added Linux `pidfd_open`, trimmed stop timers, and sent `Exit` right away.
- I moved audio to async `libpulse` (`pa_threaded_mainloop` and `pa_stream`). It works on PipeWire-Pulse and PulseAudio, stops in under 5 ms, and removes every `pactl` spawn.
- I fixed three silent safety bugs. Resume secrets now clear with `explicit_bzero` (CWE-14), `EventFd::drain()` checks `n < 0`, and shared POSIX helpers live in `src/common/posix_utils.hpp`.
- I polished the CLI, terminal, and desktop UX. New touches include grouped `--help`, `-V`, `NO_COLOR` colors, error hints, sentence-case tray labels, and a corner Debug HUD (`--hud` or `Ctrl+Alt+D`).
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

I ran `main`, prior `goyshell` (`02383cd`), and latest `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | Latest `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local (0 ms ping) | 137.1 ms | **2.09 ms** | **65.6x faster**, 85% less data |
| Broadband (20 ms ping) | 181.9 ms | **23.0 ms** | **7.9x faster**, 80% less data |
| Cross-country (100 ms ping) | 439.5 ms | **103.1 ms** | **4.3x faster**, 58% less data |
| Mobile (400 ms ping) | 1,339.5 ms | **403.2 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms | **137.0 ms** | **3.5x faster**, 61% less data |
| Pure 1080p full-screen pixel scan | Not checked | **0.81 ms** (0.90 ms p99) | **-29% tail** vs prior `goyshell` |
| Smooth 1080p ZstdDelta decode | 3.85 ms | **1.07 ms** | **3.6x faster** than `main` (-19% vs prior) |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** (2.72 ms) |
| 1080p fast-motion video (4-core JPEG) | Not built | **1.43 ms enc / 1.14 ms dec** | **98.4% less data** (95 KiB) |
| Stereo 10 ms Opus audio round-trip | Not built | **0.072 ms** | **89.5% less data** (201 B) |
| 1,500-update memory growth | 131.8 MiB | **0.000 KiB/update** | No leak (128.8 MiB peak) |
| All 32 speed, stress, and security tests | 17 / 24 | **32 / 32 PASS** | All pass |

## What I want to build next

1. Opt-in copy-paste and file drag-and-drop with strict size limits so huge pastes never freeze either PC.
2. Ready-to-install packages for Debian, Ubuntu, and Arch Linux.

See [README.md](../README.md), my [speed walkthrough](BENCHMARK-WALKTHROUGH.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
