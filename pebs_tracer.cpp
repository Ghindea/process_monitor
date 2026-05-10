#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <sstream>
#include <algorithm>
#include <chrono>

#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <linux/perf_event.h>
#include <asm/unistd.h>

#ifndef PERF_RECORD_MISC_MMAP_DATA
#define PERF_RECORD_MISC_MMAP_DATA (1 << 13)
#endif

/* PERF_MEM_OP bits inside data_src field */
#ifndef PERF_MEM_OP_LOAD
#define PERF_MEM_OP_LOAD  0x02ULL
#define PERF_MEM_OP_STORE 0x04ULL
#endif

static long perf_event_open(struct perf_event_attr *attr, pid_t pid,
                             int cpu, int group_fd, unsigned long flags) {
    return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}

// ── Memory map ─────────────────────────────────────────────────────────────

struct MemRegion {
    uint64_t    start;
    uint64_t    end;
    std::string name;   // basename of file or [heap]/[stack]/[anon]
    bool        exec;   // true → code segment
};

static std::map<uint64_t, MemRegion> g_mmap;
static std::mutex                    g_mmap_mu;

static std::string basename_of(const std::string &p) {
    auto pos = p.rfind('/');
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

static void load_proc_maps(pid_t pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) return;

    char line[1024];
    std::lock_guard<std::mutex> lk(g_mmap_mu);
    while (fgets(line, sizeof(line), f)) {
        uint64_t start, end;
        char     perms[8], dev[8];
        unsigned long pgoff, inode;
        char     name[512] = {};

        if (sscanf(line, "%lx-%lx %7s %lx %7s %lu %511[^\n]",
                   &start, &end, perms, &pgoff, dev, &inode, name) < 6)
            continue;

        std::string obj;
        if (name[0] == '\0')      obj = "[anon]";
        else if (name[0] == '[')  obj = name;
        else                      obj = basename_of(name);

        bool exec = (perms[2] == 'x');
        g_mmap[start] = {start, end, obj, exec};
    }
    fclose(f);
}

static void add_region(uint64_t addr, uint64_t len, const char *fname, bool exec) {
    std::string obj;
    if (!fname || fname[0] == '\0') obj = "[anon]";
    else if (fname[0] == '[')       obj = fname;
    else                            obj = basename_of(fname);

    std::lock_guard<std::mutex> lk(g_mmap_mu);
    g_mmap[addr] = {addr, addr + len, obj, exec};
}

struct AddrInfo {
    std::string name;
    int         bucket;  // offset / 4096
    bool        exec;
};

// On x86-64 canonical user-space ends at 0x00007fffffffffff.
// Anything above 0x0000800000000000 is either non-canonical or kernel.
static inline bool is_kernel_addr(uint64_t a) {
    return a >= 0x0000800000000000ULL;
}

static AddrInfo resolve(uint64_t addr) {
    if (is_kernel_addr(addr))
        return {"[kernel]", 0, true};

    std::lock_guard<std::mutex> lk(g_mmap_mu);
    auto it = g_mmap.upper_bound(addr);
    if (it != g_mmap.begin()) {
        --it;
        auto &r = it->second;
        if (addr >= r.start && addr < r.end)
            return {r.name, (int)((addr - r.start) / 4096), r.exec};
    }
    return {"[unmapped]", 0, false};
}

static void dump_maps() {
    std::lock_guard<std::mutex> lk(g_mmap_mu);
    printf("[tracer] Known memory regions (%zu):\n", g_mmap.size());
    for (auto &[k, r] : g_mmap) {
        printf("  %016llx-%016llx  %s%s  %s\n",
               (unsigned long long)r.start, (unsigned long long)r.end,
               r.exec ? "x" : "-",
               r.exec ? "(code)" : "(data)",
               r.name.c_str());
    }
    fflush(stdout);
}

// ── IBS sample config (determined at runtime) ─────────────────────────────

struct SampleCfg {
    bool use_data_src;  // PERF_SAMPLE_DATA_SRC present → parse load/store from it
    bool use_raw;       // PERF_SAMPLE_RAW present → parse IbsOpData for load/store
    bool has_mmap;      // mmap tracking enabled via perf attr
};
static SampleCfg g_cfg{};

// ── Sample queue ───────────────────────────────────────────────────────────

