#pragma once

namespace sq {

enum class Status : int {
    Ok = 0,
    Truncated,            // input ended in the middle of a stream
    BadBlockType,         // reserved block type 3
    BadStoredLength,      // LEN / NLEN of a stored block disagree
    TooManySymbols,       // more than 286 literal/length or 30 distance codes declared
    BadCodeLengths,       // malformed code-length code or run-length data
    RepeatWithoutPrevious,// code 16 with nothing to repeat
    MissingEndOfBlock,    // literal 256 has no code
    OverSubscribed,       // Huffman code lengths over-subscribe the code space
    IncompleteCode,       // Huffman code lengths leave code space unused (and it is not the allowed single-code case)
    BadLitLenCode,        // undecodable or reserved literal/length symbol
    BadDistCode,          // undecodable or reserved distance symbol
    DistanceTooFar,       // back-reference reaches before the start of the output
    OutputLimit,          // decompressed size exceeded the caller's limit
    BadGzipMagic,
    BadGzipMethod,
    BadGzipFlags,
    BadHeaderCrc,
    CrcMismatch,
    LengthMismatch,
    NotGzip,
};

const char* describe(Status s);

}  // namespace sq
