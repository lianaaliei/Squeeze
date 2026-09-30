#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "deflate.hpp"
#include "status.hpp"

namespace sq {

struct GzipInfo {
    uint32_t mtime = 0;       // of the first member
    std::string name;         // FNAME of the first member (may be empty)
    size_t members = 0;
    bool trailing_garbage = false;  // bytes after the last member that are not another gzip member
};

/// RFC 1952 gzip file: header, DEFLATE data, CRC-32 and size trailer.
std::vector<uint8_t> gzip_compress(const uint8_t* in, size_t n, int level = 6, const std::string& name = "",
                                   uint32_t mtime = 0, DeflateStats* stats = nullptr);

/// Decompress every concatenated member, verifying CRC-32 and size of each.
Status gzip_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>& out, GzipInfo* info = nullptr,
                       size_t max_out = SIZE_MAX);

}  // namespace sq
