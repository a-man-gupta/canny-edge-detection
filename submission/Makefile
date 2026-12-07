CXX ?= g++

PHOTO ?= ../inputs/earth-3840x2160.raw
IMAGE ?= $(PHOTO)
WIDTH ?= 3840
HEIGHT ?= 2160
THREADS ?= 16
TRIALS ?= 21

# Keep the reference scalar and preserve the measured AVX2 compiler settings.
COMMON = -std=c++17 -O3 -Wall -Wextra -fno-tree-vectorize -fno-tree-slp-vectorize
KERNEL = $(COMMON) -mavx2 -mno-avx512f -mtune=skylake -fno-unroll-loops \
         -mno-avx256-split-unaligned-load -mno-avx256-split-unaligned-store
SOBEL = $(KERNEL) -fno-tree-forwprop -fschedule-insns -fsched-pressure
OMP = -fopenmp

KERNELS = build/kernels/gaussian/gaussian_avg.o build/kernels/sobel/kernel_sobel.o \
          build/kernels/nms/kernel_nms.o build/kernels/hysteresis/hysteresis_kernel.o
OBJECTS = $(KERNELS) build/pipeline/canny_tiled.o build/drivers/canny_frame.o
PROGRAM = build/canny_frame.x

.PHONY: all check frame clean
all: $(PROGRAM)

$(PROGRAM): $(OBJECTS)
	$(CXX) $(LDFLAGS) $(OMP) $^ $(LDLIBS) -o $@

build/kernels/sobel/kernel_sobel.o: src/kernels/sobel/kernel_sobel.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(SOBEL) $(CXXFLAGS) -MMD -MP -c $< -o $@

build/kernels/%.o: src/kernels/%.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(KERNEL) $(CXXFLAGS) -MMD -MP -c $< -o $@

build/pipeline/%.o: src/pipeline/%.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(KERNEL) $(OMP) $(CXXFLAGS) -MMD -MP -c $< -o $@

build/drivers/%.o: src/drivers/%.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(COMMON) $(OMP) $(CXXFLAGS) -MMD -MP -c $< -o $@

check: $(PROGRAM)
	@set -eu; \
	for dims in '5 5' '17 9' '67 17' '137 131' '321 67' '385 257' '640 480' '3840 177'; do \
	  for pattern in flat ramp noise; do \
	    BASELINE_TRIALS=1 ./$(PROGRAM) $$dims 4 2 $$pattern; \
	  done; \
	done; \
	if [ -f "$(PHOTO)" ]; then \
	  BASELINE_TRIALS=1 ./$(PROGRAM) 3840 2160 8 2 "$(PHOTO)"; \
	else \
	  printf '%s\n' '4K photo check skipped. Set PHOTO to the original raw image to include it.'; \
	fi; \
	printf '%s\n' 'All applicable frame checks passed.'

frame: $(PROGRAM)
	OMP_PLACES=cores OMP_PROC_BIND=close ./$(PROGRAM) $(WIDTH) $(HEIGHT) $(THREADS) $(TRIALS) "$(IMAGE)"

clean:
	rm -rf build

-include $(OBJECTS:.o=.d)
