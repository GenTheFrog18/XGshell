# XGshell security audit (`goyshell`)

> Full security report by `constantines` for `GenTheFrog`, comparing `main` against `goyshell`.

We checked every code file by hand and ran 2.15 million+ attack and random stress tests under strict memory checkers. Nine real bugs turned up, and all nine are fixed and tested. Zero bugs let an attacker take over your PC or run their own code (zero RCE or ACE).

Scores use [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document) based on actual tested impact. None have public CVE IDs (`None`).

## What `main` did vs what `goyshell` does

Every fix on `goyshell` closed a real gap across five parts of the app.

First, look at SSH login and starting remote apps. `main` already used one fixed remote command with no shell. It also checked your SSH settings before connecting. Still, two holes sat open. The app-path check let `..` folder jumps and hidden newline bytes slip through. Also, a local app could edit your SSH config file right between the check and the real login. That tiny gap could slip a banned proxy or command rule past XGshell. `goyshell` blocked dots, messy slashes, and hidden bytes on every app path (`d579b71`). It also locked all proxy and command rules right on the real SSH launch (`9569ceb`).

Second, look at incoming messages and memory limits. `main` checked many messages in separate spots. It also kept closed window IDs in memory forever. When an app opened and closed lots of popups, RAM slowly went up. `goyshell` checks every message once at the front door before touching memory (`95511fd`). It also deletes closed window IDs right away on both sides (`f451f61`). When we added the multi-box screen planner, our 2.1M random fuzzer caught a loop bug. That bug could skip an overlapping box pair and drop the session. Fixing the loop counter closed it (`9569ceb`).

Third, look at window and mouse math. `main` used small 32-bit numbers for popup spots and scroll steps. It also read remote cursor pixels with no empty-buffer check. Extreme numbers from a bad peer could overflow the math or crash that session. `goyshell` checks scroll limits first and uses big 64-bit math with safe screen bounds (`f451f61`, `d579b71`). It also skips empty cursor buffers cleanly (`9569ceb`).

Fourth, look at starting helpers and clean exits. In `main`, starting XGshell with closed terminal pipes could break a helper pipe so it quit right away. Closing a terminal pipe on your PC could also kill the desktop app before cleanup ran. `goyshell` moves low pipes to safe slots before starting helpers (`95511fd`). It also ignores broken-pipe kills in the desktop app so cleanup always runs (`4407bd3`).

Fifth, look at how the programs are built. `main` built without extra memory-safety compile guards. It also pulled desktop graphics packages into the same build. `goyshell` builds the remote server with zero desktop graphics packages. It also turns on strict build checks and memory guards on both programs (`95511fd`).

## Security model

| Layer | Protection | Limits |
| --- | --- | --- |
| Login | Your installed SSH handles keys, host checks, and encryption. XGshell turns off password prompts, forwarding, and proxy shortcuts. | Trusts your SSH setup and known-hosts file. |
| Starting apps | Client calls one fixed server path. App names and options go as binary data with no command shell. | Remote apps run under your normal remote user account. |
| Screen data | Every message checks headers, size caps, text, and exact pixel sizes before copying memory. Bad data ends the session. | A hacked server can show junk pixels or drop the session, while client memory stays safe. |
| Private files | Remote display has no open network port and uses a random token. Local session files live in owner-only folders that check your user ID. | Other apps running as root or your own user already own your desktop. |
| Memory caps | Image buffers stay inside fixed pools and a 2 GiB user cap. Release programs ship with memory-safety guards on. | Big 4K windows still use real RAM up to the cap. |

## Threat model

