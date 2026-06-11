# Build configuration. Override on the command line or in the environment,
# e.g. `make CUDA_HOME=/opt/cuda` or `make CXX=clang++`.
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

# Locate the CUDA toolkit: honor CUDA_HOME if set, otherwise derive it from
# nvcc on PATH, otherwise fall back to the default install location.
ifeq ($(origin CUDA_HOME), undefined)
NVCC := $(shell command -v nvcc 2>/dev/null)
ifneq ($(NVCC),)
CUDA_HOME := $(abspath $(dir $(NVCC))..)
else
CUDA_HOME := /usr/local/cuda
endif
endif

CXX      ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra
CXXFLAGS += -std=c++17
CPPFLAGS += -I$(CUDA_HOME)/include

# Link against the NVML stub shipped with the CUDA toolkit. The stub carries
# the libnvidia-ml.so.1 soname, so at runtime the dynamic linker resolves it
# to the real driver library instead. This makes the build independent of the
# host architecture and of whether a driver is present at build time (e.g.
# inside NVIDIA docker containers, where the driver library is only injected
# at run time). $(CUDA_HOME)/lib64 is an architecture-independent symlink to
# targets/<arch>-linux/lib on x86_64, aarch64 sbsa and Jetson installs.
# Deliberately no rpath to the stubs directory.
LDFLAGS += -L$(CUDA_HOME)/lib64/stubs -L$(CUDA_HOME)/lib64
LDLIBS  += -lnvidia-ml

ifeq ($(wildcard $(CUDA_HOME)/include/nvml.h),)
$(warning nvml.h not found under CUDA_HOME=$(CUDA_HOME). Set CUDA_HOME to your CUDA toolkit location.)
endif

all: gpu_stats

gpu_stats: gpu_stats.cpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: gpu_stats
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 gpu_stats $(DESTDIR)$(BINDIR)/

clean:
	$(RM) gpu_stats

.PHONY: all install clean
