#include "network/netem_proxy.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <string>
#include <thread>

namespace {
std::atomic<bool> g_stop{false};
void handleSig(int) { g_stop.store(true); }
} // namespace

int main(int argc, char* argv[]) {
    uint16_t listen_port = 9101;
    std::string target_host = "127.0.0.1";
    uint16_t target_port = 9001;
    aifts::NetemPolicy pol;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--listen-port" && i + 1 < argc) listen_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--target-host" && i + 1 < argc) target_host = argv[++i];
        else if (arg == "--target-port" && i + 1 < argc) target_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--loss" && i + 1 < argc) pol.loss_rate = std::stod(argv[++i]);
        else if (arg == "--dup" && i + 1 < argc) pol.duplicate_rate = std::stod(argv[++i]);
        else if (arg == "--reorder" && i + 1 < argc) pol.reorder_rate = std::stod(argv[++i]);
        else if (arg == "--corrupt" && i + 1 < argc) pol.corrupt_rate = std::stod(argv[++i]);
        else if (arg == "--delay-ms" && i + 1 < argc) pol.base_delay_ms = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (arg == "--jitter-ms" && i + 1 < argc) pol.jitter_ms = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (arg == "--bw-kbps" && i + 1 < argc) pol.bandwidth_kbps = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (arg == "--help") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "  --listen-port <p>   Local UDP proxy port (default 9101)\n"
                      << "  --target-host <h>   Target server host (default 127.0.0.1)\n"
                      << "  --target-port <p>   Target server UDP port (default 9001)\n"
                      << "  --loss <0..1>       Drop probability (e.g. 0.05 = 5%)\n"
                      << "  --dup <0..1>        Duplicate packet probability\n"
                      << "  --reorder <0..1>    Reorder packet probability\n"
                      << "  --corrupt <0..1>    Bit corruption probability\n"
                      << "  --delay-ms <ms>     Base one-way latency in ms\n"
                      << "  --jitter-ms <ms>    Jitter +/- ms\n"
                      << "  --bw-kbps <kbps>    Bandwidth cap in kbps\n";
            return 0;
        }
    }

    std::signal(SIGINT, handleSig);
    std::signal(SIGTERM, handleSig);

    aifts::UdpImpairmentProxy proxy(listen_port, target_host, target_port);
    proxy.setPolicy(pol);
    auto st = proxy.start();
    if (!st) {
        std::cerr << "Failed to start proxy: " << st.message << "\n";
        return 1;
    }

    std::cout << "AIFTS UDP Impairment Proxy listening on 127.0.0.1:" << proxy.listenPort()
              << " -> " << target_host << ":" << target_port
              << " (loss=" << (pol.loss_rate * 100.0) << "%, delay=" << pol.base_delay_ms
              << "ms, jitter=" << pol.jitter_ms << "ms)\n";

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    proxy.stop();
    std::cout << "Forwarded=" << proxy.packetsForwarded()
              << " Dropped=" << proxy.packetsDropped()
              << " Duplicated=" << proxy.packetsDuplicated()
              << " Reordered=" << proxy.packetsReordered() << "\n";
    return 0;
}
