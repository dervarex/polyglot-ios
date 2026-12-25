/* Loops for lxl-probe: does a register keep its value across preemption and system calls? */
#ifdef __APPLE__
#define SYM(x) _##x
#define SYSCALL mov x16, #20 ; svc #0x80     /* getpid */
#else
#define SYM(x) x
#define SYSCALL mov x8, #172 ; svc #0        /* getpid */
#endif
    .text
    .p2align 4
/* uint64_t probe_x18_loop(uint64_t iters, uint64_t magic, uint64_t with_syscall): times x18 changed */
    .globl SYM(probe_x18_loop)
SYM(probe_x18_loop):
    stp     x18, x19, [sp, #-48]!
    stp     x20, x21, [sp, #16]
    str     x22, [sp, #32]
    mov     x19, x0
    mov     x20, x1
    mov     x21, x2
    mov     x22, #0
    mov     x18, x20
1:  mov     x9, #1000
2:  subs    x9, x9, #1
    b.ne    2b
    cbz     x21, 3f
    SYSCALL
3:  cmp     x18, x20
    b.eq    4f
    add     x22, x22, #1
    mov     x18, x20
4:  subs    x19, x19, #1
    b.ne    1b
    mov     x0, x22
    ldr     x22, [sp, #32]
    ldp     x20, x21, [sp, #16]
    ldp     x18, x19, [sp], #48
    ret

/* uint64_t probe_tpidr_loop(uint64_t iters, uint64_t magic, uint64_t with_syscall): times TPIDR_EL0 changed */
    .p2align 4
    .globl SYM(probe_tpidr_loop)
SYM(probe_tpidr_loop):
    stp     x19, x20, [sp, #-48]!
    stp     x21, x22, [sp, #16]
    mrs     x9, tpidr_el0
    str     x9, [sp, #32]
    mov     x19, x0
    mov     x20, x1
    mov     x21, x2
    mov     x22, #0
    msr     tpidr_el0, x20
1:  mov     x9, #1000
2:  subs    x9, x9, #1
    b.ne    2b
    cbz     x21, 3f
    SYSCALL
3:  mrs     x10, tpidr_el0
    cmp     x10, x20
    b.eq    4f
    add     x22, x22, #1
    msr     tpidr_el0, x20
4:  subs    x19, x19, #1
    b.ne    1b
    ldr     x9, [sp, #32]
    msr     tpidr_el0, x9
    mov     x0, x22
    ldp     x21, x22, [sp, #16]
    ldp     x19, x20, [sp], #48
    ret

    .p2align 4
    .globl SYM(probe_get_tpidr)
SYM(probe_get_tpidr):
    mrs     x0, tpidr_el0
    ret
    .globl SYM(probe_set_tpidr)
SYM(probe_set_tpidr):
    msr     tpidr_el0, x0
    ret
    .globl SYM(probe_get_x18)
SYM(probe_get_x18):
    mov     x0, x18
    ret
    .globl SYM(probe_set_x18)
SYM(probe_set_x18):
    mov     x18, x0
    ret
