#pragma once
// Giao thức nhị phân trên DataChannel. Xem docs/protocol.md.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rd::proto {

enum Type : uint8_t {
    MouseAbs = 0x01,
    MouseButton = 0x03,
    MouseWheel = 0x04,
    Key = 0x05,
    Text = 0x06,
    ReleaseAll = 0x07,
    CursorPos = 0x81,
    CursorShape = 0x82,
};

constexpr size_t kHeaderSize = 4;  // type u8, reserved u8, seq u16

inline uint16_t readU16(const std::byte* p) {
    return static_cast<uint16_t>(std::to_integer<uint8_t>(p[0]) | (std::to_integer<uint8_t>(p[1]) << 8));
}

inline int16_t readI16(const std::byte* p) {
    return static_cast<int16_t>(readU16(p));
}

inline void writeU16(std::vector<std::byte>& out, uint16_t v) {
    out.push_back(static_cast<std::byte>(v & 0xFF));
    out.push_back(static_cast<std::byte>(v >> 8));
}

inline std::vector<std::byte> header(Type type, uint16_t seq, size_t reserve = 16) {
    std::vector<std::byte> v;
    v.reserve(kHeaderSize + reserve);
    v.push_back(static_cast<std::byte>(type));
    v.push_back(std::byte{0});
    writeU16(v, seq);
    return v;
}

// true nếu a mới hơn b (xét tràn số 16 bit).
inline bool seqNewer(uint16_t a, uint16_t b) {
    const uint16_t d = static_cast<uint16_t>(a - b);
    return d != 0 && d < 0x8000;
}

}  // namespace rd::proto
