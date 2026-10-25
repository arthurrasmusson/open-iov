#!/bin/bash
cd /tmp
sudo dmesg -C
( sudo bash /tmp/slotfill2.sh > /tmp/slotfill2.log 2>&1 & )
sleep 0.5
sudo timeout 60 strace -f -T -tt -e trace=ioctl -o /tmp/vk_strace3.out /tmp/vk_frame 1 64 64 5 /tmp 0 > /tmp/vk77.out 2>&1
echo "=== client ==="
cat /tmp/vk77.out
echo "=== last ioctls ==="
tail -12 /tmp/vk_strace3.out
