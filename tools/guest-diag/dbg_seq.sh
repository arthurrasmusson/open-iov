#!/bin/bash
/tmp/ptio /tmp/cdt > /dev/null 2>/tmp/tr.log
n=$(grep -n 'req=0x25' /tmp/tr.log | head -1 | cut -d: -f1)
echo "marker line: $n"
sed -n "$((n-28)),$((n+2))p" /tmp/tr.log
