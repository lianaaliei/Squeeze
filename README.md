# squeeze

A **gzip-compatible compressor and decompressor written from scratch in C++17** (no zlib, ~1,400 lines):
DEFLATE (RFC 1951) with LZ77 + Huffman coding, the gzip container (RFC 1952), CRC-32, a `gzip`-style command
line, and a C API. Files it writes open in `gzip`/`zlib`, and it reads theirs.

    make                       # builds ./squeeze and libsqueeze.so
    ./squeeze -9 notes.txt     # -> notes.txt.gz (like gzip, the original is replaced; -k keeps it)
    ./squeeze -d notes.txt.gz
    ./squeeze -l -v -t -c -f -n -1..-9   # list / verbose / test / stdout / force / no-name / level
    ./squeeze --stats big.log  # how many stored / fixed / dynamic blocks were chosen
    cat data | ./squeeze > data.gz       # stdin -> stdout

## How it works

- **LZ77 match finder**: 32 KB window, 15-bit hash chains over 3-byte prefixes, lazy matching on levels 4-9
  (greedy on 1-3), zlib-style tuning per level. Long matches are compared 8 bytes at a time.
- **Huffman coding**: optimal *length-limited* codes via **package-merge** (code lengths never exceed 15, or 7 for
  the code-length alphabet), canonical code assignment, run-length coded dynamic headers.
- **Per-block cost model**: every block is priced exactly in bits as *stored*, *fixed* and *dynamic*, and the
  cheapest is written, so incompressible data costs 5 bytes per 64 KB instead of expanding.
- **Decoder**: 10-bit lookup table plus a canonical fallback. It validates everything zlib validates (over-subscribed
  and incomplete codes, missing end-of-block, distance beyond the output, ...) and caps output size.
  It never reads or writes out of bounds, whatever the input.
- **gzip layer**: FNAME/FEXTRA/FCOMMENT/FHCRC, multi-member files, trailing-garbage warning (exit 2 as in gzip),
  CRC-32 (slicing-by-8) and size verified; output is written to a temp file and renamed, so a failed run never
  leaves a half-written or truncated file.

## How it is tested (`make test`, 38 tests, ~9 s)

Nothing is checked against itself: the oracle is the real **zlib** (Python's) and the real **`gzip`** binary.

- **Our compressor -> zlib**: 20 shaped inputs (empty, 1-4 bytes, 258-byte runs, distance exactly 32767/32768/32769,
  random-then-zeros, DNA, ...) plus ~26 edge sizes around 32/64 KB, at all 10 levels: zlib must decode every stream.
  Also 250 random structured inputs, and byte-identical output to zlib for the empty stream.
- **zlib -> our decoder**: levels 0/1/4/6/9 x 5 strategies (default, filtered, Huffman-only, RLE, fixed) x
  several memLevels, sync/full-flush streams, and exact "bytes consumed" reporting.
- **Differential fuzzing**: 40,000 randomly damaged streams (bit flips, deletions, insertions, truncation, pure
  noise, header damage) are fed to both zlib and our decoder. Verdict, output and consumed byte count must be
  identical: 16,605 accepted identically, 23,395 rejected by both, **0 disagreements**.
- Every possible truncation of several streams is rejected cleanly; a 150 MB decompression bomb is stopped at the limit.
- **Huffman construction**: Kraft sum exactly 1, length limit respected, and cost equal to a reference unrestricted
  Huffman code whenever the limit does not bind (including Fibonacci frequencies that force length limiting).
- **CLI vs real gzip**: files round-trip both ways, `gzip -t` accepts our output, `-l` prints the same numbers as
  `gzip -l`, overwrite protection, exit codes (0/1/2), corrupt input leaves no files behind, name/mtime handling.
- **`make test-asan`** runs the whole suite on an AddressSanitizer + UBSan build: 0 findings.
- **Mutation testing**: 13 deliberately injected bugs (distance check off by one, no byte alignment for stored
  blocks, accepting incomplete codes, no output limit, wrong CRC table, ...) are all caught by the suite. One
  survived the first run and exposed that the fuzzer cannot tell *why* a stream is rejected; a hand-built stream
  with no end-of-block code now pins that error.

## Results (single core, `make bench`; Python source / ELF binaries / DNA / JSON / random / zeros)

Output size relative to zlib at the same level (below 1.000 = smaller):

| data | level 1 | level 6 | level 9 |
|------|--------:|--------:|--------:|
| Python source (2 MB) | 0.923 | 0.999 | 0.999 |
| ELF binaries (2 MB) | 0.988 | 1.005 | 1.005 |
| DNA, 4 letters (1.5 MB) | 0.968 | 0.999 | 0.999 |
| JSON-like (2.2 MB) | 0.984 | 1.000 | 1.000 |
| random bytes | 1.000 | 1.000 | 1.000 |

Levels 1-3 beat zlib because they index the interior of *every* match (zlib skips long matches' interiors); the
measurement showed this costs no speed. At levels 6/9 the output is essentially the same size as zlib's, and on
ELF binaries 0.5% *larger*.

Speed is where zlib wins: compression runs at roughly **70-90%** of zlib's speed on text and binaries (e.g. 26 vs
31 MB/s at level 6 on source code) and decompression at roughly **55-75%** (about 240 vs 330 MB/s on text), because
zlib's inflate is heavily hand-optimised. On very repetitive data (8 MB of zeros) squeeze is faster (about 610 vs 260 MB/s).

## Limits

- The whole input is held in memory, so files must fit in RAM. Inputs of 4 GiB or more are untested (match
  positions are 32-bit; correctness is preserved by byte comparison, but compression would degrade).
- No `-r`, `-S`, `-N`, `.Z`/`.zip` support, no streaming of unbounded input, single-threaded.
- No zopfli-style optimal parsing: ratio equals zlib's, not better, at the top levels.
- Little-endian hosts only (enforced by a `static_assert`).
