@ Copyright 2026 Azahar Emulator Project
@ Licensed under GPLv2 or any later version
@ Refer to the misc/licenses/gplv2.txt file included.

@ The runner's entry, its return from signal handlers and the start of its threads (runner.c)

    .syntax unified
    .arm
    .text

    .global _start
    .type _start, %function
_start:
    @ The kernel's stack, aligned to eight for the C code
    bic sp, sp, #7
    bl nce_main
    mov r0, #0
    ldr r7, =248            @ exit_group
    svc #0
    b .

    .global nce_restorer
    .type nce_restorer, %function
nce_restorer:
    mov r7, #173            @ rt_sigreturn
    svc #0

    @ long nce_clone(u32 flags, void* stack): a thread that calls nce_thread_start with the
    @ word at the top of its stack, and ends when that returns
    .global nce_clone
    .type nce_clone, %function
nce_clone:
    push {r4, r7}
    mov r2, #0
    mov r3, #0
    mov r4, #0
    mov r7, #120            @ clone
    svc #0
    cmp r0, #0
    beq 1f
    pop {r4, r7}
    bx lr
1:
    ldr r0, [sp]
    bl nce_thread_start
    mov r0, #0
    mov r7, #1              @ exit (this thread)
    svc #0
    b .

    @ A supervisor call through a stub (runner.c, patch_site). The stub has put the program's r0
    @ below its stack pointer and its r1, r2, r3, r12 and lr into nce_fast_save, whose address is
    @ in r0; r1 holds the address of the stub's two words, where the call returns to and its
    @ number, and behind them the stub's tail, which returns into the program. Every other
    @ register is the program's.
    @
    @ First, on the thread's own stack and with nothing more saved than the flags, the calls the
    @ runner answers itself (nce_svc_fast, which uses no floating-point register): if it did, the
    @ answer is in the slot of r0 and in nce_fast_save, and the stub's tail goes back.
    @
    @ Otherwise the registers go into the running core's block, the call is handed over
    @ (nce_svc_from_stub), and what that returns is loaded: the floating-point registers and
    @ status, the thread register, the flags, and last r0-r12 and pc (Thumb by its lowest bit)
    @ from nce_resume, sp and lr before them.
    .equ NCE_REGS, 0
    .equ NCE_CPSR, 64
    .equ NCE_FPSCR, 68
    .equ NCE_TPIDR_URW, 76
    .equ NCE_VFP, 80
    @ nce_fast_save: r1, r2, r3, r12, lr, then
    .equ SAVE_LR, 16
    .equ SAVE_FLAGS, 20
    .equ SAVE_SP, 24
    .equ SAVE_WORDS, 28

    .fpu neon
    .global nce_svc_entry
    .type nce_svc_entry, %function
nce_svc_entry:
    mrs r2, APSR
    str r2, [r0, #SAVE_FLAGS]
    str sp, [r0, #SAVE_SP]
    str r1, [r0, #SAVE_WORDS]
    ldr r3, =nce_stub_stack
    mov r12, sp
    ldr sp, [r3]
    @ (r4-r11 where the C code can read and change them: a store it makes for the program may
    @ take its address and its value from them, and write the address back)
    push {r4-r11}
    ldr r0, [r1, #4]
    mov r1, r12
    mov r2, sp
    bl nce_svc_fast
    pop {r4-r11}
    ldr r3, =nce_fast_save
    cmp r0, #0
    beq 1f
    @ Answered: everything as it was, and to the stub's tail (two words behind its words)
    ldr r2, [r3, #SAVE_FLAGS]
    msr APSR_nzcvqg, r2
    ldr sp, [r3, #SAVE_SP]
    ldr r0, [r3, #SAVE_WORDS]
    add r0, r0, #8
    ldr lr, [r3, #SAVE_LR]
    str r0, [r3, #SAVE_LR]
    ldmia r3, {r1, r2, r3, r12, pc}
1:
    ldr r1, =nce_stub_core
    ldr r1, [r1]
    add r2, r1, #(NCE_REGS + 16)
    stmia r2, {r4-r11}
    ldmia r3, {r4-r8}                   @ the program's r1, r2, r3, r12, lr
    ldr r2, [r3, #SAVE_SP]
    ldr r0, [r2]
    add r2, r2, #4
    str r0, [r1, #NCE_REGS]
    str r4, [r1, #(NCE_REGS + 4)]
    str r5, [r1, #(NCE_REGS + 8)]
    str r6, [r1, #(NCE_REGS + 12)]
    str r7, [r1, #(NCE_REGS + 48)]
    str r2, [r1, #(NCE_REGS + 52)]
    str r8, [r1, #(NCE_REGS + 56)]
    ldr r0, [r3, #SAVE_WORDS]
    ldr r2, [r0]
    str r2, [r1, #(NCE_REGS + 60)]
    ldr r4, [r0, #4]
    ldr r2, [r3, #SAVE_FLAGS]
    str r2, [r1, #NCE_CPSR]
    vmrs r2, fpscr
    str r2, [r1, #NCE_FPSCR]
    mrc p15, 0, r2, c13, c0, 2
    str r2, [r1, #NCE_TPIDR_URW]
    add r2, r1, #NCE_VFP
    vstmia r2!, {d0-d15}
    vstmia r2, {d16-d31}
    mov r0, r4
    bl nce_svc_from_stub
    add r2, r0, #NCE_VFP
    vldmia r2!, {d0-d15}
    vldmia r2, {d16-d31}
    ldr r2, [r0, #NCE_FPSCR]
    vmsr fpscr, r2
    ldr r2, [r0, #NCE_TPIDR_URW]
    mcr p15, 0, r2, c13, c0, 2
    ldr r2, [r0, #NCE_CPSR]
    msr APSR_nzcvqg, r2
    clrex
    ldr r0, =nce_resume
    ldr sp, [r0, #60]
    ldr lr, [r0, #56]
    ldm r0, {r0-r12, pc}
    .ltorg

    @ void nce_vfp_read(u64* out): the 32 double registers as they are
    .global nce_vfp_read
    .type nce_vfp_read, %function
nce_vfp_read:
    vstmia r0!, {d0-d15}
    vstmia r0, {d16-d31}
    bx lr

    @ void nce_vfp_write(const u64* in): the 32 double registers from there
    .global nce_vfp_write
    .type nce_vfp_write, %function
nce_vfp_write:
    vldmia r0!, {d0-d15}
    vldmia r0, {d16-d31}
    bx lr

    @ u32 nce_try_copy(void* to, const void* from, u32 bytes): copies, a word at a time while
    @ there is one (a word the program stores is stored as one), and returns 1. A fault between
    @ the two labels (the page was taken away meanwhile) ends it with 0: the handler of the fault
    @ puts the program counter at nce_try_copy_failed.
    .global nce_try_copy
    .global nce_try_copy_end
    .global nce_try_copy_failed
    .type nce_try_copy, %function
nce_try_copy:
1:
    cmp r2, #4
    blo 2f
    ldr r3, [r1], #4
    str r3, [r0], #4
    sub r2, r2, #4
    b 1b
2:
    cmp r2, #2
    blo 3f
    ldrh r3, [r1], #2
    strh r3, [r0], #2
    sub r2, r2, #2
3:
    cmp r2, #0
    beq 4f
    ldrb r3, [r1]
    strb r3, [r0]
4:
    mov r0, #1
    bx lr
nce_try_copy_end:
nce_try_copy_failed:
    mov r0, #0
    bx lr

    .section .note.GNU-stack, "", %progbits
