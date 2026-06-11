# GPU STATS
Measures the total memory usage and estimated utilization per GPU and process.

## Building
Requires a C++17 compiler and a CUDA toolkit (for the NVML header and stub
library). No GPU or driver is needed at build time, so the build also works
inside NVIDIA docker containers (use a `-devel` image, e.g.
`nvidia/cuda:12.4.1-devel-ubuntu22.04`) and on both x86_64 and aarch64.

```bash
make
```

The CUDA toolkit is located via `CUDA_HOME` if set, otherwise from `nvcc` on
the PATH, otherwise `/usr/local/cuda` is assumed:
```bash
make CUDA_HOME=/opt/cuda
```

To install (default prefix `/usr/local`):
```bash
make install PREFIX=$HOME/.local
```

The binary links against the toolkit's NVML stub, which is resolved to the
real `libnvidia-ml.so.1` from the driver at run time.

## Usage
```bash
./gpu_stats python3 script.py
```

Optionally, a sampling rate in milliseconds can be set:
```bash
./gpu_stats -p 10 python3 script.py
```

Example output:
```
/usr/bin/python3  (pid 257587)
  total memory: mean 28583.1 MB, max 37220.3 MB

  GPU       mem mean        mem max    of cap    bw mean/max    sm mean/max
    0     26801.7 MB     35433.5 MB    34.5 %   46.8% /  94%   52.9% /  99%
    1       593.8 MB       595.6 MB     0.6 %    0.0% /   0%    0.0% /   1%
    2       593.9 MB       595.6 MB     0.6 %    0.0% /   0%    0.0% /   1%
    3       593.8 MB       595.6 MB     0.6 %    0.0% /   0%    0.0% /   1%
```
