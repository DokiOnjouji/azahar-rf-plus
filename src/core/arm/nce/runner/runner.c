// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// The runner: a 32-bit ARM program, started by the emulator on a host whose processor can still
// run 32-bit code, that runs the emulated program's code as it is. It has no C library: the
// register the library would keep its thread data in holds the emulated program's while that
// runs, and the runner has to start where the host has no 32-bit libraries.
//
// The emulated address space is laid out at its own addresses below NCE_GUEST_TOP, from the
// emulator's memory (a shared descriptor), as the emulator says. Each emulated core is a thread.
// The program's code runs between two signals: a signal handler loads its registers into the
// frame the kernel returns through, and every stop (a supervisor call, caught by a seccomp
// filter on calls made from below NCE_GUEST_TOP; the end of a slice, a signal from the
// emulator; a fault; an undefined instruction) is a signal whose handler hands the registers to
// the emulator and waits for the next run. The kernel saves and restores everything there is,
// floating point included, which no hand-written switch then has to.

#include <stddef.h>
#include <stdint.h>

#include "../nce_shared.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;

// ---- System calls (ARM EABI numbers) --------------------------------------------------------

#define NR_exit 1
#define NR_write 4
#define NR_close 6
#define NR_getpid 20
#define NR_getppid 64
#define NR_getrusage 77
#define RUSAGE_THREAD 1
#define NR_clone 120
#define NR_munmap 91
#define NR_setpriority 97
#define PRIO_PROCESS 0
#define NR_mprotect 125
#define NR_mremap 163
#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED 2
#define NR_prctl 172
#define NR_rt_sigreturn 173
#define NR_rt_sigaction 174
#define NR_rt_sigprocmask 175
#define NR_sigaltstack 186
#define NR_mmap2 192
#define NR_gettid 224
#define NR_futex 240
#define NR_sched_setaffinity 241
#define NR_exit_group 248
#define NR_tgkill 268
#define NR_ARM_cacheflush 0x0f0002
#define NR_ARM_set_tls 0x0f0005

#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_NORESERVE 0x4000

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

#define CLONE_VM 0x00000100
#define CLONE_FS 0x00000200
#define CLONE_FILES 0x00000400
#define CLONE_SIGHAND 0x00000800
#define CLONE_THREAD 0x00010000
#define CLONE_SYSVSEM 0x00040000

#define SIGILL 4
#define SIGTRAP 5
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGSYS 31

#define SIG_ENTER SIGUSR1
#define SIG_PREEMPT SIGUSR2

#define SA_SIGINFO 0x00000004
#define SA_ONSTACK 0x08000000
#define SA_RESTORER 0x04000000

#define SIG_SETMASK 2

#define PR_SET_PDEATHSIG 1
#define PR_SET_NAME 15
#define PR_SET_SECCOMP 22
#define PR_SET_NO_NEW_PRIVS 38
#define SECCOMP_MODE_FILTER 2
#define SECCOMP_RET_TRAP 0x00030000u
#define SECCOMP_RET_ALLOW 0x7fff0000u
#define AUDIT_ARCH_ARM 0x40000028u

static inline long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r3 __asm__("r3") = d;
    register long r4 __asm__("r4") = e;
    register long r5 __asm__("r5") = f;
    register long r7 __asm__("r7") = n;
    __asm__ volatile("svc #0"
                     : "+r"(r0)
                     : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7)
                     : "memory");
    return r0;
}
#define sys0(n) sys6(n, 0, 0, 0, 0, 0, 0)
#define sys1(n, a) sys6(n, (long)(a), 0, 0, 0, 0, 0)
#define sys2(n, a, b) sys6(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define sys3(n, a, b, c) sys6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define sys4(n, a, b, c, d) sys6(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define sys5(n, a, b, c, d, e) sys6(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)

// The compiler may call these for copies and clears of structures
void* memcpy(void* dst, const void* src, size_t n) {
    u8* d = dst;
    const u8* s = src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}
void* memset(void* dst, int value, size_t n) {
    u8* d = dst;
    while (n--) {
        *d++ = (u8)value;
    }
    return dst;
}
void* memmove(void* dst, const void* src, size_t n) {
    u8* d = dst;
    const u8* s = src;
    if (d < s) {
        while (n--) {
            *d++ = *s++;
        }
    } else {
        while (n--) {
            d[n] = s[n];
        }
    }
    return dst;
}
void __aeabi_memcpy(void* d, const void* s, size_t n) {
    memcpy(d, s, n);
}
void __aeabi_memcpy4(void* d, const void* s, size_t n) {
    memcpy(d, s, n);
}
void __aeabi_memcpy8(void* d, const void* s, size_t n) {
    memcpy(d, s, n);
}
void __aeabi_memmove(void* d, const void* s, size_t n) {
    memmove(d, s, n);
}
void __aeabi_memset(void* d, size_t n, int v) {
    memset(d, v, n);
}
void __aeabi_memclr(void* d, size_t n) {
    memset(d, 0, n);
}
void __aeabi_memclr4(void* d, size_t n) {
    memset(d, 0, n);
}
void __aeabi_memclr8(void* d, size_t n) {
    memset(d, 0, n);
}

// ---- Shared state ---------------------------------------------------------------------------

static struct NceControl* ctl;
static int backing_fd = NCE_FD_BACKING;
static u32 runner_pid;

/// Each page of the emulated address space as the emulator mapped it here: whether it is, from
/// which page of the backing, writable or not, and whether the runner made it a copy of its own
/// (to patch supervisor calls in, see patch_site)
#define PI_MAPPED 0x80000000u
#define PI_WRITABLE 0x40000000u
#define PI_PRIVATE 0x20000000u
#define PI_BACKING_PAGE 0x000FFFFFu
/// (An entry for every page of the 32-bit address space, though only the emulated one's are
/// ever set: an access's stub looks its page up by whatever address the program has)
static u32 page_info[0x100000];

static void mark_pages(u32 address, u32 length, u32 backing_offset, u32 flags) {
    u32 backing_page = backing_offset / NCE_PAGE_SIZE;
    for (u32 page = address / NCE_PAGE_SIZE; page < (address + length) / NCE_PAGE_SIZE; page++) {
        page_info[page] = flags ? (flags | (backing_page++ & PI_BACKING_PAGE)) : 0u;
    }
}

static int page_mapped(u32 page) {
    return (page_info[page] & PI_MAPPED) != 0;
}

/// Held while the address space changes: by the main thread for the emulator's changes, by a
/// core's thread while it patches the program's code
static volatile u32 map_lock;

