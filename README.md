# XGshell

Run Linux desktop apps on a remote machine over SSH and show each window directly on your local X11 desktop.

XGshell streams app pixels and sends keyboard and mouse input over one encrypted SSH connection. It does not run a full remote desktop, does not use `ssh -X`, and does not open an extra network port. The codebase uses C++23, OpenSSH, Xvfb, Openbox, Qt 6, LZ4, and optional Zstd.

## How it works

```text
LOCAL DESKTOP (client)                     REMOTE MACHINE (server)

  xgshell                                    xgshell-server --stdio-v1
  |- Qt 6 native windows  <-- pixels ------  |- X11 composite capture + damage
  |- keyboard and mouse   --- input ------>  |- XTest input + window actions
  `- local IPC worker                        `- private Xvfb + Openbox + app
                  `---- one OpenSSH connection ----'
```

- **Client (`xgshell`)** runs on your Linux X11 desktop. It shows remote windows, decodes frames off the GUI thread, and forwards input.
- **Server (`xgshell-server`)** runs on demand over SSH. It starts a private `Xvfb` display and `Openbox`, captures window pixels, and cleans up on exit.
- **Transport** uses your normal OpenSSH client with `BatchMode=yes`, `Compression=no`, and strict host-key checks.

See [docs/performance.md](docs/performance.md) for live session statistics and timing fields.

## Requirements

- Linux with glibc 2.34+ and a C++23 compiler (tested with GCC 14.2 and CMake 3.31).
- **Client:** Qt 6 (`Core`, `Gui`, `Widgets`), X11 desktop session (`xcb`), OpenSSH client, `liblz4`, optional `libzstd`.
- **Server:** X11 dev headers (`X11`, `Xcomposite`, `Xdamage`, `Xfixes`, `Xrender`, `Xext`, `Xtst`), `liblz4`, optional `libzstd`, `openssh-server`, `xvfb`, `openbox`, `xauth`.

On Debian or Ubuntu:

```sh
# Client build tools and libraries
sudo apt install build-essential cmake qt6-base-dev qt6-qpa-plugins \
  liblz4-dev libzstd-dev openssh-client

# Server build and runtime tools (no Qt required)
sudo apt install build-essential cmake libx11-dev libxcomposite-dev \
  libxdamage-dev libxfixes-dev libxrender-dev libxext-dev libxtst-dev \
  liblz4-dev libzstd-dev openssh-server xvfb openbox xauth
```

## Build and install

Build out of source so the checkout stays clean. You can build both binaries together or split client and server builds.

### Build both client and server

```sh
cmake -S . -B ../build -DCMAKE_BUILD_TYPE=Release
cmake --build ../build -j
```

### Build server only (headless, no Qt 6)

```sh
cmake -S . -B ../build-server -DCMAKE_BUILD_TYPE=Release \
  -DXGSHELL_BUILD_CLIENT=OFF -DXGSHELL_BUILD_SERVER=ON
cmake --build ../build-server -j
sudo cmake --install ../build-server --prefix /usr
```

This installs `xgshell-server` to `/usr/libexec/xgshell-server`, which matches the fixed path used by `xgshell`.

### Build client only

```sh
cmake -S . -B ../build-client -DCMAKE_BUILD_TYPE=Release \
  -DXGSHELL_BUILD_CLIENT=ON -DXGSHELL_BUILD_SERVER=OFF
cmake --build ../build-client -j
sudo cmake --install ../build-client --prefix /usr
```

### Key CMake options

| Option | Default | Effect |
| --- | --- | --- |
| `XGSHELL_BUILD_CLIENT` | `ON` | Build `xgshell` and Qt 6 presentation code. |
| `XGSHELL_BUILD_SERVER` | `ON` | Build `xgshell-server` and X11 capture code. |
| `XGSHELL_ENABLE_LZ4` | `ON` | Enable LZ4 block compression when `liblz4` is installed. |
| `XGSHELL_ENABLE_ZSTD` | `ON` | Enable Zstd block compression when `libzstd` is installed. |
| `XGSHELL_WERROR` | `ON` | Treat compiler warnings as build errors. |
| `XGSHELL_SANITIZERS` | `OFF` | Build with AddressSanitizer and UndefinedBehaviorSanitizer. |
| `XGSHELL_TEST_PRIVATE_DISPLAY` | `OFF` | Enable live `Xvfb` and `Openbox` integration tests. |
| `XGSHELL_BUILD_BENCHMARKS` | `OFF` | Build micro, security red-team, live end-to-end, and A/B compare benchmarks. |

## First launch

1. Install `xgshell-server` at `/usr/libexec/xgshell-server` on the remote host.
2. Verify non-interactive SSH login works with a verified host key:

```sh
ssh -o BatchMode=yes -o StrictHostKeyChecking=yes user@host \
  'test -x /usr/libexec/xgshell-server && command -v xterm'
