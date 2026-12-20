# How I got `goyshell` 65x faster than `main`

> My full speed walkthrough (`constantines`) for `GenTheFrog`, from `95511fd` through `f3b1fb4`.

I cut local screen lag from 137.1 ms down to 2.1 ms (65x faster). A full 1080p browser redraw with one tiny moving icon dropped from 6,075 KiB down to 1.7 KiB (99.97% less data). Every pixel stays exact with zero blur, and all 40 original format tests still pass.

```text
Your click -> Your PC sends input -> SSH -> Remote app draws
  -> Remote PC reads changed pixels -> Shrinks them -> Sends over SSH
  -> Your PC unpacks pixels -> Draws only changed spots -> Your screen
```

## What `main` did vs what I changed

Follow one mouse click across that path. Every speedup came from cutting wasted waiting and wasted work.

First, `main` wasted over 100 ms just sleeping. The server sat in a 20 ms timer before checking for new pixels, the screen reader slept 5 ms every loop, and the desktop app slept 2 ms on both loops. All those naps stacked on every click. I ripped out every sleep loop in `95511fd` so both sides wake up the instant new data arrives.

Second, `main` sent way too much of the screen. If two small corners changed on a 1080p window, `main` wrapped both corners into one giant box. It also trusted noisy app redraw reports blindly. Deleting one letter in `xterm` flashed a green bar across the row, and browsers sent full 6 MB frames for one tiny icon. I switched capture to track up to 64 separate boxes (`95511fd`). Then I added a memory copy of the last frame per window and scanned raw pixels in 8x8 blocks across 4 CPU cores (`abe7a14`, `f3b1fb4`). Now I drop identical redraws and send only pixels that changed.

Third, `main` redid heavy setup on every single frame. It created fresh shared memory every capture, ran 10 display checks per frame, and wiped 6 to 33 MB of RAM to zero right before writing over it. I reused one shared-memory space and cached window surfaces across frames (`95511fd`, `f3b1fb4`). I also cut display checks from 10 down to 4 (`926e1c3`) and skipped zero-wiping before writes (`036fc7e`).

Fourth, `main` used one single-core compressor that struggled on smooth colors. A smooth 1080p image stayed huge at 1,084 KiB. I added a stronger lossless compressor with a color-step filter (`ca803bb`) that shrinks smooth 1080p screens down to 203 KiB. When an image is pure random noise, I bail out after two small blocks (`702acaf`). For big 1080p and 4K frames, I now split blocks across up to 4 CPU cores (`f3b1fb4`).

Fifth, `main` choked on slow internet links. It allowed only 1 active update at a time and needed 2 full round trips for every tiny edit. On a 400 ms mobile link, 2 trips plus waiting stacked up to 1,339.5 ms. I raised active slots to 24 with a 4 MiB window (`0e3897b`), added a 1-trip fast path for small edits up to 64 KiB (`6552495`), and packed each small edit into one write (`8006120`). Mobile lag dropped to 403.2 ms, and older `main` builds fall back cleanly to 2 trips.

Sixth, `main` unpacked frames slowly and redrew the entire window on every tiny change. I moved big frame unpacking off the display loop (`95511fd`) and unpacked tiny edits right away with no thread wait (`926e1c3`). I switched the desktop canvas to native 32-bit images, kept text sharp at 1x and 2x sizes, merged fast scroll bursts, and deleted closed windows right away so RAM stays flat (`f451f61`, `4407bd3`, `abe7a14`, `f3b1fb4`).

## Full benchmark table

