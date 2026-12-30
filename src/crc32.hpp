#pragma once
#include <cstddef>
#include <cstdint>

namespace sq {
/// CRC-32 (IEEE 802.3) using slicing-by-8; pass the previous value to continue a running checksum.
uint32_t crc32(uint32_t crc, const uint8_t* p, size_t n);
}  // namespace sq