```

3. Run an app from a terminal inside your local X11 session:

```sh
xgshell user@host -- xterm
```

Use `--debug` if startup fails and you want bounded SSH diagnostics.

## Common commands

| Task | Command |
| --- | --- |
| Launch attached | `xgshell DEST -- PROGRAM [ARG ...]` |
| Launch by exact path | `xgshell --exec-path /usr/bin/xterm DEST -- [ARG ...]` |
| Launch detached | `xgshell --detach DEST -- PROGRAM [ARG ...]` |
| Check session state | `xgshell status SESSION_ID` |
| Watch live stats | `xgshell stats SESSION_ID [--jsonl] [--once]` |
| Attach to detached session | `xgshell attach SESSION_ID` |
| Flash updated rects (QA) | `xgshell --show-damage DEST -- PROGRAM [ARG ...]` |
| Open window menu | `Ctrl+Alt+M` inside a remote window |
| Force full refresh | `Ctrl+Shift+F5` inside a remote window |

Closing the local window asks the remote app to close normally. Pressing `Ctrl+C` in the attached terminal ends the session and cleans up remote resources.

## Testing

Run the full Debug test suite (including private X11 displays):

```sh
cmake -S . -B ../build-debug -DCMAKE_BUILD_TYPE=Debug \
  -DXGSHELL_TEST_PRIVATE_DISPLAY=ON
cmake --build ../build-debug -j
ctest --test-dir ../build-debug --output-on-failure
```

Run the same suite with AddressSanitizer and UndefinedBehaviorSanitizer:

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
```

### Benchmarks and security red-team

Build the optional benchmark suite in Release (or with `-DXGSHELL_SANITIZERS=ON` for `xgshell-bench-security`):

```sh
cmake -S . -B ../build-bench -DCMAKE_BUILD_TYPE=Release \
  -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-bench -j
../build-bench/xgshell-bench-micro
../build-bench/xgshell-bench-security
../build-bench/xgshell-bench-e2e \
  --client-bin ../build-bench/xgshell \
  --server-bin ../build-bench/xgshell-server
```

## Security model

- **SSH owns trust and login.** XGshell enforces `BatchMode=yes`, blocks SSH forwarding and proxy routes, and never handles passwords or private keys.
- **No shell interpolation.** The client runs the fixed command `/usr/libexec/xgshell-server --stdio-v1` and sends program arguments as structured wire data.
- **Private displays and sockets.** The server sets `umask(0077)` and creates a private `Xvfb` with `-nolisten tcp` and a private `Xauthority` file. Client control sockets check peer UID.
- **Bounded memory.** Every media buffer, chunk queue, and retained Qt image is charged against fixed reservation pools and per-user host quotas.
- **Limits.** XGshell does not sandbox the remote app from the SSH user's account. Processes that escape their process group can outlive cleanup.

## Troubleshooting

- **Qt fails to start (`xcb`):** Run `xgshell` from an active X11 desktop session with `DISPLAY` set, not a plain SSH shell.
- **SSH rejected by policy:** Check `ssh -G DEST`. Remove forwarding, `ControlMaster`, `ProxyCommand`, or `RemoteCommand` entries for that host alias.
- **Remote server missing:** Confirm `/usr/libexec/xgshell-server` exists and is executable by the SSH user.
- **Window stuck or blank:** Press `Ctrl+Shift+F5` to request a fresh full-frame resync from the server.
- **Quota error on launch:** Each user shares a 2 GiB tracked reservation ceiling across active local and remote sessions on the same machine.

## Source layout

| Path | Role |
| --- | --- |
| `src/client_main.cpp` | Client CLI, launcher, and terminal attach loop |
| `src/server_main.cpp` | Server entry point (`--stdio-v1` and internal helper modes) |
| `src/protocol/` | Wire v1 parser/encoder, transfer ledger, LZ4 and Zstd codecs |
| `src/s01/` | SSH transport, session controller, process supervisor, local IPC, worker loops |
| `src/s02/` | X11 window registry and event observer |
| `src/s03/` | Pure damage planner and XComposite / MIT-SHM pixel capture |
| `src/s04/` | Qt 6 window widgets and surface backing store |
| `include/xgshell/` | Public module headers |
| `tests/` | Unit tests, wire golden vectors, and private-display integration tests |
| `benchmarks/` | Optional micro, security red-team, live end-to-end/chaos, and A/B compare tools |
