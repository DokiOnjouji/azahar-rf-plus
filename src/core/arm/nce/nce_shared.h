// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// What the emulator (a 64-bit process) and the runner (a 32-bit process that executes the
// emulated program's code on the host's processor as it is, see runner/runner.c) share: one
// piece of memory laid out as below, and the rules for it. Plain C, fixed widths, no pointers:
// both are built from this file.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NCE_MAGIC 0x3145434Eu // "NCE1"
#define NCE_VERSION 18u

/// The descriptors the runner is started with
#define NCE_FD_CONTROL 3
#define NCE_FD_BACKING 4

/// The emulated address space ends here: everything below belongs to the emulated program in
/// the runner, everything of the runner's own is above, except the stubs below
#define NCE_GUEST_TOP 0x40000000u
/// Where the emulator maps (the 3DS's processes begin at 0x00100000)
#define NCE_GUEST_BOTTOM 0x00100000u
/// Below that, the runner's stubs for supervisor calls (a branch from the program's code reaches
/// 32 MiB), and the lowest address the runner reserves
#define NCE_STUB_BASE 0x00010000u
#define NCE_STUB_END NCE_GUEST_BOTTOM
#define NCE_PAGE_SIZE 4096u

#define NCE_MAX_CORES 4
#define NCE_MAX_OPS 1024
#define NCE_CONTROL_SIZE 0x40000u

/// NceControl::runner_state
enum {
    NCE_RUNNER_STARTING = 0,
    NCE_RUNNER_READY = 1,
    NCE_RUNNER_FAILED = 2,
};

/// Why a core stopped running the emulated program (NceCore::stop_reason)
enum {
    NCE_STOP_NONE = 0,
    /// A supervisor call; stop_arg is its number. The program counter is behind it.
    NCE_STOP_SVC = 1,
    /// The emulator asked for it (a signal): the slice is over
    NCE_STOP_PREEMPT = 2,
    /// An access to memory that is not there for the program as it is here (not mapped, kept by
    /// the renderer, read-only): stop_arg is the address. The instruction has not run.
    NCE_STOP_FAULT = 3,
    /// An instruction the host does not run (undefined here, a breakpoint, ...). Not run.
    NCE_STOP_UNDEFINED = 4,
    /// A write to the floating-point status and control register that asks for short vectors,
    /// which the host does not have. The instruction has not run.
    NCE_STOP_VECTOR_MODE = 5,
};

/// NceOp::type
enum {
    /// `length` bytes of the backing from `backing_offset` on show at `address`; flags bit 0:
    /// writable
    NCE_OP_MAP = 1,
    /// Nothing is at `address` for `length` bytes any more
    NCE_OP_UNMAP = 2,
    /// The memory at `address` may have changed under code the runner made its own copy of
    NCE_OP_INVALIDATE = 3,
    /// Nothing is anywhere in the emulated address space any more
    NCE_OP_RESET = 4,
    /// The runner ends
    NCE_OP_QUIT = 5,
    /// The instruction word at `address`, where it is the one in `length`, is the one in
    /// `backing_offset` in the runner's own copy of its page from now on: an instruction the
    /// host only runs by way of its kernel, and what does the same there itself
    NCE_OP_REPLACE = 6,
};

#define NCE_OP_FLAG_WRITABLE 1u

struct NceOp {
    uint32_t type;
    uint32_t address;
    uint32_t length;
    uint32_t backing_offset;
    uint32_t flags;
};

/// NceControl::features, what the runner found the host to do
#define NCE_FEATURE_FPSCR_LEN_IGNORED 1u // short vector length written reads back as zero
#define NCE_FEATURE_HAS_SECCOMP 2u

/// How many thread handles the runner may know the ids of (NceControl::thread_handles)
#define NCE_THREAD_HANDLES 8

