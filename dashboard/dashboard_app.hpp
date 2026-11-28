#pragma once

#include "client/transfer_client.hpp"
#include "server/transfer_server.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aifts {

/// Desktop graphical monitoring and file transfer dashboard powered by Dear ImGui + SDL2 + OpenGL3.
/// All displayed telemetry, protocol decisions, transfer progress, and benchmark comparisons
/// come directly from TransferClient, NetworkMonitor, AdaptiveEngine, and MetricsCollector.
class DashboardApp {
public:
    DashboardApp();
    ~DashboardApp();

    int run(int max_frames = 0);

private:
    void renderFrame();
    void renderTopBar();
    void renderTransferPanel();
    void renderAdaptivePanel();
    void renderNetworkMonitorPanel();
    void renderAnalyticsPanel();
    void renderLogsPanel();
    void renderFileBrowserModal();

    void startAsyncUpload();
    void startAsyncDownload();
    void startAsyncBenchmark();
    void refreshRemoteFiles();
    void joinWorker();

    // Embedded optional local server for single-machine or host-side testing
    std::unique_ptr<TransferServer> local_server_;
    char local_srv_storage_[256]{"transfers/server_storage"};
    int local_srv_tcp_port_{9000};
    int local_srv_udp_port_{9001};

    // Client connection state
    TransferConfig cfg_{};
    std::unique_ptr<TransferClient> client_;
    char server_host_[128]{"127.0.0.1"};
    int server_tcp_port_{9000};
    int server_udp_port_{0}; // 0 = auto-discover from server HELLO

    // Transfer UI controls
    int selected_mode_idx_{2}; // 0=TCP_ONLY, 1=UDP_ONLY, 2=ADAPTIVE
    char upload_path_[512]{""};
    char remote_name_override_[256]{""};
    char download_dest_dir_[512]{"transfers/client_downloads"};
    char csv_export_path_[512]{"transfers/performance_report.csv"};
    int tcp_chunk_kb_{64};
    int udp_payload_bytes_{1400};
    int adaptive_seg_kb_{512};

    // Adaptive threshold controls synced to AdaptiveEngine
    float high_loss_pct_{1.5f};
    float high_jitter_ms_{20.0f};
    float high_retrans_pct_{2.5f};
    float hysteresis_margin_{12.0f};
    int eval_interval_ms_{1500};

    // Async transfer & remote state
    std::thread worker_thread_;
    std::atomic<bool> worker_busy_{false};
    std::atomic<bool> cancel_requested_{false};

    mutable std::mutex state_mutex_;
    TransferProgress live_progress_{};
    bool has_transfer_{false};
    std::string status_banner_{"Ready. Connect to a server or start local server."};
    bool status_is_error_{false};
    std::vector<RemoteFileInfo> remote_files_;
    int selected_remote_idx_{-1};

    // Built-in filesystem browser modal state
    bool open_file_browser_{false};
    std::string browser_current_dir_;
    std::vector<std::string> browser_entries_;
    std::vector<bool> browser_is_dir_;
    void scanBrowserDirectory(const std::string& dir);
};

} // namespace aifts
