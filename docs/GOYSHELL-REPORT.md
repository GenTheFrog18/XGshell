# `goyshell` branch report

> Quick status note from `constantines` for `GenTheFrog`.

I cut XGshell local lag from 137.1 ms down to 2.1 ms (65x faster). I fixed your Qt6 build error and added live window resize and browser popups. I also sped up screen capture by 37%. Everything still works with `main`.

## What I changed

- I fixed your Qt6 build error on strict Linux distros. Both final apps still keep all binary safety guards on.
- I added smooth live window resize, crisp high-DPI text, and borderless remote windows. You can also switch to zoom mode (`--scale=stretch`).
- I fixed browser popups, extension boxes, hamburger menus, and hover tips. Clicking stacked windows now brings the right one up.
- I locked screen capture to exact changed pixels with zero wasted boxes. Browser full repaints dropped by 37%. Full 1080p capture dropped by 31%.
- I moved GPU drawing to fast triple-buffered uploads. I also marked SSH packets low-delay and cut extra memory copies.
- I added app audio with 10 ms Opus, lossless mode, and opt-in mic support. I also built 4-core video mode, Wayland, a tray icon, and 5-minute reconnect.
- I grew the suite to 28 Debug tests and 28 memory-checked tests. All 5 security tests and 32 speed and crash gates pass.

## Spec check

| Original goal | Status | Notes |
| --- | --- | --- |
| Split client and server | Upgraded | Server builds with zero Qt and zero OpenGL. Client builds cleanly on strict Qt6 distros. |
| Clean repo | Match | Only code, tests, benchmarks, and docs live here. |
| Safe memory and cleanup | Match | Fixed memory caps, 9 security fixes, constant-time resume tokens, and clean forced-kill teardown. |
| Compatible network format | Extended | All 40 original format tests pass. New flags turn on only when both ends support them. |
| Automated tests | Pass | 28 Debug tests, 28 memory-checked tests, 5 security suites, and 32 speed and stress gates pass. |
| Desktop polish and media | Done | Live resize, browser popups, audio, mic, GPU drawing, Wayland, tray icon, video, and reconnect ship. |

Before I merge into `main`, I need two quick calls from you. First, can we require a Debian 13+ compiler or do we still need Ubuntu 22.04? Second, are you good locking the new optional audio, video, and resume flags into the spec?

## Speed results

I ran `main` and `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local (0 ms ping) | 137.1 ms | **2.1 ms** | **65x faster**, 85% less data |
| Broadband (20 ms ping) | 181.9 ms | **23.1 ms** | **7.9x faster**, 80% less data |
| Cross-country (100 ms ping) | 439.5 ms | **103.2 ms** | **4.3x faster**, 58% less data |
| Mobile (400 ms ping) | 1,339.5 ms | **403.1 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms | **136.2 ms** | **3.6x faster**, 61% less data |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** (2.7 ms) |
| 1080p fast-motion video (4-core JPEG) | Not built | **1.4 ms enc / 1.1 ms dec** | **98.4% less data** (95 KiB) |
| Stereo 10 ms Opus audio round-trip | Not built | **0.070 ms** | **89.5% less data** (201 B) |
| Stereo 10 ms lossless audio round-trip | Not built | **0.014 ms** | **53.7% less data** (889 B) |
| 1,500-update memory growth | 131.8 MiB | **0.000 KiB/update** | No leak (126.4 MiB peak) |
| All 32 speed, stress, and security tests | 17 / 24 | **32 / 32 PASS** | All pass |

## What I want to build next

1. Opt-in copy-paste and file drag-and-drop with strict size limits. Huge pastes will never freeze either PC.
2. Ready-to-install packages for Debian, Ubuntu, and Arch Linux.

See [README.md](../README.md), my [speed walkthrough](BENCHMARK-WALKTHROUGH.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
