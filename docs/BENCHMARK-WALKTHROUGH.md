# How I got `goyshell` 65x faster than `main`

> My full speed walkthrough (`constantines`) for `GenTheFrog`, comparing `main`, prior `goyshell` (`02383cd`), and latest `goyshell`.

I cut local screen lag from 137.1 ms down to 2.09 ms (65.6x faster) and cut `Ctrl+C` shutdown from 28.4 seconds down to 63.9 ms (445x faster). A 1080p browser redraw with one tiny icon fell from 6,075 KiB to 1.7 KiB in 2.7 ms, saving 99.97% of the data. I also rebuilt the codebase into a clean Pitchfork layout, moved audio to async `libpulse`, and added a live corner Debug HUD.

```text
Your click -> Your PC sends input -> SSH -> Remote app draws + plays audio
  -> Remote PC reads changed pixels + audio -> Compresses on 4 cores -> SSH
  -> Your PC unpacks -> Draws via GPU or fast CPU + plays sound -> Your desk
```

## What `main` did vs what I changed

Follow one mouse click, a resized browser, or a `Ctrl+C` quit across that path. Every gain came from cutting wasted waiting and wasted work.

First, `main` wasted over 100 ms sleeping. Both ends sat in timer loops before checking for input or pixels. I cut every sleep loop so both ends wake the instant data arrives.

Second, `main` sent too much of the screen. Two small moving corners merged into one giant box, and full browser redraws sent 6 MB for one tiny icon. I switched capture to 64 tight boxes with zero wasted space, added 4-core exact SIMD pixel diffing, and turned off unused root screen copies. Now still redraws send zero bytes, and browsers shrink by 99.97% in 2.7 ms.

Third, `main` redid setup on every frame and stalled on slow links. It made new shared memory each time and allowed only 1 update in flight. I reused shared memory and window surfaces, raised active slots to 24, marked SSH packets low-delay, and cut extra copies. Mobile lag dropped from 1,339.5 ms down to 403.2 ms.

Fourth, `main` locked windows to one size and dropped browser popups. Resizing did nothing, high-DPI text looked soft, and toolbar menus failed to click. I added live window resize, crisp high-DPI text, borderless remote windows, `--resize=stretch` zoom, and full popup tracking.

Fifth, closing a session with `Ctrl+C` hung for 28 to 33 seconds and exited with an error. `SurfaceWidget::closeEvent()` vetoed `QApplication::quit()`, blocking `pa_simple` audio and `pactl` stalled teardown, and 3-to-5-second timers stacked up. I tore down widgets cleanly before `QCoreApplication::exit(0)`, switched audio to async `libpulse` with zero `pactl` spawns, added Linux `pidfd_open`, and trimmed server stop timers. Normal `Ctrl+C` now exits cleanly in 63.9 ms.

Sixth, `main` had no app audio, fast video, GPU drawing, Debug HUD, or reconnect. I built all five over the same locked SSH link.

- App audio runs through async `libpulse` (`pa_threaded_mainloop`) with 10 ms Opus at 160 kbps, lossless mode, and opt-in mic support. Silence drops to 0 B/s after 500 ms, and stop finishes in under 5 ms.
- Smart video mode (`--quality=auto`) keeps still text exact. After 3 large moving frames, it shifts to 4-core JPEG at 1.43 ms per frame, then snaps text back to exact pixels 200 ms after motion stops.
- GPU drawing uses OpenGL with triple-buffered uploads and tight box updates. A fast hardware check skips heavy Mesa drivers on VMs, saving 34.3 MiB of RAM.
- Auto-reconnect keeps your remote app alive for 5 minutes during Wi-Fi drops and hands the live pipes back over an owner-only local socket.

## Full benchmark comparison vs `main` and prior `goyshell`

I ran `main`, prior `goyshell` (`02383cd`), and latest `goyshell` on the same 4-core Linux PC.

