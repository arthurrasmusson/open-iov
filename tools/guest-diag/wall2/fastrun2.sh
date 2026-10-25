#!/bin/bash
cd /tmp
sudo dmesg -C
( sudo bash /tmp/slotfill2.sh > /dev/null 2>&1 & )
sleep 0.5
sudo timeout 45 /tmp/vk_frame 1 64 64 5 /tmp 0 > /tmp/vk78.out 2>&1
echo "=== client ==="
cat /tmp/vk78.out
echo "=== repeated controls (top) ==="
sudo dmesg -T | grep -oE "GSP_RM_CONTROL cmd=0x[0-9a-f]+" | sort | uniq -c | sort -rn | head -12
echo "=== last controls ==="
sudo dmesg -T | grep "GSP_RM_CONTROL cmd" | tail -8
