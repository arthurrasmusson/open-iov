#!/bin/sh
cd /tmp
sudo timeout 90 strace -f -T -tt -e trace=ioctl -o /tmp/vk_strace.out /tmp/vk_frame 1 64 64 5 /tmp 0 > /tmp/vk58.out 2>&1
echo "=== client out ==="
cat /tmp/vk58.out
echo "=== ioctl tail ==="
tail -30 /tmp/vk_strace.out
