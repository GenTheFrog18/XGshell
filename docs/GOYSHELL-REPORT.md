# `goyshell` branch report

> Quick status note from `constantines` for `GenTheFrog`.

I pushed XGshell from 137.1 ms down to 2.1 ms (65x faster) on my `goyshell` branch. I also cut browser full-redraw data by 99.97%, fixed 9 security bugs, and kept full support for `main`.

## What I changed

- I ripped out the sleep loops on both ends so clicks and screen edits move right away.
- I added a one-trip fast path for tiny edits so slow links stop waiting twice. Older `main` builds still fall back cleanly to two trips.
- I built 4-core pixel diffing and surface caching so browsers send only changed pixels and terminal clears stop stretching green bars.
- I split big 1080p and 4K frames across 4 CPU cores and added a color-step filter. Smooth 1080p screens now shrink by 81% with exact pixels.
- I switched the desktop window to native 32-bit images, kept 1x and 2x text sharp, and merged fast scroll bursts.
- I added 29 pass-or-fail tests that guard speed, pixel accuracy, crashes, and security.

## Spec check

| Original goal | Status | Notes |
| --- | --- | --- |
| Split client and server | Upgraded | Uses a newer C++ compiler and optional extra compression. Server still needs zero Qt packages. |
| Clean repo | Match | Only code, tests, benchmarks, and docs live here. |
| Safe memory and cleanup | Match | Fixed memory limits, 9 security fixes, and zero leftover processes after force kills. |
| Compatible network format | Extended | All 40 original format tests pass. New speed flags turn on only when both ends support them. |
| Automated tests | Pass | 25 Debug tests, 25 memory-checked tests, 5 security suites, 2.1M+ fuzz runs, and 29 speed and stress gates pass. |
| Split installs and audio | Ready | Split installs and sharp 1x/2x scaling work now. Packages and app audio are next. |

Before I open a merge into `main`, I need two quick calls from you. First, are we cool requiring a Debian 13+ compiler or do we still need Ubuntu 22.04? Second, are you good locking the new optional speed flags into the spec?

## Speed results

I ran `main` and `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local (0 ms ping) | 137.1 ms | **2.1 ms** | **65x faster**, 85% less data |
| Broadband (20 ms ping) | 181.9 ms | **23.2 ms** | **7.8x faster**, 80% less data |
| Cross-country (100 ms ping) | 439.5 ms | **103.0 ms** | **4.3x faster**, 58% less data |
| Mobile (400 ms ping) | 1,339.5 ms | **403.2 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms | **139.0 ms** | **3.5x faster**, 61% less data |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** |
| Odd-width windows (`137x91`, `3x2`) | **FAIL** | **PASS** | Fixed |
| 1,500-update memory growth | 131.8 MiB | **0.000 KiB/update** | No leak |
| All 29 speed, stress, and security tests | 17 / 24 | **29 / 29 PASS** | All pass |

## What I want to build next

1. App audio over the same SSH link with a low-lag default and optional lossless mode.
2. Opt-in copy-paste and drag-and-drop files with hard size caps so huge pastes cannot freeze either PC.
3. Native Wayland support, auto-reconnect on Wi-Fi drops, and an optional tray icon.
4. Ready-to-install packages for Debian, Ubuntu, and Arch Linux.
5. Optional fast-motion video mode for 3D or video apps while keeping exact pixels as default.

Other docs are [README.md](../README.md), my [speed walkthrough](BENCHMARK-WALKTHROUGH.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
