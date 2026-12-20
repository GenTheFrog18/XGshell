# `goyshell` branch report

> Experimental branch by `constantines` with `GenTheFrog`. Made XGshell 3x to 44x faster, cut data up to 85%, fixed 9 security bugs, and kept full support for `main`.

## What changed

- Swapped sleep loops for instant wakeups on both ends. Clicks and screen edits move right away.
- Sent tiny screen edits in one network trip instead of two. Older `main` builds still fall back to two trips.
- Added better lossless compression plus a color-diff pass for smooth images. Smooth 1080p screens shrink by 40% with exact pixels.
- Cut screen capture waits in half and reused one image buffer instead of making new ones every frame.
- Redrew only changed parts of each window to stop flicker. Grouped rapid mouse and scroll events.
- Added 24 pass-or-fail speed, crash, and security tests.

## Spec check

| Original goal | Status | Notes |
| --- | --- | --- |
| Split client and server | Upgraded | Uses a newer C++ compiler and optional extra compression. Server still needs zero desktop packages. |
| Clean repo | Match | Only code, tests, benchmarks, and docs live here. |
| Safe memory and cleanup | Match | Fixed memory limits, 9 security fixes, and zero leftover processes after force kills. |
| Compatible network format | Extended | All 40 original format tests pass. New speed flags only turn on when both ends support them. |
| Automated tests | Pass | 24 Debug tests, 25 memory-checked tests, 5 security suites, 2.1M+ fuzz runs, and 24 speed gates pass. |
| Split installs and audio | Ready | Split client and server installs work now. Packages and app audio are next. |

Two quick calls before we merge into `main`. First, are we cool requiring Debian 13+ compiler or do we still need Ubuntu 22.04? Second, are we good locking the new optional speed flags into the spec?

## Speed results

Same 4-core Linux machine, back-to-back runs.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local (0 ms ping) | 137.1 ms | **3.1 ms** | **44x faster**, 85% less data |
| Broadband (20 ms ping) | 181.9 ms | **24.2 ms** | **7.5x faster**, 80% less data |
| Cross-country (100 ms ping) | 439.5 ms | **104.3 ms** | **4.2x faster**, 58% less data |
| Mobile (400 ms ping) | 1,339.5 ms | **404.4 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms | **139.8 ms** | **3.5x faster**, 61% less data |
| Odd-width windows (`137x91`, `3x2`) | **FAIL** | **PASS** | Fixed |
| 1,500-update memory growth | 131.8 MiB | **0.000 KiB/update** | No leak |
| Security and fuzz tests | None | **5 / 5 PASS** (2.15M+) | No crashes, no RCE |

## What to build next

1. App audio over the same SSH link. Keep it private per session with low-lag default and optional lossless mode.
2. Opt-in copy-paste and drag-and-drop files with hard size limits so huge pastes cannot freeze either PC.
3. Sharp HiDPI scaling, native Wayland support, auto-reconnect on Wi-Fi drops, and an optional tray icon.
4. Ready-to-install packages for Debian, Ubuntu, and Arch Linux.
5. Optional fast-motion video mode for 3D or video apps while keeping exact pixels as default.

Other docs are [README.md](../README.md), [commit-by-commit speed walkthrough](BENCHMARK-WALKTHROUGH.md), [security audit](security/SECURITY-REPORT.md), and [live stats](performance.md).
