# XGshell live stats

Watch live speed, data, and memory for a running session.

```sh
xgshell stats SESSION_ID [--jsonl] [--once]
```

The worker keeps fixed counters and the last 128 timing samples. Each check reads over a local socket once per second. It adds zero network traffic. Closing `xgshell stats` never stops your app. Missing values show as `n/a` (or `null` in `--jsonl`). Suffixes show units (`_us` microseconds, `_ms` milliseconds, `_s` seconds, `_B` bytes).

## Counter fields

| Field | Meaning |
| --- | --- |
| `session`, `state`, `stopping` | Session ID, state (`running`, `stopping`, `failed`), and stop flag (`0` or `1`). |
| `uptime_us`, `worker_first_commit_us` | Time since start and time until first window showed up. |
| `interval_s` | Seconds since the last line. |
| `rx_protocol_B`, `tx_protocol_B` | Total XGshell bytes read and sent over SSH (without SSH header bytes). |
| `rx_protocol_B_s`, `tx_protocol_B_s` | Current read and send speed in bytes per second. |
| `full`, `region`, `updates_s` | Full frames shown, partial edits shown, and updates per second. |
| `raw_B`, `encoded_B`, `raw_over_encoded` | Raw pixel bytes vs wire bytes and shrink ratio (`10` means 10x smaller). |
| `lz4_raw_B`, `lz4_encoded_B` | Raw vs compressed bytes for compressed updates. |
| `pending`, `pending_encoded_B`, `pending_age_us` | Active transfer flag (`0` or `1`), size, and wait time. |
| `credit_outstanding_B`, `credit_available_B` | Transfer budget used vs free. |
| `reserved_B`, `peak_reserved_B` | Current and peak client image memory. |
| `rejected`, `canceled`, `discarded` | Refused, stopped, or dropped updates. |
| `transfer_timeouts` | Updates that hit a timeout. |
| `heartbeat_attempts`, `heartbeat_timeouts` | Ping checks sent every 15 seconds and how many timed out. |
| `refresh_requests`, `refresh_pending` | Manual `Ctrl+Shift+F5` redraws sent and still waiting. |
| `remote_warnings`, `remote_error_code` | Server warnings and last server error code (`0` means none, `1` to `13` mark framing, version, feature, state, memory, display, launch, drop, timeout, finish, input, internal, or capture errors). |
| `failure_code` | Client error (`0` none, `1` start, `2` format, `3` network, `4` remote timeout, `5` display timeout, `6` first-image timeout, `7` stop timeout, `8` remote error, `9` memory limit, `10` local error, `11` cleanup error). |

## Timing fields

Each timer prints `total`, `n` (up to 128 samples), `last`, `avg`, `p50`, `p95`, `p99` (100+ samples), and `max` in milliseconds.

| Timer | What it measures |
| --- | --- |
| `heartbeat_rtt_ms` | Round-trip time for 15-second SSH ping checks. |
| `admission_ms` | Wait from offer to memory reserve and accept (near `0 ms` on fast small edits). |
| `assembly_ms` | Time from first piece arriving to finished image check. |
| `lz4_decode_ms` | Time spent unpacking a compressed update. |
| `qt_commit_ms` | Time spent copying pixels into the local window. |
| `refresh_commit_ms` | Full wait time for a manual `Ctrl+Shift+F5` redraw. |

## Limits and exit codes

Stats cannot measure raw network ping (`network_rtt_ms`), key-to-monitor lag (`input_commit_ms`, `physical_display_ms`), or server clocks (`server_capture_ms`, `server_encode_ms`). Those stay `n/a` or `null`.

If `xgshell stats` says session not found, run `xgshell status SESSION_ID` under the same Linux user. The session may still be starting or already closed. Exit `0` means clean stop. Exit `1` means the session ended or access failed. Exit `2` means bad flags.
