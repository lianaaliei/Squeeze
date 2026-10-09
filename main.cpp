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
