# Security policy

> Experimental branch by `constantines` with `GenTheFrog`.

Found a security bug? Email us privately first so we can fix it before it goes public.

## Report a bug

Email `GenTheFrog18@proton.me` (`GenTheFrog`) or `bubzkey@protonmail.com` (`constantines`).

Tell us four things.

- Branch or commit (`main` or `goyshell`)
- What broke
- How to trigger it
- What an attacker can actually do

We reply in 7 days. Once we verify the bug, we patch it with a test and credit you unless you want to stay anonymous.

## Scope

We fix bugs in network parsing, compression, memory limits, SSH checks, local session files, cleanup, and window drawing.

Remote apps run under your normal remote login. XGshell is not a sandbox. Problems in your own SSH config, weak keys, or other apps running as your user are outside XGshell.

Past bugs and fixes are in [docs/security/SECURITY-REPORT.md](docs/security/SECURITY-REPORT.md).
