# How `goyshell` got 62x faster (`main` vs `goyshell`)

> Full walkthrough by `constantines` for `GenTheFrog`, from commit 1 (`95511fd`) to commit 15 (`d4a7578`).

`goyshell` cut local screen lag from 137.1 ms down to 2.2 ms (62x faster). Browser full-window redraws with one moving icon dropped from 6,075 KiB down to 1.7 KiB (99.97% less data). Every pixel stays exact with zero blur, and all 40 original format tests still pass.

## What `main` did vs what `goyshell` does

Follow one mouse click from your PC to the remote PC and back to your screen. Every big speedup came from removing wasted waiting and wasted work.

```text
Your click -> Your PC sends input -> SSH -> Remote PC draws app
  -> Remote PC reads changed screen -> Shrinks pixels -> Sends over SSH
  -> Your PC unpacks pixels -> Draws only changed spot -> Your screen
```

First, `main` wasted over 100 ms just sleeping. When the remote app drew a new picture, the server did not wake up right away. It sat inside a 20 ms timer before checking for new screen pictures. The screen reader also slept 5 ms every loop, and your desktop app slept 2 ms on both of its loops. All those naps stacked together on every click. `goyshell` deleted those sleep loops (`95511fd`). Now each side wakes up the instant new data shows up.

Second, `main` grabbed way too much of the screen and redid heavy setup every frame. If two small corners changed on a 1080p window, `main` drew one giant box around both corners and sent the whole 1080p screen. `main` also built a brand-new shared memory space, threw it away after one picture, waited on 10 display checks per frame, and wiped 6 to 33 MB of memory to zero right before writing fresh pixels over it. `goyshell` changed the reader to track up to 64 separate small boxes per frame (`95511fd`), which cut two-corner 1080p edits from 107.7 KiB down to 15.6 KiB. `goyshell` also reuses one memory space across frames (`95511fd`), cut display checks from 10 down to 4 (`926e1c3`), stopped wiping memory before overwriting it (`036fc7e`), and packed pixels in fast parallel batches (`702acaf`).

Third, `main` used only one fast compressor that struggled on smooth colors. A smooth 1080p image stayed huge at 1,084 KiB. `goyshell` added a stronger lossless compressor plus a smart color-step trick (`ca803bb`). That trick checks a tiny sample of pixels first and turns on only for smooth graphics, shrinking smooth 1080p images down to 203 KiB while keeping text fast. When an image is pure random noise that will not shrink, `goyshell` stops early after two small blocks and sends raw pixels (`702acaf`).

Fourth, `main` choked on slow internet links. `main` only let 1 screen update travel at a time, broke images into small 16 KiB pieces, and needed 2 full back-and-forth trips for every tiny edit (first ask permission, wait for yes, then send pixels). On a 400 ms mobile link, 2 trips took 800 ms, waiting behind 1 active update added another 400 ms, and local waits added 139 ms (1,339.5 ms total). `goyshell` raised the cap to 24 active updates, 64 KiB pieces, and a 4 MiB send window (`0e3897b`). Then `goyshell` added a one-trip fast path for small edits up to 64 KiB (`6552495`) and packed each small edit into one single send call (`8006120`). After a window's first full image shows up, small edits go in 1 trip (400 ms) plus 4.4 ms of local work (404.4 ms total). Older `main` builds ignore the new speed flags and keep working in normal 2-trip mode.

Fifth, `main` unpacked frames slowly and redrew your entire window on every tiny change. `goyshell` unpacks big frames on a background worker (`95511fd`). It unpacks tiny frames right away on the receive loop so there is no thread wait (`926e1c3`). Fast parallel math speeds up color unpacking (`4407bd3`). Your desktop window now paints into a native 32-bit image and redraws only separate changed boxes with zero flicker (`f451f61`, `d4a7578`). It also merges fast scroll wheel ticks and forgets closed windows right away so memory stays flat.

