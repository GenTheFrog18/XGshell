# Session measurements

Run `xgshell stats` in the client desktop session. The Qt window lists sessions that answered a
local status query. Use **Refresh** after starting or stopping an application. Enter the ID
manually if discovery reaches its limit of 256 directory entries, 32 candidate sockets or
1.2 seconds. The selector uses the private per-user runtime directory, exact session IDs,
socket permissions and peer credentials. Processes running as your user share this trust boundary.

The monitor never attaches or opens SSH. Local queries work alongside an attached terminal.
The worker publishes a session after accepting initial content. If the worker becomes unavailable,
the table clears, the plot breaks and polling continues. Switching sessions or resetting starts a
fresh measurement. Closing the monitor leaves both the session and its overlay state alone.

For terminal use, run `xgshell stats SESSION_ID [--once] [--jsonl] [--no-color]`. Redirected
output has no escape sequences. Stop live output with Ctrl+C. A first sample has session totals
and no interval rates. Use JSON Lines for recording beyond the GUI history limit.

## Reading the window

**History** selects 30, 60 or 300 seconds of plot and rate statistics. Rate means weight valid
intervals by their duration. P95 uses the nearest rank of the individual valid rates. The
stage rows instead show the latest observation and statistics for the worker's current ring.
The sample label gives retained count and total observations. Session counters continue through
observer resets. Blank summary cells indicate that a statistic does not apply.

**Pause plots** freezes the plotted view only. The table and sample collection continue.
**Export CSV** takes a snapshot when clicked, before the save dialog. It writes all retained
rows, including rows outside the visible time range, up to 300. The first and last elapsed
values give the retained range. A retained interval can start before that range. File writes
use a background task and atomic replacement. Nothing is uploaded or automatically recorded.

**Show damage** marks committed rectangles on all surfaces, including popups. The launch
flags `--show-damage` and `--damage-overlay` set the initial state. Disabling clears local marks.
Enabling affects subsequent commits. Highlights last 200 ms, with at most 512 marks per surface.
The worker acknowledges each explicit setting after application. Other monitors see it on
their next poll. Leave it off for baseline measurements because it adds local painting work.
The independent corner HUD remains available with `--hud` or Ctrl+Alt+D.

## Measurement dictionary

CSV schema 1 uses UTC ISO timestamps, decimal points and explicit units. Missing observations
appear as empty CSV cells, JSON nulls for unavailable derived fields and N/A in the UI. Legacy
raw counters retain their original values, including zero sentinels. Rates use differences in
worker monotonic uptime. Observer elapsed time is measured independently on the client.

