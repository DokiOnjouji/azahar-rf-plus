// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/arm/nce/nce_shared.h"

namespace Core::NCE {

/// How a run of a core ended. Times are in rounds of the clock the two sides share
/// (NceHandover::clock; Host::NsPerCount says how long one is now).
struct Stop {
    std::uint32_t reason = NCE_STOP_NONE;
    std::uint32_t arg = 0;
    std::uint32_t arg2 = 0;
    /// From the start of the run to its end
    std::uint64_t elapsed_counts = 0;
    /// Of that, the program's time: from when the runner read the clock for it, before it
    /// returned into the program, to when the stop was seen here
    std::uint64_t guest_counts = 0;
    /// The stop came through a stub, not a signal (much less of the stop is in guest_counts)
    bool via_stub = false;
    /// The floating-point status register at the stop
    std::uint32_t fpscr = 0;
    /// Console cycles of the calls the runner answered itself on this core, in all so far
    std::uint32_t answered_cycles = 0;
    /// The runner is gone: nothing in the core block is to be trusted beyond what was there
    /// before the run
    bool dead = false;
};

/// What the runner answers supervisor calls from by itself in a run (NceHandover has the same):
/// nothing, as it is here
struct Answers {
    /// The running thread's id, 0 if GetThreadId of the calling thread is not to be answered
    std::uint32_t current_thread_id = 0;
    /// Whether the thread handles noted (Host::NoteThreadHandle) are of the process that runs
    bool thread_handles_usable = false;
    /// For GetSystemTick: the emulated tick count when the run starts, and emulated ticks for a
    /// round of the clock and for a console cycle (0 ticks for a round: not answered)
    std::uint64_t tick_base = 0;
    double ticks_per_count = 0.0;
    double ticks_per_cycle = 0.0;
    /// What a stop adds to the time measured for the program, in rounds of the clock
    std::uint32_t stop_overhead_counts = 0;
};

/**
 * The emulator's side of the runner (runner/runner.c): starts it, keeps the memory both share,
 * tells it of changes to the emulated address space and runs its cores. Knows nothing of the
 * emulator: what it is told to map is a stretch of the descriptor it was started with.
 */
class Host {
public:
    struct Options {
        std::string runner_path;
        /// The emulated system's memory: maps are stretches of it
        int backing_fd = -1;
        std::size_t backing_size = 0;
        std::uint32_t num_cores = 1;
        /// Host processors the runner's thread for the programs may run on (bit per processor),
        /// 0 for any
        std::uint32_t cpu_mask = 0;
        /// How long the emulator rests for the runner to carry out changes of the address space,
        /// at the least, before it sleeps in the kernel
        std::uint32_t spin_us = 50;
        /// How the runner waits for the next run: watching for it this long, then at rest (its
        /// processor idle) for this many waits for an event, then asleep in the kernel. A wait
        /// for an event ends after 100 us at the latest, and sooner whenever anything else on
        /// the processor makes one (an interrupt, a write near the command word): tens of
        /// thousands a second in a game.
        std::uint32_t watch_us = 10;
        std::uint32_t rest_rounds = 20'000;
        /// The priority of the runner's thread for the programs (as `nice` has it): it works for
        /// a fraction of the time and is waited for whenever it does not get its processor
        std::int32_t thread_nice = -10;
        /// The table that says which stores into pages shown readable only have to be handed
        /// over (NceWatch), and where main and video memory are in the backing; no table: 0
        std::uint64_t guard_offset = 0;
        std::uint64_t guard_pages = 0;
        /// The table of the cells that are the emulator's only in part (NceWatch), NCE_EDGE_SLOTS
        /// slots; none: 0
        std::uint64_t edge_offset = 0;
        std::uint64_t fcram_offset = 0;
        std::uint64_t fcram_size = 0;
        std::uint64_t vram_offset = 0;
        std::uint64_t vram_size = 0;
        /// Where main memory (from its start; then all of it) and video memory show in the
        /// emulated address space
        std::uint32_t linear_address = 0;
        std::uint32_t linear_size = 0;
        std::uint32_t new_linear_address = 0;
        std::uint32_t new_linear_size = 0;
        std::uint32_t vram_address = 0;
    };

