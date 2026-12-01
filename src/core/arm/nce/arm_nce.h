// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include "core/arm/arm_interface.h"
#include <unordered_map>
#include "core/arm/nce/nce_host.h"
#include "core/hle/kernel/svc.h"

struct NceCore;

namespace Memory {
class MemorySystem;
struct PageTable;
} // namespace Memory

namespace Core {

class ARM_Dynarmic;
class ExclusiveMonitor;
class System;

namespace NCE {
class Session;
}

/**
 * Runs the emulated program's code on the host's processor as it is (native code execution),
 * in the session's runner (NCE::Session): a 32-bit process, since the emulator is a 64-bit one.
 * Supervisor calls come back here and go to the emulated kernel as from the JIT. An instruction
 * the runner cannot run as the console would (an access to memory the emulator has to see, an
 * undefined one, floating-point short vectors) is run by the JIT on the same registers, and
 * should the runner end, the JIT runs the rest of the session.
 *
 * The registers are in the core's block of the memory shared with the runner, except while the
 * JIT has them (`jit_owns`).
 */
class ARM_Native final : public ARM_Interface {
public:
    ARM_Native(Core::System& system, Memory::MemorySystem& memory, u32 core_id,
               std::shared_ptr<Core::Timing::Timer> timer, Core::ExclusiveMonitor& monitor,
               NCE::Session& session);
    ~ARM_Native() override;

    void Run() override;
    void Step() override;

    void SetPC(u32 pc) override;
    u32 GetPC() const override;
    u32 GetReg(int index) const override;
    void SetReg(int index, u32 value) override;
    u32 GetVFPReg(int index) const override;
    void SetVFPReg(int index, u32 value) override;
    u32 GetVFPSystemReg(VFPSystemRegister reg) const override;
    void SetVFPSystemReg(VFPSystemRegister reg, u32 value) override;
    u32 GetCPSR() const override;
    void SetCPSR(u32 cpsr) override;
    u32 GetCP15Register(CP15Register reg) const override;
    void SetCP15Register(CP15Register reg, u32 value) override;

    void SaveContext(ThreadContext& ctx) override;
    void LoadContext(const ThreadContext& ctx) override;

    void PrepareReschedule() override;

    void ClearInstructionCache() override;
    void InvalidateCacheRange(u32 start_address, std::size_t length) override;
    void ClearExclusiveState() override;
    void SetPageTable(const std::shared_ptr<Memory::PageTable>& page_table) override;

    bool HasSingleInstructionBreakAccuracy() override {
        return false;
    }

protected:
    std::shared_ptr<Memory::PageTable> GetPageTable() const override;

private:
    ::NceCore& Block() const;

    /// The registers go to the JIT, or come back from it
    void GiveToJit();
    void TakeFromJit();
    /// One instruction by the JIT, from the registers the runner left
    void StepWithJit();
    /// The rest of the slice by the JIT
    void RunWithJit();
    /// The runner is gone or failed: the JIT runs from here on
    void GiveUp(const char* why);
    /// The code of the running process is dropped from the runner's processor's caches
    void InvalidateProcessCode();
    /// The program stopped at a load or store of memory that is not there for it as it is for the
    /// emulator (`fault_address`): makes the access as the instruction says, through the emulated
    /// memory's functions, and puts the program behind the instruction. False if the instruction
    /// is not one of the plain loads and stores (ARM: LDR/STR of a word, byte or halfword, LDRD,
    /// STRD, LDM, STM, and the floating-point ones); nothing has been changed then.
    bool EmulateAccess(u32 fault_address, bool& was_load);
    /// Has the runner replace, in its copy of the running process's code from `start` on, the
    /// instructions the host's kernel would run in the processor's stead (see
    /// SlowInstructionReplacement in arm_nce.cpp). Returns how many it found.
    u32 ReplaceSlowInstructions(u32 start, u32 size);
    /// What the runner needs to answer some supervisor calls itself, for a run (the emulated
    /// ticks for a round of the clock, and what a stop adds to the run's measure, in rounds)
    NCE::Answers PrepareAnswers(Core::Timing::Timer& timer, double ticks_per_count,
                                u32 overhead_counts);
    /// Emulated ticks for a nanosecond the program runs, with the runner's processor at the
    /// clock `speed` (in GHz, 0 if not yet measured)
    double TicksPerNs(double speed) const;
    void ReportCounts(u64 now);

