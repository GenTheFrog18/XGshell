# XGshell security audit (`goyshell`)

> My full security audit (`constantines`) for `GenTheFrog`, comparing `main` against `goyshell`.

I read every C++ file by hand. I also threw 2.15 million+ attacks and random fuzz tests at XGshell under live memory checkers. I found and fixed 12 real security and reliability bugs with regression tests. Zero bugs let anyone take over your PC or run foreign code (zero RCE or ACE).

| Severity | Found | Fixed | Notes |
| --- | ---: | ---: | --- |
| Critical / High | 0 | 0 | No remote code takeover or memory hijack found |
| Medium | 5 | 5 | Path checks, scroll and popup math, RAM growth, box overlap |
| Low | 7 | 7 | Helper pipes, clean exit, cursor, SSH timing, secret wipe, zombie, eventfd |

I scored every bug with [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document) from real tested impact. None have public CVE IDs (`None`).

## What `main` did vs what I fixed

I closed real gaps across six parts of XGshell.

First, I checked SSH login and remote app paths. `main` ran one fixed server command with no shell, yet app paths let `..` jumps and hidden bytes slip past. A local app could also edit your SSH config right before login. I blocked dots, double slashes, and hidden bytes on every path (`d579b71`), and locked all proxy and command rules on the real SSH launch (`9569ceb`).

Second, I checked message parsing and memory limits. `main` checked fields in separate spots and kept closed window IDs forever. I moved all checks to one front door before touching memory (`95511fd`), and deleted closed windows right away on both sides (`f451f61`). My 2.1M fuzzer also caught a 6-box overlap bug in the planner, so I patched that loop counter (`9569ceb`).

Third, I checked window, scroll, and cursor math. `main` used 32-bit math for scroll steps and popup spots, and read remote cursors without an empty-buffer check. I added limit checks first, moved scroll and popup math to 64-bit bounds (`f451f61`, `d579b71`), and added an empty-cursor fallback (`9569ceb`).

Fourth, I tested helper startup, process reaping, and sudden exits. In `main`, closed terminal pipes could break a helper on start, and a closed pipe could kill the client before cleanup ran. I moved low helper pipes above slot 3 (`95511fd`) and ignored broken-pipe kills (`4407bd3`). In this overhaul, I also fixed three silent lifecycle flaws: replaced `std::fill` on resume secrets with `explicit_bzero` (CWE-14), removed `pactl` spawning completely (fixing a `WNOWAIT` zombie leak, CWE-404), fixed `EventFd::drain()` checking `errno` on valid reads, and adopted Linux `pidfd_open` to stop PID-reuse races during shutdown.

Fifth, I unified duplicated helpers so future fixes apply everywhere at once. POSIX security helpers and `resolve_symbol()` live in `src/common/posix_utils.hpp`, one bounded `WorkPool` in `src/common/work_pool.hpp` serves LZ4, JPEG, and pixel diff, and one lock-free `SpscPcmRing<Channels>` serves both stereo playback and the real-time virtual mic. Removing `/tmp` FIFO (`mkfifo`) mic pipes eliminated filesystem FIFO risks (CWE-59/367), `gpu_canvas.cpp` now enforces strict PBO rect bounds and a `32 MiB` batch ceiling (CWE-787), `CaptureBridge` applies bounded memory-pool backpressure (CWE-400), server capture sanitizes 32-bit alpha while the client enforces strict wire checks, and `launch_application` pins remote apps to private `Xvfb` (`WAYLAND_DISPLAY` unset, `MOZ_X11_EGL=0`).

Sixth, I hardened both binaries and fixed strict Qt6 builds. `xgshell-server` ships with zero Qt or OpenGL libraries, while both final apps keep PIE, full RELRO, stack protection, and `_FORTIFY_SOURCE=3` on across Qt 6.2+.

## Findings summary

All 12 bugs are fixed and backed by tests.

