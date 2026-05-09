#!/bin/bash
# Setup helper for PEBS tracer permissions

echo "PEBS Tracer Setup Helper"
echo "======================"

# Check if running as root
if [ "$EUID" != 0 ]; then
    echo "⚠ Not running as root. Some features may not work."
    echo ""
    echo "To run without sudo, you can adjust kernel perf settings:"
    echo ""
    echo "  To allow unprivileged perf_event_open:"
    echo "  echo 2 | sudo tee /proc/sys/kernel/perf_event_paranoid"
    echo ""
    echo "  Or allow any user (less secure):"
    echo "  echo -1 | sudo tee /proc/sys/kernel/perf_event_paranoid"
    echo ""
fi

# Check CPU support
echo "Checking CPU support..."
if grep -q "model name" /proc/cpuinfo; then
    CPU=$(grep "model name" /proc/cpuinfo | head -1)
    echo "✓ CPU: $CPU"
    
    # Check for Nehalem or newer (MEM_INST_RETIRED support)
    if grep -q "Nehalem\|Westmere\|Sandy\|Ivy\|Haswell\|Broadwell\|Skylake\|Kaby\|Coffee\|Comet\|Rocket\|Alder\|Raptor" /proc/cpuinfo; then
        echo "✓ CPU likely supports MEM_INST_RETIRED event"
    else
        echo "⚠ CPU may not support MEM_INST_RETIRED (requires Nehalem or newer)"
    fi
else
    echo "✗ Could not detect CPU"
fi

# Check kernel perf_event support
echo ""
echo "Checking kernel configuration..."
if [ -f /boot/config-$(uname -r) ]; then
    if grep -q "^CONFIG_PERF_EVENTS=y" /boot/config-$(uname -r); then
        echo "✓ CONFIG_PERF_EVENTS enabled"
    else
        echo "✗ CONFIG_PERF_EVENTS not enabled (may need recompile)"
    fi
else
    echo "⚠ Could not check kernel config"
fi

# Check current paranoid level
echo ""
echo "Checking perf_event_paranoid setting..."
paranoid=$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo "unknown")
echo "Current value: $paranoid"

if [ "$paranoid" = "-1" ]; then
    echo "✓ All users can use perf_event_open"
elif [ "$paranoid" = "0" ]; then
    echo "✓ Privileged users (root, or with CAP_SYS_ADMIN) can use perf_event_open"
elif [ "$paranoid" = "1" ]; then
    echo "⚠ Root or CAP_SYS_ADMIN needed for kernel tracing (userspace OK)"
elif [ "$paranoid" = "2" ]; then
    echo "⚠ Only root or CAP_SYS_ADMIN can use perf_event_open"
else
    echo "✗ Unknown paranoid value: $paranoid"
fi

echo ""
echo "Setup check complete!"
