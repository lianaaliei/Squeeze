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
