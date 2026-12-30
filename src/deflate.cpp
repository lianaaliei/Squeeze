#include "deflate.hpp"

#include <algorithm>
#include <cstring>

#include "tables.hpp"

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the match finder assumes little-endian loads");

namespace sq {

// ───────────────────────── Huffman code construction ─────────────────────────

std::vector<uint8_t> limited_code_lengths(const uint32_t* freq, int n, int max_len) {
    std::vector<uint8_t> len(size_t(n), 0);
    std::vector<int> syms;
    for (int i = 0; i < n; i++)
        if (freq[i]) syms.push_back(i);
    if (syms.empty()) return len;
    if (syms.size() == 1) {
        len[size_t(syms[0])] = 1;
        return len;
    }
    std::sort(syms.begin(), syms.end(), [&](int a, int b) { return freq[a] != freq[b] ? freq[a] < freq[b] : a < b; });

    struct Node {
        uint64_t w;
        int sym, a, b;  // sym >= 0 for a leaf; a, b are child indices of a package
    };
    std::vector<Node> pool;
    std::vector<int> leaves;
    for (int s : syms) {
        pool.push_back({freq[s], s, -1, -1});
        leaves.push_back(int(pool.size()) - 1);
    }
    std::vector<int> cur = leaves;
    for (int level = 1; level < max_len; level++) {
        std::vector<int> pk;
        for (size_t i = 0; i + 1 < cur.size(); i += 2) {
            Node pkg{pool[size_t(cur[i])].w + pool[size_t(cur[i + 1])].w, -1, cur[i], cur[i + 1]};
            pool.push_back(pkg);
            pk.push_back(int(pool.size()) - 1);
        }
        std::vector<int> merged;
        merged.reserve(leaves.size() + pk.size());
        size_t i = 0, j = 0;
        while (i < leaves.size() || j < pk.size()) {
            if (j >= pk.size() || (i < leaves.size() && pool[size_t(leaves[i])].w <= pool[size_t(pk[j])].w))
                merged.push_back(leaves[i++]);
            else
                merged.push_back(pk[j++]);
        }
        cur = std::move(merged);
    }
    size_t take = 2 * syms.size() - 2;
    std::vector<int> stack(cur.begin(), cur.begin() + long(take));
    while (!stack.empty()) {
        int id = stack.back();
        stack.pop_back();
        const Node& nd = pool[size_t(id)];
        if (nd.sym >= 0) {
            len[size_t(nd.sym)]++;
        } else {
            stack.push_back(nd.a);
            stack.push_back(nd.b);
        }
    }
    return len;
}

namespace {

/// Canonical code assignment (RFC 1951 3.2.2), stored bit-reversed because Huffman codes are
/// packed starting from their most significant bit into an LSB-first stream.
void make_codes(const uint8_t* lens, int n, uint16_t* codes) {
    uint16_t bl_count[16] = {0}, next[16] = {0};
    for (int i = 0; i < n; i++) bl_count[lens[i]]++;
    bl_count[0] = 0;
    uint32_t code = 0;
    for (int b = 1; b <= 15; b++) {
        code = (code + bl_count[b - 1]) << 1;
        next[b] = uint16_t(code);
    }
    for (int i = 0; i < n; i++) {
        int l = lens[i];
        if (!l) {
            codes[i] = 0;
            continue;
        }
        uint32_t c = next[l]++, rev = 0;
        for (int b = 0; b < l; b++) rev |= ((c >> b) & 1u) << (l - 1 - b);
        codes[i] = uint16_t(rev);
    }
}

struct Tables {
    uint8_t lcode[259];    // match length 3..258 -> length-symbol index 0..28
    uint8_t dcode[32769];  // distance 1..32768   -> distance code 0..29
    Tables() {
        for (int s = 0; s < 29; s++)
            for (int i = 0; i < (1 << LEXT[s]); i++) {
                int l = LBASE[s] + i;
                if (l <= 258) lcode[l] = uint8_t(s);
            }
        lcode[258] = 28;  // 258 must use symbol 285, not 284 + 31
        for (int c = 0; c < 30; c++)
            for (int i = 0; i < (1 << DEXT[c]); i++) {
                int d = DBASE[c] + i;
                if (d <= 32768) dcode[d] = uint8_t(c);
            }
    }
};
const Tables& tables() {
    static const Tables t;
    return t;
}

struct BitWriter {
    std::vector<uint8_t>& out;
    uint64_t acc = 0;
    int n = 0;
    explicit BitWriter(std::vector<uint8_t>& o) : out(o) {}
    void put(uint32_t v, int bits) {
        acc |= uint64_t(v) << n;
        n += bits;
        while (n >= 8) {
            out.push_back(uint8_t(acc & 0xFF));
            acc >>= 8;
            n -= 8;
        }
    }
    void align() {
        if (n > 0) {
            out.push_back(uint8_t(acc & 0xFF));
            acc = 0;
            n = 0;
        }
    }
};

struct Tok {
    uint16_t v;     // literal byte, or match length
    uint16_t dist;  // 0 = literal
};

/// Deflate requires every Huffman code to be usable; make sure at least two symbols exist so the
/// code is complete (zlib does the same).
void force_two(uint32_t* freq, int n) {
    int used = 0;
    for (int i = 0; i < n; i++) used += freq[i] != 0;
    for (int i = 0; used < 2 && i < n; i++)
        if (!freq[i]) {
            freq[i] = 1;
            used++;
        }
}

int fixed_lit_len(int s) { return s < 144 ? 8 : s < 256 ? 9 : s < 280 ? 7 : 8; }

void write_block(BitWriter& bw, const Tok* toks, size_t ntok, const uint8_t* raw, size_t rawlen, bool final,
                 DeflateStats* st) {
    const Tables& T = tables();
    uint32_t lf[286] = {0}, df[30] = {0};
    uint64_t extra = 0;
    for (size_t i = 0; i < ntok; i++) {
        if (!toks[i].dist) {
            lf[toks[i].v]++;
        } else {
            int ls = T.lcode[toks[i].v], dc = T.dcode[toks[i].dist];
            lf[257 + ls]++;
            df[dc]++;
            extra += LEXT[ls] + DEXT[dc];
        }
    }
    lf[256] = 1;

    // dynamic tables
    uint32_t lf2[286], df2[30];
    std::memcpy(lf2, lf, sizeof lf);
    std::memcpy(df2, df, sizeof df);
    force_two(lf2, 286);
    force_two(df2, 30);
    std::vector<uint8_t> litlen = limited_code_lengths(lf2, 286, 15);
    std::vector<uint8_t> dstlen = limited_code_lengths(df2, 30, 15);
    int nlit = 286, ndist = 30;
    while (nlit > 257 && !litlen[size_t(nlit - 1)]) nlit--;
    while (ndist > 1 && !dstlen[size_t(ndist - 1)]) ndist--;

    // run-length encode the combined code-length sequence (runs may cross the lit/dist boundary)
    std::vector<uint8_t> all(litlen.begin(), litlen.begin() + nlit);
    all.insert(all.end(), dstlen.begin(), dstlen.begin() + ndist);
    struct Rle {
        uint8_t sym, extra;
    };
    std::vector<Rle> rle;
    for (size_t i = 0; i < all.size();) {
        uint8_t v = all[i];
        size_t run = 1;
        while (i + run < all.size() && all[i + run] == v) run++;
        if (v == 0) {
            if (run >= 11) {
                size_t r = std::min<size_t>(run, 138);
                rle.push_back({18, uint8_t(r - 11)});
                i += r;
            } else if (run >= 3) {
                rle.push_back({17, uint8_t(run - 3)});
                i += run;
            } else {
                rle.push_back({0, 0});
                i++;
            }
        } else {
            rle.push_back({v, 0});
            i++;
            size_t rem = run - 1;
            while (rem >= 3) {
                size_t r = std::min<size_t>(rem, 6);
                rle.push_back({16, uint8_t(r - 3)});
                i += r;
                rem -= r;
            }
        }
    }
    uint32_t clf[19] = {0};
    uint64_t rle_extra = 0;
    for (const Rle& r : rle) {
        clf[r.sym]++;
        rle_extra += r.sym == 16 ? 2 : r.sym == 17 ? 3 : r.sym == 18 ? 7 : 0;
    }
    uint32_t clf2[19];
    std::memcpy(clf2, clf, sizeof clf);
    force_two(clf2, 19);
    std::vector<uint8_t> cllen = limited_code_lengths(clf2, 19, 7);
    int hclen = 19;
    while (hclen > 4 && !cllen[CL_ORDER[hclen - 1]]) hclen--;

    // exact cost of each block type, in bits
    uint64_t dyn = 3 + 14 + 3 * uint64_t(hclen) + rle_extra + extra;
    for (int i = 0; i < 19; i++) dyn += uint64_t(clf[i]) * cllen[size_t(i)];
    uint64_t fix = 3 + extra;
    for (int i = 0; i < 286; i++) {
        dyn += uint64_t(lf[i]) * litlen[size_t(i)];
        fix += uint64_t(lf[i]) * uint64_t(fixed_lit_len(i));
    }
    for (int i = 0; i < 30; i++) {
        dyn += uint64_t(df[i]) * dstlen[size_t(i)];
        fix += uint64_t(df[i]) * 5;
    }
    uint64_t chunks = std::max<uint64_t>(1, (rawlen + 65534) / 65535);
    uint64_t sto = chunks * (3 + 7 + 32) + 8 * uint64_t(rawlen);

    if (st) st->blocks++;
    if (sto < std::min(dyn, fix)) {
        if (st) st->stored++;
        size_t off = 0;
        do {
            size_t len = std::min<size_t>(rawlen - off, 65535);
            bool lastchunk = off + len == rawlen;
            bw.put(final && lastchunk ? 1 : 0, 1);
            bw.put(0, 2);
            bw.align();
            bw.put(uint32_t(len), 16);
            bw.put(uint32_t(~len) & 0xFFFFu, 16);
            bw.out.insert(bw.out.end(), raw + off, raw + off + len);
            off += len;
        } while (off < rawlen);
        return;
    }

    uint8_t fl[288], fd[30];
    uint16_t lcodes[288], dcodes[30];
    const uint8_t *LL, *DL;
    if (fix <= dyn) {
        if (st) st->fixed++;
        for (int i = 0; i < 288; i++) fl[i] = uint8_t(fixed_lit_len(i));
        for (int i = 0; i < 30; i++) fd[i] = 5;
        LL = fl;
        DL = fd;
        make_codes(fl, 288, lcodes);
        make_codes(fd, 30, dcodes);
        bw.put(final ? 1 : 0, 1);
        bw.put(1, 2);
    } else {
        if (st) st->dynamic++;
        LL = litlen.data();
        DL = dstlen.data();
        make_codes(litlen.data(), 286, lcodes);
        make_codes(dstlen.data(), 30, dcodes);
        uint16_t clcodes[19];
        make_codes(cllen.data(), 19, clcodes);
        bw.put(final ? 1 : 0, 1);
        bw.put(2, 2);
        bw.put(uint32_t(nlit - 257), 5);
        bw.put(uint32_t(ndist - 1), 5);
        bw.put(uint32_t(hclen - 4), 4);
        for (int i = 0; i < hclen; i++) bw.put(cllen[CL_ORDER[i]], 3);
        for (const Rle& r : rle) {
            bw.put(clcodes[r.sym], cllen[r.sym]);
            if (r.sym == 16) bw.put(r.extra, 2);
            else if (r.sym == 17) bw.put(r.extra, 3);
            else if (r.sym == 18) bw.put(r.extra, 7);
        }
    }
    for (size_t i = 0; i < ntok; i++) {
        const Tok& t = toks[i];
        if (!t.dist) {
            bw.put(lcodes[t.v], LL[t.v]);
        } else {
            int ls = T.lcode[t.v], dc = T.dcode[t.dist];
            bw.put(lcodes[257 + ls], LL[257 + ls]);
            if (LEXT[ls]) bw.put(uint32_t(t.v - LBASE[ls]), LEXT[ls]);
            bw.put(dcodes[dc], DL[dc]);
            if (DEXT[dc]) bw.put(uint32_t(t.dist - DBASE[dc]), DEXT[dc]);
        }
    }
    bw.put(lcodes[256], LL[256]);
}

// ───────────────────────────── LZ77 match finder ─────────────────────────────

struct LevelCfg {
    uint16_t good, lazy, nice, chain;
    bool lazy_matching;
};
// Tuning table in the style of zlib's. Levels 1-3 parse greedily and ignore `lazy`. Unlike zlib they index the
// interior of *every* match: measured on real text that costs no speed and gives ~8% smaller output
// (zlib skips long matches' interiors, which starves the hash chains of candidates).
const LevelCfg CFG[10] = {{0, 0, 0, 0, false},      {4, 4, 8, 4, false},       {4, 5, 16, 8, false},
                          {4, 6, 32, 32, false},    {4, 4, 16, 16, true},      {8, 16, 32, 32, true},
                          {8, 16, 128, 128, true},  {8, 32, 128, 256, true},   {32, 128, 258, 1024, true},
                          {32, 258, 258, 4096, true}};

constexpr size_t WINDOW = 32768, MASK = WINDOW - 1, HASH_BITS = 15;

inline uint32_t match_len(const uint8_t* a, const uint8_t* b, uint32_t max) {
    uint32_t i = 0;
    while (i + 8 <= max) {
        uint64_t x, y;
        std::memcpy(&x, a + i, 8);
        std::memcpy(&y, b + i, 8);
        uint64_t d = x ^ y;
        if (d) return i + uint32_t(__builtin_ctzll(d) >> 3);
        i += 8;
    }
    while (i < max && a[i] == b[i]) i++;
    return i;
}

class Matcher {
   public:
    Matcher(const uint8_t* in, size_t n, const LevelCfg& cfg)
        : in_(in), n_(n), cfg_(cfg), head_(size_t(1) << HASH_BITS, 0), prev_(WINDOW, 0) {}

