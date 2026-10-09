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
