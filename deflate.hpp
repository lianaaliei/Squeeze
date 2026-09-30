#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sq {

struct DeflateStats {
    size_t blocks = 0, stored = 0, fixed = 0, dynamic = 0;
    size_t literals = 0, matches = 0;
};

/// Compress to a raw DEFLATE stream (RFC 1951). level: 0 = store, 1 = fastest ... 9 = best (default 6).
std::vector<uint8_t> deflate_raw(const uint8_t* in, size_t n, int level = 6, DeflateStats* stats = nullptr);

/// Optimal length-limited Huffman code lengths (package-merge). Symbols with freq 0 get length 0.
/// Exposed for testing: the result is always a complete prefix code with every length <= max_len
/// (except when fewer than two symbols are used).
std::vector<uint8_t> limited_code_lengths(const uint32_t* freq, int n, int max_len);

}  // namespace sq
