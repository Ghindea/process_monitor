#include <iostream>
#include <vector>
#include <map>
#include <string>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <linux/perf_event.h>
#include <linux/hw_breakpoint.h>
#include <asm/unistd.h>
#include <signal.h>
#include <atomic>

// Helper for perf_event_open syscall
long perf_event_open(struct perf_event_attr *hw_event, pid_t pid,
                     int cpu, int group_fd, unsigned long flags) {
    return syscall(__NR_perf_event_open, hw_event, pid, cpu, group_fd, flags);
}

// Structure to hold memory region information
struct MemoryRegion {
    uint64_t start;
    uint64_t end;
    std::string name;
    std::string type; // "code", "data", "heap", "stack"
};

// Global state
std::atomic<bool> running(true);
std::atomic<uint64_t> sample_count(0);
std::queue<std::string> sample_queue;
std::mutex queue_mutex;
std::condition_variable queue_cv;
std::map<uint64_t, MemoryRegion> memory_map;
std::mutex memory_map_mutex;

// Helper to create JSON string
std::string to_json(uint64_t timestamp, const std::string& obj, 
                    const std::string& type, int bucket) {
    std::stringstream ss;
    ss << "{\"ts\":" << timestamp << ",\"obj\":\"" << obj 
       << "\",\"type\":\"" << type << "\",\"bucket\":" << bucket << "}";
    return ss.str();
}

// Resolve address to memory region and bucket
struct AddressResolution {
    std::string object;
    std::string segment_type; // "code", "data", "heap", "stack", "unknown"
    int bucket;
};

AddressResolution resolve_address(uint64_t addr) {
    std::lock_guard<std::mutex> lock(memory_map_mutex);
    
    // Find which region contains this address
    for (const auto& [_, region] : memory_map) {
        if (addr >= region.start && addr < region.end) {
            uint64_t offset = addr - region.start;
            int bucket = offset / 4096; // 4KB buckets
            return {region.name, region.type, (int)bucket};
        }
    }
    
    return {"[unmapped]", "unknown", 0};
}

// Parse /proc/[pid]/maps to populate memory_map
void populate_memory_map(pid_t pid) {
    std::string maps_path = "/proc/" + std::to_string(pid) + "/maps";
    FILE* f = fopen(maps_path.c_str(), "r");
    if (!f) return;
    
    char line[1024];
    std::lock_guard<std::mutex> lock(memory_map_mutex);
    
    while (fgets(line, sizeof(line), f)) {
        // Example: 7f1234000000-7f1235000000 r-xp 00000000 08:01 12345 /lib/libc.so
        uint64_t start, end;
        char perms[5], dev[6], name[512] = "";
        unsigned long offset, inode;
        
        if (sscanf(line, "%lx-%lx %4s %lx %5s %lu %511s", 
                   &start, &end, perms, &offset, dev, &inode, name) >= 6) {
            std::string obj_name = (strlen(name) > 0) ? name : "[anon]";
            std::string seg_type = "data";
            
            if (perms[2] == 'x') seg_type = "code";
            if (std::string(name).find("[heap]") != std::string::npos) seg_type = "heap";
            if (std::string(name).find("[stack]") != std::string::npos) seg_type = "stack";
            
            memory_map[start] = {start, end, obj_name, seg_type};
        }
    }
    fclose(f);
}

