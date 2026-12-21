# XGshell live stats and Debug HUD

> How I watch speed, network delay, and memory using the live corner HUD or `xgshell stats`.

You can inspect a live session in two zero-overhead ways:

1. Press `Ctrl+Alt+D` (or pass `--hud`, or toggle **Show debug HUD** in the tray) for a small frosted pill in the top-right corner of the remote window. A green, amber, or red dot shows link health next to `GPU/CPU | ping ms | upd/s | draw ms | KiB/s`. When both the HUD and `--damage-overlay` are off, the client skips stats polling and skips creating a `QPainter` on GPU frames.
2. Pass `--damage-overlay` to see crisp green boxes around changed screen regions. Boxes merge parallel video strips into one clean outline, deduplicate in place during 60 fps video, and clear automatically after 200 ms on both GPU and CPU.
3. Run `xgshell stats` in another terminal for full per-second numbers with color-coded health highlights on TTYs (honoring `NO_COLOR` and `--no-color`).

```sh
xgshell stats SESSION_ID [--jsonl] [--once] [--no-color]
```

Each check reads over a local socket once per second and adds zero network traffic. Closing `xgshell stats` never stops your remote app. `--jsonl` stays pure JSON with zero color codes. Missing values show as `n/a` (or `null` in `--jsonl`). Unit suffixes are `_us` (microseconds), `_ms` (milliseconds), `_s` (seconds), and `_B` (bytes).

## Quick health check

I start with these four lines to spot lag, bad Wi-Fi, or memory issues in 10 seconds. On a color terminal, healthy values show green, rising wait shows amber, and trouble shows red.

| What to watch | Healthy | Trouble sign | What it means |
| --- | --- | --- | --- |
| `heartbeat_rtt_ms` and `heartbeat_timeouts` | Steady ping, `0` timeouts | Spiking ping or `> 0` timeouts | Wi-Fi lag or dropped packets |
| `pending_age_us` and `transfer_timeouts` | Small wait, `0` timeouts | Growing wait or `> 0` timeouts | Link is full or paused |
| `lz4_decode_ms` and `qt_commit_ms` | Under `2 ms` on small edits | Over `15 ms` on every edit | Your desktop CPU is busy |
| `reserved_B` and `peak_reserved_B` | Drops back when windows close | Climbs nonstop while idle | Heavy windows or memory pressure |

## Counter fields

| Field | Meaning |
| --- | --- |
| `session`, `state`, `stopping` | Session ID, state (`running`, `stopping`, `failed`), and stop flag (`0` or `1`). |
| `uptime_us`, `worker_first_commit_us` | Time since start and time until first window appeared. |
| `interval_s` | Seconds since the last stats line. |
| `rx_protocol_B`, `tx_protocol_B` | Total XGshell bytes read and sent over SSH (without SSH headers). |
| `rx_protocol_B_s`, `tx_protocol_B_s` | Current read and send speed in bytes per second. |
| `full`, `region`, `updates_s` | Full frames shown, partial edits shown, and updates per second. |
| `raw_B`, `encoded_B`, `raw_over_encoded` | Raw pixel bytes vs sent bytes and shrink ratio (`10` means 10x smaller). |
| `lz4_raw_B`, `lz4_encoded_B` | Raw vs compressed bytes for compressed updates. |
| `pending`, `pending_encoded_B`, `pending_age_us` | Active transfer flag (`0` or `1`), size, and wait time. |
| `credit_outstanding_B`, `credit_available_B` | Send budget currently used vs free. |
| `reserved_B`, `peak_reserved_B` | Current and peak client image memory. |
| `rejected`, `canceled`, `discarded` | Refused, stopped, or dropped updates. |
| `transfer_timeouts` | Updates that timed out before finishing. |
| `heartbeat_attempts`, `heartbeat_timeouts` | Ping checks sent every 15 seconds and how many timed out. |
| `refresh_requests`, `refresh_pending` | Manual `Ctrl+Shift+F5` redraws sent and still waiting. |
| `remote_warnings`, `remote_error_code` | Server warnings and last server error (`0` none, `1` to `13` mark framing, version, feature, state, memory, display, launch, drop, timeout, finish, input, internal, or capture errors). |
| `failure_code` | Client error (`0` none, `1` start, `2` format, `3` network, `4` remote timeout, `5` display timeout, `6` first-image timeout, `7` stop timeout, `8` remote error, `9` memory limit, `10` local error, `11` cleanup error). |

## Timing fields

Each timer prints `total`, `n` (last 128 samples), `last`, `avg`, `p50`, `p95`, `p99` (100+ samples), and `max` in milliseconds.

| Timer | What it measures |
| --- | --- |
| `heartbeat_rtt_ms` | Round-trip time for 15-second SSH ping checks. |
| `admission_ms` | Wait from offer to memory reserve and accept (near `0 ms` on fast small edits). |
| `assembly_ms` | Time from first piece arriving to finished image check. |
| `lz4_decode_ms` | Time spent unpacking a compressed update. |
| `qt_commit_ms` | Time spent copying pixels into your local window. |
| `refresh_commit_ms` | Full wait time for a manual `Ctrl+Shift+F5` redraw. |

## Limits and exit codes

Stats cannot read raw network ping (`network_rtt_ms`), key-to-screen lag (`input_commit_ms`, `physical_display_ms`), or server clocks (`server_capture_ms`, `server_encode_ms`). Those stay `n/a` or `null`.

If `xgshell stats` cannot find your session, run `xgshell status SESSION_ID` under the same Linux user. The session may still be starting or already closed. Exit `0` means clean stop. Exit `1` means the session ended or access failed. Exit `2` means bad flags.

Other docs are [README.md](../README.md), my [branch report](GOYSHELL-REPORT.md), my [speed walkthrough](BENCHMARK-WALKTHROUGH.md), and my [security audit](security/SECURITY-REPORT.md).