/**
 * Accesses to pages the renderer keeps something of. The emulator shows such a page readable
 * only, or not at all while the renderer holds something newer of it than memory has; but most
 * of what a game reads and writes there only shares the page with what the renderer keeps
 * (Xenoblade Chronicles 3D: 54,000 stores a second, six of them into it; Luigi's Mansion:
 * 420,000 loads and stores a second on one page), and each one came to the emulator by a fault.
 *
 * The emulator keeps a table in the backing (`guard_offset`, 0 for none): two 64-bit words for
 * each page of main memory (`fcram_pages` pages of the backing from `fcram_page` on) and then of
 * video memory, a bit for each 64-byte cell of the page, the lowest for the first, set in the
 * first word where a store has to be handed over and in the second where a load has to. The
 * runner has a load or store that faulted come through a stub; from then on it looks the cells
 * up itself and, where none is set, makes the access through a second, writable view of the
 * backing. A page that is not mapped is found by its address: main memory shows from its start
 * at `linear_address` and, all of it, at `new_linear_address`, video memory at `vram_address`.
 *
 * What the renderer keeps begins and ends anywhere, and a game's own data shares the first and
 * the last cell of it (Fire Emblem Awakening: 27,000 loads a second of the word in front of a
 * framebuffer). For such a cell the emulator has a slot in a second table (`edge_offset`,
 * NCE_EDGE_SLOTS slots, 0 for none): five 64-bit words, the cell's number (64 times its page in
 * the first table, plus the cell) plus one, two words of the emulator's own, and the bytes of the
 * cell, a bit each, a store has to be handed over for and those a load has to. A slot is found
 * from NCE_EDGE_HASH of the cell's number on, within NCE_EDGE_PROBES slots, the search ending at
 * a slot whose first word is 0. A cell whose bit is set and that has no slot is the emulator's
 * altogether.
 * The counts are the runner's, for reports.
 */
#define NCE_EDGE_SLOTS 8192u
#define NCE_EDGE_PROBES 16u
#define NCE_EDGE_HASH(cell) (((uint32_t)(cell) * 0x9E3779B1u) >> 19)
struct NceWatch {
    uint32_t guard_offset;
    uint32_t guard_pages;
    uint32_t fcram_page;
    uint32_t fcram_pages;
    uint32_t vram_page;
    uint32_t vram_pages;
    uint32_t linear_address;
    uint32_t linear_pages;
    uint32_t new_linear_address;
    uint32_t new_linear_pages;
    uint32_t vram_address;
    uint32_t edge_offset;
    uint32_t reserved0[4];

    /// Loads and stores that come through a stub, and those given back to the processor
    /// because they nearly always found plain memory
    uint32_t sites;
    uint32_t sites_dropped;
    /// Accesses made in the runner: to plain memory, stores and loads beside what the renderer
    /// keeps; and accesses handed over
    uint32_t plain;
    uint32_t stores_beside;
    uint32_t loads_beside;
    uint32_t handed;
    uint32_t reserved1[10];
};

/**
 * The hand-over of a run. The emulated cores take turns (the emulator runs one at a time), so one
 * thread of the runner runs the program of every core: it is never asleep when a core that runs
 * seldom gets its turn. `command` and `status` are counts: the emulator writes the core's
 * registers (NceCore), which core it is and what the runner answers calls from, adds one to
 * `command` and wakes the runner's thread, which runs the program from them; when that stops it
 * writes the registers back, says why, sets `status` to the command it served and wakes the
 * emulator. Only one side touches a core's block at a time.
 *
 * Laid out by who writes what and when, a cache line (64 bytes) at a time, since every line both
 * sides touch goes from one processor to the other and back, which is most of what a stop costs:
 * - what the emulator writes before a run (the runner reads it all through the run, for the
 *   calls it answers itself, and nobody writes it meanwhile);
 * - the clock, which the emulator writes all through a run (the runner reads it once, as the
 *   program starts, and for a tick count it answers);
 * - all the runner writes at a stop;
 * - what the runner writes at other times, which the emulator does not look at while it watches
 *   a run.
 *
 * Neither side reads the host's timer for a run. Some kernels do that read themselves for a
 * program (Qualcomm's for the Snapdragon 865: 120 to 250 ns a read, for 64-bit and 32-bit
 * programs alike, where the processor would take a few), and a wait for an event that follows
 * such a read does not wait, since the return from the kernel counts as one. Time here is
 * counted in rounds of the emulator's watch of a run instead: it watches without resting, a
 * round takes a few nanoseconds, and it writes their count into `clock` as it goes. The runner
 * reads that when the program starts and says so at the stop (`entered_at`); the stop's own
 * time is when the emulator sees it, so the runner does not read the clock a second time. The
 * emulator knows how long its rounds are (it times one run in many).
 */
