# `goyshell` branch report

> Quick status note from `constantines` for `GenTheFrog`.

I pushed XGshell from 137.1 ms down to 2.1 ms (65x faster) on my `goyshell` branch. I also added app audio, opt-in mic support, GPU drawing, Wayland, a tray icon, auto-reconnect, and fast video. Everything still works with `main`.

## What I changed

- I took out sleep loops on both ends and added a one-trip fast path. Clicks and typing now move right away.
- I built 4-core pixel diffing, cached window surfaces, and 4-core compression. Browsers now send only changed pixels.
- I added app audio over SSH with 10 ms Opus sound, lossless mode, and opt-in mic support. Quiet audio drops to 0 B/s.
- I added smart video mode (`--quality=auto`) with 4-core JPEG during fast motion. Text snaps back to exact pixels when motion stops.
- I added OpenGL GPU drawing with fast uploads and CPU fallback. A quick check skips heavy software drivers on VMs.
- I added native Wayland, an automatic tray icon, and 5-minute auto-reconnect over a private local socket.
- I grew the test suite to 28 Debug tests, 28 memory-checked tests, and 32 speed, crash, and safety gates.

## Spec check

| Original goal | Status | Notes |
| --- | --- | --- |
| Split client and server | Upgraded | Server builds with zero Qt and zero OpenGL. Audio libs load at runtime only when present. |
| Clean repo | Match | Only code, tests, benchmarks, and docs live here. |
| Safe memory and cleanup | Match | Fixed memory limits, 9 security fixes, constant-time resume tokens, and clean forced-kill teardown. |
| Compatible network format | Extended | All 40 original format tests pass. Audio, video, and reconnect flags turn on only when both ends support them. |
| Automated tests | Pass | 28 Debug tests, 28 memory-checked tests, 5 security suites, and 32 speed and stress gates pass. |
| Desktop polish and media | Done | App audio, mic, GPU drawing, Wayland, tray icon, smart video, and auto-reconnect now ship. |

Before I open a merge into `main`, I need two quick calls from you. First, are we cool requiring a Debian 13+ compiler or do we still need Ubuntu 22.04? Second, are you good locking the new optional audio, video, and resume flags into the spec?

## Speed results

I ran `main` and `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local (0 ms ping) | 137.1 ms | **2.1 ms** | **65x faster**, 85% less data |
| Broadband (20 ms ping) | 181.9 ms | **23.1 ms** | **7.9x faster**, 80% less data |
| Cross-country (100 ms ping) | 439.5 ms | **103.1 ms** | **4.3x faster**, 58% less data |
| Mobile (400 ms ping) | 1,339.5 ms | **403.2 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms | **140.4 ms** | **3.5x faster**, 61% less data |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** |
| 1080p fast-motion video (4-core JPEG) | Not built | **1.4 ms enc / 1.0 ms dec** | **98.4% less data** (95 KiB) |
| Stereo 10 ms Opus audio round-trip | Not built | **0.072 ms** | **89.5% less data** (201 B) |
| Stereo 10 ms lossless audio round-trip | Not built | **0.014 ms** | **53.7% less data** (889 B) |
| 1,500-update memory growth | 131.8 MiB | **0.000 KiB/update** | No leak (130.6 MiB peak) |
| All 32 speed, stress, and security tests | 17 / 24 | **32 / 32 PASS** | All pass |

## What I want to build next

1. Opt-in copy-paste and drag-and-drop files with hard size caps so huge pastes cannot freeze either PC.
2. Ready-to-install packages for Debian, Ubuntu, and Arch Linux.

Other docs are [README.md](../README.md), my [speed walkthrough](BENCHMARK-WALKTHROUGH.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