struct Sample {
    uint64_t    ts;
    uint64_t    ip;     // raw instruction pointer
    uint64_t    addr;   // raw data address
    std::string type;   // "READ" or "WRITE"
    AddrInfo    data;   // accessed memory location
    AddrInfo    code;   // instruction that did the access
};

static std::queue<Sample>      g_queue;
static std::mutex              g_queue_mu;
static std::condition_variable g_queue_cv;
static std::atomic<bool>       g_running{true};
static std::atomic<uint64_t>   g_total{0};
static std::atomic<uint64_t>   g_total_read{0};
static std::atomic<uint64_t>   g_total_write{0};
static std::atomic<uint64_t>   g_total_lost{0};

static bool        g_verbose       = false;
static uint64_t    g_sample_limit  = 0;   // 0 = unlimited; --samples N
static pid_t       g_target_pid    = 0;
static std::string g_target_binary;

// ── Ring buffer reader ─────────────────────────────────────────────────────
//
// use_data_src = true  → AMD IBS mode: single fd, use data_src to determine
//                        READ vs WRITE, sample layout IP|TIME|ADDR|DATA_SRC
// use_data_src = false → Intel mode: two fds, access_type fixed ("READ"/"WRITE"),
//                        sample layout IP|TIME|ADDR

static void ring_buffer_reader(int fd,
                                const std::string &fixed_type,
                                bool use_data_src) {
    const size_t MMAP_PAGES = 512;
    const size_t PAGE_SIZE  = 4096;
    const size_t MMAP_SIZE  = (MMAP_PAGES + 1) * PAGE_SIZE;

    void *base = mmap(nullptr, MMAP_SIZE, PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "[%s] mmap ring buf: %s\n",
                fixed_type.c_str(), strerror(errno));
        return;
    }

    auto *meta = (struct perf_event_mmap_page *)base;

    uint64_t data_offset = meta->data_offset;
    uint64_t data_size   = meta->data_size;
    if (data_offset == 0) {          // pre-4.1 kernel fallback
        data_offset = PAGE_SIZE;
        data_size   = MMAP_PAGES * PAGE_SIZE;
    }
    uint8_t  *data      = (uint8_t *)base + data_offset;
    uint64_t  DATA_MASK = data_size - 1;

    // Copy bytes from the ring buffer, handling wrap-around
    auto read_rb = [&](uint64_t pos, void *dst, size_t n) {
        size_t off   = pos & DATA_MASK;
        size_t first = data_size - off;
        if (first >= n) {
            memcpy(dst, data + off, n);
        } else {
            memcpy(dst, data + off, first);
            memcpy((uint8_t *)dst + first, data, n - first);
        }
    };

    std::vector<uint8_t> scratch(65536);
    uint64_t tail = meta->data_tail;  // start where kernel left off

    while (g_running) {
        uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);

        while (tail < head) {
            if (head - tail < sizeof(struct perf_event_header)) break;

            struct perf_event_header hdr;
            read_rb(tail, &hdr, sizeof(hdr));

            if (hdr.size == 0 || (uint64_t)hdr.size > (head - tail)) break;

            if ((size_t)hdr.size > scratch.size()) scratch.resize(hdr.size);
            read_rb(tail, scratch.data(), hdr.size);

            const uint8_t *body      = scratch.data() + sizeof(hdr);
            size_t         body_size = hdr.size - sizeof(hdr);

            if (hdr.type == PERF_RECORD_SAMPLE) {
                // Sample always starts with: IP(8) | TIME(8) | ADDR(8)
                // Then optionally: DATA_SRC(8) or RAW(variable)
                if (body_size < 24) { tail += hdr.size; continue; }

                    uint64_t ip   = *(const uint64_t *)(body +  0);
                    uint64_t ts   = *(const uint64_t *)(body +  8);
                    uint64_t addr = *(const uint64_t *)(body + 16);

                    // Determine access type
                    std::string atype;
                    if (use_data_src && body_size >= 32) {
                        // DATA_SRC at offset 24; mem_op in bits [4:0]
                        uint64_t data_src = *(const uint64_t *)(body + 24);
                        uint64_t op = data_src & 0x1FULL;
                        if (op & PERF_MEM_OP_STORE)     atype = "WRITE";
                        else if (op & PERF_MEM_OP_LOAD) atype = "READ";
                        else { tail += hdr.size; continue; }
                    } else if (g_cfg.use_raw && body_size >= 56) {
                        // RAW at offset 24: u32 raw_size, u32 ibs_caps, u64 regs[]
                        // regs[2] = IbsOpData: bit18=IbsLdOp, bit19=IbsStOp
                        uint32_t raw_sz = *(const uint32_t *)(body + 24);
                        if (raw_sz >= 28) { // caps(4) + 3 regs(24) = 28
                            const uint64_t *regs = (const uint64_t *)(body + 32);
                            uint64_t ibs_op_data = regs[2];
                            if ((ibs_op_data >> 19) & 1)      atype = "WRITE";
                            else if ((ibs_op_data >> 18) & 1) atype = "READ";
                            else { tail += hdr.size; continue; }
                        } else { tail += hdr.size; continue; }
                    } else if (!fixed_type.empty()) {
                        atype = fixed_type;  // Intel: "READ" or "WRITE"
                    } else {
                        atype = "ACCESS";    // fallback, no R/W distinction
                    }

                // Skip pure kernel samples (addr = 0 or kernel space)
                if (addr != 0 && !is_kernel_addr(addr)) {
                    Sample s;
                    s.ts   = ts;
                    s.ip   = ip;
                    s.addr = addr;
                    s.type = atype;
                    s.data = resolve(addr);  // user-space data address
                    s.code = resolve(ip);    // may be [kernel] if in syscall

                    if (g_verbose) {
                        printf("%-5s ip=0x%012llx code=%-20s "
                               "addr=0x%012llx data=%-20s bucket=%d\n",
                               atype.c_str(),
                               (unsigned long long)ip,
                               s.code.name.c_str(),
                               (unsigned long long)addr,
                               s.data.name.c_str(),
                               s.data.bucket);
                        fflush(stdout);
                    }

                    if (atype == "READ")  ++g_total_read;
                    else                  ++g_total_write;

                    {
                        std::lock_guard<std::mutex> lk(g_queue_mu);
                        g_queue.push(std::move(s));
                    }
                    g_queue_cv.notify_one();
                    ++g_total;
                }
            }
            else if (hdr.type == PERF_RECORD_MMAP || hdr.type == PERF_RECORD_MMAP2) {
                // body: pid(4) tid(4) addr(8) len(8) pgoff(8) ... filename
                if (body_size >= 32) {
                    uint64_t addr = *(const uint64_t *)(body +  8);
                    uint64_t len  = *(const uint64_t *)(body + 16);
                    bool exec;
                    const char *fname;

                    if (hdr.type == PERF_RECORD_MMAP2 && body_size >= 65) {
                        // prot at offset 56, filename at offset 64
                        uint32_t prot = *(const uint32_t *)(body + 56);
                        exec  = (prot & PROT_EXEC) != 0;
                        fname = (const char *)(body + 64);
                    } else {
                        exec  = !(hdr.misc & PERF_RECORD_MISC_MMAP_DATA);
                        fname = (const char *)(body + 32);
                    }
                    // Null-terminate safely
                    size_t fname_max = body_size - (size_t)(fname - (const char *)body);
                    char namebuf[512] = {};
                    strncpy(namebuf, fname, std::min(fname_max, sizeof(namebuf) - 1));
                    add_region(addr, len, namebuf, exec);
                }
            }
            else if (hdr.type == PERF_RECORD_LOST) {
                // body: id(8) lost(8)
                if (body_size >= 16) {
                    uint64_t lost = *(const uint64_t *)(body + 8);
                    g_total_lost += lost;
                    fprintf(stderr, "[tracer] LOST %llu samples\n",
                            (unsigned long long)lost);
                }
            }
            else if (hdr.type == PERF_RECORD_EXIT) {
                g_running = false;
            }

            tail += hdr.size;
        }

        // Critical: tell the kernel we've consumed up to here
        __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);

        if (!g_running) break;
        usleep(500);
    }

    // Final tail flush
    __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
    munmap(base, MMAP_SIZE);
}

