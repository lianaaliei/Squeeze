#!/usr/bin/env python3
"""Compression ratio and speed of squeeze vs. zlib on several kinds of data (single core, in-process)."""
import os
import random
import sys
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_squeeze import deflate, inflate, text_corpus  # noqa: E402


def binary_corpus(limit=2_000_000):
    out, size = [], 0
    for d in ("/usr/bin", "/usr/lib/x86_64-linux-gnu"):
        for f in sorted(os.listdir(d)) if os.path.isdir(d) else []:
            p = os.path.join(d, f)
            if os.path.isfile(p) and not os.path.islink(p):
                with open(p, "rb") as fh:
                    out.append(fh.read(300_000))
                size += len(out[-1])
                if size >= limit:
                    return b"".join(out)[:limit]
    return b"".join(out)


def best(fn, reps=3):
    t = float("inf")
    for _ in range(reps):
        t0 = time.perf_counter()
        r = fn()
        t = min(t, time.perf_counter() - t0)
    return r, t


def main():
    rnd = random.Random(1)
    corpora = {
        "Python source": text_corpus(2_000_000),
        "ELF binaries": binary_corpus(),
        "DNA (ACGT)": bytes(rnd.choice(b"ACGT") for _ in range(1_500_000)),
        "JSON-like": b",".join(b'{"id":%d,"name":"user%d","tags":["a","b"],"ok":true}' % (i, i % 97) for i in range(40_000)),
        "random bytes": rnd.randbytes(1_500_000),
        "zeros": bytes(8_000_000),
    }
    print(f"{'data':<14}{'size':>9} | {'level':>5} | {'squeeze':>9} {'zlib':>9} {'ratio':>6} | {'sq comp':>9} {'zlib comp':>10} | {'sq decomp':>10} {'zlib decomp':>12}")
    for name, data in corpora.items():
        mb = len(data) / 1e6
        for level in (1, 6, 9):
            (ours, _), t_oc = best(lambda: deflate(data, level))
            ref, t_zc = best(lambda: _zraw(data, level))
            _, t_od = best(lambda: inflate(ours))
            _, t_zd = best(lambda: zlib.decompress(ours, -15))
            print(f"{name:<14}{len(data):>9} | {level:>5} | {len(ours):>9} {len(ref):>9} {len(ours) / len(ref):>6.3f} | "
                  f"{mb / t_oc:>6.0f} MB/s {mb / t_zc:>6.0f} MB/s | {mb / t_od:>7.0f} MB/s {mb / t_zd:>8.0f} MB/s")
        print()


def _zraw(data, level):
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    return c.compress(data) + c.flush()


if __name__ == "__main__":
    main()
