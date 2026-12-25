/* System-call entry and program start. Assembled for Mach-O (macOS/iOS) and ELF (Linux test build). */
#ifdef __APPLE__
#define SYM(x) _##x
#else
#define SYM(x) x
#endif

    .text
    .p2align 4
    .globl SYM(lxl_svc_entry)
/* Called by a stub with BLR x16; the stub pushed the program's x16 and x30 and restores them afterwards.
 * Every other register (general, flags, FP/SIMD, FPSR/FPCR) is kept, as the Linux kernel does; x0 gets
 * the result. The registers are saved on the program's stack (no red zone on arm64, so below sp is free);
 * lxl_syscall then runs on this thread's own host stack (lxl_host_stack(), 0: stay), so that a thread
 * parked in a system call never touches program memory, which may be gone once the program has ended. */
SYM(lxl_svc_entry):
    sub     sp, sp, #800
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    mrs     x9, nzcv
    str     x9, [sp, #248]
    mrs     x9, fpsr
    mrs     x10, fpcr
    stp     x9, x10, [sp, #256]
    add     x9, sp, #288
    stp     q0, q1, [x9, #0]
    stp     q2, q3, [x9, #32]
    stp     q4, q5, [x9, #64]
    stp     q6, q7, [x9, #96]
    stp     q8, q9, [x9, #128]
    stp     q10, q11, [x9, #160]
    stp     q12, q13, [x9, #192]
    stp     q14, q15, [x9, #224]
    stp     q16, q17, [x9, #256]
    stp     q18, q19, [x9, #288]
    stp     q20, q21, [x9, #320]
    stp     q22, q23, [x9, #352]
    stp     q24, q25, [x9, #384]
    stp     q26, q27, [x9, #416]
    stp     q28, q29, [x9, #448]
    stp     q30, q31, [x9, #480]
    mov     x19, sp               /* the frame; x19 is callee-saved (its program value is in the frame) */
    bl      SYM(lxl_host_stack)
    cbz     x0, 1f
    mov     sp, x0
1:  mov     x0, x19
    bl      SYM(lxl_syscall)
    mov     sp, x19
    add     x9, sp, #288
    ldp     q0, q1, [x9, #0]
    ldp     q2, q3, [x9, #32]
    ldp     q4, q5, [x9, #64]
    ldp     q6, q7, [x9, #96]
    ldp     q8, q9, [x9, #128]
    ldp     q10, q11, [x9, #160]
    ldp     q12, q13, [x9, #192]
    ldp     q14, q15, [x9, #224]
    ldp     q16, q17, [x9, #256]
    ldp     q18, q19, [x9, #288]
    ldp     q20, q21, [x9, #320]
    ldp     q22, q23, [x9, #352]
    ldp     q24, q25, [x9, #384]
    ldp     q26, q27, [x9, #416]
    ldp     q28, q29, [x9, #448]
    ldp     q30, q31, [x9, #480]
    ldp     x9, x10, [sp, #256]
    msr     fpsr, x9
    msr     fpcr, x10
    ldr     x9, [sp, #248]
    msr     nzcv, x9
    ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    add     sp, sp, #800
    ret

    .p2align 4
    .globl SYM(lxl_resume)
/* lxl_resume(regs, sp, pc): continue a program thread with these registers at pc. x16 is used for the jump:
 * callers resume at a stub's "ldp x16, x30, [sp], #16" (with that pair at sp), or where x16 is free (a handler). */
SYM(lxl_resume):
    mov     x17, x0
    mov     sp, x1
    str     x2, [x17, #280]
    add     x9, x17, #288
    ldp     q0, q1, [x9, #0]
    ldp     q2, q3, [x9, #32]
    ldp     q4, q5, [x9, #64]
    ldp     q6, q7, [x9, #96]
    ldp     q8, q9, [x9, #128]
    ldp     q10, q11, [x9, #160]
    ldp     q12, q13, [x9, #192]
    ldp     q14, q15, [x9, #224]
    ldp     q16, q17, [x9, #256]
    ldp     q18, q19, [x9, #288]
    ldp     q20, q21, [x9, #320]
    ldp     q22, q23, [x9, #352]
    ldp     q24, q25, [x9, #384]
    ldp     q26, q27, [x9, #416]
    ldp     q28, q29, [x9, #448]
    ldp     q30, q31, [x9, #480]
    ldp     x9, x10, [x17, #256]
    msr     fpsr, x9
    msr     fpcr, x10
    ldr     x9, [x17, #248]
    msr     nzcv, x9
    ldp     x0, x1, [x17, #0]
    ldp     x2, x3, [x17, #16]
    ldp     x4, x5, [x17, #32]
    ldp     x6, x7, [x17, #48]
    ldp     x8, x9, [x17, #64]
    ldp     x10, x11, [x17, #80]
    ldp     x12, x13, [x17, #96]
    ldp     x14, x15, [x17, #112]
    ldr     x16, [x17, #280]
    ldp     x18, x19, [x17, #144]
    ldp     x20, x21, [x17, #160]
    ldp     x22, x23, [x17, #176]
    ldp     x24, x25, [x17, #192]
    ldp     x26, x27, [x17, #208]
    ldp     x28, x29, [x17, #224]
    ldr     x30, [x17, #240]
    ldr     x17, [x17, #136]
    br      x16

    .p2align 4
    .globl SYM(lxl_resume_exact)
    .globl SYM(lxl_resume_trap)
/* lxl_resume_exact(regs, sp, pc): like lxl_resume, but with every register as in regs, x16 and x17 too (after a
 * fault handler: the JVM's safepoint code expects them all). The FP/SIMD registers are loaded here; then a trap,
 * whose handler (main.c, mach.c: lxl_fault_hook) sets the general registers, sp and pc all at once. */
SYM(lxl_resume_exact):
    add     x9, x0, #288
    ldp     q0, q1, [x9, #0]
    ldp     q2, q3, [x9, #32]
    ldp     q4, q5, [x9, #64]
    ldp     q6, q7, [x9, #96]
    ldp     q8, q9, [x9, #128]
    ldp     q10, q11, [x9, #160]
    ldp     q12, q13, [x9, #192]
    ldp     q14, q15, [x9, #224]
    ldp     q16, q17, [x9, #256]
    ldp     q18, q19, [x9, #288]
    ldp     q20, q21, [x9, #320]
    ldp     q22, q23, [x9, #352]
    ldp     q24, q25, [x9, #384]
    ldp     q26, q27, [x9, #416]
    ldp     q28, q29, [x9, #448]
    ldp     q30, q31, [x9, #480]
    ldp     x9, x10, [x0, #256]
    msr     fpsr, x9
    msr     fpcr, x10
SYM(lxl_resume_trap):
    udf     #0x6c78

    .p2align 4
    .globl SYM(lxl_jit_xlate)
/* For lxl's store stubs (code.c, code_patch_store): x16 = an address the program stores to, x17 = the address of
 * jit.c's table pointer. If the address is JIT memory, x16 becomes the same byte in its writable alias. Table:
 * count, then {lo, size, distance to the alias} per region. Changes only x16, x17 and the flags (the stub keeps
 * them). An address missing from a table that is out of date stores to the read+exec view and faults: jit_fault
 * then does it, so being out of date is never wrong. */
SYM(lxl_jit_xlate):
    stp     x12, x13, [sp, #-32]!
    stp     x14, x15, [sp, #16]
    ldr     x17, [x17]
    ldr     x12, [x17], #8
1:  cbz     x12, 3f
    ldp     x13, x14, [x17]
    sub     x15, x16, x13
    cmp     x15, x14
    b.lo    2f
    add     x17, x17, #24
    sub     x12, x12, #1
    b       1b
2:  ldr     x13, [x17, #16]
    add     x16, x16, x13
3:  ldp     x14, x15, [sp, #16]
    ldp     x12, x13, [sp], #32
    ret

    .p2align 4
    .globl SYM(lxl_fault_entry)
/* A program thread's fault, sent here on its host stack (main.c, mach.c) with x0 = the fault record (its general
 * registers) just above sp. Its FP/SIMD registers are still the program's: saved here, then sys_fault(f, regs). */
SYM(lxl_fault_entry):
    sub     sp, sp, #800
    mrs     x9, fpsr
    mrs     x10, fpcr
    stp     x9, x10, [sp, #256]
    add     x9, sp, #288
    stp     q0, q1, [x9, #0]
    stp     q2, q3, [x9, #32]
    stp     q4, q5, [x9, #64]
    stp     q6, q7, [x9, #96]
    stp     q8, q9, [x9, #128]
    stp     q10, q11, [x9, #160]
    stp     q12, q13, [x9, #192]
    stp     q14, q15, [x9, #224]
    stp     q16, q17, [x9, #256]
    stp     q18, q19, [x9, #288]
    stp     q20, q21, [x9, #320]
    stp     q22, q23, [x9, #352]
    stp     q24, q25, [x9, #384]
    stp     q26, q27, [x9, #416]
    stp     q28, q29, [x9, #448]
    stp     q30, q31, [x9, #480]
    mov     x1, sp
    mov     x29, #0
    mov     x30, #0
    bl      SYM(sys_fault)
    brk     #0                    /* (sys_fault does not come back) */

    .p2align 4
    .globl SYM(lxl_sigtramp)
/* Where a signal handler returns to (its x30): rt_sigreturn, entered like a stub enters a system call. */
SYM(lxl_sigtramp):
    mov     x8, #139
    stp     x16, x30, [sp, #-16]!
    bl      SYM(lxl_svc_entry)
    brk     #0                    /* (rt_sigreturn does not come back here) */

    .p2align 4
    .globl SYM(lxl_enter)
/* lxl_enter(entry, sp): start the program like the Linux kernel does: registers zero (x0 = 0: no
 * rtld_fini), sp at argc. (Its thread pointer is lxl's slot, set to 0 before.) */
SYM(lxl_enter):
    mov     sp, x1
    mov     x16, x0
    mov     x0, #0
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    mov     x5, #0
    mov     x6, #0
    mov     x7, #0
    mov     x8, #0
    mov     x9, #0
    mov     x10, #0
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    mov     x17, #0
    mov     x18, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    mov     x26, #0
    mov     x27, #0
    mov     x28, #0
    mov     x29, #0
    mov     x30, #0
    br      x16

#ifdef __APPLE__
    .p2align 4
    .globl SYM(lxl_jit26_prepare)
/* uint64_t lxl_jit26_prepare(addr, len): ask the debugger (StikDebug's universal.js, iOS 26+ with TXM) for
 * executable memory: brk #0xf00d with command 1 in x16; it answers in x0. Without such a debugger attached
 * the brk kills the process, so callers check CS_DEBUGGED first. */
SYM(lxl_jit26_prepare):
    mov     x16, #1
    brk     #0xf00d
    ret

    .p2align 4
    .globl SYM(lxl_jit26_detach)
/* void lxl_jit26_detach(void): command 0 tells universal.js to detach (gdb-remote D); the program goes on */
SYM(lxl_jit26_detach):
    mov     x16, #0
    brk     #0xf00d
    ret
#endif