// ── Output thread ──────────────────────────────────────────────────────────

// rdwr_fd: O_RDWR fd opened by main() — always writable (holds its own read-end),
// so samples buffer in the kernel pipe even before the visualizer connects.
// main() owns rdwr_fd lifetime; this thread must not close it.
static void output_thread(const char * /*fifo_path*/, int rdwr_fd) {
    using clock = std::chrono::steady_clock;
    auto     last_print = clock::now();
    auto     last_stats = clock::now();
    int      fifo_fd    = rdwr_fd;   // start connected via O_RDWR buffer
    uint64_t n_printed  = 0;

    auto write_fifo = [&](const char *buf, int n) {
        if (fifo_fd < 0 || n <= 0) return;
        if (write(fifo_fd, buf, (size_t)n) < 0) {
            // EAGAIN = pipe buffer full (drop sample); EPIPE shouldn't happen with O_RDWR
            if (errno == EPIPE || errno == EBADF) {
                if (fifo_fd != rdwr_fd) { close(fifo_fd); fifo_fd = rdwr_fd; }
            }
        }
    };

    while (true) {
        // Try to upgrade to a real O_WRONLY fd when the visualizer is running.
        // O_WRONLY open succeeds only when an external reader (the visualizer) exists,
        // not just because we hold the read-end via rdwr_fd.
        if (fifo_fd == rdwr_fd) {
            // We can't detect an external reader via O_WRONLY while we hold the
            // read-end ourselves — skip detection, just buffer and let visualizer pull.
        }

        // Emit stats JSON every 2 seconds
        {
            auto now = clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_stats).count() >= 2000) {
                last_stats = now;
                char buf[512];
                int n = snprintf(buf, sizeof(buf),
                    "{\"type\":\"STATS\",\"read\":%llu,\"write\":%llu,"
                    "\"lost\":%llu,\"pid\":%d,\"binary\":\"%s\"}\n",
                    (unsigned long long)g_total_read.load(),
                    (unsigned long long)g_total_write.load(),
                    (unsigned long long)g_total_lost.load(),
                    (int)g_target_pid,
                    g_target_binary.c_str());
                write_fifo(buf, n);
            }
        }

        std::unique_lock<std::mutex> lk(g_queue_mu);
        g_queue_cv.wait_for(lk, std::chrono::milliseconds(100),
                            [] { return !g_queue.empty(); });

        bool limit_hit = false;
        while (!g_queue.empty()) {
            Sample s = std::move(g_queue.front());
            g_queue.pop();
            lk.unlock();

            // ── stdout: rate-limited summary OR --samples dump ────────────
            if (g_sample_limit > 0) {
                // --samples N: one clean line per sample, stop after N printed
                printf("%-5s  ip=0x%012llx  code=%-22s  "
                       "addr=0x%012llx  data=%-18s  bucket=%d\n",
                       s.type.c_str(),
                       (unsigned long long)s.ip,
                       s.code.name.c_str(),
                       (unsigned long long)s.addr,
                       s.data.name.c_str(),
                       s.data.bucket);
                fflush(stdout);
                if (++n_printed >= g_sample_limit) {
                    g_running = false;
                    limit_hit = true;
                    lk.lock();
                    break;
                }
            } else {
                // normal mode: rate-limited live view
                auto now = clock::now();
                auto us  = std::chrono::duration_cast<std::chrono::microseconds>(
                               now - last_print).count();
                if (us >= 5000) {
                    printf("[%-5s] data: %-28s bucket=%-5d | code: %-28s bucket=%d\n",
                           s.type.c_str(),
                           s.data.name.c_str(), s.data.bucket,
                           s.code.name.c_str(), s.code.bucket);
                    fflush(stdout);
                    last_print = now;
                }
            }

            // ── FIFO: always write JSON to visualizer ─────────────────────
            {
                char buf[512];
                int  n = snprintf(buf, sizeof(buf),
                    "{\"type\":\"SAMPLE\",\"ts\":%llu,\"op\":\"%s\","
                    "\"obj\":\"%s\",\"bucket\":%d,"
                    "\"ip_obj\":\"%s\",\"ip_bucket\":%d}\n",
                    (unsigned long long)s.ts, s.type.c_str(),
                    s.data.name.c_str(), s.data.bucket,
                    s.code.name.c_str(), s.code.bucket);
                write_fifo(buf, n);
            }

            lk.lock();
        }

        if (limit_hit) break;
        if (!g_running && g_queue.empty()) break;
    }

    // Emit final STATS so the visualizer sees up-to-date totals before EOF.
    {
        char buf[512];
        int n = snprintf(buf, sizeof(buf),
            "{\"type\":\"STATS\",\"read\":%llu,\"write\":%llu,"
            "\"lost\":%llu,\"pid\":%d,\"binary\":\"%s\"}\n",
            (unsigned long long)g_total_read.load(),
            (unsigned long long)g_total_write.load(),
            (unsigned long long)g_total_lost.load(),
            (int)g_target_pid,
            g_target_binary.c_str());
        write_fifo(buf, n);
    }
    // Close any extra fd (not rdwr_fd — that belongs to main()).
    if (fifo_fd >= 0 && fifo_fd != rdwr_fd) close(fifo_fd);
}

