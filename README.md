# XGshell

> I maintain `goyshell` (`constantines`) as my experimental branch with `GenTheFrog`. Everything here stays 100% compatible with `main`.

Run any Linux desktop app from another PC over SSH like it sits on your own desk.

Normal `ssh -X` crawls on real internet. Remote desktop apps need open ports and extra logins. I built `goyshell` to send changed pixels and live sound over your normal SSH login.

- Video players (`mpv`, SDL2, OpenGL, and 32-bit transparent apps) render smoothly at 60 fps without stalling or flashing. Active video skips redundant pixel diffing and encodes straight from capture memory at crisp quality (`q=88`, 4:2:2 chroma) on 4 cores.
- App audio and microphone (`--mic`) run through a shared lock-free ring buffer with smooth clock-drift sync, a `-72 dBFS` quiet gate, 20 ms 192 kbps Opus playback, and a real-time clocked virtual mic with 10 ms pre-roll and soft peak limiting so loud claps and screams register cleanly.
- Shutting down is instant. `Ctrl+C` dropped from 28.4 seconds to 64 ms (445x faster), and closing the last window takes 0.58 seconds.
- Resize any window smoothly up to your monitor's native resolution without crushing it into a straight line. Desktop windows enforce a `160x120` floor, cap to your active display size, keep cursors normal size (`24 px`), honor app `WM_NORMAL_HINTS`, and stay stable on 60 Hz web bursts (`0x40.mon.im` in Firefox).
- Browser popups, extension boxes, menus, and hover tips open and click cleanly.
- Only changed pixels travel over SSH. Still areas send zero bytes, and `--damage-overlay` clears cleanly on both GPU and CPU.
- Color-coded terminal logs, clear error hints, calm tray menus, and a zero-overhead corner Debug HUD (`--hud` or `Ctrl+Alt+D`) make issues easy to spot.
- Native Wayland, GPU drawing, 4-core video mode, and 5-minute auto-reconnect keep working with older `main` builds.

```text
Your PC (xgshell)                      Remote PC (xgshell-server)

  App windows + sound  <--- pixels + audio --  Private remote display + audio
  Keys, mouse, mic     ---- input + mic ---->  Remote app
                       '----- one SSH ------'
```

## Speed and safety

I tested `main`, my prior `goyshell` commit (`196e6aa`), and this build back to back on the same 4-core Linux PC.

