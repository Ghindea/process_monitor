#!/bin/bash
# Quick start guide for PEBS Tracer

echo "========================================"
echo "PEBS Memory Tracer - Quick Start Guide"
echo "========================================"
echo ""

# Check prerequisites
echo "Checking prerequisites..."
echo ""

# Check if we're on Linux
if ! [[ "$OSTYPE" == "linux-gnu"* ]]; then
    echo "ERROR: This tool requires Linux"
    exit 1
fi
echo "✓ Running on Linux"

# Check Python
if ! command -v python3 &> /dev/null; then
    echo "ERROR: Python 3 not found"
    exit 1
fi
echo "✓ Python 3 found"

# Check matplotlib
if ! python3 -c "import matplotlib" 2>/dev/null; then
    echo "⚠ matplotlib not found. Installing..."
    pip3 install matplotlib numpy
fi
echo "✓ matplotlib available"

# Check for root/sudo
if [ "$EUID" = 0 ]; then
    echo "✓ Running as root"
else
    echo "⚠ Not running as root. Some features may require sudo."
fi

echo ""
echo "========================================"
echo "Quick Start"
echo "========================================"
echo ""

echo "Step 1: In terminal 1, start the visualizer:"
echo "  ./visualizer.py 10"
echo ""

echo "Step 2: In terminal 2, start the tracer:"
echo "  sudo ./pebs_tracer -- ./benchmark 1"
echo ""

echo "Step 3: Watch the live histogram update in the visualizer window"
echo ""

echo "Available benchmarks:"
echo "  1 = Linear heap access (sequential writes)"
echo "  2 = Random access (sparse access pattern)"  
echo "  3 = Stack access (recursion-based)"
echo ""

echo "Example commands:"
echo "  sudo ./pebs_tracer -- ./benchmark 1"
echo "  sudo ./pebs_tracer -- ./benchmark 2"
echo "  sudo ./pebs_tracer -- ./benchmark 3"
echo ""

echo "To trace any program:"
echo "  sudo ./pebs_tracer -- /path/to/program [args...]"
echo ""

echo "Advanced: Custom sliding window size"
echo "  ./visualizer.py 20  # 20-second window instead of 10"
echo ""

echo "Troubleshooting:"
echo "  - Run setup.sh to check system configuration"
echo "  - Check dmesg for perf_event errors: dmesg | tail"
echo "  - Ensure visualizer is running before starting tracer"
echo ""
