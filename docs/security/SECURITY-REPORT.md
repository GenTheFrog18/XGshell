# XGshell security audit (`goyshell`)

> My full security audit (`constantines`) for `GenTheFrog`, comparing `main` against `goyshell`.

I read every C++ file by hand and threw 2.15 million+ attacks and random fuzz tests at XGshell under live memory checkers. I found 9 real bugs and fixed all 9 with automated tests. Zero bugs let anyone take over your PC or run their own code (zero RCE or ACE).

| Severity | Found | Fixed | Notes |
| --- | ---: | ---: | --- |
| Critical / High | 0 | 0 | No remote code takeover or memory hijack found |
| Medium | 5 | 5 | Path checks, scroll and popup math, RAM growth, box overlap |
| Low | 4 | 4 | Helper pipes, clean exit, empty cursor, SSH config timing |

I scored every bug with [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document) based on actual tested impact. None have public CVE IDs (`None`).

## What `main` did vs what I fixed

I closed real gaps across five parts of XGshell.

First, I checked SSH login and remote app paths. `main` already ran one fixed server command with no shell, yet app paths allowed `..` jumps and hidden bytes. A local app could also edit your SSH config right between XGshell's check and real login. I blocked dots, messy slashes, and hidden bytes on every app path (`d579b71`), and I locked all proxy and command rules on the real SSH launch (`9569ceb`).

Second, I audited message parsing and memory limits. `main` checked fields in separate places and kept closed window IDs in RAM forever. I moved checks to one front door before touching memory (`95511fd`) and deleted closed windows right away on both sides (`f451f61`). My 2.1M random fuzzer also caught a 6-box overlap bug in the screen planner, and I patched that loop counter (`9569ceb`).

Third, I checked window, scroll, and cursor math. `main` used 32-bit math for scroll steps and popup spots, and it read remote cursors with no empty-buffer check. I added limit checks first, moved scroll and popup math to 64-bit bounds (`f451f61`, `d579b71`), and added an empty-cursor fallback (`9569ceb`).

Fourth, I tested helper startup and sudden exits. In `main`, closed terminal pipes could break a helper on start or kill the desktop app before cleanup ran. I moved low helper pipes to safe slots above 3 (`95511fd`) and ignored broken-pipe kills in the desktop app so cleanup always finishes (`4407bd3`).

Fifth, I hardened the binaries. `main` pulled desktop packages into one build without extra memory-safety compile flags. I split the build so `xgshell-server` ships with zero Qt packages, and I turned on strict compile and memory guards on both programs (`95511fd`).

## Findings summary

All 9 bugs are fixed and backed by automated tests.

| Bug | What happens to you | Score and CWE | Status |
| --- | --- | --- | --- |
| **XGS-SEC-01** Messy app path | Logged-in user slipped `..` or hidden bytes past path check (same account) | **5.3 (Medium)** CWE-22, CWE-20 | Fixed (`d579b71`) |
| **XGS-SEC-03** Huge scroll number | Logged-in user sent an extreme scroll step and stopped that server session | **5.3 (Medium)** CWE-190 | Fixed (`f451f61`) |
| **XGS-SEC-02** Huge popup position | Hacked server sent extreme popup positions, stopping client or hiding popup | **5.1 (Medium)** CWE-190 | Fixed (`d579b71`) |
| **XGS-SEC-04** Popup RAM growth | Rapid popup open-close slowly grew memory during long sessions | **5.1 (Medium)** CWE-400 | Fixed (`f451f61`) |
| **XGS-SEC-09** Overlapping boxes | Specific 6-box redraw sent overlapping boxes and dropped the session | **5.1 (Medium)** CWE-670, CWE-754 | Fixed (`9569ceb`) |
| **XGS-SEC-05** Closed helper pipe | Starting with closed terminal pipes broke a helper channel so it quit | **2.0 (Low)** CWE-403, CWE-772 | Fixed (`95511fd`) |
| **XGS-SEC-06** Sudden pipe close | Closing a terminal pipe ended the client early before cleaning up files | **2.0 (Low)** CWE-703, CWE-459 | Fixed (`4407bd3`) |
| **XGS-SEC-08** Empty mouse cursor | Remote display sending an empty cursor image could crash that session | **2.0 (Low)** CWE-476 | Fixed (`9569ceb`) |
| **XGS-SEC-07** SSH config timing gap | Local app editing your SSH config mid-launch bypassed XGshell's own check | **1.0 (Low)** CWE-367 | Fixed (`9569ceb`) |

## Bug details and fixes

I put the 5 Medium bugs first. The 4 Low bugs sit inside the expandable section below.

In `XGS-SEC-01` (5.3 Medium, CWE-22, CWE-20), a logged-in user could send paths like `/usr/bin/../../../tmp/app` or hidden newline bytes past the launch check. It never ran a shell and stayed inside their own login. I changed the check to inspect every path piece and block dots, double slashes, end slashes, and hidden bytes (`d579b71`).

In `XGS-SEC-03` (5.3 Medium, CWE-190), sending the lowest 32-bit scroll number (`-2147483648`) overflowed math when flipped and stopped that server session under checks. No memory broke. I added limit checks before math and moved scroll totals to 64-bit numbers (`f451f61`).

In `XGS-SEC-02` (5.1 Medium, CWE-190), a hacked server could send opposite positions (`-2000000000` and `2000000000`) for a window and its popup. Subtracting them overflowed 32-bit math and stopped the client under checks or hid the popup off-screen with zero memory damage. I switched popup math to 64-bit numbers and clamped popups to safe screen bounds (`d579b71`).

In `XGS-SEC-04` (5.1 Medium, CWE-400), closed window IDs stayed in memory forever, so heavy popup use slowly grew RAM over hours. I deleted closed window entries right away on both sides (`f451f61`). Memory growth over 1,500 updates is now 0.000 KiB per update.

