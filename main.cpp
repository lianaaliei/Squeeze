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

void do_decompress(const std::string& label, const Bytes& in, mode_t mode, const std::string& out_path, bool is_stdin) {
    Bytes out;
    sq::GzipInfo info;
    sq::Status s = sq::gzip_decompress(in.data(), in.size(), out, &info);
    if (s != sq::Status::Ok) return fail(label, sq::describe(s));
    if (info.trailing_garbage) warn(label, "decompression OK, trailing garbage ignored");
    if (O.test) {
        if (O.verbose) std::fprintf(stderr, "%s:\t OK\n", label.c_str());
        return;
    }
    if (is_stdin || O.to_stdout) {
        if (!write_stdout(out)) fail(label, "write error");
        return;
    }
    if (!O.force && ::access(out_path.c_str(), F_OK) == 0) return fail(out_path, "already exists; not overwritten (use -f)");
    if (!write_file(out_path, out, mode, O.noname ? 0 : time_t(info.mtime))) return fail(out_path, "cannot write output file");
    if (!O.keep) ::unlink(label.c_str());
    if (O.verbose) std::fprintf(stderr, "%s:\t%5.1f%% -- %s %s\n", label.c_str(), percent(out.size(), in.size()), O.keep ? "created" : "replaced with", out_path.c_str());
}

void do_list(const std::string& label, const Bytes& in) {
    if (in.size() < 18 || in[0] != 0x1F || in[1] != 0x8B) return fail(label, "not in gzip format");
    // gzip reports the ratio of the DEFLATE payload alone (header and trailer excluded), so find where it starts.
    size_t p = 10;
    uint8_t flg = in[3];
    if ((flg & 4) && in.size() >= p + 2) p += 2 + (size_t(in[p]) | size_t(in[p + 1]) << 8);
    for (uint8_t bit : {uint8_t(8), uint8_t(16)})
        if (flg & bit) {
            while (p < in.size() && in[p]) p++;
            p++;
        }
    if (flg & 2) p += 2;
    size_t payload = in.size() > p + 8 ? in.size() - p - 8 : 0;
    uint32_t isize = uint32_t(in[in.size() - 4]) | uint32_t(in[in.size() - 3]) << 8 | uint32_t(in[in.size() - 2]) << 16 | uint32_t(in[in.size() - 1]) << 24;
    std::string name = ends_with(label, ".gz") ? label.substr(0, label.size() - 3) : label;
    std::printf("%19zu %19u %5.1f%% %s\n", in.size(), isize, percent(isize, payload), name.c_str());
}

void process(const std::string& path) {
    bool is_stdin = path.empty();
    Bytes in;
    mode_t mode = 0644;
    uint32_t mtime = 0;
    if (is_stdin) {
        if (!read_stream(stdin, in)) return fail("stdin", "read error");
    } else {
        struct stat sb;
        if (::stat(path.c_str(), &sb) != 0) return fail(path, "No such file or directory");
        if (S_ISDIR(sb.st_mode)) return warn(path, "is a directory -- ignored");
        if (!S_ISREG(sb.st_mode)) return warn(path, "not a regular file -- ignored");
        if (!read_file(path, in)) return fail(path, "cannot read file");
        mode = sb.st_mode;
        mtime = uint32_t(sb.st_mtime);
    }
    std::string label = is_stdin ? "stdin" : path;
    if (O.list) return do_list(label, in);
    if (O.decompress || O.test) {
        std::string out_path;
        if (!is_stdin && !O.to_stdout && !O.test) {
            if (ends_with(path, ".gz")) out_path = path.substr(0, path.size() - 3);
            else if (ends_with(path, ".tgz")) out_path = path.substr(0, path.size() - 4) + ".tar";
            else return warn(path, "unknown suffix -- ignored");
        }
        return do_decompress(label, in, mode, out_path, is_stdin);
    }
    if (!is_stdin && !O.to_stdout && (ends_with(path, ".gz") || ends_with(path, ".tgz"))) return warn(path, "already has a .gz suffix -- unchanged");
    do_compress(label, in, is_stdin ? "" : base_name(path), mtime, mode, path + ".gz", is_stdin);
}

void usage(FILE* to) {
    std::fprintf(to,
                 "usage: squeeze [-cdfhklnqtv123456789] [FILE...]\n"
                 "  -d decompress   -c write to stdout   -k keep input files   -f overwrite\n"
                 "  -t test         -l list              -n no name/mtime      -v verbose\n"
                 "  -q quiet        -1..-9 level (-1 fastest, -9 best, default -6)\n"
                 "  --stats print deflate block statistics\n"
                 "With no FILE, read standard input and write standard output.\n");
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> files;
    bool no_more_opts = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (no_more_opts || a.size() < 2 || a[0] != '-') { files.push_back(a); continue; }
        if (a == "--") { no_more_opts = true; continue; }
        if (a == "--help") { usage(stdout); return 0; }
        if (a == "--stats") { O.stats = true; continue; }
        if (a == "--fast") { O.level = 1; continue; }
        if (a == "--best") { O.level = 9; continue; }
        if (a[1] == '-') { std::fprintf(stderr, "squeeze: unknown option %s\n", a.c_str()); usage(stderr); return 1; }
        for (size_t k = 1; k < a.size(); k++) {
            char c = a[k];
            if (c >= '1' && c <= '9') O.level = c - '0';
            else if (c == 'd') O.decompress = true;
            else if (c == 'c') O.to_stdout = true;
            else if (c == 'k') O.keep = true;
            else if (c == 'f') O.force = true;
            else if (c == 't') O.test = true;
            else if (c == 'l') O.list = true;
            else if (c == 'n') O.noname = true;
            else if (c == 'v') O.verbose = true;
            else if (c == 'q') O.quiet = true;
            else if (c == 'h') { usage(stdout); return 0; }
            else { std::fprintf(stderr, "squeeze: invalid option -%c\n", c); usage(stderr); return 1; }
        }
    }
    if (O.list) {
        std::printf("         compressed        uncompressed  ratio uncompressed_name\n");
    }
    if (files.empty()) {
        if (!O.decompress && !O.test && !O.list && ::isatty(STDOUT_FILENO)) {
            std::fprintf(stderr, "squeeze: compressed data not written to a terminal. Use -f to force.\n");
            if (!O.force) return 1;
        }
        process("");
    } else {
        for (const std::string& f : files) process(f);
    }
    std::fflush(stdout);
    return exit_code;
}