| Threat | What happens | Defense |
| --- | --- | --- |
| Spoofing | A fake server or another local user tries to join your session. | Strict SSH host checks over the network and user-ID checks on local files. |
| Tampering | Someone edits pixels, input, or SSH rules mid-way. | SSH encrypts all traffic, and launch flags lock proxy and command rules. |
| Hidden errors | A session breaks silently with no clue why. | Clear error codes, cleaned logs, and live stats track every drop. |
| Data leaks | Another user sees your screen, token, or logs. | Hidden private display with no open port, random token, and owner-only folders. |
| Crashes or RAM abuse | Memory bombs, broken frames, or popup spam freeze your PC. | Hard size caps, safe unpacking, fixed memory pools, 2 GiB cap, and fast window cleanup. |
| Extra access | Breaking into a command shell or another user account. | Zero shell calls anywhere, strict path checks, and link-proof file opens. |

## Attacker positions

| Attacker | Reach | Defense |
| --- | --- | --- |
| Person on Wi-Fi or internet | Can drop packets to slow or cut your connection. | SSH encryption and strict host keys block spying and fake servers. |
| Other user on same PC | Cannot reach your XGshell session. | Owner-only folders, private sockets, user-ID checks, and no open display ports. |
| Logged-in remote user | Can send bad messages to the server (already has normal SSH access). | Strict input checks, safe scroll math, clean path checks, and memory caps. |
| Hacked remote server or app | Can send bad pixels, sizes, or update bursts after you connect. | Exact size and bounds checks before copies, clamped popup math, and overlap-safe boxes. |
| App running as your user | Already owns your desktop and SSH keys. Could race configs or close pipes. | Locked SSH launch flags, safe broken-pipe handling, and safe pipe setup. |

## Findings summary

All 9 bugs are fixed and backed by automated tests. None have public CVE IDs (`None`).

| Bug | What happens to you | Score and CWE | Status |
| --- | --- | --- | --- |
| **XGS-SEC-01** Messy app path | Logged-in user slipped `..` or hidden characters past path check (same account) | **5.3 (Medium)** CWE-22, CWE-20 | Fixed (`d579b71`) |
| **XGS-SEC-03** Huge scroll number | Logged-in user sent extreme scroll input and stopped that server session | **5.3 (Medium)** CWE-190 | Fixed (`f451f61`) |
| **XGS-SEC-02** Huge popup position | Hacked server sent extreme popup coords, stopping client or misplacing popup | **5.1 (Medium)** CWE-190 | Fixed (`d579b71`) |
| **XGS-SEC-04** Popup RAM growth | Rapid popup open-close slowly grew memory during long sessions | **5.1 (Medium)** CWE-400 | Fixed (`f451f61`) |
| **XGS-SEC-09** Overlapping boxes | Specific 6-box screen redraw sent overlapping boxes and dropped the session | **5.1 (Medium)** CWE-670, CWE-754 | Fixed (`9569ceb`) |
| **XGS-SEC-05** Closed helper pipe | Starting with closed terminal pipes broke a helper channel so it quit | **2.0 (Low)** CWE-403, CWE-772 | Fixed (`95511fd`) |
| **XGS-SEC-06** Sudden pipe close | Closing a terminal pipe ended the client early before cleaning up files | **2.0 (Low)** CWE-703, CWE-459 | Fixed (`4407bd3`) |
| **XGS-SEC-08** Empty mouse cursor | Remote display returning an empty cursor image could crash that session | **2.0 (Low)** CWE-476 | Fixed (`9569ceb`) |
| **XGS-SEC-07** SSH config timing gap | Local app editing your SSH config mid-launch bypassed XGshell's own check | **1.0 (Low)** CWE-367 | Fixed (`9569ceb`) |

## What each bug did and how we fixed it

**XGS-SEC-01 (5.3 Medium, CWE-22, CWE-20)** let a logged-in remote user send messy paths like `/usr/bin/../../../tmp/app` or hidden newline bytes past the launch check. It never ran a shell and stayed inside their own SSH login. `goyshell` now checks every path piece and blocks dots, double slashes, end slashes, and hidden bytes (`d579b71`).

**XGS-SEC-03 (5.3 Medium, CWE-190)** happened when a bad client sent the lowest 32-bit scroll number (`-2147483648`). Flipping its sign overflowed the number and stopped that server session under memory checks. No memory broke. `goyshell` checks scroll limits before math and tracks totals in 64-bit numbers (`f451f61`).

