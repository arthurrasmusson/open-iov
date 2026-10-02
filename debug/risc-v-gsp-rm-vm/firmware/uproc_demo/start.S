/* risc-v-gsp-rm-debugger uproc demo firmware - reset/entry. */
    .section .text.start, "ax", @progbits
    .global _start
    .type _start, @function
_start:
    la      sp, _stack_top
    call    main
1:  wfi
    j       1b
    .size _start, . - _start
