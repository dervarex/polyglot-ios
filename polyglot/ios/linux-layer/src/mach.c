/* Faults of program threads, caught before a debugger sees them (Apple).
 *
 * A Mach exception goes to the thread's exception port first, then the task's (where a debugger listens), and
 * only if nobody handles it does it become a signal. Under StikDebug's universal.js a fault that reaches the
 * debugger stalls the app for ~134 s and the debugger leaves (iPad, lxl 6ecd848: a null write in a Linux
 * program). So every program thread gets its own exception port, served here: the crash is reported and the
 * thread goes on in sys_fault on its host stack (the program's handler, or a crash report), as without a debugger.
 * Breakpoints are not caught: lxl's own brk #0xf00d is the debugger's. */
#include "lxl.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>

#define EXC_STATE_IDENTITY_64 2407   /* mach_exception_raise_state_identity */

#pragma pack(push, 4)
struct exc_request {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t thread;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    exception_type_t exception;
    mach_msg_type_number_t code_count;
    int64_t code[2];
    int flavor;
    mach_msg_type_number_t state_count;
    natural_t state[ARM_THREAD_STATE64_COUNT];
    char trailer[512];
};
struct exc_reply {
    mach_msg_header_t head;
    NDR_record_t ndr;
    kern_return_t ret;
    int flavor;
    mach_msg_type_number_t state_count;
    natural_t state[ARM_THREAD_STATE64_COUNT];
};
#pragma pack(pop)

static mach_port_t exc_port;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { mach_port_t thread; uint64_t host_sp; uint64_t probe_lo, probe_hi; } threads[1024];
static int nthreads;
static long n_caught;

static int find(mach_port_t t) {
    for (int i = 0; i < nthreads; i++) if (threads[i].thread == t) return i;
    return -1;
}

/* the Linux signal number and si_code: an access to unmapped memory or against its protection is SIGSEGV
 * (MAPERR 1, ACCERR 2) as on Linux (the JVM's polls and guard pages rely on that), misalignment SIGBUS (7) */
static int signal_of(exception_type_t e, int64_t code0, int *code) {
    *code = 1;
    switch (e) {
    case EXC_BAD_ACCESS:
        if (code0 == KERN_INVALID_ADDRESS) return 11;
        if (code0 == 0x101) return 7;   /* EXC_ARM_DA_ALIGN: BUS_ADRALN */
        *code = 2;
        return 11;
    case EXC_BAD_INSTRUCTION: return 4;
    case EXC_ARITHMETIC: return 8;
    case EXC_BREAKPOINT: return 5;
    default: return 11;
    }
}

/* 1: handled (state changed), 0: not ours */
static int handle(struct exc_request *rq, arm_thread_state64_t *st) {
    pthread_mutex_lock(&lock);
    int i = find(rq->thread.name);
    uint64_t hsp = i >= 0 ? threads[i].host_sp : 0, plo = i >= 0 ? threads[i].probe_lo : 0, phi = i >= 0 ? threads[i].probe_hi : 0;
    pthread_mutex_unlock(&lock);
    if (i < 0) return 0;
    uint64_t pc = st->__pc;
    if (plo) {   /* a probe: the function at [plo, phi) faulted; return ~0 to its caller */
        if (pc < plo || pc >= phi) return 0;
        st->__x[0] = ~0ull;
        st->__pc = st->__lr;
        return 1;
    }
    int code;
    int sig = signal_of(rq->exception, rq->code_count > 0 ? rq->code[0] : 0, &code);
    uint64_t addr = rq->code_count > 1 ? (uint64_t)rq->code[1] : 0;
    struct lxl_fault f;
    {   /* faults lxl handles itself (jit.c: a store into JIT memory, lxl_resume_exact) */
        memset(&f, 0, sizeof f);
        f.sig = sig;
        f.code = code;
        f.addr = addr;
        for (int k = 0; k < 29; k++) f.x[k] = st->__x[k];
        f.x[29] = st->__fp;
        f.x[30] = st->__lr;
        f.sp = st->__sp;
        f.pc = pc;
        f.pstate = st->__cpsr;
        arm_neon_state64_t ns;
        mach_msg_type_number_t nc = ARM_NEON_STATE64_COUNT;
        if (thread_get_state(rq->thread.name, ARM_NEON_STATE64, (thread_state_t)&ns, &nc) == KERN_SUCCESS) f.v = (const uint8_t *)ns.__v;
        if (lxl_fault_hook(&f)) {
            for (int k = 0; k < 29; k++) st->__x[k] = f.x[k];
            st->__fp = f.x[29];
            st->__lr = f.x[30];
            st->__sp = f.sp;
            st->__pc = f.pc;
            st->__cpsr = (uint32_t)f.pstate;
            return 1;
        }
    }
    if (!hsp) return 0;
    /* on in sys_fault on the thread's host stack: the program's handler for it runs, or the program ends */
    struct lxl_fault *rec = (struct lxl_fault *)(uintptr_t)((hsp - sizeof f - 64) & ~15ull);
    *rec = f;
    rec->v = NULL;
    rec->how = "caught before the debugger";
    st->__pc = (uint64_t)(uintptr_t)&lxl_fault_entry;
    st->__sp = (uint64_t)(uintptr_t)rec;
    st->__x[0] = (uint64_t)(uintptr_t)rec;
    st->__fp = 0;
    st->__lr = 0;
    __atomic_add_fetch(&n_caught, 1, __ATOMIC_SEQ_CST);
    return 1;
}

