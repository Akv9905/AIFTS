# Build: Adaptive Intelligent File Transfer System Using Dynamic TCP/UDP Protocol Selection

## 1. Project Objective

Build a complete, modular C++ socket programming project titled:

**Adaptive Intelligent File Transfer System Using Dynamic TCP/UDP Protocol Selection and Real-Time Network Condition Monitoring with Performance Optimization.**

The objective is to develop an intelligent file transfer application that automatically selects TCP or UDP based on real-time network conditions to optimize file transfer performance while maintaining data integrity.

This must be a functional implementation, not just a UI prototype or simulated demonstration.

## 2. Technology Requirements

- Programming language: C++17 or C++20.
- Networking: TCP and UDP sockets.
- Build system: CMake.
- Operating system: Support macOS and Linux initially, with Windows portability where practical.
- File integrity: SHA-256.
- Concurrency: C++ threads and synchronization primitives.
- GUI: Dear ImGui or another lightweight C++ GUI framework, added after the networking engine is functional.
- Testing: Google Test or equivalent.

## 3. Core Functional Modules

### Module A: Client-Server Architecture

Create separate client and server applications.

Client:
- Connect to the server using an IP address and port.
- Select files for upload.
- Request files for download.
- Display transfer progress.
- Display selected transport protocol.

Server:
- Listen for incoming client requests.
- Accept multiple clients.
- Receive and store uploaded files.
- Serve requested downloads.
- Maintain transfer information.
- Handle connection failures gracefully.

### Module B: File Transfer Engine

Implement a chunk-based file transfer mechanism.

Requirements:
- Read files in binary mode.
- Divide files into configurable chunks.
- Assign sequence numbers to chunks.
- Transfer file metadata.
- Reconstruct files at the destination.
- Track transfer progress.
- Support large files without loading the entire file into memory.
- Verify file integrity using SHA-256.

### Module C: TCP Implementation

Implement a reliable TCP file transfer mechanism.

Features:
- TCP socket creation.
- Connection establishment.
- File metadata exchange.
- Chunk transmission.
- Complete data reception.
- Error handling.
- Transfer statistics.

### Module D: UDP Implementation

Implement a reliable application-layer transfer protocol over UDP.

Features:
- UDP socket communication.
- Sequence numbers.
- Acknowledgements (ACK).
- Sliding-window transmission.
- Timeout detection.
- Retransmission of lost chunks.
- Duplicate packet detection.
- Packet reordering and reconstruction.
- Basic congestion control.
- Transfer completion verification.

UDP must not be treated as inherently reliable. Implement the reliability mechanisms explicitly.

### Module E: Real-Time Network Monitoring

Create a NetworkMonitor component that continuously tracks:

1. Round-trip latency.
2. Packet loss percentage.
3. Throughput in Mbps.
4. Jitter.
5. Retransmission count.

Use active probes and transfer statistics to measure these values.

Display network measurements in real time.

Clearly distinguish measured values from estimated values.

### Module F: Adaptive Protocol Selection Engine

Create an AdaptiveEngine component.

It should evaluate network conditions and select the appropriate transport protocol.

Initial decision rules:

- High packet loss: Prefer TCP.
- Unstable network: Prefer TCP.
- Low packet loss and stable network: Consider UDP.
- High retransmission rate: Reconsider UDP.
- Changing network conditions: Re-evaluate protocol selection.

Implement configurable thresholds and a scoring-based decision mechanism.

Avoid unnecessary protocol switching by introducing hysteresis and a minimum evaluation interval.

Important:
- Do not attempt to convert an active TCP socket into UDP.
- Protocol selection must happen before a transfer session or at a safe chunk/session boundary.
- Maintain transfer IDs and file offsets when switching.
- Ensure the receiver knows which protocol and session are being used.

Every protocol decision must be logged with the network metrics and reason behind the decision.

### Module G: Performance Optimization

Implement:
- Configurable chunk sizes.
- UDP sliding-window optimization.
- Adaptive retransmission timeout.
- Buffered file I/O.
- Multithreaded client-server operations.
- Efficient memory management.
- Transfer throughput calculations.

