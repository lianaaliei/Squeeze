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
