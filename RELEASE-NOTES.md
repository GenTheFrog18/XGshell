# M8 candidate 1.0.0-rc1

Internal verification only. Physical deployment and independent onboarding are pending. The owner selects the frozen revision. No public distribution is authorized by this document.

Compared with fe99e0f, graphical quality changes from auto to lossless, playback from Opus to off and automatic reconnect from 300 seconds to off. To request the former settings use `--quality=auto --sound=opus --reconnect=300`. Mic, damage overlay, HUD and verbose diagnostics remain opt-in. Renderer, display sizing, lossless codec selection and resize retain their automatic behavior. CLI additions include check, list and role-specific build identity. Native packages and source installers share package-manager ownership.

Known limitations include unrestricted initial XFixes extraction (D10), capacity-dependent recovery deadline checks (D41), profile fallback (D21/D49), temporal shadow correctness after rejected or canceled updates, limited comparative algorithm evidence and unavailable server metrics. Virtual audio routing shares a user audio service. See [security history](docs/security/SECURITY-REPORT.md).

## Rights and notices

No tracked project license was present at the baseline. Preserve contributor attribution and existing notices. Confirm distribution permission, license and required notices with the owner and contributors before publication. The packages rely on system OpenSSH, Qt 6, X11, Xvfb, Openbox, xauth, OpenGL, LZ4, Zstd, libjpeg-turbo, PulseAudio and Opus as applicable. Consult distro copyright and license records for each dependency. This inventory is not a completed license review.