    /// Starts the runner and waits until it is ready. Null, with the reason in `error`, if it
    /// cannot run here.
    static std::unique_ptr<Host> Start(const Options& options, std::string& error);

    ~Host();

    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    NceCore& Core(std::uint32_t index) {
        return control->cores[index];
    }

    std::uint32_t Features() const {
        return control->features;
    }

    /// Ticks a second of the host's generic timer, as the runner reads it
    std::uint32_t CounterFrequency() const {
        return control->counter_frequency;
    }

    /// The host's generic timer now, and what a tick of it is. Not for every run: where the
    /// kernel does the read for the program it takes a fifth of a microsecond.
    static std::uint64_t TimerNow();
    double TimerNsPerCount() const {
        return timer_ns_per_count;
    }
    /// How long a round of the clock a run is timed by is at present (the processor's clock
    /// changes), and the other way round
    double NsPerCount() const {
        return ns_per_count;
    }
    double CountsPerNs() const {
        return counts_per_ns;
    }

    /// What the runner said when it gave up, if it did
    std::string Message() const;

    /// Changes to the emulated address space. Kept until Flush, unless a core is running: then
    /// at once, so that the program sees them as soon as the emulator does. From any thread.
    void Map(std::uint32_t address, std::uint64_t backing_offset, std::uint32_t length,
             bool writable);
    void Unmap(std::uint32_t address, std::uint32_t length);
    void Invalidate(std::uint32_t address, std::uint32_t length);
    void Reset();
    /// The instruction word `was` at `address` is `word` in the runner's copy of the code from
    /// now on (where `was` is still there)
    void Replace(std::uint32_t address, std::uint32_t was, std::uint32_t word);
    std::uint32_t WordsReplaced() const {
        return control->words_replaced;
    }

    /// Hands the runner the changes kept so far and waits until they are in place. False if the
    /// runner is gone or refused one.
    bool Flush();

    /// Runs the core from the registers in its block until it stops, or for about `budget_ns`
    /// of host time, after which it is told to stop. The calling thread watches the run without
    /// resting: the stop is seen at once, its rounds are the clock the run is timed by, and the
    /// system sees the thread at work for as long as the program runs.
    Stop Run(std::uint32_t index, std::uint64_t budget_ns, const Answers& answers = {});

    /// Ends the core's current run soon, if it is running. From any thread.
    void Preempt(std::uint32_t index);

    /// The thread that runs the cores is about to wait for `us` microseconds: the runner's
    /// thread, if it is at rest, sleeps in the kernel for a little less, and is at rest again
    /// when this one is back. From that thread, between runs.
    void Nap(std::uint32_t us);

    bool IsRunning(std::uint32_t index) const {
        return running_core.load(std::memory_order_acquire) == index;
    }

    /// Whether the runner is still there
    bool Alive();

    std::uint32_t FailedOps() const {
        return control->ops_failed;
    }

    /// Whether the runner's thread for the programs is asleep in the kernel (it rested its time
    /// out without a run)
    bool RunnerAsleep() const;

    /// How fast the processor of the runner's thread for the programs ran when it last measured
    /// it, in cycles a nanosecond (its clock in GHz); 0 before the first measure
    double RunnerSpeed() const;

    /// What one read of the host's timer costs the runner, in nanoseconds (a few where the
    /// processor does it, hundreds where the kernel does it for a 32-bit program), and how often
    /// its thread has gone round its rest so far
    std::uint32_t RunnerCounterReadNs() const {
        return control->hand.counter_read_ns;
    }
    /// Checking aid: ends the runner as a crash would (it is found gone at the next run)
    void EndRunnerForTest();
    /// How often the runner's thread has waited for an event at rest, and gone to sleep, so far
    std::uint32_t RunnerRests() const {
        return control->hand.rests_done;
    }
    std::uint32_t RunnerSleeps() const {
        return control->hand.sleeps_done;
    }

