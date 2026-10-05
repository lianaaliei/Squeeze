#include "gzip.hpp"

#include "crc32.hpp"
#include "inflate.hpp"

namespace sq {

namespace {
void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
}
uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
}  // namespace

std::vector<uint8_t> gzip_compress(const uint8_t* in, size_t n, int level, const std::string& name, uint32_t mtime,
                                   DeflateStats* stats) {
    std::vector<uint8_t> out = {0x1F, 0x8B, 8, uint8_t(name.empty() ? 0 : 8)};
    put32(out, mtime);
    out.push_back(level == 9 ? 2 : level == 1 ? 4 : 0);  // XFL: slowest / fastest algorithm
    out.push_back(3);                                     // OS: Unix
    if (!name.empty()) {
        out.insert(out.end(), name.begin(), name.end());
        out.push_back(0);
    }
    std::vector<uint8_t> body = deflate_raw(in, n, level, stats);
    out.insert(out.end(), body.begin(), body.end());
    put32(out, crc32(0, in, n));
    put32(out, uint32_t(n));  // size modulo 2^32, as the format specifies
    return out;
}

Status gzip_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>& out, GzipInfo* info, size_t max_out) {
    size_t pos = 0, members = 0;
    while (pos < n) {
        if (members > 0 && (n - pos < 2 || in[pos] != 0x1F || in[pos + 1] != 0x8B)) {
            if (info) info->trailing_garbage = true;   // like gzip: ignore (with a warning) what follows the last member
            break;
        }
        if (n - pos < 10) return members ? Status::Truncated : (n - pos >= 2 && (in[pos] != 0x1F || in[pos + 1] != 0x8B) ? Status::NotGzip : Status::Truncated);
        if (in[pos] != 0x1F || in[pos + 1] != 0x8B) return Status::NotGzip;
