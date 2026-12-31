@ At 0x0200a000, in no program.
        .arch armv5te
        .syntax unified
        .thumb
        push    {lr}
        ldr     r1, [r4]
        adds    r7, r7, r1
        ldr     r1, =leaf_c + 1
        blx     r1
        str     r7, [r4, #4]
        pop     {pc}
        .ltorg
