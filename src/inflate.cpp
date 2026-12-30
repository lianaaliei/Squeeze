#include "inflate.hpp"

#include <cstring>

#include "tables.hpp"

namespace sq {

const char* describe(Status s) {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::Truncated: return "unexpected end of compressed data";
        case Status::BadBlockType: return "invalid block type";
        case Status::BadStoredLength: return "invalid stored block lengths";
        case Status::TooManySymbols: return "too many length or distance symbols";
        case Status::BadCodeLengths: return "invalid code lengths set";
        case Status::RepeatWithoutPrevious: return "invalid bit length repeat";
        case Status::MissingEndOfBlock: return "invalid code -- missing end-of-block";
        case Status::OverSubscribed: return "over-subscribed Huffman code";
        case Status::IncompleteCode: return "incomplete Huffman code";
        case Status::BadLitLenCode: return "invalid literal/length code";
        case Status::BadDistCode: return "invalid distance code";
        case Status::DistanceTooFar: return "invalid distance too far back";
        case Status::OutputLimit: return "decompressed data exceeds the size limit";
        case Status::BadGzipMagic: return "not in gzip format";
        case Status::BadGzipMethod: return "unknown compression method";
        case Status::BadGzipFlags: return "reserved gzip header flags set";
        case Status::BadHeaderCrc: return "gzip header CRC mismatch";
        case Status::CrcMismatch: return "crc error";
        case Status::LengthMismatch: return "length error";
        case Status::NotGzip: return "not in gzip format";
    }
    return "unknown error";
}

namespace {

constexpr int MAXBITS = 15;
constexpr int FASTBITS = 10;

/// LSB-first bit reader. Reading past the end sets `overrun` instead of touching memory.
struct BitReader {
    const uint8_t* start;
    const uint8_t* p;
    const uint8_t* end;
    uint64_t buf = 0;
    int cnt = 0;
    bool overrun = false;

    BitReader(const uint8_t* in, size_t n) : start(in), p(in), end(in + n) {}

    void refill() {
        while (cnt <= 56 && p < end) {
            buf |= uint64_t(*p++) << cnt;
            cnt += 8;
        }
    }
    uint32_t peek(int n) {
        refill();
        return uint32_t(buf & ((uint64_t(1) << n) - 1));
    }
    void drop(int n) {
        if (n > cnt) {
            overrun = true;
            buf = 0;
            cnt = 0;
        } else {
            buf >>= n;
            cnt -= n;
        }
    }
    uint32_t bits(int n) {
        if (n == 0) return 0;
        uint32_t v = peek(n);
        drop(n);
        return v;
    }
    size_t consumed() const { return size_t((size_t(p - start) * 8 - size_t(cnt) + 7) / 8); }
};

/// Canonical Huffman decoder: a 10-bit lookup table for short codes, the classic
/// count/symbol walk (as in zlib's puff.c) for the rest.
struct Huff {
    uint16_t count[MAXBITS + 1];
    uint16_t symbol[288];
    uint16_t fast[1 << FASTBITS];

    /// Returns 0 for a complete code, >0 if incomplete, <0 if over-subscribed.
    int build(const uint8_t* lengths, int n) {
        std::memset(count, 0, sizeof count);
        std::memset(fast, 0, sizeof fast);
        for (int i = 0; i < n; i++) count[lengths[i]]++;
        if (count[0] == n) return 0;  // no codes at all: legal, but any decode attempt fails
        int left = 1;
        for (int len = 1; len <= MAXBITS; len++) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return left;
        }
        uint16_t offs[MAXBITS + 2];
        offs[1] = 0;
        for (int len = 1; len <= MAXBITS; len++) offs[len + 1] = uint16_t(offs[len] + count[len]);
        uint16_t first_index[MAXBITS + 2];
        std::memcpy(first_index, offs, sizeof offs);
        for (int sym = 0; sym < n; sym++)
            if (lengths[sym]) symbol[offs[lengths[sym]]++] = uint16_t(sym);

        uint32_t code = 0;
        for (int len = 1; len <= MAXBITS; len++) {
            if (len <= FASTBITS) {
                for (int k = 0; k < count[len]; k++) {
                    uint32_t c = code + uint32_t(k), rev = 0;
                    for (int b = 0; b < len; b++) rev |= ((c >> b) & 1u) << (len - 1 - b);
                    uint16_t entry = uint16_t((symbol[first_index[len] + k] << 4) | len);
                    for (uint32_t j = rev; j < (1u << FASTBITS); j += 1u << len) fast[j] = entry;
                }
            }
            code = (code + count[len]) << 1;
        }
        return left;
    }