Sixth, `main` trusted app redraw reports blindly, even when most pixels stayed the same. Deleting one letter in `xterm` clears the whole rest of the line, so `main` flashed a long green bar across the row. Modern browsers like Firefox redraw their whole window on every tiny animation, so `main` sent a full 6 MB screen even for one small moving icon or clicked search box. Busy window events also tricked the capture loop into forcing a full-screen reset. `goyshell` now keeps a memory copy of the last frame for each window and checks raw pixels directly in shared memory (`d4a7578`). It trims every update tightly down to only the pixels that really changed and drops identical redraws completely. When a browser scrolls fast or plays video, `goyshell` switches to fast lossless compression and limits queued frames per window so clicks stay responsive.

## How we tested every benchmark

Every number in the table came from real runs of both `main` and `goyshell` on the same 4-core Linux PC.

The live test starts a real SSH server, a real remote XGshell server, and a real desktop XGshell window. A local network simulator sits in front of SSH to mimic real connections. Local is 0 ms ping. Home internet is 20 ms ping. Cross-country is 100 ms ping. Overseas is 200 ms ping. Mobile is 400 ms ping. Slow mobile adds a 10 Mbps speed cap. Lossy Wi-Fi adds 100 ms ping, uneven delay, and 2% dropped packets. One-way dropout blocks traffic in one direction to test recovery.

To measure click-to-screen lag with no clock drift, the test app paints on a fixed beat. A watcher on the same PC checks the real desktop window using the exact same clock. Both sides share one clock, so clock mismatch cannot fake results. If XGshell slows down and misses beats, the test adds those missed beats right into the lag scores. Freezes cannot hide.

The other rows each stress one real-world case. The browser full-repaint test redraws an entire 1080p window while changing only one 24x24 icon and checks exact bytes sent. The two-corner test draws two small 100x100 boxes on opposite corners of a 1080p window and counts real SSH bytes. The 4K test (`3840x2160`) and odd-size tests (`137x91`, `3x2`) read the final image back from the desktop window and check every single pixel byte. Even one wrong pixel fails the test. The 1,500-update soak test reads real Linux memory use to verify zero leak over time. The 5-session test runs five live windows at once over one shared 100 ms link.

For safety, we ran 50,000 broken network messages, 15 memory-bomb files, 6 transfer limit tricks, 32 SSH and launch path tricks, 4 local folder and memory-cap tricks, and 2.1 million random fuzz runs under strict memory checkers. We also tested 50 popups churning at once, stuck-key checks, one-way dropouts, and sudden forced kills to prove zero leftover processes or files. Full security details live in [docs/security/SECURITY-REPORT.md](security/SECURITY-REPORT.md).

## Commit-by-commit log

Every speed commit had to gain at least 5% in back-to-back runs. Three extra tries gave under 1% gain or made images bigger, so we undid all three right away.

| # | Commit | What changed | Result |
| --- | --- | --- | --- |
| 1 | `95511fd` | Removed sleep loops, added multi-box capture, stronger compression, background unpack, memory reuse, and server-only build | Local lag 137.1 ms to ~4.2 ms |
| 2 | `0e3897b` | Added the 24 speed, security, and crash tests plus 24 active slots and a 4 MiB send window | 400 ms slowest lag 1,482 ms to 807 ms (-45%) |
| 3 | `6552495` | Added one-trip fast push for small edits (`<= 64 KiB`), 64 KiB pieces, and grouped screen wakeups | 400 ms lag 807 ms to 404.4 ms (-50%), peak RAM -13% |
| 4 | `702acaf` | Added fast parallel pixel packing, cached color layouts, reused compressor state, and early noise skip | 4K compress -40%, small compress -44%, capture -17% |
| 5 | `f451f61` | Repainted only changed window boxes, grouped scroll bursts, forgot closed windows, and fixed scroll math bug | Local lag -13%, draw -28%, zero soak memory leak |
| 6 | `ca803bb` | Added smart color-step filter for smooth screens, fast 32-bit unpack, and bigger 64 KiB SSH reads | Smooth 1080p images -40% smaller, 4K unpack -48% |
| 7 | `926e1c3` | Cut display checks from 10 to 4, sent ready frames right away, and unpacked tiny edits without a thread hop | Small capture -52%, local lag -7% |
| 8 | `4407bd3` | Added fast 24-bit color unpack, safe broken-pipe handling in the desktop app, and fixed pointer rounding | 24-bit small unpack -51%, clean shutdown |
| 9 | `8006120` | Combined small screen edits and control messages into one single write call | Local slowest 1% lag dropped 15% |
| 10 | `036fc7e` | Skipped zeroing big 6 to 33 MB buffers before overwriting them and packed 8 pixels per step | Full 1080p capture dropped 24% |
| 11 | `d579b71` | Blocked `..` and hidden control bytes in app paths and clamped huge popup positions | Fixed launch path and popup math bugs |
| 12 | `9569ceb` | Locked SSH config overrides on launch, added empty cursor guard, and fixed overlapping box loop | Fixed SSH race, null cursor crash, and overlap bug |
| 13 | `fdc9536` | Rewrote README and added branch, security, and live stats guides | Clear docs and audit reports |
| 14 | `c72a10f` | Rewrote walkthrough and security reports in plain everyday English | Easy to read for non-technical readers |
| 15 | `d4a7578` | Added exact pixel diffing, busy-poll fix, fast-motion codec switch, queue cap, and native 32-bit desktop canvas | Browser full repaint -99.97% bytes, local lag 2.2 ms |

