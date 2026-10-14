#!/usr/bin/env python3
"""Tests for squeeze. Everything is checked against the real zlib / gzip, never against itself."""
import ctypes
import gzip
import heapq
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = ctypes.CDLL(os.path.abspath(os.environ.get("SQUEEZE_LIB", os.path.join(ROOT, "libsqueeze.so"))))
BIN = os.path.abspath(os.environ.get("SQUEEZE_BIN", os.path.join(ROOT, "squeeze")))   # absolute: the CLI tests run in temp dirs

P = ctypes.POINTER(ctypes.c_ubyte)
SZ = ctypes.c_size_t
LIB.sq_inflate_raw.argtypes = [ctypes.c_char_p, SZ, ctypes.POINTER(P), ctypes.POINTER(SZ), ctypes.POINTER(SZ), SZ]
LIB.sq_deflate_raw.argtypes = [ctypes.c_char_p, SZ, ctypes.c_int, ctypes.POINTER(P), ctypes.POINTER(SZ), ctypes.POINTER(SZ)]
LIB.sq_gzip.argtypes = [ctypes.c_char_p, SZ, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint32, ctypes.POINTER(P), ctypes.POINTER(SZ)]
LIB.sq_gunzip.argtypes = [ctypes.c_char_p, SZ, ctypes.POINTER(P), ctypes.POINTER(SZ), SZ, ctypes.POINTER(SZ), ctypes.POINTER(ctypes.c_int)]
LIB.sq_crc32.argtypes = [ctypes.c_uint32, ctypes.c_char_p, SZ]
LIB.sq_crc32.restype = ctypes.c_uint32
LIB.sq_code_lengths.argtypes = [ctypes.POINTER(ctypes.c_uint32), ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_uint8)]
LIB.sq_strerror.restype = ctypes.c_char_p

OK, OUTPUT_LIMIT = 0, 13
UNLIMITED = 1 << 40


def _take(out, n):
    data = ctypes.string_at(out, n.value)
    LIB.sq_free(out)
    return data


def inflate(data, limit=1 << 31):
    out, n, used = P(), SZ(), SZ()
    st = LIB.sq_inflate_raw(data, len(data), ctypes.byref(out), ctypes.byref(n), ctypes.byref(used), limit)
    return st, _take(out, n), used.value


def deflate(data, level=6):
    out, n, stats = P(), SZ(), (SZ * 6)()
    assert LIB.sq_deflate_raw(data, len(data), level, ctypes.byref(out), ctypes.byref(n), stats) == 0
    return _take(out, n), dict(zip(("blocks", "stored", "fixed", "dynamic", "literals", "matches"), stats))


def sq_gzip(data, level=6, name=b"", mtime=0):
    out, n = P(), SZ()
    assert LIB.sq_gzip(data, len(data), level, name or None, mtime, ctypes.byref(out), ctypes.byref(n)) == 0
    return _take(out, n)


def sq_gunzip(data, limit=UNLIMITED):
    out, n, members, trailing = P(), SZ(), SZ(), ctypes.c_int()
    st = LIB.sq_gunzip(data, len(data), ctypes.byref(out), ctypes.byref(n), limit, ctypes.byref(members), ctypes.byref(trailing))
    return st, _take(out, n), members.value, bool(trailing.value)


def zlib_raw(data):
    """The reference decoder: (output, bytes consumed) or None if zlib rejects / cannot finish the stream."""
    d = zlib.decompressobj(-15)
    try:
        out = d.decompress(data)
    except zlib.error:
        return None
    return (out, len(data) - len(d.unused_data)) if d.eof else None


def text_corpus(limit=1_500_000):
    import sysconfig
    base = sysconfig.get_paths()["stdlib"]
    chunks, size = [], 0
    for root, _, files in sorted(os.walk(base)):
        for f in sorted(files):
            if f.endswith(".py"):
                with open(os.path.join(root, f), "rb") as fh:
                    chunks.append(fh.read())
                size += len(chunks[-1])
                if size >= limit:
                    return b"".join(chunks)[:limit]
    return b"".join(chunks) or b"fallback text corpus " * 5000