**XGS-SEC-02 (5.1 Medium, CWE-190)** happened when a hacked server sent huge opposite spots (`-2000000000` and `2000000000`) for a window and its popup. Taking the difference overflowed 32-bit math. That stopped the client under memory checks or put the popup off-screen with zero memory damage. `goyshell` uses 64-bit math and keeps popups inside safe screen bounds (`d579b71`).

**XGS-SEC-04 (5.1 Medium, CWE-400)** happened because closed window IDs stayed in memory forever. An app opening and closing lots of popups slowly used more RAM over hours. `goyshell` deletes closed windows right away on both sides (`f451f61`). Over 1,500 updates, memory growth is 0.000 KiB per update.

**XGS-SEC-09 (5.1 Medium, CWE-670, CWE-754)** was caught live by our 2.1M random fuzzer. When an app drew 6 boxes in one specific order, merging early boxes shifted two crossing boxes past the loop counter. The screen planner sent overlapping boxes, and the receiver dropped that session with zero memory damage. `goyshell` updates the loop counter after each merge and tests that exact 6-box layout (`9569ceb`).

**XGS-SEC-05 (2.0 Low, CWE-403, CWE-772)** happened when XGshell started with its normal terminal inputs closed. A pipe could reuse a low slot (`0..3`) that stayed closed in the helper, so the helper quit right away. `goyshell` moves low pipes to safe slots above 3 first (`95511fd`).

**XGS-SEC-06 (2.0 Low, CWE-703, CWE-459)** happened when closing a terminal pipe (like `xgshell stats <id> | head -n 1`) killed the desktop app right away. It had no time to delete its socket file or stop SSH. `goyshell` ignores broken-pipe kills in the desktop app and worker so cleanup always runs (`4407bd3`).

**XGS-SEC-08 (2.0 Low, CWE-476)** happened because the cursor reader checked cursor size before reading pixels, with no empty-buffer check. An empty cursor from the remote display would crash that session. `goyshell` checks for an empty buffer first and falls back to the normal arrow cursor (`9569ceb`).

**XGS-SEC-07 (1.0 Low, CWE-367)** sat in the tiny gap between checking your SSH config file and starting SSH. A local app able to edit your SSH config could sneak in a banned proxy or command rule during that gap. Anyone who can edit your SSH config already has your local login. `goyshell` locks all proxy, jump, and custom command rules right on the real SSH launch (`9569ceb`).

## How we tested security

Every test ran on a 4-core Linux PC with live memory and math checkers turned on.

Our attack suite (`xgshell-bench-security`) passed all 5 parts. Part 1 sent 50,000 broken network messages at both sides (49,576 blocked, 0 crashes). Part 2 sent 15 huge memory bombs (all blocked, 0 leaked bytes). Part 3 tried 6 transfer-credit and slot-flood tricks (all blocked). Part 4 tried 32 SSH host, app-path, and config tricks (all blocked). Part 5 tried fake folder links, open folder rights, huge local messages, and going past the 2 GiB cap (all blocked).

We also ran a 2.1M random fuzzer across all 7 input readers. That run caught `XGS-SEC-09` live. After the fix, all 2.1M runs finished with zero crashes, zero math errors, and zero leaks.

All 6 live crash tests also pass. They check odd-size windows, 50 popups churning at once, stuck keys, one-way drops, and sudden forced kills with zero leftover apps or files. Static code checks found zero errors across 49 files. Binary checks confirmed zero desktop packages in the remote server and full memory guards on both programs.

Run the full memory-checked test suite and attack binary yourself outside the repo.

```sh
cmake -S . -B ../build-asan -DCMAKE_BUILD_TYPE=Debug -DXGSHELL_TEST_PRIVATE_DISPLAY=ON -DXGSHELL_SANITIZERS=ON -DXGSHELL_BUILD_BENCHMARKS=ON
cmake --build ../build-asan -j
ctest --test-dir ../build-asan --output-on-failure
../build-asan/xgshell-bench-security
```
