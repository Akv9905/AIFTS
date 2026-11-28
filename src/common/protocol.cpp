#include "common/protocol.hpp"

#include <array>
#include <cstring>

namespace aifts::wire {

void appendU8(std::vector<uint8_t>& buf, uint8_t val) {
    buf.push_back(val);
}

void appendU16(std::vector<uint8_t>& buf, uint16_t val) {
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(val & 0xFF));
}

void appendU32(std::vector<uint8_t>& buf, uint32_t val) {
    buf.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(val & 0xFF));
}

void appendU64(std::vector<uint8_t>& buf, uint64_t val) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        buf.push_back(static_cast<uint8_t>((val >> shift) & 0xFF));
    }
}

void appendString(std::vector<uint8_t>& buf, const std::string& s) {
    uint32_t len = static_cast<uint32_t>(s.size());
    appendU32(buf, len);
    buf.insert(buf.end(), s.begin(), s.end());
}

void appendBytes(std::vector<uint8_t>& buf, const uint8_t* data, size_t len) {
    if (data && len > 0) {
        buf.insert(buf.end(), data, data + len);
    }
}

bool readU8(const uint8_t* data, size_t len, size_t& offset, uint8_t& out) {
    if (offset + 1 > len) return false;
    out = data[offset++];
    return true;
}

bool readU16(const uint8_t* data, size_t len, size_t& offset, uint16_t& out) {
    if (offset + 2 > len) return false;
    out = static_cast<uint16_t>((static_cast<uint16_t>(data[offset]) << 8) |
                                static_cast<uint16_t>(data[offset + 1]));
    offset += 2;
    return true;
}

bool readU32(const uint8_t* data, size_t len, size_t& offset, uint32_t& out) {
    if (offset + 4 > len) return false;
    out = (static_cast<uint32_t>(data[offset]) << 24) |
          (static_cast<uint32_t>(data[offset + 1]) << 16) |
          (static_cast<uint32_t>(data[offset + 2]) << 8) |
          static_cast<uint32_t>(data[offset + 3]);
    offset += 4;
    return true;
}

bool readU64(const uint8_t* data, size_t len, size_t& offset, uint64_t& out) {
    if (offset + 8 > len) return false;
    out = 0;
    for (int i = 0; i < 8; ++i) {
        out = (out << 8) | static_cast<uint64_t>(data[offset + i]);
    }
    offset += 8;
    return true;
}

bool readString(const uint8_t* data, size_t len, size_t& offset, std::string& out) {
    uint32_t slen = 0;
    if (!readU32(data, len, offset, slen)) return false;
    if (offset + slen > len) return false;
    out.assign(reinterpret_cast<const char*>(data + offset), slen);
    offset += slen;
    return true;
}

