# XGshell

> I maintain `goyshell` (`constantines`) as my experimental branch with `GenTheFrog`. Everything here still works with `main`.

Run any Linux desktop app from another PC over SSH like it is sitting on your own desk.

Normal `ssh -X` crawls on real internet. Remote desktop apps need open ports and extra logins. I built `goyshell` to send only the exact pixels that change over your normal SSH login.

- Exact pixel checks stop browser redraw lag and green terminal bars.
- Text stays sharp at 1x and 2x screen sizes.
- Everything rides over key-based SSH with zero open ports and private displays.
- Older `main` servers and clients keep working with zero setup changes.

```text
Your PC (xgshell)                      Remote PC (xgshell-server)

  App windows      <--- pixels ------  Private remote display
  Keys and mouse   ---- input ------>  Remote app
                   '--- one SSH ---'
```

## Speed and safety

I ran `main` and `goyshell` back to back on the same 4-core Linux PC.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local network (0 ms ping) | 137 ms | **2.1 ms** | **65x faster**, 85% less data |
| Home internet (20 ms ping) | 182 ms | **23.2 ms** | **7.8x faster**, 80% less data |
| Mobile hotspot (400 ms ping) | 1,339 ms | **403 ms** | **3.3x faster**, 30% less data |
| Browser full repaint (1080p, tiny icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** |
| Memory use (1,500 updates) | 132 MiB | **0 KiB/update** | No leak |
| All 29 speed and safety tests | 17 / 24 | **29 / 29** | All pass |

Read my [full speed walkthrough](docs/BENCHMARK-WALKTHROUGH.md) for all 17 tests, or my [security audit](docs/security/SECURITY-REPORT.md) for all 9 fixes.

## Install

You need Linux on both PCs and working key-based SSH login. The remote server needs zero Qt packages.

Install packages on your desktop PC (Debian or Ubuntu).

```sh
sudo apt install build-essential cmake qt6-base-dev qt6-qpa-plugins liblz4-dev libzstd-dev openssh-client
```

Install packages on the remote server (Debian or Ubuntu).

```sh
sudo apt install build-essential cmake libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libxrender-dev libxext-dev libxtst-dev liblz4-dev libzstd-dev openssh-server xvfb openbox xauth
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

Close the window to quit the app. Press `Ctrl+C` in the terminal to stop the session and clean up. Add `--debug` if startup fails and you need SSH logs.

| What you want | Command or shortcut |
| --- | --- |
| Run an app | `xgshell DEST -- PROGRAM [ARG ...]` |
| Run an exact path | `xgshell --exec-path /usr/bin/xterm DEST -- [ARG ...]` |
| Run in background | `xgshell --detach DEST -- PROGRAM [ARG ...]` |
| Check session status | `xgshell status SESSION_ID` |
| Watch live stats | `xgshell stats SESSION_ID [--jsonl] [--once]` |
| Re-open a session | `xgshell attach SESSION_ID` |
| Highlight changed areas | `xgshell --show-damage DEST -- PROGRAM [ARG ...]` |
| Open window menu | `Ctrl+Alt+M` |
| Force full redraw | `Ctrl+Shift+F5` |

If a window does not show up, run `xgshell` inside your desktop terminal. If SSH blocks login, run `ssh -G DEST` and turn off forwarding, proxy, or custom commands for that host. If a window looks stuck, press `Ctrl+Shift+F5`.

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
| [Branch report](docs/GOYSHELL-REPORT.md) | What I changed on `goyshell`, spec checks, and next features |
| [Speed walkthrough](docs/BENCHMARK-WALKTHROUGH.md) | How I got 65x speed and how I tested all 17 benchmarks |
| [Security audit](docs/security/SECURITY-REPORT.md) | Threat map, 9 bugs I fixed, and attack test results |
| [Live stats](docs/performance.md) | How I read `xgshell stats` to spot lag or packet loss |
| [Security policy](SECURITY.md) | How to report a security bug to `GenTheFrog` or me privately |

<details>
<summary>Engineering and security standards I used</summary>

- [ISO C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines) and [SEI CERT C++](https://wiki.sei.cmu.edu/confluence/display/cplusplus)
- [OpenSSF Compiler Hardening Guide](https://best.openssf.org/Compiler-Hardening-Guides/Compiler-Options-Hardening-Guide-for-C-and-C++.html) and [NASA/JPL Power of 10](https://en.wikipedia.org/wiki/The_Power_of_10:_Rules_for_Developing_Safety-Critical_Code)
- [Google Engineering Practices](https://google.github.io/eng-practices/)
- [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document), [MITRE CWE Top 25](https://cwe.mitre.org/top25/), [OWASP ASVS v5.0](https://owasp.org/www-project-application-security-verification-standard/), [OWASP Threat Modeling](https://owasp.org/www-community/Threat_Modeling), and [NIST SP 800-218](https://csrc.nist.gov/pubs/sp/800/218/final)

</details>
