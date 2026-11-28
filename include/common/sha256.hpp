#pragma once

#include "common/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace aifts {

/// Pure C++20 FIPS 180-4 SHA-256 cryptographic hash implementation.
/// Supports incremental streaming so multi-GB files can be hashed in constant memory.
class Sha256 {
public:
    static constexpr size_t kDigestSize = 32;

    Sha256();

    void reset();
    void update(const uint8_t* data, size_t len);
    void update(const std::string& str);
    std::array<uint8_t, kDigestSize> finalize();
    std::string finalizeHex();

    static std::string toHex(const std::array<uint8_t, kDigestSize>& digest);
    static std::string hashBytes(const uint8_t* data, size_t len);
    static std::string hashString(const std::string& str);
    static Result<std::string> hashFile(const std::string& path, size_t io_buffer_size = 262144);

private:
    void transform(const uint8_t block[64]);

    uint32_t state_[8]{};
    uint64_t bit_count_{0};
    uint8_t buffer_[64]{};
    size_t buffer_len_{0};
    bool finalized_{false};
};

} // namespace aifts
