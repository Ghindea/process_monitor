#pragma once

#include <vector>
#include <cstdint>
#include <sys/types.h>

// Returns the integer PMU type from sysfs, or -1 if not found.
int read_pmu_type(const char *name);

// Opens AMD IBS_OP fds, one per online CPU.
// Updates g_cfg to reflect the sample layout that was accepted by the kernel.
// Returns an empty vector if IBS is unavailable.
std::vector<int> open_amd_ibs_percpu(pid_t pid);

// Opens an Intel MEM_INST_RETIRED raw-event fd for the given process.
// raw_cfg: 0x81D0 = ALL_LOADS, 0x82D0 = ALL_STORES.
// track_mmaps: enable mmap/task/comm records on this fd.
// Returns the fd on success, -1 on failure.
int open_intel_raw(pid_t pid, uint64_t raw_cfg, bool track_mmaps);
