#include "globals.h"

std::queue<Sample>      g_queue;
std::mutex              g_queue_mu;
std::condition_variable g_queue_cv;
std::atomic<bool>       g_running{true};
std::atomic<uint64_t>   g_total{0};
std::atomic<uint64_t>   g_total_read{0};
std::atomic<uint64_t>   g_total_write{0};
std::atomic<uint64_t>   g_total_lost{0};

SampleCfg    g_cfg{};
bool         g_verbose      = false;
uint64_t     g_sample_limit = 0;
pid_t        g_target_pid   = 0;
std::string  g_target_binary;