    /// Index every position < q (positions without three bytes ahead cannot be hashed).
    void insert_upto(size_t q) {
        size_t lim = n_ >= 2 ? std::min(q, n_ - 2) : 0;
        for (; next_ < lim; next_++) {
            uint32_t h = hash(next_);
            prev_[next_ & MASK] = head_[h];
            head_[h] = uint32_t(next_ + 1);
        }
        if (next_ < q) next_ = q;
    }

    /// Longest match at `p` that is strictly longer than max(prev_len, 2); 0 if none.
    uint32_t find(size_t p, uint32_t prev_len, uint32_t& best_dist) const {
        size_t avail = n_ - p;
        if (avail < 3) return 0;
        uint32_t maxlen = uint32_t(std::min<size_t>(258, avail));
        uint32_t best = std::max<uint32_t>(prev_len, 2);
        uint32_t chain = cfg_.chain;
        if (prev_len >= cfg_.good) chain >>= 2;
        if (chain == 0) chain = 1;
        uint32_t nice = std::min<uint32_t>(cfg_.nice, maxlen);
        const uint8_t* cur = in_ + p;
        uint32_t found = 0;
        uint32_t c1 = head_[hash(p)];
        while (c1 && chain--) {
            size_t cand = c1 - 1;
            size_t dist = p - cand;
            if (dist > WINDOW) break;
            if (best >= maxlen) break;
            const uint8_t* m = in_ + cand;
            if (m[best] == cur[best]) {
                uint32_t len = match_len(m, cur, maxlen);
                if (len > best) {
                    best = len;
                    best_dist = uint32_t(dist);
                    found = len;
                    if (len >= nice) break;
                }
            }
            uint32_t nxt = prev_[cand & MASK];
            if (nxt == 0 || size_t(nxt - 1) >= cand) break;  // chains must strictly move backwards
            c1 = nxt;
        }
        return found;
    }