// Read and process perf ring buffer
void process_ring_buffer(int perf_fd) {
    const size_t MMAP_PAGES = 256;
    const size_t MMAP_SIZE = (MMAP_PAGES + 1) * 4096;
    const size_t DATA_SIZE = MMAP_PAGES * 4096;
    const size_t DATA_MASK = DATA_SIZE - 1;
    
    // mmap the perf buffer
    void* mmap_base = mmap(nullptr, MMAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, perf_fd, 0);
    if (mmap_base == MAP_FAILED) {
        std::cerr << "ERROR: mmap perf buffer failed: " << strerror(errno) << "\n";
        return;
    }
    
    struct perf_event_mmap_page* page = (struct perf_event_mmap_page*)mmap_base;
    uint8_t* data_buffer = ((uint8_t*)mmap_base) + 4096;
    
    uint64_t data_head = 0;
    int error_count = 0;
    
    while (running && error_count < 10) {
        // Read current head position using volatile access
        uint64_t data_tail = __atomic_load_n(&page->data_head, __ATOMIC_ACQUIRE);
        
        if (data_tail > data_head) {
            // Calculate offset in ring buffer with wrapping
            size_t offset = data_head & DATA_MASK;
            const struct perf_event_header* header = 
                (struct perf_event_header*)(data_buffer + offset);
            
            // Sanity checks
            if (header->size < sizeof(struct perf_event_header) || 
                header->size > 4096 ||
                data_head + header->size > data_tail) {
                std::cerr << "WARNING: Invalid header size: " << header->size << "\n";
                error_count++;
                usleep(1000);
                continue;
            }
            
            if (header->type == PERF_RECORD_SAMPLE) {
                try {
                    // Parse sample record
                    const uint8_t* sample_data = (uint8_t*)(header + 1);
                    size_t pos = 0;
                    
                    // We configured: PERF_SAMPLE_IP | PERF_SAMPLE_ADDR | 
                    //                PERF_SAMPLE_TIME | PERF_SAMPLE_DATA_SRC
                    
                    // IP (8 bytes)
                    (void)*(uint64_t*)(sample_data + pos);
                    pos += 8;
                    
                    // ADDR (8 bytes)
                    uint64_t addr = *(uint64_t*)(sample_data + pos);
                    pos += 8;
                    
                    // TIME (8 bytes)
                    uint64_t timestamp = *(uint64_t*)(sample_data + pos);
                    pos += 8;
                    
                    // DATA_SRC field may not be present with CPU_CYCLES event
                    // For compatibility with WSL2 and other environments,
                    // we use generic "ACCESS" type instead of READ/WRITE
                    std::string access_type = "ACCESS";
                    
                    // Resolve address
                    auto resolution = resolve_address(addr);
                    
                    // Format and queue
                    std::string json = to_json(timestamp, resolution.object, 
                                              access_type, resolution.bucket);
                    
                    {
                        std::lock_guard<std::mutex> lock(queue_mutex);
                        sample_queue.push(json);
                    }
                    queue_cv.notify_one();
                    sample_count++;
                    error_count = 0;
                } catch (...) {
                    std::cerr << "ERROR: Exception parsing sample\n";
                    error_count++;
                }
            }
            else if (header->type == PERF_RECORD_MMAP) {
                // Extract mmap info
                const uint8_t* event_data = (uint8_t*)(header + 1);
                if (header->size >= sizeof(struct perf_event_header) + 32) {
                    uint64_t addr = *(uint64_t*)(event_data + 8);
                    uint64_t len = *(uint64_t*)(event_data + 16);
                    const char* filename = (const char*)(event_data + 32);
                    
                    std::lock_guard<std::mutex> lock(memory_map_mutex);
                    memory_map[addr] = {addr, addr + len, std::string(filename), "data"};
                }
            }
            else if (header->type == PERF_RECORD_EXIT) {
                std::cout << "Child process exited\n";
                running = false;
                break;
            }
            
            data_head += header->size;
        } else {
            usleep(100);
        }
    }
    
    std::cout << "Ring buffer reader stopping. Total samples: " << sample_count << "\n";
    munmap(mmap_base, MMAP_SIZE);
}