### Module H: Performance Analytics

Compare TCP, UDP and Adaptive transfer modes.

Collect:
- Total transfer duration.
- Average throughput.
- Packet loss.
- Latency.
- Jitter.
- Retransmission count.
- CPU usage where available.
- File integrity verification.

Provide CSV export of performance measurements.

## 4. User Interface

After the core engine is operational, develop a professional desktop dashboard.

The interface should contain:

### Main Dashboard
- Server connection status.
- Client connection status.
- Current network condition.
- Selected protocol.
- Upload and download controls.

### Network Monitoring
- Live throughput graph.
- Latency graph.
- Packet loss indicator.
- Jitter measurement.
- Retransmission statistics.

### File Transfer Panel
- File selection.
- File name and size.
- Transfer progress bar.
- Current transfer speed.
- Estimated remaining time.
- Transfer completion status.

### Adaptive Engine Panel
- Current selected protocol.
- TCP/UDP selection reason.
- Network quality assessment.
- Protocol switching history.

### Performance Comparison
- TCP performance.
- UDP performance.
- Adaptive performance.
- Comparison graphs.
- Exportable CSV reports.

Use a modern, clean dark-themed interface.

The dashboard must display actual data collected from the C++ networking engine. Do not use hardcoded or randomly generated metrics.

## 5. Project Architecture

Use a modular directory structure:

include/
- client/
- server/
- network/
- transfer/
- adaptive/
- analytics/
- common/

src/
- client/
- server/
- network/
- transfer/
- adaptive/
- analytics/

tests/
dashboard/
transfers/
docs/

Separate declarations and implementations into header and source files.

Use appropriate classes, interfaces, error handling and documentation.

## 6. Testing Requirements

Test the application under the following conditions:

1. Stable network with minimal packet loss.
2. Network with 1% packet loss.
3. Network with 5% packet loss.
4. Network with high latency.
5. Network with high jitter.
6. Network with varying bandwidth.
7. Large file transfers.
8. Interrupted connections.
9. Multiple simultaneous clients.

Use network simulation tools such as Linux tc netem where available.

Verify that:
- Files are transferred correctly.
- UDP retransmission works.
- Missing chunks are detected.
- Adaptive protocol selection responds to network changes.
- SHA-256 checksums match.
- Performance statistics are based on actual measurements.

## 7. Development Instructions

Build this project incrementally.

PHASE 1:
Set up the CMake project and implement basic TCP and UDP client-server communication.

PHASE 2:
Implement chunk-based file transfer using TCP and UDP independently.

PHASE 3:
Implement UDP reliability mechanisms and file integrity verification.

PHASE 4:
Implement real-time network monitoring.

PHASE 5:
Implement the adaptive protocol selection engine.

PHASE 6:
Integrate performance optimization and analytics.

PHASE 7:
Develop the graphical dashboard.

PHASE 8:
Perform testing, debugging and documentation.

After completing each phase:
- Compile the project.
- Run relevant tests.
- Fix all errors.
- Explain the implemented components.
- Update README.md.
- Do not proceed with broken or untested modules.

## 8. Final Deliverables

Provide:

1. Complete C++ source code.
2. Modular project architecture.
3. CMake build configuration.
4. Functional TCP client-server implementation.
5. Functional reliable UDP implementation.
6. Adaptive protocol selection engine.
7. Real-time network monitoring.
8. Desktop monitoring dashboard.
9. Performance comparison graphs.
10. CSV performance reports.
11. Unit and integration tests.
12. Complete README with setup and execution instructions.
13. Architecture documentation.
14. Performance evaluation report.

## 9. Important Development Rules

- Do not generate placeholder implementations.
- Do not simulate network measurements.
- Do not hardcode protocol selection outcomes.
- Do not use Python as the main networking implementation.
- Keep the core networking logic in C++.
- Write clean, modular and maintainable code.
- Ensure file integrity and proper error handling.
- Explain important networking concepts in code comments.
- Make sure the application can actually transfer files between two separate machines.
- After completing each phase only go to the next phase after testing the previous phase which is already built.