# XGshell

> I maintain `goyshell` (`constantines`) as my experimental branch with `GenTheFrog`. Everything here still works with `main`.

Run any Linux desktop app from another PC over SSH like it sits on your own desk.

Normal `ssh -X` crawls on real internet. Remote desktop apps need open ports and extra logins. I built `goyshell` to send changed pixels and live sound over your normal SSH login.

- Resize any window and the remote app adjusts smoothly. High-DPI text stays crisp, and zoom mode fits any screen.
- Browser popups, extension boxes, menus, and hover tips open and click cleanly.
- Only changed pixels travel over SSH. Still areas send zero bytes.
- App audio works out of the box with Opus sound, lossless mode, and opt-in mic support.
- Fast video mode and GPU drawing speed up motion. VMs fall back to fast CPU drawing.
- Native Wayland, a tray icon, and auto-reconnect keep working with older `main` builds.

```text
Your PC (xgshell)                      Remote PC (xgshell-server)

  App windows + sound  <--- pixels + audio --  Private remote display + audio
  Keys, mouse, mic     ---- input + mic ---->  Remote app
                       '----- one SSH ------'
```

## Speed and safety

I ran `main` and `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local network (0 ms ping) | 137.1 ms | **2.1 ms** | **65x faster**, 85% less data |
| Home internet (20 ms ping) | 181.9 ms | **23.1 ms** | **7.9x faster**, 80% less data |
| Mobile hotspot (400 ms ping) | 1,339.5 ms | **403.1 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 484.5 ms | **136.2 ms** | **3.6x faster**, 61% less data |
| Browser full repaint (1080p, tiny icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** (2.7 ms) |
| Live 1080p fast-motion video encode | Not built | **1.4 ms** | **98.4% less data** (95 KiB) |
| Live stereo app audio (10 ms frame) | Not built | **0.07 ms** | **89.5% less data** (201 B) |
| Memory use (1,500 updates) | 131.8 MiB | **0 KiB/update** | No leak (126.4 MiB peak) |
| All 32 speed, crash, and safety tests | 17 / 24 | **32 / 32** | All pass |

Read my [full speed walkthrough](docs/BENCHMARK-WALKTHROUGH.md) for all benchmarks. Read my [security audit](docs/security/SECURITY-REPORT.md) for all 9 fixes.

## Install

You need Linux on both PCs and key-based SSH login. The client builds cleanly on strict Qt6 distros. The server needs zero Qt or OpenGL packages.

Install packages on your desktop PC (Debian or Ubuntu). Add `qt6-wayland` for Wayland and `libopus0` plus `libpulse0` for sound.

```sh
sudo apt install build-essential cmake qt6-base-dev qt6-qpa-plugins qt6-wayland liblz4-dev libzstd-dev libjpeg62-turbo-dev libopus0 libpulse0 openssh-client
```

Install packages on the remote server (Debian or Ubuntu). Add `libopus0`, `libpulse0`, and `pulseaudio-utils` for app sound.

```sh
sudo apt install build-essential cmake libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libxrender-dev libxext-dev libxtst-dev liblz4-dev libzstd-dev libjpeg62-turbo-dev libopus0 libpulse0 pulseaudio-utils openssh-server xvfb openbox xauth
```

Build outside this folder so git stays clean.

Build and install the server on the remote PC. This puts `xgshell-server` at `/usr/libexec/xgshell-server`.

```sh
cmake -S . -B ../build-server -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DXGSHELL_BUILD_CLIENT=OFF -DXGSHELL_BUILD_SERVER=ON
cmake --build ../build-server -j
sudo cmake --install ../build-server --prefix /usr
```

Build and install the client on your desktop PC.

```sh
cmake -S . -B ../build-client -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DXGSHELL_BUILD_CLIENT=ON -DXGSHELL_BUILD_SERVER=OFF
cmake --build ../build-client -j
sudo cmake --install ../build-client --prefix /usr
```

Or build both on one PC to test locally.

```sh
cmake -S . -B ../build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build ../build -j
```

## Use

Check key-based SSH login and the remote binary first.

```sh
ssh -o BatchMode=yes -o StrictHostKeyChecking=yes user@host 'test -x /usr/libexec/xgshell-server && command -v xterm'
```

Run your first remote app from your desktop terminal.

```sh
xgshell user@host -- xterm
```

Close the window to quit the app. Press `Ctrl+C` in the terminal to stop and clean up. Add `--debug` if startup fails and you need SSH logs.

| What you want | Command or option |
| --- | --- |
| Run an app | `xgshell DEST -- PROGRAM [ARG ...]` |
| Run an exact path | `xgshell --exec-path /usr/bin/xterm DEST -- [ARG ...]` |
| Pick resize mode | `--scale=auto` (default, resizes app) or `--scale=stretch` |
| Pick audio mode | `--audio=opus` (default), `--audio=lossless`, `--audio=off` |
| Turn on microphone | `--mic` (off by default for privacy) |
| Pick image mode | `--quality=auto` (default), `--quality=lossless`, `--video` |
| Pick screen drawing | `--renderer=auto` (default), `--renderer=gpu`, `--renderer=cpu` |
| Change reconnect wait | `--reconnect-timeout 300` (default) or `--no-reconnect` |
| Hide system tray icon | `--no-tray` |
| Run in background | `xgshell --detach DEST -- PROGRAM [ARG ...]` |
| Check status or live stats | `xgshell status SESSION_ID` or `xgshell stats SESSION_ID` |
| Re-open a session | `xgshell attach SESSION_ID` |
| Window menu or full redraw | `Ctrl+Alt+M` or `Ctrl+Shift+F5` |

If no window opens, run `xgshell` in your desktop terminal. If SSH fails, run `ssh -G DEST` and turn off forwarding or proxies. If a window freezes, press `Ctrl+Shift+F5` or click Refresh in the tray.

<details>
<summary>Run tests and benchmarks</summary>

Run memory-checked tests and security attacks.

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
../build-asan/xgshell-bench-security
```

