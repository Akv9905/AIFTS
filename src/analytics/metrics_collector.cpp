#include "analytics/metrics_collector.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace aifts {

void MetricsCollector::recordTransfer(
    const UnifiedTransferResult& result,
    uint32_t chunk_size_bytes,
    const std::string& network_condition) {
    TransferBenchmarkRecord rec;
    rec.timestamp_iso = currentIsoTimestamp();
    rec.transfer_id = result.transfer_id;
    rec.mode = result.mode;
    rec.direction = result.direction;
    rec.initial_protocol = result.initial_protocol;
    rec.final_protocol = result.final_protocol;
    rec.protocol_switches = result.protocol_switches;
    rec.filename = result.filename;
    rec.file_size_bytes = result.file_size;
    rec.chunk_size_bytes = chunk_size_bytes;
    rec.duration_ms = result.duration_ms;
    rec.avg_throughput_mbps = result.avg_throughput_mbps;
    rec.peak_throughput_mbps = result.peak_throughput_mbps;
    rec.avg_rtt_ms = result.avg_rtt_ms;
    rec.avg_jitter_ms = result.avg_jitter_ms;
    rec.packet_loss_pct = result.packet_loss_pct;
    rec.retransmissions = result.retransmissions;
    rec.cpu_usage_pct = result.cpu_usage_pct;
    rec.sha256_verified = result.sha256_verified;
    rec.sha256_hex = result.sha256_hex;
    rec.network_condition = network_condition;

    std::lock_guard<std::mutex> lock(mutex_);
    records_.push_back(std::move(rec));
}

std::vector<TransferBenchmarkRecord> MetricsCollector::records() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_;
}

std::array<ModeAggregateStats, 3> MetricsCollector::summarizeByMode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::array<ModeAggregateStats, 3> stats;
    stats[0].mode = TransferMode::TCP_ONLY;
    stats[1].mode = TransferMode::UDP_ONLY;
    stats[2].mode = TransferMode::ADAPTIVE;

    for (const auto& r : records_) {
        size_t idx = static_cast<size_t>(r.mode);
        if (idx >= stats.size()) continue;
        auto& st = stats[idx];
        st.sample_count++;
        if (r.sha256_verified) st.verified_count++;
        st.avg_duration_ms += r.duration_ms;
        st.avg_throughput_mbps += r.avg_throughput_mbps;
        st.max_throughput_mbps = std::max(st.max_throughput_mbps, r.avg_throughput_mbps);
        st.avg_rtt_ms += r.avg_rtt_ms;
        st.avg_jitter_ms += r.avg_jitter_ms;
        st.avg_packet_loss_pct += r.packet_loss_pct;
        st.total_retransmissions += r.retransmissions;
        st.avg_cpu_usage_pct += r.cpu_usage_pct;
    }

    for (auto& st : stats) {
        if (st.sample_count > 0) {
            double n = static_cast<double>(st.sample_count);
            st.avg_duration_ms /= n;
            st.avg_throughput_mbps /= n;
            st.avg_rtt_ms /= n;
            st.avg_jitter_ms /= n;
            st.avg_packet_loss_pct /= n;
            st.avg_cpu_usage_pct /= n;
        }
    }
    return stats;
}

Status MetricsCollector::exportCsv(const std::string& csv_path) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code ec;
    auto parent = std::filesystem::path(csv_path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    std::ofstream out(csv_path, std::ios::trunc);
    if (!out.is_open()) {
        return Status::Err("Failed to open CSV path for export: " + csv_path);
    }

    out << "timestamp,transfer_id,mode,direction,initial_protocol,final_protocol,"
        << "protocol_switches,filename,file_size_bytes,chunk_size_bytes,"
        << "duration_ms,avg_throughput_mbps,peak_throughput_mbps,avg_rtt_ms,"
        << "avg_jitter_ms,packet_loss_pct,retransmissions,cpu_usage_pct,"
        << "sha256_verified,sha256_hex,network_condition\n";

    out << std::fixed << std::setprecision(4);
    for (const auto& r : records_) {
        out << escapeCsv(r.timestamp_iso) << ','
            << r.transfer_id << ','
            << toString(r.mode) << ','
            << toString(r.direction) << ','
            << toString(r.initial_protocol) << ','
            << toString(r.final_protocol) << ','
            << r.protocol_switches << ','
            << escapeCsv(r.filename) << ','
            << r.file_size_bytes << ','
            << r.chunk_size_bytes << ','
            << r.duration_ms << ','
            << r.avg_throughput_mbps << ','
            << r.peak_throughput_mbps << ','
            << r.avg_rtt_ms << ','
            << r.avg_jitter_ms << ','
            << r.packet_loss_pct << ','
            << r.retransmissions << ','
            << r.cpu_usage_pct << ','
            << (r.sha256_verified ? "true" : "false") << ','
            << escapeCsv(r.sha256_hex) << ','
            << escapeCsv(r.network_condition) << '\n';
    }

    out.flush();
    if (!out) {
        return Status::Err("Write error while exporting CSV: " + csv_path);
    }
    return Status::Ok();
}

void MetricsCollector::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.clear();
}

std::string MetricsCollector::currentIsoTimestamp() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%Y-%m-%dT%H:%M:%S");
    return oss.str();
}

std::string MetricsCollector::escapeCsv(const std::string& s) {
    if (s.find_first_of(",\"\n\r") == std::string::npos) {
        return s;
    }
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else out += c;
    }
    out += "\"";
    return out;
}

} // namespace aifts
