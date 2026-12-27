# As-built architecture

Each application launch has a local worker and a per-session OpenSSH channel. The fixed command starts /usr/libexec/xgshell-server in stdio mode. The server supervises an isolated Xvfb display, Openbox and the application. It captures X11 surfaces, plans updates and sends bounded media transfers under protocol credit. The client presents Qt windows and returns input. Audio and session resumption are optional negotiated capabilities.

The client registry uses private per-user sockets and peer credentials for status, attach and measurements. Processes of the same user share this trust boundary. The monitor changes highlights locally. The check command uses a fixed diagnostic invocation over the existing SSH policy and a server Hello frame. It creates no application session.

## Code layout

The codebase uses a flat domain layout with zero numbered folders (`include/xgshell/` and `src/`).

| Folder | Role |
| --- | --- |
| `common/` | Process management (`pidfd`), shared `WorkPool`, memory quotas, POSIX helpers, terminal colors |
| `protocol/` | Wire v1 parser, credit ledger, LZ4/Zstd block codecs, SIMD JPEG codec |
| `transport/` | Hardened OpenSSH launcher and session state machine |
| `audio/` | Async `libpulse` capture/playback and Opus/lossless codecs |
| `server/` | Private Xvfb/Openbox supervisor, damage planner, SIMD pixel diff, capture |

See the historical [branch report](docs/GOYSHELL-REPORT.md), [security report](docs/security/SECURITY-REPORT.md) and [security policy](SECURITY.md). This summary describes the experimental branch and leaves the original architecture record intact.
