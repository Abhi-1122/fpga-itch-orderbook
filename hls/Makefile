# Makefile: verify and build the order book kernel (run on an RCE compute node; see slurm.sh)
#
#   make csim     C simulation: hazard stress set, with a clear-and-rerun
#   make csynth   HLS synthesis -> build/hls/ob_kernel.xo (+ report: II, latency, timing, resources)
#   make cosim    C/RTL co-simulation on the stress set (catches missing forwarding)
#   make hw       bitstream -> build/hw/ob.xclbin (~1-2 h)
#   make host     XRT host -> build/host
SHELL  := /bin/bash
ENV    := source $(CURDIR)/env.sh >/dev/null; export OB_DATA=$(CURDIR)/../data;
BUILD  := build
HLS    := $(BUILD)/hls
XO     := $(HLS)/ob_kernel.xo

.PHONY: csim csynth cosim hw host clean

csim:
	$(ENV) vitis-run --mode hls --csim --config hls_config.cfg --work_dir $(HLS)

csynth: $(XO)
$(XO): ob_kernel.cpp ob.h hls_config.cfg
	$(ENV) v++ -c --mode hls --config hls_config.cfg --work_dir $(HLS)
	@echo "report: $(HLS)/hls/syn/report/ob_kernel_csynth.rpt"

cosim: $(XO)
	$(ENV) vitis-run --mode hls --cosim --config hls_config.cfg --work_dir $(HLS)

hw: $(BUILD)/hw/ob.xclbin
$(BUILD)/hw/ob.xclbin: $(XO) connectivity.cfg
	mkdir -p $(BUILD)/hw
	$(ENV) cd $(BUILD)/hw && v++ -l -t hw --platform $$PLATFORM --config $(CURDIR)/connectivity.cfg \
	    --save-temps $(CURDIR)/$(XO) -o ob.xclbin

host: $(BUILD)/host
$(BUILD)/host: ../host/host.cpp ../common/ops.h ../ref/ref_book.h ../ref/fast_book.h ../ref/bench.h
	mkdir -p $(BUILD)
	$(ENV) g++ -std=c++17 -O3 -o $@ ../host/host.cpp -I"$$XILINX_XRT/include" -L"$$XILINX_XRT/lib" \
	    -lxrt_coreutil -lzstd -lpthread -Wl,--allow-shlib-undefined

clean:
	rm -rf $(BUILD) _x .Xil *.log *.jou