static void lock_map(void) {
    while (__atomic_exchange_n(&map_lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static void unlock_map(void) {
    __atomic_store_n(&map_lock, 0u, __ATOMIC_RELEASE);
}

static size_t str_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void append(char* out, size_t* at, size_t cap, const char* s) {
    while (*s && *at + 1 < cap) {
        out[(*at)++] = *s++;
    }
    out[*at] = 0;
}

static void append_hex(char* out, size_t* at, size_t cap, u32 v) {
    char digits[11] = "0x";
    for (int i = 0; i < 8; i++) {
        const u32 nibble = (v >> (28 - 4 * i)) & 0xF;
        digits[2 + i] = (char)(nibble < 10 ? '0' + nibble : 'A' + nibble - 10);
    }
    digits[10] = 0;
    append(out, at, cap, digits);
}

static void futex_wake(volatile u32* address) {
    sys6(NR_futex, (long)address, FUTEX_WAKE, 0x7fffffff, 0, 0, 0);
}

static void futex_wait(volatile u32* address, u32 expected) {
    sys6(NR_futex, (long)address, FUTEX_WAIT, (long)expected, 0, 0, 0);
}

/// Gives up: says why in the control block for the emulator, and on the log channel
__attribute__((noreturn)) static void fail(const char* why, u32 value) {
    if (ctl) {
        size_t at = 0;
        append(ctl->message, &at, sizeof(ctl->message), why);
        append(ctl->message, &at, sizeof(ctl->message), " ");
        append_hex(ctl->message, &at, sizeof(ctl->message), value);
        __atomic_store_n(&ctl->runner_state, NCE_RUNNER_FAILED, __ATOMIC_SEQ_CST);
        futex_wake(&ctl->runner_state);
        // Whoever waits for a run to end sees the runner gone
        futex_wake(&ctl->hand.status);
    }
    sys3(NR_write, 2, why, str_len(why));
    sys1(NR_exit_group, 1);
    __builtin_unreachable();
}

/// The host's counter of the generic timer, readable from user mode on Android's kernels
static inline u64 counter(void) {
    u32 lo, hi;
    __asm__ volatile("mrrc p15, 1, %0, %1, c14" : "=r"(lo), "=r"(hi));
    return ((u64)hi << 32) | lo;
}

static inline u32 counter_frequency(void) {
    u32 f;
    __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(f));
    return f;
}

/// Ticks of the generic timer a microsecond
static u32 counts_per_us = 1;

static inline void relax(void) {
    __asm__ volatile("yield" ::: "memory");
}

// ---- Signal frames (arm64 kernels' 32-bit frames, which are those of 32-bit kernels) --------

struct siginfo32 {
    s32 si_signo;
    s32 si_errno;
    s32 si_code;
    u32 field0; // si_addr; for SIGSYS the call's address
    u32 field1; // for SIGSYS the call's number
    u32 field2;
    u32 rest[26];
};

struct sigcontext32 {
    u32 trap_no;
    u32 error_code;
    u32 oldmask;
    u32 r[16]; // r0-r10, fp, ip, sp, lr, pc
    u32 cpsr;
    u32 fault_address;
};

struct vfp_sigframe32 {
    u32 magic;
    u32 size;
    u64 fpregs[32];
    u32 fpscr;
    u32 fpexc;
    u32 fpinst;
    u32 fpinst2;
};
#define VFP_MAGIC 0x56465001u

struct ucontext32 {
    u32 uc_flags;
    u32 uc_link;
    u32 ss_sp;
    u32 ss_flags;
    u32 ss_size;
    struct sigcontext32 mc;
    u32 sigmask[2];
    u32 unused[30];
    u64 regspace[64];
};

_Static_assert(__builtin_offsetof(struct ucontext32, mc) == 20, "ucontext layout");
_Static_assert(__builtin_offsetof(struct ucontext32, sigmask) == 104, "ucontext layout");
_Static_assert(__builtin_offsetof(struct ucontext32, regspace) == 232, "ucontext layout");
_Static_assert(__builtin_offsetof(struct vfp_sigframe32, fpscr) == 264, "vfp frame layout");

struct ksigaction {
    void (*handler)(int, struct siginfo32*, struct ucontext32*);
    u32 flags;
    void (*restorer)(void);
    u32 mask[2];
};

struct stack32 {
    u32 ss_sp;
    s32 ss_flags;
    u32 ss_size;
};

extern void nce_restorer(void);
extern long nce_clone(u32 flags, void* stack);

// ---- Cores ----------------------------------------------------------------------------------

#define ALT_STACK_SIZE 0x10000u
#define THREAD_STACK_SIZE 0x20000u
#define THREAD_MAGIC 0x52434E45u

/// At the bottom of each core thread's signal stack, which is aligned to its size: what the
/// handler finds by its own stack pointer
struct ThreadInfo {
    u32 magic;
    u32 index;
    /// The core whose program the thread runs now
    struct NceCore* core;
    u32 entered;
    u32 tid;
    u32 tls;
    /// The clock (NceHandover::clock) when the program was last returned into
    u64 entered_at;
    /// The core's count of answered calls' cycles when the program was last returned into
    u32 cycles_at_entry;
    /// The emulator's signal to end the run came while the runner's own code ran for a call it
    /// answers itself: the next such call is handed over instead, which ends the run
    u32 preempt_pending;
    /// The top of the thread's own stack, free once it is in the program: where a stub's call
    /// runs (nce_svc_entry)
    u32 stack_top;
};

// ---- Supervisor calls without a signal -----------------------------------------------------
//
// An ARM `svc` the filter caught once becomes a branch to a stub of its own below the emulated
// address space. The page it is on becomes the runner's own copy first (the emulator, its JIT and
// save states keep seeing the code as it is). The stub saves r0 below the stack pointer and the
// registers a C function may change in nce_fast_save, and jumps to nce_svc_entry (runner_asm.S)
// with the address of its return and the call's number. That first asks nce_svc_fast, on the
// thread's own stack, whether the runner answers the call itself; if not, it stores the
// registers into the core's block and calls nce_svc_from_stub, which hands the stop over as a
// signal's handler would, and returns the block of what runs next, loaded by nce_svc_entry with
// one load-multiple. Only one core runs at a time, so where the running one is can be global.

/// Offsets in struct NceCore that runner_asm.S uses
_Static_assert(sizeof(struct NceCore) == NCE_CORE_SIZE, "NceCore layout");
_Static_assert(__builtin_offsetof(struct NceCore, regs) == NCE_CORE_REGS, "NceCore layout");
_Static_assert(__builtin_offsetof(struct NceCore, cpsr) == NCE_CORE_CPSR, "NceCore layout");
_Static_assert(__builtin_offsetof(struct NceCore, fpscr) == NCE_CORE_FPSCR, "NceCore layout");
_Static_assert(__builtin_offsetof(struct NceCore, tpidr_urw) == NCE_CORE_TPIDR_URW,
               "NceCore layout");
_Static_assert(__builtin_offsetof(struct NceCore, vfp) == NCE_CORE_VFP, "NceCore layout");
_Static_assert(NCE_CORE_REGS == 0 && NCE_CORE_CPSR == 64 && NCE_CORE_FPSCR == 68 &&
                   NCE_CORE_TPIDR_URW == 76 && NCE_CORE_VFP == 80,
               "runner_asm.S has these numbers");
_Static_assert(__builtin_offsetof(struct NceCore, answered_cycles) == 384, "NceCore layout");
_Static_assert(__builtin_offsetof(struct NceCore, stub_calls) == 448, "NceCore layout");
_Static_assert(__builtin_offsetof(struct NceControl, hand) == 64, "NceControl layout");
_Static_assert(__builtin_offsetof(struct NceHandover, clock) == 64, "NceHandover layout");
_Static_assert(__builtin_offsetof(struct NceHandover, status) == 128, "NceHandover layout");
_Static_assert(__builtin_offsetof(struct NceHandover, thread_id) == 192, "NceHandover layout");
_Static_assert(sizeof(struct NceHandover) == 256, "NceHandover layout");
_Static_assert(__builtin_offsetof(struct NceControl, cores) % 64 == 0, "NceControl layout");

extern void nce_svc_entry(void);

/// The core whose program runs now, its thread, and that thread's own stack (runner_asm.S)
struct NceCore* nce_stub_core;
static struct ThreadInfo* stub_ti;
u32 nce_stub_stack;
/// What nce_svc_entry loads to go on: r0-r12, pc (Thumb in its lowest bit), lr, sp
u32 nce_resume[16];
/// What a stub and nce_svc_entry keep of the program while the runner looks at a call: r1, r2,
/// r3, r12, lr (the stub), the flags, the stack pointer less the word r0 is in, the stub's words
u32 nce_fast_save[8];

static int stubs_usable;
static u32 next_stub = NCE_STUB_BASE;
/// (the stub proper is 44 bytes; an access's has 104 more behind it, see access_prefix)
#define STUB_SIZE 148u
/// Where in a stub the address the call returns to is
#define STUB_RETURN 28u

/// The instructions the runner replaces in its own copy of the program's code, by where they are
/// (open addressing): the word that was there (a replacement is only made where it still is: the
/// program or the emulator may have put other code there since), the word put in its place, and
/// for a supervisor call the stub the word branches to (kept when the page is patched again)
#define SITE_SLOTS 16384u
struct Site {
    u32 site;
    u32 orig;
    u32 word;
    u32 stub;
    /// For a store that comes through a stub (NceWatch): how often it found plain memory and
    /// how often anything else since that was last weighed, and how many faults more it takes
    /// before a site that was given back is patched again
    u32 plain;
    u32 other;
    u32 cooldown;
    /// What access_form says of the instruction (1 a store, 2 a load), kept from when the site
    /// was patched
    u32 form;
};
static struct Site sites[SITE_SLOTS];

static struct Site* site_slot(u32 site) {
    u32 i = (site >> 2) * 2654435761u % SITE_SLOTS;
    for (u32 n = 0; n < SITE_SLOTS; n++, i = (i + 1) % SITE_SLOTS) {
        if (sites[i].site == site || sites[i].site == 0) {
            return &sites[i];
        }
    }
    return 0;
}

static u32 branch_to(u32 site, u32 target) {
    return 0xEA000000u | (((target - (site + 8)) >> 2) & 0x00FFFFFFu);
}

static int in_reach(u32 site, u32 target) {
    const s32 offset = (s32)(target - (site + 8));
    return offset >= -(32 << 20) && offset < (32 << 20);
}

static u64 time_now(void);

/// The program is about to run again: when, and how long that took from the emulator's command,
/// by how long the runner had waited for it
static void note_resume(struct NceCore* core, struct ThreadInfo* ti) {
    const u64 now = time_now();
    ti->entered_at = now;
    ti->cycles_at_entry = core->answered_cycles;
    ti->preempt_pending = 0;
    const u64 command_at = ctl->hand.command_at;
    core->resume_wait_sum += now > command_at ? now - command_at : 0;
    core->resumes++;
}

/// The registers the core block holds become those the kernel returns to
static void load_guest(struct NceCore* core, struct ThreadInfo* ti, struct ucontext32* uc) {
    for (int i = 0; i < 16; i++) {
        uc->mc.r[i] = core->regs[i];
    }
    // Flags, the saturation and greater-or-equal bits, and Thumb; user mode
    uc->mc.cpsr = (core->cpsr & 0xF80F0020u) | 0x10u;
    struct vfp_sigframe32* vfp = (struct vfp_sigframe32*)uc->regspace;
    if (vfp->magic != VFP_MAGIC) {
        fail("nce: no floating-point state in the signal frame", vfp->magic);
    }
    for (int i = 0; i < 32; i++) {
        vfp->fpregs[i] = core->vfp[i];
    }
    vfp->fpscr = core->fpscr;
    if (ti->tls != core->tpidr_uro) {
        ti->tls = core->tpidr_uro;
        sys1(NR_ARM_set_tls, ti->tls);
    }
    __asm__ volatile("mcr p15, 0, %0, c13, c0, 2" ::"r"(core->tpidr_urw));
    nce_stub_core = core;
    stub_ti = ti;
    nce_stub_stack = ti->stack_top;
    note_resume(core, ti);
}

static void save_guest(struct NceCore* core, struct ucontext32* uc) {
    for (int i = 0; i < 16; i++) {
        core->regs[i] = uc->mc.r[i];
    }
    core->cpsr = (uc->mc.cpsr & 0xF80F0020u) | 0x10u;
    const struct vfp_sigframe32* vfp = (const struct vfp_sigframe32*)uc->regspace;
    for (int i = 0; i < 32; i++) {
        core->vfp[i] = vfp->fpregs[i];
    }
    core->fpscr = vfp->fpscr;
    ctl->hand.stop_fpscr = vfp->fpscr;
    u32 urw;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 2" : "=r"(urw));
    core->tpidr_urw = urw;
}

/// The word, read so that the processor's exclusive monitor watches its line: a wait for an
/// event (wfe) after it ends when another processor writes there, or at the latest at the next
/// tick of the kernel's event stream (every 100 us on arm64 kernels)
static inline u32 load_watched(volatile u32* address) {
    u32 value;
    __asm__ volatile("ldrex %0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static inline void wait_for_event(void) {
    __asm__ volatile("wfe" ::: "memory");
}

/// The time, in rounds of the emulator's watch of the runs (NceHandover::clock): a read of
/// memory, where a read of the host's timer is done by the kernel at fifty times the cost
static u64 time_now(void) {
    const struct NceHandover* const hand = &ctl->hand;
    // (two words here, written as one by the emulator: read again if the upper one moved)
    const volatile u32* const words = (const volatile u32*)&hand->clock;
    u32 high, low;
    do {
        high = words[1];
        low = words[0];
    } while (high != words[1]);
    return ((u64)high << 32) | low;
}

/// What one read of the timer takes this program, in its ticks, and how many rounds of watching
/// for a command (wait_command) the processor makes in a microsecond at the clock it started with
/// (both measured at the start)
static u32 counter_read_counts;
static u32 watch_rounds_per_us = 500;

/// How fast this processor runs now, for the emulator (NceHandover::speed_q8): measured every
/// 256th wait for a command (a few times a second to a few hundred), with a loop of 16384 steps
/// that each wait for the one before (about 7 us at full speed, while the emulator is busy with
/// the stop just handed over), timed by the host's timer
static void measure_speed(struct NceHandover* hand) {
    static u32 waits;
    if ((++waits & 0xFFu) != 1) {
        return;
    }
    const u64 t0 = counter();
    u32 steps = 16384;
    __asm__ volatile("1: subs %0, %0, #1\n\tbne 1b" : "+r"(steps) : : "cc");
    u64 took = counter() - t0;
    took = took > counter_read_counts ? took - counter_read_counts : 0;
    if (took != 0 && took < 0x10000u) {
        // The better of the last two: a measure an interrupt fell into says too little
        static u32 last;
        const u32 speed = (16384u * 256u) / (u32)took;
        __atomic_store_n(&hand->speed_q8, speed > last ? speed : last, __ATOMIC_RELAXED);
        last = speed;
    }
    // And every fiftieth time, what the kernel counts for this thread
    static u32 measures;
    if (++measures % 50u == 0) {
        struct {
            s32 user_s, user_us, kernel_s, kernel_us;
            s32 maxrss, ixrss, idrss, isrss, minflt, majflt, nswap, inblock, oublock, msgsnd,
                msgrcv, nsignals, nvcsw, nivcsw;
        } usage;
        if (sys2(NR_getrusage, RUSAGE_THREAD, &usage) == 0) {
            hand->usage_faults = (u32)usage.minflt + (u32)usage.majflt;
            hand->usage_user_ms = (u32)usage.user_s * 1000u + (u32)usage.user_us / 1000u;
            hand->usage_kernel_ms = (u32)usage.kernel_s * 1000u + (u32)usage.kernel_us / 1000u;
            hand->usage_switches = (u32)usage.nivcsw;
        }
    }
}

/// Waits until the emulator gives something new to run, after the command `served`, and returns
/// the core it is of. In three steps, each for as long as the emulator says:
/// watching the command word (most commands come within microseconds, the emulator having only
/// a supervisor call to answer); then at rest, each wait for an event ending when the word is
/// written or at the kernel's next event, 100 us later at the most (the processor idles
/// meanwhile, and the thread is there within a microsecond); then asleep in the kernel, from
/// which it takes tens of microseconds to run again. Nothing here reads the timer: the kernel
/// does that read for a 32-bit program, and a wait for an event after a return from the kernel
/// does not wait.
static struct NceCore* wait_command(u32 served) {
    struct NceHandover* const hand = &ctl->hand;
    measure_speed(hand);
    for (u32 left = ctl->watch_us * watch_rounds_per_us; left != 0; left--) {
        if (__atomic_load_n(&hand->command, __ATOMIC_ACQUIRE) != served) {
            break;
        }
        relax();
    }
    // (Nothing but reads and the wait in a round: clearing the monitor the read set, or a
    // store, is an event to this processor itself, and the next wait would not wait.)
    static u32 nap_seen;
    u32 rested = 0;
    for (u32 left = ctl->rest_rounds; left != 0; left--) {
        // The emulator may say it is about to wait for long itself: asleep meanwhile, for a
        // little less than that
        const u32 nap = __atomic_load_n(&ctl->nap_seq, __ATOMIC_ACQUIRE);
        if (nap != nap_seen) {
            nap_seen = nap;
            const u32 us = ctl->nap_us;
            if (us != 0) {
                struct {
                    s32 seconds, nanoseconds;
                } time = {(s32)(us / 1000000u), (s32)(us % 1000000u) * 1000};
                __atomic_store_n(&hand->runner_waiting, 1, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&hand->command, __ATOMIC_SEQ_CST) == served) {
                    hand->sleeps_done++;
                    sys6(NR_futex, (long)&hand->command, FUTEX_WAIT, (long)served, (long)&time,
                         0, 0);
                }
                __atomic_store_n(&hand->runner_waiting, 0, __ATOMIC_SEQ_CST);
            }
        }
        if (load_watched(&hand->command) != served) {
            break;
        }
        wait_for_event();
        rested++;
    }
    __asm__ volatile("clrex" ::: "memory");
    if (rested != 0) {
        // (not written otherwise: the emulator has this line's neighbour to read just now)
        hand->rests_done += rested;
    }
    while (__atomic_load_n(&hand->command, __ATOMIC_ACQUIRE) == served) {
        __atomic_store_n(&hand->runner_waiting, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&hand->command, __ATOMIC_SEQ_CST) == served) {
            hand->sleeps_done++;
            futex_wait(&hand->command, served);
        }
        __atomic_store_n(&hand->runner_waiting, 0, __ATOMIC_SEQ_CST);
    }
    if (__atomic_load_n(&ctl->runner_state, __ATOMIC_ACQUIRE) != NCE_RUNNER_READY) {
        sys1(NR_exit_group, 0);
    }
    const u32 index = hand->core;
    if (index >= ctl->num_cores) {
        fail("nce: a run of a core that is not there", index);
    }
    return &ctl->cores[index];
}

/// Says the program stopped, for the command that was running; returns that command. When the
/// stop was is when the emulator sees this (it watches the run without resting): the clock is
/// not read here, which would fetch its line from the emulator's processor a second time.
static u32 publish_stop(const struct ThreadInfo* ti) {
    struct NceHandover* const hand = &ctl->hand;
    hand->entered_at = ti->entered_at;
    const u32 command = __atomic_load_n(&hand->command, __ATOMIC_ACQUIRE);
    __atomic_store_n(&hand->status, command, __ATOMIC_SEQ_CST);
    return command;
}

static void write_code(u32 address, u32 word) {
    *(volatile u32*)address = word;
}

#define SVC_GET_THREAD_ID 0x37u
#define SVC_GET_SYSTEM_TICK 0x28u
#define HANDLE_CURRENT_THREAD 0xFFFF8000u
/// What the emulator's kernel counts for them (Kernel::SVC's table), and for the call's way in
/// and out, whose few instructions take no time here (see SVC_STOP_CYCLES in arm_nce.cpp)
#define CYCLES_OF_A_CALL 150u
#define CYCLES_GET_THREAD_ID (677u + CYCLES_OF_A_CALL)
#define CYCLES_GET_SYSTEM_TICK (340u + CYCLES_OF_A_CALL)

/// Answers the supervisor call `number` without a stop where the answer is known here: the id of
/// a thread, and the emulated tick count (each as the emulator's kernel would, its cost in
/// console cycles counted). `r0` and `r1` are the program's, in and out. Returns whether it did;
/// the program then goes on past the call.
static int answer_in_runner(struct NceCore* core, const struct ThreadInfo* ti, u32 number,
                            u32* r0, u32* r1) {
    const struct NceHandover* const hand = &ctl->hand;
    if (number == SVC_GET_THREAD_ID) {
        u32 id = 0;
        if (*r1 == HANDLE_CURRENT_THREAD) {
            id = hand->current_thread_id;
        } else if (hand->thread_handles_usable && *r1 != 0) {
            // Of another handle, where the emulator's kernel answered for it before
            for (u32 i = 0; i < NCE_THREAD_HANDLES; i++) {
                if (ctl->thread_handles[i][0] == *r1) {
                    id = ctl->thread_handles[i][1];
                    break;
                }
            }
        }
        if (id == 0) {
            return 0;
        }
        core->answered_cycles += CYCLES_GET_THREAD_ID;
        *r0 = 0; // success
        *r1 = id;
        core->answered_calls++;
        return 1;
    }
    if (number == SVC_GET_SYSTEM_TICK) {
        if (hand->ticks_per_count_q16 == 0) {
            return 0;
        }
        core->answered_cycles += CYCLES_GET_SYSTEM_TICK;
        // What the emulator will count for this run so far, at the most: its measure less what
        // a stop adds to it, and the cycles of the calls answered in it (this one with them)
        const u64 now = time_now();
        u64 counts = now > ti->entered_at ? now - ti->entered_at : 0;
        counts = counts > hand->stop_overhead_counts ? counts - hand->stop_overhead_counts : 0;
        const u32 cycles = core->answered_cycles - ti->cycles_at_entry;
        const u64 ticks = hand->tick_base + ((counts * hand->ticks_per_count_q16) >> 16) +
                          (((u64)cycles * hand->ticks_per_cycle_q16) >> 16);
        *r0 = (u32)ticks;
        *r1 = (u32)(ticks >> 32);
        core->answered_calls++;
        return 1;
    }
    return 0;
}

static void unprivatize(u32 page);

/// Makes a mapped page the runner's own copy, executable, with every word known to be replaced on
/// it replaced. The copy is made beside and moved into place at one go: the program may be
/// running on the page (the emulator sends replacements at any time). Under the map lock.
static int privatize(u32 page) {
    const u32 info = page_info[page];
    if (info & PI_PRIVATE) {
        return 1;
    }
    const u32 base = page * NCE_PAGE_SIZE;
    const long made = sys6(NR_mmap2, 0, NCE_PAGE_SIZE, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((u32)made >= 0xFFFFF000u) {
        return 0;
    }
    u32* const copy = (u32*)made;
    memcpy(copy, (const void*)base, NCE_PAGE_SIZE);
    for (u32 i = 0; i < SITE_SLOTS; i++) {
        if (sites[i].site != 0 && sites[i].site / NCE_PAGE_SIZE == page) {
            u32* const word = copy + (sites[i].site % NCE_PAGE_SIZE) / 4;
            if (*word == sites[i].orig) {
                *word = sites[i].word;
            }
        }
    }
    sys3(NR_mprotect, made, NCE_PAGE_SIZE, PROT_READ | PROT_EXEC);
    const long moved = sys5(NR_mremap, made, NCE_PAGE_SIZE, NCE_PAGE_SIZE,
                            MREMAP_MAYMOVE | MREMAP_FIXED, (long)base);
    if ((u32)moved != base) {
        sys2(NR_munmap, made, NCE_PAGE_SIZE);
        return 0;
    }
    sys3(NR_ARM_cacheflush, base, base + NCE_PAGE_SIZE, 0);
    page_info[page] = info | PI_PRIVATE;
    return 1;
}

/// The word `orig` at `site` is `word` from now on in the runner's copy of the page (`stub`: what
/// a supervisor call's replacement branches to, 0 otherwise). The page becomes the runner's own
/// copy, read-only (the emulator maps all of the emulated memory writable, code too); should the
/// program write there after all, the page goes back to the emulator's (on_signal). Under the
/// map lock. Returns whether the word is in place.
static int replace_word(u32 site, u32 orig, u32 word, u32 stub) {
    const u32 page = site / NCE_PAGE_SIZE;
    struct Site* const slot = site_slot(site);
    if (!slot || site < NCE_GUEST_BOTTOM || site >= NCE_GUEST_TOP || (site & 3u) != 0) {
        return 0;
    }
    slot->site = site;
    slot->orig = orig;
    slot->word = word;
    slot->stub = stub;
    if (!(page_info[page] & PI_MAPPED)) {
        // (in place once the page is mapped and something on it is replaced)
        return 0;
    }
    if (!(page_info[page] & PI_PRIVATE)) {
        // (replaces every known word of the page, this one with them)
        return privatize(page) && *(const volatile u32*)site == word;
    }
    const u32 now = *(const volatile u32*)site;
    if (now == word) {
        return 1;
    }
    if (now != orig) {
        return 0;
    }
    sys3(NR_mprotect, page * NCE_PAGE_SIZE, NCE_PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);
    write_code(site, word);
    sys3(NR_mprotect, page * NCE_PAGE_SIZE, NCE_PAGE_SIZE, PROT_READ | PROT_EXEC);
    sys3(NR_ARM_cacheflush, site, site + 4, 0);
    return 1;
}

/// The stub of the site in `slot` with `number` as the word nce_svc_entry is handed (a call's
/// number, or a store's site): the one it has, or a new one where there is one to spare within
/// a branch's reach; 0 if not. Under the map lock.
static u32 stub_for(const struct Site* slot, u32 site, u32 number) {
    u32 stub = slot->site == site && slot->stub < next_stub ? slot->stub : 0;
    if (stub) {
        // (what is there may be another instruction now, of another program)
        write_code(stub + 32, number);
        return stub;
    }
    if (next_stub + STUB_SIZE > NCE_STUB_END || !in_reach(site, next_stub)) {
        return 0;
    }
    stub = next_stub;
    next_stub += STUB_SIZE;
    write_code(stub + 0, 0xE52D0004u);  // push {r0}
    write_code(stub + 4, 0xE59F000Cu);  // ldr r0, [pc, #12]   (r0 = nce_fast_save)
    write_code(stub + 8, 0xE880500Eu);  // stmia r0, {r1, r2, r3, r12, lr}
    write_code(stub + 12, 0xE28F1008u); // add r1, pc, #8      (r1 = stub + 28)
    write_code(stub + 16, 0xE51FF004u); // ldr pc, [pc, #-4]   (pc = the next word)
    write_code(stub + 20, (u32)nce_svc_entry);
    write_code(stub + 24, (u32)nce_fast_save);
    write_code(stub + STUB_RETURN, site + 4); // where it goes on
    write_code(stub + 32, number);
    // The tail, for what was done here: r0 from where the stub put it, and back
    write_code(stub + 36, 0xE49D0004u); // pop {r0}
    write_code(stub + 40, 0xE51FF014u); // ldr pc, [pc, #-20]  (pc = the word at stub + 28)
    sys3(NR_ARM_cacheflush, stub, stub + STUB_SIZE, 0);
    return stub;
}

/// The ARM supervisor call `insn` at `site`, just caught by the filter, is to come through a stub
/// from now on, where it can: within a branch's reach of the stubs, and a stub to spare.
static void patch_site(struct NceCore* core, u32 site, u32 insn) {
    const u32 page = site / NCE_PAGE_SIZE;
    if (!stubs_usable || (insn & 0xF0000000u) != 0xE0000000u || site < NCE_GUEST_BOTTOM ||
        site >= NCE_GUEST_TOP) {
        return;
    }
    lock_map();
    const u32 info = page_info[page];
    struct Site* const slot = site_slot(site);
    if (!(info & PI_MAPPED) || !slot) {
        unlock_map();
        return;
    }
    const u32 stub = stub_for(slot, site, insn & 0x00FFFFFFu);
    if (stub && replace_word(site, insn, branch_to(site, stub), stub)) {
        core->sites_patched++;
    }
    unlock_map();
}

// ---- Accesses beside what the renderer keeps (NceWatch) -------------------------------------
//
// A load or store that faulted on a page the renderer keeps comes through a stub from then on,
// like a supervisor call (the same stub, with the site's slot in place of a call's number).
// nce_svc_entry asks nce_svc_fast as it does for a call the runner may answer; for an access
// that works out where it goes from the program's registers and looks at the page. Plain memory
// by now: made as it is. Shown readable only (a store), or not shown at all: the emulator's
// table says whether the cells it touches are anybody's business, and if not it is made through
// the second view of the backing. Anything else is handed over as the fault it would have been.
// A site that nearly always finds plain memory gets its instruction back.

#define ACCESS_SITE 0x80000000u
#define ALIAS_BASE 0x40000000u
#define ALIAS_END 0x70000000u
#define MAP_FIXED_NOREPLACE 0x100000

extern void nce_vfp_read(u64* out);
extern void nce_vfp_write(const u64* in);
extern u32 nce_try_copy(void* to, const void* from, u32 bytes);
extern void nce_try_copy_end(void);
extern void nce_try_copy_failed(void);

/// The emulator's table (four words a page: for stores low and high, for loads low and high)
/// and the writable view of the backing; null without them
static const volatile u32* guard;
static u8* alias;
/// The emulator's table of the cells that are its business only in part (ten words a slot);
/// null without it
static const volatile u32* edges;
/// Where the access that was last looked at goes, for the hand-over
static u32 last_access_address;
/// Loads made beside what the renderer keeps: one in 256 goes to the emulator all the same, as
/// its own rule has it (that is how a page whose surface has been written back is found out)
static u32 free_loads;

/// The program's registers at a stub's call: r0 where the stub put it, r4-r11 where
/// nce_svc_entry put them, the rest in nce_fast_save
struct Frame {
    u32* r0;
    u32* mid;
    u32 sp;
    u32 pc8;
};

static u32 frame_get(const struct Frame* f, u32 n) {
    if (n == 0) {
        return *f->r0;
    }
    if (n <= 3) {
        return nce_fast_save[n - 1];
    }
    if (n <= 11) {
        return f->mid[n - 4];
    }
    return n == 12 ? nce_fast_save[3] : n == 13 ? f->sp : n == 14 ? nce_fast_save[4] : f->pc8;
}

/// (not the stack pointer, in which the stub keeps a word, nor the program counter: no access
/// that would set them comes here)
static void frame_set(const struct Frame* f, u32 n, u32 value) {
    if (n == 0) {
        *f->r0 = value;
    } else if (n <= 3) {
        nce_fast_save[n - 1] = value;
    } else if (n <= 11) {
        f->mid[n - 4] = value;
    } else if (n == 12) {
        nce_fast_save[3] = value;
    } else if (n == 14) {
        nce_fast_save[4] = value;
    }
}

/// Whether `insn` is an access this code makes: 1 a store, 2 a load, 0 neither. Always
/// executed, not by the program counter, nothing loaded into the stack pointer or the program
/// counter, no write back to the stack pointer or to a register the access itself moves.
static int access_form(u32 insn) {
    if ((insn >> 28) != 0xEu) {
        return 0;
    }
    const u32 rn = (insn >> 16) & 15u;
    const u32 rt = (insn >> 12) & 15u;
    const u32 pre = (insn >> 24) & 1u;
    const u32 up = (insn >> 23) & 1u;
    const u32 wb = (insn >> 21) & 1u;
    const u32 load = (insn >> 20) & 1u;
    switch ((insn >> 25) & 7u) {
    case 2:
    case 3: { // LDR, STR, LDRB, STRB
        const u32 by_register = (insn >> 25) & 1u;
        if (by_register && ((insn & 0x10u) != 0 || (insn & 15u) == 15u ||
                            (((insn >> 5) & 3u) == 3u && ((insn >> 7) & 31u) == 0))) {
            return 0;
        }
        const u32 writes_back = !pre || wb;
        if (rt == 15 || rn == 15 || (!pre && wb) || (writes_back && (rn == 13 || rn == rt)) ||
            (load && rt == 13)) {
            return 0;
        }
        return load ? 2 : 1;
    }
    case 0: { // LDRH, STRH, LDRSB, LDRSH, LDRD, STRD
        const u32 kind = (insn >> 5) & 3u;
        if ((insn & 0x90u) != 0x90u || kind == 0 || (!pre && wb)) {
            return 0;
        }
        if (!((insn >> 22) & 1u) && ((insn & 15u) == 15u || (insn & 0xF00u) != 0)) {
            return 0;
        }
        // (with the load bit clear, 2 is LDRD and 3 STRD)
        const u32 two = !load && kind != 1;
        const u32 loads = load || kind == 2;
        const u32 writes_back = !pre || wb;
        if (rt == 15 || rn == 15 || (writes_back && (rn == 13 || rn == rt)) ||
            (loads && rt == 13)) {
            return 0;
        }
        if (two && ((rt & 1u) != 0 || rt >= 12 || (writes_back && rn == rt + 1))) {
            return 0;
        }
        return loads ? 2 : 1;
    }
    case 4: { // LDM, STM
        const u32 list = insn & 0xFFFFu;
        if (((insn >> 22) & 1u) || list == 0 || (list & 0x8000u) != 0 || rn == 15 || rn == 13 ||
            (wb && (list & (1u << rn)) != 0) || (load && (list & 0x2000u) != 0)) {
            return 0;
        }
        return load ? 2 : 1;
    }
    case 6: { // VLDR, VSTR, VLDM, VSTM
        const u32 coprocessor = (insn >> 8) & 15u;
        if ((coprocessor != 10 && coprocessor != 11) || rn == 15) {
            return 0;
        }
        if (pre && !wb) {
            return load ? 2 : 1;
        }
        const u32 doubles = coprocessor == 11;
        const u32 imm8 = insn & 0xFFu;
        const u32 count = doubles ? imm8 / 2 : imm8;
        const u32 d_bit = (insn >> 22) & 1u;
        const u32 first = doubles ? (d_bit << 4) | rt : (rt << 1) | d_bit;
        if (rn == 13 || pre == up || (!up && !wb) || count == 0 || (doubles && (imm8 & 1u)) ||
            first + count > (doubles ? 32u : 64u) || count * (doubles ? 8u : 4u) > 128u) {
            return 0;
        }
        return load ? 2 : 1;
    }
    default:
        return 0;
    }
}

struct Access {
    u32 address;
    u32 bytes;
    /// The register the address is written back to (16: none) and what
    u32 base;
    u32 base_value;
    /// What a store stores; what a load loaded
    u8 data[128];
};

/// Where the access `insn` (one access_form takes) goes and how many bytes, with the program's
/// registers; for a store, also what it stores
static void access_where(u32 insn, const struct Frame* f, struct Access* a) {
    const u32 rn = (insn >> 16) & 15u;
    const u32 rt = (insn >> 12) & 15u;
    const u32 pre = (insn >> 24) & 1u;
    const u32 up = (insn >> 23) & 1u;
    const u32 wb = (insn >> 21) & 1u;
    const u32 load = (insn >> 20) & 1u;
    const u32 base = frame_get(f, rn);
    a->base = 16;
    a->base_value = 0;
    switch ((insn >> 25) & 7u) {
    case 2:
    case 3: {
        u32 offset = insn & 0xFFFu;
        if ((insn >> 25) & 1u) {
            const u32 value = frame_get(f, insn & 15u);
            const u32 amount = (insn >> 7) & 31u;
            switch ((insn >> 5) & 3u) {
            case 0:
                offset = value << amount;
                break;
            case 1:
                offset = amount ? value >> amount : 0;
                break;
            case 2:
                offset = (u32)((s32)value >> (amount ? amount : 31));
                break;
            default:
                offset = (value >> amount) | (value << (32 - amount));
                break;
            }
        }
        const u32 indexed = up ? base + offset : base - offset;
        a->address = pre ? indexed : base;
        a->bytes = ((insn >> 22) & 1u) ? 1 : 4;
        if (!load) {
            const u32 value = frame_get(f, rt);
            __builtin_memcpy(a->data, &value, 4);
        }
        if (!pre || wb) {
            a->base = rn;
            a->base_value = indexed;
        }
        return;
    }
    case 0: {
        const u32 kind = (insn >> 5) & 3u;
        const u32 offset = ((insn >> 22) & 1u) ? ((insn >> 4) & 0xF0u) | (insn & 15u)
                                               : frame_get(f, insn & 15u);
        const u32 indexed = up ? base + offset : base - offset;
        a->address = pre ? indexed : base;
        if (load) {
            a->bytes = kind == 2 ? 1 : 2;
        } else if (kind == 1) {
            const u32 value = frame_get(f, rt);
            a->bytes = 2;
            memcpy(a->data, &value, 2);
        } else {
            a->bytes = 8;
            if (kind == 3) {
                const u32 value = frame_get(f, rt);
                const u32 second = frame_get(f, rt + 1);
                memcpy(a->data, &value, 4);
                memcpy(a->data + 4, &second, 4);
            }
        }
        if (!pre || wb) {
            a->base = rn;
            a->base_value = indexed;
        }
        return;
    }
    case 4: {
        const u32 list = insn & 0xFFFFu;
        u32 count = 0;
        for (u32 n = 0; n < 15; n++) {
            if (list & (1u << n)) {
                if (!load) {
                    const u32 value = frame_get(f, n);
                    memcpy(a->data + 4 * count, &value, 4);
                }
                count++;
            }
        }
        // (before going up, after going down: a word further)
        a->address = (up ? base : base - 4 * count) + (pre == up ? 4u : 0u);
        a->bytes = 4 * count;
        if (wb) {
            a->base = rn;
            a->base_value = up ? base + 4 * count : base - 4 * count;
        }
        return;
    }
    default: {
        const u32 doubles = ((insn >> 8) & 15u) == 11;
        const u32 imm8 = insn & 0xFFu;
        const u32 d_bit = (insn >> 22) & 1u;
        const u32 first = doubles ? (d_bit << 4) | rt : (rt << 1) | d_bit;
        if (pre && !wb) {
            a->address = up ? base + imm8 * 4 : base - imm8 * 4;
            a->bytes = doubles ? 8 : 4;
        } else {
            a->address = up ? base : base - imm8 * 4;
            a->bytes = (doubles ? imm8 / 2 : imm8) * (doubles ? 8u : 4u);
            if (wb) {
                a->base = rn;
                a->base_value = up ? base + imm8 * 4 : base - imm8 * 4;
            }
        }
        if (!load) {
            u64 registers[32];
            nce_vfp_read(registers);
            memcpy(a->data, (const u8*)registers + first * (doubles ? 8u : 4u), a->bytes);
        }
        return;
    }
    }
}

/// The bytes the load `insn` read go into the registers it loads
static void load_finish(u32 insn, const struct Frame* f, const u8* data) {
    const u32 rt = (insn >> 12) & 15u;
    switch ((insn >> 25) & 7u) {
    case 2:
    case 3: {
        u32 value;
        __builtin_memcpy(&value, data, 4);
        frame_set(f, rt, ((insn >> 22) & 1u) ? value & 0xFFu : value);
        return;
    }
    case 0: {
        const u32 kind = (insn >> 5) & 3u;
        if (!((insn >> 20) & 1u)) { // LDRD
            u32 value, second;
            memcpy(&value, data, 4);
            memcpy(&second, data + 4, 4);
            frame_set(f, rt, value);
            frame_set(f, rt + 1, second);
        } else if (kind == 1) {
            u16 value;
            memcpy(&value, data, 2);
            frame_set(f, rt, value);
        } else if (kind == 2) {
            frame_set(f, rt, (u32)(s32)(signed char)data[0]);
        } else {
            short value;
            memcpy(&value, data, 2);
            frame_set(f, rt, (u32)(s32)value);
        }
        return;
    }
    case 4: {
        const u32 list = insn & 0xFFFFu;
        u32 count = 0;
        for (u32 n = 0; n < 15; n++) {
            if (list & (1u << n)) {
                u32 value;
                memcpy(&value, data + 4 * count, 4);
                frame_set(f, n, value);
                count++;
            }
        }
        return;
    }
    default: {
        const u32 doubles = ((insn >> 8) & 15u) == 11;
        const u32 imm8 = insn & 0xFFu;
        const u32 d_bit = (insn >> 22) & 1u;
        const u32 first = doubles ? (d_bit << 4) | rt : (rt << 1) | d_bit;
        const u32 pre = (insn >> 24) & 1u;
        const u32 wb = (insn >> 21) & 1u;
        const u32 bytes = (pre && !wb) ? (doubles ? 8u : 4u)
                                       : (doubles ? imm8 / 2 : imm8) * (doubles ? 8u : 4u);
        u64 registers[32];
        nce_vfp_read(registers);
        memcpy((u8*)registers + first * (doubles ? 8u : 4u), data, bytes);
        nce_vfp_write(registers);
        return;
    }
    }
}

/// Whether the bytes `first` to `last` of a page of the emulator's table are none of those it
/// wants to be handed, in the cells of `cells` (the cells of the access that the table names):
/// each of them has a slot that says which of its bytes are the emulator's
static u32 beside_edges(u32 cell_page, u32 first, u32 last, u64 cells, u32 load) {
    if (!edges) {
        return 0;
    }
    for (u32 c = first / 64u; c <= last / 64u; c++) {
        if (((cells >> c) & 1u) == 0) {
            continue;
        }
        const u32 cell = cell_page * 64u + c;
        const volatile u32* slot = 0;
        u32 at = NCE_EDGE_HASH(cell);
        for (u32 probe = 0; probe < NCE_EDGE_PROBES; probe++) {
            const volatile u32* const here = edges + 10u * at;
            const u32 low = here[0];
            const u32 high = here[1];
            if (high == 0 && low == cell + 1u) {
                slot = here;
                break;
            }
            if (high == 0 && low == 0) {
                break;
            }
            at = (at + 1u) & (NCE_EDGE_SLOTS - 1u);
        }
        if (!slot) {
            return 0;
        }
        const u32 from = first > c * 64u ? first - c * 64u : 0;
        const u32 to = last < c * 64u + 63u ? last - c * 64u : 63u;
        const u64 bytes = (~(u64)0 >> (63u - to)) & (~(u64)0 << from);
        const volatile u32* const words = slot + (load ? 8u : 6u);
        const u64 kept = ((u64)words[1] << 32) | words[0];
        if ((kept & bytes) != 0) {
            return 0;
        }
    }
    return 1;
}

/// The page of the backing that shows at the emulated page `page`, by where main and video
/// memory show in an emulated address space; ~0 if neither shows there
static u32 backing_page_at(u32 page) {
    const struct NceWatch* const w = &ctl->watch;
    if (page - w->new_linear_address / NCE_PAGE_SIZE < w->new_linear_pages) {
        return w->fcram_page + (page - w->new_linear_address / NCE_PAGE_SIZE);
    }
    if (page - w->linear_address / NCE_PAGE_SIZE < w->linear_pages) {
        return w->fcram_page + (page - w->linear_address / NCE_PAGE_SIZE);
    }
    if (page - w->vram_address / NCE_PAGE_SIZE < w->vram_pages) {
        return w->vram_page + (page - w->vram_address / NCE_PAGE_SIZE);
    }
    return ~0u;
}

/// The site's instruction goes back to where it was: it nearly always finds plain memory, where
/// the processor does it in a cycle and this takes forty times as long. Not patched again
/// before it has faulted a number of times more.
static void drop_access_site(struct Site* slot) {
    lock_map();
    const u32 page = slot->site / NCE_PAGE_SIZE;
    if ((page_info[page] & (PI_MAPPED | PI_PRIVATE)) == (PI_MAPPED | PI_PRIVATE) &&
        *(const volatile u32*)slot->site == slot->word) {
        sys3(NR_mprotect, page * NCE_PAGE_SIZE, NCE_PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);
        write_code(slot->site, slot->orig);
        sys3(NR_mprotect, page * NCE_PAGE_SIZE, NCE_PAGE_SIZE, PROT_READ | PROT_EXEC);
        sys3(NR_ARM_cacheflush, slot->site, slot->site + 4, 0);
    }
    // (nothing is replaced there until it is patched again)
    slot->word = slot->orig;
    slot->cooldown = 64;
    ctl->watch.sites_dropped++;
    unlock_map();
}

/// From nce_svc_fast: makes the access of the site `number` names, if it is the runner's to
/// make. Returns whether it did; if not, nce_svc_from_stub hands it over.
static u32 access_in_runner(u32 number, u32* r0, u32* mid) {
    const u32 index = number & ~ACCESS_SITE;
    last_access_address = 0;
    if (index >= SITE_SLOTS || stub_ti->preempt_pending) {
        return 0;
    }
    struct Site* const slot = &sites[index];
    const u32 insn = slot->orig;
    const u32 load = slot->form == 2;
    const struct Frame frame = {r0, mid, (u32)r0 + 4, slot->site + 8};
    struct Access a;
    access_where(insn, &frame, &a);
    last_access_address = a.address;
    // Within one page of the emulated address space, or it is the emulator's
    if (a.bytes == 0 || a.address < NCE_GUEST_BOTTOM || a.address >= NCE_GUEST_TOP - a.bytes) {
        return 0;
    }
    const u32 page = a.address / NCE_PAGE_SIZE;
    if ((a.address + a.bytes - 1) / NCE_PAGE_SIZE != page) {
        return 0;
    }
    u32 info = page_info[page];
    if (!load && (info & PI_PRIVATE)) {
        // Into code the runner made its own copy of: the page goes back to the emulator's first
        lock_map();
        unprivatize(page);
        unlock_map();
        info = page_info[page];
    }
    u8* at;
    u32 beside = 0;
    if ((info & PI_MAPPED) && (load || (info & PI_WRITABLE))) {
        at = (u8*)a.address;
        slot->plain++;
    } else {
        // Shown readable only (a store), or not shown at all: by the emulator's table
        const u32 backing_page = (info & PI_MAPPED) ? (info & PI_BACKING_PAGE) : backing_page_at(page);
        u32 cell_page = ~0u;
        if (backing_page - ctl->watch.fcram_page < ctl->watch.fcram_pages) {
            cell_page = backing_page - ctl->watch.fcram_page;
        } else if (backing_page - ctl->watch.vram_page < ctl->watch.vram_pages) {
            cell_page = ctl->watch.fcram_pages + (backing_page - ctl->watch.vram_page);
        }
        slot->other++;
        if (!guard || cell_page >= ctl->watch.guard_pages) {
            return 0;
        }
        const u32 first = (a.address % NCE_PAGE_SIZE) / 64u;
        const u32 last = ((a.address + a.bytes - 1) % NCE_PAGE_SIZE) / 64u;
        const u64 mask = (~(u64)0 >> (63u - last)) & (~(u64)0 << first);
        const volatile u32* const words = guard + 4 * cell_page + (load ? 2u : 0u);
        const u64 cells = ((u64)words[1] << 32) | words[0];
        if ((cells & mask) != 0 &&
            !beside_edges(cell_page, a.address % NCE_PAGE_SIZE,
                          (a.address + a.bytes - 1) % NCE_PAGE_SIZE, cells & mask, load)) {
            return 0;
        }
        if (load && (++free_loads & 255u) == 0) {
            return 0;
        }
        at = alias + backing_page * NCE_PAGE_SIZE + a.address % NCE_PAGE_SIZE;
        beside = 1;
    }
    if (load) {
        if (!nce_try_copy(a.data, at, a.bytes)) {
            return 0;
        }
        load_finish(insn, &frame, a.data);
    } else if (!nce_try_copy(at, a.data, a.bytes)) {
        return 0;
    }
    if (!beside) {
        ctl->watch.plain++;
    } else if (load) {
        ctl->watch.loads_beside++;
    } else {
        ctl->watch.stores_beside++;
    }
    if (a.base != 16) {
        frame_set(&frame, a.base, a.base_value);
    }
    if (slot->plain >= 4096) {
        if (slot->other * 64u < slot->plain) {
            drop_access_site(slot);
        }
        slot->plain = 0;
        slot->other = 0;
    }
    return 1;
}

/// The two instructions that put the address the access `insn` goes to into r0, touching no
/// flag; 0 if this code has none for it (several registers at once, or by the stack pointer,
/// which the stub moves)
static int address_code(u32 insn, u32* code) {
    const u32 rn = (insn >> 16) & 15u;
    const u32 pre = (insn >> 24) & 1u;
    const u32 up = (insn >> 23) & 1u;
    const u32 kind = (insn >> 25) & 7u;
    code[1] = 0xE1A00000u; // mov r0, r0
    if (rn == 13 || rn == 15 || kind == 4) {
        return 0;
    }
    if (kind == 6 && !(pre && !((insn >> 21) & 1u))) {
        return 0; // (VLDM, VSTM)
    }
    if (!pre) {
        code[0] = 0xE1A00000u | rn; // mov r0, rn: the offset is applied afterwards
        return 1;
    }
    const u32 by_value = up ? 0xE2800000u : 0xE2400000u;    // add / sub r0, rn, #value
    const u32 by_register = up ? 0xE0800000u : 0xE0400000u; // add / sub r0, rn, rm, shifted
    switch (kind) {
    case 2: // twelve bits: the upper four, then the lower eight
        code[0] = by_value | (rn << 16) | 0xC00u | ((insn >> 8) & 0xFu);
        code[1] = by_value | (insn & 0xFFu);
        return 1;
    case 3:
        if ((insn & 15u) == 13u) {
            return 0;
        }
        code[0] = by_register | (rn << 16) | (insn & 0xFFFu);
        return 1;
    case 0:
        if ((insn >> 22) & 1u) {
            code[0] = by_value | (rn << 16) | ((insn >> 4) & 0xF0u) | (insn & 15u);
        } else {
            if ((insn & 15u) == 13u) {
                return 0;
            }
            code[0] = by_register | (rn << 16) | (insn & 15u);
        }
        return 1;
    default: // VLDR, VSTR: eight bits times four
        code[0] = by_value | (rn << 16) | 0xF00u | (insn & 0xFFu);
        return 1;
    }
}

/// In front of an access's stub (behind the stub proper, which stays as a call's): the access
/// looks at its page itself. The page's entry in page_info says whether it is mapped, writable
/// and the runner's own copy; a load of a mapped page and a store into a mapped, writable one
/// that is not a copy are run as the instruction has them, right there, and go back. Anything
/// else goes on into the stub proper, with the stack as that expects it. No flag is touched.
/// Returns where the program is to branch to: the prefix, or the stub proper where there is no
/// prefix for the instruction (address_code).
#define PREFIX_AT 44u
#define PREFIX_INSN 80u
static u32 access_prefix(u32 stub, u32 site, u32 insn, int form) {
    u32 address[2];
    if (!address_code(insn, address)) {
        return stub;
    }
    const u32 p = stub + PREFIX_AT;
    const u32 fast = p + 72;
    const u32 slow = p + 96;
    write_code(p + 0, 0xE52D0004u);  // str r0, [sp, #-4]!
    write_code(p + 4, 0xE52D1004u);  // str r1, [sp, #-4]!
    write_code(p + 8, address[0]);
    write_code(p + 12, address[1]);
    write_code(p + 16, 0xE59F1044u); // ldr r1, [pc, #68]       (r1 = page_info)
    write_code(p + 20, 0xE1A00620u); // mov r0, r0, lsr #12
    write_code(p + 24, 0xE7910100u); // ldr r0, [r1, r0, lsl #2]
    write_code(p + 28, 0xE1A00EA0u); // mov r0, r0, lsr #29     (mapped 4, writable 2, a copy 1)
    write_code(p + 32, 0xE08FF100u); // add pc, pc, r0, lsl #2  (to p + 40 + 4 * r0)
    write_code(p + 36, branch_to(p + 36, slow));
    for (u32 i = 0; i < 8; i++) {
        const u32 runs = form == 2 ? (i & 4u) != 0 : i == 6;
        write_code(p + 40 + 4 * i, branch_to(p + 40 + 4 * i, runs ? fast : slow));
    }
    write_code(p + 72, 0xE49D1004u); // ldr r1, [sp], #4
    write_code(p + 76, 0xE49D0004u); // ldr r0, [sp], #4
    write_code(p + PREFIX_INSN, insn);
    write_code(p + 84, 0xE51FF004u); // ldr pc, [pc, #-4]
    write_code(p + 88, site + 4);
    write_code(p + 92, (u32)page_info);
    write_code(p + 96, 0xE49D1004u); // ldr r1, [sp], #4       (r0 stays where the stub wants it)
    write_code(p + 100, branch_to(p + 100, stub + 4));
    sys3(NR_ARM_cacheflush, p, p + 104, 0);
    return p;
}

/// The load or store at `site` just faulted at `address`. Where the runner could have made it
/// (access_in_runner: an access access_form takes, a store into a page shown readable only or
/// any access to a page that is not shown where main or video memory would), it comes through a
/// stub from now on.
static void patch_access_site(u32 site, u32 address) {
    if (!stubs_usable || !alias || site < NCE_GUEST_BOTTOM || site >= NCE_GUEST_TOP ||
        (site & 3u) != 0 || address < NCE_GUEST_BOTTOM || address >= NCE_GUEST_TOP) {
        return;
    }
    const u32 insn = *(const volatile u32*)site;
    const int form = access_form(insn);
    const u32 target = page_info[address / NCE_PAGE_SIZE];
    if (!form || (target & PI_PRIVATE)) {
        return;
    }
    if (target & PI_MAPPED) {
        if (form != 1 || (target & PI_WRITABLE)) {
            return;
        }
    } else if (backing_page_at(address / NCE_PAGE_SIZE) == ~0u) {
        return;
    }
    lock_map();
    struct Site* const slot = site_slot(site);
    if (!slot || !(page_info[site / NCE_PAGE_SIZE] & PI_MAPPED)) {
        unlock_map();
        return;
    }
    if (slot->site == site && slot->cooldown != 0) {
        slot->cooldown--;
        unlock_map();
        return;
    }
    const u32 stub = stub_for(slot, site, ACCESS_SITE | (u32)(slot - sites));
    if (stub &&
        replace_word(site, insn, branch_to(site, access_prefix(stub, site, insn, form)), stub)) {
        slot->plain = 0;
        slot->other = 0;
        slot->form = (u32)form;
        ctl->watch.sites++;
    }
    unlock_map();
}

// ---- A breakpoint with a condition ----------------------------------------------------------
//
// The console's processor leaves a breakpoint instruction with a condition out where the
// condition does not hold; a processor of the host's kind takes it whatever the flags say. One
// game has such a thing where it checks a bound, thousands of times a second with the condition
// never holding (Luigi's Mansion: Dark Moon, `bkpthi`), and each was a trap, a stop and an
// instruction run by the JIT. The instruction becomes a branch with the same condition to a
// breakpoint of its own below the emulated address space: nothing where the condition does not
// hold, and the trap it was where it does.

/// Trap stubs (a breakpoint and the address of the instruction it stands for) grow down from the
/// end of the stubs' room
static u32 next_trap = NCE_STUB_END;

static int condition_holds(u32 condition, u32 cpsr) {
    const u32 n = (cpsr >> 31) & 1u;
    const u32 z = (cpsr >> 30) & 1u;
    const u32 c = (cpsr >> 29) & 1u;
    const u32 v = (cpsr >> 28) & 1u;
    u32 holds;
    switch (condition >> 1) {
    case 0:
        holds = z;
        break;
    case 1:
        holds = c;
        break;
    case 2:
        holds = n;
        break;
    case 3:
        holds = v;
        break;
    case 4:
        holds = c && !z;
        break;
    case 5:
        holds = n == v;
        break;
    case 6:
        holds = n == v && !z;
        break;
    default:
        return 1;
    }
    return (condition & 1u) ? !holds : holds;
}

static void patch_conditional_trap(u32 site, u32 insn) {
    if (!stubs_usable || site < NCE_GUEST_BOTTOM || site >= NCE_GUEST_TOP || (site & 3u) != 0) {
        return;
    }
    lock_map();
    struct Site* const slot = site_slot(site);
    if (!slot || !(page_info[site / NCE_PAGE_SIZE] & PI_MAPPED)) {
        unlock_map();
        return;
    }
    u32 stub = slot->site == site && slot->stub >= next_trap ? slot->stub : 0;
    if (!stub) {
        if (next_trap - 8u < next_stub || !in_reach(site, next_trap - 8u)) {
            unlock_map();
            return;
        }
        next_trap -= 8u;
        stub = next_trap;
        write_code(stub, 0xE1200070u); // bkpt
        write_code(stub + 4, site);
        sys3(NR_ARM_cacheflush, stub, stub + 8u, 0);
    }
    replace_word(site, insn,
                 (insn & 0xF0000000u) | 0x0A000000u | (((stub - (site + 8)) >> 2) & 0x00FFFFFFu),
                 stub);
    unlock_map();
}

/// From nce_svc_entry, with next to nothing of the program saved (no floating-point register is
/// changed here): answers the call if the runner can, or makes the store. `r0` is where the
/// program's r0 is, `mid` where its r4-r11 are, its r1 is in nce_fast_save. Returns whether it
/// did.
u32 nce_svc_fast(u32 number, u32* r0, u32* mid) {
    if (number & ACCESS_SITE) {
        return access_in_runner(number, r0, mid);
    }
    if (number != SVC_GET_THREAD_ID && number != SVC_GET_SYSTEM_TICK) {
        return 0;
    }
    const struct ThreadInfo* const ti = stub_ti;
    if (ti->preempt_pending) {
        // The emulator asked for the run to end while such a call was answered: this one ends it
        return 0;
    }
    return (u32)answer_in_runner(nce_stub_core, ti, number, r0, &nce_fast_save[0]);
}

struct NceCore* nce_svc_from_stub(u32 number) {
    struct NceCore* core = nce_stub_core;
    struct ThreadInfo* const ti = stub_ti;
    // The flags as read, in ARM state (only ARM sites have stubs), user mode
    core->cpsr = (core->cpsr & 0xF80F0000u) | 0x10u;
    struct NceHandover* const hand = &ctl->hand;
    hand->stop_fpscr = core->fpscr;
    if (number & ACCESS_SITE) {
        // An access the runner could not make: the fault it would have been, nothing of it run
        core->regs[15] = sites[(number & ~ACCESS_SITE) % SITE_SLOTS].site;
        hand->stop_reason = NCE_STOP_FAULT;
        hand->stop_arg = last_access_address;
        hand->stop_arg2 = SIGSEGV;
        ctl->watch.handed++;
    } else {
        hand->stop_reason = NCE_STOP_SVC;
        hand->stop_arg = number;
        hand->stop_arg2 = 0;
        core->stub_calls++;
    }
    hand->stopped_in_stub = 1;
    // What runs next may be another core's program
    core = wait_command(publish_stop(ti));
    ti->core = core;
    if (ti->tls != core->tpidr_uro) {
        ti->tls = core->tpidr_uro;
        sys1(NR_ARM_set_tls, ti->tls);
    }
    for (int i = 0; i < 13; i++) {
        nce_resume[i] = core->regs[i];
    }
    nce_resume[13] = core->regs[15] | ((core->cpsr & 0x20u) ? 1u : 0u);
    nce_resume[14] = core->regs[14];
    nce_resume[15] = core->regs[13];
    // The next stub's call is to find this core's block
    nce_stub_core = core;
    stub_ti = ti;
    nce_stub_stack = ti->stack_top;
    note_resume(core, ti);
    return core;
}

static void on_signal(int sig, struct siginfo32* si, struct ucontext32* uc) {
    u32 here;
    struct ThreadInfo* ti = (struct ThreadInfo*)((u32)&here & ~(ALT_STACK_SIZE - 1));
    if (ti->magic != THREAD_MAGIC) {
        fail("nce: signal off a core's stack", (u32)sig);
    }
    struct NceCore* core = ti->core;
    u32 pc = uc->mc.r[15];

    // An access the runner was making for the program (access_in_runner) found the page gone:
    // the copy ends saying so, and the access is handed over
    if ((sig == SIGSEGV || sig == SIGBUS) && pc >= (u32)nce_try_copy &&
        pc < (u32)nce_try_copy_end) {
        uc->mc.r[15] = (u32)nce_try_copy_failed;
        return;
    }

    // A write into a page the runner made its own copy of (to patch calls in): the page goes
    // back to the emulator's memory, writable as the emulator has it, and the write is made again
    if (sig == SIGSEGV && si->field0 >= NCE_GUEST_BOTTOM && si->field0 < NCE_GUEST_TOP &&
        (page_info[si->field0 / NCE_PAGE_SIZE] & PI_PRIVATE) && ti->entered) {
        lock_map();
        unprivatize(si->field0 / NCE_PAGE_SIZE);
        unlock_map();
        return;
    }

    // A stub's first instruction saves r0 below the program's stack pointer; where that faults
    // (a stack pointer that is not one), nothing of the call has happened yet: it is the
    // program's fault at the call itself, which the JIT then runs
    // The same for the two words an access's stub saves first, of which the first may be in
    // place (the stack pointer goes back over it), and for the instruction itself run in front
    // of the stub (access_prefix): its page was plain when the stub looked and is no more, or
    // it reaches into the next one.
    if ((sig == SIGSEGV || sig == SIGBUS) && pc >= NCE_STUB_BASE && pc < next_stub && ti->entered) {
        const u32 offset = (pc - NCE_STUB_BASE) % STUB_SIZE;
        if (offset == 0 || offset == PREFIX_AT || offset == PREFIX_AT + 4 ||
            offset == PREFIX_AT + PREFIX_INSN) {
            if (offset == PREFIX_AT + 4) {
                uc->mc.r[13] += 4;
            }
            pc = *(const u32*)(pc - offset + STUB_RETURN) - 4;
            uc->mc.r[15] = pc;
        }
    }

    // The breakpoint of a trap stub (patch_conditional_trap) is the program's, at the
    // instruction the stub stands for
    u32 from_trap_stub = 0;
    if ((sig == SIGTRAP || sig == SIGILL) && pc >= next_trap && pc < NCE_STUB_END && ti->entered) {
        pc = *(const u32*)(pc + 4);
        uc->mc.r[15] = pc;
        from_trap_stub = 1;
    }

    if (!ti->entered) {
        if (sig != SIG_ENTER) {
            if (sig == SIG_PREEMPT) {
                return;
            }
            fail("nce: fault before the program ran, signal", (u32)sig);
        }
        ti->entered = 1;
        load_guest(core, ti, uc);
        return;
    }
    if (pc >= NCE_GUEST_TOP || pc < NCE_GUEST_BOTTOM) {
        // Only the runner's own code runs up there and in the stubs, and nothing of it should
        // fault. A stub's call stops the run anyway, unless the runner answers it itself: the
        // next such call is handed over then (nce_svc_fast), and the emulator asks again should
        // none come.
        if (sig == SIG_PREEMPT || sig == SIG_ENTER) {
            if (sig == SIG_PREEMPT &&
                __atomic_load_n(&ctl->hand.preempt_command, __ATOMIC_ACQUIRE) ==
                    __atomic_load_n(&ctl->hand.command, __ATOMIC_ACQUIRE)) {
                ti->preempt_pending = 1;
            }
            return;
        }
        u32 s = (u32)sig;
        fail("nce: the runner faulted at", pc ^ (s << 24));
    }

    u32 reason = NCE_STOP_UNDEFINED;
    u32 arg = 0;
    u32 arg2 = 0;
    switch (sig) {
    case SIG_PREEMPT:
        // One for an earlier run, still pending when that ended another way, is not for this one
        if (__atomic_load_n(&ctl->hand.preempt_command, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&ctl->hand.command, __ATOMIC_ACQUIRE)) {
            return;
        }
        reason = NCE_STOP_PREEMPT;
        break;
    case SIG_ENTER:
        return;
    case SIGSYS: {
        // The filter turned the call away before the kernel looked at it: the program counter is
        // behind the instruction
        const int thumb = (uc->mc.cpsr & 0x20u) != 0;
        if (thumb) {
            const u16 insn = *(const volatile u16*)(pc - 2);
            if ((insn & 0xFF00u) == 0xDF00u) {
                reason = NCE_STOP_SVC;
                arg = insn & 0xFFu;
            } else {
                arg = insn;
            }
        } else {
            const u32 insn = *(const volatile u32*)(pc - 4);
            if ((insn & 0x0F000000u) == 0x0F000000u) {
                reason = NCE_STOP_SVC;
                arg = insn & 0x00FFFFFFu;
                // From the next time on through a stub, without a signal
                patch_site(core, pc - 4, insn);
            } else {
                arg = insn;
            }
        }
        if (reason == NCE_STOP_SVC && !ti->preempt_pending &&
            answer_in_runner(core, ti, arg, &uc->mc.r[0], &uc->mc.r[1])) {
            return;
        }
        arg2 = si->field1;
        break;
    }
    case SIGSEGV:
    case SIGBUS:
        reason = NCE_STOP_FAULT;
        arg = si->field0;
        arg2 = (u32)sig;
        if (sig == SIGSEGV && (uc->mc.cpsr & 0x20u) == 0) {
            // From the next time on without a fault, where it is an access the runner makes
            patch_access_site(pc, arg);
        }
        break;
    default:
        reason = NCE_STOP_UNDEFINED;
        arg2 = (u32)sig;
        if (uc->mc.cpsr & 0x20u) {
            arg = *(const volatile u16*)pc;
            break;
        }
        arg = *(const volatile u32*)pc;
        if (from_trap_stub) {
            // (the word that was there, not the branch that is)
            const struct Site* const slot = site_slot(pc);
            if (slot && slot->site == pc) {
                arg = slot->orig;
            }
        } else if (sig == SIGTRAP && (arg & 0x0FF000F0u) == 0x01200070u && (arg >> 28) < 0xEu) {
            // A breakpoint with a condition: a branch with it from now on, and nothing at all
            // where the condition does not hold
            patch_conditional_trap(pc, arg);
            if (!condition_holds(arg >> 28, uc->mc.cpsr)) {
                uc->mc.r[15] = pc + 4;
                return;
            }
        }
        break;
    }

    save_guest(core, uc);
    ctl->hand.stopped_in_stub = 0;
    ctl->hand.stop_reason = reason;
    ctl->hand.stop_arg = arg;
    ctl->hand.stop_arg2 = arg2;
    // What runs next may be another core's program
    core = wait_command(publish_stop(ti));
    ti->core = core;
    load_guest(core, ti, uc);
}

static void install_handlers(void) {
    struct ksigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.handler = on_signal;
    sa.flags = SA_SIGINFO | SA_ONSTACK | SA_RESTORER;
    sa.restorer = nce_restorer;
    // Nothing interrupts a stop: everything is blocked while the handler runs
    sa.mask[0] = 0xFFFFFFFFu;
    sa.mask[1] = 0xFFFFFFFFu;
    const int signals[] = {SIGILL, SIGTRAP, SIGBUS, SIGFPE, SIGSEGV, SIGSYS, SIG_ENTER, SIG_PREEMPT};
    for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
        if (sys4(NR_rt_sigaction, signals[i], &sa, 0, 8) != 0) {
            fail("nce: sigaction refused for", (u32)signals[i]);
        }
    }
}

static void* map_anonymous(u32 size, u32 alignment) {
    const u32 asked = size + alignment;
    long m = sys6(NR_mmap2, 0, (long)asked, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                  0);
    if ((u32)m >= 0xFFFFF000u) {
        fail("nce: no memory for a stack", (u32)-m);
    }
    const u32 aligned = ((u32)m + alignment - 1) & ~(alignment - 1);
    return (void*)aligned;
}

/// The thread that runs the programs of all cores, one at a time as the emulator asks
static void core_main(u32 index) {
    // Its signal stack, with what the handler needs at its bottom
    u8* alt = map_anonymous(ALT_STACK_SIZE, ALT_STACK_SIZE);
    struct ThreadInfo* ti = (struct ThreadInfo*)alt;
    ti->magic = THREAD_MAGIC;
    ti->index = index;
    ti->core = &ctl->cores[0];
    ti->entered = 0;
    ti->tid = (u32)sys0(NR_gettid);
    ti->tls = 0xFFFFFFFFu;
    // Once in the program the thread never comes back here: its stack is free for the stubs'
    // calls from a little below this frame on
    u32 here;
    ti->stack_top = ((u32)&here - 256u) & ~15u;
    struct stack32 ss = {(u32)(alt + 64), 0, ALT_STACK_SIZE - 64};
    if (sys2(NR_sigaltstack, &ss, 0) != 0) {
        fail("nce: no signal stack", index);
    }
    if (ctl->cpu_mask != 0) {
        u32 mask[2] = {ctl->cpu_mask, 0};
        sys3(NR_sched_setaffinity, 0, sizeof(mask), mask);
    }
    if (ctl->thread_nice != 0) {
        // (this thread only; refused where the system does not allow it, and then as it was)
        sys3(NR_setpriority, PRIO_PROCESS, 0, ctl->thread_nice);
    }
    __atomic_store_n(&ctl->hand.thread_id, ti->tid, __ATOMIC_SEQ_CST);

    ti->core = wait_command(__atomic_load_n(&ctl->hand.status, __ATOMIC_ACQUIRE));
    // Into the program: the handler of this signal returns into it
    u32 none[2] = {0, 0};
    sys4(NR_rt_sigprocmask, SIG_SETMASK, none, 0, 8);
    sys3(NR_tgkill, runner_pid, ti->tid, SIG_ENTER);
    fail("nce: a core came back from the program", index);
}

void nce_thread_start(u32 index) {
    core_main(index);
}

static void start_core(u32 index) {
    u8* stack = map_anonymous(THREAD_STACK_SIZE, 16);
    u32* top = (u32*)(stack + THREAD_STACK_SIZE);
    top -= 2;
    top[0] = index;
    top[1] = 0;
    const long tid = nce_clone(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                                   CLONE_SYSVSEM,
                               top);
    if (tid <= 0) {
        fail("nce: no thread for a core", (u32)-tid);
    }
}

// ---- The emulated address space -------------------------------------------------------------

static void cache_flush(u32 address, u32 length) {
    // Page by page, and only where something is mapped
    u32 page = address / NCE_PAGE_SIZE;
    const u32 end = (address + length + NCE_PAGE_SIZE - 1) / NCE_PAGE_SIZE;
    while (page < end) {
        if (!page_mapped(page)) {
            page++;
            continue;
        }
        u32 run = page;
        while (run < end && page_mapped(run)) {
            run++;
        }
        u32 from = page * NCE_PAGE_SIZE;
        u32 to = run * NCE_PAGE_SIZE;
        if (from < address) {
            from = address;
        }
        if (to > address + length) {
            to = address + length;
        }
        sys3(NR_ARM_cacheflush, from, to, 0);
        page = run;
    }
}

/// Shows the backing's pages again at a page the runner made its own, as the emulator mapped it:
/// what was patched there is gone, its calls are caught by the filter again
static void unprivatize(u32 page) {
    const u32 info = page_info[page];
    if (!(info & PI_PRIVATE)) {
        return;
    }
    const u32 prot = PROT_READ | PROT_EXEC | ((info & PI_WRITABLE) ? PROT_WRITE : 0u);
    sys6(NR_mmap2, (long)(page * NCE_PAGE_SIZE), NCE_PAGE_SIZE, (long)prot, MAP_SHARED | MAP_FIXED,
         backing_fd, (long)(info & PI_BACKING_PAGE));
    page_info[page] = info & ~PI_PRIVATE;
}

static int apply_op(const struct NceOp* op) {
    const u32 address = op->address;
    const u32 length = op->length;
    switch (op->type) {
    case NCE_OP_MAP: {
        if (address < NCE_GUEST_BOTTOM || address >= NCE_GUEST_TOP || length > NCE_GUEST_TOP ||
            address + length > NCE_GUEST_TOP) {
            return 0;
        }
        const u32 writable = (op->flags & NCE_OP_FLAG_WRITABLE) != 0;
        const u32 prot = PROT_READ | PROT_EXEC | (writable ? PROT_WRITE : 0u);
        const long m = sys6(NR_mmap2, (long)address, (long)length, (long)prot,
                            MAP_SHARED | MAP_FIXED, backing_fd, (long)(op->backing_offset >> 12));
        if ((u32)m != address) {
            return -1;
        }
        mark_pages(address, length, op->backing_offset, PI_MAPPED | (writable ? PI_WRITABLE : 0u));
        return 0;
    }
    case NCE_OP_UNMAP: {
        if (address < NCE_GUEST_BOTTOM || address >= NCE_GUEST_TOP) {
            return 0;
        }
        u32 len = length;
        if (len > NCE_GUEST_TOP - address) {
            len = NCE_GUEST_TOP - address;
        }
        sys6(NR_mmap2, (long)address, (long)len, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
        mark_pages(address, len, 0, 0);
        return 0;
    }
    case NCE_OP_INVALIDATE: {
        // The emulator changed code (a module loaded, a cheat): pages the runner made its own go
        // back to the backing, which has the change
        const u32 end = address + length < NCE_GUEST_TOP ? address + length : NCE_GUEST_TOP;
        for (u32 page = address / NCE_PAGE_SIZE; page * NCE_PAGE_SIZE < end; page++) {
            unprivatize(page);
        }
        cache_flush(address, length);
        return 0;
    }
    case NCE_OP_RESET:
        sys6(NR_mmap2, NCE_GUEST_BOTTOM, NCE_GUEST_TOP - NCE_GUEST_BOTTOM, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
        memset(page_info, 0, (NCE_GUEST_TOP / NCE_PAGE_SIZE) * sizeof(page_info[0]));
        // (What is known of replaced words stays: each is only put back where the word it
        // replaced still is, and a supervisor call keeps its stub)
        return 0;
    case NCE_OP_REPLACE:
        // The emulator found an instruction this host only runs by way of its kernel, and what
        // does the same here (in `length` the word that is there, in `backing_offset` the one to
        // run in its place)
        if (replace_word(address, length, op->backing_offset, 0)) {
            ctl->words_replaced++;
        }
        return 0;
    case NCE_OP_QUIT:
        __atomic_store_n(&ctl->runner_state, NCE_RUNNER_FAILED, __ATOMIC_SEQ_CST);
        sys1(NR_exit_group, 0);
        return 0;
    default:
        return -1;
    }
}

// ---- Start ------------------------------------------------------------------------------------

struct sock_filter {
    u16 code;
    u8 jt;
    u8 jf;
    u32 k;
};
struct sock_fprog {
    u16 len;
    u16 pad;
    const struct sock_filter* filter;
};

static void install_filter(void) {
    // A call made from the emulated program's code is turned away to SIGSYS; the runner's own
    // pass
    static const struct sock_filter filter[] = {
        {0x20, 0, 0, 4},                         // ld arch
        {0x15, 0, 3, AUDIT_ARCH_ARM},            // jeq ARM, else allow
        {0x20, 0, 0, 8},                         // ld instruction_pointer (low word)
        {0x35, 1, 0, NCE_GUEST_TOP},             // jge GUEST_TOP: allow
        {0x06, 0, 0, SECCOMP_RET_TRAP},          // ret trap
        {0x06, 0, 0, SECCOMP_RET_ALLOW},         // ret allow
    };
    static const struct sock_fprog prog = {sizeof(filter) / sizeof(filter[0]), 0, filter};
    sys5(NR_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    const long r = sys5(NR_prctl, PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0);
    if (r != 0) {
        fail("nce: no seccomp filter", (u32)-r);
    }
    ctl->features |= NCE_FEATURE_HAS_SECCOMP;
}

static void probe_fpscr(void) {
    u32 old, got;
    __asm__ volatile(".fpu vfpv3\n\tvmrs %0, fpscr" : "=r"(old));
    __asm__ volatile(".fpu vfpv3\n\tvmsr fpscr, %0" ::"r"(old | 0x00010000u));
    __asm__ volatile(".fpu vfpv3\n\tvmrs %0, fpscr" : "=r"(got));
    __asm__ volatile(".fpu vfpv3\n\tvmsr fpscr, %0" ::"r"(old));
    if ((got & 0x00370000u) == 0) {
        ctl->features |= NCE_FEATURE_FPSCR_LEN_IGNORED;
    }
}

void nce_main(void) {
    runner_pid = (u32)sys0(NR_getpid);
    // Gone with the emulator
    sys2(NR_prctl, PR_SET_PDEATHSIG, SIGKILL);
    if (sys0(NR_getppid) == 1) {
        sys1(NR_exit_group, 1);
    }
    sys2(NR_prctl, PR_SET_NAME, "azahar-nce");

    // Before anything is put there: the emulated address space is the runner's lower gigabyte,
    // with the stubs for supervisor calls below where the emulator maps
    long m = sys6(NR_mmap2, NCE_STUB_BASE, NCE_GUEST_TOP - NCE_STUB_BASE, PROT_NONE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    if ((u32)m != NCE_STUB_BASE) {
        sys1(NR_exit_group, 2);
    }
    m = sys6(NR_mmap2, NCE_STUB_BASE, NCE_STUB_END - NCE_STUB_BASE,
             PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    stubs_usable = (u32)m == NCE_STUB_BASE;
    m = sys6(NR_mmap2, 0, NCE_CONTROL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, NCE_FD_CONTROL, 0);
    if ((u32)m >= 0xFFFFF000u || (u32)m < NCE_GUEST_TOP) {
        sys1(NR_exit_group, 3);
    }
    ctl = (struct NceControl*)m;
    if (ctl->magic != NCE_MAGIC || ctl->version != NCE_VERSION) {
        fail("nce: the emulator speaks another version", ctl->version);
    }
    if (ctl->num_cores == 0 || ctl->num_cores > NCE_MAX_CORES) {
        fail("nce: cores", ctl->num_cores);
    }
    // All of the runner's threads on the processors the emulator chose for it (where only some of
    // the host's run 32-bit code, those that do): this one, which serves the emulator's changes of
    // the address space, and the threads made from it, which take it over
    if (ctl->cpu_mask != 0) {
        u32 mask[2] = {ctl->cpu_mask, 0};
        sys3(NR_sched_setaffinity, 0, sizeof(mask), mask);
    }
    // Descriptors the emulator had open come along with the start: only the two stay
    for (int fd = 0; fd < 1024; fd++) {
        if (fd != NCE_FD_CONTROL && fd != NCE_FD_BACKING && fd != 2) {
            sys1(NR_close, fd);
        }
    }
    // Stores beside what the renderer keeps (NceWatch): the emulator's table of them, and a
    // second view of the backing to make them through
    if (ctl->watch.guard_offset != 0 && ctl->watch.guard_pages != 0 && ctl->backing_size != 0 &&
        ctl->backing_size <= ALIAS_END - ALIAS_BASE) {
        const long table = sys6(NR_mmap2, 0, (long)(ctl->watch.guard_pages * 16u), PROT_READ,
                                MAP_SHARED, backing_fd, (long)(ctl->watch.guard_offset >> 12));
        const long view = sys6(NR_mmap2, ALIAS_BASE, (long)ctl->backing_size,
                               PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE,
                               backing_fd, 0);
        if ((u32)table < 0xFFFFF000u && (u32)view == ALIAS_BASE) {
            guard = (const volatile u32*)table;
            alias = (u8*)ALIAS_BASE;
            if (ctl->watch.edge_offset != 0) {
                const long slots = sys6(NR_mmap2, 0, (long)(NCE_EDGE_SLOTS * 40u), PROT_READ,
                                        MAP_SHARED, backing_fd, (long)(ctl->watch.edge_offset >> 12));
                if ((u32)slots < 0xFFFFF000u) {
                    edges = (const volatile u32*)slots;
                }
            }
        } else if ((u32)view < 0xFFFFF000u) {
            sys2(NR_munmap, view, (long)ctl->backing_size);
        }
    }
    ctl->runner_pid = runner_pid;
    ctl->counter_frequency = counter_frequency();
    counts_per_us = ctl->counter_frequency / 1000000u;
    if (counts_per_us == 0) {
        counts_per_us = 1;
    }
    {
        // What a read of the timer costs here
        const u64 t0 = counter();
        u64 last = t0;
        for (int i = 0; i < 2000; i++) {
            last = counter();
        }
        counter_read_counts = (u32)((last - t0) / 2000u);
        ctl->hand.counter_read_ns =
            (u32)((last - t0) * 1000u / counts_per_us / 2000u);
        // How fast a command is watched for: the loop of wait_command, on a word that stays
        const u64 w0 = counter();
        volatile u32 word = 0;
        for (u32 left = 200000; left != 0; left--) {
            if (__atomic_load_n(&word, __ATOMIC_ACQUIRE) != 0) {
                break;
            }
            relax();
        }
        const u64 took = counter() - w0;
        const u32 took_us = (u32)(took / counts_per_us);
        if (took_us != 0) {
            watch_rounds_per_us = 200000u / took_us;
        }
    }

    probe_fpscr();
    install_handlers();
    install_filter();
    start_core(0);
    // Ready once the thread for the programs is there to be signalled
    while (__atomic_load_n(&ctl->hand.thread_id, __ATOMIC_ACQUIRE) == 0) {
        relax();
    }
    __atomic_store_n(&ctl->runner_state, NCE_RUNNER_READY, __ATOMIC_SEQ_CST);
    futex_wake(&ctl->runner_state);

    // Changes to the address space, as the emulator sends them
    u32 served = 0;
    for (;;) {
        const u32 request = __atomic_load_n(&ctl->ops_request, __ATOMIC_ACQUIRE);
        if (request == served) {
            futex_wait(&ctl->ops_request, served);
            if (sys0(NR_getppid) == 1) {
                sys1(NR_exit_group, 0);
            }
            continue;
        }
        const u32 count = ctl->ops_count < NCE_MAX_OPS ? ctl->ops_count : NCE_MAX_OPS;
        u32 failed = 0;
        lock_map();
        for (u32 i = 0; i < count; i++) {
            if (apply_op(&ctl->ops[i]) != 0) {
                failed++;
            }
        }
        unlock_map();
        ctl->ops_failed += failed;
        served = request;
        __atomic_store_n(&ctl->ops_done, served, __ATOMIC_SEQ_CST);
        futex_wake(&ctl->ops_done);
    }
}