## Full benchmark table

Same 4-core Linux machine, back-to-back runs.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local network (0 ms) typical / slowest 1% | 137.1 / 186.8 ms | **2.2 / 4.5 ms** | **62x faster**, 85% less data |
| Home internet (20 ms) typical / slowest 1% | 181.9 / 235.3 ms | **23.2 / 24.1 ms** | **7.8x faster**, 80% less data |
| Cross-country (100 ms) typical / slowest 1% | 439.5 / 541.5 ms | **103.2 / 105.8 ms** | **4.3x faster**, 58% less data |
| Overseas (200 ms) typical / slowest 1% | 738.3 / 919.8 ms | **203.7 / 205.3 ms** | **3.6x faster**, 44% less data |
| Mobile hotspot (400 ms) typical / slowest 1% | 1,339.5 / 1,656.2 ms | **403.3 / 405.9 ms** | **3.3x faster**, 30% less data |
| Slow mobile (400 ms, 10 Mbps) typical / slowest 1% | 1,336.9 / 1,654.4 ms | **403.2 / 405.9 ms** | **3.3x faster** |
| Lossy Wi-Fi (100 ms, 2% loss) typical / slowest 1% | 484.5 / 612.4 ms | **137.6 / 178.9 ms** | **3.5x faster**, 61% less data |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** |
| Two small 1080p corners (data sent) | 107.7 KiB | **15.6 KiB** | **85.5% less data** |
| Client work per small edit (accept / unpack / draw) | 4.79 / 3.40 / 2.53 ms | **0.002 / 0.057 / 0.056 ms** | **45x to 2,395x faster** |
| Smooth 1080p lossless image size | 1,084 KiB | **203 KiB** | **81% smaller** |
| 1,500-update soak memory | 131.8 MiB peak | **0.000 KiB/update** | No leak (129.8 MiB peak) |
| Odd-size windows (`137x91`, `3x2`) and 4K exact | **FAIL** | **PASS** (0 wrong pixels) | Fixed |
| All 25 speed, security, and stress tests | 17 / 24 | **25 / 25 PASS** | All pass |

## Run it yourself

Build `goyshell` outside the repo and run the speed tests on your Linux PC.

```sh
cmake -S . -B ../build-goyshell -DCMAKE_BUILD_TYPE=Release -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-goyshell -j
../build-goyshell/xgshell-bench-micro
../build-goyshell/xgshell-bench-e2e --client-bin ../build-goyshell/xgshell --server-bin ../build-goyshell/xgshell-server --out-dir ../bench-goyshell --revision goyshell
```

Run the memory-checked tests and security attack suite with these four lines.

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
../build-asan/xgshell-bench-security
```

Run `xgshell-bench-e2e` on a build of `main` into `../bench-main`, then compare both result files.

```sh
../build-goyshell/xgshell-bench-compare --baseline ../bench-main/e2e.json --candidate ../bench-goyshell/e2e.json --out ../bench-compare.md
```
