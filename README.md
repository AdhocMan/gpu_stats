# GPU STATS
Measures the total memory usage and estimated utilization per GPU and process.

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
