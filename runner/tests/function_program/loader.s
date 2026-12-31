@ function_provider_test: loads two overlays by turns to the same place and calls
@ what is there. At 0x02030000; the images are at 0x02038000 and 0x02039000.
        .arch armv5te
        .syntax unified
        .equ IO, 0x04000100
        .equ PLACE, 0x02031000
        .equ IMAGES, 0x02038000
        .arm
        .global load
overlays:
        msr     cpsr_c, #0x1f
        ldr     sp, =0x02020000
        ldr     r4, =IO
        mov     r5, #64
        mov     r7, #0
        mov     r0, #0
        bl      load
1:      bl      PLACE                   @ first, by name
        ldr     r0, =PLACE
        blx     r0                      @ and by address
        bl      PLACE + 0x40            @ other constant
        bl      PLACE + 0x80            @ the same in both
        ldr     r0, =PLACE + 0x100
        blx     r0                      @ only the longer one has it; it stays behind the other
        str     r7, [r4, #4]
        tst     r5, #3
        blne    PLACE + 0xc0            @ exchanges the overlay that it is in
        str     r7, [r4, #4]
        subs    r5, r5, #1
        bne     1b
        str     r5, [r4, #0x1c]
        b       .

@ Load overlay r0: 0x140 or 0x100 bytes. The other way is a device that writes memory.
load:   ldr     r1, =IMAGES
        add     r1, r1, r0, lsl #12
        ldr     r2, =PLACE
        mov     r3, #0x140
        sub     r3, r3, r0, lsl #6
        ldr     r12, [r4, #0x34]
        cmp     r12, #0
        strne   r0, [r4, #0x30]
        bxne    lr
1:      ldr     r12, [r1], #4
        str     r12, [r2], #4
        subs    r3, r3, #4
        bne     1b
        bx      lr
        .ltorg
