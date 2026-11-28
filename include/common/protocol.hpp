#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace aifts {

/// Shared wire-protocol constants ("AIFT" magic prevents parsing stray network traffic).
inline constexpr uint32_t PROTOCOL_MAGIC = 0x41494654u; // 'A','I','F','T'
inline constexpr uint8_t PROTOCOL_VERSION = 1;
inline constexpr size_t TCP_FRAME_HEADER_SIZE = 20;
inline constexpr size_t UDP_PACKET_HEADER_SIZE = 46;

/// Application-layer TCP message types framed over the TCP byte stream.
/// Because TCP is an unframed byte stream, every message is prefixed with a fixed 20-byte
/// TcpFrameHeader carrying its exact payload_len.
enum class TcpMsgType : uint16_t {
    HELLO = 1,
    HELLO_ACK = 2,
    PING = 3,
    PONG = 4,
    ECHO_REQ = 5,
    ECHO_RESP = 6,
    LIST_FILES_REQ = 10,
    LIST_FILES_RESP = 11,
    UPLOAD_INIT = 20,
    UPLOAD_INIT_ACK = 21,
    DOWNLOAD_INIT = 22,
    DOWNLOAD_INIT_ACK = 23,
    DATA_CHUNK = 24,
    CHUNK_ACK = 25,
    PAUSE_SESSION = 26,
    PAUSE_ACK = 27,
    VERIFY_REQ = 28,
    VERIFY_RESP = 29,
    ERROR_MSG = 255
};

/// Application-layer UDP packet types for Reliable UDP (RUDP) and active latency probing.
/// UDP preserves datagram boundaries, so each datagram starts with a 46-byte header
/// containing sequence numbers, cumulative ACK, 64-bit SACK mask, timestamp, and CRC-32.
enum class UdpPktType : uint8_t {
    SYN = 1,
    SYN_ACK = 2,
    DATA = 3,
    ACK = 4,
    FIN = 5,
    FIN_ACK = 6,
    PAUSE = 7,
    PAUSE_ACK = 8,
    PROBE_PING = 9,
    PROBE_PONG = 10,
    ECHO_REQ = 11,
    ECHO_RESP = 12,
    ERROR_PKT = 255
};

inline constexpr uint16_t UDP_FLAG_RETRANSMIT = 0x0001;
inline constexpr uint16_t UDP_FLAG_LAST_PKT   = 0x0002;
inline constexpr uint16_t UDP_FLAG_DOWNLOAD   = 0x0004;

struct TcpFrameHeader {
    uint32_t magic{PROTOCOL_MAGIC};
    TcpMsgType type{TcpMsgType::HELLO};
    uint16_t flags{0};
    uint64_t transfer_id{0};
    uint32_t payload_len{0};
};

struct UdpPacketHeader {
    uint32_t magic{PROTOCOL_MAGIC};
    uint8_t version{PROTOCOL_VERSION};
    UdpPktType type{UdpPktType::DATA};
    uint16_t flags{0};
    uint64_t transfer_id{0};
    uint32_t seq_num{0};
    uint32_t ack_num{0};
    uint64_t sack_mask{0};
    uint64_t timestamp_us{0};
    uint16_t payload_len{0};
    uint32_t checksum{0};
};

/// Big-endian network byte order serialization helpers (portable across arm64/x86_64/Windows).
namespace wire {

void appendU8(std::vector<uint8_t>& buf, uint8_t val);
void appendU16(std::vector<uint8_t>& buf, uint16_t val);
void appendU32(std::vector<uint8_t>& buf, uint32_t val);
void appendU64(std::vector<uint8_t>& buf, uint64_t val);
void appendString(std::vector<uint8_t>& buf, const std::string& s);
void appendBytes(std::vector<uint8_t>& buf, const uint8_t* data, size_t len);

bool readU8(const uint8_t* data, size_t len, size_t& offset, uint8_t& out);
bool readU16(const uint8_t* data, size_t len, size_t& offset, uint16_t& out);
bool readU32(const uint8_t* data, size_t len, size_t& offset, uint32_t& out);
bool readU64(const uint8_t* data, size_t len, size_t& offset, uint64_t& out);
bool readString(const uint8_t* data, size_t len, size_t& offset, std::string& out);

/// IEEE 802.3 CRC-32 used to detect payload corruption inside UDP datagrams.
uint32_t crc32(const uint8_t* data, size_t len, uint32_t initial = 0);

std::vector<uint8_t> encodeTcpHeader(const TcpFrameHeader& hdr);
bool decodeTcpHeader(const uint8_t* data, size_t len, TcpFrameHeader& out);

/// Serializes header + payload and fills the CRC-32 field automatically.
std::vector<uint8_t> encodeUdpPacket(UdpPacketHeader hdr, const uint8_t* payload, size_t payload_len);
bool decodeUdpPacket(const uint8_t* data, size_t len, UdpPacketHeader& out_hdr,
                     const uint8_t*& out_payload, size_t& out_payload_len);

} // namespace wire
} // namespace aifts
