set pagination off
set confirm off
set remotetimeout 30
target remote :1234
hbreak *0x7ffff68e449d
commands
 silent
 printf "A083-HIT pc=%p rdx=%p val=%x\n", $pc, $rdx, *(unsigned int*)($rdx-4)
 if *(unsigned int*)($rdx-4) == 0xa082
   set {unsigned int}($rdx-4) = 0xa083
   shell python3 tools/guest-diag/vdisp/a083_inject.py --all
   printf "A083-INJECTED\n"
   disable 1
 end
 continue
end
continue