| Test | `main` | Latest `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local network (0 ms) p50 / p99 | 137.1 / 186.8 ms | **2.11 / 3.82 ms** | **65x faster** (-26% p99 vs `196e6aa`) |
| Home internet (20 ms ping) | 181.9 ms | **23.0 ms** | **7.9x faster**, 80% less data |
| Mobile hotspot (400 ms ping) | 1,339.5 ms | **403.2 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms | **137.0 ms** | **3.5x faster**, 61% less data |
| `Ctrl+C` stop (normal app) | 28.4 s (prior) | **63.9 ms** | **445x faster**, clean exit |
| `Ctrl+C` stop (hung app) | 33.4 s (prior) | **1.27 s** | **26.3x faster**, clean exit |
| App closes last window | 3.09 s (prior) | **0.58 s** | **5.3x faster** |
| Browser full repaint (1080p, tiny icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** (2.7 ms) |
| 1080p video diff and box plan | 1.04 ms (`196e6aa`) | **0.54 ms** | **48.5% faster** (1.94x) |
| Live 1080p region video (enc + dec) | 8.72 ms (`196e6aa`) | **2.60 ms** | **70.3% faster** (3.36x on 4 cores) |
| 4K lossless compress p99 | 5.25 ms | **2.11 ms** | **2.5x faster** (-22.4% vs `196e6aa`) |
| Live stereo app audio (10 ms frame) | Not built | **0.07 ms** | **89.5% less data** (201 B), zero noise |
| Memory use (1,500 updates) | 131.8 MiB | **0 KiB/update** | No leak (128.9 MiB peak) |
| All speed, crash, and safety gates | 17 / 24 | **All PASS** | Zero crashes, zero leaks |

Read my [full speed walkthrough](docs/BENCHMARK-WALKTHROUGH.md) for all benchmarks. Read my [security audit](docs/security/SECURITY-REPORT.md) for all security fixes.

## Install

You need Linux on both PCs and key-based SSH login. The client builds cleanly on Qt 6.2 and newer (Ubuntu 22.04+, Debian 12+, Arch, Fedora). The server needs zero Qt or OpenGL packages.

Install packages on your desktop PC (Debian or Ubuntu). Add `qt6-wayland` for Wayland and `libopus0` plus `libpulse0` for sound.

```sh
sudo apt install build-essential cmake qt6-base-dev qt6-qpa-plugins qt6-wayland liblz4-dev libzstd-dev libjpeg62-turbo-dev libopus0 libpulse0 openssh-client
```

Install packages on the remote server (Debian or Ubuntu). Add `libopus0` and `libpulse0` for app sound (no `pactl` helper needed).

```sh
sudo apt install build-essential cmake libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libxrender-dev libxext-dev libxtst-dev liblz4-dev libzstd-dev libjpeg62-turbo-dev libopus0 libpulse0 openssh-server xvfb openbox xauth
```

Build outside this folder using the built-in `CMakePresets.json` presets so git stays clean.

Build and install the server on the remote PC. This puts `xgshell-server` at `/usr/libexec/xgshell-server`.

```sh
cmake --preset server
cmake --build --preset server
sudo cmake --install ../build-server --prefix /usr
```

Build and install the client on your desktop PC.

```sh
cmake --preset client
cmake --build --preset client
sudo cmake --install ../build-client --prefix /usr
```

Or build both on one PC to test locally.

```sh
cmake --preset release
cmake --build --preset release
```

Old CMake flags like `-DXGSHELL_BUILD_SERVER=ON` and `-DXGSHELL_BUILD_CLIENT=OFF` still work as aliases.

## Use

Check key-based SSH login and the remote binary first.

```sh
ssh -o BatchMode=yes -o StrictHostKeyChecking=yes user@host 'test -x /usr/libexec/xgshell-server && command -v xterm'
```

Run your first remote app from your desktop terminal.

```sh
xgshell user@host -- xterm
```

Close the window to quit the app. Press `Ctrl+C` in the terminal to stop cleanly in under 100 ms. Add `-v` if startup fails and you need SSH logs.

| What you want | Command or option |
| --- | --- |
| Run an app | `xgshell DEST -- PROGRAM [ARG ...]` |
| Run an exact path | `xgshell --exec-path /usr/bin/xterm DEST -- [ARG ...]` |
| Pick resize mode | `--resize=auto` (default, resizes app) or `--resize=stretch` (alias `--scale`) |
| Pick audio mode | `--sound=opus` (default), `--sound=lossless`, `--sound=off` (alias `--audio`) |
| Turn on microphone | `--mic` (off by default for privacy) |
| Pick image mode | `--quality=auto` (default), `--quality=lossless`, `--quality=video` (alias `--video`) |
| Pick screen drawing | `--renderer=auto` (default), `--renderer=gpu`, `--renderer=cpu` |
| Change reconnect wait | `--reconnect=300` (default) or `--reconnect=off` (aliases `--reconnect-timeout`, `--no-reconnect`) |
| Show live corner HUD | `--hud` or press `Ctrl+Alt+D` anytime |
| Show green update boxes | `--damage-overlay` (alias `--show-damage`) |
| Show SSH debug logs | `-v` or `--verbose` (alias `--debug`) |
| Turn off terminal colors | `--no-color` (also honors `NO_COLOR`) |
| Hide system tray icon | `--no-tray` |
| Run in background | `xgshell --detach DEST -- PROGRAM [ARG ...]` |
| Open the Qt session monitor | `xgshell stats` |
| Check status or live stats | `xgshell status SESSION_ID` or `xgshell stats SESSION_ID` |
| Re-open a session | `xgshell attach SESSION_ID` |
| Window menu or full redraw | `Ctrl+Alt+M` or `Ctrl+Shift+F5` |

If no window opens, run `xgshell` in your desktop terminal. If SSH fails, check the hint printed under the error, or run `ssh -G DEST` and turn off forwarding or proxies. If a window freezes, press `Ctrl+Shift+F5` or click Refresh screen in the tray.

## Measure a session

Run `xgshell stats` on the client. Select a running session or paste its ID and press Return.
Use **Show damage** to highlight committed rectangles for 200 ms. The setting applies only to
the selected session and stays in effect after you close the monitor. Older workers support
read-only statistics.

Use **Start / Reset measurement** to begin a new observation. **Pause plots** keeps collecting
samples. **Export CSV** saves up to the last 300 samples, including the overlay state.
For headless use, replace `SESSION_ID` with the 32 lowercase hex digits printed by the launcher.

```sh
xgshell stats SESSION_ID
xgshell stats SESSION_ID --once
xgshell stats SESSION_ID --jsonl > session.jsonl
```

See the [measurement dictionary](docs/performance.md) for units, missing values and limitations.

## Code layout

The codebase uses a flat domain layout with zero numbered folders (`include/xgshell/` and `src/`).

| Folder | Role |
| --- | --- |
| `common/` | Process management (`pidfd`), shared `WorkPool`, memory quotas, POSIX helpers, terminal colors |
| `protocol/` | Wire v1 parser, credit ledger, LZ4/Zstd block codecs, SIMD JPEG codec |
| `transport/` | Hardened OpenSSH launcher and session state machine |
| `audio/` | Async `libpulse` capture/playback and Opus/lossless codecs |
| `server/` | Private Xvfb/Openbox supervisor, damage planner, SIMD pixel diff, capture |
| `client/` | Qt6 windows, OpenGL PBO canvas, tray menu, live Debug HUD, local IPC |

<details>
<summary>Run tests and benchmarks</summary>

Run memory-checked tests and security attacks.

```sh
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
../build-asan/xgshell-bench-security
```

Run the micro and end-to-end speed suite.

```sh
cmake --preset bench
cmake --build --preset bench
../build-bench/xgshell-bench-micro
../build-bench/xgshell-bench-e2e --client-bin ../build-bench/xgshell --server-bin ../build-bench/xgshell-server
```

</details>

## Docs

| Guide | What is inside |
| --- | --- |
| [Branch report](docs/GOYSHELL-REPORT.md) | What I built on `goyshell`, shutdown postmortem, and next steps |
| [Speed walkthrough](docs/BENCHMARK-WALKTHROUGH.md) | How I got 65x speed, 445x faster shutdown, and all 32 gates |
| [Security audit](docs/security/SECURITY-REPORT.md) | Threat map, 12 bugs and gaps I fixed, and attack test results |
| [Live stats](docs/performance.md) | Session monitor, CSV export, timing windows and metric definitions |
| [Security policy](SECURITY.md) | How to report a security bug to `GenTheFrog` or me privately |

<details>
<summary>Engineering, UX, and security standards I used</summary>

- [ISO C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines), [SEI CERT C++](https://wiki.sei.cmu.edu/confluence/display/cplusplus), and [Pitchfork Layout](https://api.csswg.org/bikeshed/?force=1&url=https://raw.githubusercontent.com/vector-of-bool/pitchfork/develop/data/spec.bs)
- [OpenSSF Compiler Hardening Guide](https://best.openssf.org/Compiler-Hardening-Guides/Compiler-Options-Hardening-Guide-for-C-and-C++.html) and [NASA/JPL Power of 10](https://en.wikipedia.org/wiki/The_Power_of_10:_Rules_for_Developing_Safety-Critical_Code)
- [Apple Human Interface Guidelines](https://developer.apple.com/design/human-interface-guidelines/), [CLI Guidelines (`clig.dev`)](https://clig.dev/), and [NO_COLOR](https://no-color.org/)
- [Google Engineering Practices](https://google.github.io/eng-practices/) and [RFC 6716 Opus](https://datatracker.ietf.org/doc/html/rfc6716)
- [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document), [MITRE CWE Top 25](https://cwe.mitre.org/top25/), [OWASP ASVS v5.0](https://owasp.org/www-project-application-security-verification-standard/), [OWASP Threat Modeling](https://owasp.org/www-community/Threat_Modeling), and [NIST SP 800-218](https://csrc.nist.gov/pubs/sp/800/218/final)

</details>
