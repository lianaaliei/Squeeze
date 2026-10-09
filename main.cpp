// squeeze - a gzip-compatible compressor/decompressor.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gzip.hpp"

using Bytes = std::vector<uint8_t>;

namespace {

struct Opts {
    bool decompress = false, to_stdout = false, keep = false, force = false, test = false, list = false;
    bool noname = false, verbose = false, quiet = false, stats = false;
    int level = 6;
} O;

int exit_code = 0;
void fail(const std::string& file, const std::string& msg) {
    if (!O.quiet) std::fprintf(stderr, "squeeze: %s: %s\n", file.c_str(), msg.c_str());
    exit_code = 1;
}
void warn(const std::string& file, const std::string& msg) {
    if (!O.quiet) std::fprintf(stderr, "squeeze: %s: %s\n", file.c_str(), msg.c_str());
    if (!exit_code) exit_code = 2;
}

bool read_stream(FILE* f, Bytes& out) {
    uint8_t buf[1 << 16];
    size_t k;
    while ((k = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + k);
    return !std::ferror(f);
}

bool read_file(const std::string& path, Bytes& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    bool ok = read_stream(f, out);
    std::fclose(f);
    return ok;
}

/// Write via a temporary file and rename, so a failure never leaves a half-written output behind.
bool write_file(const std::string& path, const Bytes& data, mode_t mode, time_t mtime) {
    std::string tmp = path + ".squeeze-tmp-" + std::to_string(getpid());
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_EXCL, mode & 0777);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < data.size()) {
        ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w <= 0) {
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        off += size_t(w);
    }
    if (::close(fd) != 0 || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (mtime) {
        struct utimbuf ut = {mtime, mtime};
        ::utime(path.c_str(), &ut);
    }
    return true;
}

bool write_stdout(const Bytes& d) { return d.empty() || std::fwrite(d.data(), 1, d.size(), stdout) == d.size(); }

bool ends_with(const std::string& s, const char* suf) {
    size_t n = std::strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

std::string base_name(const std::string& p) {
    size_t i = p.find_last_of('/');
    return i == std::string::npos ? p : p.substr(i + 1);
}

void print_stats(const sq::DeflateStats& s) {
    std::fprintf(stderr, "blocks=%zu stored=%zu fixed=%zu dynamic=%zu literals=%zu matches=%zu\n", s.blocks, s.stored,
                 s.fixed, s.dynamic, s.literals, s.matches);
}

double percent(size_t from, size_t to) { return from ? 100.0 * (double(from) - double(to)) / double(from) : 0.0; }

void do_compress(const std::string& label, const Bytes& in, const std::string& name, uint32_t mtime, mode_t mode,
                 const std::string& out_path, bool is_stdin) {
    sq::DeflateStats st;
    Bytes out = sq::gzip_compress(in.data(), in.size(), O.level, O.noname ? "" : name, O.noname ? 0 : mtime, O.stats ? &st : nullptr);
    if (O.stats) print_stats(st);
    if (is_stdin || O.to_stdout) {
        if (!write_stdout(out)) return fail(label, "write error");
        if (O.verbose) std::fprintf(stderr, "%s:\t%5.1f%%\n", label.c_str(), percent(in.size(), out.size()));
        return;
    }
    if (!O.force && ::access(out_path.c_str(), F_OK) == 0) return fail(out_path, "already exists; not overwritten (use -f)");
    if (!write_file(out_path, out, mode, O.noname ? 0 : time_t(mtime))) return fail(out_path, "cannot write output file");
    if (!O.keep) ::unlink(label.c_str());
    if (O.verbose)
        std::fprintf(stderr, "%s:\t%5.1f%% -- %s %s\n", label.c_str(), percent(in.size(), out.size()), O.keep ? "created" : "replaced with", out_path.c_str());
}
