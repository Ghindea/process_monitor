#include "output.h"
#include "globals.h"

#include <cstdio>
#include <cstring>
#include <cerrno>
#include <chrono>
#include <unistd.h>
#include <fcntl.h>

void output_thread(const char * /*fifo_path*/, int rdwr_fd) {
    using clock = std::chrono::steady_clock;
    auto     last_print = clock::now();
    auto     last_stats = clock::now();
    int      fifo_fd    = rdwr_fd;
    uint64_t n_printed  = 0;

    auto write_fifo = [&](const char *buf, int n) {
        if (fifo_fd < 0 || n <= 0) return;
        if (write(fifo_fd, buf, (size_t)n) < 0) {
            if (errno == EPIPE || errno == EBADF) {
                if (fifo_fd != rdwr_fd) { close(fifo_fd); fifo_fd = rdwr_fd; }
            }
        }
    };

    while (true) {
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

            if (g_sample_limit > 0) {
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

    if (fifo_fd >= 0 && fifo_fd != rdwr_fd) close(fifo_fd);
}
