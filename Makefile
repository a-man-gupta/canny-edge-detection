# Fused, tiled Canny edge detector - 18-645 Team 11. Built and measured on ece024
# (2 x Intel Xeon Silver 4208, Cascade Lake, GCC 8.5).
#
#   make            build everything into build/
#   make check      correctness: pipeline == scalar baseline (labels and edges), many sizes
#   make frame      one 4K photo frame, baseline vs pipeline (THREADS=16 by default)
#   make l1         the four kernels on L1-resident data, pinned to core $(CORE)
#   make sweep      image-size sweep and thread scaling -> results/*.csv  (5 repeats, ~10 min)
#   make asm        disassembly of the kernels -> build/*.S
#   make clean
#
# Variables: CORE (default 10), THREADS (default 16), TRIALS (default 21).

CXX     ?= g++
CORE    ?= 10
THREADS ?= 16
TRIALS  ?= 21

# Shared: no auto-vectorization anywhere, so the kernels run exactly the intrinsics we wrote and
# the baseline stays scalar.
COMMON = -std=c++17 -O3 -Wall -Wextra -Isrc -fno-tree-vectorize -fno-tree-slp-vectorize
# Filter kernels: AVX2 only (no AVX-512), one plain pointer per stream, no loop unrolling by GCC
# (the kernels unroll by hand), no splitting of unaligned 256-bit loads/stores.
KERNEL = $(COMMON) -mavx2 -mno-avx512f -mtune=skylake -fno-unroll-loops \
         -mno-avx256-split-unaligned-load -mno-avx256-split-unaligned-store
# Sobel: without these GCC reorders the adds and spills registers (about 70% of peak instead of 84%).
SOBEL  = $(KERNEL) -fno-tree-forwprop -fschedule-insns -fsched-pressure
OMP    = -fopenmp

B = build
OBJ = $(B)/gaussian.o $(B)/sobel.o $(B)/nms.o $(B)/hysteresis.o
PROGRAMS = $(B)/canny_frame.x $(B)/l1_gaussian.x $(B)/l1_sobel.x $(B)/l1_nms.x $(B)/l1_hysteresis.x

.PHONY: all check frame l1 sweep asm clean
all: $(PROGRAMS)

$(B):
	mkdir -p $(B)

# ---------- kernels ----------
$(B)/gaussian.o: src/kernels/gaussian/gaussian_kernel.cpp src/kernels/gaussian/gaussian_kernel.hpp Makefile | $(B)
	$(CXX) $(KERNEL) -c $< -o $@
$(B)/sobel.o: src/kernels/sobel/kernel_sobel.cpp src/kernels/sobel/kernel_sobel.hpp Makefile | $(B)
	$(CXX) $(SOBEL) -c $< -o $@
$(B)/nms.o: src/kernels/nms/kernel_nms.cpp src/kernels/nms/kernel_nms.hpp Makefile | $(B)
	$(CXX) $(KERNEL) -c $< -o $@
$(B)/hysteresis.o: src/kernels/hysteresis/hysteresis_kernel.cpp src/kernels/hysteresis/hysteresis_kernel.hpp Makefile | $(B)
	$(CXX) $(KERNEL) -c $< -o $@
$(B)/pipeline.o: src/pipeline/canny_tiled.cpp src/pipeline/canny_tiled.hpp src/kernels/*/*.hpp Makefile | $(B)
	$(CXX) $(KERNEL) $(OMP) -c $< -o $@

# ---------- programs ----------
$(B)/canny_frame.x: src/drivers/canny_frame.cpp src/reference/canny_reference.hpp $(B)/pipeline.o $(OBJ)
	$(CXX) $(COMMON) $(OMP) $< $(B)/pipeline.o $(OBJ) -o $@
$(B)/l1_gaussian.x: src/drivers/l1_gaussian.cpp src/drivers/l1_rows.hpp $(B)/gaussian.o
	$(CXX) $(COMMON) $< $(B)/gaussian.o -o $@
$(B)/l1_sobel.x: src/drivers/l1_sobel.cpp src/drivers/l1_rows.hpp $(B)/sobel.o
	$(CXX) $(COMMON) $< $(B)/sobel.o -o $@
$(B)/l1_nms.x: src/drivers/l1_nms.cpp src/drivers/l1_rows.hpp $(B)/nms.o
	$(CXX) $(COMMON) $< $(B)/nms.o -o $@
$(B)/l1_hysteresis.x: src/drivers/l1_hysteresis.cpp $(B)/hysteresis.o $(B)/gaussian.o
	$(CXX) $(COMMON) $< $(B)/hysteresis.o $(B)/gaussian.o -o $@

# ---------- runs ----------
INPUT_4K = inputs/earth-3840x2160.raw

check: all
	@set -e; for dims in '5 5' '17 9' '67 17' '137 131' '321 67' '385 257' '640 480' '3840 177'; do \
	  for image in flat ramp noise; do BASELINE_TRIALS=1 ./$(B)/canny_frame.x $$dims 4 2 $$image | grep RESULT; done; \
	done
	BASELINE_TRIALS=1 ./$(B)/canny_frame.x 3840 2160 8 2 $(INPUT_4K) | grep RESULT
	CHECK_ONLY=1 ./$(B)/l1_gaussian.x
	CHECK_ONLY=1 ./$(B)/l1_sobel.x
	CHECK_ONLY=1 ./$(B)/l1_nms.x
	./$(B)/l1_hysteresis.x sparse > $(B)/hyst-sparse.log && head -1 $(B)/hyst-sparse.log
	./$(B)/l1_hysteresis.x dense > $(B)/hyst-dense.log && head -1 $(B)/hyst-dense.log
	@echo "all checks passed"

frame: $(B)/canny_frame.x
	OMP_PLACES=cores OMP_PROC_BIND=close ./$< 3840 2160 $(THREADS) $(TRIALS) $(INPUT_4K) | grep RESULT

l1: all
	taskset -c $(CORE) ./$(B)/l1_gaussian.x | tail -1
	taskset -c $(CORE) ./$(B)/l1_sobel.x | tail -1
	taskset -c $(CORE) ./$(B)/l1_nms.x | tail -1
	taskset -c $(CORE) ./$(B)/l1_hysteresis.x sparse | tail -1
	taskset -c $(CORE) ./$(B)/l1_hysteresis.x dense | tail -1

sweep: all
	bash scripts/sweep.sh

asm: $(OBJ) $(B)/pipeline.o
	for o in gaussian sobel nms hysteresis pipeline; do objdump -d --no-show-raw-insn -C $(B)/$$o.o > $(B)/$$o.S; done

clean:
	rm -rf $(B)

# Optional comparison with the archived AVX2 byte-average filter at real tile dimensions.
$(B)/gaussian_avg.o: archive/src/kernels/gaussian/gaussian_avg.cpp archive/src/kernels/gaussian/gaussian_avg.hpp Makefile | $(B)
	$(CXX) $(KERNEL) -c $< -o $@

$(B)/l1_gaussian_avg_%.x: archive/src/drivers/gaussian_avg_bench.cpp $(B)/gaussian_avg.o $(B)/gaussian.o archive/src/perf_counter.hpp
	$(CXX) $(COMMON) -DAVG_BENCH_ROWS=$* $< $(B)/gaussian_avg.o $(B)/gaussian.o -o $@
