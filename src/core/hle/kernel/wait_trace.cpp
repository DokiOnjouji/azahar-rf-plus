// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include "core/hle/kernel/wait_trace.h"

#ifdef CITRA_ENABLE_TRACE_MARKERS

#include <atomic>
#include <cstdio>
#include <iterator>
#include <vector>
#include <fmt/format.h>
#include "common/hitch_tracker.h"
#include "common/logging/log.h"
#include "core/arm/arm_interface.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/memory.h"

namespace Kernel::WaitTrace {

namespace {

struct State {
    std::atomic<bool> active{false};
    u32 vblanks_left{};
    u32 vblank{};
    s64 vblank_ticks{};
    std::string dir;
    std::string text;
};

State& GetState() {
    static State state;
    return state;
}

/// Whether the instruction before `address` calls (ARM: BL, BLX with an immediate or a register)
bool FollowsCall(Memory::MemorySystem& memory, const Kernel::Process& process, VAddr address) {
    if ((address & 1) != 0) {
        // Thumb: a return address with its bit set is taken as it is
        return true;
    }
    const u32 insn = memory.Read32(process, address - 4);
    return (insn & 0x0F000000) == 0x0B000000 || (insn & 0xFE000000) == 0xFA000000 ||
           (insn & 0x0FFFFFF0) == 0x012FFF30;
}

void DumpCode(Core::System& system, const std::string& dir) {
    auto process = system.Kernel().GetCurrentProcess();
    if (!process || !process->codeset) {
        return;
    }
    const Kernel::CodeSet& codeset = *process->codeset;
    constexpr const char* names[3] = {"text", "rodata", "data"};
    for (u32 i = 0; i < 3; i++) {
        const Kernel::CodeSet::Segment& segment = codeset.segments[i];
        if (segment.size == 0) {
            continue;
        }
        std::vector<u8> bytes(segment.size);
        system.Memory().ReadBlock(*process, segment.addr, bytes.data(), bytes.size());
        const std::string path = fmt::format("{}/code-{:016X}-{}-{:08X}.bin", dir,
                                             codeset.program_id, names[i], segment.addr);
        if (std::FILE* const file = std::fopen(path.c_str(), "wb")) {
            std::fwrite(bytes.data(), 1, bytes.size(), file);
            std::fclose(file);
        }
    }
    LOG_INFO(Kernel, "Wait trace: the code of {:016X} written to {}", codeset.program_id, dir);
}

void Finish() {
    State& state = GetState();
    state.active.store(false, std::memory_order_relaxed);
    const std::string path = state.dir + "/wait-trace.txt";
    if (std::FILE* const file = std::fopen(path.c_str(), "w")) {
        std::fwrite(state.text.data(), 1, state.text.size(), file);
        std::fclose(file);
    }
    LOG_INFO(Kernel, "Wait trace written to {} ({} bytes)", path, state.text.size());
    state.text.clear();
    state.text.shrink_to_fit();
}

} // Anonymous namespace

void Start(Core::System& system, u32 vblanks, const std::string& dir) {
    State& state = GetState();
    if (state.active.load(std::memory_order_relaxed) || vblanks == 0) {
        return;
    }
    state.dir = dir;
    state.text.clear();
    state.vblanks_left = vblanks;
    state.vblank = 0;
    state.vblank_ticks = system.CoreTiming().GetGlobalTicks();
    DumpCode(system, dir);
    auto process = system.Kernel().GetCurrentProcess();
    if (process && process->codeset) {
        const auto& text = process->codeset->CodeSegment();
        state.text += fmt::format("# title {:016X}, text {:08X}+{:X}; columns: VBlank, ms into "
                                  "it, game frame, thread, priority, kind, details, pc, lr, "
                                  "return addresses on the stack\n",
                                  process->codeset->program_id, text.addr, text.size);
    }
    state.active.store(true, std::memory_order_relaxed);
    LOG_INFO(Kernel, "Wait trace of {} VBlanks started", vblanks);
}

bool Active() {
    return GetState().active.load(std::memory_order_relaxed);
}

void NoteVBlank(Core::System& system) {
    State& state = GetState();
    if (!Active()) {
        return;
    }
    state.vblank++;
    state.vblank_ticks = system.CoreTiming().GetGlobalTicks();
    if (--state.vblanks_left == 0) {
        Finish();
    }
}

void Record(Core::System& system, const char* kind, const std::string& details) {
    State& state = GetState();
    auto& kernel = system.Kernel();
    const auto process = kernel.GetCurrentProcess();
    const Kernel::Thread* const thread = kernel.GetCurrentThreadManager().GetCurrentThread();
    if (!process || !process->codeset || !thread) {
        return;
    }
    auto& core = system.GetRunningCore();
    auto& memory = system.Memory();
    const auto& text = process->codeset->CodeSegment();
    const u32 sp = core.GetReg(13);
    std::string chain;
    u32 found = 0;
    for (u32 i = 0; i < 512 && found < 10; i++) {
        const VAddr at = sp + i * 4;
        if (!memory.IsValidVirtualAddress(*process, at)) {
            break;
        }
        const u32 value = memory.Read32(*process, at);
        if (value < text.addr + 4 || value >= text.addr + text.size) {
            continue;
        }
        if (FollowsCall(memory, *process, value)) {
            fmt::format_to(std::back_inserter(chain), " {:08X}", value);
            found++;
        }
    }
    const s64 ticks = system.CoreTiming().GetGlobalTicks() - state.vblank_ticks;
    std::string regs;
    for (int i = 0; i < 8; i++) {
        fmt::format_to(std::back_inserter(regs), "{}{:08X}", i == 0 ? "" : ",", core.GetReg(i));
    }
    fmt::format_to(std::back_inserter(state.text),
                   "v{} {:.3f} f{} th{} pr{} {} {} pc={:08X} "
                   "lr={:08X} st={} r={}\n",
                   state.vblank, static_cast<double>(ticks) / (BASE_CLOCK_RATE_ARM11 / 1000.0),
                   Common::Hitches::CurrentGameFrame(), thread->GetThreadId(),
                   thread->GetPriority(), kind, details, core.GetPC(), core.GetReg(14), chain,
                   regs);
}

} // namespace Kernel::WaitTrace

#endif
