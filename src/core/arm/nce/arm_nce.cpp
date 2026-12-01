// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include "core/arm/nce/arm_nce.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string>
#include <fmt/format.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "common/trace_markers.h"
#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/nce/nce_session.h"
#include "core/arm/nce/nce_support.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/config_mem.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/shared_page.h"
#include "core/hle/kernel/thread.h"
#include "core/hle/kernel/vm_manager.h"
#include "core/memory.h"

namespace Core {

namespace {

/// Emulated time for the time the program ran natively. The JIT counts the console's cycles for
/// each instruction it runs (Core::TicksForInstruction: one for most, seven for a branch taken);
/// how many instructions ran here is not known, only for how long, and how fast the runner's
/// processor was (it measures its clock). The same code takes longer at a lower clock, but not
/// in proportion: a game's code waits for memory for a good part of its time, which no clock
/// shortens. So the ticks for a nanosecond are a part that goes with the clock (TICKS_PER_GHZ
/// for each GHz) and a part that does not (TICKS_PER_NS).
///
/// Set by what the JIT counts for the same scene (one session, the two switched while the game
/// runs, Snapdragon 865, the runner's processor at 1.4 GHz), to come out a little below it: a
/// game is to find at least the processor the JIT gives it. With 0.30 and 0.12 the emulated
/// core was busy for 8 to 9% of the time in Mario Kart 7 where the JIT has it at 11 to 12%, and
/// for 10% against 15% in Monster Hunter 4 Ultimate; Star Fox 64 3D, which waits by polling,
/// polled 19% more often than with the JIT. At four ticks a nanosecond, which an early build
/// had, Mario Kart 7 saw its core busy for 62% of the time, went past a frame's time whenever
/// the scene got heavier, and fell from 60 to 35 frames a second.
constexpr double TICKS_PER_NS = 0.39;
constexpr double TICKS_PER_GHZ = 0.156;

/// The clock taken for the runner's processor for as long as it has not measured it, in GHz
constexpr double UNMEASURED_CLOCK = 2.0;

/// What a stop costs in the time counted as the program's, left out of the emulated time. That
/// time is from the runner's read of the clock before it returns into the program to the
/// emulator's seeing the stop, so the way into the program, the way out of it and the stop's
/// hand-over are in it: through a signal (the kernel's way in and out) and through a stub.
/// Measured on a Snapdragon 865 for a program that does nothing but call (nce_selftest): 1.31 us
/// counted for a call through a signal, 0.14 to 0.21 us for one through a stub. A little less is
/// taken than was measured, since a run that began one way may end the other.
constexpr double STOP_OVERHEAD_NS = 1000.0;
constexpr double STUB_STOP_OVERHEAD_NS = 150.0;

/// Emulated time for a supervisor call's way in and out, which the time the program ran does
/// not hold: the JIT counts every instruction of it, a taken branch at seven ticks, and here
/// those few instructions run in no time. Fitted to the JIT's count in one session each: with
/// 650 cycles for a call handed over and 150 for one the runner answers itself (runner.c),
/// Monster Hunter 4 Ultimate, which asks for a thread's id 52,000 times a second, comes to the
/// JIT's 41.7 M ticks a second from 32.8 M, and Star Fox 64 3D's wait, which polls with two
/// calls handed over and three answered a round, to its 21,600 rounds a second from 25,300
/// (each round is work for the host, so the wait cost a sixth more than with the JIT).
constexpr u64 SVC_STOP_CYCLES = 650;

/// What is left of a slice below this many ticks is run by the JIT, not the runner: none. (The
/// JIT took 7 to 30 us for such a remainder of 1,000 to 4,000 ticks, in three games; the runner
/// takes about 4 us to start and to be stopped, and runs the code itself two to three times as
/// fast.) A run is given its slice's time, and this at the least, since it cannot be ended much
/// sooner: the core then runs past its slice by that.
constexpr s64 JIT_BELOW_TICKS = 0;
constexpr u64 MIN_NATIVE_NS = 2'000;

/// After a second access to memory the emulator watches in one run, the JIT takes over for about
/// this many ticks (the slice is cut to that): enough to get through a stretch of such stores,
/// short enough that the rest goes back to the host's processor with the next slice. (The whole
/// rest of the slice cost Xenoblade 181 ms a second in the JIT.)
constexpr s64 JIT_AFTER_FAULTS_TICKS = 20'000;

/// GetThreadId, and the handle that means the calling thread
constexpr u32 SVC_GET_THREAD_ID = 0x37;
constexpr u32 HANDLE_CURRENT_THREAD = 0xFFFF8000;

/// The floating-point status register asks for short vectors, which the host does not have
constexpr bool VectorMode(u32 fpscr) {
    return (fpscr & 0x00370000u) != 0;
}

/// The host's generic timer, for the times a profiling build reports. Not read for every run:
/// on some hosts the kernel does the read for the program, at a fifth of a microsecond, which
/// for a game that calls the kernel a hundred thousand times a second is the larger part of what
/// a call costs here. One call of Run in TIMED_CALLS is timed and stands for the others.
u64 Now() {
    return NCE::Host::TimerNow();
}
[[maybe_unused]] constexpr u64 TIMED_CALLS = 16;

/**
 * An instruction of the console's processor that an ARMv8 processor has, but that the host's
 * kernel may be set not to let it run: the three memory barriers written the ARMv6 way, as a
 * write to coprocessor 15 (`mcr p15, 0, Rt, c7, c10, 5`, `c7, c10, 4` and `c7, c5, 4`, always
 * executed). Android's kernels trap each one and do the barrier themselves
 * (/proc/sys/abi/cp15_barrier at 1), which takes about a microsecond where the instruction takes
 * a few cycles, and games' libraries run them by the tens of thousands a second (every lock taken
 * and given back): on a Snapdragon 865 a game's code ran at a third of the processor's speed for
 * them. Returns the ARMv7 instruction that does the same and runs as it is, 0 for anything else.
 */
constexpr u32 SlowInstructionReplacement(u32 word) {
    switch (word & 0xFFFF0FFFu) {
    case 0xEE070FBAu:
        return 0xF57FF05Fu; // dmb sy
    case 0xEE070F9Au:
        return 0xF57FF04Fu; // dsb sy
    case 0xEE070F95u:
        return 0xF57FF06Fu; // isb sy
    default:
        return 0;
    }
}

} // Anonymous namespace

ARM_Native::ARM_Native(Core::System& system_, Memory::MemorySystem& memory_, u32 core_id,
                       std::shared_ptr<Core::Timing::Timer> timer, Core::ExclusiveMonitor& monitor,
                       NCE::Session& session_)
    : ARM_Interface(core_id, timer), system{system_}, memory{memory_}, session{session_},
      jit{std::make_unique<ARM_Dynarmic>(system_, memory_, core_id, timer, monitor)},
      svc_context{system_},
      jit_below_ticks{NCE::Tunable("jit_below", static_cast<long>(JIT_BELOW_TICKS))},
      min_native_ns{static_cast<u64>(NCE::Tunable("min_ns", static_cast<long>(MIN_NATIVE_NS)))},
      ticks_per_ns{static_cast<double>(
                       NCE::Tunable("ticks_x100", static_cast<long>(TICKS_PER_NS * 100.0))) /
                   100.0},
      ticks_per_ghz{static_cast<double>(NCE::Tunable(
                        "ticks_per_ghz_x100", static_cast<long>(TICKS_PER_GHZ * 100.0))) /
                    100.0} {
    NceCore& core = Block();
    std::memset(core.regs, 0, sizeof(core.regs));
    std::memset(core.vfp, 0, sizeof(core.vfp));
    core.cpsr = 0x10;
    core.fpscr = 0;
    cycles_mark = core.answered_cycles;
    SetPageTable(memory.GetCurrentPageTable());
    counts_since = Now();
}

double ARM_Native::TicksPerNs(double speed) const {
    return ticks_per_ns + ticks_per_ghz * (speed > 0.0 ? speed : UNMEASURED_CLOCK);
}

ARM_Native::~ARM_Native() = default;

NceCore& ARM_Native::Block() const {
    return session.GetHost().Core(GetID());
}

void ARM_Native::GiveToJit() {
    // Loading a save state gives this core a timer anew: the JIT counts on that one
    if (jit->GetTimerPointer() != GetTimerPointer()) [[unlikely]] {
        jit->ShareTimer(GetTimerPointer());
    }
    if (jit_owns) {
        return;
    }
    ThreadContext ctx;
    SaveContext(ctx);
    const NceCore& core = Block();
    jit_owns = true;
    jit->LoadContext(ctx);
    jit->SetCP15Register(CP15_THREAD_URO, core.tpidr_uro);
    jit->SetCP15Register(CP15_THREAD_UPRW, core.tpidr_urw);
}

void ARM_Native::TakeFromJit() {
    if (!jit_owns) {
        return;
    }
    ThreadContext ctx;
    jit->SaveContext(ctx);
    NceCore& core = Block();
    core.tpidr_uro = jit->GetCP15Register(CP15_THREAD_URO);
    core.tpidr_urw = jit->GetCP15Register(CP15_THREAD_UPRW);
    jit_owns = false;
    LoadContext(ctx);
}

void ARM_Native::StepWithJit() {
    const u64 t0 = timing ? Now() : 0;
    GiveToJit();
    jit->Step();
    TakeFromJit();
    counts.jit_steps++;
    if (timing) {
        counts.jit_time += Now() - t0;
    }
}

void ARM_Native::RunWithJit() {
    const u64 t0 = timing ? Now() : 0;
    GiveToJit();
    jit->Run();
    TakeFromJit();
    counts.jit_slices++;
    if (timing) {
        counts.jit_time += Now() - t0;
    }
}

void ARM_Native::GiveUp(const char* why) {
    if (!native) {
        return;
    }
    const std::string said = session.GetHost().Message();
    LOG_ERROR(Core_ARM11, "Native code execution stops on core {}: {}{}{}. The JIT runs the game "
                          "from here on.",
              GetID(), why, said.empty() ? "" : "; the runner said: ", said);
    GiveToJit();
    native = false;
}

NCE::Answers ARM_Native::PrepareAnswers(Core::Timing::Timer& timer, double ticks_per_count,
                                        u32 overhead_counts) {
    // What the runner needs to answer GetSystemTick and GetThreadId itself: see answer_in_runner
    // in runner.c
    NCE::Answers answers;
    const double scale = timer.GetClockScale();
    answers.tick_base = timer.GetTicks();
    answers.ticks_per_count = ticks_per_count * scale;
    answers.ticks_per_cycle = scale;
    // (the larger of the two: a tick count answered is never to be ahead of what is counted)
    answers.stop_overhead_counts = overhead_counts;
    const Kernel::Thread* const thread =
        system.Kernel().GetThreadManager(GetID()).GetCurrentThread();
    answers.current_thread_id = thread ? thread->GetThreadId() : 0;
    // The ids of threads by their handles, as the kernel gave them in this process since a
    // handle of it last closed
    const auto& process = system.Kernel().GetCurrentProcess();
    answers.thread_handles_usable =
        process && session.GetHost().ThreadHandlesOf(process->handle_table.GetEpoch());
    return answers;
}

void ARM_Native::InvalidateProcessCode() {
    const auto process = system.Kernel().GetCurrentProcess();
    if (!process) {
        return;
    }
    u32 replaced = 0;
    for (const auto& [base, vma] : process->vm_manager.vma_map) {
        if (vma.type == Kernel::VMAType::BackingMemory &&
            (static_cast<u8>(vma.permissions) & static_cast<u8>(Kernel::VMAPermission::Execute))) {
            session.InvalidateCode(vma.base, vma.size);
            replaced += ReplaceSlowInstructions(vma.base, vma.size);
        }
    }
    LOG_INFO(Core_ARM11,
             "Native code execution, core {}: {} instructions in the program's code that the "
             "host's kernel would run in the processor's stead are replaced by their like",
             GetID(), replaced);
}

namespace {

/// The register operand of a load's or store's address, shifted as the instruction says
u32 ShiftedOffset(u32 value, u32 type, u32 amount, bool carry) {
    switch (type) {
    case 0: // LSL
        return value << amount;
    case 1: // LSR (by 32 where it says 0)
        return amount == 0 ? 0 : value >> amount;
    case 2: // ASR (by 32 where it says 0)
        return static_cast<u32>(static_cast<s32>(value) >> (amount == 0 ? 31 : amount));
    default: // ROR, or RRX where it says 0
        return amount == 0 ? (static_cast<u32>(carry) << 31) | (value >> 1)
                           : (value >> amount) | (value << (32 - amount));
    }
}

} // Anonymous namespace

bool ARM_Native::EmulateAccess(u32 fault_address, bool& was_load) {
    NceCore& core = Block();
    const u32 pc = core.regs[15];
    // ARM instructions only, and not where the instruction itself could not be read
    if ((core.cpsr & 0x20u) != 0 || (fault_address & ~3u) == pc) {
        return false;
    }
    const u8* const code = memory.GetPointer(pc);
    if (!code) {
        return false;
    }
    u32 insn;
    std::memcpy(&insn, code, sizeof(insn));
    if ((insn >> 28) == 0xFu) {
        return false;
    }
    // (The instruction was being run when the access faulted: its condition holds)
    const auto reg = [&](u32 n) { return n == 15 ? pc + 8 : core.regs[n]; };
    const u32 rn = (insn >> 16) & 0xFu;
    const u32 rt = (insn >> 12) & 0xFu;
    const bool pre = (insn & (1u << 24)) != 0;
    const bool up = (insn & (1u << 23)) != 0;
    const bool wb = (insn & (1u << 21)) != 0;
    const bool load = (insn & (1u << 20)) != 0;
    was_load = load;

    switch ((insn >> 25) & 7u) {
    case 2:
    case 3: { // LDR, STR, LDRB, STRB: an immediate or a shifted register for the offset
        const bool by_register = (insn & (1u << 25)) != 0;
        if (by_register && (insn & 0x10u) != 0) {
            return false; // (the media instructions are in here)
        }
        const bool byte = (insn & (1u << 22)) != 0;
        const u32 offset =
            by_register ? ShiftedOffset(reg(insn & 0xFu), (insn >> 5) & 3u, (insn >> 7) & 0x1Fu,
                                        (core.cpsr & (1u << 29)) != 0)
                        : insn & 0xFFFu;
        const u32 base = reg(rn);
        const u32 indexed = up ? base + offset : base - offset;
        const bool writeback = !pre || wb;
        if (rt == 15 || (writeback && (rn == 15 || rn == rt)) || (!pre && wb)) {
            return false;
        }
        const u32 address = pre ? indexed : base;
        if (load) {
            core.regs[rt] = byte ? memory.Read8(address) : memory.Read32(address);
        } else if (byte) {
            memory.Write8(address, static_cast<u8>(core.regs[rt]));
        } else {
            memory.Write32(address, core.regs[rt]);
        }
        if (writeback) {
            core.regs[rn] = indexed;
        }
        break;
    }
    case 0: { // LDRH, STRH, LDRSB, LDRSH, LDRD, STRD
        const u32 kind = (insn >> 5) & 3u;
        if ((insn & 0x90u) != 0x90u || kind == 0 || (!pre && wb)) {
            return false;
        }
        const u32 offset = (insn & (1u << 22)) != 0 ? ((insn >> 4) & 0xF0u) | (insn & 0xFu)
                                                    : reg(insn & 0xFu);
        const u32 base = reg(rn);
        const u32 indexed = up ? base + offset : base - offset;
        const bool writeback = !pre || wb;
        const bool two = !load && kind != 1; // LDRD (2) and STRD (3) have the load bit clear
        if (rt == 15 || (two && rt >= 14) || (writeback && (rn == 15 || rn == rt)) ||
            (two && writeback && rn == rt + 1)) {
            return false;
        }
        const u32 address = pre ? indexed : base;
        if (load) {
            core.regs[rt] = kind == 1   ? memory.Read16(address)
                            : kind == 2 ? static_cast<u32>(static_cast<s8>(memory.Read8(address)))
                                        : static_cast<u32>(static_cast<s16>(memory.Read16(address)));
        } else if (kind == 1) {
            memory.Write16(address, static_cast<u16>(core.regs[rt]));
        } else if (kind == 2) {
            core.regs[rt] = memory.Read32(address);
            core.regs[rt + 1] = memory.Read32(address + 4);
        } else {
            memory.Write32(address, core.regs[rt]);
            memory.Write32(address + 4, core.regs[rt + 1]);
        }
        if (writeback) {
            core.regs[rn] = indexed;
        }
        break;
    }
    case 4: { // LDM, STM
        const u32 list = insn & 0xFFFFu;
        if ((insn & (1u << 22)) != 0 || list == 0 || (list & 0x8000u) != 0 || rn == 15 ||
            (wb && (list & (1u << rn)) != 0)) {
            return false;
        }
        const u32 count = static_cast<u32>(std::popcount(list));
        const u32 base = core.regs[rn];
        u32 address = up ? base : base - 4 * count;
        if (pre == up) {
            address += 4; // (before going up, after going down: a word further)
        }
        for (u32 n = 0; n < 15; n++) {
            if ((list & (1u << n)) == 0) {
                continue;
            }
            if (load) {
                core.regs[n] = memory.Read32(address);
            } else {
                memory.Write32(address, core.regs[n]);
            }
            address += 4;
        }
        if (wb) {
            core.regs[rn] = up ? base + 4 * count : base - 4 * count;
        }
        break;
    }
    case 6: { // VLDR, VSTR, VLDM, VSTM (also as VPOP and VPUSH)
        const u32 coprocessor = (insn >> 8) & 0xFu;
        if (coprocessor != 10 && coprocessor != 11) {
            return false;
        }
        const bool doubles = coprocessor == 11;
        const u32 imm8 = insn & 0xFFu;
        const u32 d_bit = (insn >> 22) & 1u;
        // The register's number among the 32 doubles, or among the 64 singles they are made of
        const u32 first = doubles ? (d_bit << 4) | rt : (rt << 1) | d_bit;
        u32 singles[64];
        std::memcpy(singles, core.vfp, sizeof(singles));
        const auto move_one = [&](u32 index, u32 address) {
            if (doubles) {
                if (load) {
                    singles[2 * index] = memory.Read32(address);
                    singles[2 * index + 1] = memory.Read32(address + 4);
                } else {
                    memory.Write32(address, singles[2 * index]);
                    memory.Write32(address + 4, singles[2 * index + 1]);
                }
            } else if (load) {
                singles[index] = memory.Read32(address);
            } else {
                memory.Write32(address, singles[index]);
            }
        };
        if (pre && !wb) { // one register
            const u32 base = rn == 15 ? (pc + 8) & ~3u : core.regs[rn];
            move_one(first, up ? base + imm8 * 4 : base - imm8 * 4);
        } else { // several, going up from the base or from below it
            const u32 count = doubles ? imm8 / 2 : imm8;
            if (pre == up || rn == 15 || count == 0 || (doubles && (imm8 & 1u) != 0) ||
                first + count > (doubles ? 32u : 64u) || (!up && !wb)) {
                return false;
            }
            const u32 base = core.regs[rn];
            u32 address = up ? base : base - imm8 * 4;
            for (u32 n = 0; n < count; n++) {
                move_one(first + n, address);
                address += doubles ? 8 : 4;
            }
            if (wb) {
                core.regs[rn] = up ? base + imm8 * 4 : base - imm8 * 4;
            }
        }
        if (load) {
            std::memcpy(core.vfp, singles, sizeof(singles));
        }
        break;
    }
    default:
        return false;
    }
    core.regs[15] = pc + 4;
    return true;
}

u32 ARM_Native::ReplaceSlowInstructions(u32 start, u32 size) {
    constexpr u32 PAGE = Memory::CITRA_PAGE_SIZE;
    // The emulated memory a word at a time, by the page table of the process that runs
    u32 held_page = ~0u;
    const u8* held = nullptr;
    const auto page_of = [&](u32 address) -> const u8* {
        const u32 page = address & ~(PAGE - 1);
        if (page != held_page) {
            held_page = page;
            held = memory.GetPointer(page);
        }
        return held;
    };
    const auto word_at = [&](u32 address, u32& word) {
        const u8* const data = page_of(address);
        if (!data) {
            return false;
        }
        std::memcpy(&word, data + (address & (PAGE - 1)), sizeof(word));
        return true;
    };
    // Whether code near it loads the word at `address` as a constant: then it is one, however
    // much it looks like an instruction
    const auto is_constant = [&](u32 address) {
        constexpr u32 REACH = 0x1000 + 8;
        const u32 from = address > REACH ? address - REACH : 0;
        for (u32 at = from; at <= address + REACH && at >= from; at += 4) {
            u32 word;
            if (!word_at(at, word)) {
                at |= PAGE - 4; // on to the next page
                continue;
            }
            const bool up = (word & 0x00800000u) != 0;
            u32 offset;
            u32 bytes;
            if ((word & 0x0F3F0000u) == 0x051F0000u) { // ldr(b) Rt, [pc, #imm12]
                offset = word & 0xFFFu;
                bytes = 4;
            } else if ((word & 0x0F3F0E00u) == 0x0D1F0A00u) { // vldr Dd/Sd, [pc, #imm8 * 4]
                offset = (word & 0xFFu) * 4;
                bytes = 8;
            } else if ((word & 0x0F7F00F0u) == 0x014F00D0u) { // ldrd Rt, [pc, #imm8]
                offset = ((word >> 4) & 0xF0u) | (word & 0xFu);
                bytes = 8;
            } else {
                continue;
            }
            const u32 target = up ? at + 8 + offset : at + 8 - offset;
            if (address >= target && address < target + bytes) {
                return true;
            }
        }
        // Thumb code before it: ldr Rt, [pc, #imm8 * 4]
        for (u32 at = address > 1024 ? address - 1024 : 0; at < address; at += 2) {
            u32 word;
            if (!word_at(at & ~3u, word)) {
                at |= PAGE - 2; // on to the next page
                continue;
            }
            const u32 half = (at & 2u) ? word >> 16 : word & 0xFFFFu;
            if ((half & 0xF800u) == 0x4800u &&
                ((at + 4) & ~3u) + (half & 0xFFu) * 4 == address) {
                return true;
            }
        }
        return false;
    };

    u32 replaced = 0;
    const u64 end = u64{start} + size;
    for (u64 page = start & ~(PAGE - 1); page < end; page += PAGE) {
        const u8* const data = memory.GetPointer(static_cast<u32>(page));
        if (!data) {
            continue;
        }
        for (u32 offset = 0; offset < PAGE; offset += 4) {
            u32 word;
            std::memcpy(&word, data + offset, sizeof(word));
            if ((word >> 16) != 0xEE07u) {
                continue;
            }
            const u32 replacement = SlowInstructionReplacement(word);
            const u32 rt = (word >> 12) & 0xFu;
            const u32 address = static_cast<u32>(page) + offset;
            if (replacement == 0 || rt == 13 || rt == 15 || is_constant(address)) {
                continue;
            }
            session.GetHost().Replace(address, word, replacement);
            replaced++;
        }
    }
    return replaced;
}

void ARM_Native::Run() {
    if (break_flag) [[unlikely]] {
        return;
    }
    // The JIT runs the game where the runner is gone, and in a profiling build where a test asks
    // for it while the game runs (`debug.azahar.experiment5` 8192), to set the two side by side
    // in one session; it keeps the registers meanwhile
    if (!native || (Common::TraceMarkers::Experiments5() &
                    Common::TraceMarkers::NoNativeExecution) != 0) [[unlikely]] {
        GiveToJit();
        jit->Run();
        return;
    }
    if (jit_owns) [[unlikely]] {
        // (back from such a test: the counts begin anew)
        TakeFromJit();
        counts = {};
        counts_since = Now();
        usage_mark = session.GetHost().GetUsage();
    }
    halt.store(false, std::memory_order_relaxed);
    NCE::Host& host = session.GetHost();
    Kernel::KernelSystem& kernel = system.Kernel();
    auto& timer = GetTimer();
    const u64 ticks_start = timer.GetTicks();
#ifdef CITRA_ENABLE_TRACE_MARKERS
    timing = counts.calls % TIMED_CALLS == 0;
#endif
    const u64 run_start = timing ? Now() : 0;
    SCOPE_EXIT({
        counts.ticks += GetTimer().GetTicks() - ticks_start;
        counts.calls++;
        if (timing) {
            timing = false;
            const u64 now = Now();
            counts.total_time += now - run_start;
            counts.timed_calls++;
            ReportCounts(now);
        }
    });
    if (code_changed) {
        code_changed = false;
        InvalidateProcessCode();
    }
    u32 faults_this_slice = 0;
    // What the last stop of this Run was, for the counts: none yet, a slice's end, a supervisor
    // call, a fault
    u32 came_before = 0;
    while (!halt.load(std::memory_order_relaxed) && !break_flag) {
        if (vector_mode) [[unlikely]] {
            // Until the program leaves the mode, the JIT runs it
            counts.vector_slices++;
            RunWithJit();
            break;
        }
        const s64 downcount = timer.GetDowncount();
        if (downcount <= 0) {
            break;
        }
        if (downcount < jit_below_ticks) {
            counts.jit_short++;
            counts.jit_short_after[came_before]++;
            counts.jit_short_ticks += static_cast<u64>(downcount);
            const u64 t0 = timing ? Now() : 0;
            RunWithJit();
            if (timing) {
                counts.jit_short_time += Now() - t0;
            }
            break;
        }
        const u64 prepare_start = timing ? Now() : 0;
        // Emulated ticks for the time the program runs, at the speed its processor has now. (The
        // timer counts them at the emulated processor's clock, a third each where a title has
        // asked for the New 3DS's: the slice is that many times as long for the program.) The
        // run is timed in rounds of the clock the two sides share, whose length the host knows.
        const double speed = host.RunnerSpeed();
        const double now_ticks_per_ns = TicksPerNs(speed);
        const double ns_per_count = host.NsPerCount();
        const double ticks_per_count = now_ticks_per_ns * ns_per_count;
        const u64 budget_ns = std::max<u64>(
            static_cast<u64>(static_cast<double>(downcount) /
                             (now_ticks_per_ns * timer.GetClockScale())),
            min_native_ns);
        if (!host.Flush()) [[unlikely]] {
            GiveUp("the runner refused a change of the address space");
            jit->Run();
            return;
        }
        session.SyncKernelPages(kernel.GetConfigMemHandler().GetPtr(),
                                kernel.GetSharedPageHandler().GetPtr());
        const NCE::Answers answers = PrepareAnswers(
            timer, ticks_per_count, static_cast<u32>(STOP_OVERHEAD_NS / ns_per_count));
        if (timing) {
            counts.prepare_time += Now() - prepare_start;
        }
        const NCE::Stop stop = host.Run(GetID(), budget_ns, answers);
        if (stop.dead) [[unlikely]] {
            GiveUp("the runner ended");
            jit->Run();
            return;
        }
        // What the calls the runner answered itself cost, counted as the kernel would have
        if (const u32 cycles = stop.answered_cycles - cycles_mark) {
            timer.AddTicks(cycles);
            cycles_mark = stop.answered_cycles;
        }
        vector_mode = VectorMode(stop.fpscr);
        counts.runs++;
        counts.speed_sum += speed;
        counts.speed_min = std::min(counts.speed_min, speed);
        counts.speed_max = std::max(counts.speed_max, speed);
        counts.guest_ns += static_cast<double>(stop.guest_counts) * ns_per_count;
        counts.elapsed_ns += static_cast<double>(stop.elapsed_counts) * ns_per_count;
        const u64 overhead = static_cast<u64>(
            (stop.via_stub ? STUB_STOP_OVERHEAD_NS : STOP_OVERHEAD_NS) / ns_per_count);
        const u64 guest_counts = stop.guest_counts > overhead ? stop.guest_counts - overhead : 0;
        counts.stub_stops += stop.via_stub;
        timer.AddTicks(static_cast<u64>(static_cast<double>(guest_counts) * ticks_per_count) + 1);

        switch (stop.reason) {
        case NCE_STOP_SVC: {
            counts.svcs++;
            counts.svc_by_number[stop.arg & 0x7F]++;
            came_before = 2;
            timer.AddTicks(SVC_STOP_CYCLES);
            // (The kernel adds what the call costs on the console, as with the JIT)
            const u64 t0 = timing ? Now() : 0;
            const u32 handle = Block().regs[1];
            svc_context.CallSVC(stop.arg);
            if (stop.arg == SVC_GET_THREAD_ID && handle != HANDLE_CURRENT_THREAD &&
                Block().regs[0] == 0) {
                // The runner answers for this handle itself from now on, until a handle of the
                // process closes (some games ask for the id of the same thread by its handle
                // tens of thousands of times a second: Monster Hunter 4 Ultimate)
                if (const auto& process = kernel.GetCurrentProcess()) {
                    host.NoteThreadHandle(process->handle_table.GetEpoch(), handle,
                                          Block().regs[1]);
                }
            }
            if (timing) {
                counts.svc_time += Now() - t0;
            }
            break;
        }
        case NCE_STOP_PREEMPT:
            came_before = 1;
            counts.preempts++;
            break;
        case NCE_STOP_FAULT:
        case NCE_STOP_UNDEFINED: {
            came_before = 3;
            const u32 pc = Block().regs[15];
            if (stop.reason == NCE_STOP_FAULT) {
                counts.faults++;
                counts.last_fault_address = stop.arg;
                counts.last_fault_pc = pc;
            } else {
                counts.undefined++;
                counts.last_undefined = stop.arg;
#ifdef CITRA_ENABLE_TRACE_MARKERS
                undefined_sites[pc]++;
                last_undefined_signal = stop.arg2;
                last_undefined_cpsr = Block().cpsr;
#endif
            }
            // A load or store of memory the emulator has to see (what the renderer keeps, mostly:
            // Monster Hunter 4 Ultimate writes there 1,500 times a second) is made here, as the
            // JIT would have through the emulated memory's own functions, and the program goes
            // on behind it.
            bool was_load = false;
#ifdef CITRA_ENABLE_TRACE_MARKERS
            // (what the page is before the access changes it)
            const u32 marks =
                stop.reason == NCE_STOP_FAULT ? memory.DescribePageForDebug(stop.arg) : 0;
            u32 kind = 4;
            if (stop.reason == NCE_STOP_FAULT && current_page_table) {
                const u32 page = stop.arg >> Memory::CITRA_PAGE_BITS;
                const Memory::PageType type = current_page_table->attributes[page];
                kind = current_page_table->pointers[page] != nullptr ? 0
                       : type == Memory::PageType::Unmapped       ? 1
                       : type == Memory::PageType::RasterizerCachedMemory
                           ? (current_page_table->pointers.IsShownReadOnly(page) ? 2u : 3u)
                           : 4u;
            }
#endif
            if (stop.reason == NCE_STOP_FAULT && EmulateAccess(stop.arg, was_load)) {
                counts.faults_emulated++;
#ifdef CITRA_ENABLE_TRACE_MARKERS
                (was_load ? counts.fault_loads : counts.fault_stores)++;
                counts.fault_kinds[kind]++;
                fault_pages[stop.arg >> Memory::CITRA_PAGE_BITS]++;
                fault_sites[pc]++;
                fault_marks[marks | (was_load ? 0x1000u : 0u)]++;
#endif
                break;
            }
            // Anything else the JIT runs: the first one in a slice alone. A second means the
            // program is in a stretch of such instructions (an exclusive store retried in a
            // loop, which one at a time would never succeed): the JIT runs on for a while
            // (JIT_AFTER_FAULTS_TICKS).
            if (++faults_this_slice >= 2) {
                timer.ForceExceptionCheck(JIT_AFTER_FAULTS_TICKS);
                RunWithJit();
                halt.store(true, std::memory_order_relaxed);
            } else {
                StepWithJit();
            }
            break;
        }
        default:
            GiveUp("the runner stopped for no known reason");
            jit->Run();
            return;
        }
    }
}

void ARM_Native::ReportCounts(u64 now) {
#ifdef CITRA_ENABLE_TRACE_MARKERS
    // Checking aid, looked at once a second: `debug.azahar.nce_end_runner` set to a new value ends
    // the runner as a crash would, to see the JIT take the game over. (A value already there when
    // the first look is taken is not acted on.)
    {
        static u64 next_look = 0;
        static bool seen = false;
        static long last_value = 0;
        if (now >= next_look) {
            next_look = now + static_cast<u64>(1e9 / session.GetHost().TimerNsPerCount());
            const long value = NCE::Tunable("end_runner", 0);
            if (seen && value != last_value && value != 0) {
                LOG_WARNING(Core_ARM11, "Native code execution: the runner is ended on request "
                                        "(debug.azahar.nce_end_runner)");
                session.GetHost().EndRunnerForTest();
            }
            seen = true;
            last_value = value;
        }
    }
    // Profiling builds: every ten seconds, what this core did. What is timed with the host's
    // timer is of one call of Run in TIMED_CALLS and stands for all of them.
    const NCE::Host& host = session.GetHost();
    const double timer_ms = host.TimerNsPerCount() / 1e6;
    if (static_cast<double>(now - counts_since) * timer_ms < 10'000.0) {
        return;
    }
    const double seconds = static_cast<double>(now - counts_since) * timer_ms / 1e3;
    // (ms a second for a time summed over the timed calls)
    const double timed = counts.timed_calls != 0
                             ? timer_ms * static_cast<double>(counts.calls) /
                                   static_cast<double>(counts.timed_calls) / seconds
                             : 0.0;
    // The supervisor calls made most often, by number
    std::string top;
    std::array<u32, 128> by_number = counts.svc_by_number;
    for (int i = 0; i < 5; i++) {
        const auto most = std::max_element(by_number.begin(), by_number.end());
        if (*most == 0) {
            break;
        }
        top += fmt::format(" {:02X}:{:.0f}", most - by_number.begin(), *most / seconds);
        *most = 0;
    }
    const NceCore& core = Block();
    const u32 resumes = core.resumes - resumes_mark;
    const double resume_wait_us =
        resumes != 0 ? static_cast<double>(core.resume_wait_sum - resume_wait_mark) *
                           host.NsPerCount() / 1e3 / resumes
                     : 0.0;
    LOG_INFO(Core_ARM11,
             "Native code execution's supervisor calls/s by number on core {}:{}; {:.0f}/s "
             "through stubs, {:.0f}/s answered in the runner, {} sites patched; from command to "
             "the program running {:.2f} us; a round of the clock {:.2f} ns",
             GetID(), top, counts.stub_stops / seconds,
             (core.answered_calls - answered_mark) / seconds, core.sites_patched, resume_wait_us,
             host.NsPerCount());
    answered_mark = core.answered_calls;
    resumes_mark = core.resumes;
    resume_wait_mark = core.resume_wait_sum;
    LOG_INFO(Core_ARM11,
             "Native code execution, core {}: {:.0f} runs/s, {:.0f} supervisor calls/s, {:.0f} "
             "slices ended/s, {:.0f} faults/s ({:.0f} made here; last at {:08X} by {:08X}), "
             "{:.0f} undefined/s "
             "(last {:08X}), JIT {:.0f} single/s {:.0f} slices/s ({:.0f} short, {:.0f} vector); "
             "the program ran {:.1f} ms/s of {:.1f} ms/s in the runner; ms/s in this core's "
             "Run: {:.1f} in all, {:.1f} supervisor calls, {:.1f} JIT",
             GetID(), counts.runs / seconds, counts.svcs / seconds, counts.preempts / seconds,
             counts.faults / seconds, counts.faults_emulated / seconds,
             counts.last_fault_address, counts.last_fault_pc,
             counts.undefined / seconds, counts.last_undefined, counts.jit_steps / seconds,
             counts.jit_slices / seconds, counts.jit_short / seconds,
             counts.vector_slices / seconds, counts.guest_ns / 1e6 / seconds,
             counts.elapsed_ns / 1e6 / seconds, counts.total_time * timed, counts.svc_time * timed,
             counts.jit_time * timed);
    LOG_INFO(Core_ARM11,
             "Native code execution's times, core {}: {:.0f} calls/s of Run using {:.1f}M "
             "ticks/s; the runner's processor at {:.2f} GHz ({:.2f} to {:.2f}); {:.1f} ms/s "
             "preparing runs; short slices run by the JIT after nothing "
             "{:.0f}/s, a slice's end {:.0f}/s, a supervisor call {:.0f}/s, a fault {:.0f}/s, "
             "{:.0f} ticks each, {:.1f} ms/s",
             GetID(), counts.calls / seconds, counts.ticks / 1e6 / seconds,
             counts.runs != 0 ? counts.speed_sum / counts.runs : 0.0,
             counts.runs != 0 ? counts.speed_min : 0.0, counts.speed_max,
             counts.prepare_time * timed, counts.jit_short_after[0] / seconds,
             counts.jit_short_after[1] / seconds, counts.jit_short_after[2] / seconds,
             counts.jit_short_after[3] / seconds,
             counts.jit_short != 0 ? static_cast<double>(counts.jit_short_ticks) / counts.jit_short
                                   : 0.0,
             counts.jit_short_time * timed);
    if (counts.undefined != 0) {
        std::string sites;
        const std::size_t distinct = undefined_sites.size();
        for (int i = 0; i < 6 && !undefined_sites.empty(); i++) {
            const auto top = std::max_element(
                undefined_sites.begin(), undefined_sites.end(),
                [](const auto& a, const auto& b) { return a.second < b.second; });
            const u32 word = memory.Read32(top->first & ~3u);
            sites += fmt::format(" {:08X} ({:08X}):{:.0f}", top->first, word, top->second / seconds);
            undefined_sites.erase(top);
        }
        undefined_sites.clear();
        LOG_INFO(Core_ARM11,
                 "Native code execution's instructions the host did not run, core {}: {:.0f}/s at "
                 "{} places (address, the word there, a second):{}; the last by signal {} with "
                 "the status register {:08X}",
                 GetID(), counts.undefined / seconds, distinct, sites, last_undefined_signal,
                 last_undefined_cpsr);
    }
    if (counts.faults_emulated != 0) {
        // The accesses to memory the emulator has to see: which pages and which instructions
        const auto most = [seconds](std::unordered_map<u32, u32>& table, int digits) {
            std::string text;
            const std::size_t distinct = table.size();
            for (int i = 0; i < 6 && !table.empty(); i++) {
                const auto top = std::max_element(
                    table.begin(), table.end(),
                    [](const auto& a, const auto& b) { return a.second < b.second; });
                text += fmt::format(" {:0{}X}:{:.0f}", top->first, digits, top->second / seconds);
                table.erase(top);
            }
            table.clear();
            return fmt::format("{} in all;{}", distinct, text);
        };
        LOG_INFO(Core_ARM11,
                 "Native code execution's accesses made by the emulator, core {}: {:.0f} loads/s "
                 "and {:.0f} stores/s; the page was plain memory by then {:.0f}/s, not mapped "
                 "{:.0f}/s, kept by the renderer and readable {:.0f}/s, kept by the renderer and "
                 "not shown {:.0f}/s, something else {:.0f}/s; pages: {}; instructions: {}; by "
                 "the page's marks (1 cached, 2 readable, 4 watched, 8 armed, 10 shut, 20 holds "
                 "newer, 40 a surface's cell, 80 a cell the GPU writes, 100 and 200 the runner's "
                 "table for writes and reads, 400 a byte a surface covers, 800 a byte the GPU "
                 "writes, 1000 a load): {}",
                 GetID(), counts.fault_loads / seconds, counts.fault_stores / seconds,
                 counts.fault_kinds[0] / seconds, counts.fault_kinds[1] / seconds,
                 counts.fault_kinds[2] / seconds, counts.fault_kinds[3] / seconds,
                 counts.fault_kinds[4] / seconds, most(fault_pages, 5), most(fault_sites, 8),
                 most(fault_marks, 4));
    }
    if (GetID() == 0) {
        // What the runner's thread cost as the kernel counts it, and the changes to the address
        // space (of all cores)
        const NCE::Host::Usage usage = session.GetHost().GetUsage();
        LOG_INFO(Core_ARM11,
                 "Native code execution's runner: its thread took {:.0f} page faults/s, ran "
                 "{:.1f} ms/s in the program and {:.1f} ms/s in the kernel, was taken off its "
                 "processor {:.0f}/s, waited for an event {:.0f}/s and went to sleep {:.0f}/s; {} "
                 "instructions replaced; beside what the renderer keeps the runner made {:.0f} "
                 "stores/s and {:.0f} loads/s, {:.0f}/s more to plain memory by now, {:.0f}/s "
                 "handed over, {} instructions through stubs for it ({} given back); the "
                 "address space: {:.0f} maps/s and {:.0f} unmaps/s of {:.0f} pages/s, handed "
                 "over {:.0f}/s in {:.1f} ms/s",
                 (usage.faults - usage_mark.faults) / seconds,
                 (usage.user_ms - usage_mark.user_ms) / seconds,
                 (usage.kernel_ms - usage_mark.kernel_ms) / seconds,
                 (usage.switches - usage_mark.switches) / seconds,
                 (usage.rests - usage_mark.rests) / seconds,
                 (usage.sleeps - usage_mark.sleeps) / seconds,
                 session.GetHost().WordsReplaced(),
                 (usage.stores_beside - usage_mark.stores_beside) / seconds,
                 (usage.loads_beside - usage_mark.loads_beside) / seconds,
                 (usage.stores_plain - usage_mark.stores_plain) / seconds,
                 (usage.stores_handed - usage_mark.stores_handed) / seconds, usage.store_sites,
                 usage.store_sites_dropped, (usage.maps - usage_mark.maps) / seconds,
                 (usage.unmaps - usage_mark.unmaps) / seconds,
                 (usage.pages - usage_mark.pages) / seconds,
                 (usage.flushes - usage_mark.flushes) / seconds,
                 (usage.flush_time - usage_mark.flush_time) * timer_ms / seconds);
        usage_mark = usage;
    }
    counts = {};
    counts_since = now;
#else
    (void)now;
#endif
}

void ARM_Native::Step() {
    if (!native || jit_owns) {
        if (jit->GetTimerPointer() != GetTimerPointer()) [[unlikely]] {
            jit->ShareTimer(GetTimerPointer());
        }
        jit->Step();
        return;
    }
    StepWithJit();
}

void ARM_Native::SetPC(u32 pc) {
    SetReg(15, pc);
}

u32 ARM_Native::GetPC() const {
    return GetReg(15);
}

u32 ARM_Native::GetReg(int index) const {
    if (jit_owns) {
        return jit->GetReg(index);
    }
    return Block().regs[index];
}

void ARM_Native::SetReg(int index, u32 value) {
    if (jit_owns) {
        jit->SetReg(index, value);
        return;
    }
    Block().regs[index] = value;
}

u32 ARM_Native::GetVFPReg(int index) const {
    if (jit_owns) {
        return jit->GetVFPReg(index);
    }
    u32 words[64];
    std::memcpy(words, Block().vfp, sizeof(words));
    return words[index];
}

void ARM_Native::SetVFPReg(int index, u32 value) {
    if (jit_owns) {
        jit->SetVFPReg(index, value);
        return;
    }
    u32 words[64];
    NceCore& core = Block();
    std::memcpy(words, core.vfp, sizeof(words));
    words[index] = value;
    std::memcpy(core.vfp, words, sizeof(words));
}

u32 ARM_Native::GetVFPSystemReg(VFPSystemRegister reg) const {
    if (jit_owns) {
        return jit->GetVFPSystemReg(reg);
    }
    switch (reg) {
    case VFP_FPSCR:
        return Block().fpscr;
    case VFP_FPEXC:
        return fpexc;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }
    return 0;
}

void ARM_Native::SetVFPSystemReg(VFPSystemRegister reg, u32 value) {
    if (jit_owns) {
        jit->SetVFPSystemReg(reg, value);
        return;
    }
    switch (reg) {
    case VFP_FPSCR:
        Block().fpscr = value;
        vector_mode = VectorMode(value);
        return;
    case VFP_FPEXC:
        fpexc = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }
}

u32 ARM_Native::GetCPSR() const {
    if (jit_owns) {
        return jit->GetCPSR();
    }
    return Block().cpsr;
}

void ARM_Native::SetCPSR(u32 cpsr) {
    if (jit_owns) {
        jit->SetCPSR(cpsr);
        return;
    }
    Block().cpsr = cpsr;
}

u32 ARM_Native::GetCP15Register(CP15Register reg) const {
    if (jit_owns) {
        return jit->GetCP15Register(reg);
    }
    switch (reg) {
    case CP15_THREAD_UPRW:
        return Block().tpidr_urw;
    case CP15_THREAD_URO:
        return Block().tpidr_uro;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }
    return 0;
}

void ARM_Native::SetCP15Register(CP15Register reg, u32 value) {
    if (jit_owns) {
        jit->SetCP15Register(reg, value);
        return;
    }
    switch (reg) {
    case CP15_THREAD_UPRW:
        Block().tpidr_urw = value;
        return;
    case CP15_THREAD_URO:
        Block().tpidr_uro = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }
}

void ARM_Native::SaveContext(ThreadContext& ctx) {
    if (jit_owns) {
        jit->SaveContext(ctx);
        return;
    }
    const NceCore& core = Block();
    std::memcpy(ctx.cpu_registers.data(), core.regs, sizeof(core.regs));
    ctx.cpsr = core.cpsr;
    static_assert(sizeof(ctx.fpu_registers) == sizeof(core.vfp));
    std::memcpy(ctx.fpu_registers.data(), core.vfp, sizeof(core.vfp));
    ctx.fpscr = core.fpscr;
    ctx.fpexc = fpexc;
}

void ARM_Native::LoadContext(const ThreadContext& ctx) {
    if (jit_owns) {
        jit->LoadContext(ctx);
        return;
    }
    NceCore& core = Block();
    std::memcpy(core.regs, ctx.cpu_registers.data(), sizeof(core.regs));
    core.cpsr = ctx.cpsr;
    std::memcpy(core.vfp, ctx.fpu_registers.data(), sizeof(core.vfp));
    core.fpscr = ctx.fpscr;
    vector_mode = VectorMode(ctx.fpscr);
    fpexc = ctx.fpexc;
}

void ARM_Native::PrepareReschedule() {
    halt.store(true, std::memory_order_relaxed);
    if (jit_owns || !native) {
        jit->PrepareReschedule();
    } else {
        session.GetHost().Preempt(GetID());
    }
}

void ARM_Native::ClearInstructionCache() {
    jit->ClearInstructionCache();
    code_changed = true;
}

void ARM_Native::InvalidateCacheRange(u32 start_address, std::size_t length) {
    jit->InvalidateCacheRange(start_address, length);
    if (native) {
        session.InvalidateCode(start_address, static_cast<u32>(length));
        ReplaceSlowInstructions(start_address, static_cast<u32>(length));
    }
}

void ARM_Native::ClearExclusiveState() {
    // The host's monitor is cleared by every return from the kernel into the program
    jit->ClearExclusiveState();
}

std::shared_ptr<Memory::PageTable> ARM_Native::GetPageTable() const {
    return current_page_table;
}

void ARM_Native::SetPageTable(const std::shared_ptr<Memory::PageTable>& page_table) {
    if (current_page_table == page_table) {
        return;
    }
    current_page_table = page_table;
    if (jit_owns) {
        jit->SetPageTable(page_table);
    } else {
        // (The JIT keeps registers per table: it is handed them anew whenever it takes over)
        jit->SetPageTable(page_table);
    }
    if (native) {
        session.Attach(page_table);
        code_changed = true;
    }
}

} // namespace Core
