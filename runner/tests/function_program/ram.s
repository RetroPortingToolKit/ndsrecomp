@ function_provider_test: the guest program, at 0x02004000. Devices at 0x04000100:
@ +0 time (read), +4 log, +8 raise IRQ bits, +c IRQ bits (read, write 1 to clear),
@ +10 DMA of n cycles, +14 halt, +18 IRQ in n cycles, +1c done, +20.. plain.
        .arch armv5te
        .syntax unified
        .equ IO, 0x04000100
        .equ DATA, 0x02010000
        .equ FEATURES, 0x02010080
        .arm
start:  msr     cpsr_c, #0x1f           @ from Supervisor mode, with IRQs masked
        ldr     sp, =0x02020000
thread_a:
        ldr     r4, =IO
        mov     r5, #256
a_loop: bl      arm_io
        blx     thumb_io
        swi     0x60000
        ldr     r0, =table
        and     r1, r5, #3
        ldr     r0, [r0, r1, lsl #2]
        blx     r0                      @ by address
        ldr     r0, =0x0200a001
        blx     r0                      @ code that nobody knows; calls leaf_c
        bl      patch
        mov     r0, #12
        bl      recurse
        tst     r5, #31
        ldreq   r0, =300
        bleq    recurse                 @ deeper than host frames may nest
        bl      yield
        ldr     r0, [r4]
        str     r0, [r4, #4]
        subs    r5, r5, #1
        bne     a_loop
        str     r5, [r4, #0x1c]
a_end:  b       a_end
        .ltorg

@ Accesses in the middle of blocks, each of which may ask for attention.
arm_io: stmfd   sp!, {r5-r8, lr}
        ldr     r8, =FEATURES
        ldr     r8, [r8]
        mov     r6, #1
        add     r7, r7, r5, lsl #3
        str     r6, [r4, #8]            @ IRQ here
        add     r7, r7, #1
        str     r7, [r4, #4]
        ldr     r0, [r4]
        eors    r1, r0, r7, ror #5
        strmi   r1, [r4, #4]
        ldmia   r4, {r0, r1}
        add     r2, r4, #0x20
        stmia   r2!, {r0, r1, r7}
        ldmia   r2, {r0-r3}
        mrs     ip, cpsr
        orr     r1, ip, #0x80
        msr     cpsr_c, r1
        str     r6, [r4, #8]            @ masked here
        ldr     r0, [r4]
        msr     cpsr_c, ip              @ and taken here
        smlabb  r7, r0, r7, r5
        clz     r0, r7
        qadd    r0, r0, r7
        tst     r5, #3
        moveq   r1, #5
        streq   r1, [r4, #8]            @ a handler that lets others in
        tst     r5, #7
        moveq   r1, #2
        streq   r1, [r4, #8]            @ a handler that switches threads
        add     r7, r7, r0
        ldr     r3, =DATA + 0x100
        swp     r0, r7, [r3]
        ldrd    r0, [r3]
        strd    r0, [r3, #8]
        tst     r8, #1                  @ what depends on when a slice ends
        beq     1f
        ldr     r1, =300
        tst     r5, #1
        strne   r1, [r4, #0x10]         @ DMA holds the bus
        add     r7, r7, r5
        ands    r1, r7, #0xff
        str     r1, [r4, #0x18]         @ IRQ some time later
        tst     r5, #6
        streq   r1, [r4, #0x18]
        streq   r6, [r4, #0x14]         @ halt
        mov     r1, #0
        tst     r5, #6
        mcrne   p15, 0, r1, c7, c10, 4
1:      ldr     r0, [r4]
        str     r0, [r4, #4]
        ldmfd   sp!, {r5-r8, pc}

leaf_a: ldr     r1, [r4]
        add     r7, r7, r1, lsl #1
        str     r7, [r4, #0x24]
        bx      lr
leaf_b: mov     r2, #5
1:      ldrb    r1, [r4, #0x20]
        add     r7, r7, r1
        subs    r2, r2, #1
        bne     1b
        bx      lr
recurse:
        cmp     r0, #0
        bxeq    lr
        stmfd   sp!, {r0, lr}
        sub     r0, r0, #1
        bl      recurse
        ldmfd   sp!, {r0, lr}
        add     r7, r7, r0
        bx      lr

@ Threads change by a plain load of the program counter, without an exception.
yield:  stmfd   sp!, {r4-r11, lr}
        ldr     r0, =DATA
        ldr     r1, [r0]
        str     sp, [r0]
        mov     sp, r1
        ldmfd   sp!, {r4-r11, pc}
thread_b:
        ldr     r4, =IO
        add     r5, r5, #1
b_loop: ldr     r0, [r4]
        add     r5, r5, r0
        str     r5, [r4, #0x28]
        bl      leaf_a
        bl      yield
        b       b_loop
@ Runs from a thread switch in an IRQ to the next one.
thread_c:
        ldr     r4, =IO
        ldr     r3, =DATA + 0x200
c_loop: mov     r2, #40
1:      ldr     r0, [r3]
        add     r0, r0, r2, ror #7
        str     r0, [r3], #4
        subs    r2, r2, #1
        bne     1b
        sub     r3, r3, #160
        bl      leaf_b
        mov     r1, #2
        str     r1, [r4, #8]
        b       c_loop

@ victim is changed every second time, and then changed back.
patch:  stmfd   sp!, {lr}
        ldr     r0, =victim
        ldr     r1, =0xe2877001         @ add r7, r7, #1
        tst     r5, #1
        orrne   r1, r1, #2              @ add r7, r7, #3
        str     r1, [r0]
        bl      victim
        str     r7, [r4, #4]
        ldmfd   sp!, {pc}
        .ltorg
table:  .word   leaf_a, leaf_b, leaf_c + 1, leaf_a

        .balign 4096
victim: add     r7, r7, #1
        str     r7, [r4, #0x2c]
        bx      lr

        .thumb
        .thumb_func
thumb_io:
        push    {r4-r7, lr}
        movs    r6, #1
        movs    r0, #0
        str     r6, [r4, #8]            @ IRQ here
        adds    r0, r0, #7
        str     r0, [r4, #4]
        ldr     r1, [r4]
        muls    r1, r0
        strh    r1, [r4, #0x20]
        ldrh    r2, [r4, #0x20]
        ldmia   r4!, {r0, r1}
        subs    r4, #8
        bl      leaf_c
        lsrs    r7, r7, #1
        bcc     1f
        str     r6, [r4, #8]
1:      movs    r2, #6
2:      ldr     r0, [r4]
        eors    r7, r0
        subs    r2, #1
        bne     2b
        str     r7, [r4, #4]
        pop     {r4-r7, pc}
        .thumb_func
leaf_c: ldr     r1, [r4]
        adds    r7, r7, r1
        str     r7, [r4, #4]
        bx      lr
