#pragma once

#include <cstddef>
#include <cstdint>

namespace csm {

// CRC-32 (reflected 0xEDB88320), as used by zlib. `previous` is the CRC of the
// data before, for a checksum over several pieces.
uint32_t crc32(const void* data, size_t len, uint32_t previous = 0);

// Dallas/Maxim CRC-8 (reflected 0x8C), as used in 1-Wire scratchpads.
uint8_t crc8_maxim(const uint8_t* data, size_t len);

}  // namespace csm
