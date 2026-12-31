@ function_provider_test: two overlays, at 0x02031000. Assembled with
@ --defsym LONG=1 for the first and LONG=0 for the second.
        .arch armv5te
        .syntax unified
        .arm
first:
        .if LONG
        ldr     r1, [r4]                @ the time
        add     r7, r7, r1
        str     r7, [r4, #0x24]
        bx      lr
        .else
        mov     r2, #3
1:      add     r7, r7, r2, lsl #3
        subs    r2, r2, #1
        bne     1b
        bx      lr
        .endif

        .org    0x40                    @ only the constant is another
constant:
        ldr     r1, 1f
        add     r7, r7, r1
        str     r7, [r4, #4]
        bx      lr
1:      .word   LONG * 0x1110 + 0x222

        .org    0x80                    @ the same bytes
both:   ldr     r1, [r4]
        eor     r7, r7, r1, ror #7
        bx      lr

        .org    0xc0                    @ comes back into the other overlay
exchange:
        stmfd   sp!, {r6, lr}
        mov     r0, #LONG
        bl      load
        add     r7, r7, #LONG * 0x10 + 0x20
        str     r7, [r4, #4]
        ldmfd   sp!, {r6, pc}

        .if LONG
        .org    0x100
behind: add     r7, r7, #0x1000
        str     r7, [r4, #0x28]
        bx      lr
        .org    0x140
        .else
        .org    0x100
        .endif