def sample_inputs():
    rnd = random.Random(42)
    t = text_corpus(200_000)
    blk = rnd.randbytes(32768)
    s = {
        "empty": b"", "one": b"x", "two": b"ab", "three": b"abc", "four same": b"aaaa",
        "zeros 1MB": bytes(1 << 20), "ramp": bytes(range(256)) * 400, "random 300K": rnd.randbytes(300_000),
        "text 200K": t, "abab": b"ab" * 100_000, "len-258 runs": b"z" * 258 * 40 + b"y",
        "dist 32768 exactly": blk + blk, "dist 32767": blk[:-1] + blk, "dist 32769": blk + b"Q" + blk,
        "random then zeros": rnd.randbytes(70_000) + bytes(70_000), "zeros then random": bytes(70_000) + rnd.randbytes(70_000),
        "DNA": bytes(rnd.choice(b"ACGT") for _ in range(120_000)),
        "words": b" ".join(rnd.choice([b"alpha", b"beta", b"gamma", b"delta", b"eps"]) for _ in range(50_000)),
        "all 256 bytes shuffled": bytes(rnd.sample(range(256), 256)) * 3,
    }
    for n in (5, 257, 258, 259, 32767, 32768, 32769, 65534, 65535, 65536, 65537, 131071, 131072):
        s[f"random {n}"] = rnd.randbytes(n)
        s[f"half-repeat {n}"] = (rnd.randbytes(n // 2 + 1) * 2)[:n]
    return s


# ───────────────────────────────── building blocks ─────────────────────────────────

class TestCrc32(unittest.TestCase):
    def test_matches_zlib_for_every_alignment_and_length(self):
        rnd = random.Random(1)
        for n in list(range(0, 80)) + [255, 256, 1000, 65536, 100003]:
            data = rnd.randbytes(n)
            for off in (0, 1, 3, 7):
                if off <= n:
                    self.assertEqual(LIB.sq_crc32(0, data[off:], n - off), zlib.crc32(data[off:]))

    def test_running_checksum(self):
        a, b = os.urandom(5000), os.urandom(7000)
        self.assertEqual(LIB.sq_crc32(LIB.sq_crc32(0, a, len(a)), b, len(b)), zlib.crc32(a + b))


def huffman_cost(freqs):
    """Cost of an unrestricted optimal Huffman code (reference)."""
    h = [f for f in freqs if f]
    if len(h) < 2:
        return sum(h)
    heapq.heapify(h)
    cost = 0
    while len(h) > 1:
        a, b = heapq.heappop(h), heapq.heappop(h)
        cost += a + b
        heapq.heappush(h, a + b)
    return cost


def code_lengths(freqs, limit):
    arr = (ctypes.c_uint32 * len(freqs))(*freqs)
    out = (ctypes.c_uint8 * len(freqs))()
    LIB.sq_code_lengths(arr, len(freqs), limit, out)
    return list(out)


class TestHuffmanLengths(unittest.TestCase):
    def check(self, freqs, limit):
        lens = code_lengths(freqs, limit)
        used = [i for i, f in enumerate(freqs) if f]
        self.assertTrue(all((lens[i] > 0) == bool(freqs[i]) for i in range(len(freqs))), "exactly the used symbols get a code")
        if len(used) >= 2:
            self.assertLessEqual(max(lens), limit)
            self.assertEqual(sum(2.0 ** -l for l in lens if l), 1.0, "Kraft sum must be exactly 1: a complete prefix code")
        return lens

    def test_random_distributions_are_complete_and_optimal_when_unconstrained(self):
        rnd = random.Random(9)
        for _ in range(400):
            n = rnd.randint(2, 286)
            f = [rnd.choice([0, 0, 1, rnd.randint(1, 50), rnd.randint(1, 100000)]) for _ in range(n)]
            if sum(1 for x in f if x) < 2:
                continue
            lens = self.check(f, 32)
            self.assertEqual(sum(a * b for a, b in zip(f, lens)), huffman_cost(f), "package-merge must equal Huffman when the limit does not bind")

    def test_limit_binds_on_fibonacci_frequencies_and_stays_valid(self):
        fib = [1, 1]
        while len(fib) < 40:
            fib.append(fib[-1] + fib[-2])
        unrestricted = code_lengths(fib, 40)
        self.assertGreater(max(unrestricted), 15, "this input needs deep trees without a limit")
        for limit in (15, 12, 9, 7):
            lens = self.check(fib, limit)
            self.assertGreaterEqual(sum(a * b for a, b in zip(fib, lens)), huffman_cost(fib))
        l15 = code_lengths(fib, 15)
        self.assertLessEqual(max(l15), 15)

    def test_degenerate_alphabets(self):
        self.assertEqual(code_lengths([0, 0, 0], 15), [0, 0, 0])
        self.assertEqual(code_lengths([0, 5, 0], 15), [0, 1, 0])
        self.assertEqual(code_lengths([3, 0, 9], 15), [1, 0, 1])
        self.assertEqual(sorted(code_lengths([1] * 8, 15)), [3] * 8)
        self.assertEqual(sorted(code_lengths([1] * 19, 7)), [4] * 13 + [5] * 6)   # optimal for 19 equal weights (Kraft: 13/16 + 6/32 = 1)


# ───────────────────────── our compressor, checked by the real zlib ─────────────────────────

class TestCompressorOutputIsValidDeflate(unittest.TestCase):
    def test_every_input_every_level_decodes_with_zlib_and_with_us(self):
        for name, data in sample_inputs().items():
            for level in range(10):
                comp, _ = deflate(data, level)
                with self.subTest(input=name, level=level):
                    self.assertEqual(zlib.decompress(comp, -15), data, "real zlib must decode our stream")
                    st, out, used = inflate(comp)
                    self.assertEqual((st, out, used), (OK, data, len(comp)))

    def test_deterministic(self):
        data = text_corpus(100_000)
        for level in (1, 6, 9):
            self.assertEqual(deflate(data, level)[0], deflate(data, level)[0])

    def test_block_type_choice(self):
        rnd = random.Random(5)
        _, st = deflate(rnd.randbytes(100_000), 6)
        self.assertEqual((st["dynamic"], st["fixed"]), (0, 0), "incompressible data is stored")
        self.assertGreaterEqual(st["stored"], 1)
        _, st = deflate(b"hello", 6)
        self.assertEqual((st["fixed"], st["stored"], st["dynamic"]), (1, 0, 0), "tiny inputs use the fixed code")
        _, st = deflate(text_corpus(300_000), 6)
        self.assertGreater(st["dynamic"], 0)
        self.assertEqual(st["blocks"], st["stored"] + st["fixed"] + st["dynamic"])

    def test_empty_input_matches_zlib_byte_for_byte(self):
        self.assertEqual(deflate(b"", 6)[0], zlib.compress(b"", 6)[2:-4])
        self.assertEqual(deflate(b"", 0)[0], zlib.compressobj(0, zlib.DEFLATED, -15).flush())

    def test_level_zero_is_stored_blocks_of_65535(self):
        data = os.urandom(200_000)
        comp, st = deflate(data, 0)
        self.assertEqual(st["stored"], 4)
        self.assertEqual(len(comp), len(data) + 4 * 5)
        self.assertEqual(zlib.decompress(comp, -15), data)

    def test_better_levels_never_hurt_much_and_long_runs_collapse(self):
        data = text_corpus(400_000)
        sizes = [len(deflate(data, lv)[0]) for lv in range(1, 10)]
        self.assertLess(sizes[8], sizes[0])
        self.assertLess(len(deflate(bytes(10_000_000), 6)[0]), 11_000)

    def test_random_structured_inputs_roundtrip(self):
        rnd = random.Random(2024)
        for i in range(250):
            parts = []
            for _ in range(rnd.randint(1, 12)):
                kind = rnd.randrange(5)
                if kind == 0:
                    parts.append(rnd.randbytes(rnd.randint(0, 3000)))
                elif kind == 1:
                    parts.append(bytes([rnd.randrange(256)]) * rnd.randint(1, 3000))
                elif kind == 2 and parts:
                    p = b"".join(parts)
                    a = rnd.randrange(len(p)); parts.append(p[a:a + rnd.randint(1, 5000)])
                elif kind == 3:
                    alpha = bytes(rnd.sample(range(256), rnd.randint(2, 6)))
                    parts.append(bytes(rnd.choice(alpha) for _ in range(rnd.randint(1, 4000))))
                else:
                    parts.append((rnd.randbytes(rnd.randint(2, 40))) * rnd.randint(2, 200))
            data = b"".join(parts)
            level = rnd.randint(0, 9)
            comp, _ = deflate(data, level)
            self.assertEqual(zlib.decompress(comp, -15), data, f"case {i} level {level}")


OK = 0


class TestCompressionRatioIsCompetitive(unittest.TestCase):
    def test_close_to_zlib_on_real_text(self):
        data = text_corpus(1_200_000)
        report = []
        for level, slack in ((1, 1.0), (3, 1.0), (6, 1.02), (9, 1.02)):
            ours = len(deflate(data, level)[0])
            ref = len(zlib.compress(data, level)) - 6
            report.append(f"level {level}: ours {ours} vs zlib {ref} ({ours / ref:.4f}x)")
            self.assertLessEqual(ours, ref * slack, report[-1])
        print("\n  " + "\n  ".join(report), file=sys.stderr)


# ───────────────────────── our decompressor, fed by the real zlib ─────────────────────────

class TestDecompressorReadsZlib(unittest.TestCase):
    def test_all_levels_strategies_and_memlevels(self):
        for name, data in sample_inputs().items():
            for level in (0, 1, 4, 6, 9):
                for strategy in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FILTERED, zlib.Z_HUFFMAN_ONLY, zlib.Z_RLE, zlib.Z_FIXED):
                    c = zlib.compressobj(level, zlib.DEFLATED, -15, random.Random(level).choice([1, 5, 9]), strategy)
                    comp = c.compress(data) + c.flush()
                    with self.subTest(input=name, level=level, strategy=strategy):
                        self.assertEqual(inflate(comp), (OK, data, len(comp)))

    def test_streams_with_sync_and_full_flush_points(self):
        data = text_corpus(60_000)
        c = zlib.compressobj(6, zlib.DEFLATED, -15)
        comp = b"".join([c.compress(data[:20000]), c.flush(zlib.Z_SYNC_FLUSH), c.compress(data[20000:40000]),
                         c.flush(zlib.Z_FULL_FLUSH), c.compress(data[40000:]), c.flush()])
        self.assertEqual(inflate(comp), (OK, data, len(comp)))

    def test_reports_bytes_consumed_and_ignores_what_follows(self):
        data = b"payload " * 500
        comp = zlib.compress(data)[2:-4]
        st, out, used = inflate(comp + b"TRAILING GARBAGE")
        self.assertEqual((st, out, used), (OK, data, len(comp)))


class TestGzipContainer(unittest.TestCase):
    def test_roundtrip_both_directions_with_python_gzip(self):
        for name, data in list(sample_inputs().items())[:14]:
            self.assertEqual(gzip.decompress(sq_gzip(data, 6)), data, name)
            st, out, members, trailing = sq_gunzip(gzip.compress(data, 6, mtime=0))
            self.assertEqual((st, out, members, trailing), (OK, data, 1, False), name)

    def test_header_fields(self):
        gz = sq_gzip(b"data", 9, b"file.txt", 1700000000)
        self.assertEqual(gz[:4], b"\x1f\x8b\x08\x08")
        self.assertEqual(struct.unpack("<I", gz[4:8])[0], 1700000000)
        self.assertEqual((gz[8], gz[9]), (2, 3))           # XFL=2 for level 9, OS=3 Unix
        self.assertIn(b"file.txt\x00", gz)
        self.assertEqual(sq_gzip(b"x", 1)[8], 4)

    def test_multi_member_files(self):
        parts = [b"first member\n", b"", b"third " * 1000]
        blob = b"".join(gzip.compress(p, mtime=0) for p in parts)
        self.assertEqual(sq_gunzip(blob), (OK, b"".join(parts), 3, False))
        self.assertEqual(gzip.decompress(blob), b"".join(parts))

    def test_optional_header_fields(self):
        body = zlib.compress(b"hello", 6)[2:-4]
        trailer = struct.pack("<II", zlib.crc32(b"hello"), 5)

        def build(flg, extra=b"", name=b"", comment=b"", hcrc=False):
            hdr = b"\x1f\x8b\x08" + bytes([flg]) + struct.pack("<I", 0) + b"\x00\x03"
            if flg & 4:
                hdr += struct.pack("<H", len(extra)) + extra
            if flg & 8:
                hdr += name + b"\x00"
            if flg & 16:
                hdr += comment + b"\x00"
            if flg & 2:
                hdr += struct.pack("<H", zlib.crc32(hdr) & 0xFFFF)
            return hdr + body + trailer

        for flg, kw in [(4, dict(extra=b"EXTRA!")), (8, dict(name=b"n")), (16, dict(comment=b"c")), (2, {}),
                        (4 | 8 | 16 | 2, dict(extra=b"x" * 300, name=b"name", comment=b"a comment"))]:
            self.assertEqual(sq_gunzip(build(flg, **kw))[:2], (OK, b"hello"), f"flags {flg:#x}")
            self.assertEqual(gzip.decompress(build(flg, **kw)), b"hello", "reference agrees the file is valid")
        bad = bytearray(build(2))
        bad[10] ^= 1                                   # corrupt the header CRC16
        self.assertEqual(LIB.sq_strerror(sq_gunzip(bytes(bad))[0]), b"gzip header CRC mismatch")

    def test_trailing_garbage_and_padding(self):
        gz = gzip.compress(b"abc", mtime=0)
        self.assertEqual(sq_gunzip(gz + b"\x00" * 100), (OK, b"abc", 1, True))
        self.assertEqual(sq_gunzip(gz + b"junk"), (OK, b"abc", 1, True))

    def test_every_kind_of_corruption_is_detected(self):
        data = text_corpus(5000)
        gz = bytearray(gzip.compress(data, mtime=0))
        errs = lambda b: LIB.sq_strerror(sq_gunzip(bytes(b))[0]).decode()  # noqa: E731
        bad = bytearray(gz); bad[-8] ^= 0xFF
        self.assertEqual(errs(bad), "crc error")
        bad = bytearray(gz); bad[-4] ^= 0x01
        self.assertEqual(errs(bad), "length error")
        bad = bytearray(gz); bad[0] = 0
        self.assertEqual(errs(bad), "not in gzip format")
        bad = bytearray(gz); bad[2] = 7
        self.assertEqual(errs(bad), "unknown compression method")
        bad = bytearray(gz); bad[3] |= 0x20
        self.assertEqual(errs(bad), "reserved gzip header flags set")
        self.assertNotEqual(sq_gunzip(bytes(gz[:-1]))[0], OK)
        self.assertNotEqual(sq_gunzip(b"")[0], OK)
        self.assertNotEqual(sq_gunzip(bytes(gz[:5]))[0], OK)
        bad = bytearray(gz); bad[len(gz) // 2] ^= 0x10
        self.assertNotEqual(sq_gunzip(bytes(bad))[0], OK, "a flipped payload bit must never decode silently")


# ───────────────────────────── robustness & differential fuzzing ─────────────────────────────

def seed_streams():
    rnd = random.Random(7)
    srcs = [b"", b"a", text_corpus(6000), rnd.randbytes(3000), bytes(5000), b"abcabc" * 700,
            bytes(rnd.choice(b"AB") for _ in range(4000)), (rnd.randbytes(40) * 90)]
    out = []
    for d in srcs:
        for strat in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FIXED, zlib.Z_HUFFMAN_ONLY, zlib.Z_RLE):
            for level in (0, 1, 6, 9):
                c = zlib.compressobj(level, zlib.DEFLATED, -15, 9, strat)
                out.append(c.compress(d) + c.flush())
        for level in (0, 3, 6, 9):
            out.append(deflate(d, level)[0])
    return out


def mutate(rnd, s):
    k = rnd.randrange(8)
    b = bytearray(s)
    if k == 0 and b:
        for _ in range(rnd.randint(1, 3)):
            b[rnd.randrange(len(b))] ^= 1 << rnd.randrange(8)
    elif k == 1 and b:
        b[rnd.randrange(len(b))] = rnd.randrange(256)
    elif k == 2 and b:
        del b[rnd.randrange(len(b))]
    elif k == 3:
        b.insert(rnd.randrange(len(b) + 1), rnd.randrange(256))
    elif k == 4 and b:
        b = b[:rnd.randrange(len(b))]
    elif k == 5:
        b = bytearray(rnd.randbytes(rnd.randint(1, 200)))
    elif k == 6 and len(b) > 4:
        a = rnd.randrange(len(b) - 2)
        b[a:a + 2] = rnd.randbytes(2)
    elif b:
        b[rnd.randrange(min(len(b), 12))] ^= 1 << rnd.randrange(8)       # damage concentrated in block headers
    return bytes(b)


class TestInflateDifferentialFuzz(unittest.TestCase):
    def test_agrees_with_zlib_on_40000_damaged_streams(self):
        rnd = random.Random(31337)
        streams = seed_streams()
        both_ok = both_bad = 0
        problems = []
        for i in range(40000):
            data = mutate(rnd, rnd.choice(streams))
            ref = zlib_raw(data)
            st, out, used = inflate(data, 1 << 28)
            if ref is None:
                if st == OK:
                    problems.append(("we accept, zlib rejects", i, data[:40].hex()))
                else:
                    both_bad += 1
            elif st != OK:
                problems.append(("zlib accepts, we reject: " + LIB.sq_strerror(st).decode(), i, data[:40].hex()))
            elif (out, used) != ref:
                problems.append(("different output/consumed", i, data[:40].hex()))
            else:
                both_ok += 1
        self.assertEqual(problems[:3], [], f"{len(problems)} disagreements")
        self.assertGreater(both_ok, 2000)
        self.assertGreater(both_bad, 10000)
        print(f"\n  40000 damaged streams: {both_ok} accepted identically, {both_bad} rejected by both, 0 disagreements", file=sys.stderr)


class TestRobustness(unittest.TestCase):
    def test_every_truncation_fails_cleanly(self):
        rnd = random.Random(3)
        for data in (text_corpus(3000), rnd.randbytes(2000), bytes(4000), b"xyz" * 300):
            for level in (0, 1, 6):
                comp = deflate(data, level)[0]
                for cut in range(len(comp)):
                    st, out, _ = inflate(comp[:cut])
                    self.assertNotEqual(st, OK, f"prefix {cut}/{len(comp)} must not be accepted")
                    self.assertIsNone(zlib_raw(comp[:cut]))
                    self.assertTrue(data.startswith(out), "whatever was produced before the error must be correct")

    def test_decompression_bomb_is_capped(self):
        bomb = zlib.compress(bytes(150_000_000), 9)[2:-4]
        self.assertLess(len(bomb), 200_000)
        st, out, _ = inflate(bomb, 1_000_000)
        self.assertEqual(st, OUTPUT_LIMIT)
        self.assertLessEqual(len(out), 1_000_000)
        st, out, members, _ = sq_gunzip(b"\x1f\x8b\x08\x00" + bytes(6) + bomb + bytes(8), 5_000_000)
        self.assertEqual(st, OUTPUT_LIMIT)

    def test_pure_noise_never_crashes(self):
        rnd = random.Random(99)
        accepted = 0
        for _ in range(5000):
            st, out, used = inflate(rnd.randbytes(rnd.randint(0, 300)), 1 << 24)
            accepted += st == OK
        self.assertLess(accepted, 500)

    def test_hand_made_invalid_streams(self):
        # BTYPE 3, stored LEN/NLEN mismatch, distance before start, no end-of-block code, over-subscribed lengths
        cases = {b"\x07": "invalid block type", b"\x01\x05\x00\xfb\xff": "invalid stored block lengths",
                 b"\x01\x05\x00\xfa\xff\x01\x02\x03": "unexpected end of compressed data"}   # 2nd: valid header, only 3 of 5 bytes
        for stream, msg in cases.items():
            self.assertEqual(LIB.sq_strerror(inflate(stream)[0]).decode(), msg)
        # A dynamic block whose literal/length code has no code for symbol 256 (end-of-block): zlib rejects it
        # by name, and so must we, long before any data is looked at.
        order = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]
        w = BitWriter()
        w.put(1, 1); w.put(2, 2)            # final block, dynamic Huffman
        w.put(0, 5); w.put(0, 5); w.put(15, 4)   # 257 lit/len codes, 1 distance code, all 19 code-length codes
        for sym in order:
            w.put(1 if sym in (1, 18) else 0, 3)  # code-length alphabet = {1, 18}: both length 1 (a complete code)
        w.put(0, 1); w.put(0, 1)            # lit 0 and lit 1 get code length 1
        w.put(1, 1); w.put(127, 7)          # 138 zeros  (symbols 2..139)
        w.put(1, 1); w.put(106, 7)          # 117 zeros  (symbols 140..256)  -> symbol 256 has length 0
        w.put(0, 1)                         # the one distance code, length 1
        w.put(0, 1)                         # a literal, then the input just stops
        no_eob = w.bytes()
        self.assertEqual(LIB.sq_strerror(inflate(no_eob)[0]).decode(), "invalid code -- missing end-of-block")
        self.assertIsNone(zlib_raw(no_eob), "the reference decoder rejects it too")
        fixed_far = bytes([0x03]) + b""            # fixed block starting with "length 3 distance 1" before any output
        w = BitWriter()
        w.put(1, 1); w.put(1, 2)
        w.huff_fixed_lit(257 - 0)                  # length symbol 257 (=3)
        w.put(0, 5)                                # distance code 0 (=1)
        w.huff_fixed_lit(256)
        st, out, _ = inflate(w.bytes())
        self.assertEqual(LIB.sq_strerror(st).decode(), "invalid distance too far back")
        self.assertIsNone(zlib_raw(w.bytes()))
        del fixed_far


