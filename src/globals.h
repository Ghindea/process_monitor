#pragma once

#include <string>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <cstdint>
#include <sys/types.h>

#include "memmap.h"

// Describes which perf sample fields are available and how to parse them.
struct SampleCfg {
    bool use_data_src; // DATA_SRC field present — use it to detect load vs store
    bool use_raw;      // RAW field present — parse IbsOpData bits instead
    bool has_mmap;     // mmap/task/comm tracking is enabled on the perf fd
};

// One recorded memory access event.
struct Sample {
    uint64_t    ts;   // perf timestamp (CLOCK_MONOTONIC, ns)
    uint64_t    ip;   // instruction pointer (raw)
    uint64_t    addr; // data address (raw)
    std::string type; // "READ" or "WRITE"
    AddrInfo    data; // resolved data address
    AddrInfo    code; // resolved instruction address
};

// Shared queue between ring-buffer readers and the output thread.
extern std::queue<Sample>      g_queue;
extern std::mutex              g_queue_mu;
extern std::condition_variable g_queue_cv;

// Set to false to signal all threads to stop.
extern std::atomic<bool>       g_running;

// Cumulative sample counters.
extern std::atomic<uint64_t>   g_total;
extern std::atomic<uint64_t>   g_total_read;
extern std::atomic<uint64_t>   g_total_write;
extern std::atomic<uint64_t>   g_total_lost;

// Runtime configuration — set in main() before threads start.
extern SampleCfg    g_cfg;
extern bool         g_verbose;       // print every sample to stdout
extern uint64_t     g_sample_limit;  // stop after N samples (0 = unlimited)
extern pid_t        g_target_pid;
extern std::string  g_target_binary;
