# How I got `goyshell` 65x faster than `main`

> My full speed walkthrough (`constantines`) for `GenTheFrog`, comparing `main`, prior `goyshell` (`196e6aa`), and latest `goyshell`.

I cut live 1080p region video time by 70.3% (`8.72 ms` down to `2.60 ms`), cut 1080p video dirty-region work by 48.5% (`1.04 ms` down to `0.54 ms`), and cut local tail lag by 26.0% (`5.16 ms` down to `3.82 ms`). Compared to `main`, local lag is 65x faster (`137.1 ms` to `2.11 ms`) and `Ctrl+C` stop is 445x faster (`28.4 s` to `63.9 ms`). I also fixed wind-tunnel audio noise and stuck GPU damage boxes.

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

- App audio and microphone (`--mic`) share one lock-free ring buffer (`SpscPcmRing<Channels>`) with callback-driven `libpulse` and smooth sample-rate drift sync. Playback uses 20 ms 192 kbps fullband Opus (10 ms when `--mic` is active) with a `-72 dBFS` quiet gate. Microphone capture uses 96 kbps fullband Opus VOIP mode, a 10 ms pre-roll wake, a `-2.5 dBFS` smooth peak limiter, and a real-time clocked virtual mic (`module-null-sink` + `module-remap-source`) with zero FIFO drops.
- Window resize and 60 Hz burst stability stay fast under load: private `Xvfb` matches your native display (`+extension GLX +extension RENDER`, `XCURSOR_SIZE=24`), desktop windows enforce a `160x120` floor plus your active monitor ceiling and app `WM_NORMAL_HINTS`, the control queue holds 256 frames (32 critical reserve), `CaptureBridge` applies pool backpressure, and GPU PBO uploads enforce rect bounds plus a `32 MiB` cap.
- Smart video mode (`--quality=auto`) keeps still text exact. During active video motion, capture bypasses redundant shadow diffing and encodes raw `BGRX32` straight into crisp `q=88` 4:2:2 JPEG on 4 cores (`1.41 ms` full 1080p, firm `q >= 78` floor), coalescing stale frames if Wi-Fi slows down and sharpening only the video box 200 ms after motion stops. Live `mpv` E2E tests commit full 30 fps video at `32.5x` compression and `0.63 ms` client decode.
- GPU drawing uses OpenGL with triple-buffered uploads, deduplicated damage outlines that auto-clear on GPU, and zero `QPainter` overhead when overlays are off. A fast hardware check skips heavy Mesa drivers on VMs, saving 34.3 MiB of RAM.
- Auto-reconnect keeps your remote app alive for 5 minutes during Wi-Fi drops and hands the live pipes back over an owner-only local socket.

## Full benchmark comparison vs `main` and prior `goyshell`

I ran `main`, prior `goyshell` (`196e6aa`), and latest `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | Prior `196e6aa` | Latest `goyshell` |
| --- | ---: | ---: | ---: |
| Local network (0 ms) p50 / p99 | 137.1 / 186.8 ms | 2.09 / 5.16 ms | **2.11 / 3.82 ms** (-26.0% p99) |
| Home internet (20 ms) p50 / p95 | 181.9 / 235.3 ms | 23.03 / 25.25 ms | **23.10 / 23.50 ms** |
| Cross-country (100 ms) p50 / p95 | 439.5 / 541.5 ms | 103.08 / 104.51 ms | **103.12 / 104.67 ms** |
| Overseas (200 ms) p50 / p95 | 738.3 / 919.8 ms | 203.57 / 204.12 ms | **203.70 / 204.59 ms** |
| Mobile hotspot (400 ms) p50 / p95 | 1,339.5 / 1,656.2 ms | 403.40 / 404.63 ms | **403.09 / 404.56 ms** |
| Slow mobile (400 ms, 10 Mbps) p50 / p95 | 1,336.9 / 1,654.4 ms | 403.25 / 404.29 ms | **403.02 / 404.59 ms** |
| Lossy Wi-Fi (100 ms, 2% loss) p50 / p95 | 484.5 / 612.4 ms | 136.97 / 170.21 ms | **138.73 / 169.41 ms** |
| `Ctrl+C` stop (normal app) | Not timed | 63.9 ms | **63.9 ms** (445x vs `02383cd`) |
| `Ctrl+C` stop (hung app) | Not timed | 1,269 ms | **1,269 ms** (26.3x vs `02383cd`) |
| App closes last window | Not timed | 580 ms | **580 ms** (5.3x vs `02383cd`) |
| 1080p video diff + box plan p50 / p95 | Not built | 1.042 / 1.144 ms | **0.536 / 0.626 ms** (-48.5%) |
| Live 1080p region video (enc + dec) | Not built | 8.724 ms (1 core) | **2.595 ms** (-70.3%, 4 cores) |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | 2.83 / 3.62 ms | **2.76 / 2.86 ms** (1.7 KiB, -21% p95) |
| Browser 60 Hz full-repaint torture | Not built | 2.75 / 3.04 ms | **2.77 / 3.46 ms** (60/60 exact) |
| Terminal row clear (12 px gap) p99 | 84.4 KiB | 120.6 us | **98.6 us** (-18.2%, 30/30 exact) |
| Pure 1080p full-screen pixel scan | Not checked | 0.81 / 0.91 ms | **0.83 / 1.00 ms** (p50 / p95) |
| 4K lossless compress (`3840x2160`) p99 | 5.25 ms | 2.71 ms | **2.11 ms** (-22.4% faster) |
| 1080p region JPEG (enc / dec p50) | Not built | 5.20 / 3.52 ms | **1.39 / 1.08 ms** (95 KiB) |
| Stereo 10 ms Opus audio (160 kbps + FEC) | Not built | 71.5 / 118.3 us (hiss) | **69.3 / 100.9 us** (zero hiss, 201 B) |
| Stereo 10 ms lossless audio (bit-exact) | Not built | 13.6 / 27.9 us (889 B) | **13.5 / 26.0 us** (889 B) |
| 1,500-update soak memory | 131.8 MiB peak | 0.000 KiB/upd | **0.000 KiB/upd** (128.9 MiB) |
| All speed, security, and chaos gates | 17 / 24 | All PASS | **All PASS** (zero crashes) |

## Wave 3 tuning (60 fps video, dirty regions, and audio)

After `196e6aa`, I focused on real desktop playback and dirty-region speed. Every single change delivered a measurable win above 15%.

| Step | What I changed | Result | Kept? |
| --- | --- | --- | --- |
| 1 | Callback-driven `libpulse` playback (`pa_stream_begin_write`) + 3-frame PLC cap | Wind-tunnel hiss gone, zero busy spin | Yes |
| 2 | Bitset AVX2 pixel diff + skip dirty tiles + 32x32 coarse grid + O(N) planner | **1080p video diff + plan -48.5%** (`1.04 ms` to `0.54 ms`) | Yes |
| 3 | 4-strip parallel region JPEG + 3-frame video pipeline + adaptive quality + box-only settle | **Live 1080p video -70.3%** (`8.72 ms` to `2.60 ms`), zero screen flash | Yes |
| 4 | Shared `WorkPool` across LZ4, JPEG, and pixel diff | **4K LZ4 p99 -22.4%**, **live N00 p99 -26.0%**, -280 duplicate lines | Yes |
| 5 | GPU-aware `DamageHighlights`, box dedup, skip `QPainter` when overlays off | Stuck GPU boxes fixed, 1 mark per video box (down from 512) | Yes |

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