    /// What that thread and the changes to the emulated address space have cost so far, for
    /// reports (the differences between two of them)
    struct Usage {
        std::uint32_t faults = 0;
        std::uint32_t user_ms = 0;
        std::uint32_t kernel_ms = 0;
        std::uint32_t switches = 0;
        std::uint32_t rests = 0;
        std::uint32_t sleeps = 0;
        /// Accesses beside what the renderer keeps: see NceWatch
        std::uint32_t store_sites = 0;
        std::uint32_t store_sites_dropped = 0;
        std::uint32_t stores_plain = 0;
        std::uint32_t stores_beside = 0;
        std::uint32_t loads_beside = 0;
        std::uint32_t stores_handed = 0;
        std::uint64_t maps = 0;
        std::uint64_t unmaps = 0;
        std::uint64_t pages = 0;
        std::uint64_t flushes = 0;
        /// In ticks of the host's generic timer
        std::uint64_t flush_time = 0;
    };
    Usage GetUsage() const;

    /// The id the emulator's kernel gave for a thread handle, for the runner to answer with from
    /// now on. `owner` says whose handles they are and until when (a number that changes when a
    /// handle of that process closes): a handle of another owner drops those kept.
    void NoteThreadHandle(std::uint64_t owner, std::uint32_t handle, std::uint32_t id);
    /// Whether the handles kept are of `owner`
    bool ThreadHandlesOf(std::uint64_t owner) const {
        return owner == handles_owner;
    }

private:
    Host() = default;

    void Queue(const NceOp& op);
    bool FlushLocked();
    void SendPreempt(std::uint32_t command);
    /// What a round of the clock takes: kept up with the time and rounds of a run that was
    /// timed, if it was long enough to say, and otherwise, every so many runs, with a watch of
    /// nothing made for it (a few microseconds)
    static constexpr std::uint64_t CALIBRATION_ROUNDS = 4000;
    static constexpr std::uint32_t CALIBRATE_EVERY = 1024;
    void Calibrate();
    void KeepRoundTime(std::uint64_t timer_counts, std::uint64_t rounds_made, double weight);

    NceControl* control = nullptr;
    int pid = -1;
    bool dead = false;
    /// As waitpid gave it, once the runner has ended
    int exit_status = 0;
    std::mutex ops_mutex;
    std::vector<NceOp> pending;
    /// Whether `pending` holds anything, to be seen without the lock
    std::atomic<bool> has_pending{false};
    /// The core whose program runs now (one at a time)
    static constexpr std::uint32_t NO_CORE = ~0u;
    std::atomic<std::uint32_t> running_core{NO_CORE};
    std::uint64_t spin_ns = 50'000;
    /// A nap was asked for and not yet taken back
    bool napping = false;
    std::atomic<std::uint64_t> count_maps{0};
    std::atomic<std::uint64_t> count_unmaps{0};
    std::atomic<std::uint64_t> count_pages{0};
    std::atomic<std::uint64_t> count_flushes{0};
    std::atomic<std::uint64_t> count_flush_time{0};
    /// The clock both sides time a run by: the rounds this side has watched runs for, so far;
    /// how long one is at present; and how many runs there were (one in 64 is timed)
    std::uint64_t clock = 0;
    double counts_per_ns = 0.4;
    double ns_per_count = 2.5;
    std::uint32_t runs = 0;
    std::uint32_t runs_since_calibration = 0;
    bool first_calibration = true;
    /// The host's generic timer: what a tick is, and what a read of it costs, in its ticks
    double timer_ns_per_count = 1.0;
    std::uint64_t timer_read_counts = 0;
    std::uint64_t handles_owner = 0;
    std::uint32_t handles_next = 0;
};

} // namespace Core::NCE