In `XGS-SEC-09` (5.1 Medium, CWE-670, CWE-754), my 2.1M random fuzzer hit a 6-box layout where merging early boxes pushed two crossing boxes past the loop counter. That sent overlapping boxes and dropped the session with zero memory damage. I updated the loop counter after each merge and added that exact 6-box layout as a permanent test (`9569ceb`).

<details>
<summary>Show all 4 Low bugs (`XGS-SEC-05` to `XGS-SEC-08`)</summary>

In `XGS-SEC-05` (2.0 Low, CWE-403, CWE-772), starting XGshell with closed terminal inputs could let a pipe reuse a low slot (`0..3`) that stayed closed in the helper, making it quit right away. I moved low pipes above slot 3 before starting helpers (`95511fd`).

In `XGS-SEC-06` (2.0 Low, CWE-703, CWE-459), closing a terminal pipe (like `xgshell stats <id> | head -n 1`) killed the desktop app before it deleted its socket or stopped SSH. I ignored broken-pipe kills in the desktop app and worker so cleanup always runs (`4407bd3`).

In `XGS-SEC-08` (2.0 Low, CWE-476), the cursor reader checked cursor size before checking for an empty pixel buffer, which could crash that session. I added an empty-buffer guard first so it falls back cleanly to the normal arrow (`9569ceb`).

In `XGS-SEC-07` (1.0 Low, CWE-367), a local app able to edit your SSH config between XGshell's check and launch could slip in a banned proxy rule. Anyone able to edit that file already has your local login. I locked proxy, jump, and command rules directly on the real SSH launch (`9569ceb`).

</details>

## Security model and threat map

| Layer | Protection | Limits |
| --- | --- | --- |
| Login | System SSH handles keys, host checks, and encryption. XGshell disables password prompts, forwarding, and proxy shortcuts. | Trusts your SSH setup and known-hosts file. |
| Starting apps | Client calls one fixed server path. App names and flags travel as binary data with zero command shell. | Remote apps run under your normal remote account. |
| Screen and media | Every pixel, JPEG, audio, and resume frame checks headers and size caps before copying memory. Bad data ends the session. | A hacked server can show junk pixels or drop sound, while client memory stays safe. |
| Reconnect and audio | Resume sockets live in owner-only folders with peer user-ID checks, constant-time 256-bit tokens, and 3-strike lockouts. Mic is off by default. | Apps running as root or your own user already own your desktop. |
| Memory caps | Image buffers stay inside fixed pools and a 2 GiB user cap. Release programs ship with memory-safety guards on. | Big 4K windows still use real RAM up to the cap. |

| Threat | What happens | Defense |
| --- | --- | --- |
| Spoofing | A fake server or another local user tries to join your session. | Strict SSH host checks over the network and user-ID checks on local files. |
| Tampering | Someone edits pixels, input, or SSH rules mid-way. | SSH encrypts all traffic, and launch flags lock proxy and command rules. |
| Hidden errors | A session breaks silently with no clue why. | Clear error codes, cleaned logs, and live stats track every drop. |
| Data leaks | Another user sees your screen, token, or logs. | Hidden private display with no open port, random token, and owner-only folders. |
| Crashes or RAM abuse | Memory bombs, broken frames, or popup spam freeze your PC. | Hard size caps, safe unpacking, fixed pools, 2 GiB cap, and fast window cleanup. |
| Extra access | Breaking into a command shell or another user account. | Zero shell calls anywhere, strict path checks, and link-proof file opens. |

| Attacker | Reach | Defense |
| --- | --- | --- |
| Person on Wi-Fi or internet | Can drop packets to slow or cut your connection. | SSH encryption and strict host keys block spying and fake servers. |
| Other user on same PC | Cannot reach your XGshell session. | Owner-only folders, private sockets, user-ID checks, and no open display ports. |
| Logged-in remote user | Can send bad messages to the server (already has SSH access). | Strict input checks, safe scroll math, clean path checks, and memory caps. |
| Hacked remote server or app | Can send bad pixels, sizes, or update bursts after connect. | Exact size checks before copies, clamped popup math, and overlap-safe boxes. |
| App running as your user | Already owns your desktop and SSH keys. Could race configs or close pipes. | Locked SSH launch flags, safe broken-pipe handling, and safe pipe setup. |

## How I tested security

I ran every security test on a 4-core Linux PC with live memory and math checkers turned on.

My attack suite (`xgshell-bench-security`) passed all 5 parts under live memory checkers. I sent 50,000 broken network messages including audio, quality, and resume frames (49,576 blocked, 0 crashes), 18 LZ4, Zstd, and JPEG memory bombs (0 leaked bytes), 6 credit and slot tricks, 32 SSH and launch path tricks, and 4 symlink, folder-rights, and 2 GiB cap tricks.

I also ran all 28 Debug tests and all 28 memory-checked tests (including audio codec and jitter, hybrid JPEG video, and reconnect handover), plus a 2.1M random fuzzer across input readers. Zero crashes, zero math errors, and zero XGshell memory leaks appeared.

All 6 live crash tests also pass. I tested odd window sizes, 50 churning popups, stuck keys, one-way drops, and sudden forced kills with zero leftover apps or files. Split Release binary checks proved zero Qt and zero OpenGL libraries in `xgshell-server`.

<details>
<summary>Run my security test suite yourself</summary>

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
../build-asan/xgshell-bench-security
```

</details>

Other docs are [README.md](../../README.md), my [branch report](../GOYSHELL-REPORT.md), my [speed walkthrough](../BENCHMARK-WALKTHROUGH.md), and our [security policy](../../SECURITY.md).
