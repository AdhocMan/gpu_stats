#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <nvml.h>
#include <stdexcept>
#include <string>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

template <typename T>
double average(double prev_avg, T new_value, unsigned long long n_samples) {
  return prev_avg +
         (static_cast<double>(new_value) - prev_avg) / static_cast<double>(n_samples);
}

void check_result(nvmlReturn_t result) {
  if (NVML_SUCCESS != result) {
    throw std::runtime_error(std::string("NVML error: ") +
                             nvmlErrorString(result));
  }
}

struct UtilInfo {
  double avg_mem_util = 0;
  unsigned int max_mem_util = 0;
  double avg_sm_util = 0;
  unsigned int max_sm_util = 0;
  unsigned long long sample_count = 0;


  void update(unsigned int mem_util, unsigned int sm_util) {
    ++sample_count;
    max_mem_util = std::max(mem_util, max_mem_util);
    avg_mem_util = average(avg_mem_util, mem_util, sample_count);
    max_sm_util = std::max(sm_util, max_sm_util);
    avg_sm_util = average(avg_sm_util, sm_util, sample_count);
  }
};

struct MemInfo {
  unsigned long long max_mem = 0;
  double avg_mem = 0;
  unsigned long long sample_count = 0;

  void update(unsigned long long mem) {
    ++sample_count;
    max_mem = std::max(mem, max_mem);
    avg_mem = average(avg_mem, mem, sample_count);
  }
};

struct ProcessData {
  std::string name;
  MemInfo total_mem;
  std::vector<MemInfo> dev_mem;
  std::vector<UtilInfo> util;
};

struct DeviceInfo {
  std::string name;
  unsigned long long total_mem = 0;
};

// Returns the parent pid, or -1 if the process cannot be inspected (already
// exited and reaped, or insufficient permissions)
pid_t parent_of(pid_t pid) {
  std::array<char, 64> path{};
  std::snprintf(path.data(), path.size(), "/proc/%d/status",
                static_cast<int>(pid));
  std::FILE *f = std::fopen(path.data(), "r");
  if (!f)
    return -1;
  pid_t ppid = -1;
  std::array<char, 256> line{};
  while (std::fgets(line.data(), line.size(), f)) {
    int value = -1;
    if (std::sscanf(line.data(), "PPid: %d", &value) == 1) {
      ppid = value;
      break;
    }
  }
  std::fclose(f);
  return ppid;
}

// Determines whether a process is a descendant of the launched child by
// walking the parent chain in /proc. Ancestry is fixed at process creation,
// so results are cached and each pid is only walked once.
class DescendantFilter {
public:
  explicit DescendantFilter(pid_t child) : child_(child), self_(getpid()) {}

  // True if pid is the child or one of its descendants. Processes that can no
  // longer be inspected are treated as foreign.
  bool is_descendant(pid_t pid) {
    std::vector<pid_t> chain;
    bool result = false;
    pid_t current = pid;
    // Bound the walk to guard against cycles from pid reuse
    for (int depth = 0; depth < 128 && current > 1; ++depth) {
      // Orphaned descendants are reparented to this process through
      // PR_SET_CHILD_SUBREAPER, so reaching it also confirms ancestry
      if (current == child_ || current == self_) {
        result = true;
        break;
      }
      auto it = cache_.find(current);
      if (it != cache_.end()) {
        result = it->second;
        break;
      }
      chain.push_back(current);
      current = parent_of(current);
    }
    // Every pid visited below the termination point shares the same answer
    for (const auto p : chain) {
      cache_.emplace(p, result);
    }
    return result;
  }

private:
  pid_t child_;
  pid_t self_;
  std::unordered_map<pid_t, bool> cache_;
};

int exit_code_from_status(int status) {
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return 0;
}

// Blocking wait for the child to terminate
int wait_for_child(pid_t child) {
  int status = 0;
  while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
  }
  return exit_code_from_status(status);
}

