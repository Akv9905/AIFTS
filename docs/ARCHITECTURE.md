# AIFTS Architecture Documentation

**Adaptive Intelligent File Transfer System Using Dynamic TCP/UDP Protocol Selection and Real-Time Network Condition Monitoring with Performance Optimization**

---

## 1. High-Level Component Architecture

AIFTS separates core socket I/O, reliable protocol engines, telemetry monitoring, adaptive decision making, analytics, and GUI presentation into strict modular layers:

```
+-------------------------------------------------------------------------+
|                       Applications & Interfaces                         |
|  aifts_dashboard (Dear ImGui/SDL2)  |  aifts_client  |  aifts_server    |
+-------------------------------------------------------------------------+
|                        Orchestration & Analytics                        |
|  TransferClient   |   TransferEngine   |   MetricsCollector (CSV/CPU)   |
+-------------------------------------------------------------------------+
|                         Intelligence & Telemetry                        |
|  AdaptiveEngine (Scoring, Hysteresis, Cooldown, Log) |  NetworkMonitor  |
+-------------------------------------------------------------------------+
|                        File & Session Management                        |
|  ChunkReader / ChunkWriter (.part random access)     |  SessionManager  |
+-------------------------------------------------------------------------+
|                         Transport Implementations                       |
|  TcpTransport (Framed TCP Stream)  |  UdpTransport (RUDP SACK + AIMD)   |
+-------------------------------------------------------------------------+
|                         Cross-Platform Sockets                          |
|  TcpSocket / TcpListener / UdpSocket / SocketAddress (POSIX + Winsock)  |
+-------------------------------------------------------------------------+
```

---

## 2. Directory & Module Map

- **`include/common/` & `src/common/`**
  - `types.hpp`: `TransferMode` (`TCP_ONLY`, `UDP_ONLY`, `ADAPTIVE`), `TransportProtocol` (`TCP`, `UDP`), `TransferState`, `NetworkQuality`, `TransferConfig`, `TransferProgress`, `Status`, `Result<T>`.
  - `protocol.hpp/.cpp`: Endian-safe network-byte-order codec (`TcpFrameHeader`, `UdpPacketHeader`, IEEE 802.3 CRC-32).
  - `sha256.hpp/.cpp`: Zero-dependency FIPS 180-4 streaming SHA-256 implementation (`Sha256::hashFile`).
  - `logger.hpp/.cpp`: Thread-safe ring-buffered logger consumed by CLI and GUI.
- **`include/network/` & `src/network/`**
  - `socket.hpp/.cpp`: Move-only RAII `TcpSocket`, `TcpListener`, `UdpSocket`, `SocketAddress`, `SIGPIPE` suppression, Winsock2 guards.
  - `tcp_transport.hpp/.cpp`: Framed chunked TCP upload/download (`UPLOAD_INIT`, `DOWNLOAD_INIT`, `DATA_CHUNK`, `PAUSE_SESSION`, `VERIFY_REQ`/`VERIFY_RESP`).
  - `udp_transport.hpp/.cpp`: Application-layer Reliable UDP (RUDP) with `DirectUdpChannel` (client) and `DemuxedUdpChannel` (server per-session demux).
  - `network_monitor.hpp/.cpp`: Background active UDP probe thread (`PROBE_PING`/`PROBE_PONG`) + passive byte/retransmission counters.
  - `netem_proxy.hpp/.cpp`: Userspace real-socket UDP impairment relay (`aifts_netem_proxy`) for loss, reordering, duplication, corruption, delay, jitter, and bandwidth caps.
- **`include/transfer/` & `src/transfer/`**
  - `chunk_manager.hpp/.cpp`: Buffered streaming `ChunkReader` & random-access `ChunkWriter` with received-packet bitmap and path-traversal sanitization (`sanitizeFilename`).
  - `session_manager.hpp/.cpp`: Persistent `transfer_id -> TransferSession` registry enabling multi-client concurrency, session resumption, and safe mid-transfer protocol switching.
  - `transfer_engine.hpp/.cpp`: Segmented orchestration across `TCP_ONLY`, `UDP_ONLY`, and `ADAPTIVE` modes with per-run `rusage` CPU & throughput metrics.
