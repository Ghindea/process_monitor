#include "ring_reader.h"
#include "globals.h"
#include "memmap.h"

#include <cstdio>
#include <cstring>
#include <cerrno>
#include <vector>
#include <unistd.h>
#include <sys/mman.h>
#include <linux/perf_event.h>

#ifndef PERF_RECORD_MISC_MMAP_DATA
#define PERF_RECORD_MISC_MMAP_DATA (1 << 13)
#endif

#ifndef PERF_MEM_OP_LOAD
#define PERF_MEM_OP_LOAD  0x02ULL
#define PERF_MEM_OP_STORE 0x04ULL
#endif

void ring_buffer_reader(int fd, const std::string &fixed_type, bool use_data_src) {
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
    if (data_offset == 0) {
        data_offset = PAGE_SIZE;
        data_size   = MMAP_PAGES * PAGE_SIZE;
    }
    uint8_t  *data      = (uint8_t *)base + data_offset;
    uint64_t  DATA_MASK = data_size - 1;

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
    uint64_t tail = meta->data_tail;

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
                if (body_size < 24) { tail += hdr.size; continue; }

                uint64_t ip   = *(const uint64_t *)(body +  0);
                uint64_t ts   = *(const uint64_t *)(body +  8);
                uint64_t addr = *(const uint64_t *)(body + 16);

                std::string atype;
                if (use_data_src && body_size >= 32) {
                    uint64_t data_src = *(const uint64_t *)(body + 24);
                    uint64_t op = data_src & 0x1FULL;
                    if (op & PERF_MEM_OP_STORE)     atype = "WRITE";
                    else if (op & PERF_MEM_OP_LOAD) atype = "READ";
                    else { tail += hdr.size; continue; }
                } else if (g_cfg.use_raw && body_size >= 56) {
                    uint32_t raw_sz = *(const uint32_t *)(body + 24);
                    if (raw_sz >= 28) {
                        const uint64_t *regs = (const uint64_t *)(body + 32);
                        uint64_t ibs_op_data = regs[2];
                        if ((ibs_op_data >> 19) & 1)      atype = "WRITE";
                        else if ((ibs_op_data >> 18) & 1) atype = "READ";
                        else { tail += hdr.size; continue; }
                    } else { tail += hdr.size; continue; }
                } else if (!fixed_type.empty()) {
                    atype = fixed_type;
                } else {
                    atype = "ACCESS";
                }

                if (addr != 0 && !is_kernel_addr(addr)) {
                    Sample s;
                    s.ts   = ts;
                    s.ip   = ip;
                    s.addr = addr;
                    s.type = atype;
                    s.data = resolve(addr);
                    s.code = resolve(ip);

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

                    if (atype == "READ") ++g_total_read;
                    else                 ++g_total_write;

                    {
                        std::lock_guard<std::mutex> lk(g_queue_mu);
                        g_queue.push(std::move(s));
                    }
                    g_queue_cv.notify_one();
                    ++g_total;
                }
            }
            else if (hdr.type == PERF_RECORD_MMAP || hdr.type == PERF_RECORD_MMAP2) {
                if (body_size >= 32) {
                    uint64_t addr = *(const uint64_t *)(body +  8);
                    uint64_t len  = *(const uint64_t *)(body + 16);
                    bool exec;
                    const char *fname;

                    if (hdr.type == PERF_RECORD_MMAP2 && body_size >= 65) {
                        uint32_t prot = *(const uint32_t *)(body + 56);
                        exec  = (prot & PROT_EXEC) != 0;
                        fname = (const char *)(body + 64);
                    } else {
                        exec  = !(hdr.misc & PERF_RECORD_MISC_MMAP_DATA);
                        fname = (const char *)(body + 32);
                    }
                    size_t fname_max = body_size - (size_t)(fname - (const char *)body);
                    char namebuf[512] = {};
                    strncpy(namebuf, fname, std::min(fname_max, sizeof(namebuf) - 1));
                    add_region(addr, len, namebuf, exec);
                }
            }
            else if (hdr.type == PERF_RECORD_LOST) {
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

        __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);

        if (!g_running) break;
        usleep(500);
    }

    __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
    munmap(base, MMAP_SIZE);
}
