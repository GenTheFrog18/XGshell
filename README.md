# XGshell

Run individual Linux graphical applications on another computer through SSH, and use them in their own windows on your desktop.

XGshell streams the actual pixels of a remote X11 application rather than displaying an entire remote desktop. The application executes on the server; your keyboard and mouse control it from the client. The project is written in C++17 and uses OpenSSH, Xvfb, Openbox, Qt 6 and LZ4.

> **Development status — 12 December 2026 (M5 graphical baseline):** The interactive graphical core is implemented and ready for independent QA and security testing. Audio, distribution packages, cross-host qualification and final release approval are not complete at this baseline. This is a development build, not a security-certified or production-ready release.

## Contents

- [How it works](#how-it-works)
- [Getting started](#getting-started)
- [Build XGshell](#build-xgshell)
- [Run your first remote application](#run-your-first-remote-application)
- [Using XGshell](#using-xgshell)
- [QA testing](#qa-testing)
  - [Monitor a live session](#qa-quick-start-for-a-live-session)
  - [Show updated regions](#show-updated-regions)
- [Security testing](#security-testing)
- [Troubleshooting](#troubleshooting)
- [Reporting a problem](#reporting-a-problem)
- [Source code guide](#source-code-guide)

## How it works

```text
CLIENT (your Linux desktop)             SERVER (another Linux machine)

  xgshell                                xgshell-server
  ├─ native Qt windows  <── pixels ────  ├─ capture and compression
  ├─ keyboard / mouse  ──── input ────>  ├─ X11 window management
  └─ local session worker                └─ private Xvfb + Openbox + app
                  └──── single encrypted SSH connection ────┘
```

- **Client:** the machine you sit at. Runs `xgshell` and displays the application.
- **Server:** the machine where the application is installed. Runs `xgshell-server` on demand through SSH.
- **Xvfb:** a virtual X11 display on the server, so the app does not require a physical monitor there.
- **Openbox:** manages the app's remote windows without displaying a complete remote desktop on your client.
- **SSH:** supplies authentication and encryption. XGshell does not require a separate publicly listening service.

Each application launch has its own session, SSH connection and virtual display. A session may contain several windows, including dialogs and menus.

### Current capabilities and limits

| Available in the M5 implementation | Still to qualify or implement |
| --- | --- |
| Initial window image and live changed-region updates | Maximum legal image sizes and poorly compressible content end to end |
| Keyboard, pointer, dialogs, menus and cursor | Wider application coverage, mixed keymaps and scaling |
| Resize, minimize, restore and manual fresh refresh | Wayland/native non-xcb support is not part of this verified baseline |
| Attached launch, detached launch, status and reattachment | Full installed CLI and terminal-emulator coverage |
| LZ4 compression with raw fallback | Real network congestion, cross-host fairness and final limits |
| Bounded transfers, watchdogs and resource ownership | Independent security qualification and actual deployment rehearsal |
| Five simultaneous sessions verified on one development host | Audio (conditional), clean installation, packaging and release |

The latest M5 handoff reports 23/23 CTests and 9/9 real OpenSSH loopback scenarios passing in both Debug and AddressSanitizer/UndefinedBehaviorSanitizer builds. It also reports exact pixel convergence for one, two and five colocated sessions, and cleanup after directional traffic cuts. These results are scoped to the recorded revision and fixtures; they do not establish that every application, desktop or network will work.

## Getting started

### 1. Choose a test setup

For the first manual test, use a Linux desktop with an X11 session as the client and a disposable Linux VM as the server. Two VMs are also fine if the client VM has a working X11 desktop. Use ordinary user accounts. Do not run the XGshell client or server as root.

Debian 13 (x86-64) is the reference development environment. The commands below target Debian and similar `apt`-based distributions. Linux Mint 22.3 and CachyOS are intended deployment environments but must be verified separately. On CachyOS, ask the Implementation Lead for the corresponding package list instead of running `apt` commands.

On your **client**, open a terminal from your graphical desktop and check:

```sh
cat /etc/os-release
printf 'Desktop session: %s\n' "$XDG_SESSION_TYPE"
printf 'X11 display: %s\n' "$DISPLAY"
```

For reference testing, use a real X11 desktop session (`x11`) with a nonempty `DISPLAY`. If you see `wayland`, log into an X11 session if available; do not assume XWayland is equivalent to the reference setup. A headless server does not need a desktop session of its own.

### 2. Install build dependencies

Run this on **each machine where you will compile XGshell**. The current development CMake configuration builds both binaries and requires Qt and the X11 headers even when you only need the server binary.

```sh
sudo apt update
sudo apt install git build-essential cmake qt6-base-dev qt6-qpa-plugins \
  libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev \
  libxrender-dev libxext-dev libxtst-dev liblz4-dev openssh-client
```

The source documents Linux with glibc 2.34 or later, a C++17 compiler and CMake 3.16 or later as baseline requirements. The actual Qt/dependency versions may impose higher requirements; the recorded build used GCC 14.2.0, CMake 3.31.6 and Qt 6.8.2.

On the **server**, install the SSH service, virtual display, window manager and a simple test application:

```sh
sudo apt install openssh-server xvfb openbox xauth xterm
```

On **any machine running the private-display automated tests**, also install the test runtime dependencies:

```sh
sudo apt install xvfb openbox xauth xterm dbus python3 python3-gi gir1.2-gtk-3.0
```

The GTK menu fixture uses Python 3, PyGObject and GTK 3. LZ4 development files enable compression; without them CMake can silently select raw-only support (check the configuration output).

`sudo` means the command uses administrator privileges. Use it only for approved package or system setup on a test machine. No administrator access is required for ordinary source builds or application launches. If a package is missing or a command fails, stop and report the exact error rather than guessing at system changes.

### 3. Get the source and select a test revision

Use a separate checkout from the developer's working repository. You must have access to the [GitHub repository](https://github.com/GenTheFrog18/XGshell).

```sh
mkdir -p ~/xgshell-testing
cd ~/xgshell-testing
git clone https://github.com/GenTheFrog18/XGshell.git
cd XGshell
git rev-parse HEAD
git status --short
```

The last two commands show the exact commit and any local changes. An empty `git status --short` means the checkout is clean.

For a coordinated test, use the commit agreed with the Implementation Lead, on both client and server. The December 12 M5 evidence corresponds to:

```sh
git switch --detach e8556315c7600f90620dfdfa68978e276f9050ee
git rev-parse HEAD
```

Run the switch command only if testing that historical baseline and the checkout is clean. Detached HEAD simply means that you are testing a fixed revision rather than a moving branch; it is unrelated to XGshell's detached sessions. If Git cannot find the commit, ask the Lead to provide the agreed revision or access. Do not reset or discard someone else's work. For a newer test build, use its agreed commit instead.

## Build XGshell

Run the following from the **XGshell repository directory** on each build machine. These commands put build files next to the repository, keeping the source directory clean.

```sh
cmake -S . -B ../build-debug -G 'Unix Makefiles' \
  -DCMAKE_CXX_COMPILER=g++ \
  -DCMAKE_BUILD_TYPE=Debug \
  -DXGSHELL_ENABLE_LZ4=ON \
  -DXGSHELL_TEST_PRIVATE_DISPLAY=ON
cmake --build ../build-debug --parallel 2
```

Do not move to the next step if either command fails. On a small VM, reduce `--parallel 2` to `--parallel 1` if the build runs out of memory.

The build should produce `../build-debug/xgshell` and `../build-debug/xgshell-server`.

```sh
../build-debug/xgshell --help
../build-debug/xgshell --version
```

The built program's help is the authority for options on your exact revision. Keep the terminal in the repository for the relative paths used below.

### Run the automated tests first

```sh
ctest --test-dir ../build-debug -N
ctest --test-dir ../build-debug --output-on-failure
```

`-N` lists tests without running them. The second command runs the registered tests and displays errors for failures. The private-display option enables tests that create and remove disposable X11 displays and their socket/lock files. Use an approved test VM; never delete the existing desktop's files to make these tests pass.

The M5 baseline has 23 registered tests when private-display tests are enabled. The count can change as development continues. Record skipped tests, missing tests, failures and their reasons. The separate real-SSH loopback harness is **not** automatically run by CTest (see [Security testing](#security-testing)).

## Run your first remote application

### 1. Prepare the server

On the **server VM**, from its XGshell checkout, verify SSH is running:

```sh
systemctl status ssh --no-pager
```

If it is not active, and the VM uses systemd, the authorized administrator can start it for testing with `sudo systemctl start ssh`. Do not expose the service to an untrusted network or change firewall policy without approval.

At the M5 baseline, the production client uses the fixed remote command `/usr/libexec/xgshell-server --stdio-v1`. There are no completed install targets or distribution packages yet. On a **fresh disposable server VM**, the administrator can provision the matching server build at that location for manual testing. This is a temporary development setup, not a validated installation procedure.

First check the destination (also checks for a dangling symlink):

```sh
ls -ld /usr/libexec
ls -ld /usr/libexec/xgshell-server
```

If the server file already exists, stop and ask the Lead to identify or replace it safely. Do not overwrite an existing installation. If the directory is absent, an administrator can create it with `sudo install -d -m 0755 /usr/libexec`. With the destination absent and the Lead's authorization, run from the server checkout:

```sh
sudo install -m 0755 ../build-debug/xgshell-server /usr/libexec/xgshell-server
sha256sum ../build-debug/xgshell-server /usr/libexec/xgshell-server
```

The two hashes should match. The file is installed by an administrator, but SSH runs the server as the authenticated ordinary user. Do not set setuid permissions. If testing a newer revision that supplies an installation method, follow the Lead's instructions instead.

Check the server's address and your ordinary username:

```sh
hostname -I
whoami
```

Use the address reachable from the client and the server user's name. If you are using a VM, check its network configuration with the Lead if the address is unreachable.

### 2. Set up ordinary SSH from the client

The M5 worker requires a known, verified host key and configured key or authentication-agent access. Interactive password/passphrase prompts inside the XGshell worker are not yet supported. Set up normal SSH before using XGshell.

In a terminal on the **client**, enter the server login when asked (for example `tester@192.168.56.101`; use your actual details):

```sh
read -r -p 'Server login (user@address): ' TARGET
ssh "$TARGET"
```

These shell examples assume Bash or a compatible shell with `read -p` support. The `TARGET` variable is available in this terminal; set it again in a new terminal.

For a first SSH connection, verify the host key fingerprint before accepting it. For example, on the trusted server console, an administrator can obtain its Ed25519 public host key fingerprint:

```sh
ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub
```

Compare the fingerprint and key type shown by the client. If they do not match, or an existing known host key has changed, stop and consult the Lead. Never disable host-key checking to bypass a failure. Once SSH logs in, run `exit` to return to your local terminal.

If you do not already have an approved SSH key, create a dedicated test key (do not overwrite existing keys):

```sh
ssh-keygen -t ed25519 -f ~/.ssh/xgshell-test
ssh-copy-id -i ~/.ssh/xgshell-test.pub "$TARGET"
```

Use an appropriate passphrase. `ssh-copy-id` needs an already authorized way to log in; ask the administrator if password login is unavailable rather than weakening server configuration. Never share the private key. Set up your desktop's SSH agent or use `ssh-agent` and `ssh-add ~/.ssh/xgshell-test` if needed.

For XGshell, SSH needs to find the correct key through your normal OpenSSH configuration or agent. If the new key is not already selected, add an appropriate host entry in `~/.ssh/config` (do not replace the entire file). For example:

```sshconfig
Host xgshell-test
    HostName 192.168.56.101
    User tester
    IdentityFile ~/.ssh/xgshell-test
    IdentitiesOnly yes
    StrictHostKeyChecking yes
```

Replace the address and username with your own. Use `TARGET=xgshell-test` in the client terminal if you created that alias. Enroll and verify the host key for the actual destination. Do not use proxy/jump routes, multiplexing, remote commands or SSH forwarding in this reference setup; the XGshell adapter checks effective SSH policy and may reject incompatible options.

Now verify that SSH can log in **without asking for a password** and can find the remote executable and app:

```sh
ssh -o BatchMode=yes -o StrictHostKeyChecking=yes "$TARGET" \
  'test -x /usr/libexec/xgshell-server && command -v xterm'
```

Expected: the command succeeds and prints the remote xterm path. If it fails, resolve the SSH or server setup before launching XGshell.

### 3. Launch xterm from your desktop

On the **client**, from the XGshell checkout in your graphical desktop terminal:

```sh
../build-debug/xgshell "$TARGET" -- xterm
```

An independent xterm window should appear on your desktop. It is running on the server, even though its window is local. Type `hostname` in that window and press Enter to confirm that commands run on the server. Try moving the window, typing, resizing and closing it normally.

The launch is attached by default. Keep the launching terminal open until you want to end the session. To get bounded SSH diagnostics on failure, use:

```sh
../build-debug/xgshell --debug "$TARGET" -- xterm
```

No `ssh -X`, `ssh -Y`, shared desktop display, extra XGshell daemon or `xhost +` is necessary.

## Using XGshell

| Action | How |
| --- | --- |
| Launch a program | `xgshell DEST -- PROGRAM [ARG ...]` |
| Launch without keeping the terminal attached | `xgshell --detach DEST -- PROGRAM [ARG ...]` |
| Inspect a detached session | `xgshell status SESSION_ID` |
| Monitor a live session | `xgshell stats SESSION_ID [--jsonl] [--once]` |
| Flash committed regions | `xgshell --show-damage DEST -- PROGRAM [ARG ...]` |
| Attach a terminal to a detached session | `xgshell attach SESSION_ID` |
| End an attached session | Press Ctrl+C in its attached terminal, or close that terminal |
| Ask an app to close normally | Close its local window (cooperative close for compatible apps) |
| Open the XGshell menu | Ctrl+Alt+M in a managed window |
| Request fresh remote pixels | Ctrl+Shift+F5, or **Refresh Image from Remote** in the menu |
| Show CLI options | `xgshell --help` |

Use `../build-debug/xgshell` instead of `xgshell` until the binary has been installed or added to your PATH. `DEST` means the server login or SSH alias, and `SESSION_ID` means the real ID returned after successful startup. Do not type these placeholders literally.

For example, from the client checkout:

```sh
../build-debug/xgshell --detach "$TARGET" -- xterm
```

Copy the displayed session ID. In the same or another terminal, enter it when prompted:

```sh
read -r -p 'Session ID: ' SESSION_ID
../build-debug/xgshell status "$SESSION_ID"
../build-debug/xgshell attach "$SESSION_ID"
```

Only one terminal can control an attachment. `status` does not take control. Closing the original terminal after a successful detached launch should not terminate the session. Closing the attached terminal or pressing Ctrl+C should terminate it. Runtime detachment and reconnection after SSH loss are outside this baseline.

Minimizing is not closing. When the final genuinely managed window disappears and no replacement appears during the provisional three-second grace period, the session should clean up even if background application processes remain. Applications can request unsaved-work confirmation; use disposable data when testing forced shutdown.

A manual refresh asks the server for new pixels; it is not just a repaint of old pixels. The window title indicates progress. Keyboard/layout support was verified with matching X11 layouts; complex input methods and mixed layouts remain to be tested.

## QA testing

**Goal:** determine whether XGshell actually behaves as expected when someone uses it. You do not need to understand all the C++ code to perform the manual checks.

Start with the build and first launch above. Keep a record of the exact revision and environment. Use test files, not important personal data. Run each case on its own first; repeat failures before combining cases. A test is passed only if you observe the expected result. If you cannot run it, mark it **Blocked**, not Passed.

### Suggested first test pass

These are starting checks for independent QA, not a substitute for the official acceptance matrix. Ask the Lead or Organizer for the assigned criterion IDs and required environments before formal sign-off.

| ID | What to do | Expected result |
| --- | --- | --- |
| Q-01 | Launch xterm; type `hostname` and `echo hello`. | A native window appears with the remote app; both commands work and the displayed text updates. |
| Q-02 | Type, select text, click, scroll and drag in a suitable application. | Input reaches the intended remote app; no stuck keys or mouse buttons. |
| Q-03 | Open a menu, submenu and dialog in an installed X11-capable GTK or Qt app. Navigate by mouse and keyboard. | Popups appear and input goes to the correct target; closing a dialog does not close unrelated windows. |
| Q-04 | Resize a window several times, then maximize and restore. | Content converges to the correct size; no persistent stale, blank, cropped or corrupted image. Record unsupported or refused states. |
| Q-05 | Minimize for more than three seconds and restore. | Session remains alive and content returns correctly. |
| Q-06 | Request a fresh remote image using Ctrl+Shift+F5. | Refresh completes only after new remote content is accepted; the window remains correct. |
| Q-07 | Close a normal window. In a separate disposable document test, try closing an unsaved document. | Cooperative close works; confirmation and cancellation behave appropriately. The session remains alive if managed windows still exist. |
| Q-08 | Test detached launch, status and attachment. Try a second attachment from another terminal. | Detached launch survives the launching terminal closing; status is read-only; only one controlling attachment is allowed. |
| Q-09 | Press Ctrl+C in an attached terminal; repeat with terminal closure. | Session stops and owned resources are cleaned up. |
| Q-10 | Start one, two, then five independent lightweight sessions if the environment permits. | Each has its own content and input, with no cross-session interference. Record resource use and any refusal. |
| Q-11 | Request a nonexistent program or connect to a deliberately unavailable approved test destination. | Clear failure; no false successful startup or lingering worker endpoint. |
| Q-12 | With an approved disposable environment, interrupt connectivity to an established session. | Session detects failure and cleans up; no automatic reconnect. Record the actual detection and cleanup times. |

For application compatibility, try a simple terminal first, then an installed text editor, GTK application and Qt application with menus/dialogs. Record each application's version and whether it is using X11. Do not assume every app is supported simply because xterm works.

### QA quick start for a live session

The QA tools below require a client built from this revision. The historical M5 build at `e855631` predates them.

**Server** — No monitoring command is needed. Use a QA host already configured
for XGshell over SSH with the remote program installed.

**Client, terminal 1** — Launch as usual with the updated client. Replace
`qa-host` with your SSH destination and `xterm` with an installed X11 program.
Run the commands from the client checkout in both terminals.

```sh
../build-debug/xgshell qa-host -- xterm
```

Wait for the first image. Copy the 32 characters after `XGshell session`.
Leave this terminal open. A detached launch prints the ID by itself.

**Client, terminal 2** — Open another terminal on the same computer under
the same login. Paste just the ID when prompted and press Enter.

```sh
read -r -p "Session ID: " id
../build-debug/xgshell stats "$id"
```

Interact with the window. Press **Ctrl+Shift+F5** in the XGshell window to
request a fresh image. Look for `refresh_commit_ms` in terminal 2. It measures
the request through Qt acceptance. Heartbeat results normally start after
about 15 seconds. Rates need two readings.

Press **Ctrl+C in terminal 2** to stop monitoring. Ctrl+C in the launcher
or attached terminal ends the session. To save one JSON object per line in
a new private file, run the following in terminal 2 while the session is open.

```sh
file=$(mktemp "$HOME/xgshell-stats.XXXXXXXX.jsonl") && echo "$file" && ../build-debug/xgshell stats "$id" --jsonl | tee "$file"
```

Press Ctrl+C when finished. Keep the printed file path for your report.
Stop recording after the test to limit disk use. Share only with authorized
reviewers and remove session IDs before wider circulation. Record the build,
workload, screen size, connection conditions and any failures alongside the file.
Use `../build-debug/xgshell stats "$id" --once` for one reading. Add `--jsonl` for JSON.

See the [measurement guide](docs/performance.md) for units, coverage and troubleshooting.

### Show updated regions

On the **client**, start a new session with the optional damage display.
Replace `user@host` with your configured SSH destination.

```sh
../build-debug/xgshell --show-damage user@host -- xterm
```

Type a word, scroll the terminal, then press **Ctrl+Shift+F5** to refresh.
Green flashes mark the rectangles the client successfully applied. A full
image lights up the whole content area, excluding any letterbox margins.
Each flash lasts about 200 ms. Overlaps share one tint. Resizing clears
old marks. During unusually large bursts, each window keeps the latest
512 rectangles and drops older highlights first.

These rectangles can include unchanged pixels. Capture and merging can
change their boundaries from the original XDamage events. The green tint
is painted locally over the image and clears automatically. It adds no
image updates to `stats` and works independently of `--debug` and `stats`.
**Leave the flag off for formal performance measurements** because the
additional local painting can affect timings. It is off by default.

### Performance and broader QA

After the basic cases work, coordinate with the Lead and security tester on controlled measurements of input-to-visible response, bandwidth, memory (PSS), CPU, image correctness and failure recovery. Use both separate client/server hosts and the recorded LAN/adverse-network profiles, including the intended Tailscale deployment. Record exact network conditions, workload, sample count, missing responses and repeated runs. A loopback test is not an Internet performance result.

Do not introduce network shaping, cut SSH traffic, or reboot a shared host without authorization. Check that the VM has a working console or recovery path before connection-loss tests.

## Security testing

**Goal:** verify the implemented security and reliability boundaries independently, not just confirm that SSH works. Use approved disposable VMs, synthetic data and accounts you control. Never target unrelated systems, another teammate's personal sessions or production SSH services without explicit authorization. Keep sensitive findings in the team's private reporting channel.

### Security boundaries to verify

| Area | Expected property / review target |
| --- | --- |
| SSH authentication | Known-host verification remains strict; incompatible forwarding/configuration is rejected; credentials stay with OpenSSH. |
| Remote launch | The fixed bootstrap command is used; program arguments are structured data, not interpolated into shell commands. |
| Display isolation | Each session has its own Xvfb, private Xauthority, no X11 TCP listener, and no access to the client's real display through XGshell. |
| Runtime and local IPC | Owner-private directories, socket modes and peer UID checks; unsafe/stale/replaced paths are not followed or deleted. |
| Protocol and decoding | Validate message shape, state, lengths, dimensions, exact decoded size and identities before allocation or presentation. |
| Resource accounting | Bound allocations, credits, queues and reservations; cancellation and cleanup settle ownership exactly once. |
| Input and window lifetimes | Stale identities cannot resurrect content or redirect input; held keys/buttons are released correctly. |
| Failure and cleanup | Watchdogs detect lost progress; teardown is bounded and affects only owned resources, even when the leader exits. |
| Logging and privacy | No credentials, keys, cookies, typed text or private pixels in shared diagnostic output. |

**Threat-model limits:** SSH encryption and a dedicated display do not sandbox the remote application. The app retains the SSH user's normal OS privileges; processes that deliberately escape the owned process group are a known containment limitation. The same-UID IPC boundary is not protection against a malicious process already running as that same user. Do not claim stronger isolation than the tests demonstrate.

### Focused automated checks

From the repository after building:

```sh
ctest --test-dir ../build-debug --output-on-failure \
  -R 'protocol_|raw_transfer_safety|ssh_bootstrap|local_ipc_worker|host_quota_leases|session_'
```

This selects existing protocol, resource, SSH and lifecycle tests. Review the individual assertions and negative cases, not just the final pass count. `tests/` also contains capture, presentation and window-registry checks.

For memory and undefined-behavior checks, create a separate sanitizer build (the flags below match the GCC configuration recorded in M5):

```sh
cmake -S . -B ../build-sanitizers -G 'Unix Makefiles' \
  -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Debug \
  -DXGSHELL_ENABLE_LZ4=ON -DXGSHELL_TEST_PRIVATE_DISPLAY=ON \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all -fno-pie' \
  -DCMAKE_EXE_LINKER_FLAGS='-no-pie'
cmake --build ../build-sanitizers --parallel 2
ctest --test-dir ../build-sanitizers --output-on-failure
```

Sanitizers help detect memory errors and undefined C++ behavior, but cannot prove security. Keep any sanitizer report and the exact reproduction steps. Do not suppress failures just to obtain a passing suite. The M4/M5 verification found an environmental Qt leak without a working D-Bus session; a private fixture session bus resolved it in those runs. Missing or failing desktop buses still need qualification.

### Real SSH and fault fixtures

The M5 implementation evidence package contains a separate maintained-for-evidence harness (`fixtures/loopback.py`, `observe.py`, `verify.py` and `final-suite.sh` in `XGshell_M5-03_to_M5-04_20261212_evidence.zip`). These files are outside the production repository; obtain the matching package from the Implementation Lead. Do not assume these scripts exist in a fresh clone or run them against a different revision without review.

The loopback harness uses actual OpenSSH, a temporary local SSH daemon, synthetic keys, a private D-Bus session and disposable displays. It verifies positive and negative startup, live damage/recovery, actual input/menu interactions, managed-window grace, simultaneous sessions and directional failure cases. Running it needs separate authorization for the test environment and review of its prerequisites and paths. The included `identity.txt`, `final/` logs and harness describe the recorded configuration. A normal CTest run does not reproduce that full suite.

Independent security qualification should include the designated wire protocol review, malformed and boundary-size inputs, stale/canceled transfers, cross-user/session isolation, legal maximum images, resource-pressure handling, directional disconnects and actual network failures. Keep the official S08/S09 criteria and their required test phases; do not mark an entire compound criterion as passed from one component test.

## Troubleshooting

| Symptom | First things to check |
| --- | --- |
| Git clone fails or the baseline commit is missing | Check repository access and the agreed revision with the Lead. |
| CMake cannot find Qt, X11 or LZ4 | Check dependency installation and read the first CMake error. LZ4 missing may result in raw-only support. |
| Qt cannot load xcb / no display | Run the client from a graphical X11 terminal, not a plain SSH shell. Check `DISPLAY`, `XDG_SESSION_TYPE` and Qt's xcb plugin. |
| SSH host verification fails | Compare the host key through a trusted console. Do not bypass verification or blindly remove known-host entries. |
| SSH authentication fails | Repeat the BatchMode SSH preflight; check key selection and SSH agent. Interactive XGshell authentication is pending at M5. |
| Remote server is not found | Check `/usr/libexec/xgshell-server` and the installed binary's hash on the server. |
| App does not start | Verify it is installed on the server, supports X11 and can be launched by your ordinary SSH user. Use `--debug` for bounded diagnostics. |
| Image freezes or is wrong | Record what happened, try the manual fresh refresh once, and report whether it recovers. |
| Input is stuck or goes to the wrong window | Record the exact focus, popup, key/button sequence and local/remote layouts. End the affected test session if necessary. |
| Resource error on new launch | Record active sessions and host/user placement. Current quota limits are provisional; do not delete quota files or raise limits to force a pass. |
| Test hangs or cleanup fails | Preserve logs and identify the specific session. Contact the Lead; do not kill all Xvfb/Openbox/SSH processes or delete global X11 sockets. |

At the M5 baseline the candidate host allowance is 2 GiB per user, with 176 MiB client and 224 MiB server leases. These are tracked-allocation reservations, not total system RAM measurements. Colocated endpoints share the allowance; a sixth colocated launch was refused in the recorded fixture. This is not a universal five-session hard limit. The live path uses a 2 MiB staging credit, 16 KiB media chunks and one graphical transfer slot; heartbeat candidates are 15-second intervals and 60-second reply deadlines. Do not use these as final approved deployment thresholds.

### Collect useful environment details

Run on the appropriate client or server from its source checkout:

```sh
git rev-parse HEAD
git status --short
cat /etc/os-release
uname -srmo
cmake --version
g++ --version
ssh -V
printf 'Session=%s Display=%s\n' "$XDG_SESSION_TYPE" "$DISPLAY"
```

For an automated failure, CTest's detailed logs are normally in `../build-debug/Testing/Temporary/LastTest.log` (or the equivalent sanitizer build directory). Review/redact logs before sharing. Do not publish private keys, Xauthority files, passwords, tokens, private addresses, personal terminal contents or sensitive application images.

## Reporting a problem

Report bugs in the [repository Issues](https://github.com/GenTheFrog18/XGshell/issues) if enabled and appropriate for the information, or use the team's agreed reporting channel. Send security-sensitive issues privately to the Security Engineer and Implementation Lead first. Do not commit test logs, temporary fixtures, credentials or agent handoffs into this repository.

Copy this template for each issue:

```text
Title:
Test ID / official criterion (if assigned):
Result: PASS / FAIL / BLOCKED / NOT RUN
Severity: Critical / High / Medium / Low (proposed)
Client commit and OS / desktop / display backend:
Server commit and OS:
Build type and configuration (Debug, LZ4, sanitizers, etc.):
Application and version:
Network (loopback, LAN, Tailscale, etc.):
Steps to reproduce:
1.
2.
3.
Expected result:
Actual result:
Frequency (e.g. 2 of 5 runs):
Error output / sanitized log or screenshot:
Cleanup result / remaining resources:
```

Use one report per reproducible problem. Include failed attempts, not just successful reruns. If unsure whether an issue is a bug or an environment problem, report the observation and mark the cause unknown. The Implementation Lead owns fixes; QA and security should retest the corrected revision independently. Test on fixed commits rather than continually pulling `main` mid-run.

## Source code guide

For developers and security reviewers, start here. The paths below reflect the M5 source evidence.

| Location | Responsibility |
| --- | --- |
| `src/client_main.cpp` | CLI, worker launch and terminal attachment |
| `src/server_main.cpp` | Remote server entry point and stdio mode |
| `src/s01/ssh_transport.cpp`, `bootstrap.cpp` | OpenSSH effective policy and fixed bootstrap |
| `src/s01/session_controller.cpp`, `session_supervisor.cpp`, `session_runtime.cpp`, `child_process.cpp` | Session states, private resources, process ownership and cleanup |
| `src/s01/local_ipc.cpp`, `local_worker.cpp` | Private local control sockets and worker lifecycle |
| `src/s01/session_stats.cpp` | Live session statistics and JSON Lines export |
| `src/s02/window_registry.cpp`, `x11_window_observer.cpp` | Window identity, ownership, metadata and X11 events |
| `src/s03/full_capture.cpp`, `src/s01/capture_bridge.cpp` | Composite pixels, damage tracking, epochs and remote display bridge |
| `src/s01/controlled_stdio.cpp`, `graphical_worker.cpp` | Remote and local protocol/media orchestration |
| `src/s01/display_input.cpp`, `src/s04/presentation.cpp` | Input targeting, native Qt windows and final image acceptance |
| `src/protocol/wire.cpp`, `session_codec.cpp`, `transfer.cpp`, `lz4_blocks.cpp` | Wire framing, negotiation, validation, transfer ownership and compression |
| `src/s01/host_quota.cpp` | Per-host/user resource leases |
| `include/xgshell/` | Shared and module interfaces |
| `tests/` | Maintained test programs and wire vectors |

For a stale image, follow the window lifetime, source epoch and image generation from capture to GUI commit. For a missed input event, follow the viewport mapping, target validation, request ID and input result. For protocol/resource bugs, follow admission, credit return and cancellation settlement separately; credit is not proof of presentation or memory release.

The `xgshell-s02-observer` executable is a diagnostic for an existing authorized X11 display, not the regular client. It can be omitted with `-DXGSHELL_BUILD_DIAGNOSTICS=OFF`. A raw-only build can be selected with `-DXGSHELL_ENABLE_LZ4=OFF` for controlled comparison.

Keep the source maintainable and testable without AI tools. Use bounded changes, ordinary C++ ownership practices, clear error handling, reviewed Git commits and regression tests. The approved architecture and detailed acceptance documents remain the authority for requirements; this README is a practical getting-started guide, not a replacement for them.