| Bug | What happens to you | Score and CWE | Status |
| --- | --- | --- | --- |
| **XGS-SEC-01** Messy app path | Logged-in user slipped `..` or hidden bytes past path check (same account) | **5.3 (Medium)** CWE-22, CWE-20 | Fixed (`d579b71`) |
| **XGS-SEC-03** Huge scroll number | Logged-in user sent an extreme scroll step and stopped that server session | **5.3 (Medium)** CWE-190 | Fixed (`f451f61`) |
| **XGS-SEC-02** Huge popup position | Hacked server sent extreme popup positions, stopping client or hiding popup | **5.1 (Medium)** CWE-190 | Fixed (`d579b71`) |
| **XGS-SEC-04** Popup RAM growth | Rapid popup open-close slowly grew memory during long sessions | **5.1 (Medium)** CWE-400 | Fixed (`f451f61`) |
| **XGS-SEC-09** Overlapping boxes | Specific 6-box redraw sent overlapping boxes and dropped the session | **5.1 (Medium)** CWE-670, CWE-754 | Fixed (`9569ceb`) |
| **XGS-SEC-10** Secret wipe optimized out | Compiler could skip `std::fill` when clearing 256-bit resume secret on close | **2.3 (Low)** CWE-14 | Fixed (overhaul) |
| **XGS-SEC-11** Zombie `pactl` processes | Audio setup used `WNOWAIT` without `waitpid`, leaking zombie children | **2.1 (Low)** CWE-404, CWE-459 | Fixed (overhaul) |
| **XGS-SEC-05** Closed helper pipe | Starting with closed terminal pipes broke a helper channel so it quit | **2.0 (Low)** CWE-403, CWE-772 | Fixed (`95511fd`) |
| **XGS-SEC-06** Sudden pipe close | Closing a terminal pipe ended the client early before cleaning up files | **2.0 (Low)** CWE-703, CWE-459 | Fixed (`4407bd3`) |
| **XGS-SEC-08** Empty mouse cursor | Remote display sending an empty cursor image could crash that session | **2.0 (Low)** CWE-476 | Fixed (`9569ceb`) |
| **XGS-SEC-12** `EventFd::drain` stale errno | Checked `errno == EINTR` without checking `n < 0`, risking a tight loop | **1.8 (Low)** CWE-391 | Fixed (overhaul) |
| **XGS-SEC-07** SSH config timing gap | Local app editing your SSH config mid-launch bypassed XGshell's own check | **1.0 (Low)** CWE-367 | Fixed (`9569ceb`) |

## Bug details and fixes

I put the 5 Medium bugs first. All 7 Low bugs sit inside the dropdown below.

In `XGS-SEC-01` (5.3 Medium, CWE-22, CWE-20), a logged-in user could slip `/usr/bin/../../../tmp/app` or newline bytes past the path check. It never ran a shell and stayed in their own login. I changed the check to inspect every path part so dots, double slashes, end slashes, and hidden bytes get blocked (`d579b71`).

In `XGS-SEC-03` (5.3 Medium, CWE-190), sending `-2147483648` for a scroll step overflowed math when flipped. That stopped the server session under checks, with zero memory damage. I added limit checks before math and moved scroll totals to 64-bit numbers (`f451f61`).

In `XGS-SEC-02` (5.1 Medium, CWE-190), a hacked server could send `-2000000000` and `2000000000` for a window and popup. Subtracting them overflowed 32-bit math and stopped the client or hid the popup, with zero memory damage. I moved popup math to 64-bit numbers and clamped popups to screen bounds (`d579b71`).

In `XGS-SEC-04` (5.1 Medium, CWE-400), closed window IDs stayed in memory forever so heavy popup use grew RAM over hours. I deleted closed window entries right away on both sides (`f451f61`). Growth over 1,500 updates is now 0.000 KiB per update at 128.9 MiB peak.

In `XGS-SEC-09` (5.1 Medium, CWE-670, CWE-754), my 2.1M fuzzer hit a 6-box layout where one merge pushed two crossing boxes past the loop counter. That sent overlapping boxes and dropped the session, with zero memory damage. I fixed the loop counter after each merge and saved that layout as a test (`9569ceb`).

<details>
<summary>Show all 7 Low bugs (`XGS-SEC-05` to `XGS-SEC-12`)</summary>

In `XGS-SEC-10` (2.3 Low, CWE-14), `ResumeListener::close()` cleared the 256-bit resume secret with `std::fill`, which an optimizing compiler can legally omit as a dead store. I replaced it with `::explicit_bzero()`.

In `XGS-SEC-11` (2.1 Low, CWE-404), remote audio setup spawned `pactl` and waited with `WNOWAIT` without calling `waitpid`, leaving zombie `pactl` children until the server exited. I removed all `pactl` spawning and load/unload audio modules directly through `libpulse`.

In `XGS-SEC-12` (1.8 Low, CWE-391), `EventFd::drain()` looped while `n > 0 || errno == EINTR` without checking `n < 0`. A stale `EINTR` could spin the loop. I changed it to `n > 0 || (n < 0 && errno == EINTR)`.

