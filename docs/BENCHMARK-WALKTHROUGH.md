# How I got `goyshell` 65x faster than `main`

> My full speed walkthrough (`constantines`) for `GenTheFrog`, comparing `main` against my latest `goyshell` build.

I cut local screen lag from 137.1 ms down to 2.1 ms (65x faster). A full 1080p browser redraw with one tiny icon dropped from 6,075 KiB down to 1.7 KiB (99.97% less data). I then added app audio, 4-core video mode, GPU drawing, Wayland, a tray icon, and auto-reconnect. Speed and memory safety stayed rock solid.

```text
Your click -> Your PC sends input -> SSH -> Remote app draws + plays audio
  -> Remote PC reads changed pixels + audio -> Compresses on 4 cores -> SSH
  -> Your PC unpacks -> Draws via GPU or fast CPU + plays sound -> Your desk
```

## What `main` did vs what I changed

Follow one mouse click, a scrolling page, or a YouTube video across that path. Every gain came from cutting wasted waiting and wasted work.

First, `main` wasted over 100 ms just sleeping. Both ends sat in fixed timer loops before checking for new input or pixels. I ripped out every sleep loop so both sides wake up the instant data arrives.

Second, `main` sent way too much of the screen. Two tiny changing corners merged into one giant box, and full browser redraws sent 6 MB for one tiny icon. I switched capture to 64 separate boxes and added 4-core 8x8 pixel diffing against a saved copy per window. Now identical redraws send zero bytes and browsers shrink by 99.97%.

Third, `main` redid heavy setup on every frame and choked on slow internet links. It created fresh shared memory every time, allowed only 1 update in flight, and needed 2 round trips per edit. I reused shared memory and window surfaces, raised active slots to 24, and added a 1-trip fast path for small edits up to 64 KiB. Mobile lag dropped from 1,339.5 ms down to 403.2 ms.

Fourth, `main` had no app audio, no fast-motion video mode, no graphics card drawing, and no reconnect. I built all four on top of the same locked SSH link.

- App audio uses a private sink per session with 10 ms Opus at 160 kbps. It also has a lossless mode and an opt-in mic path. Quiet sound drops to 0 B/s after 500 ms so tails stay smooth.
- Smart video mode (`--quality=auto`) keeps static text exact. After 3 big moving frames, it switches to 4-core JPEG at 1.4 ms per 1080p frame. Text snaps back to exact pixels 200 ms after motion stops.
- GPU drawing uses OpenGL with double-buffered uploads and dirty-box updates. A fast hardware check skips heavy Mesa drivers on VMs and saves 34.3 MiB of RAM.
- Auto-reconnect keeps the remote app alive for 5 minutes during Wi-Fi drops. It shows a banner and tray state, then hands the live SSH pipes back over an owner-only local socket.

## Full benchmark comparison vs `main`

