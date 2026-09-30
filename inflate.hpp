#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "status.hpp"

namespace sq {

/// Decompress a raw DEFLATE stream (RFC 1951) from `in` and append it to `out`.
/// On success `*consumed` (if given) is the number of input bytes the stream occupied.
/// `max_out` caps the total size of `out` (protection against decompression bombs).
/// Never reads or writes out of bounds, whatever the input.
Status inflate_raw(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t* consumed = nullptr,
                   size_t max_out = SIZE_MAX);

}  // namespace sq