// ── Perf event setup ───────────────────────────────────────────────────────

static int read_pmu_type(const char *name) {
    char path[256];
    snprintf(path, sizeof(path),
             "/sys/bus/event_source/devices/%s/type", name);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int t = -1;
    if (fscanf(f, "%d", &t) != 1) t = -1;
    fclose(f);
    return t;
}

// Open AMD IBS_OP. Tries 4 tiers from richest to simplest, logs each failure.
// Sets g_cfg to describe what was actually opened.
// AMD IBS is a per-CPU PMU: cpu=-1 always returns EINVAL.
// We must open one fd per online CPU and run one reader thread per fd.
// Returns list of successfully opened fds; empty = IBS unavailable.
static std::vector<int> open_amd_ibs_percpu(pid_t pid) {
    int ibs_type = read_pmu_type("ibs_op");
    if (ibs_type < 0) {
        fprintf(stderr, "[tracer] IBS: ibs_op PMU not found\n");
        return {};
    }

    int ncpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpus <= 0) ncpus = 1;

    struct perf_event_attr base = {};
    base.size          = sizeof(base);
    base.type          = (uint32_t)ibs_type;
    base.config        = 0;       // cnt_ctl=0 = count micro-ops
    base.sample_period = 50000;
    // Note: exclude_kernel is intentionally omitted for IBS compatibility
    base.disabled      = 0;

    // Probe which sample_type works using CPU 0
    struct { uint64_t st; bool ds; bool raw; const char *name; } tiers[] = {
        { PERF_SAMPLE_IP|PERF_SAMPLE_TIME|PERF_SAMPLE_ADDR|PERF_SAMPLE_DATA_SRC,
          true, false, "DATA_SRC" },
        { PERF_SAMPLE_IP|PERF_SAMPLE_TIME|PERF_SAMPLE_ADDR|PERF_SAMPLE_RAW,
          false, true, "RAW(IbsOpData)" },
        { PERF_SAMPLE_IP|PERF_SAMPLE_TIME|PERF_SAMPLE_ADDR,
          false, false, "minimal" },
    };

    struct perf_event_attr working = base;
    bool found = false;
    for (auto &t : tiers) {
        struct perf_event_attr a = base;
        a.sample_type               = t.st;
        a.mmap = a.mmap2 = a.mmap_data = a.task = a.comm = 1;
        // probe on CPU 0
        int fd = (int)perf_event_open(&a, pid, 0, -1, 0);
        if (fd >= 0) {
            close(fd);
            working = a;
            g_cfg   = {t.ds, t.raw, true};
            printf("[tracer] IBS config: %s  (cpu=0 probe OK)\n", t.name);
            found = true;
            break;
        }
        // retry without mmap flags
        a.mmap = a.mmap2 = a.mmap_data = a.task = a.comm = 0;
        fd = (int)perf_event_open(&a, pid, 0, -1, 0);
        if (fd >= 0) {
            close(fd);
            working        = a;
            g_cfg          = {t.ds, t.raw, false};
            printf("[tracer] IBS config: %s (no mmap, cpu=0 probe OK)\n", t.name);
            found = true;
            break;
        }
        fprintf(stderr, "[tracer] IBS '%s' failed on cpu=0: %s\n",
                t.name, strerror(errno));
    }
    if (!found) return {};

    // Open one fd per CPU
    std::vector<int> fds;
    for (int cpu = 0; cpu < ncpus; ++cpu) {
        // Only first CPU gets mmap tracking to avoid duplicate MMAP records
        if (cpu > 0) working.mmap = working.mmap2 = working.mmap_data =
                         working.task = working.comm = 0;
        int fd = (int)perf_event_open(&working, pid, cpu, -1, 0);
        if (fd >= 0) fds.push_back(fd);
    }
    printf("[tracer] IBS opened on %d/%d CPUs\n", (int)fds.size(), ncpus);
    return fds;
}