Run the micro and end-to-end speed suite.

```sh
cmake -S . -B ../build-bench -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-bench -j
../build-bench/xgshell-bench-micro
../build-bench/xgshell-bench-e2e --client-bin ../build-bench/xgshell --server-bin ../build-bench/xgshell-server
```

</details>

## Docs

| Guide | What is inside |
| --- | --- |
| [Branch report](docs/GOYSHELL-REPORT.md) | What I built on `goyshell`, spec checks, and next steps |
| [Speed walkthrough](docs/BENCHMARK-WALKTHROUGH.md) | How I got 65x speed, tuning rounds, and all 32 gates |
| [Security audit](docs/security/SECURITY-REPORT.md) | Threat map, 9 bugs I fixed, and attack test results |
| [Live stats](docs/performance.md) | How I read `xgshell stats` to spot lag or packet loss |
| [Security policy](SECURITY.md) | How to report a security bug to `GenTheFrog` or me privately |

<details>
<summary>Engineering and security standards I used</summary>

- [ISO C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines) and [SEI CERT C++](https://wiki.sei.cmu.edu/confluence/display/cplusplus)
- [OpenSSF Compiler Hardening Guide](https://best.openssf.org/Compiler-Hardening-Guides/Compiler-Options-Hardening-Guide-for-C-and-C++.html) and [NASA/JPL Power of 10](https://en.wikipedia.org/wiki/The_Power_of_10:_Rules_for_Developing_Safety-Critical_Code)
- [Google Engineering Practices](https://google.github.io/eng-practices/) and [RFC 6716 Opus](https://datatracker.ietf.org/doc/html/rfc6716)
- [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document), [MITRE CWE Top 25](https://cwe.mitre.org/top25/), [OWASP ASVS v5.0](https://owasp.org/www-project-application-security-verification-standard/), [OWASP Threat Modeling](https://owasp.org/www-community/Threat_Modeling), and [NIST SP 800-218](https://csrc.nist.gov/pubs/sp/800/218/final)

</details>