struct NceHandover {
    uint32_t command; // futex
    /// The core whose program the run `command` is of
    uint32_t core;
    /// The command the slice-ending signal is meant for: one that arrives later is dropped
    uint32_t preempt_command;
    uint32_t reserved2;
    /// The clock when the emulator gave the command (the runner counts how long it took until
    /// the program ran, NceCore::resume_wait_sum)
    uint64_t command_at;
    /// Supervisor calls the runner answers itself in this run, without a stop (see
    /// answer_in_runner), from:
    /// - the running thread's id, 0 if not to be answered (GetThreadId of the current thread)
    /// - whether the handles in NceControl::thread_handles are of the process that runs
    ///   (GetThreadId of another handle)
    /// - the emulated tick count when the run starts, ticks per round of the clock and per
    ///   console cycle (both times 65536), and the time a stop adds to the run's measure, in
    ///   rounds of the clock (GetSystemTick: never more than the emulator counts later)
    uint32_t current_thread_id;
    uint32_t thread_handles_usable;
    uint64_t tick_base;
    uint32_t ticks_per_count_q16;
    uint32_t ticks_per_cycle_q16;
    uint32_t stop_overhead_counts;
    uint32_t reserved3[3];

    /// The time, in rounds of the emulator's watch of all runs so far: it only moves while a
    /// program runs
    uint64_t clock;
    uint32_t reserved4[14];

    uint32_t status; // futex
    /// Why the run stopped (NCE_STOP_*) and what with
    uint32_t stop_reason;
    uint32_t stop_arg;
    uint32_t stop_arg2;
    /// Whether the stop came through a stub (1) or a signal (0): what the stop cost the measured
    /// program time differs
    uint32_t stopped_in_stub;
    /// The floating-point status register at the stop (also with the core's registers)
    uint32_t stop_fpscr;
    /// The clock when the runner last read it before the program of this run ran
    uint64_t entered_at;
    uint32_t runner_waiting;
    uint32_t reserved0[7];

    /// The runner's thread that runs the programs, for the signal that ends a slice
    uint32_t thread_id;
    /// How fast that thread's processor ran when last measured (every 256th wait for a command):
    /// steps of a loop that takes one cycle a step, per tick of the generic timer, times 256.
    /// The time a program ran says how much it did only together with this.
    uint32_t speed_q8;
    /// What that thread has cost so far, as the kernel counts it: page faults it took, its time
    /// in the program and in the kernel in milliseconds, and how often it was taken off its
    /// processor for another thread
    uint32_t usage_faults;
    uint32_t usage_user_ms;
    uint32_t usage_kernel_ms;
    uint32_t usage_switches;
    /// How often the thread has waited for an event at rest so far (ten thousand times a second
    /// at the most if the waits wait), how often it then went to sleep, and what one read of the
    /// generic timer costs it, in nanoseconds (measured once at the start)
    uint32_t rests_done;
    uint32_t sleeps_done;
    uint32_t counter_read_ns;
    uint32_t reserved1[7];
};