    /// Returns the symbol, or -1 for a bit pattern that is not a code.
    int decode(BitReader& br) const {
        uint32_t window = br.peek(MAXBITS);
        uint16_t e = fast[window & ((1u << FASTBITS) - 1)];
        if (e) {
            br.drop(e & 15);
            return e >> 4;
        }
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= MAXBITS; len++) {
            code |= int((window >> (len - 1)) & 1u);
            int c = count[len];
            if (code - c < first) {
                br.drop(len);
                return symbol[index + (code - first)];
            }
            index += c;
            first += c;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

Status stored_block(BitReader& br, std::vector<uint8_t>& out, size_t max_out) {
    br.drop(br.cnt & 7);  // skip to the next byte boundary
    uint32_t len = br.bits(16), nlen = br.bits(16);
    if (br.overrun) return Status::Truncated;
    if (len != (~nlen & 0xFFFFu)) return Status::BadStoredLength;
    if (out.size() + len > max_out) return Status::OutputLimit;
    size_t old = out.size();
    out.resize(old + len);
    uint8_t* dst = out.data() + old;
    size_t remaining = len;
    while (remaining && br.cnt >= 8) {  // bytes already pulled into the bit buffer
        *dst++ = uint8_t(br.buf & 0xFF);
        br.buf >>= 8;
        br.cnt -= 8;
        remaining--;
    }
    if (remaining) {
        if (size_t(br.end - br.p) < remaining) {
            out.resize(old);
            return Status::Truncated;
        }
        std::memcpy(dst, br.p, remaining);
        br.p += remaining;
    }
    return Status::Ok;
}

Status codes_block(BitReader& br, const Huff& lit, const Huff& dist, std::vector<uint8_t>& out, size_t max_out) {
    for (;;) {
        int sym = lit.decode(br);
        if (br.overrun) return Status::Truncated;
        if (sym < 0) return Status::BadLitLenCode;
        if (sym < 256) {
            if (out.size() >= max_out) return Status::OutputLimit;
            out.push_back(uint8_t(sym));
            continue;
        }
        if (sym == 256) return Status::Ok;
        sym -= 257;
        if (sym >= 29) return Status::BadLitLenCode;
        uint32_t len = LBASE[sym] + br.bits(LEXT[sym]);
        int dsym = dist.decode(br);
        if (br.overrun) return Status::Truncated;
        if (dsym < 0 || dsym >= 30) return Status::BadDistCode;
        uint32_t d = DBASE[dsym] + br.bits(DEXT[dsym]);
        if (br.overrun) return Status::Truncated;
        if (d > out.size()) return Status::DistanceTooFar;
        if (out.size() + len > max_out) return Status::OutputLimit;
        size_t old = out.size();
        out.resize(old + len);
        uint8_t* dst = out.data() + old;
        const uint8_t* src = dst - d;
        if (d >= len) std::memcpy(dst, src, len);
        else for (uint32_t i = 0; i < len; i++) dst[i] = src[i];  // overlapping run: must copy forwards
    }
}

const Huff& fixed_lit() {
    static const Huff h = [] {
        uint8_t l[288];
        for (int i = 0; i < 144; i++) l[i] = 8;
        for (int i = 144; i < 256; i++) l[i] = 9;
        for (int i = 256; i < 280; i++) l[i] = 7;
        for (int i = 280; i < 288; i++) l[i] = 8;
        Huff x;
        x.build(l, 288);
        return x;
    }();
    return h;
}

const Huff& fixed_dist() {
    static const Huff h = [] {
        uint8_t l[30];
        for (auto& v : l) v = 5;
        Huff x;
        x.build(l, 30);
        return x;
    }();
    return h;
}

Status dynamic_block(BitReader& br, std::vector<uint8_t>& out, size_t max_out) {
    int nlen = int(br.bits(5)) + 257, ndist = int(br.bits(5)) + 1, ncode = int(br.bits(4)) + 4;
    if (br.overrun) return Status::Truncated;
    if (nlen > 286 || ndist > 30) return Status::TooManySymbols;

    uint8_t cl_lengths[19] = {0};
    for (int i = 0; i < ncode; i++) cl_lengths[CL_ORDER[i]] = uint8_t(br.bits(3));
    if (br.overrun) return Status::Truncated;
    Huff cl;
    if (cl.build(cl_lengths, 19) != 0) return Status::BadCodeLengths;  // must be a complete code

    uint8_t lens[286 + 30] = {0};
    int index = 0;
    while (index < nlen + ndist) {
        int sym = cl.decode(br);
        if (br.overrun) return Status::Truncated;
        if (sym < 0) return Status::BadCodeLengths;
        if (sym < 16) {
            lens[index++] = uint8_t(sym);
            continue;
        }
        int prev = 0, rep;
        if (sym == 16) {
            if (index == 0) return Status::RepeatWithoutPrevious;
            prev = lens[index - 1];
            rep = 3 + int(br.bits(2));
        } else if (sym == 17) {
            rep = 3 + int(br.bits(3));
        } else {
            rep = 11 + int(br.bits(7));
        }
        if (br.overrun) return Status::Truncated;
        if (index + rep > nlen + ndist) return Status::BadCodeLengths;
        while (rep--) lens[index++] = uint8_t(prev);
    }
    if (lens[256] == 0) return Status::MissingEndOfBlock;

    Huff lit, dist;
    int err = lit.build(lens, nlen);
    // An incomplete code is only acceptable when every length is 0 or 1 (a single used code).
    if (err < 0) return Status::OverSubscribed;
    if (err > 0 && nlen != lit.count[0] + lit.count[1]) return Status::IncompleteCode;
    err = dist.build(lens + nlen, ndist);
    if (err < 0) return Status::OverSubscribed;
    if (err > 0 && ndist != dist.count[0] + dist.count[1]) return Status::IncompleteCode;
    return codes_block(br, lit, dist, out, max_out);
}

}  // namespace

Status inflate_raw(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t* consumed, size_t max_out) {
    BitReader br(in, n);
    bool last;
    do {
        last = br.bits(1) != 0;
        uint32_t type = br.bits(2);
        if (br.overrun) return Status::Truncated;
        Status st;
        switch (type) {
            case 0: st = stored_block(br, out, max_out); break;
            case 1: st = codes_block(br, fixed_lit(), fixed_dist(), out, max_out); break;
            case 2: st = dynamic_block(br, out, max_out); break;
            default: return Status::BadBlockType;
        }
        if (st != Status::Ok) return st;
    } while (!last);
    if (consumed) *consumed = br.consumed();
    return Status::Ok;
}

}  // namespace sq
