#!/bin/bash

# Usage: ./measure_rx_bw.sh <iface> <duration_in_seconds>
# Example: ./measure_rx_bw.sh enp175s0f0np0 10

IFACE="$1"
DURATION="$2"

if [ -z "$IFACE" ]; then
    echo "Error: interface name is required."
    echo "Usage: $0 <iface> <duration_in_seconds>"
    exit 1
fi

if [ -z "$DURATION" ]; then
    DURATION=10
fi

echo "Interface: $IFACE"
echo "Duration:  ${DURATION} s"
echo

RX0=$(cat /sys/class/net/$IFACE/statistics/rx_bytes)
T0=$(date +%s.%N)

sleep "$DURATION"

RX1=$(cat /sys/class/net/$IFACE/statistics/rx_bytes)
T1=$(date +%s.%N)

BYTES_DIFF=$((RX1 - RX0))

BW_Gbps=$(python - <<EOF
t0 = float("$T0")
t1 = float("$T1")
dt = t1 - t0
bytes_diff = $BYTES_DIFF
if dt <= 0:
    print("0.0")
else:
    gbps = bytes_diff * 8.0 / dt / 1e9
    print("%.3f" % gbps)
EOF
)

DUR=$(python - <<EOF
t0 = float("$T0")
t1 = float("$T1")
dt = t1 - t0
print("%.3f" % dt)
EOF
)

echo "RX bytes diff: $BYTES_DIFF bytes"
echo "Actual duration: ${DUR} s"
echo "Average RX bandwidth: ${BW_Gbps} Gbps"

