#pragma once

// Drains g_queue and writes JSON lines (SAMPLE and STATS records) to the FIFO.
// rdwr_fd is the O_RDWR descriptor held by main(); this thread must not close it.
void output_thread(const char *fifo_path, int rdwr_fd);