    Core::System& system;
    Memory::MemorySystem& memory;
    NCE::Session& session;
    std::unique_ptr<ARM_Dynarmic> jit;
    Kernel::SVCContext svc_context;
    std::shared_ptr<Memory::PageTable> current_page_table;

    /// See the constants of the same names in arm_nce.cpp, which these are unless a profiling
    /// build's test sets them (NCE::Tunable)
    s64 jit_below_ticks;
    u64 min_native_ns;
    double ticks_per_ns;
    double ticks_per_ghz;
    /// The runner's count of the cycles of calls it answered, as last counted here
    u32 cycles_mark = 0;
    /// Whether the floating-point status register asks for short vectors (kept beside the
    /// register, which is in memory the runner's processor has)
    bool vector_mode = false;

    u32 fpexc = 0;
    bool jit_owns = false;
    bool native = true;
    bool code_changed = true;
    std::atomic<bool> halt{false};

    struct Counts {
        std::array<u32, 128> svc_by_number{};
        u64 stub_stops = 0;
        u64 jit_short = 0;
        /// Short slices by what came before them in the same Run: nothing, a slice's end, a
        /// supervisor call, a fault
        std::array<u64, 4> jit_short_after{};
        u64 jit_short_ticks = 0;
        u64 jit_short_time = 0;
        u64 prepare_time = 0;
        /// Calls of Run, and those of them that were timed with the host's timer
        u64 calls = 0;
        u64 timed_calls = 0;
        u64 ticks = 0;
        /// The runner's processor's clock at each run's end, in GHz
        double speed_sum = 0.0;
        double speed_min = 1e9;
        double speed_max = 0.0;
        /// (Times are in ticks of the host's generic timer, summed over the timed calls)
        u64 total_time = 0;
        u64 svc_time = 0;
        u64 jit_time = 0;
        u64 runs = 0;
        u64 svcs = 0;
        u64 preempts = 0;
        u64 faults = 0;
        u64 faults_emulated = 0;
        u64 undefined = 0;
        u64 jit_steps = 0;
        u64 jit_slices = 0;
        u64 vector_slices = 0;
        /// What the runs took and how much of it was the program's, in nanoseconds, from the
        /// clock the two sides share
        double guest_ns = 0.0;
        double elapsed_ns = 0.0;
        u32 last_fault_address = 0;
        u32 last_fault_pc = 0;
        u32 last_undefined = 0;
        /// Accesses made here for the program (EmulateAccess): loads and stores, and by what the
        /// page is to the emulator (memory with a pointer by now, not mapped, kept by the
        /// renderer and shown readable, kept by the renderer and not shown, anything else)
        u64 fault_loads = 0;
        u64 fault_stores = 0;
        std::array<u64, 5> fault_kinds{};
    } counts;
    /// The same by page and by the instruction's address (profiling builds)
    std::unordered_map<u32, u32> fault_pages;
    std::unordered_map<u32, u32> fault_sites;
    /// And by the marks the page had (MemorySystem::DescribePageForDebug), with 0x1000 for a
    /// load on top
    std::unordered_map<u32, u32> fault_marks;
    /// Instructions the host did not run, by their address; the last one's signal and state
    std::unordered_map<u32, u32> undefined_sites;
    u32 last_undefined_signal = 0;
    u32 last_undefined_cpsr = 0;
    u64 counts_since = 0;
    /// This call of Run is timed with the host's timer (profiling builds: one call in several)
    bool timing = false;
    u32 answered_mark = 0;
    u32 resumes_mark = 0;
    u64 resume_wait_mark = 0;
    NCE::Host::Usage usage_mark{};
};

} // namespace Core