// Samples NVML stats at the given polling rate until the child terminates.
// Only processes belonging to the child's process tree are recorded.
// Returns the child's exit code.
int gather_stats(std::unordered_map<unsigned int, ProcessData> &stats,
                 std::vector<DeviceInfo> &device_info, pid_t child,
                 unsigned polling_rate) {
  DescendantFilter filter(child);
  unsigned n_devices = 0;
  check_result(nvmlDeviceGetCount(&n_devices));

  std::vector<nvmlDevice_t> devices(n_devices);
  for(unsigned d = 0; d< n_devices; ++d) {
    check_result(nvmlDeviceGetHandleByIndex_v2(d, &devices[d]));
  }

  // Device name and capacity are only used for reporting, so failure to
  // read them is not fatal
  device_info.assign(n_devices, DeviceInfo{});
  for (unsigned d = 0; d < n_devices; ++d) {
    nvmlMemory_t mem_info{};
    if (nvmlDeviceGetMemoryInfo(devices[d], &mem_info) == NVML_SUCCESS) {
      device_info[d].total_mem = mem_info.total;
    }
    std::array<char, 96> name{};
    if (nvmlDeviceGetName(devices[d], name.data(), name.size() - 1) ==
        NVML_SUCCESS) {
      device_info[d].name = name.data();
    }
  }

  stats.clear();

  // Per-sweep sum of memory across devices for each process
  std::unordered_map<unsigned int, unsigned long long> sweep_mem;

  std::vector<nvmlProcessInfo_t> proc_mem_info;
  std::vector<nvmlProcessUtilizationSample_t> proc_util_info;

  std::vector<unsigned long long> last_seen_time_stamps(n_devices, 0);
  while(true) {
    for (unsigned d = 0; d < n_devices; ++d) {
      unsigned n_proc = 0;
      // get count. Returns NVML_ERROR_INSUFFICIENT_SIZE if non-zero number of
      // processes
      nvmlReturn_t mem_result;
      while ((mem_result = nvmlDeviceGetComputeRunningProcesses_v3(
                  devices[d], &n_proc, proc_mem_info.data())) ==
             NVML_ERROR_INSUFFICIENT_SIZE) {
        proc_mem_info.resize(n_proc);
      }
      if (mem_result != NVML_SUCCESS) {
        // Transient errors must not leave stale entries from a previous
        // iteration in place
        n_proc = 0;
      }
      proc_mem_info.resize(n_proc);

      // gather util info. Only try once.
      n_proc = 0;
      nvmlDeviceGetProcessUtilization(devices[d], nullptr, &n_proc,
                                      last_seen_time_stamps[d]);
      if (n_proc) {
        proc_util_info.resize(n_proc);
        // Number of processes can change between calls, so this can fail
        if (nvmlDeviceGetProcessUtilization(devices[d], proc_util_info.data(),
                                            &n_proc, last_seen_time_stamps[d]) ==
            NVML_SUCCESS) {
          proc_util_info.resize(n_proc);
          for (const auto &u_info : proc_util_info) {
            last_seen_time_stamps[d] =
                std::max(u_info.timeStamp, last_seen_time_stamps[d]);
          }
        } else {
          proc_util_info.resize(0);
        }
      }

      // Create and store memory info per process. Processes outside the
      // child's process tree are ignored.
      for (const auto &info : proc_mem_info) {
        if (!info.pid)
          continue;
        if (!filter.is_descendant(static_cast<pid_t>(info.pid)))
          continue;
        auto &data = stats[info.pid];
        if (data.name.empty()) {
          std::array<char, 256> name{};
          // The process may have exited in the meantime, so failure to read
          // its name is not fatal
          if (nvmlSystemGetProcessName(info.pid, name.data(),
                                       name.size() - 1) == NVML_SUCCESS) {
            data.name = name.data();
          }
          if (data.name.empty()) {
            data.name = "<unknown>";
          }
        }

        if (data.util.size() < n_devices) {
          data.util.resize(n_devices);
          data.dev_mem.resize(n_devices);
        }

        // Not available on some platforms (e.g. WSL) or with insufficient
        // permissions
        if (info.usedGpuMemory !=
            static_cast<unsigned long long>(NVML_VALUE_NOT_AVAILABLE)) {
          data.dev_mem[d].update(info.usedGpuMemory);
          sweep_mem[info.pid] += info.usedGpuMemory;
        }
      }

      // Store util info per process. Do not create if non-existing pid, to
      // avoid gathering info on non-cuda process
      for (const auto &u_info : proc_util_info) {
        if (!u_info.pid)
          continue;
        auto it = stats.find(u_info.pid);
        if (it == stats.end())
          continue;
        auto &data = it->second;

        data.util[d].update(u_info.memUtil, u_info.smUtil);
      }
    }

    // Update the process-wide total once per sweep, summed over all devices,
    // so multi-GPU processes report their combined footprint at one instant
    for (const auto &[pid, mem] : sweep_mem) {
      stats[pid].total_mem.update(mem);
    }
    sweep_mem.clear();

    // Stop once the child has terminated. WNOHANG returns immediately with 0
    // if it is still running.
    int status = 0;
    const pid_t r = waitpid(child, &status, WNOHANG);
    if (r == child) {
      return exit_code_from_status(status);
    }
    if (r < 0 && errno != EINTR) {
      throw std::runtime_error("waitpid failed");
    }

    timespec sleep_time{};
    sleep_time.tv_sec = polling_rate / 1000;
    sleep_time.tv_nsec = static_cast<long>(polling_rate % 1000) * 1000000L;
    nanosleep(&sleep_time, nullptr);
  }
}