uint32_t crc32(const uint8_t* data, size_t len, uint32_t initial) {
    static const auto table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();

    uint32_t c = initial ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

std::vector<uint8_t> encodeTcpHeader(const TcpFrameHeader& hdr) {
    std::vector<uint8_t> buf;
    buf.reserve(TCP_FRAME_HEADER_SIZE);
    appendU32(buf, hdr.magic);
    appendU16(buf, static_cast<uint16_t>(hdr.type));
    appendU16(buf, hdr.flags);
    appendU64(buf, hdr.transfer_id);
    appendU32(buf, hdr.payload_len);
    return buf;
}

bool decodeTcpHeader(const uint8_t* data, size_t len, TcpFrameHeader& out) {
    if (!data || len < TCP_FRAME_HEADER_SIZE) return false;
    size_t offset = 0;
    uint16_t raw_type = 0;
    if (!readU32(data, len, offset, out.magic)) return false;
    if (out.magic != PROTOCOL_MAGIC) return false;
    if (!readU16(data, len, offset, raw_type)) return false;
    out.type = static_cast<TcpMsgType>(raw_type);
    if (!readU16(data, len, offset, out.flags)) return false;
    if (!readU64(data, len, offset, out.transfer_id)) return false;
    if (!readU32(data, len, offset, out.payload_len)) return false;
    return true;
}

std::vector<uint8_t> encodeUdpPacket(UdpPacketHeader hdr, const uint8_t* payload, size_t payload_len) {
    hdr.magic = PROTOCOL_MAGIC;
    hdr.version = PROTOCOL_VERSION;
    hdr.payload_len = static_cast<uint16_t>(payload_len);
    hdr.checksum = 0;

    std::vector<uint8_t> pkt;
    pkt.reserve(UDP_PACKET_HEADER_SIZE + payload_len);
    appendU32(pkt, hdr.magic);
    appendU8(pkt, hdr.version);
    appendU8(pkt, static_cast<uint8_t>(hdr.type));
    appendU16(pkt, hdr.flags);
    appendU64(pkt, hdr.transfer_id);
    appendU32(pkt, hdr.seq_num);
    appendU32(pkt, hdr.ack_num);
    appendU64(pkt, hdr.sack_mask);
    appendU64(pkt, hdr.timestamp_us);
    appendU16(pkt, hdr.payload_len);
    appendU32(pkt, 0); // placeholder for checksum at bytes [42..45]
    appendBytes(pkt, payload, payload_len);

    uint32_t sum = crc32(pkt.data(), pkt.size());
    pkt[42] = static_cast<uint8_t>((sum >> 24) & 0xFF);
    pkt[43] = static_cast<uint8_t>((sum >> 16) & 0xFF);
    pkt[44] = static_cast<uint8_t>((sum >> 8) & 0xFF);
    pkt[45] = static_cast<uint8_t>(sum & 0xFF);
    return pkt;
}

bool decodeUdpPacket(const uint8_t* data, size_t len, UdpPacketHeader& out_hdr,
                     const uint8_t*& out_payload, size_t& out_payload_len) {
    if (!data || len < UDP_PACKET_HEADER_SIZE) return false;
    size_t offset = 0;
    uint8_t raw_type = 0;
    if (!readU32(data, len, offset, out_hdr.magic)) return false;
    if (out_hdr.magic != PROTOCOL_MAGIC) return false;
    if (!readU8(data, len, offset, out_hdr.version)) return false;
    if (out_hdr.version != PROTOCOL_VERSION) return false;
    if (!readU8(data, len, offset, raw_type)) return false;
    out_hdr.type = static_cast<UdpPktType>(raw_type);
    if (!readU16(data, len, offset, out_hdr.flags)) return false;
    if (!readU64(data, len, offset, out_hdr.transfer_id)) return false;
    if (!readU32(data, len, offset, out_hdr.seq_num)) return false;
    if (!readU32(data, len, offset, out_hdr.ack_num)) return false;
    if (!readU64(data, len, offset, out_hdr.sack_mask)) return false;
    if (!readU64(data, len, offset, out_hdr.timestamp_us)) return false;
    if (!readU16(data, len, offset, out_hdr.payload_len)) return false;
    if (!readU32(data, len, offset, out_hdr.checksum)) return false;

    if (UDP_PACKET_HEADER_SIZE + out_hdr.payload_len != len) {
        return false;
    }

    // Verify CRC-32 across header (with checksum bytes zeroed) + payload.
    uint8_t hdr_copy[UDP_PACKET_HEADER_SIZE];
    std::memcpy(hdr_copy, data, UDP_PACKET_HEADER_SIZE);
    hdr_copy[42] = hdr_copy[43] = hdr_copy[44] = hdr_copy[45] = 0;
    uint32_t c = crc32(hdr_copy, UDP_PACKET_HEADER_SIZE, 0);
    if (out_hdr.payload_len > 0) {
        c = crc32(data + UDP_PACKET_HEADER_SIZE, out_hdr.payload_len, c);
    }
    if (c != out_hdr.checksum) {
        return false;
    }

    out_payload = (out_hdr.payload_len > 0) ? (data + UDP_PACKET_HEADER_SIZE) : nullptr;
    out_payload_len = out_hdr.payload_len;
    return true;
}

} // namespace aifts::wire
