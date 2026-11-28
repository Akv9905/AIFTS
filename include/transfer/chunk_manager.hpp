#pragma once

#include "common/types.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace aifts {

/// Metadata describing a file transfer session or segment.
struct FileMetadata {
    uint64_t transfer_id{0};
    std::string filename;
    uint64_t file_size{0};
    uint32_t chunk_size{65536};
    uint32_t total_chunks{0};
    uint64_t resume_offset{0};
    std::string sha256_hex;
};

/// Sanitizes an untrusted filename from the network to prevent directory traversal attacks.
std::string sanitizeFilename(const std::string& raw_name);

/// Computes number of chunks required to cover byte_count bytes with chunk_size.
uint32_t computeChunkCount(uint64_t byte_count, uint32_t chunk_size);

/// Streaming binary file reader that loads only one chunk at a time into memory,
/// enabling multi-GB transfers with tiny constant memory footprint.
class ChunkReader {
public:
    ChunkReader() = default;
    ~ChunkReader();

    Status open(const std::string& path, uint32_t chunk_size, uint32_t io_buffer_size = 262144);
    void close();

    bool isOpen() const { return file_.is_open(); }
    uint64_t fileSize() const { return file_size_; }
    uint32_t chunkSize() const { return chunk_size_; }
    uint32_t totalChunks() const { return total_chunks_; }
    const std::string& filePath() const { return path_; }

    /// Reads bytes starting at file_offset (up to max_len) into out_buf.
    Result<size_t> readAt(uint64_t file_offset, size_t max_len, std::vector<uint8_t>& out_buf);

    /// Reads logical chunk seq_index (relative to base_offset) into out_buf.
    Result<size_t> readChunk(uint32_t seq_index, std::vector<uint8_t>& out_buf, uint64_t base_offset = 0);

private:
    std::string path_;
    std::ifstream file_;
    std::vector<char> stream_buf_;
    uint64_t file_size_{0};
    uint32_t chunk_size_{65536};
    uint32_t total_chunks_{0};
};

/// Random-access streaming binary file writer with chunk bitset tracking.
/// Supports out-of-order UDP packet reconstruction directly on disk without buffering the file in RAM.
class ChunkWriter {
public:
    ChunkWriter() = default;
    ~ChunkWriter();

    /// Opens temp_path for writing. If resume == true and file exists, preserves existing bytes.
    Status open(const std::string& final_path, const std::string& temp_path,
                uint64_t expected_file_size, uint32_t chunk_size,
                bool resume = false, uint32_t io_buffer_size = 262144);

    /// Writes bytes at exact byte offset. Safe for out-of-order UDP reconstruction.
    Status writeAt(uint64_t file_offset, const uint8_t* data, size_t len);

    /// Marks logical packet seq_index as received; returns false if duplicate.
    bool markPacketReceived(uint32_t seq_index, uint32_t total_packets_hint = 0);
    bool isPacketReceived(uint32_t seq_index) const;

    /// Flushes and atomically renames temp_path -> final_path when transfer completes.
    Status finalize();
    Status flush();
    void close();

    uint64_t bytesWritten() const { return bytes_written_; }
    uint64_t expectedSize() const { return expected_size_; }
    const std::string& tempPath() const { return temp_path_; }
    const std::string& finalPath() const { return final_path_; }

private:
    std::string final_path_;
    std::string temp_path_;
    std::fstream file_;
    std::vector<char> stream_buf_;
    uint64_t expected_size_{0};
    uint32_t chunk_size_{65536};
    uint64_t bytes_written_{0};
    std::vector<uint8_t> received_bitmap_;
};

} // namespace aifts