   private:
    uint32_t hash(size_t p) const {
        uint32_t v = uint32_t(in_[p]) | (uint32_t(in_[p + 1]) << 8) | (uint32_t(in_[p + 2]) << 16);
        return (v * 0x9E3779B1u) >> (32 - HASH_BITS);
    }
    const uint8_t* in_;
    size_t n_;
    const LevelCfg& cfg_;
    std::vector<uint32_t> head_, prev_;
    size_t next_ = 0;
};

constexpr size_t BLOCK_TOKENS = size_t(1) << 15;

}  // namespace

std::vector<uint8_t> deflate_raw(const uint8_t* in, size_t n, int level, DeflateStats* stats) {
    if (level < 0 || level > 9) level = 6;
    std::vector<uint8_t> out;
    out.reserve(n / 2 + 64);
    BitWriter bw(out);

    if (level == 0) {
        size_t off = 0;
        do {
            size_t len = std::min<size_t>(n - off, 65535);
            bool last = off + len == n;
            bw.put(last ? 1 : 0, 1);
            bw.put(0, 2);
            bw.align();
            bw.put(uint32_t(len), 16);
            bw.put(uint32_t(~len) & 0xFFFFu, 16);
            out.insert(out.end(), in + off, in + off + len);
            off += len;
            if (stats) stats->stored++, stats->blocks++;
        } while (off < n);
        return out;
    }

    const LevelCfg& cfg = CFG[level];
    Matcher m(in, n, cfg);
    std::vector<Tok> toks;
    toks.reserve(BLOCK_TOKENS);
    size_t blk_start = 0, emitted = 0;
    bool flushed_any = false;

    auto flush = [&](bool final) {
        write_block(bw, toks.data(), toks.size(), in + blk_start, emitted - blk_start, final, stats);
        blk_start = emitted;
        toks.clear();
        flushed_any = true;
    };
    auto push_lit = [&](uint8_t b) {
        toks.push_back({b, 0});
        emitted++;
        if (stats) stats->literals++;
        if (toks.size() == BLOCK_TOKENS) flush(emitted == n);
    };
    auto push_match = [&](uint32_t len, uint32_t dist) {
        toks.push_back({uint16_t(len), uint16_t(dist)});  // dist <= 32768 fits in 16 bits
        emitted += len;
        if (stats) stats->matches++;
        if (toks.size() == BLOCK_TOKENS) flush(emitted == n);
    };

    size_t p = 0;
    bool pending = false;
    uint32_t pend_len = 0, pend_dist = 0;
    while (p < n) {
        m.insert_upto(p);
        uint32_t len = 0, dist = 0;
        if (!pending || pend_len < cfg.lazy) {
            len = m.find(p, pending ? pend_len : 2, dist);
            if (len == 3 && dist > 4096) len = 0;  // a far 3-byte match costs more than three literals
        }
        if (pending) {
            if (len > pend_len) {
                push_lit(in[p - 1]);
                pend_len = len;
                pend_dist = dist;
                p++;
            } else {
                push_match(pend_len, pend_dist);
                p = p - 1 + pend_len;
                pending = false;
            }
        } else if (len >= 3) {
            if (cfg.lazy_matching && len < cfg.lazy) {
                pending = true;
                pend_len = len;
                pend_dist = dist;
                p++;
            } else {
                push_match(len, dist);
                p += len;
            }
        } else {
            push_lit(in[p]);
            p++;
        }
    }
    if (pending) push_match(pend_len, pend_dist);
    if (!toks.empty() || !flushed_any) flush(true);
    bw.align();
    return out;
}

}  // namespace sq
