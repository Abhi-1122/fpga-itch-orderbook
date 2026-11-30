# CPU side: ITCH converter, stress generator, reference/fast books, benchmarks.
# FPGA side lives in hls/ (make csim | csynth | cosim | hw | host, on the cluster).
CXX      = g++
CXXFLAGS = -std=c++17 -O3 -march=native -Wall -Wextra

all: build/itch_conv build/stress_gen build/cpu_book build/tb

build/itch_conv: tools/itch_conv.cpp common/ops.h
	@mkdir -p build; $(CXX) $(CXXFLAGS) $< -o $@
build/stress_gen: tools/stress_gen.cpp common/ops.h
	@mkdir -p build; $(CXX) $(CXXFLAGS) $< -o $@
build/cpu_book: ref/cpu_book.cpp ref/ref_book.h ref/fast_book.h ref/bench.h common/ops.h
	@mkdir -p build; $(CXX) $(CXXFLAGS) $< -o $@
# HLS kernel compiled as plain C++ (= C simulation) against headers in build/hls_inc
# (copy of $XILINX_HLS/include): fast local check before going to the cluster.
build/tb: hls/tb.cpp hls/ob_kernel.cpp hls/ob.h
	@mkdir -p build; $(CXX) -std=c++17 -O2 -w -I build/hls_inc hls/tb.cpp hls/ob_kernel.cpp -o $@

clean:
	rm -f build/itch_conv build/stress_gen build/cpu_book build/tb
.PHONY: all clean
