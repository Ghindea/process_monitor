#!/bin/bash
# Test and validation script for PEBS tracer

set -e

echo "========================================"
echo "PEBS Tracer - Test & Validation Suite"
echo "========================================"
echo ""

TESTDIR="/tmp/pebs_tracer_test_$$"
mkdir -p "$TESTDIR"
cd "$TESTDIR"

# Copy binaries
cp /home/ghindea/process_monitor/{pebs_tracer,benchmark} .
cp /home/ghindea/process_monitor/visualizer.py .
chmod +x ./visualizer.py

echo "Test environment: $TESTDIR"
echo ""

# Test 1: Benchmark execution without tracing
echo "[Test 1] Running benchmark without tracing..."
timeout 10 ./benchmark 1 > /dev/null 2>&1 && echo "✓ Benchmark 1 runs successfully" || echo "✗ Benchmark 1 failed"

# Test 2: FIFO creation
echo ""
echo "[Test 2] Testing FIFO creation..."
rm -f /tmp/pebs_tracer.fifo
if mkfifo /tmp/pebs_tracer.fifo 2>/dev/null; then
    echo "✓ FIFO creation successful"
    rm -f /tmp/pebs_tracer.fifo
else
    echo "✗ FIFO creation failed"
fi

# Test 3: Tracer execution (requires root/permissions)
echo ""
echo "[Test 3] Testing tracer execution..."
if command -v sudo &> /dev/null && sudo -n whoami &> /dev/null; then
    echo "Running with sudo (password-less access available)"
    timeout 5 sudo ./pebs_tracer -- ./benchmark 1 > /tmp/tracer_output.txt 2>&1 &
    TRACER_PID=$!
    sleep 3
    
    if [ -e /tmp/pebs_tracer.fifo ]; then
        echo "✓ Tracer created FIFO successfully"
        
        # Try reading from FIFO
        timeout 2 cat /tmp/pebs_tracer.fifo | head -1 && echo "✓ FIFO communication working" || echo "⚠ FIFO empty or not responding"
    else
        echo "✗ Tracer did not create FIFO"
    fi
    
    wait $TRACER_PID 2>/dev/null || true
else
    echo "⚠ Skipping tracer test (requires password-less sudo)"
fi

# Test 4: Python environment
echo ""
echo "[Test 4] Checking Python dependencies..."
if python3 -c "import matplotlib" 2>/dev/null; then
    echo "✓ matplotlib installed"
else
    echo "✗ matplotlib not found - install with: pip3 install matplotlib numpy"
fi

if python3 -c "import json" 2>/dev/null; then
    echo "✓ json module available"
fi

if python3 -c "import threading" 2>/dev/null; then
    echo "✓ threading module available"
fi

# Test 5: JSON format validation
echo ""
echo "[Test 5] Testing JSON format..."
SAMPLE='{"ts":1234567890,"obj":"libc.so","type":"READ","bucket":42}'
if echo "$SAMPLE" | python3 -m json.tool > /dev/null 2>&1; then
    echo "✓ Sample JSON format valid"
else
    echo "✗ Sample JSON format invalid"
fi

# Cleanup
echo ""
echo "Cleanup..."
cd /
rm -rf "$TESTDIR"
rm -f /tmp/pebs_tracer.fifo /tmp/tracer_output.txt

echo ""
echo "========================================"
echo "Test suite completed!"
echo "========================================"
echo ""
echo "Next steps:"
echo "1. Run: ./setup.sh"
echo "2. Read: README.md"
echo "3. Follow: QUICKSTART.md"