| Test | `main` | Prior `02383cd` | Latest `goyshell` |
| --- | ---: | ---: | ---: |
| Local network (0 ms) p50 / p99 | 137.1 / 186.8 ms | 2.12 / 6.07 ms | **2.09 / 5.16 ms** |
| Home internet (20 ms) p50 / p95 | 181.9 / 235.3 ms | 23.09 / 23.76 ms | **23.03 / 25.25 ms** |
| Cross-country (100 ms) p50 / p95 | 439.5 / 541.5 ms | 103.16 / 104.67 ms | **103.08 / 104.51 ms** |
| Overseas (200 ms) p50 / p95 | 738.3 / 919.8 ms | 203.61 / 204.19 ms | **203.57 / 204.12 ms** |
| Mobile hotspot (400 ms) p50 / p95 | 1,339.5 / 1,656.2 ms | 403.10 / 404.18 ms | **403.40 / 404.63 ms** |
| Slow mobile (400 ms, 10 Mbps) p50 / p95 | 1,336.9 / 1,654.4 ms | 403.17 / 404.38 ms | **403.25 / 404.29 ms** |
| Lossy Wi-Fi (100 ms, 2% loss) p50 / p95 | 484.5 / 612.4 ms | 136.24 / 166.89 ms | **136.97 / 170.21 ms** |
| `Ctrl+C` stop (normal app) | Not timed | 28,425 ms (err) | **63.9 ms** (445x faster) |
| `Ctrl+C` stop (hung app) | Not timed | 33,410 ms (err) | **1,269 ms** (26.3x faster) |
| App closes last window | Not timed | 3,094 ms | **580 ms** (5.3x faster) |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | 1.7 KiB (2.72 ms) | **1.7 KiB (2.72 ms)** |
| Browser 60 Hz full-repaint torture | Not built | 2.67 / 2.88 ms | **2.80 / 3.72 ms** (60/60 exact) |
| Terminal row clear with 12 px gap | 84.4 KiB | 0.75 KiB (0.085 ms) | **0.75 KiB (0.085 ms)** |
| Pure 1080p full-screen pixel scan | Not checked | 0.86 / 1.27 ms | **0.81 / 0.90 ms** (-29% tail) |
| Smooth 1080p ZstdDelta decode | 3.85 ms | 1.32 ms | **1.07 ms** (-19% faster) |
| 4K lossless compress (`3840x2160`) p99 | 5.25 ms | 2.85 ms | **2.22 ms** (-22% faster) |
| 1080p fast-motion video (SIMD JPEG) | Not built | 1.44 / 1.07 ms | **1.43 / 1.14 ms** (94.6 KiB) |
| Stereo 10 ms Opus audio (160 kbps + FEC) | Not built | 0.070 ms (201 B) | **0.072 ms** (201 B) |
| Stereo 10 ms lossless audio (bit-exact) | Not built | 0.014 ms (889 B) | **0.014 ms** (889 B) |
| Client work (accept / unpack / draw p95) | 4.79 / 3.40 / 2.53 ms | 0.011 / 0.057 / 0.056 ms | **0.001 / 0.067 / 0.058 ms** |
| 1,500-update soak memory | 131.8 MiB peak | 0.000 KiB/upd | **0.000 KiB/upd** (128.8 MiB) |
| All 32 speed, security, and stress tests | 17 / 24 | 32 / 32 PASS | **32 / 32 PASS** |

## First 8 tuning rounds

After adding audio, GPU drawing, video, and reconnect, I ran 8 tuning rounds on the same Linux PC. I kept real wins and reverted flat tests. I stopped after 3 straight flat rounds (Rounds 6 to 8).

| Round | What I tested | Result | Kept? |
| --- | --- | --- | --- |
| 0 | Baseline after adding audio, GPU, video, reconnect | 1080p JPEG 5.22 / 4.04 ms, lossless audio 1,082 B, Opus 86.2 us | Base |
| 1 | 4-core JPEG strips, 3rd-order audio LPC, fullband Opus + FEC, SIMD unpack | **JPEG 3.6x / 3.9x faster** (1.45 / 1.04 ms), lossless audio **-17.7%** (890 B) | Yes |
| 2 | SIMD audio encode, lazy diff buffer, 512 KiB socket buffers | Lossless audio tail **-29%**, JPEG tail **-38%**, browser torture **-11%** | Yes |
| 3 | Hardware DRM check before Mesa probe, branchless audio decode, zero-copy JPEG | **Peak RAM -34.3 MiB** (167.8 to 133.5 MiB), Qt draw **-25%** | Yes |
| 4 | Manual CPU cache prefetch in pixel diff | Under 3% difference, noisier tail | Reverted |
| 5 | SIMD pixel-delta undo, zero-fill cut in audio, Opus level 4, reused JPEG buffers | **Opus -15.1%** (69.7 us), small ZstdDelta **-18%**, JPEG tail **-42%** | Yes |
| 6 | Shared static JPEG array + direct GPU buffer map | Static JPEG array flat from cache sharing | Kept GPU map |
| 7 | Fused stereo audio decode + lower 4-block parallel cutoff | Under 5% median gain (cleaner audio tail) | Kept decode |
| 8 | SIMD stereo audio de-interleave | 0% median change (3rd flat round) | Reverted |

