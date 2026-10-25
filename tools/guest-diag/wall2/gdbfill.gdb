set pagination off
set confirm off
break *POLLADDR
commands 1
silent
set $e = *(unsigned long*)($rdi+0x1428)
if *(unsigned short*)($e+0x2e) == 0xffff
  set {unsigned short}($e+0x2e) = 0
  printf "FILLED slot at %p+0x2e -> 0\n", $e
end
continue
end
continue
