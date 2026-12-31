@ function_provider_test: exception handlers, at 0xffff0000.
        .arch armv5te
        .syntax unified
        .arm
        .equ IO, 0x04000100
        .equ SCHED, 0x02010040          @ this thread's context, the other one's
        b       .
        b       .
        b       svc
        b       .
        b       .
        b       .
        b       irq
        b       .
svc:    stmfd   sp!, {r11, r12, lr}
        mrs     r11, spsr
        stmfd   sp!, {r11}
        msr     cpsr_c, #0x1f
        ldr     r12, =IO
        ldr     r11, [r12]
        str     r11, [r12, #4]
        mov     r11, #1
        str     r11, [r12, #8]
        msr     cpsr_c, #0x93
        ldmfd   sp!, {r11}
        msr     spsr_cxsf, r11
        ldmfd   sp!, {r11, r12, lr}
        movs    pc, lr
irq:    stmfd   sp!, {r0-r3, r12, lr}
        ldr     r0, =IO
        ldr     r1, [r0, #0xc]
        str     r1, [r0, #0xc]
        str     lr, [r0, #4]
        tst     r1, #2
        bne     switch
        tst     r1, #4
        beq     1f
        mrs     r2, spsr
        stmfd   sp!, {r2}
        msr     cpsr_c, #0x1f
        stmfd   sp!, {r0, lr}
        mov     r1, #1
        str     r1, [r0, #8]            @ nested
        ldr     r1, [r0]
        str     r1, [r0, #4]
        ldmfd   sp!, {r0, lr}
        msr     cpsr_c, #0x92
        ldmfd   sp!, {r2}
        msr     spsr_cxsf, r2
1:      ldmfd   sp!, {r0-r3, r12, lr}
        subs    pc, lr, #4
switch: ldmfd   sp!, {r0-r3, r12, lr}
        str     r0, [sp, #-4]!
        ldr     r0, =SCHED
        ldr     r0, [r0]
        stmib   r0, {r1-r14}^
        nop
        ldr     r1, [sp], #4
        str     r1, [r0]
        mrs     r1, spsr
        str     r1, [r0, #60]
        str     lr, [r0, #64]
        ldr     r1, =SCHED
        ldr     r2, [r1, #4]
        str     r0, [r1, #4]
        str     r2, [r1]
        mov     r0, r2
        ldr     r1, [r0, #60]
        msr     spsr_cxsf, r1
        ldr     lr, [r0, #64]
        ldmia   r0, {r0-r14}^
        nop
        subs    pc, lr, #4
        .ltorg