class BitWriter:
    """Tiny independent bit packer used to hand-craft invalid streams."""
    def __init__(self):
        self.bits = []

    def put(self, v, n):
        self.bits += [(v >> i) & 1 for i in range(n)]

    def huff_fixed_lit(self, sym):
        if sym < 144: code, n = 0x30 + sym, 8
        elif sym < 256: code, n = 0x190 + sym - 144, 9
        elif sym < 280: code, n = sym - 256, 7
        else: code, n = 0xC0 + sym - 280, 8
        self.bits += [(code >> (n - 1 - i)) & 1 for i in range(n)]

    def bytes(self):
        b = self.bits + [0] * (-len(self.bits) % 8)
        return bytes(sum(b[i + j] << j for j in range(8)) for i in range(0, len(b), 8))


# ───────────────────────────────────── command line ─────────────────────────────────────

def run(args, cwd, stdin=None):
    return subprocess.run([BIN, *args], cwd=cwd, input=stdin, capture_output=True, timeout=120)


class TestCli(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def path(self, name):
        return os.path.join(self.d, name)

    def write(self, name, data):
        with open(self.path(name), "wb") as f:
            f.write(data)

    def read(self, name):
        with open(self.path(name), "rb") as f:
            return f.read()

    def test_compress_file_is_readable_by_real_gzip_and_back(self):
        data = text_corpus(300_000)
        for level in ("-1", "-6", "-9"):
            self.write("a.txt", data)
            r = run([level, "a.txt"], self.d)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertFalse(os.path.exists(self.path("a.txt")), "the input is replaced, like gzip")
            self.assertEqual(subprocess.run(["gzip", "-dc", self.path("a.txt.gz")], capture_output=True).stdout, data)
            self.assertEqual(subprocess.run(["gzip", "-t", self.path("a.txt.gz")]).returncode, 0)
            self.assertEqual(run(["-d", "a.txt.gz"], self.d).returncode, 0)
            self.assertEqual(self.read("a.txt"), data)

    def test_reads_files_made_by_real_gzip_including_its_flags(self):
        data = text_corpus(200_000)
        self.write("g.txt", data)
        subprocess.run(["gzip", "-9", "-k", self.path("g.txt")], check=True)
        r = run(["-dc", "g.txt.gz"], self.d)
        self.assertEqual(r.stdout, data)
        subprocess.run(["gzip", "-1", "-n", "-f", "-k", self.path("g.txt")], check=True)
        self.assertEqual(run(["-dc", "g.txt.gz"], self.d).stdout, data)

    def test_keep_force_stdout_and_overwrite_protection(self):
        self.write("k.txt", b"keep me\n")
        self.assertEqual(run(["-k", "k.txt"], self.d).returncode, 0)
        self.assertTrue(os.path.exists(self.path("k.txt")) and os.path.exists(self.path("k.txt.gz")))
        r = run(["-k", "k.txt"], self.d)
        self.assertEqual(r.returncode, 1)
        self.assertIn(b"already exists", r.stderr)
        self.assertEqual(run(["-kf", "k.txt"], self.d).returncode, 0)
        r = run(["-c", "k.txt"], self.d)
        self.assertEqual(gzip.decompress(r.stdout), b"keep me\n")
        self.assertTrue(os.path.exists(self.path("k.txt")), "-c leaves the input alone")

    def test_stdin_to_stdout_pipelines(self):
        data = text_corpus(100_000)
        comp = run([], self.d, stdin=data).stdout
        self.assertEqual(gzip.decompress(comp), data)
        self.assertEqual(run(["-d"], self.d, stdin=comp).stdout, data)
        self.assertEqual(run(["-dc"], self.d, stdin=gzip.compress(data)).stdout, data)

    def test_test_and_list_modes_match_gzip(self):
        data = text_corpus(50_000)
        self.write("t.txt", data)
        subprocess.run(["gzip", "-k", self.path("t.txt")], check=True)
        self.assertEqual(run(["-t", "t.txt.gz"], self.d).returncode, 0)
        ours = run(["-l", "t.txt.gz"], self.d).stdout.decode().split("\n")[1].split()
        theirs = subprocess.run(["gzip", "-l", self.path("t.txt.gz")], capture_output=True).stdout.decode().split("\n")[1].split()
        self.assertEqual(ours[:3], theirs[:3], "compressed size, uncompressed size and ratio as printed by gzip -l")
        self.assertEqual(os.path.basename(ours[3]), os.path.basename(theirs[3]))

    def test_corrupt_input_fails_without_touching_anything(self):
        gz = bytearray(gzip.compress(text_corpus(20_000)))
        gz[len(gz) // 2] ^= 0xFF
        self.write("bad.txt.gz", bytes(gz))
        before = set(os.listdir(self.d))
        r = run(["-d", "bad.txt.gz"], self.d)
        self.assertEqual(r.returncode, 1)
        self.assertEqual(set(os.listdir(self.d)), before, "no output file, no leftover temp files, input kept")
        self.assertEqual(run(["-t", "bad.txt.gz"], self.d).returncode, 1)

    def test_error_cases_and_exit_codes(self):
        self.write("plain.txt", b"x")
        self.assertEqual(run(["-d", "plain.txt"], self.d).returncode, 2, "unknown suffix is a warning (2), as in gzip")
        self.assertEqual(run(["nope.txt"], self.d).returncode, 1)
        os.mkdir(self.path("dir"))
        self.assertEqual(run(["dir"], self.d).returncode, 2)
        self.write("z.gz", gzip.compress(b"x"))
        self.assertEqual(run(["z.gz"], self.d).returncode, 2, "already has a .gz suffix")
        self.assertEqual(run(["--bogus"], self.d).returncode, 1)
        self.assertEqual(run(["--help"], self.d).returncode, 0)
        r = run(["-d", "-f"], self.d, stdin=b"not gzip at all")
        self.assertEqual(r.returncode, 1)
        self.assertIn(b"not in gzip format", r.stderr)

    def test_trailing_garbage_is_a_warning_not_a_failure(self):
        self.write("g.gz", gzip.compress(b"payload") + b"garbage")
        r = run(["-dc", "g.gz"], self.d)
        self.assertEqual((r.stdout, r.returncode), (b"payload", 2))

    def test_name_and_mtime_roundtrip(self):
        self.write("m.txt", b"time")
        os.utime(self.path("m.txt"), (1_600_000_000, 1_600_000_000))
        run(["m.txt"], self.d)
        raw = self.read("m.txt.gz")
        self.assertEqual(struct.unpack("<I", raw[4:8])[0], 1_600_000_000)
        self.assertIn(b"m.txt\x00", raw)
        run(["-d", "m.txt.gz"], self.d)
        self.assertEqual(int(os.stat(self.path("m.txt")).st_mtime), 1_600_000_000)
        run(["-n", "-k", "m.txt"], self.d)
        raw = self.read("m.txt.gz")
        self.assertEqual((raw[3], raw[4:8]), (0, b"\0\0\0\0"), "-n stores neither name nor time")

    def test_multiple_files_and_stats_option(self):
        for n in ("one", "two", "three"):
            self.write(n, n.encode() * 1000)
        r = run(["-k", "--stats", "one", "two", "three"], self.d)
        self.assertEqual(r.returncode, 0)
        self.assertEqual(r.stderr.count(b"blocks="), 3)
        for n in ("one", "two", "three"):
            self.assertEqual(gzip.decompress(self.read(n + ".gz")), n.encode() * 1000)

    def test_binary_data_and_empty_file(self):
        for name, data in (("empty", b""), ("bin", os.urandom(100_000)), ("zeros", bytes(2_000_000))):
            self.write(name, data)
            self.assertEqual(run(["-k", name], self.d).returncode, 0, name)
            self.assertEqual(gzip.decompress(self.read(name + ".gz")), data, name)
            os.remove(self.path(name))
            self.assertEqual(run(["-d", name + ".gz"], self.d).returncode, 0, name)
            self.assertEqual(self.read(name), data, name)


if __name__ == "__main__":
    if not os.path.exists(BIN):
        sys.exit(f"{BIN} not found - run `make` first")
    unittest.main(verbosity=1)
