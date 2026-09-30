CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra -Wpedantic -Wshadow
LIB      := src/inflate.cpp src/deflate.cpp src/crc32.cpp src/gzip.cpp
SRC      := $(LIB) src/capi.cpp

libsqueeze.so: $(SRC) src/*.hpp
	$(CXX) $(CXXFLAGS) -fPIC -shared $(SRC) -o $@

squeeze: $(LIB) src/main.cpp src/*.hpp
	$(CXX) $(CXXFLAGS) $(LIB) src/main.cpp -o $@

all: squeeze libsqueeze.so

clean:
	rm -f libsqueeze*.so squeeze squeeze-asan
.PHONY: clean

# Sanitizer builds: the same code with AddressSanitizer + UndefinedBehaviorSanitizer.
SAN := -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra
libsqueeze-asan.so: $(SRC) src/*.hpp
	$(CXX) $(SAN) -fPIC -shared $(SRC) -o $@
squeeze-asan: $(LIB) src/main.cpp src/*.hpp
	$(CXX) $(SAN) $(LIB) src/main.cpp -o $@

test: all
	python3 tests/test_squeeze.py

test-asan: libsqueeze-asan.so squeeze-asan
	LD_PRELOAD=$$($(CXX) -print-file-name=libasan.so) ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 \
	SQUEEZE_LIB=./libsqueeze-asan.so SQUEEZE_BIN=./squeeze-asan python3 tests/test_squeeze.py

bench: all
	python3 tests/bench.py

.PHONY: test test-asan bench
