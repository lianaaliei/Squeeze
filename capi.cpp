// Flat C interface (used by the test-suite through ctypes, and usable from any language).
#include <cstdlib>
#include <cstring>

#include "inflate.hpp"

using namespace sq;

namespace {
int hand_over(std::vector<uint8_t>& v, uint8_t** out, size_t* outn) {
    *outn = v.size();
    *out = static_cast<uint8_t*>(std::malloc(v.size() ? v.size() : 1));
    if (!*out) return -1;
    if (!v.empty()) std::memcpy(*out, v.data(), v.size());
    return 0;
}
}  // namespace

extern "C" {

void sq_free(void* p) { std::free(p); }
const char* sq_strerror(int code) { return describe(static_cast<Status>(code)); }

/// Returns a Status code (0 = ok). On any outcome *out is a malloc'ed buffer (partial output on error).
int sq_inflate_raw(const uint8_t* in, size_t n, uint8_t** out, size_t* outn, size_t* consumed, size_t max_out) {
    std::vector<uint8_t> v;
    Status s = inflate_raw(in, n, v, consumed, max_out);
    if (hand_over(v, out, outn)) return -1;
    return static_cast<int>(s);
}

}

#include "deflate.hpp"

extern "C" {

/// stats (optional) receives {blocks, stored, fixed, dynamic, literals, matches}.
int sq_deflate_raw(const uint8_t* in, size_t n, int level, uint8_t** out, size_t* outn, size_t* stats) {
    DeflateStats s;
    std::vector<uint8_t> v = deflate_raw(in, n, level, &s);
    if (stats) {
        stats[0] = s.blocks; stats[1] = s.stored; stats[2] = s.fixed;
        stats[3] = s.dynamic; stats[4] = s.literals; stats[5] = s.matches;
    }
    return hand_over(v, out, outn);
}

/// Fills `lens[n]`; used by the tests to check the Huffman length-limiting algorithm.
void sq_code_lengths(const uint32_t* freq, int n, int max_len, uint8_t* lens) {
    std::vector<uint8_t> v = limited_code_lengths(freq, n, max_len);
    std::memcpy(lens, v.data(), v.size());
}

}

#include "crc32.hpp"
#include "gzip.hpp"

extern "C" {

uint32_t sq_crc32(uint32_t crc, const uint8_t* p, size_t n) { return sq::crc32(crc, p, n); }

int sq_gzip(const uint8_t* in, size_t n, int level, const char* name, uint32_t mtime, uint8_t** out, size_t* outn) {
    std::vector<uint8_t> v = sq::gzip_compress(in, n, level, name ? name : "", mtime);
    return hand_over(v, out, outn);
}

/// *members receives the number of gzip members; *trailing is set if ignored trailing bytes were found.
int sq_gunzip(const uint8_t* in, size_t n, uint8_t** out, size_t* outn, size_t max_out, size_t* members, int* trailing) {
    std::vector<uint8_t> v;
    sq::GzipInfo info;
    sq::Status s = sq::gzip_decompress(in, n, v, &info, max_out);
    if (members) *members = info.members;
    if (trailing) *trailing = info.trailing_garbage;
    if (hand_over(v, out, outn)) return -1;
    return static_cast<int>(s);
}

}