- **`include/adaptive/` & `src/adaptive/`**
  - `adaptive_engine.hpp/.cpp`: Configurable scoring engine (`scoreSnapshot`), hysteresis margin, evaluation cooldown, and full decision history log.
- **`include/analytics/` & `src/analytics/`**
  - `metrics_collector.hpp/.cpp`: Collects `TransferBenchmarkRecord`, aggregates `ModeAggregateStats`, and exports RFC 4180 CSV reports.
- **`include/client/`, `include/server/`, `src/client/`, `src/server/`**
  - `TransferClient`: Unified API managing connection lifecycle, background `NetworkMonitor`, `AdaptiveEngine`, `MetricsCollector`, and comparative benchmarks.
  - `TransferServer`: Multi-threaded TCP accept loop + single-socket UDP demultiplexer supporting concurrent clients and idempotent `FIN`/`PAUSE` retries.
- **`dashboard/`**
  - `DashboardApp`: Dear ImGui + SDL2 + OpenGL3 dark-themed desktop interface displaying real-time charts, file browser, adaptive controls, benchmark comparisons, and logs.

---

## 3. Binary Wire Protocol Design

All multi-byte fields are explicitly serialized in **big-endian network byte order** (never raw C++ struct casts).

### 3.1 TCP Frame Header (20 Bytes)
| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | `magic` | `0x41494654` (`"AIFT"`) |
| 4 | 2 | `type` | `TcpMsgType` (`HELLO`, `UPLOAD_INIT`, `DATA_CHUNK`, `PAUSE_SESSION`, `VERIFY_REQ`, etc.) |
| 6 | 2 | `flags` | Frame flags |
| 8 | 8 | `transfer_id` | 64-bit persistent transfer session ID |
| 16 | 4 | `payload_len` | Payload length in bytes (bounded at 16 MiB) |

