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
