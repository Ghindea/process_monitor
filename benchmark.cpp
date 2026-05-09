#include <cstdlib>
#include <cstring>
#include <iostream>
#include <chrono>

// Simple memory access pattern: linear access in heap
void linear_heap_access(size_t size, int iterations) {
    char* buffer = new char[size];
    
    for (int iter = 0; iter < iterations; ++iter) {
        for (size_t i = 0; i < size; ++i) {
            buffer[i] += 1; // Write operation
        }
    }
    
    delete[] buffer;
}

// Random memory access pattern
void random_access(size_t size, int iterations) {
    char* buffer = new char[size];
    
    for (int iter = 0; iter < iterations; ++iter) {
        for (size_t i = 0; i < size; i += 128) {
            // Access every 128 bytes (random-like pattern)
            buffer[i] += 1;
        }
    }
    
    delete[] buffer;
}

// Stack access pattern
void stack_access(int depth) {
    if (depth <= 0) return;
    
    volatile char stack_buffer[1024];
    for (int i = 0; i < 1024; ++i) {
        stack_buffer[i] += 1;
    }
    
    stack_access(depth - 1);
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <benchmark_type>\n";
        std::cerr << "  1 = linear_heap\n";
        std::cerr << "  2 = random_access\n";
        std::cerr << "  3 = stack_access\n";
        return 1;
    }
    
    int type = std::atoi(argv[1]);
    
    switch (type) {
        case 1:
            std::cout << "Running linear heap access benchmark\n";
            linear_heap_access(1024 * 1024, 100);
            break;
        case 2:
            std::cout << "Running random access benchmark\n";
            random_access(1024 * 1024 * 10, 50);
            break;
        case 3:
            std::cout << "Running stack access benchmark\n";
            stack_access(100);
            break;
        default:
            std::cerr << "Unknown benchmark type\n";
            return 1;
    }
    
    std::cout << "Benchmark complete\n";
    return 0;
}
