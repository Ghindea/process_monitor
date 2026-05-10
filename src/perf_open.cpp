#include "perf_open.h"
#include "globals.h"

#include <cstdio>
#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <sys/mman.h>
#include <linux/perf_event.h>
#include <asm/unistd.h>

static long perf_event_open(struct perf_event_attr *attr, pid_t pid,
                             int cpu, int group_fd, unsigned long flags) {
    return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}

int read_pmu_type(const char *name) {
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

std::vector<int> open_amd_ibs_percpu(pid_t pid) {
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
    base.config        = 0;
    base.sample_period = 50000;
    base.disabled      = 0;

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
        int fd = (int)perf_event_open(&a, pid, 0, -1, 0);
        if (fd >= 0) {
            close(fd);
            working = a;
            g_cfg   = {t.ds, t.raw, true};
            printf("[tracer] IBS config: %s  (cpu=0 probe OK)\n", t.name);
            found = true;
            break;
        }
        a.mmap = a.mmap2 = a.mmap_data = a.task = a.comm = 0;
        fd = (int)perf_event_open(&a, pid, 0, -1, 0);
        if (fd >= 0) {
            close(fd);
            working = a;
            g_cfg   = {t.ds, t.raw, false};
            printf("[tracer] IBS config: %s (no mmap, cpu=0 probe OK)\n", t.name);
            found = true;
            break;
        }
        fprintf(stderr, "[tracer] IBS '%s' failed on cpu=0: %s\n",
                t.name, strerror(errno));
    }
    if (!found) return {};

    std::vector<int> fds;
    for (int cpu = 0; cpu < ncpus; ++cpu) {
        if (cpu > 0) working.mmap = working.mmap2 = working.mmap_data =
                         working.task = working.comm = 0;
        int fd = (int)perf_event_open(&working, pid, cpu, -1, 0);
        if (fd >= 0) fds.push_back(fd);
    }
    printf("[tracer] IBS opened on %d/%d CPUs\n", (int)fds.size(), ncpus);
    return fds;
}

int open_intel_raw(pid_t pid, uint64_t raw_cfg, bool track_mmaps) {
    struct perf_event_attr attr = {};
    attr.size          = sizeof(attr);
    attr.type          = PERF_TYPE_RAW;
    attr.config        = raw_cfg;
    attr.sample_type   = PERF_SAMPLE_IP | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR;
    attr.sample_period = 10000;
    attr.exclude_kernel = 1;
    attr.exclude_hv     = 1;
    if (track_mmaps)
        attr.mmap = attr.mmap2 = attr.mmap_data = attr.task = attr.comm = 1;

    for (int prec = 2; prec >= 0; --prec) {
        attr.precise_ip = (uint64_t)prec;
        int fd = (int)perf_event_open(&attr, pid, -1, -1, 0);
        if (fd >= 0) return fd;
    }
    return -1;
}
