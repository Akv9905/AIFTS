#include "transfer/chunk_manager.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace aifts {

std::string sanitizeFilename(const std::string& raw_name) {
    std::filesystem::path p(raw_name);
    std::string base = p.filename().string();
    if (base.empty() || base == "." || base == "..") {
        return "unnamed_transfer.bin";
    }
    for (char& ch : base) {
        if (ch == '/' || ch == '\\' || ch == '\0') {
            ch = '_';
        }
    }
    return base;
}

uint32_t computeChunkCount(uint64_t byte_count, uint32_t chunk_size) {
    if (byte_count == 0 || chunk_size == 0) return 0;
    return static_cast<uint32_t>((byte_count + chunk_size - 1) / chunk_size);
}

// --- ChunkReader ---

ChunkReader::~ChunkReader() {
    close();
}

Status ChunkReader::open(const std::string& path, uint32_t chunk_size, uint32_t io_buffer_size) {
    close();
    if (chunk_size == 0) {
        return Status::Err("Chunk size must be > 0");
    }

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || !std::filesystem::is_regular_file(path, ec)) {
        return Status::Err("Source file does not exist or is not a regular file: " + path);
    }

    uint64_t sz = std::filesystem::file_size(path, ec);
    if (ec) {
        return Status::Err("Failed to inspect file size for '" + path + "': " + ec.message());
    }

    if (io_buffer_size > 0) {
        stream_buf_.resize(io_buffer_size);
        file_.rdbuf()->pubsetbuf(stream_buf_.data(), static_cast<std::streamsize>(stream_buf_.size()));
    }

    file_.open(path, std::ios::binary | std::ios::in);
    if (!file_.is_open()) {
        return Status::Err("Failed to open file for reading: " + path);
    }

    path_ = path;
    file_size_ = sz;
    chunk_size_ = chunk_size;
    total_chunks_ = computeChunkCount(file_size_, chunk_size_);
    return Status::Ok();
}

void ChunkReader::close() {
    if (file_.is_open()) {
        file_.close();
    }
    file_.clear();
}

Result<size_t> ChunkReader::readAt(uint64_t file_offset, size_t max_len, std::vector<uint8_t>& out_buf) {
    if (!file_.is_open()) {
        return Result<size_t>::Err("ChunkReader is not open");
    }
    if (file_offset >= file_size_) {
        out_buf.clear();
        return Result<size_t>::Ok(0);
    }

    size_t to_read = static_cast<size_t>(std::min<uint64_t>(max_len, file_size_ - file_offset));
    out_buf.resize(to_read);

    file_.clear();
    file_.seekg(static_cast<std::streamoff>(file_offset), std::ios::beg);
    if (!file_) {
        return Result<size_t>::Err("Seek failed at offset " + std::to_string(file_offset));
    }

    file_.read(reinterpret_cast<char*>(out_buf.data()), static_cast<std::streamsize>(to_read));
    std::streamsize got = file_.gcount();
    if (got < 0) {
        return Result<size_t>::Err("File read error at offset " + std::to_string(file_offset));
    }
    out_buf.resize(static_cast<size_t>(got));
    return Result<size_t>::Ok(static_cast<size_t>(got));
}

Result<size_t> ChunkReader::readChunk(uint32_t seq_index, std::vector<uint8_t>& out_buf, uint64_t base_offset) {
    uint64_t offset = base_offset + static_cast<uint64_t>(seq_index) * chunk_size_;
    return readAt(offset, chunk_size_, out_buf);
}

// --- ChunkWriter ---

ChunkWriter::~ChunkWriter() {
    close();
}

