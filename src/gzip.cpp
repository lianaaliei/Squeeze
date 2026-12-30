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
        if (in[pos + 2] != 8) return Status::BadGzipMethod;
        uint8_t flg = in[pos + 3];
        if (flg & 0xE0) return Status::BadGzipFlags;
        if (members == 0 && info) info->mtime = get32(in + pos + 4);
        size_t p = pos + 10;
        if (flg & 4) {  // FEXTRA
            if (n - p < 2) return Status::Truncated;
            size_t xlen = size_t(in[p]) | size_t(in[p + 1]) << 8;
            if (n - p - 2 < xlen) return Status::Truncated;
            p += 2 + xlen;
        }
        for (uint8_t bit : {uint8_t(8), uint8_t(16)}) {  // FNAME, FCOMMENT: zero-terminated strings
            if (!(flg & bit)) continue;
            size_t start = p;
            while (p < n && in[p]) p++;
            if (p >= n) return Status::Truncated;
            if (bit == 8 && members == 0 && info) info->name.assign(reinterpret_cast<const char*>(in + start), p - start);
            p++;
        }
        if (flg & 2) {  // FHCRC: low 16 bits of the CRC-32 of the header so far
            if (n - p < 2) return Status::Truncated;
            if ((crc32(0, in + pos, p - pos) & 0xFFFFu) != (uint32_t(in[p]) | uint32_t(in[p + 1]) << 8)) return Status::BadHeaderCrc;
            p += 2;
        }
        size_t used = 0, before = out.size();
        Status s = inflate_raw(in + p, n - p, out, &used, max_out);
        if (s != Status::Ok) return s;
        p += used;
        if (n - p < 8) return Status::Truncated;
        if (crc32(0, out.data() + before, out.size() - before) != get32(in + p)) return Status::CrcMismatch;
        if (uint32_t(out.size() - before) != get32(in + p + 4)) return Status::LengthMismatch;
        pos = p + 8;
        members++;
    }
    if (info) info->members = members;
    return members ? Status::Ok : Status::Truncated;
}

}  // namespace sq
