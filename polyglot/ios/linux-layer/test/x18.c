/* instructions that use x18 (Apple's platform register, cleared by iOS/macOS: lxl moves the program's x18 to a
 * per-thread slot and rewrites each instruction that names it). The awkward forms are those where 18 sits in a
 * field that is not a register: `ror w18, w18, #0x12` (cargo 1.101 has it; it was left unrewritten and cargo
 * crashed), an immediate whose low bits are 18, an alias naming one register for two fields. And `br x18`: a
 * jump table inside a function must leave every other register as it was (x16 too: cargo 1.101 keeps its table
 * base there), a jump to another function lands there. And the thread pointer read into / set from x18 (rustc
 * 1.101: `mrs x18, tpidr_el0; ldr x24, [x18, x17]` for a thread-local variable).
 *   aarch64-linux-gnu-gcc -O2 -fPIE -pie -o x18 test/x18.c */
#include <stdint.h>
#include <stdio.h>

static int bad;
static void check(const char *what, uint64_t got, uint64_t want) {
    if (got != want) { printf("x18: FAIL: %s gave %llx, want %llx\n", what, (unsigned long long)got, (unsigned long long)want); bad = 1; }
}
static uint32_t ror32(uint32_t v, int n) { return v >> n | v << (32 - n); }
static uint64_t ror64(uint64_t v, int n) { return v >> n | v << (64 - n); }

#define X18(body, out, in) __asm__ volatile("mov x18, %1\n" body "\nmov %0, x18" : "=r"(out) : "r"(in) : "x18", "x9")

/* a jump table: x16 is live across the jump */
static uint64_t table(uint64_t i) {
    uint64_t r;
    __asm__ volatile("mov x16, #100\n"
                     "adr x18, 1f\n"
                     "add x18, x18, %1, lsl #3\n"
                     "br x18\n"
                     "1: add %0, x16, #1\n b 2f\n"
                     "   add %0, x16, #2\n b 2f\n"
                     "   add %0, x16, #3\n b 2f\n"
                     "2:\n" : "=&r"(r) : "r"(i) : "x16", "x18");
    return r;
}
__attribute__((noinline)) static uint64_t seven(void) { return 7; }
/* br x18 to another function (a tail call; here it returns to the label in x30) */
static uint64_t elsewhere(void) {
    uint64_t r;
    __asm__ volatile("mov x18, %1\n"
                     "adr x30, 3f\n"
                     "br x18\n"
                     "3: mov %0, x0\n" : "=r"(r) : "r"(seven) : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
                     "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x30", "memory");
    return r;
}

static __thread uint64_t tls_var = 0x7711;

int main(void) {
    uint64_t v = 0x0123456789abcdefULL, r, tp;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    X18("mrs x18, tpidr_el0", r, 0);         check("mrs x18, tpidr_el0", r, tp);
    X18("mrs x18, tpidr_el0\nmsr tpidr_el0, x18", r, 0); check("msr tpidr_el0, x18", r, tp);
    check("thread-local variable after both", tls_var, 0x7711);
    X18("ror w18, w18, #18", r, v);          check("ror w18, w18, #18", (uint32_t)r, ror32((uint32_t)v, 18));
    X18("ror x18, x18, #18", r, v);          check("ror x18, x18, #18", r, ror64(v, 18));
    X18("mov x9, #7\nextr x18, x9, x18, #18", r, v); check("extr x18, x9, x18, #18", r, v >> 18 | 7ULL << 46);
    X18("add x18, x18, #18", r, v);          check("add x18, x18, #18", r, v + 18);
    X18("add x18, x18, #0x412", r, v);       check("add x18, x18, #0x412", r, v + 0x412);
    X18("eor x18, x18, x18, ror #18", r, v); check("eor x18, x18, x18, ror #18", r, v ^ ror64(v, 18));
    X18("mov x9, #3\nmadd x18, x9, x9, x18", r, v); check("madd x18, x9, x9, x18", r, v + 9);
    X18("madd x18, x18, x18, x18", r, 5);    check("madd x18, x18, x18, x18", r, 30);
    X18("lsl w18, w18, #18", r, v);          check("lsl w18, w18, #18", (uint32_t)r, (uint32_t)((uint32_t)v << 18));
    X18("lsr x18, x18, #18", r, v);          check("lsr x18, x18, #18", r, v >> 18);
    for (uint64_t i = 0; i < 3; i++) check("br x18 (jump table, x16 live)", table(i), 101 + i);
    check("br x18 to another function", elsewhere(), 7);
    if (!bad) printf("x18: ok\n");
    return bad;
}