I ran `main` and `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local network (0 ms) typical / slowest 1% | 137.1 / 186.8 ms | **2.11 / 3.75 ms** | **65x faster**, 85% less data |
| Home internet (20 ms) typical / slowest 1% | 181.9 / 235.3 ms | **23.12 / 25.33 ms** | **7.9x faster**, 80% less data |
| Cross-country (100 ms) typical / slowest 1% | 439.5 / 541.5 ms | **103.14 / 106.04 ms** | **4.3x faster**, 58% less data |
| Overseas (200 ms) typical / slowest 1% | 738.3 / 919.8 ms | **203.62 / 204.70 ms** | **3.6x faster**, 44% less data |
| Mobile hotspot (400 ms) typical / slowest 1% | 1,339.5 / 1,656.2 ms | **403.19 / 405.25 ms** | **3.3x faster**, 30% less data |
| Slow mobile (400 ms, 10 Mbps) typical / slowest 1% | 1,336.9 / 1,654.4 ms | **403.22 / 406.02 ms** | **3.3x faster** |
| Lossy Wi-Fi (100 ms, 2% loss) typical / slowest 1% | 484.5 / 612.4 ms | **140.45 / 178.74 ms** | **3.5x faster**, 61% less data |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** (4.3 ms) |
| Terminal row clear with 12 px cursor gap | 84.4 KiB | **0.75 KiB** | **99.1% less data** (0.11 ms) |
| Pure 1080p full-screen pixel scan | Not checked | **0.99 ms** | Under 1 ms on 4 cores |
| Client work per edit (accept / unpack / draw) | 4.79 / 3.40 / 2.53 ms | **0.001 / 0.070 / 0.059 ms** | **43x to 4,790x faster** |
| Smooth 1080p lossless size and decode | 1,084 KiB / 3.85 ms | **203 KiB / 1.11 ms** | **81% smaller**, 3.5x faster |
| 4K lossless compress (`3840x2160`) | 5.25 ms | **2.43 ms** | **2.2x faster** on 4 cores |
| 1080p fast-motion video (SIMD JPEG) | Not built | **1.41 ms enc / 1.03 ms dec** | **98.4% less data** (94.6 KiB) |
| Stereo 10 ms Opus audio (160 kbps + FEC) | Not built | **0.072 ms** (0.13 ms p99) | **89.5% less data** (201 B) |
| Stereo 10 ms lossless audio (bit-exact) | Not built | **0.014 ms** (0.034 ms p99) | **53.7% less data** (889 B) |
| 1,500-update soak memory | 131.8 MiB peak | **0.000 KiB/update** | No leak (130.6 MiB peak) |
| Odd-size windows (`137x91`, `3x2`) and 4K exact | **FAIL** | **PASS** (0 wrong pixels) | Fixed |
| All 32 speed, security, and stress tests | 17 / 24 | **32 / 32 PASS** | All pass |

## Pushing the new features to their limit

After adding audio, GPU drawing, smart video, and auto-reconnect, I ran 8 focused tuning rounds on the same 4-core Linux PC. I kept only changes that gave a real win and reverted every flat test. I stopped after 3 straight flat rounds (Rounds 6, 7, and 8).

| Round | What I tested | Result | Kept? |
| --- | --- | --- | --- |
| 0 | Baseline after adding audio, GPU, video, reconnect | 1080p JPEG 5.22 / 4.04 ms, lossless audio 1,082 B, Opus 86.2 us | Base |
| 1 | 4-core JPEG strips + 16-row batches, Mid-Side 3rd-order audio LPC, fullband Opus + FEC, 256-bit RGB32 unpack | **JPEG 3.6x / 3.9x faster** (1.45 / 1.04 ms), lossless audio **-17.7% smaller** (890 B) | Yes |
| 2 | AVX2 audio LPC encode, lazy diff buffer, 512 KiB protocol socket buffers | Lossless audio tail **-29%**, JPEG tail **-38%**, browser torture **-11%** | Yes |
| 3 | Hardware DRM pre-check before Mesa probe, branchless audio decode, zero-copy JPEG output | **Peak RAM -34.3 MiB** (167.8 to 133.5 MiB), Qt draw **-25%**, local p99 **-6.4%** | Yes |
| 4 | Manual CPU cache prefetch in pixel diff | Under 3% difference, noisier tail | Reverted |
| 5 | 256-bit AVX2 pixel-delta undo, zero-fill removal in audio encode, Opus complexity 4, reused JPEG buffers | **Opus -15.1%** (69.7 us), small ZstdDelta **-18% p50 / -52% p95**, JPEG decode tail **-42%** | Yes |
| 6 | Shared static JPEG lane array + direct GPU PBO DMA map | Static JPEG array flat (cache sharing) | Kept PBO map, reverted JPEG array |
| 7 | Fused single-pass stereo audio decode + lower 4-block parallel threshold | Under 5% median gain (lossless tail cleaner) | Kept fused decode, reverted threshold |
| 8 | AVX2 stereo audio de-interleave | 0% median change (3rd flat round in a row) | Reverted |

## How I tested every row

Every end-to-end test starts a real SSH server, a real `xgshell-server`, and a real desktop `xgshell` window on the same 4-core Linux PC.

For network lag, a local simulator in front of SSH adds real ping, speed caps, jitter, and packet loss. The test app paints on a steady beat while a watcher checks the desktop window on one shared clock. Missed beats add straight into the score so freezes cannot hide.

For audio and video, I test real 48 kHz stereo 10 ms Opus and lossless audio frames. I also test the silence gate, jitter buffer, and 1080p 4-core JPEG speed.

For safety, I send 50,000 broken messages, 18 memory bombs, and 32 SSH and path tricks under memory checkers. I also test 50 churning popups, stuck keys, one-way drops, and forced kills. Full details live in my [security audit](security/SECURITY-REPORT.md).

## Run it yourself

Build the Release speed suite outside this folder and run both speed binaries.

```sh
cmake -S . -B ../build-goyshell -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-goyshell -j
../build-goyshell/xgshell-bench-micro
../build-goyshell/xgshell-bench-e2e --client-bin ../build-goyshell/xgshell --server-bin ../build-goyshell/xgshell-server --out-dir ../bench-goyshell --revision goyshell
```

Run all 28 memory-checked unit tests and the security attack suite.

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
../build-asan/xgshell-bench-security
```

Other docs are [README.md](../README.md), my [branch report](GOYSHELL-REPORT.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
