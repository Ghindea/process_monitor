#pragma once

#include <cstdint>
#include <string>
#include <map>
#include <mutex>
#include <sys/types.h>

struct MemRegion {
    uint64_t    start;
    uint64_t    end;
    std::string name;   // basename of mapped file, or [heap] / [stack] / [anon]
    bool        exec;   // true if the region is executable (code segment)
};

struct AddrInfo {
    std::string name;
    int         bucket; // (addr - region.start) / 4096
    bool        exec;
};

extern std::map<uint64_t, MemRegion> g_mmap;
extern std::mutex                    g_mmap_mu;

// Returns true for kernel / non-canonical addresses (>= 0x0000800000000000).
bool is_kernel_addr(uint64_t addr);

// Returns the filename component of a full path.
std::string basename_of(const std::string &path);

// Parses /proc/<pid>/maps and inserts all regions into g_mmap.
void load_proc_maps(pid_t pid);

// Inserts a single region (from a PERF_RECORD_MMAP event).
void add_region(uint64_t addr, uint64_t len, const char *fname, bool exec);

// Resolves an address to an AddrInfo. Thread-safe.
AddrInfo resolve(uint64_t addr);

// Prints all known regions to stdout.
void dump_maps();