| Fields | Producer, units and scope |
| --- | --- |
| `session`, `measurement`, `utc`, `elapsed_s` | Selected worker ID, observer UUID, sample completion time and monotonic seconds since selection or reset. |
| `truncated`, `extended` | Observer evicted earlier rows, and availability of the V1 snapshot extension, respectively. Older workers expose only the original read-only data. |
| `stale`, `gap`, `reset`, `ring_loss` | Poll failed, missing or invalid interval, counter regression, or more than 128 new observations in a timing ring between readings. No rate bridges failed polls, a nonpositive interval or an observer delay over 2.5 seconds. |
| `uptime_us`, `worker_first_commit_us` | Worker monotonic age and first accepted image time since worker initialization. Zero first-commit time means no recorded event. |
| `rx_protocol_B`, `tx_protocol_B` | Worker protocol traffic including control messages, excluding SSH and TCP overhead and local monitor queries. JSON rates use B/s. GUI and CSV use Mbps, calculated as B/s × 8 / 1,000,000. |
| `full`, `region`, `updates_s` | Accepted non-cursor graphical objects. Each region object may carry many rectangles. The rate counts objects per second, independent of display refresh. |
| `raw_B`, `encoded_B`, `raw_MB_s`, `encoded_MB_s` | Decoded and transferred payload sizes of the same accepted objects. Raw fallback contributes to both. MB uses 1,000,000 B. |
| `interval_ratio`, `session_ratio`, corresponding reduction percentages | Raw / encoded and 100 × (1 − encoded / raw), calculated from matching deltas or lifetime totals. Zero denominators are unavailable. Expansion gives negative reduction. |
| `compressed_raw_B`, `compressed_encoded_B` | All compressed objects. For script compatibility the old JSON names `lz4_raw_B`, `lz4_encoded_B` and `lz4_decode_ms` still cover all compressed codecs on this branch. |
| CSV codec prefixes `raw`, `lz4`, `zstd`, `zstd_delta`, `jpeg` | Worker counts accepted objects, raw bytes and encoded bytes by the actual offer codec. The CSV LZ4 prefix covers only LZ4. |
| `last_width_px`, `last_height_px`, `committed_rect_px` | Last accepted surface dimensions and sum of full image or rectangle areas over accepted objects. Repeated coverage counts again. Server strategy, reported union, read area, compared area and exact changed pixels are unavailable locally. |
| `requested_quality`, `profile_axis_px`, `profile_credit_B` | Launch quality 0 auto, 1 lossless, 2 video. Negotiated maximum axis and credit are limits. Actual codecs are counted separately. |
| `pending`, `pending_jobs`, `pending_encoded_B`, `pending_age_us` | Worker queue nonempty flag, current job count, encoded bytes and oldest age. Instantaneous gauges can miss short peaks. |
| `credit_outstanding_B`, `credit_available_B`, `reserved_B`, `peak_reserved_B` | Transfer ledger and tracked local reservation pool. Reservations exclude untracked process memory. MiB uses 1,048,576 B. |
| `failure_code`, `stopping`, `remote_error_code`, `remote_warnings` | Controller failure, stop flag, peer error and warning count at last observation. |
| `rejected`, `canceled`, `discarded`, `transfer_timeouts`, `heartbeat_attempts`, `heartbeat_timeouts`, `refresh_requests`, `refresh_pending` | Worker event counts, except pending refresh work which is a gauge. |
| `damage_enabled`, `damage_transitions` | Confirmed state and cumulative changes. Multiple changes between polls increment the counter without supplying their individual timestamps. |
| `playback_negotiated`, `mic_negotiated`, `playback_mode`, `configured_bitrate_bit_s` | Negotiated capabilities and playback configuration. Mode 1 Opus, 2 lossless. Target bitrate describes configuration. Buffer occupancy, underruns and drops are unavailable. |
| `last_playback_codec` | Last received playback frame type, 1 Opus, 2 Zstd delta PCM, 3 PCM16, 4 silence. This does not establish audibility. |

### Timing windows

The worker stores up to 128 microsecond observations per stage. Summaries report milliseconds,
the lifetime count and current window count. Nearest rank uses the element at one-based position
ceil(p × n / 100). JSON p99 requires at least 100 observations. Repeated snapshots overlap.
Never sum stage durations or average rolling percentiles to infer elapsed latency.

| Stage | Observation |
| --- | --- |
| Heartbeat RTT | Latest observed protocol challenge round trip, including peer processing and scheduling. |
| Admission | Offer to admission for completed transfer work with a recorded admission. |
| Assembly | First chunk to assembled payload when both timestamps exist. |
| Decode | Decode start to completion for accepted compressed objects. |
| Qt commit | Worker presentation commit duration for accepted objects. Physical display time and input latency are unavailable. |
| Refresh commit | Requested refresh start to accepted commit. |

Server capture, comparison, encoding and queue timings require remote instrumentation.
The monitor adds no remote messages. Run matched workloads before drawing performance conclusions.

## Troubleshooting

If the ID is missing, try `xgshell status SESSION_ID` under the same user and runtime directory.
The session may still be starting or may have closed. Terminal stats exit with 0 after a clean
stop, 1 on session loss or access failure and 2 for invalid arguments.

See the [monitor verification report](monitor-verification.md), [benchmark walkthrough](BENCHMARK-WALKTHROUGH.md)
and [branch report](GOYSHELL-REPORT.md).