Status ChunkWriter::open(const std::string& final_path, const std::string& temp_path,
                         uint64_t expected_file_size, uint32_t chunk_size,
                         bool resume, uint32_t io_buffer_size) {
    close();
    if (chunk_size == 0) {
        return Status::Err("Chunk size must be > 0");
    }

    std::error_code ec;
    auto parent = std::filesystem::path(final_path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    auto tparent = std::filesystem::path(temp_path).parent_path();
    if (!tparent.empty()) {
        std::filesystem::create_directories(tparent, ec);
    }

    if (io_buffer_size > 0) {
        stream_buf_.resize(io_buffer_size);
        file_.rdbuf()->pubsetbuf(stream_buf_.data(), static_cast<std::streamsize>(stream_buf_.size()));
    }

    bool exists_temp = std::filesystem::exists(temp_path, ec);
    if (resume && exists_temp) {
        file_.open(temp_path, std::ios::binary | std::ios::in | std::ios::out);
    } else {
        // Create or truncate temporary output file.
        file_.open(temp_path, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
    }

    if (!file_.is_open()) {
        return Status::Err("Failed to open temp file for writing: " + temp_path);
    }

    final_path_ = final_path;
    temp_path_ = temp_path;
    expected_size_ = expected_file_size;
    chunk_size_ = chunk_size;
    bytes_written_ = 0;
    received_bitmap_.clear();
    return Status::Ok();
}

Status ChunkWriter::writeAt(uint64_t file_offset, const uint8_t* data, size_t len) {
    if (!file_.is_open()) {
        return Status::Err("ChunkWriter is not open");
    }
    if (len == 0) {
        return Status::Ok();
    }
    if (expected_size_ > 0 && file_offset + len > expected_size_) {
        return Status::Err("Write exceeds expected file size");
    }

    file_.clear();
    file_.seekp(static_cast<std::streamoff>(file_offset), std::ios::beg);
    if (!file_) {
        return Status::Err("Seek failed in ChunkWriter at offset " + std::to_string(file_offset));
    }
    file_.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
    if (!file_) {
        return Status::Err("Write failed in ChunkWriter at offset " + std::to_string(file_offset));
    }
    bytes_written_ += len;
    return Status::Ok();
}

bool ChunkWriter::markPacketReceived(uint32_t seq_index, uint32_t total_packets_hint) {
    size_t required_bytes = static_cast<size_t>((std::max(seq_index + 1, total_packets_hint) + 7) / 8);
    if (received_bitmap_.size() < required_bytes) {
        received_bitmap_.resize(required_bytes, 0);
    }
    size_t byte_idx = seq_index / 8;
    uint8_t bit_mask = static_cast<uint8_t>(1u << (seq_index % 8));
    if ((received_bitmap_[byte_idx] & bit_mask) != 0) {
        return false; // Duplicate packet
    }
    received_bitmap_[byte_idx] |= bit_mask;
    return true;
}

bool ChunkWriter::isPacketReceived(uint32_t seq_index) const {
    size_t byte_idx = seq_index / 8;
    if (byte_idx >= received_bitmap_.size()) return false;
    uint8_t bit_mask = static_cast<uint8_t>(1u << (seq_index % 8));
    return (received_bitmap_[byte_idx] & bit_mask) != 0;
}

Status ChunkWriter::flush() {
    if (!file_.is_open()) return Status::Ok();
    file_.flush();
    if (!file_) {
        return Status::Err("Flush failed on temp file: " + temp_path_);
    }
    return Status::Ok();
}

Status ChunkWriter::finalize() {
    Status st = flush();
    if (!st) return st;
    close();

    std::error_code ec;
    if (std::filesystem::exists(final_path_, ec)) {
        std::filesystem::remove(final_path_, ec);
    }
    std::filesystem::rename(temp_path_, final_path_, ec);
    if (ec) {
        // Fallback copy+remove if across mount points.
        std::filesystem::copy_file(temp_path_, final_path_,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            return Status::Err("Failed to finalize file '" + final_path_ + "': " + ec.message());
        }
        std::filesystem::remove(temp_path_, ec);
    }
    return Status::Ok();
}

void ChunkWriter::close() {
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
    file_.clear();
}

} // namespace aifts
