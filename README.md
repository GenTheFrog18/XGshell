# XGshell

> Experimental branch by `constantines` with `GenTheFrog`. Still works with `main`.

Run a Linux desktop app from another PC on your own screen over SSH.

Normal `ssh -X` lags on real internet. Remote desktop apps need open ports. XGshell only sends parts of the screen that change, keeps text sharp, and runs over your normal SSH login.

```text
Your PC (xgshell)                      Remote PC (xgshell-server)

  App windows      <--- pixels ------  Private remote display
  Keys and mouse   ---- input ------>  Remote app
                   '--- one SSH ---'
```

## Speed and safety

Same 4-core Linux machine, back-to-back runs.

| Test | `main` | `goyshell` | Gain |
| --- | ---: | ---: | --- |
| Local network (0 ms ping) | 137 ms | **2.2 ms** | **62x faster**, 85% less data |
| Home internet (20 ms ping) | 182 ms | **23.2 ms** | **7.8x faster**, 80% less data |
| Wi-Fi (100 ms ping) | 440 ms | **103 ms** | **4.3x faster**, 58% less data |
| Mobile hotspot (400 ms ping) | 1,339 ms | **403 ms** | **3.3x faster**, 30% less data |
| Lossy Wi-Fi (100 ms, 2% loss) | 485 ms | **138 ms** | **3.5x faster**, 61% less data |
| Browser full repaint (1080p, tiny icon) | 6,075 KiB | **1.7 KiB** | **99.97% less data** |
| Two small corner edits (1080p) | 108 KiB | **15.6 KiB** | **85% less data** |
| Memory growth (1,500 updates) | 132 MiB | **0 KiB/update** | No leak |
| All 25 speed and safety tests | 17 / 24 | **25 / 25** | All pass |

More details in the [branch report](docs/GOYSHELL-REPORT.md), [commit-by-commit speed walkthrough](docs/BENCHMARK-WALKTHROUGH.md), and [security audit](docs/security/SECURITY-REPORT.md).

## Install

You need Linux on both PCs and working SSH login. The remote server does not need Qt.

Install packages on Debian or Ubuntu. First line is for your desktop. Second line is for the remote server.

```sh
sudo apt install build-essential cmake qt6-base-dev qt6-qpa-plugins liblz4-dev libzstd-dev openssh-client
sudo apt install build-essential cmake libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libxrender-dev libxext-dev libxtst-dev liblz4-dev libzstd-dev openssh-server xvfb openbox xauth
```

Build outside this folder so git stays clean. Pick one of the three blocks below.

```sh
cmake -S . -B ../build -DCMAKE_BUILD_TYPE=Release
cmake --build ../build -j

cmake -S . -B ../build-server -DCMAKE_BUILD_TYPE=Release -DXGSHELL_BUILD_CLIENT=OFF -DXGSHELL_BUILD_SERVER=ON
cmake --build ../build-server -j
sudo cmake --install ../build-server --prefix /usr

cmake -S . -B ../build-client -DCMAKE_BUILD_TYPE=Release -DXGSHELL_BUILD_CLIENT=ON -DXGSHELL_BUILD_SERVER=OFF
cmake --build ../build-client -j
sudo cmake --install ../build-client --prefix /usr
```

The server install puts `xgshell-server` at `/usr/libexec/xgshell-server`.

## Use

Check key-based SSH login first, then run an app from your desktop terminal.

```sh
ssh -o BatchMode=yes -o StrictHostKeyChecking=yes user@host 'test -x /usr/libexec/xgshell-server && command -v xterm'
xgshell user@host -- xterm
```

Add `--debug` if startup fails and you want SSH logs. Close the window to quit the app. Press `Ctrl+C` in the terminal to stop everything and clean up.

| What you want | Command |
| --- | --- |
| Run app | `xgshell DEST -- PROGRAM [ARG ...]` |
| Run exact path | `xgshell --exec-path /usr/bin/xterm DEST -- [ARG ...]` |
| Run in background | `xgshell --detach DEST -- PROGRAM [ARG ...]` |
| Check status | `xgshell status SESSION_ID` |
| Watch live stats | `xgshell stats SESSION_ID [--jsonl] [--once]` |
| Re-open session | `xgshell attach SESSION_ID` |
| Show updated areas | `xgshell --show-damage DEST -- PROGRAM [ARG ...]` |
| Window menu | `Ctrl+Alt+M` |
| Force full redraw | `Ctrl+Shift+F5` |

Run tests and benchmarks outside this folder.

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
../build-asan/xgshell-bench-security

cmake -S . -B ../build-bench -DCMAKE_BUILD_TYPE=Release -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-bench -j
../build-bench/xgshell-bench-micro
../build-bench/xgshell-bench-e2e --client-bin ../build-bench/xgshell --server-bin ../build-bench/xgshell-server
```

If a window does not open, run `xgshell` inside your Linux desktop terminal. If SSH blocks login, run `ssh -G DEST` and turn off forwarding, proxy, or custom commands for that host. If a window looks stuck, press `Ctrl+Shift+F5`.

## Docs

Check [docs/GOYSHELL-REPORT.md](docs/GOYSHELL-REPORT.md), [docs/BENCHMARK-WALKTHROUGH.md](docs/BENCHMARK-WALKTHROUGH.md), [docs/security/SECURITY-REPORT.md](docs/security/SECURITY-REPORT.md), [docs/performance.md](docs/performance.md), and [SECURITY.md](SECURITY.md).

Standards used here are [ISO C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines), [SEI CERT C++](https://wiki.sei.cmu.edu/confluence/display/cplusplus), [OpenSSF Hardening Guide](https://best.openssf.org/Compiler-Hardening-Guides/Compiler-Options-Hardening-Guide-for-C-and-C++.html), [NASA/JPL Power of 10](https://en.wikipedia.org/wiki/The_Power_of_10:_Rules_for_Developing_Safety-Critical_Code), [Google Engineering Practices](https://google.github.io/eng-practices/), [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document), [MITRE CWE Top 25](https://cwe.mitre.org/top25/), [OWASP ASVS v5.0](https://owasp.org/www-project-application-security-verification-standard/), [OWASP Threat Modeling](https://owasp.org/www-community/Threat_Modeling), and [NIST SP 800-218](https://csrc.nist.gov/pubs/sp/800/218/final).