In `XGS-SEC-05` (2.0 Low, CWE-403, CWE-772), starting with closed terminal inputs let a pipe reuse a low slot (`0..3`). That slot stayed closed in the helper, so it quit. I moved low pipes above slot 3 before starting helpers (`95511fd`).

In `XGS-SEC-06` (2.0 Low, CWE-703, CWE-459), closing a terminal pipe like `xgshell stats <id> | head -n 1` killed the desktop app early and left sockets or SSH running. I ignored broken-pipe kills in the client and worker so cleanup runs (`4407bd3`).

In `XGS-SEC-08` (2.0 Low, CWE-476), the cursor reader checked size before checking for an empty buffer. An empty remote cursor could crash that session. I added an empty-buffer check first so it falls back to the normal arrow (`9569ceb`).

In `XGS-SEC-07` (1.0 Low, CWE-367), a local app editing your SSH config mid-launch could slip in a banned proxy. Anyone able to edit that file already has your login. I locked proxy, jump, and command rules directly on the real SSH launch (`9569ceb`).

</details>

## Security model and threat map

| Layer | Protection | Limits |
| --- | --- | --- |
| Login | System SSH handles keys, host checks, and encryption. XGshell disables password prompts, forwarding, and proxy shortcuts. | Trusts your SSH setup and known-hosts file. |
| Starting apps | Client calls one fixed server path. App names and flags travel as binary data with zero command shell. | Remote apps run under your normal remote account. |
| Screen and media | Every pixel, JPEG, audio, and resume frame checks headers and size caps before copying memory. Bad data ends the session. | A hacked server can show junk pixels or drop sound, while client memory stays safe. |
| Reconnect and audio | Resume sockets live in owner-only folders with peer user-ID checks, constant-time 256-bit tokens wiped with `explicit_bzero`, and 3-strike lockouts. Mic is off by default. | Apps running as root or your own user already own your desktop. |
| Memory and processes | Image buffers stay inside fixed pools and a 2 GiB cap. Linux `pidfd_open` guards child reaping against PID reuse, and Release builds enable PIE + full RELRO. | Big 4K windows still use real RAM up to the cap. |

| Threat | What happens | Defense |
| --- | --- | --- |
| Spoofing | A fake server or another local user tries to join your session. | Strict SSH host checks over the network and user-ID checks on local files. |
| Tampering | Someone edits pixels, input, or SSH rules mid-way. | SSH encrypts all traffic, and launch flags lock proxy and command rules. |
| Hidden errors | A session breaks silently with no clue why. | Clear error codes, color-coded logs, hints, and live stats track every drop. |
| Data leaks | Another user sees your screen, token, or logs. | Hidden private display with no open port, `explicit_bzero` token wipe, and owner-only folders. |
| Crashes or RAM abuse | Memory bombs, broken frames, or popup spam freeze your PC. | Hard size caps, safe unpacking, fixed pools, 2 GiB cap, and fast window cleanup. |
| Extra access | Breaking into a command shell or another user account. | Zero shell calls anywhere, strict path checks, and link-proof file opens. |

## How I tested security

I ran every security test on a 4-core Linux PC with live memory and math checkers on.

My attack suite (`xgshell-bench-security`) passed all 5 parts. I sent 50,000 broken messages across video, audio, and resume frames (49,576 blocked, 0 crashes). I sent 18 LZ4, Zstd, and JPEG memory bombs (0 leaked bytes). I also tested 6 credit tricks, 32 SSH and path tricks, and 4 symlink and quota tricks.

I ran all 27 Debug tests and all 28 ASan+UBSan tests (including new spatial-grid and 4-strip region JPEG tests). Static analysis checks showed zero errors, and a 2.1M random fuzzer across input readers found zero crashes, math errors, or leaks.

All 6 live crash tests pass too. I tested odd window sizes, 50 churning popups, stuck keys, one-way drops, and forced kills with zero leftover apps or files. Split Release checks proved zero Qt and zero OpenGL in `xgshell-server`, and confirmed PIE and full RELRO on both final binaries.

<details>
<summary>Run my security test suite yourself</summary>

```sh
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
../build-asan/xgshell-bench-security
```

</details>

See [README.md](../../README.md), my [branch report](../GOYSHELL-REPORT.md), my [speed walkthrough](../BENCHMARK-WALKTHROUGH.md), and our [security policy](../../SECURITY.md).
