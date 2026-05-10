#pragma once

#include <string>

// Reads the perf ring buffer on fd until g_running is false.
// Pushes decoded Sample events into g_queue.
//
// fixed_type: "READ" or "WRITE" for Intel mode (each fd is dedicated to one
//             access type); pass empty string for AMD IBS mode.
// use_data_src: when true, parse the DATA_SRC field to distinguish loads from
//               stores (AMD IBS DATA_SRC tier).
void ring_buffer_reader(int fd, const std::string &fixed_type, bool use_data_src);
