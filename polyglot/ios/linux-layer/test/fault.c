/* Faults a program handles itself, as the JVM does (implicit null checks, safepoint polls, stack banging): a
 * SIGSEGV handler gets the fault address, code and registers in its ucontext, changes pc (or the memory) and
 * returns; the program goes on with every register as the handler left it, x16/x17/x30 and SIMD too. Also in
 * generated code (JIT memory). Then a fault without a handler still ends the child with SIGSEGV.
 * Prints "fault: ok". */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static int bad;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); bad = 1; } } while (0)
static volatile uint64_t seen_addr, seen_pc;
static volatile int seen_code, mode, calls;
static uint8_t *volatile guard;   /* (volatile: stored before the faulting store, the handler reads it) */

static void on_segv(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    (void)sig;
    calls++;
    seen_addr = (uint64_t)(uintptr_t)si->si_addr;
    seen_code = si->si_code;
    seen_pc = uc->uc_mcontext.pc;
    if (mode == 0) {                 /* skip the faulting load, mark x0 */
        uc->uc_mcontext.pc += 4;
        uc->uc_mcontext.regs[0] = 0x5555;
    } else if (mode == 1) {          /* make the page usable and run the instruction again */
        mprotect(guard, 4096, PROT_READ | PROT_WRITE);
    }
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);

    /* 1: a load from address 16 in plain code; registers around it must survive */
    uint64_t r0, r16, r17, r30, r9;
    double dv;
    __asm__ volatile(
        "mov x16, #0x1616\n\tmov x17, #0x1717\n\tmov x9, #0x0909\n\tfmov d8, #1.5\n\t"
        "mov x1, #16\n\tmov x0, #1\n\tmov x2, x30\n\tmov x30, #0x3030\n\t"
        "ldr x0, [x1]\n\t"
        "mov %0, x0\n\tmov %1, x16\n\tmov %2, x17\n\tmov %3, x30\n\tmov %4, x9\n\tfmov %d5, d8\n\tmov x30, x2"
        : "=r"(r0), "=r"(r16), "=r"(r17), "=r"(r30), "=r"(r9), "=w"(dv) : : "x0", "x1", "x2", "x9", "x16", "x17", "x30", "v8", "memory");
    CHECK(calls == 1, "the handler ran once");
    CHECK(seen_addr == 16 && seen_code == SEGV_MAPERR, "si_addr and si_code (MAPERR)");
    CHECK(r0 == 0x5555, "the handler's x0 and pc took effect");
    CHECK(r16 == 0x1616 && r17 == 0x1717 && r30 == 0x3030 && r9 == 0x0909 && dv == 1.5, "x16, x17, x30, x9 and d8 kept");

    /* 2: a guard page: the handler unprotects it, the store runs again and lands */
    guard = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mode = 1;
    calls = 0;
    ((volatile uint8_t *)guard)[100] = 7;
    CHECK(calls == 1 && guard[100] == 7, "store into a PROT_NONE page after the handler unprotected it");
    CHECK(seen_addr == (uint64_t)(uintptr_t)guard + 100 && seen_code == SEGV_ACCERR, "si_addr and si_code (ACCERR)");

    /* 3: the same in generated code: ldr x0, [x1]; ret */
    uint32_t *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    code[0] = 0xF9400020u;   /* ldr x0, [x1] */
    code[1] = 0xD65F03C0u;   /* ret */
    __builtin___clear_cache((char *)code, (char *)(code + 2));
    mode = 0;
    calls = 0;
    uint64_t (*f)(uint64_t, uint64_t) = (uint64_t (*)(uint64_t, uint64_t))(uintptr_t)code;
    uint64_t r = f(1, 8);
    CHECK(calls == 1 && r == 0x5555 && seen_pc == (uint64_t)(uintptr_t)code, "fault in generated code: handler saw its pc");

    /* 4: no handler: the child ends with SIGSEGV */
    pid_t c = fork();
    if (c == 0) {
        signal(SIGSEGV, SIG_DFL);
        *(volatile int *)8 = 1;
        _exit(0);
    }
    int st = 0;
    waitpid(c, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, "without a handler the program ends with SIGSEGV");

    if (!bad) printf("fault: ok\n");
    return bad;
}
