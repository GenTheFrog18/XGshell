# Security policy

> I maintain `goyshell` (`constantines`) as my experimental branch with `GenTheFrog`.

Found a security bug? Email `GenTheFrog` or me privately first so we can fix it before it goes public.

## Report a bug

Email `GenTheFrog18@proton.me` (`GenTheFrog`) or me at `bubzkey@protonmail.com` (`constantines`).

Include four short details.

- Branch or commit (`main` or `goyshell`)
- What broke
- How to trigger it
- What an attacker can actually do

I aim to reply within 7 days. Once I confirm the bug, I fix it with a test and credit you unless you want to stay anonymous.

## Scope

I fix bugs in network parsing, compression, memory limits, SSH checks, local session files, cleanup, and window drawing.

Remote apps run under your normal remote login. XGshell is not a sandbox. Problems in your own SSH config, weak keys, or other apps running as your user sit outside XGshell.

See [README.md](README.md) and my full [security audit](docs/security/SECURITY-REPORT.md) for past fixes.
