#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <algorithm>

#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>

#include "globals.h"
#include "memmap.h"
#include "perf_open.h"
#include "ring_reader.h"
#include "output.h"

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

    const char *fifo = "/tmp/pebs_tracer.fifo";
    unlink(fifo);
    if (mkfifo(fifo, 0666) < 0 && errno != EEXIST) {
        perror("mkfifo");
        return 1;
    }
    int fifo_rdwr = open(fifo, O_RDWR | O_NONBLOCK);
    if (fifo_rdwr < 0) { perror("[tracer] open fifo O_RDWR"); }

    auto t_start = std::chrono::steady_clock::now();

    pid_t child = fork();
    if (child < 0) { perror("fork"); return 1; }
    if (child == 0) {
        execvp(argv[prog_start], argv + prog_start);
        perror("execvp");
        _exit(1);
    }

    g_target_pid    = child;
    g_target_binary = argv[prog_start];
    if (auto p = g_target_binary.rfind('/'); p != std::string::npos)
        g_target_binary = g_target_binary.substr(p + 1);

    printf("[tracer] Monitoring PID %d  (%s)%s\n",
           (int)child, argv[prog_start],
           g_verbose ? "  [verbose]" : "");
    fflush(stdout);

    std::vector<int> all_fds;
    std::vector<int> ibs_fds;
    int fd_intel_loads  = -1;
    int fd_intel_stores = -1;

    ibs_fds = open_amd_ibs_percpu(child);

    if (ibs_fds.empty()) {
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

    usleep(100000);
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

    std::thread t_refresh([&]() {
        while (g_running) { usleep(50000); load_proc_maps(child); }
    });

    std::vector<std::thread> reader_threads;
    if (!ibs_fds.empty()) {
        for (int fd : ibs_fds) {
            reader_threads.emplace_back(ring_buffer_reader, fd,
                                        std::string(""), g_cfg.use_data_src);
            all_fds.push_back(fd);
        }
    } else {
        reader_threads.emplace_back(ring_buffer_reader, fd_intel_loads,
                                    std::string("READ"), false);
        reader_threads.emplace_back(ring_buffer_reader, fd_intel_stores,
                                    std::string("WRITE"), false);
        all_fds.push_back(fd_intel_loads);
        all_fds.push_back(fd_intel_stores);
    }

    std::thread t_out(output_thread, fifo, fifo_rdwr);

    int status;
    if (g_sample_limit > 0) {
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

    {
        using sc = std::chrono::steady_clock;
        auto elapsed_s = std::chrono::duration_cast<std::chrono::seconds>(
                             sc::now() - t_start).count();
        if (elapsed_s < 10 && fifo_rdwr >= 0) {
            printf("[tracer] Short-lived process -- FIFO buffered. "
                   "Connect visualizer within 10 s.\n");
            fflush(stdout);
            sleep(10);
        }
    }
    if (fifo_rdwr >= 0) close(fifo_rdwr);
    unlink(fifo);
    return 0;
}
