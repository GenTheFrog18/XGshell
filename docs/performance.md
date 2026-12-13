# Reading XGshell session statistics

[Start the monitor](../README.md#qa-quick-start-for-a-live-session) on the
client. The syntax is `xgshell stats SESSION_ID [--jsonl] [--once]`.
It works with an attached or detached worker from the updated client.
No new server version, extra listener, debug flag or probe traffic is needed.

## Interpreting a reading

The worker keeps fixed-size counters and sample rings from startup. Output is
opt-in. Each query copies a snapshot over the authenticated local socket. The
observer closes the connection, summarizes the data and prints it before
waiting about one second. Blocking output can lengthen the interval.
Concurrent monitors see the same history. Restarting the monitor resets its
rate baseline. There is no replay, automatic file rotation or persistent
worker log.

All elapsed times use the client's steady clock. The suffixes `_us`, `_ms`,
`_s` and `_B` indicate microseconds, milliseconds, seconds and bytes.
JSON Lines has one object per successful poll. Missing values are `null`
or `n/a` in the terminal. A zero duration can mean less than one microsecond.
Gauges are instantaneous, so polling can miss short peaks. Memory is read
separately just after the worker snapshot.

| Field | Meaning |
|---|---|
| `session`, `state`, `stopping` | Local session ID, current worker state (running, stopping or failed) and shutdown flag (0/1). Running reflects the last controller observation. Peer loss can take time to detect. |
| `uptime_us`, `worker_first_commit_us` | Time from worker initialization just before launch handoff to the snapshot, and to the first qualifying accepted image respectively. Includes SSH startup. Excludes the time to spawn the worker. |
| `interval_s` | Actual difference between successive worker uptimes. First reading and nonpositive intervals have no rates. |
| `rx_protocol_B`, `tx_protocol_B`, `rx_protocol_B_s`, `tx_protocol_B_s` | Cumulative bytes read from and written to the SSH child, and differences per interval in bytes/second. Includes XGshell framing and control data. Excludes SSH headers, encryption overhead, TCP retransmits and unrelated interface traffic. |
| `full`, `region`, `updates_s` | Cumulative accepted full images and region updates across windows. One region transfer may contain several rectangles. Rate is their combined change per second. Qt may combine paints. Display FPS is unknown. |
| `raw_B`, `encoded_B`, `raw_over_encoded` | Cumulative decoded and transmitted media payload lengths of accepted images, and raw bytes divided by encoded bytes, including raw fallback. A ratio of 2 means half the payload bytes. Undefined before the first accepted byte. |
| `lz4_raw_B`, `lz4_encoded_B` | The corresponding byte totals for accepted LZ4 transfers only, including compressed block framing in the encoded size. |
| `pending`, `pending_encoded_B`, `pending_age_us` | Client receive slot occupancy (0/1), total declared encoded size of that object and time since the worker created its job. Includes cursor jobs and time waiting for settlement. Zero when empty. Does not measure remaining bytes or server backlog. |
| `credit_outstanding_B`, `credit_available_B` | Bytes charged under the client transfer ledger and remaining negotiated capacity. Client credit returns may still be queued. Sender availability can differ. Returning credit does not establish image acceptance. |
| `reserved_B`, `peak_reserved_B` | Current and highest simultaneous charges in the client media reservation pool. Includes reserved capacity and retained GUI backing. Excludes untracked allocations, other processes and host quotas. Process RSS and PSS require separate tools. |
| `rejected`, `canceled`, `discarded` | Image offers rejected before admission, admitted images settled as canceled, and other admitted images finished without acceptance. These are separate outcomes. |
| `transfer_timeouts` | Jobs entering a deadline cancellation or timeout, once per job including cursors. Can overlap outcome counts. |
| `heartbeat_attempts`, `heartbeat_timeouts` | Challenges scheduled and those that reached their deadline. Compare attempts with the successful timer total. An outstanding or interrupted request has no successful timing. |
| `refresh_requests`, `refresh_pending` | Manual requests successfully queued and those still awaiting resolution. Compare requests with pending and matching accepted refreshes. Refused, invalidated or interrupted requests do not supply a latency. |
| `remote_warnings`, `remote_error_code` | Received protocol warning count and latest peer ERROR code (0 if absent). No warning text or SSH stderr is exported. |
| `failure_code` | Current client controller failure. 0 none, 1 bootstrap, 2 protocol, 3 transport, 4 peer timeout, 5 display timeout, 6 first-content timeout, 7 shutdown timeout, 8 remote, 9 resource, 10 local, 11 cleanup. |

Remote error codes are 1 framing, 2 version, 3 capabilities, 4 state,
5 resource, 6 display/window manager, 7 execution, 8 peer loss, 9 timeout,
10 settlement, 11 input, 12 internal and 13 capture capability.

## Timing summaries

Each series retains the most recent 128 completed observations of that stage.
`total` counts observations since launch and `n` is the retained count.
`last`, arithmetic `avg`, nearest-rank `p50`, `p95`, `p99` and `max` are in
milliseconds. p99 requires at least 100 samples. The other statistics require
one. Small samples are descriptive only. Successive windows overlap, so
do not average their percentiles or count repeated rows as new observations.

| Timer | Local measurement boundaries |
|---|---|
| `heartbeat_rtt_ms` | Controller tick scheduling PING to the receive tick of its timely matching PONG, including local queues, SSH and peer service. The loop timestamps have scheduling granularity. Default interval is 15 seconds after negotiation or a valid reply. |
| `admission_ms` | Image job creation after offer validation through successful local queuing of ADMIT, including GUI preparation and buffer reservation. |
| `assembly_ms` | First delivered chunk data through validated END, including waits between chunks. Excludes the wait for the first chunk. |
| `lz4_decode_ms` | Local decompression call for successfully accepted LZ4 images. Raw transfers contribute no sample. |
| `qt_commit_ms` | After obtaining pixels through return of successful GUI commit, including backing copy and final checks. |
| `refresh_commit_ms` | After queuing the manual refresh request through Qt commit for the matching window, epoch and request ID. Includes remote work and both directions of transport. Excludes earlier GUI input queuing. |

Image metrics exclude cursors. Stage samples are recorded when a job finishes.
An admitted or fully assembled image can fail at a later stage. Missing,
late or unsuccessful completions never receive an invented zero latency.

## Limits and troubleshooting

- `network_rtt_ms` requires an independent network measurement. Ordinary
  input has no causal image identifier, so `input_commit_ms` is unavailable.
  Qt acceptance precedes physical display. `physical_display_ms` requires
  independent observation such as calibrated video.
- `server_capture_ms`, `server_encode_ms`, `server_queue_age_ms` and
  `superseded` require server instrumentation. The client cannot infer those
  values from a received frame or subtract the clocks of different hosts.
- A missing session can mean the first image has yet to arrive, a wrong ID,
  another login or runtime directory, an older worker or a closed session.
  Check `xgshell status "$id"` under the same login. Start a fresh session
  with the updated client for stats support. Keep socket permissions private.
- On worker disappearance, permission failure or query timeout the observer
  reports an error on stderr and exits 1. It cannot distinguish normal
  termination from connection failure after the socket disappears. The
  last row can miss a final timeout or failure. Check the controlling
  terminal for the actual outcome. Invalid usage exits 2. An interrupted
  monitor or successful single snapshot normally exits 0.