void print_usage() {
  printf("Usage: gpu_stats [-p POLLING_RATE_MS] COMMAND [ARGS...]\n");
}

int main(int argc, char *argv[]) {

  if (argc < 2) {
    print_usage();
    return 1;
  }

  int command_begin = 1;
  int polling_rate = 10; // default 10 ms
  if (std::string("-p") == argv[1]) {
    if (argc < 4) {
      print_usage();
      return 1;
    }

    char *parse_end = nullptr;
    const long rate = std::strtol(argv[2], &parse_end, 10);
    if (parse_end == argv[2] || *parse_end != '\0' || rate <= 0 ||
        rate > 1000000) {
      printf("Polling rate must be an integer in range [1, 1000000]\n");
      return 1;
    }
    polling_rate = static_cast<int>(rate);
    command_begin = 3;
  } else if (argv[1][0] == '-') {
    printf("Unrecognized option: %s\n", argv[1]);
    print_usage();
    return 1;
  }

  nvmlReturn_t result;

  // Initialize NVML library
  result = nvmlInit_v2();
  if (NVML_SUCCESS != result) {
    printf("Failed to initialize NVML: %s\n", nvmlErrorString(result));
    return 1;
  }

  std::unordered_map<unsigned int, ProcessData> stats;
  std::vector<DeviceInfo> device_info;
  std::string error_str;

  // Become a subreaper so orphaned descendants of the child reparent to this
  // process instead of init. They are deliberately left unreaped while
  // sampling, which keeps their /proc entries readable for ancestry checks.
  if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) {
    perror("gpu_stats: warning: failed to set child subreaper, stats for "
           "orphaned descendants may be incomplete");
  }

  // Run the command directly instead of through a shell, to preserve argument
  // quoting and get a reliable exit status
  int exit_code = 0;
  // Fork. Two processes from here on with same virtual adresss space. Child has child=0.
  const pid_t child = fork();
  if (child == 0) {
    // Child process. Launch command. Never returns if sucessfull.
    execvp(argv[command_begin], &argv[command_begin]);
    perror("gpu_stats: failed to execute command");
    _exit(127);
  } else if (child < 0) {
    perror("gpu_stats: fork failed");
    exit_code = 1;
  } else {
    try {
      exit_code = gather_stats(stats, device_info, child, polling_rate);
    } catch (const std::exception &e) {
      // NVML failed, but the command should still run to completion
      error_str = e.what();
      exit_code = wait_for_child(child);
    } catch (...) {
      error_str = "Unknown error";
      exit_code = wait_for_child(child);
    }
  }

  // Reap any orphaned descendants that were reparented to this process
  while (waitpid(-1, nullptr, WNOHANG) > 0) {
  }

  printf("========================================\n");
  printf("                GPU STATS               \n");
  printf("========================================\n");

  if(error_str.empty()) {
    for (unsigned d = 0; d < device_info.size(); ++d) {
      const char *dev_name =
          device_info[d].name.empty() ? "<unknown>" : device_info[d].name.c_str();
      if (device_info[d].total_mem > 0) {
        printf("GPU %u: %s, global memory size %.1f MB\n", d, dev_name,
               device_info[d].total_mem / 1000000.0);
      } else {
        printf("GPU %u: %s\n", d, dev_name);
      }
    }
    if (!device_info.empty()) {
      printf("\n");
    }

    for (const auto &[pid, data] : stats) {
      printf("%s  (pid %u)\n", data.name.c_str(), pid);
      printf("  total memory: mean %.1f MB, max %.1f MB\n\n",
             data.total_mem.avg_mem / 1000000.0,
             data.total_mem.max_mem / 1000000.0);
      printf("  GPU       mem mean        mem max    of cap"
             "    bw mean/max    sm mean/max\n");
      for (unsigned i = 0; i < data.util.size(); ++i) {
        const auto &util = data.util[i];
        const auto &mem = data.dev_mem[i];
        printf("%5u  %10.1f MB  %10.1f MB  ", i, mem.avg_mem / 1000000.0,
               mem.max_mem / 1000000.0);
        if (i < device_info.size() && device_info[i].total_mem > 0) {
          printf("%6.1f %%", 100.0 * static_cast<double>(mem.max_mem) /
                                 static_cast<double>(device_info[i].total_mem));
        } else {
          printf("%8s", "n/a");
        }
        printf("  %5.1f%% /%4u%%  %5.1f%% /%4u%%\n", util.avg_mem_util,
               util.max_mem_util, util.avg_sm_util, util.max_sm_util);
      }
      printf("\n");
    }
  } else {
    printf("Error: %s\n", error_str.c_str());
  }

  result = nvmlShutdown();
  if (NVML_SUCCESS != result)
    printf("Failed to shutdown NVML: %s\n", nvmlErrorString(result));

  return exit_code;
}
