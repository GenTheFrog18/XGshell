# Session monitor verification, 27 December 2026

Baseline `c917a359f6a72945dae2282b2109a4809e6afaa0` on `goyshell`. The supplement changes
client reporting, presentation and private IPC. The SSH protocol and server stay unchanged.

## Build and test environment

Debian 13 x86-64 containers, GCC 14.2, CMake 3.31.6, Ninja, Qt 6.8.2, C++23, strict warnings.
The desktop fixture used a non-root account, Openbox and Xvfb at 1280×720. Application launches
used loopback OpenSSH inside the container. No host sound configuration or traffic shaping.

Reproduce from the repository root with private build directories. Use a session bus for the Qt
tests. The desktop fixture and SSH server are only needed for interactive workload checks.

```sh
cmake -S . -B "$HOME/debug" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_PRIVATE_DISPLAY_TESTS=ON
cmake -S . -B "$HOME/asan" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_PRIVATE_DISPLAY_TESTS=ON -DXGSHELL_SANITIZERS=ON
cmake -S . -B "$HOME/release" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DXGSHELL_SERVER=OFF
cmake -S . -B "$HOME/server" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DXGSHELL_CLIENT=OFF
for build in debug asan release server
do
    cmake --build "$HOME/$build" -j2
done
dbus-run-session -- ctest --test-dir "$HOME/debug" --output-on-failure
dbus-run-session -- ctest --test-dir "$HOME/asan" --output-on-failure
```

The separate original build passed 25 of 27 tests under the group-writable workspace.
Both runtime path tests passed on rerun from a private directory. For the modified Debug build,
the generated CTest manifest ran from a private home directory against the workspace binaries.
All 27 Debug and all 27 ASan/UBSan tests passed. Without a session bus the native Qt sanitizer
test reported 344 leaked bytes in Qt Core and QGenericUnixServices. The full private-bus run
passed with leak detection enabled and no extra suppressions. The existing Mesa suppressions remain.

## Acceptance observations

| ID | Observed result |
| --- | --- |
| MON01 | Headless terminal snapshot and live JSONL worked. Invalid CLI options and IDs are covered by CTest. No-display GUI invocation exited 1 with a terminal alternative. |
| MON02 | Verified session selection and manual switching between live workers. A stopped Firefox session changed to stale and cleared the table. Symlinks and overly broad socket modes were excluded. |
| MON03 | Unit fixtures covered unequal intervals, expansion, missing data, regression, nearest-rank percentiles, ring loss and a million timing observations. |
| MON04 | Switched sessions, paused and resumed plots, exported while observing Inkscape and Firefox. Checked 114 unique CSV headers, per-codec byte totals, overlay transitions and recomputed receive rates. Reset and 300-row retention have automated coverage. |
| MON05 | Native tests cover existing windows, newly created popup, rapid changes, resize, paint restoration and retirement. Checked launch-on state and repeated acknowledged changes in a GPU-requested Xvfb session. Physical GPU performance remains unverified. Idle Xclock stayed at 1 full and 0 region objects, 3499 received and 403 sent bytes across enabling the overlay. |
| MON06 | Two observers followed the same worker's checkbox. Also exercised concurrent sessions, wrong IDs, malformed booleans, trailing payload, peer UID checks and read-only polling against the original worker. No cross-account deployment test. |
| MON07 | A deliberately silent private socket allowed the GUI to close in 0.80 s. An unwritable export under /proc showed permission denied. Worker loss and observer-only shutdown were exercised. |
| MON08 | Release client started on Debian 13 and Debian 12 with Qt 6.4.2. Both produced PIE executables. Server-only Release linked without Qt. Mint and CachyOS machines were unavailable. |
| MON09 | Local matched trials below. No extrapolation to other hardware or traffic. |
| MON10 | Drew four rectangles in Inkscape 1.4 and monitored a local color-changing page in Firefox ESR 153.9. The Firefox workload is a dense-change stress fixture. Sublime Text, Feishin, live audio and physical cross-host testing remain outstanding. |

## Matched observations

The accompanying evidence contains the Xlib workload, measurement script and raw observations.
Build the fixture with `g++ -O2 motion.cpp -lX11 -o "$HOME/motion"`. Use an isolated test
account with one session, the installed Release server at /usr/libexec/xgshell-server,
a private SSH loopback and the default /tmp runtime fallback.

```sh
bin="$HOME/release/xgshell"
id=$("$bin" --detach --no-tray --sound=off --renderer=cpu --exec-path "$HOME/motion" 127.0.0.1 --)
python3 matched.py "$bin" "$id" > matched.csv
```

A 480×300 surface moved an 80×140 rectangle every 50 ms. Three repetitions rotated through
the four conditions. Each used 1.5 s warm-up and approximately 4 s of measurement. Both sides
of every trial used the same two local stats probes. Per-trial Qt commit means include only
new ring entries. The table shows median and observed range across trials. CPU is observer
process time as a percentage of one core, with approximately 0.25 percentage point resolution.
Zero can reflect tick quantization. RSS is the observer's end-of-trial resident set.

| Monitor | Damage | Protocol B/s | Accepted objects/s | Qt commit mean µs | Observer CPU % | RSS MiB |
| --- | --- | --- | --- | --- | --- | --- |
| Off | Off | 5550 (5496–5584) | 19.99 (19.80–20.00) | 25.9 (24.9–27.6) | — | — |
| Off | On | 5497 (5494–5552) | 19.80 (19.79–20.00) | 26.1 (22.1–26.3) | — | — |
| On | Off | 5553 (5527–5586) | 20.00 (19.79–20.01) | 27.0 (23.0–28.5) | 0.25 (0–0.25) | 35.94 (35.90–35.99) |
| On | On | 5496 (5495–5553) | 19.80 (19.79–20.00) | 23.1 (21.9–25.3) | 0 (0–0.25) | 36.17 (36.02–36.28) |

Update rates stayed near the source cadence. These short trials cannot resolve small changes
or measure physical display latency. The [metric dictionary](performance.md) lists unavailable
server and audio metrics. No optimization policy changed based on these trials.