// Open Intel MEM_INST_RETIRED raw event (loads=0x81D0, stores=0x82D0).
// track_mmaps=true adds mmap/task/comm flags (use only for one of the two fds).
static int open_intel_raw(pid_t pid, uint64_t raw_cfg, bool track_mmaps) {
    struct perf_event_attr attr = {};
    attr.size          = sizeof(attr);
    attr.type          = PERF_TYPE_RAW;
    attr.config        = raw_cfg;
    attr.sample_type   = PERF_SAMPLE_IP | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR;
    attr.sample_period = 10000;
    attr.exclude_kernel = 1;
    attr.exclude_hv     = 1;
    if (track_mmaps) {
        attr.mmap = attr.mmap2 = attr.mmap_data = attr.task = attr.comm = 1;
    }
    // Try precise_ip 2 → 1 → 0
    for (int prec = 2; prec >= 0; --prec) {
        attr.precise_ip = (uint64_t)prec;
        int fd = (int)perf_event_open(&attr, pid, -1, -1, 0);
        if (fd >= 0) return fd;
    }
    return -1;
}

// ── main ───────────────────────────────────────────────────────────────────

int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr,
            "Usage: %s [options] [--] <program> [args...]\n"
            "  -v / --verbose      print every sample (ip, addr, objects)\n"
            "  --samples N         collect N samples, print them, then exit\n"
            "  --dump-maps         print known memory regions at startup\n"
            "Examples:\n"
            "  %s -- ./benchmark 1\n"
            "  %s --samples 30 -- ./benchmark 2\n"
            "  %s -v -- ./benchmark 6\n",
            argv[0], argv[0], argv[0], argv[0]);
        return 1;
    }

    bool dump_maps_flag = false;
    int prog_start = 1;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--") == 0) { prog_start = i + 1; break; }
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            g_verbose = true;
        } else if (strcmp(argv[i], "--dump-maps") == 0) {
            dump_maps_flag = true;
        } else if (strcmp(argv[i], "--samples") == 0 && i + 1 < argc) {
            g_sample_limit = (uint64_t)std::atoll(argv[++i]);
        } else {
            prog_start = i;
            break;
        }
    }
    if (prog_start >= argc) {
        fprintf(stderr, "No program specified\n");
        return 1;
    }

    // Create FIFO for visualizer
    const char *fifo = "/tmp/pebs_tracer.fifo";
    unlink(fifo);
    if (mkfifo(fifo, 0666) < 0 && errno != EEXIST) {
        perror("mkfifo");
        return 1;
    }
    // Open O_RDWR: the process holds both ends of the pipe, so writes always
    // succeed even without a reader.  Data buffers in the kernel pipe (up to 64 KB)
    // and becomes readable as soon as the visualizer opens the FIFO.
    int fifo_rdwr = open(fifo, O_RDWR | O_NONBLOCK);
    if (fifo_rdwr < 0) { perror("[tracer] open fifo O_RDWR"); }

    auto t_start = std::chrono::steady_clock::now();

    // Fork child
    pid_t child = fork();
    if (child < 0) { perror("fork"); return 1; }
    if (child == 0) {
        execvp(argv[prog_start], argv + prog_start);
        perror("execvp");
        _exit(1);
    }

    g_target_pid    = child;
    g_target_binary = argv[prog_start];
    // strip path for display
    if (auto p = g_target_binary.rfind('/'); p != std::string::npos)
        g_target_binary = g_target_binary.substr(p + 1);

    printf("[tracer] Monitoring PID %d  (%s)%s\n",
           (int)child, argv[prog_start],
           g_verbose ? "  [verbose]" : "");
    fflush(stdout);

    // ── Open perf events IMMEDIATELY after fork ────────────────────────────
    // AMD IBS: one fd per CPU (IBS is a per-CPU PMU, cpu=-1 not supported)
    // Intel fallback: two fds with cpu=-1 (process-wide)
    std::vector<int> all_fds;   // all perf fds to clean up
    std::vector<int> ibs_fds;
    int fd_intel_loads  = -1;
    int fd_intel_stores = -1;

    ibs_fds = open_amd_ibs_percpu(child);

    if (ibs_fds.empty()) {
        // Intel MEM_INST_RETIRED fallback
        g_cfg = {false, false, true};
        fd_intel_loads  = open_intel_raw(child, 0x81D0, true);
        fd_intel_stores = open_intel_raw(child, 0x82D0, false);
        if (fd_intel_loads >= 0 && fd_intel_stores >= 0) {
            printf("[tracer] Intel MEM_INST_RETIRED: loads=%d stores=%d\n",
                   fd_intel_loads, fd_intel_stores);
        } else {
            fprintf(stderr,
                "[tracer] All perf_event_open attempts failed: %s\n"
                "  sudo sysctl kernel.perf_event_paranoid=1\n",
                strerror(errno));
            kill(child, SIGTERM);
            waitpid(child, nullptr, 0);
            return 1;
        }
    }

    // Brief pause so the child can exec and load its libraries
    usleep(100000);   // 100 ms — enough for dynamic linker to load all libs
    load_proc_maps(child);

    if (dump_maps_flag || g_verbose)
        dump_maps();

    if (g_sample_limit > 0) {
        printf("[tracer] Collecting first %llu samples from %s...\n",
               (unsigned long long)g_sample_limit, g_target_binary.c_str());
        printf("%-5s  %-14s  %-22s  %-14s  %-18s  %s\n",
               "OP", "ip (hex)", "code object", "addr (hex)", "data object", "bucket");
        printf("%s\n", std::string(90, '-').c_str());
    } else {
        printf("[tracer] FIFO ready. Run 'python3 visualizer.py' in another terminal.\n");
    }

    // Periodic /proc/pid/maps refresh (50 ms — catches heap growth quickly)
    std::thread t_refresh([&]() {
        while (g_running) { usleep(50000); load_proc_maps(child); }
    });

    // Start reader threads
    std::vector<std::thread> reader_threads;
    if (!ibs_fds.empty()) {
        // AMD: all IBS fds use the same mode (data_src or raw or minimal)
        for (int fd : ibs_fds) {
            reader_threads.emplace_back(ring_buffer_reader, fd,
                                        std::string(""),  // type from data_src/raw
                                        g_cfg.use_data_src);
            all_fds.push_back(fd);
        }
    } else {
        // Intel: separate fds per access type
        reader_threads.emplace_back(ring_buffer_reader, fd_intel_loads,
                                    std::string("READ"), false);
        reader_threads.emplace_back(ring_buffer_reader, fd_intel_stores,
                                    std::string("WRITE"), false);
        all_fds.push_back(fd_intel_loads);
        all_fds.push_back(fd_intel_stores);
    }

    std::thread t_out(output_thread, fifo, fifo_rdwr);

    // Wait for child; if sample limit hit, child is still running — kill it
    int status;
    if (g_sample_limit > 0) {
        // Poll until g_running goes false (sample limit reached), then kill child
        while (g_running.load()) usleep(10000);
        kill(child, SIGTERM);
    }
    waitpid(child, &status, 0);

    g_running = false;

    t_refresh.join();
    for (auto &t : reader_threads) t.join();

    g_queue_cv.notify_all();
    t_out.join();

    if (g_sample_limit > 0) {
        printf("%s\n", std::string(90, '-').c_str());
    }
    printf("[tracer] Total samples: %llu  (READ=%llu  WRITE=%llu  LOST=%llu)\n",
           (unsigned long long)g_total.load(),
           (unsigned long long)g_total_read.load(),
           (unsigned long long)g_total_write.load(),
           (unsigned long long)g_total_lost.load());

    for (int fd : all_fds) close(fd);

    // For short-lived processes (< 10 s): keep the FIFO open so a visualizer that
    // was not yet connected can still connect and read the buffered samples.
    // fifo_rdwr (O_RDWR) is the last write-reference; closing it signals EOF to readers.
    {
        using sc = std::chrono::steady_clock;
        auto elapsed_s = std::chrono::duration_cast<std::chrono::seconds>(
                             sc::now() - t_start).count();
        if (elapsed_s < 10 && fifo_rdwr >= 0) {
            printf("[tracer] Short-lived process — FIFO buffered. "
                   "Connect visualizer within 10 s.\n");
            fflush(stdout);
            sleep(10);
        }
    }
    if (fifo_rdwr >= 0) close(fifo_rdwr);
    unlink(fifo);
    return 0;
}
