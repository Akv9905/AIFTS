# Adaptive Intelligent File Transfer System (AIFTS)

**Adaptive Intelligent File Transfer System Using Dynamic TCP/UDP Protocol Selection and Real-Time Network Condition Monitoring with Performance Optimization**

A modular C++20 socket programming project featuring independent framed TCP and Reliable UDP (RUDP) file transfer transports, real-time active/passive network telemetry (`NetworkMonitor`), scoring-based protocol selection with hysteresis (`AdaptiveEngine`), performance benchmarking with CSV export (`MetricsCollector`), a Dear ImGui + SDL2 desktop monitoring dashboard, and a comprehensive 23-test Google Test suite.

---

## Project Architecture

```
include/
  common/      Types, thread-safe Logger, wire-protocol codec, FIPS 180-4 SHA-256
  network/     Cross-platform sockets, TcpTransport, UdpTransport (RUDP), NetworkMonitor, UdpImpairmentProxy
  transfer/    ChunkReader/ChunkWriter, SessionManager, segmented TransferEngine
  adaptive/    AdaptiveEngine (scoring, hysteresis, cooldown, decision history)
  analytics/   MetricsCollector (CPU usage, throughput, loss, CSV export)
  client/      High-level TransferClient API
  server/      Multi-threaded TransferServer (concurrent TCP + demultiplexed UDP)
src/           C++20 implementations + CLI executables (aifts_server, aifts_client, aifts_netem_proxy)
dashboard/     Dear ImGui + SDL2 + OpenGL3 dark-themed desktop dashboard (aifts_dashboard)
tests/         Google Test unit & integration suites across Phases 1–8
transfers/     Default storage, downloads, and CSV performance reports
scripts/       Automated multi-condition CLI benchmark runner
docs/          ARCHITECTURE.md and PERFORMANCE_REPORT.md
```

---

## Prerequisites & Build

### Dependencies
- **C++20 compiler** (`clang++`, `g++`, or MSVC)
- **CMake >= 3.20** and **Ninja** (or `make`)
- **SDL2** & **OpenGL** (for `aifts_dashboard`; CMake automatically fetches SDL2 if absent)
- **Google Test v1.15.2** & **Dear ImGui v1.91.8** (automatically fetched via CMake `FetchContent` if not pre-installed)

### Configure & Build All Targets (CLI + Dashboard + Tests)

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DAIFTS_BUILD_DASHBOARD=ON -DAIFTS_BUILD_TESTS=ON
cmake --build build
```

To build only CLI binaries & tests without GUI:

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DAIFTS_BUILD_DASHBOARD=OFF
cmake --build build
```

### Run All Unit & Integration Tests

```bash
ctest --test-dir build --output-on-failure
```

---

## Execution Guide

### 1. Desktop Dashboard (GUI)

```bash
./build/aifts_dashboard
```
Inside the dashboard you can either click **Start Local Server** or enter the IP/port of a remote `aifts_server`, monitor live Measured vs. Estimated network graphs, upload/download files with SHA-256 verification, inspect `AdaptiveEngine` scores & decision logs, tune hysteresis/thresholds live, run the TCP vs. UDP vs. Adaptive benchmark suite, and export CSV reports.

### 2. Transferring Files Between Two Separate Machines

On **Machine A (Server)** (replace ports if needed; ensure TCP `9000` and UDP `9001` are open in firewall):

```bash
./build/aifts_server --bind 0.0.0.0 --tcp-port 9000 --udp-port 9001 --storage transfers/server_storage
```

