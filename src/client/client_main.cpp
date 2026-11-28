#include "client/transfer_client.hpp"
#include "common/logger.hpp"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>

namespace {

void printUsage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --host <ip/host>       Server hostname or IP (default: 127.0.0.1)\n"
              << "  --port <port>          Server TCP port (default: 9000)\n"
              << "  --udp-port <port>      Server UDP port (default: auto or standalone UDP)\n"
              << "  --mode <tcp|udp|adaptive> Transfer transport mode (default: adaptive)\n"
              << "  --chunk-size <bytes>      TCP chunk size in bytes (default: 65536)\n"
              << "  --udp-payload <bytes>     UDP datagram payload size (default: 1400)\n"
              << "  --segment-bytes <bytes>   Adaptive boundary check size (default: 524288)\n"
              << "  --upload <local_path>  Upload a file to the server\n"
              << "  --remote <name>        Remote filename override\n"
              << "  --download <name>      Download a file from the server\n"
              << "  --out <dest_path>      Local destination path for download\n"
              << "  --list                    List files available on the server\n"
              << "  --ping <count>            Run TCP and UDP RTT ping probes\n"
              << "  --monitor <seconds>       Display real-time measured vs estimated network metrics\n"
              << "  --benchmark <file_path>   Run TCP vs UDP vs Adaptive benchmark suite\n"
              << "  --csv <csv_path>          Export performance analytics CSV report\n"
              << "  --help                    Show this help message\n";
}

