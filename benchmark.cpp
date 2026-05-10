#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>
#include <chrono>
#include <random>
#include <csignal>

static volatile sig_atomic_t g_keep_running = 1;
static void handle_sigint(int) { g_keep_running = 0; }

// 1 – linear heap writes (clearly fills buckets one by one)
static void linear_heap_write(size_t sz, int iters) {
    volatile char *buf = new char[sz]();
    for (int it = 0; it < iters; ++it)
        for (size_t i = 0; i < sz; ++i)
            buf[i] = (char)(i & 0xFF);
    delete[] const_cast<char *>(buf);
}

// 2 – linear heap reads (separate load pattern)
static void linear_heap_read(size_t sz, int iters) {
    char *buf = new char[sz]();
    memset(buf, 0x42, sz);
    volatile long sum = 0;
    for (int it = 0; it < iters; ++it)
        for (size_t i = 0; i < sz; ++i)
            sum += buf[i];
    (void)sum;
    delete[] buf;
}

// 3 – random (strided) access – exercises many distinct buckets
static void random_access(size_t sz, int iters) {
    volatile char *buf = new char[sz]();
    // stride = 128 bytes  →  different cache lines, many buckets touched
    for (int it = 0; it < iters; ++it)
        for (size_t i = 0; i < sz; i += 128)
            buf[i] ^= 1;
    delete[] const_cast<char *>(buf);
}

// 4 – stack access (demonstrates stack region in visualizer)
static void stack_access(int depth) {
    if (depth <= 0) return;
    volatile char frame[4096];
    volatile long chk = 0;
    for (int i = 0; i < 4096; ++i) { frame[i] = (char)i; chk += frame[i]; }
    (void)chk;
    stack_access(depth - 1);
}

// 6 – libc memset + memcpy → code objects must show libc.so.6
// Buffers allocated once so the heap region is stable in the tracer's maps.
static void libc_memset_memcpy(size_t sz) {
    static char *src = nullptr, *dst = nullptr;
    static size_t cur = 0;
    if (cur != sz) {
        delete[] src; delete[] dst;
        src = new char[sz](); dst = new char[sz]();
        cur = sz;
    }
    memset(src, 0xAB, sz);    // WRITE entire buffer via libc
    memcpy(dst, src, sz);     // READ src + WRITE dst via libc
    volatile long chk = dst[sz / 2];
    (void)chk;
}

// 5 – mixed: multiple malloc()s → multiple heap regions / buckets
static void multi_alloc(int n_allocs, size_t each) {
    std::vector<char *> ptrs;
    ptrs.reserve(n_allocs);
    for (int i = 0; i < n_allocs; ++i) {
        char *p = new char[each]();
        for (size_t j = 0; j < each; ++j) p[j] = (char)(i + j);
        ptrs.push_back(p);
    }
    // Read all back
    volatile long chk = 0;
    for (auto *p : ptrs) {
        for (size_t j = 0; j < each; ++j) chk += p[j];
    }
    (void)chk;
    for (auto *p : ptrs) delete[] p;
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <type>\n"
                  << "  1  linear heap WRITE       (loops until Ctrl-C)\n"
                  << "  2  linear heap READ        (loops until Ctrl-C)\n"
                  << "  3  random/strided access   (loops until Ctrl-C)\n"
                  << "  4  stack access            (loops until Ctrl-C)\n"
                  << "  5  multi-alloc mixed       (loops until Ctrl-C)\n"
                  << "  6  libc memset+memcpy      (loops until Ctrl-C)\n";
        return 1;
    }

    signal(SIGINT,  handle_sigint);
    signal(SIGTERM, handle_sigint);

    int type = std::atoi(argv[1]);
    long iters = 0;
    auto t0 = std::chrono::steady_clock::now();

    std::cout << "Running type " << type << " — press Ctrl-C to stop\n";
    std::cout.flush();

    while (g_keep_running) {
        switch (type) {
            case 1: linear_heap_write(4 << 20, 50);  break;
            case 2: linear_heap_read (4 << 20, 50);  break;
            case 3: random_access((size_t)32 << 20, 20); break;
            case 4: stack_access(200); break;
            case 5: multi_alloc(10, 512 * 1024); break;
            case 6: libc_memset_memcpy(8 << 20); break;
            default:
                std::cerr << "Unknown type " << type << "\n";
                return 1;
        }
        ++iters;
    }

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    std::cout << "\ndone — " << iters << " outer iterations in " << ms << " ms\n";
    return 0;
}