### 3.2 Reliable UDP Packet Header (46 Bytes)
| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | `magic` | `0x41494654` (`"AIFT"`) |
| 4 | 1 | `version` | Protocol version (`1`) |
| 5 | 1 | `type` | `UdpPktType` (`SYN`, `SYN_ACK`, `DATA`, `ACK`, `FIN`, `FIN_ACK`, `PAUSE`, `PAUSE_ACK`, `PROBE_PING`, `PROBE_PONG`) |
| 6 | 2 | `flags` | `UDP_FLAG_RETRANSMIT`, `UDP_FLAG_LAST_PKT`, `UDP_FLAG_DOWNLOAD` |
| 8 | 8 | `transfer_id` | 64-bit session ID (used by server UDP demultiplexer) |
| 16 | 4 | `seq_num` | 0-based packet sequence within current segment |
| 20 | 4 | `ack_num` | Cumulative next expected `seq_num` |
| 24 | 8 | `sack_mask` | 64-bit Selective ACK bitmask for `ack_num + 1 + i` (`i = 0..63`) |
| 32 | 8 | `timestamp_us` | Monotonic microsecond send timestamp (echoed for RTT & Karn's rule) |
| 40 | 2 | `payload_len` | Datagram payload bytes (default `1400` B to avoid IP fragmentation) |
| 42 | 4 | `checksum` | IEEE 802.3 CRC-32 over header + payload |

---

## 4. Reliable UDP (RUDP) Mechanisms (`UdpTransport`)

1. **Handshake & Teardown**: `SYN`/`SYN_ACK` establishes segment bounds (`resume_offset`, `segment_bytes`, `sha256`); `FIN`/`FIN_ACK` (or `PAUSE`/`PAUSE_ACK`) ensures all chunks are written and verified before closing. Server `udpRecvLoop` answers duplicate `FIN`/`PAUSE` retries idempotently via `SessionManager` state.
2. **Sliding Window & SACK**: Sender maintains up to `max_cwnd <= 64` unacknowledged packets matching the 64-bit `sack_mask`. Receiver writes out-of-order validated packets directly to disk via `ChunkWriter::writeAt(base_offset + seq * pkt_size, ...)` and tracks duplicates with a compact bitset.
3. **Adaptive RTO (RFC 6298 + Karn's Algorithm)**:
   - `RTTVAR = 0.75 * RTTVAR + 0.25 * |SRTT - R|`
   - `SRTT = 0.875 * SRTT + 0.125 * R`
   - `RTO = clamp(SRTT + max(5 ms, 4 * RTTVAR), udp_min_rto_ms, udp_max_rto_ms)`
   - Retransmitted packets (`send_count > 1`) are excluded from RTT sampling (Karn's rule); timeouts back off RTO by `1.5x`.
4. **Fast Retransmit & AIMD Congestion Control**:
   - Slow start doubles `cwnd` until `ssthresh`; congestion avoidance increments `cwnd += newly_acked / cwnd`.
   - 3 duplicate cumulative ACKs (with non-zero SACK gaps) trigger immediate retransmission of `cum_ack` and halve `cwnd`/`ssthresh`.

---

## 5. Network Monitoring & Measured vs. Estimated Separation

`NetworkMonitor` uses a dedicated UDP probe socket (`PROBE_PING`/`PROBE_PONG`) decoupled from transfer data sockets so active monitoring continues uninterrupted during both TCP and UDP transfers.

| Metric | Measured Field (`NetworkSnapshot`) | Estimated Field (`NetworkSnapshot`) |
|---|---|---|
| Latency | `measured_rtt_ms`, `measured_min_rtt_ms`, `measured_max_rtt_ms` | `estimated_srtt_ms` (EWMA $\alpha=0.125$) |
| Packet Loss | `measured_probe_loss_pct` (lost/sent over sliding window) | `estimated_loss_pct` (blended probe + RUDP retx EWMA) |
| Jitter | `measured_jitter_ms` ($\lvert \text{RTT}_i - \text{RTT}_{i-1} \rvert$) | `estimated_jitter_ms` (RFC 3550 $J = J + (\lvert D \rvert - J)/16$) |
| Throughput | `measured_throughput_mbps` (actual bytes/window when active) | `estimated_bandwidth_mbps` (EWMA capacity estimate) |
| Retransmissions | `measured_retransmissions`, `measured_packets_sent` | `estimated_retrans_rate_pct` |

---

## 6. Adaptive Protocol Selection & Safe Boundary Switching

`AdaptiveEngine` computes transparent `tcp_score` and `udp_score` in `[0, 100]`:
- **Clean links** (low loss $\le 0.5\%$, low jitter): UDP scores higher (`~94` vs `~74`) due to lower framing overhead and direct window control.
- **High loss ($\ge 1.5\%$), high jitter ($\ge 20\text{ ms}$), or high retransmission rate ($\ge 2.5\%$):** UDP is heavily penalized and TCP receives a resilience bonus, shifting selection cleanly to TCP.
- **Oscillation Prevention:** Switching mid-transfer requires both:
  1. Elapsed time since last switch $\ge$ `min_evaluation_interval_ms` (default `1500 ms`), and
  2. `candidate_score - current_score >= hysteresis_margin` (default `12.0`).
- **Safe Boundary Switching (`TransferEngine`)**:
  - Active sockets are **never** converted in-place between TCP and UDP.
  - Transfers proceed in checkpointed segments (`adaptive_segment_bytes`, default `512 KiB`).
  - At segment completion (`PAUSE_SESSION`/`PAUSE`), all prior chunks are flushed at exact byte offset `offset`. If `AdaptiveEngine` selects the alternate protocol, the next segment resumes on the corresponding transport (`TcpSocket` or `UdpSocket`) carrying the **same `transfer_id` and `resume_offset`**.
  - On the final segment (`offset == file_size`), full-file **SHA-256** verification validates the combined output file regardless of how many TCP/UDP switches occurred.
