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
