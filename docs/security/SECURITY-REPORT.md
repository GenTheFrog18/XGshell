# XGshell security audit (`goyshell`)

> Experimental branch by `constantines` with `GenTheFrog`.

We found and fixed 9 real bugs on `goyshell`. Zero bugs stay open. Full code review and 2.15 million+ attack and fuzz tests found zero RCE or ACE flaws.

Scores use [FIRST CVSS v4.0](https://www.first.org/cvss/v4.0/specification-document) based on actual tested impact. None have public CVE IDs (`None`).

## Security model

| Layer | Protection | Limits |
| --- | --- | --- |
| Login | SSH handles keys, host checks, and encryption. XGshell turns off password prompts, forwarding, and proxy tricks. | Trusts your SSH setup and known-hosts file. |
| App launch | Client calls one fixed server path. App names and args go as binary data with no shell. | Remote apps run as your normal remote user, not a sandbox. |
| Screen data | Every message checks headers, size caps, text, and pixel bounds before any memory copy. Bad data ends the session. | A hacked server can show junk pixels or disconnect, not corrupt client memory. |
| Private files | Remote display has no open network port and uses a random token. Local sockets live in owner-only folders and check caller UID. | Other apps running as root or your own user already own your desktop. |
| Memory caps | Buffers stay inside fixed pools and a 2 GiB user cap. Binaries ship with standard memory hardening on. | Big 4K windows still use real RAM up to the cap. |

## Threat model

| Threat | What happens | Defense |
| --- | --- | --- |
| Spoofing | Fake server or another local user tries to join your session. | Strict SSH host checks over the network and UID checks on local sockets. |
| Tampering | Someone edits pixels, input, or SSH config mid-way. | SSH encrypts all traffic, and CLI flags lock proxy and command options on launch. |
| Hidden errors | Session breaks silently with no trace. | Typed error codes, clean logs, and live stats track every drop. |
| Data leaks | Another user sees your screen, token, or logs. | No open display ports, random session token, and owner-only folders. |
| Crashes or RAM abuse | Zip-bombs, bad frames, or popup spam freeze your PC. | Hard size caps, safe unpacking, fixed memory pools, 2 GiB cap, and fast window cleanup. |
| Extra access | Breaking into a shell or another user account. | No shell calls anywhere, strict path checks, and safe link-proof file opens. |

## Attacker positions

| Attacker | Reach | Defense |
| --- | --- | --- |
| Person on Wi-Fi or internet | Can drop packets to slow or kill the link. | SSH encryption and strict host keys block spying and fake servers. |
| Other user on same PC | Cannot reach your session. | Owner-only folders, private sockets, UID checks, and no open display ports. |
| Logged-in remote user | Can send bad messages to the server (already has SSH access). | Strict input checks, safe scroll math, clean path checks, and memory caps. |
| Hacked remote server or app | Can send bad pixels, sizes, or update bursts after you connect. | Exact size and bounds checks before copies, clamped popup math, and overlap-safe screen planning. |
| App running as your user | Already owns your desktop and SSH keys. Could race configs or close pipes. | Locked SSH launch flags, broken-pipe ignore, and safe handle setup. |

## Bug status and scores

All 9 bugs are fixed and tested. None have public CVE IDs (`None`).

| Bug | Trigger and impact | Score and CWE | Status |
| --- | --- | --- | --- |
| **XGS-SEC-01** Bad launch path | Remote user slipped `..` or control bytes past path check (same SSH user) | **5.3 (Medium)** CWE-22, CWE-20 | Fixed |
| **XGS-SEC-03** Scroll overflow | Remote user sent min 32-bit scroll value and aborted server input handler | **5.3 (Medium)** CWE-190 | Fixed |
| **XGS-SEC-02** Popup math overflow | Hacked server sent huge popup coords, aborting client or misplacing popup | **5.1 (Medium)** CWE-190 | Fixed |
| **XGS-SEC-04** Popup memory growth | Rapid popup open-close grew tracking list over long sessions | **5.1 (Medium)** CWE-400 | Fixed |
| **XGS-SEC-09** Overlapping boxes | Specific 6-box redraw skipped merge and dropped the session | **5.1 (Medium)** CWE-670, CWE-754 | Fixed |
| **XGS-SEC-05** Low handle clash | Starting with closed stdio left helper pipe closed so helper exited | **2.0 (Low)** CWE-403, CWE-772 | Fixed |
| **XGS-SEC-06** Broken pipe exit | Closing a pipe killed client before removing its socket or SSH child | **2.0 (Low)** CWE-703, CWE-459 | Fixed |
| **XGS-SEC-08** Null cursor crash | Missing cursor pixels from display caused a single-session crash | **2.0 (Low)** CWE-476 | Fixed |
| **XGS-SEC-07** SSH config race | Local writer edited SSH config in millisecond gap before launch | **1.0 (Low)** CWE-367 | Fixed |

## Fixes

After all 9 fixes, our attack suite (50,000 mutated frames, 15 zip-bombs, 6 credit attacks, 32 SSH injection tests, 4 local quota tests) and 2.1 million fuzz runs passed with zero crashes and zero leaks.

- **XGS-SEC-01** blocks `..`, double slashes, trailing slashes, and control bytes on launch paths.
- **XGS-SEC-03** checks scroll bounds before math and tracks totals in 64-bit numbers.
- **XGS-SEC-02** subtracts popup offsets in 64-bit math and clamps them to screen limits.
- **XGS-SEC-04** removes closed windows right away. Soak test stays at 0.000 KiB growth per update.
- **XGS-SEC-09** was caught by our 2.1M fuzzer. Fixed the loop index after each merge and added a 6-box test.
- **XGS-SEC-05** moves internal pipe handles above handle 3 before starting child helpers.
- **XGS-SEC-06** ignores broken-pipe signals in the client and worker so shutdown cleans up.
- **XGS-SEC-08** checks for a null cursor pixel buffer and falls back to the default cursor.
- **XGS-SEC-07** locks proxy, jump, host-command, local-command, and remote-command flags on the real SSH command line.

No shell calls and strict bounds checks kept every bug away from memory corruption and RCE. We run the security suite before every merge.