static void *server(void *arg) {
    (void)arg;
    for (;;) {
        struct exc_request rq;
        memset(&rq, 0, sizeof rq);
        if (mach_msg(&rq.head, MACH_RCV_MSG, 0, sizeof rq, exc_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
            continue;
        struct exc_reply rp;
        memset(&rp, 0, sizeof rp);
        rp.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(rq.head.msgh_bits), 0);
        rp.head.msgh_remote_port = rq.head.msgh_remote_port;
        rp.head.msgh_local_port = MACH_PORT_NULL;
        rp.head.msgh_id = rq.head.msgh_id + 100;
        rp.head.msgh_size = sizeof rp;
        rp.ndr = NDR_record;
        rp.ret = KERN_FAILURE;   /* not ours: on to the task's port (the debugger), then a signal */
        rp.flavor = ARM_THREAD_STATE64;
        rp.state_count = ARM_THREAD_STATE64_COUNT;
        /* (code[] has code_count entries; with fewer than 2 the fields after it would move: always 2 here) */
        if (rq.head.msgh_id == EXC_STATE_IDENTITY_64 && rq.code_count == 2 && rq.flavor == ARM_THREAD_STATE64 &&
            rq.state_count >= ARM_THREAD_STATE64_COUNT) {
            arm_thread_state64_t st;
            memcpy(&st, rq.state, sizeof st);
            if (handle(&rq, &st)) {
                memcpy(rp.state, &st, sizeof st);
                rp.ret = KERN_SUCCESS;
            }
        }
        mach_port_deallocate(mach_task_self(), rq.thread.name);
        mach_port_deallocate(mach_task_self(), rq.task.name);
        mach_msg(&rp.head, MACH_SEND_MSG, rp.head.msgh_size, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    }
    return NULL;
}

static int init(void) {
    static int done = 0, ok = 0;
    pthread_mutex_lock(&lock);
    if (!done) {
        done = 1;
        if (getenv("LXL_NO_MACH")) goto out;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &exc_port) != KERN_SUCCESS) goto out;
        if (mach_port_insert_right(mach_task_self(), exc_port, exc_port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) goto out;
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&a, 256 * 1024);
        if (pthread_create(&t, &a, server, NULL) == 0) ok = 1;
        pthread_attr_destroy(&a);
    }
out:
    pthread_mutex_unlock(&lock);
    return ok;
}

static void set(uint64_t host_sp, uint64_t plo, uint64_t phi) {
    if (!init()) return;
    mach_port_t me = mach_thread_self();   /* +1 reference: kept while registered, so the name stays this one */
    int drop = 1;                          /* references to give back at the end */
    pthread_mutex_lock(&lock);
    int i = find(me);
    if (host_sp || plo) {
        if (i < 0 && nthreads < 1024) { i = nthreads++; drop = 0; }
        if (i >= 0) { threads[i].thread = me; threads[i].host_sp = host_sp; threads[i].probe_lo = plo; threads[i].probe_hi = phi; }
    } else if (i >= 0) {
        threads[i] = threads[--nthreads];
        drop = 2;
    }
    pthread_mutex_unlock(&lock);
    if (host_sp || plo)
        thread_set_exception_ports(me, EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION | EXC_MASK_ARITHMETIC, exc_port,
                                   EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES, ARM_THREAD_STATE64);
    else
        thread_set_exception_ports(me, EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION | EXC_MASK_ARITHMETIC, MACH_PORT_NULL,
                                   EXCEPTION_DEFAULT, THREAD_STATE_NONE);
    while (drop-- > 0) mach_port_deallocate(mach_task_self(), me);
}

void lxl_catch_thread(uint64_t host_sp) { set(host_sp, 0, 0); }
void lxl_catch_probe(const void *lo, const void *hi) { set(0, (uint64_t)(uintptr_t)lo, (uint64_t)(uintptr_t)hi); }
long lxl_caught(void) { return n_caught; }

#else   /* Linux: the signal handler is enough (no debugger in the way) */
void lxl_catch_thread(uint64_t host_sp) { (void)host_sp; }
void lxl_catch_probe(const void *lo, const void *hi) { (void)lo; (void)hi; }
long lxl_caught(void) { return 0; }
#endif
