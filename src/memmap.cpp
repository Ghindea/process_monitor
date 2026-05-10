#include "memmap.h"

#include <cstdio>
#include <cstring>
#include <algorithm>

std::map<uint64_t, MemRegion> g_mmap;
std::mutex                    g_mmap_mu;

bool is_kernel_addr(uint64_t addr) {
    return addr >= 0x0000800000000000ULL;
}

std::string basename_of(const std::string &path) {
    auto pos = path.rfind('/');
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

void load_proc_maps(pid_t pid) {
    char fpath[64];
    snprintf(fpath, sizeof(fpath), "/proc/%d/maps", (int)pid);
    FILE *f = fopen(fpath, "r");
    if (!f) return;

    char line[1024];
    std::lock_guard<std::mutex> lk(g_mmap_mu);
    while (fgets(line, sizeof(line), f)) {
        uint64_t      start, end;
        char          perms[8], dev[8];
        unsigned long pgoff, inode;
        char          name[512] = {};

        if (sscanf(line, "%lx-%lx %7s %lx %7s %lu %511[^\n]",
                   &start, &end, perms, &pgoff, dev, &inode, name) < 6)
            continue;

        std::string obj;
        if (name[0] == '\0')     obj = "[anon]";
        else if (name[0] == '[') obj = name;
        else                     obj = basename_of(name);

        bool exec = (perms[2] == 'x');
        g_mmap[start] = {start, end, obj, exec};
    }
    fclose(f);
}

void add_region(uint64_t addr, uint64_t len, const char *fname, bool exec) {
    std::string obj;
    if (!fname || fname[0] == '\0') obj = "[anon]";
    else if (fname[0] == '[')       obj = fname;
    else                            obj = basename_of(fname);

    std::lock_guard<std::mutex> lk(g_mmap_mu);
    g_mmap[addr] = {addr, addr + len, obj, exec};
}

AddrInfo resolve(uint64_t addr) {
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

void dump_maps() {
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
