#!/usr/bin/env python3
"""
Live memory access visualization for PEBS tracer.
Reads line-delimited JSON from FIFO and displays dynamic histogram.
"""

import os
import sys
import json
import threading
from collections import defaultdict, deque
from pathlib import Path
import time

import matplotlib.pyplot as plt
import matplotlib.animation as animation
from matplotlib.patches import Rectangle
import numpy as np

FIFO_PATH = "/tmp/pebs_tracer.fifo"
DEFAULT_WINDOW_SIZE = 10  # seconds, for sliding window bonus

class MemoryAccessVisualizer:
    def __init__(self, window_size=DEFAULT_WINDOW_SIZE):
        self.window_size = window_size
        self.data_lock = threading.Lock()
        
        # Time-indexed samples: {timestamp: [(object, access_type, bucket)]}
        self.samples = defaultdict(list)
        self.sample_times = deque()  # deque of (timestamp, data)
        
        # Aggregated data: {(object, access_type): {bucket: count}}
        self.current_data = defaultdict(lambda: defaultdict(int))
        
        # Metadata
        self.all_objects = set()
        self.max_bucket = 0
        
        # Running flag
        self.running = True
        
    def read_from_fifo(self):
        """Read samples from FIFO in background thread."""
        try:
            # Block until reader is available
            fifo_fd = open(FIFO_PATH, 'r')
            print(f"Connected to FIFO: {FIFO_PATH}")
            
            for line in fifo_fd:
                if not self.running:
                    break
                    
                try:
                    record = json.loads(line.strip())
                    
                    timestamp = record.get('ts', 0)
                    obj_name = record.get('obj', 'unknown')
                    access_type = record.get('type', 'UNKNOWN')
                    bucket = record.get('bucket', 0)
                    
                    with self.data_lock:
                        self.samples[timestamp].append((obj_name, access_type, bucket))
                        self.sample_times.append((timestamp, (obj_name, access_type, bucket)))
                        
                        # Track metadata
                        self.all_objects.add(obj_name)
                        self.max_bucket = max(self.max_bucket, bucket + 1)
                        
                        # Update current data
                        key = (obj_name, access_type)
                        self.current_data[key][bucket] += 1
                        
                except json.JSONDecodeError:
                    print(f"Invalid JSON: {line}", file=sys.stderr)
                    
        except FileNotFoundError:
            print(f"FIFO not found: {FIFO_PATH}", file=sys.stderr)
        except KeyboardInterrupt:
            pass
        finally:
            self.running = False
            
    def get_windowed_data(self, current_time):
        """Get data within sliding window."""
        window_start = current_time - self.window_size
        windowed = defaultdict(lambda: defaultdict(int))
        
        for timestamp, (obj_name, access_type, bucket) in self.sample_times:
            if timestamp >= window_start:
                key = (obj_name, access_type)
                windowed[key][bucket] += 1
                
        return windowed
    
    def animate(self, frame):
        """Animation callback for live updates."""
        plt.clf()
        
        with self.data_lock:
            if not self.all_objects:
                plt.text(0.5, 0.5, 'Waiting for samples...', 
                        ha='center', va='center', transform=plt.gca().transAxes)
                return
            
            # Get current data (sliding window if available)
            current_time = time.time()
            data_to_plot = self.get_windowed_data(current_time)
            
            if not data_to_plot:
                plt.text(0.5, 0.5, 'No data in window...', 
                        ha='center', va='center', transform=plt.gca().transAxes)
                return
            
            # Prepare visualization
            objects = sorted(self.all_objects)
            # Access types from samples (could be READ, WRITE, ACCESS, or UNKNOWN)
            access_types = sorted(set(key[1] for key in data_to_plot.keys()))
            if not access_types:
                access_types = ['ACCESS']
            
            # Calculate layout: rows=objects, cols=access_types
            n_rows = len(objects)
            n_cols = len(access_types)
            
            for i, obj_name in enumerate(objects):
                for j, access_type in enumerate(access_types):
                    ax = plt.subplot(n_rows, n_cols, i * n_cols + j + 1)
                    
                    key = (obj_name, access_type)
                    if key not in data_to_plot:
                        ax.set_title(f"{obj_name} - {access_type}")
                        ax.text(0.5, 0.5, 'No data', ha='center', va='center')
                        ax.set_xticks([])
                        ax.set_yticks([])
                        continue
                    
                    buckets = sorted(data_to_plot[key].keys())
                    counts = [data_to_plot[key][b] for b in buckets]
                    
                    # Create bar chart for buckets
                    ax.bar(buckets, counts, color='steelblue', edgecolor='navy', alpha=0.7)
                    ax.set_title(f"{obj_name} - {access_type}", fontsize=10)
                    ax.set_xlabel("Bucket (4KB chunks)", fontsize=8)
                    ax.set_ylabel("Count", fontsize=8)
                    ax.grid(True, alpha=0.3)
                    
            plt.tight_layout()
            plt.suptitle(f"Memory Access Distribution (Last {self.window_size}s)", 
                        fontsize=12, y=0.995)

def main():
    if not os.path.exists(FIFO_PATH):
        print(f"FIFO does not exist: {FIFO_PATH}")
        print("Make sure the tracer is running first.")
        sys.exit(1)
    
    # Check for window size argument
    window_size = DEFAULT_WINDOW_SIZE
    if len(sys.argv) > 1:
        try:
            window_size = int(sys.argv[1])
        except ValueError:
            print(f"Invalid window size: {sys.argv[1]}")
            sys.exit(1)
    
    print(f"Starting visualizer with {window_size}s sliding window...")
    
    visualizer = MemoryAccessVisualizer(window_size=window_size)
    
    # Start FIFO reader thread
    reader_thread = threading.Thread(target=visualizer.read_from_fifo, daemon=True)
    reader_thread.start()
    
    # Create figure
    fig = plt.figure(figsize=(14, 8))
    fig.suptitle("Memory Access Trace Visualizer")
    
    # Create animation
    try:
        ani = animation.FuncAnimation(fig, visualizer.animate, interval=500, 
                                     repeat=True, blit=False)
        plt.show()
    except KeyboardInterrupt:
        print("Interrupted")
    finally:
        visualizer.running = False

if __name__ == '__main__':
    main()