On **Machine B (Client)** (replace `<SERVER_IP>` with Machine A's LAN/WAN IP):

```bash
# List files on server
./build/aifts_client --host <SERVER_IP> --port 9000 --list

# Adaptive upload (auto-selects TCP or UDP & adapts at safe chunk boundaries)
./build/aifts_client --host <SERVER_IP> --port 9000 --mode adaptive --upload ./sample.bin

# Force TCP-only or UDP-only transfer
./build/aifts_client --host <SERVER_IP> --port 9000 --mode tcp --upload ./sample.bin
./build/aifts_client --host <SERVER_IP> --port 9000 --mode udp --download sample.bin --out ./downloaded.bin

# Monitor real-time network telemetry (Measured vs Estimated) for 10 seconds
./build/aifts_client --host <SERVER_IP> --port 9000 --monitor 10

# Run TCP vs UDP vs Adaptive benchmark suite and export CSV
./build/aifts_client --host <SERVER_IP> --port 9000 --benchmark ./sample.bin --csv transfers/performance_report.csv
```

### 3. Simulating Impaired Networks for Testing

**Cross-Platform (macOS / Linux without root) via `aifts_netem_proxy`**:

```bash
# Terminal 1: Start server
./build/aifts_server --bind 127.0.0.1 --tcp-port 9000 --udp-port 9001

# Terminal 2: Start real-socket UDP impairment proxy (5% loss, 25ms delay, 15ms jitter, 10% reorder)
./build/aifts_netem_proxy --listen-port 9101 --target-host 127.0.0.1 --target-port 9001 \
    --loss 0.05 --delay-ms 25 --jitter-ms 15 --reorder 0.10

# Terminal 3: Connect client directing UDP traffic through proxy port 9101
./build/aifts_client --host 127.0.0.1 --port 9000 --udp-port 9101 --mode adaptive --upload ./sample.bin
```

**Linux Kernel `tc netem` (affects both TCP and UDP on `lo` or `eth0`)**:

```bash
# Example: 5% loss, 40ms +/- 15ms delay
sudo tc qdisc add dev lo root netem loss 5% delay 40ms 15ms
# Remove impairment when finished
sudo tc qdisc del dev lo root
```

**Automated Multi-Condition Benchmark Script**:

```bash
./scripts/benchmark_compare.sh
```

---

## Incremental Phase Summary

- **Phase 1 — CMake & Basic TCP/UDP Sockets**: Cross-platform RAII `TcpSocket`, `TcpListener`, `UdpSocket`, big-endian wire codec with CRC-32, concurrent `TransferServer`, `TransferClient`, `test_phase1_sockets` (5/5 passed).
- **Phase 2 — Chunk-Based TCP & UDP Transfer**: Streaming `ChunkReader`, random-access `ChunkWriter` with path sanitization, `SessionManager`, `TcpTransport`, `UdpTransport`, `test_phase2_chunk_transfer` (4/4 passed).
- **Phase 3 — Reliable UDP & SHA-256 Integrity**: Pure C++20 FIPS 180-4 `Sha256`, 64-bit SACK bitmask, 3-dup-ACK fast retransmit, RFC 6298 RTO with Karn's rule, AIMD congestion control, `UdpImpairmentProxy`, `test_phase3_rudp_integrity` (4/4 passed).
- **Phase 4 — Real-Time Network Monitoring**: Dedicated-socket active `PROBE_PING`/`PROBE_PONG` loop, RFC 3550 jitter, sliding-window loss, passive throughput/retransmission tracking, explicit Measured vs. Estimated fields, `test_phase4_network_monitor` (3/3 passed).
- **Phase 5 — Adaptive Protocol Selection Engine**: Configurable scoring, hysteresis margin, cooldown interval, decision history logging, safe chunk/segment boundary switching in `TransferEngine` preserving `transfer_id` and `file_offset`, `test_phase5_adaptive_engine` (2/2 passed).
- **Phase 6 — Performance Optimization & Analytics**: Burst ACK draining, buffered I/O, `rusage` CPU accounting, `MetricsCollector`, mode aggregation, RFC 4180 CSV export, `test_phase6_analytics_perf` (1/1 passed).
- **Phase 7 — Dear ImGui Desktop Dashboard**: Dark-themed SDL2 + OpenGL3 GUI (`aifts_dashboard`) with live charts, file browser, remote listing, adaptive controls, benchmark runner, CSV export, and log viewer.
- **Phase 8 — Integration Testing & Documentation**: 9-condition matrix tests, 20 MiB large file tests, blackout & disconnect/resume tests, 6-client concurrency test (`test_phase8_integration`, 4/4 passed), [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), and [docs/PERFORMANCE_REPORT.md](docs/PERFORMANCE_REPORT.md).