/**
 * One emulated core: its registers while the emulator has them, and the runner's counts for it.
 * By cache lines too: the sixteen registers (which go to and fro at each stop), the rest of the
 * registers (which the emulator touches only when it switches threads), what the runner counts
 * for the calls it answers (which the emulator reads at each stop: on a line of its own, so that
 * it only moves when there were such calls), and counts for reports.
 */
struct NceCore {
    uint32_t regs[16];

    uint32_t cpsr;
    uint32_t fpscr;
    /// The two thread registers of coprocessor 15 (c13, c0, 3 read-only and c13, c0, 2)
    uint32_t tpidr_uro;
    uint32_t tpidr_urw;
    uint64_t vfp[32];
    uint32_t reserved0[12];

    /// Console cycles the calls answered in the runner cost, in all so far (the emulator counts
    /// what was added since it last looked), and how many calls
    uint32_t answered_cycles;
    uint32_t answered_calls;
    uint32_t reserved1[14];

    /// Supervisor calls that came through a stub (no signal), and sites patched to one, so far
    uint32_t stub_calls;
    uint32_t sites_patched;
    /// How long it took from the emulator's command until the program ran, in rounds of the
    /// clock (resume_wait_sum over resumes)
    uint32_t resumes;
    uint32_t reserved2;
    uint64_t resume_wait_sum;
    uint32_t reserved3[26];
};

/// (runner_asm.S keeps these offsets too)
#define NCE_CORE_SIZE 576
#define NCE_CORE_REGS 0
#define NCE_CORE_CPSR 64
#define NCE_CORE_FPSCR 68
#define NCE_CORE_TPIDR_URW 76
#define NCE_CORE_VFP 80

struct NceControl {
    uint32_t magic;
    uint32_t version;
    uint32_t runner_state; // futex
    uint32_t features;
    uint32_t num_cores;
    uint32_t backing_size;
    /// The runner's process id as it sees it
    uint32_t runner_pid;
    /// The host processors the runner's thread for the programs may run on (bit per processor),
    /// 0 for any
    uint32_t cpu_mask;
    /// How many instruction words the runner has replaced at the emulator's word (NCE_OP_REPLACE)
    uint32_t words_replaced;
    /// Ticks a second of the host's generic timer, as the runner reads it
    uint32_t counter_frequency;
    /// The priority the runner gives its thread for the programs (as `nice` has it)
    int32_t thread_nice;
    /// How that thread waits for the next command: watching for it for so many microseconds
    /// (most come within a few), then at rest for so many waits for an event (each ends when
    /// the command is written, or after 100 us at the latest), then asleep in the kernel
    uint32_t watch_us;
    uint32_t rest_rounds;
    /// The emulator is about to wait for so many microseconds itself (`nap_seq` counts the times
    /// it said so): the thread, if it is at rest, sleeps in the kernel for a little less
    uint32_t nap_seq;
    uint32_t nap_us;
    uint32_t reserved1[1];

    struct NceHandover hand;

    /// Thread handles of one process and the ids of their threads, as the emulator's kernel
    /// answered GetThreadId for them (handle 0: none). The runner answers from them for a core
    /// whose block says they are of its process; the emulator empties them when a handle closes.
    uint32_t thread_handles[NCE_THREAD_HANDLES][2];

    struct NceWatch watch;

    struct NceCore cores[NCE_MAX_CORES];

    /// Changes to the emulated address space: the emulator fills `ops`, sets `ops_count`, adds
    /// one to `ops_request` and wakes the runner's main thread, which carries them out in order
    /// and sets `ops_done` to the request it served.
    uint32_t ops_request; // futex
    uint32_t ops_done;    // futex
    uint32_t ops_count;
    uint32_t ops_failed;
    struct NceOp ops[NCE_MAX_OPS];

    /// Why the runner gave up, if it did
    char message[256];
};

#ifdef __cplusplus
} // extern "C"
#endif