I ran `main` and `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local network (0 ms) typical / slowest 1% | 137.1 / 186.8 ms | **2.1 / 3.7 ms** | **65x faster**, 85% less data |
| Home internet (20 ms) typical / slowest 1% | 181.9 / 235.3 ms | **23.2 / 25.7 ms** | **7.8x faster**, 80% less data |
| Cross-country (100 ms) typical / slowest 1% | 439.5 / 541.5 ms | **103.0 / 105.9 ms** | **4.3x faster**, 58% less data |
| Overseas (200 ms) typical / slowest 1% | 738.3 / 919.8 ms | **203.6 / 205.0 ms** | **3.6x faster**, 44% less data |
| Mobile hotspot (400 ms) typical / slowest 1% | 1,339.5 / 1,656.2 ms | **403.2 / 405.6 ms** | **3.3x faster**, 30% less data |
| Slow mobile (400 ms, 10 Mbps) typical / slowest 1% | 1,336.9 / 1,654.4 ms | **403.1 / 404.7 ms** | **3.3x faster** |
| Lossy Wi-Fi (100 ms, 2% loss) typical / slowest 1% | 484.5 / 612.4 ms | **139.0 / 179.2 ms** | **3.5x faster**, 61% less data |
| Browser full repaint (1080p, 24x24 icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** (4.3 ms) |
| Terminal row clear with 12 px cursor gap | 84.4 KiB | **0.75 KiB** | **99.1% less data** (0.11 ms) |
| Pure 1080p full-screen pixel scan | Not checked | **0.98 ms** | Under 1 ms on 4 cores |
| Two small 1080p corners (data sent) | 107.7 KiB | **15.6 KiB** | **85.5% less data** |
| Client work per edit (accept / unpack / draw) | 4.79 / 3.40 / 2.53 ms | **0.007 / 0.059 / 0.064 ms** | **40x to 684x faster** |
| Smooth 1080p lossless size and decode | 1,084 KiB / 3.85 ms | **203 KiB / 1.19 ms** | **81% smaller**, 3.2x faster |
| 4K lossless compress (`3840x2160`) | 5.25 ms | **2.39 ms** | **2.2x faster** on 4 cores |
| 1,500-update soak memory | 131.8 MiB peak | **0.000 KiB/update** | No leak (130.9 MiB peak) |
| Odd-size windows (`137x91`, `3x2`) and 4K exact | **FAIL** | **PASS** (0 wrong pixels) | Fixed |
| All 29 speed, security, and stress tests | 17 / 24 | **29 / 29 PASS** | All pass |

## How I tested every row

Every test starts a real SSH server, a real `xgshell-server`, and a real desktop `xgshell` window on the same 4-core Linux PC.

For network lag, I put a local simulator in front of SSH to add real ping, speed caps, jitter, and packet loss. The test app paints on a steady beat while a watcher on the same PC checks the desktop window on one shared clock. If XGshell lags and misses a beat, I add that missed beat right into the score so freezes cannot hide.

For browser and terminal accuracy, I repaint a full 1080p window across 90 frames while changing only one 24x24 icon or repeating identical idle frames. I also clear an entire 1800x16 terminal row while changing one letter and a cursor 12 pixels away to prove zero green bar stretch.

For pixel accuracy and stability, I read every final pixel back from the desktop window on 4K (`3840x2160`) and odd-size (`137x91`, `3x2`) frames. Even one wrong pixel fails the run. I also run a 1,500-update memory soak and five live sessions over one shared 100 ms link.

For safety, I throw 50,000 broken network messages, 15 memory bombs, 32 SSH and launch tricks, 2.1M+ fuzz runs, 50 churning popups, stuck-key checks, one-way dropouts, and forced kills at XGshell. Full security details live in my [security audit](security/SECURITY-REPORT.md).

## Commit-by-commit log

Every speed commit had to gain at least 5% in back-to-back runs. Six extra ideas I tried gave under 3% gain or made images larger, so I threw all six away right after measuring them.

<details>
<summary>Show all 17 engineering commits (`95511fd` to `f3b1fb4`)</summary>

| # | Commit | What I changed | Result |
| --- | --- | --- | --- |
| 1 | `95511fd` | Removed sleep loops, added multi-box capture, stronger compression, background unpack, memory reuse, and server-only build | Local lag 137.1 ms to ~4.2 ms |
| 2 | `0e3897b` | Added 24 speed, security, and crash tests plus 24 active slots and a 4 MiB send window | 400 ms slowest lag 1,482 ms to 807 ms (-45%) |
| 3 | `6552495` | Added one-trip fast push for small edits (`<= 64 KiB`), 64 KiB pieces, and grouped wakeups | 400 ms lag 807 ms to 404.4 ms (-50%), RAM -13% |
| 4 | `702acaf` | Added fast pixel packing, cached color layouts, reused compressor state, and early noise skip | 4K compress -40%, small compress -44%, capture -17% |
| 5 | `f451f61` | Repainted only changed boxes, grouped scroll bursts, forgot closed windows, and fixed scroll math | Local lag -13%, draw -28%, zero memory leak |
| 6 | `ca803bb` | Added smart color-step filter for smooth screens, fast 32-bit unpack, and 64 KiB SSH reads | Smooth 1080p -40% smaller, 4K unpack -48% |
| 7 | `926e1c3` | Cut display checks from 10 to 4, sent ready frames right away, and unpacked tiny edits inline | Small capture -52%, local lag -7% |
| 8 | `4407bd3` | Added fast 24-bit color unpack, safe broken-pipe handling, and fixed pointer rounding | 24-bit small unpack -51%, clean shutdown |
| 9 | `8006120` | Combined small screen edits and control messages into one single write call | Local slowest 1% lag dropped 15% |
| 10 | `036fc7e` | Skipped zeroing 6 to 33 MB buffers before writes and packed 8 pixels per step | Full 1080p capture dropped 24% |
| 11 | `d579b71` | Blocked `..` and hidden bytes in app paths and clamped extreme popup positions | Fixed launch path and popup math bugs |
| 12 | `9569ceb` | Locked SSH rules on launch, added empty cursor guard, and fixed overlapping box loop | Fixed SSH race, cursor crash, and overlap bug |
| 13 | `fdc9536` | Updated README and added branch, security, and live stats guides | Full docs suite |
| 14 | `0b378c4` | Added commit-by-commit speed walkthrough and security audit | Full speed and bug history |
| 15 | `abe7a14` | Added exact pixel diffing, busy-poll fix, fast-motion switch, queue cap, and native 32-bit canvas | Browser repaint -99.97% bytes, local lag 2.2 ms |
| 16 | `777cdd8` | Updated README and walkthrough with pixel-diff results | Docs matched live runs |
| 17 | `f3b1fb4` | Added 8x8 4-core pixel diff, cached surfaces, 4-core compression, crisp 1x/2x scaling, and 4 torture gates | Sparse capture -33%, 1080p decode 3.2x faster, 2.1 ms lag |

</details>

## Run it yourself

Build the Release speed suite outside this folder and run both speed binaries.

```sh
cmake -S . -B ../build-goyshell -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-goyshell -j
../build-goyshell/xgshell-bench-micro
../build-goyshell/xgshell-bench-e2e --client-bin ../build-goyshell/xgshell --server-bin ../build-goyshell/xgshell-server --out-dir ../bench-goyshell --revision goyshell
```

Run memory-checked unit tests and the security attack suite.

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
../build-asan/xgshell-bench-security
```

Compare a `main` run against `goyshell` side by side.

```sh
../build-goyshell/xgshell-bench-compare --baseline ../bench-main/e2e.json --candidate ../bench-goyshell/e2e.json --out ../bench-compare.md
```

Other docs are [README.md](../README.md), my [branch report](GOYSHELL-REPORT.md), my [security audit](security/SECURITY-REPORT.md), and my [live stats guide](performance.md).
