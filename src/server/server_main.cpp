#include "common/logger.hpp"
#include "server/transfer_server.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <string>
#include <thread>

namespace {
std::atomic<bool> g_stop_requested{false};

void signalHandler(int) {
    g_stop_requested.store(true);
}

void printUsage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --bind <ip>        Bind address (default: 0.0.0.0)\n"
              << "  --tcp-port <port>  TCP listening port (default: 9000)\n"
              << "  --udp-port <port>  UDP listening port (default: 9001)\n"
              << "  --storage <dir>    Server file storage directory (default: transfers/server_storage)\n"
              << "  --help             Show this help message\n";
}
} // namespace

int main(int argc, char* argv[]) {
    aifts::ServerConfig cfg;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--bind" && i + 1 < argc) {
            cfg.bind_ip = argv[++i];
        } else if (arg == "--tcp-port" && i + 1 < argc) {
            cfg.tcp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--udp-port" && i + 1 < argc) {
            cfg.udp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--storage" && i + 1 < argc) {
            cfg.storage_dir = argv[++i];
        } else if (arg == "--help") {
            printUsage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            printUsage(argv[0]);
            return 1;
        }
    }

    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    aifts::TransferServer server(cfg);
    auto st = server.start();
    if (!st) {
        AIFTS_LOG_ERROR("ServerMain", "Failed to start server: " + st.message);
        return 1;
    }

    std::cout << "AIFTS Server running on TCP:" << server.tcpPort()
              << " UDP:" << server.udpPort() << " (Ctrl+C to stop)\n";

    while (!g_stop_requested.load() && server.isRunning()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    server.stop();
    return 0;
}
