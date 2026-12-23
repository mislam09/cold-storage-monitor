#include "coldcore/crc.hpp"

#include <array>

namespace csm {
namespace {

constexpr std::array<uint32_t, 16> make_nibble_table() {
    std::array<uint32_t, 16> table{};
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t crc = i;
        for (int bit = 0; bit < 4; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u);
        table[i] = crc;
    }
    return table;
}

constexpr auto kNibble = make_nibble_table();

}  // namespace

uint32_t crc32(const void* data, size_t len, uint32_t previous) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = ~previous;
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        crc = (crc >> 4) ^ kNibble[crc & 0xF];
        crc = (crc >> 4) ^ kNibble[crc & 0xF];
    }
    return ~crc;
}

uint8_t crc8_maxim(const uint8_t* data, size_t len) {
    uint8_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0x8Cu : 0u);
    }
    return crc;
}

}  // namespace csm
