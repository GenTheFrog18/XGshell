# XGshell 1.0.0

Release on `main`. Native x86-64 client and server packages for Linux Mint 22.3, Ubuntu 24.04, Debian 13, Arch Linux, and CachyOS, plus automated source fallback installers (`install-client.sh`, `install-server.sh`).

Compared with earlier development builds, graphical quality defaults to lossless, playback defaults to off and automatic reconnect defaults to off. To request the former settings use `--quality=auto --sound=opus --reconnect=300`. Mic, damage overlay, HUD and verbose diagnostics remain opt-in. Renderer, display sizing, lossless codec selection and resize retain their automatic behavior. CLI additions include `xgshell check DEST`, `xgshell list`, and role-specific build identity (`xgshell --version`, `/usr/libexec/xgshell-server --version`). Native packages and source installers share package-manager ownership.

Known limitations include unrestricted initial XFixes extraction (D10), capacity-dependent recovery deadline checks (D41), profile fallback (D21/D49), temporal shadow correctness after rejected or canceled updates, limited comparative algorithm evidence and unavailable server metrics. Virtual audio routing shares a user audio service. See [security history](docs/security/SECURITY-REPORT.md).

## Dependencies and notices

The packages rely on system OpenSSH, Qt 6, X11, Xvfb, Openbox, xauth, OpenGL, LZ4, Zstd, libjpeg-turbo, PulseAudio and Opus as applicable. Consult distribution copyright and license records for each dependency.