## Next 10 tuning rounds

Next I pushed capture, exact dirty regions, GPU uploads, and SSH pipes for 10 more rounds. Browser repaints fell 37% (`4.32 ms` to `2.72 ms`). Full 1080p capture fell 31% (`5.47 ms` to `3.75 ms`). I stopped after 3 flat median rounds in a row (Rounds 8 to 10).

| Round | What I tested | Result | Kept? |
| --- | --- | --- | --- |
| 0 | Start of wave 2 (after resize, popups, and Qt6 fix) | Browser blit 4.32 ms, full 1080p capture 5.47 ms, client unpack 0.070 ms | Base |
| 1 | Triple-buffered persistent GPU uploads, low-delay SSH, batched writes, capture-side pack | **Client unpack -17%**, Qt draw **-12%**, terminal box **-19%**, RAM **-13%** | Yes |
| 2 | Zero-waste dirty boxes, read-only SIMD pixel scan, reused LZ4 buffers, work-stealing pools | **1080p gradient decode -30%**, pure 1080p pixel scan **-17% p50 / -42% p99** | Yes |
| 3 | 2D SIMD dirty-box blitter on CPU fallback | Cleaner partial window updates with exact pixel edges | Yes |
| 4 | Manual composite redirect (skips hidden root copy), borderless Openbox, 1-pass pixel pack | **Browser blit -37%** (2.72 ms), **60 Hz torture -38%**, full capture **-21%** | Yes |
| 4b | 8-stripe parallel XCB capture workers | **30% slower** at p99 from memory bus traffic | Reverted |
| 5 | Zero-copy SSH read, zero-copy chunk handoff, direct capture socket reads | Cleaner memory path, under 5% median shift | Yes |
| 6 | 4-core color copy + frame recycler + 16-chunk diff split | Flat from memory bandwidth limit | Reverted |
| 7 | Non-temporal streaming stores for saved window shadow copy | **Full 1080p capture -11%** (4.33 ms to 3.82 ms) | Yes |
| 8 | Dual 32-pixel streaming stores for large 1080p and 4K frames | Median -2.2% (flat #1), **p95 tail -13.5%** (3.97 ms), 2.5x lower jitter | Yes |
| 9 | 3-store SIMD pixel-delta undo (down from 4 stores) | Small ZstdDelta -1.5% (flat #2) | Yes |
| 10 | 4-chunk work-stealing batch in parallel compressor | +2.7% slower on 4K decode (flat #3, stop) | Reverted |

## How I tested every row

Every live test runs a real SSH server, `xgshell-server`, and desktop `xgshell` window on one 4-core Linux PC.

For network lag, a local shaper sits in front of SSH. It adds real ping, speed limits, jitter, and packet loss. A test app draws on a fixed beat while a watcher checks the local window. Missed beats add into the score so stalls cannot hide.

For shutdown speed, I ran a real X11 test app over loopback SSH across three cases: closing its last window while staying alive in the background, receiving `Ctrl+C` normally, and receiving `Ctrl+C` while ignoring `SIGTERM`.

For screen accuracy, I run 60 Hz full-window browser repaints where two tiny icons move, plus 30 still frames. Every moved pixel must match, and still frames must emit zero edits.

For safety, I send 50,000 broken frames, 18 memory bombs, and 32 SSH and path tricks under memory checkers. I also test 50 churning popups, stuck keys, one-way drops, and forced kills. See full details in my [security audit](security/SECURITY-REPORT.md).

## Run it yourself

Build the Release speed suite outside this folder using presets and run both binaries.

```sh
cmake --preset bench
cmake --build --preset bench
../build-bench/xgshell-bench-micro
../build-bench/xgshell-bench-e2e --client-bin ../build-bench/xgshell --server-bin ../build-bench/xgshell-server --out-dir ../bench-goyshell --revision goyshell
```

Run all 28 memory-checked unit tests and the security attack suite.

```sh
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
../build-asan/xgshell-bench-security
```

See [README.md](../README.md), my [branch report](GOYSHELL-REPORT.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