void printProgressLine(const aifts::TransferProgress& p) {
    double pct = p.completionRatio() * 100.0;
    std::cout << "\r[" << aifts::toString(p.active_protocol) << "] " << p.filename
              << " | " << std::fixed << std::setprecision(1) << pct << "% ("
              << aifts::formatBytes(p.bytes_transferred) << "/" << aifts::formatBytes(p.file_size)
              << ") | " << std::setprecision(2) << p.current_speed_mbps << " Mbps"
              << " | Retx: " << p.retransmissions << std::flush;
}

} // namespace

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    uint16_t tcp_port = 9000;
    uint16_t udp_port = 0;
    std::string mode = "adaptive";
    std::string upload_path;
    std::string download_name;
    std::string remote_name;
    std::string out_path;
    std::string benchmark_path;
    std::string csv_path;
    bool list_files = false;
    int ping_count = 0;
    int monitor_secs = 0;

    aifts::TransferConfig cfg;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            tcp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--udp-port" && i + 1 < argc) {
            udp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--mode" && i + 1 < argc) {
            mode = argv[++i];
        } else if (arg == "--chunk-size" && i + 1 < argc) {
            cfg.tcp_chunk_size = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--udp-payload" && i + 1 < argc) {
            cfg.udp_payload_size = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--segment-bytes" && i + 1 < argc) {
            cfg.adaptive_segment_bytes = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--upload" && i + 1 < argc) {
            upload_path = argv[++i];
        } else if (arg == "--remote" && i + 1 < argc) {
            remote_name = argv[++i];
        } else if (arg == "--download" && i + 1 < argc) {
            download_name = argv[++i];
        } else if (arg == "--out" && i + 1 < argc) {
            out_path = argv[++i];
        } else if (arg == "--list") {
            list_files = true;
        } else if (arg == "--ping" && i + 1 < argc) {
            ping_count = std::stoi(argv[++i]);
        } else if (arg == "--monitor" && i + 1 < argc) {
            monitor_secs = std::stoi(argv[++i]);
        } else if (arg == "--benchmark" && i + 1 < argc) {
            benchmark_path = argv[++i];
        } else if (arg == "--csv" && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (arg == "--help") {
            printUsage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            printUsage(argv[0]);
            return 1;
        }
    }

    if (ping_count == 0 && monitor_secs == 0 && !list_files &&
        upload_path.empty() && download_name.empty() && benchmark_path.empty()) {
        ping_count = 3;
    }

    aifts::TransferClient client(cfg);
    aifts::Status conn_st;
    if (mode == "udp" && udp_port != 0 && !list_files && ping_count == 0) {
        conn_st = client.connectUdpOnly(host, udp_port);
    } else {
        conn_st = client.connect(host, tcp_port, udp_port);
    }
    if (!conn_st) {
        std::cerr << "Connection failed: " << conn_st.message << "\n";
        return 1;
    }

    if (ping_count > 0) {
        for (int i = 1; i <= ping_count; ++i) {
            auto tcp_rtt = client.pingTcp();
            auto udp_rtt = client.pingUdp(static_cast<uint32_t>(i));
            std::cout << "Probe #" << i
                      << " | TCP RTT: " << (tcp_rtt ? std::to_string(tcp_rtt.value) + " ms" : "ERR")
                      << " | UDP RTT: " << (udp_rtt ? std::to_string(udp_rtt.value) + " ms" : "ERR")
                      << "\n";
        }
    }

    if (list_files) {
        auto files = client.listRemoteFiles();
        if (!files) {
            std::cerr << "List failed: " << files.status.message << "\n";
            return 1;
        }
        std::cout << "Server files (" << files.value.size() << "):\n";
        for (const auto& f : files.value) {
            std::cout << "  - " << f.filename << " (" << aifts::formatBytes(f.file_size) << ")\n";
        }
    }

    aifts::TransferMode tmode = aifts::TransferMode::ADAPTIVE;
    if (mode == "tcp") tmode = aifts::TransferMode::TCP_ONLY;
    else if (mode == "udp") tmode = aifts::TransferMode::UDP_ONLY;

    if (tmode == aifts::TransferMode::ADAPTIVE && (!upload_path.empty() || !download_name.empty())) {
        // Give active probes a short window to collect initial RTT/loss telemetry before selection.
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
    }

    if (!upload_path.empty()) {
        auto res = client.uploadFile(upload_path, tmode, remote_name, printProgressLine);
        std::cout << "\n";
        if (!res) {
            std::cerr << "Upload failed: " << res.status.message << "\n";
            return 1;
        }
        std::cout << aifts::toString(tmode) << " upload complete: tid=" << res.value.transfer_id
                  << " proto=" << aifts::toString(res.value.initial_protocol)
                  << "->" << aifts::toString(res.value.final_protocol)
                  << " switches=" << res.value.protocol_switches
                  << " bytes=" << res.value.bytes_transferred
                  << " throughput=" << std::fixed << std::setprecision(2) << res.value.avg_throughput_mbps << " Mbps"
                  << " sha256_ok=" << (res.value.sha256_verified ? "YES" : "NO")
                  << " retransmissions=" << res.value.retransmissions << "\n";
    }

    if (!download_name.empty()) {
        std::string dest = out_path.empty() ? ("transfers/client_downloads/" + download_name) : out_path;
        auto res = client.downloadFile(download_name, dest, tmode, printProgressLine);
        std::cout << "\n";
        if (!res) {
            std::cerr << "Download failed: " << res.status.message << "\n";
            return 1;
        }
        std::cout << aifts::toString(tmode) << " download complete -> " << dest
                  << " proto=" << aifts::toString(res.value.initial_protocol)
                  << "->" << aifts::toString(res.value.final_protocol)
                  << " switches=" << res.value.protocol_switches
                  << " bytes=" << res.value.bytes_transferred
                  << " throughput=" << std::fixed << std::setprecision(2) << res.value.avg_throughput_mbps << " Mbps"
                  << " sha256_ok=" << (res.value.sha256_verified ? "YES" : "NO") << "\n";
    }

    if (monitor_secs > 0) {
        for (int s = 0; s < monitor_secs; ++s) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            auto snap = client.networkMonitor().sampleNow();
            std::cout << "[Monitor " << (s + 1) << "s] " << snap.summaryString() << "\n";
        }
    }

    if (!benchmark_path.empty()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        auto bres = client.runBenchmarkSuite(benchmark_path, "cli_benchmark", printProgressLine);
        std::cout << "\n";
        if (!bres) {
            std::cerr << "Benchmark failed: " << bres.status.message << "\n";
            return 1;
        }
        std::cout << "\n=== Performance Comparison ===\n";
        for (const auto& r : bres.value) {
            std::cout << std::left << std::setw(10) << aifts::toString(r.mode)
                      << " | Proto=" << aifts::toString(r.final_protocol)
                      << " | Dur=" << std::fixed << std::setprecision(2) << r.duration_ms << " ms"
                      << " | Avg=" << r.avg_throughput_mbps << " Mbps"
                      << " | Retx=" << r.retransmissions
                      << " | CPU=" << r.cpu_usage_pct << "%"
                      << " | SHA256=" << (r.sha256_verified ? "OK" : "FAIL") << "\n";
        }
    }

    if (!csv_path.empty()) {
        auto cst = client.metricsCollector().exportCsv(csv_path);
        if (!cst) {
            std::cerr << "CSV export failed: " << cst.message << "\n";
            return 1;
        }
        std::cout << "Exported CSV report to " << csv_path << "\n";
    }

    client.disconnect();
    return 0;
}