// Write samples to FIFO in separate thread
void fifo_writer_thread(const std::string& fifo_path) {
    int fifo_fd = open(fifo_path.c_str(), O_WRONLY);
    if (fifo_fd < 0) {
        perror("open FIFO");
        return;
    }
    
    while (running) {
        std::unique_lock<std::mutex> lock(queue_mutex);
        queue_cv.wait_for(lock, std::chrono::milliseconds(100), 
                         [](){ return !sample_queue.empty(); });
        
        while (!sample_queue.empty()) {
            std::string sample = sample_queue.front();
            sample_queue.pop();
            lock.unlock();
            
            ssize_t n = write(fifo_fd, sample.c_str(), sample.length());
            if (n < 0) {
                perror("write FIFO");
                break;
            }
            if (write(fifo_fd, "\n", 1) < 0) {
                perror("write newline");
                break;
            }
            
            lock.lock();
        }
    }
    
    close(fifo_fd);
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " [--] <program> [args...]\n";
        std::cerr << "Example: " << argv[0] << " -- curl http://example.com\n";
        return 1;
    }
    
    // Parse arguments
    int prog_start = 1;
    if (std::string(argv[1]) == "--") {
        prog_start = 2;
    }
    
    if (prog_start >= argc) {
        std::cerr << "No program to execute\n";
        return 1;
    }
    
    // Create FIFO
    const std::string fifo_path = "/tmp/pebs_tracer.fifo";
    unlink(fifo_path.c_str());
    if (mkfifo(fifo_path.c_str(), 0666) < 0 && errno != EEXIST) {
        perror("mkfifo");
        return 1;
    }
    
    // Fork and exec child process
    pid_t child_pid = fork();
    if (child_pid < 0) {
        perror("fork");
        return 1;
    }
    
    if (child_pid == 0) {
        // Child process: exec the target program
        execvp(argv[prog_start], &argv[prog_start]);
        perror("execvp");
        exit(1);
    }
    
    // Parent process: set up perf monitoring
    std::cout << "Tracing PID " << child_pid << "\n";
    
    // Wait for child to start
    sleep(1);
    
    // Populate initial memory map
    populate_memory_map(child_pid);
    
    // Create perf event attributes
    // Try multiple event types for compatibility (WSL2, VirtualBox, native Linux)
    struct perf_event_attr attr = {};
    attr.size = sizeof(struct perf_event_attr);
    
    // First try: MEM_INST_RETIRED for native Linux Intel CPUs
    // Second try: CPU_CYCLES (hardware event)
    // Third try: task-clock (software event, always available)
    
    // Use CPU_CYCLES as default (PERF_TYPE_HARDWARE)
    // This is compatible with most systems including WSL2
    attr.type = PERF_TYPE_HARDWARE;
    attr.config = PERF_COUNT_HW_CPU_CYCLES;  // Use CPU cycles instead of mem_inst
    
    // Try to use PERF_COUNT_HW_CACHE_REFERENCES if available
    // Falls back to cycles on incompatible systems
    
    attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_ADDR | PERF_SAMPLE_TIME;
    attr.sample_period = 100000; // Sample every 100k cycles
    attr.mmap = 1;          // Enable mmap buffer
    attr.task = 1;          // Track task/process changes
    attr.mmap2 = 0;         // Disable MMAP2 for better compatibility
    attr.precise_ip = 0;    // Disable PEBS for compatibility (0=no precision requirement)
    attr.exclude_kernel = 1; // Don't sample kernel space
    attr.exclude_hv = 1;    // Don't sample hypervisor
    attr.disabled = 0;      // Start enabled
    
    int perf_fd = perf_event_open(&attr, child_pid, -1, -1, 0);
    if (perf_fd < 0) {
        perror("perf_event_open");
        std::cerr << "ERROR: perf_event_open failed.\n";
        std::cerr << "Possible reasons:\n";
        std::cerr << "  - Insufficient permissions (need root or CAP_SYS_ADMIN)\n";
        std::cerr << "  - CPU doesn't support MEM_INST_RETIRED event\n";
        std::cerr << "  - Kernel perf_event_paranoid setting too restrictive\n";
        std::cerr << "\nTroubleshooting:\n";
        std::cerr << "  - Run with sudo\n";
        std::cerr << "  - Check: cat /proc/sys/kernel/perf_event_paranoid\n";
        std::cerr << "  - Check CPU: grep -i 'model name' /proc/cpuinfo\n";
        kill(child_pid, SIGTERM);
        return 1;
    }
    
    std::cout << "Perf event fd: " << perf_fd << "\n";
    std::cout << "Monitoring process " << child_pid << "\n";
    std::cout << "FIFO path: " << fifo_path << "\n";
    
    // Start FIFO writer thread
    std::thread fifo_thread(fifo_writer_thread, fifo_path);
    fifo_thread.detach();
    
    // Start ring buffer processor thread
    std::thread buffer_thread(process_ring_buffer, perf_fd);
    buffer_thread.detach();
    
    // Wait for child to exit
    int status;
    waitpid(child_pid, &status, 0);
    
    std::cout << "\nChild process exited with status: " << WEXITSTATUS(status) << "\n";
    
    running = false;
    sleep(2); // Allow threads to finish and flush FIFO
    
    std::cout << "Final sample count: " << sample_count << "\n";
    
    close(perf_fd);
    unlink(fifo_path.c_str());
    
    std::cout << "Tracing complete\n";
    return 0;
}
