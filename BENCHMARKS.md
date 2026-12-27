# Measurement and benchmark records

The [branch report](docs/GOYSHELL-REPORT.md), [benchmark walkthrough](docs/BENCHMARK-WALKTHROUGH.md)
and [monitor trials](docs/monitor-verification.md) predate M8. Their workloads, revisions and
environment limits apply. Local Xvfb and loopback timings do not measure physical cross-host
input-to-display latency. The [measurement dictionary](docs/performance.md) distinguishes protocol
bytes, accepted objects and timing windows. M8 changes default quality and audio, so record flags
and endpoints when comparing runs. No new speed claims are made.

For controlled developer fixtures only, build the benchmark preset and review the walkthrough before running.

```sh
cmake --preset bench
cmake --build --preset bench
../build-bench/xgshell-bench-micro
../build-bench/xgshell-bench-e2e --client-bin ../build-bench/xgshell --server-bin ../build-bench/xgshell-server
```
