// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <mutex>
#include <utility>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/arm/arm_interface.h"
#include "core/core.h"
#include "core/file_sys/bundled_mods.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/vm_manager.h"
#include "core/loader/boot_code.h"
#include "core/memory.h"

namespace Loader::BootCode {

namespace {

/// The most a state's code (text and read-only data) may differ from the cartridge's by and be
/// taken for the same version of the game with other patches: the patches that come with the
/// app write a few kilobytes, an update of a game changes most of its code
constexpr std::size_t MAX_PATCHED_BYTES = 256 * 1024;

struct Kept {
    u64 program_id = 0;
    std::array<Segment, 3> segments{};
    std::vector<u8> made;
    std::vector<u8> cartridge;
    u32 own_data_size = 0;
    std::string patch;
};

std::mutex mutex;
Kept kept;

/// Bytes at which a and b differ over [offset, offset + size) (each as far as it reaches)
std::size_t CountDiffering(const std::vector<u8>& a, const std::vector<u8>& b, std::size_t offset,
                           std::size_t size) {
    std::size_t count = 0;
    for (std::size_t i = offset; i < offset + size; i++) {
        const bool in_a = i < a.size();
        const bool in_b = i < b.size();
        if (in_a != in_b || (in_a && a[i] != b[i])) {
            count++;
        }
    }
    return count;
}

void Refuse(const std::string& why) {
    LOG_WARNING(Loader, "Save state: the game's code left as the state has it: {}", why);
    if (!kept.patch.empty()) {
        FileSys::BundledMods::AddNotice(
            fmt::format("{} is not in use after loading this save state: {}. Start the game "
                        "anew to use it.",
                        kept.patch, why));
    }
}

} // namespace

void Keep(u64 program_id, const std::array<Segment, 3>& segments, std::vector<u8> made,
          std::vector<u8> cartridge, u32 own_data_size, std::string patch) {
    std::scoped_lock lock{mutex};
    kept = Kept{
        .program_id = program_id,
        .segments = segments,
        .made = std::move(made),
        .cartridge = std::move(cartridge),
        .own_data_size = own_data_size,
        .patch = std::move(patch),
    };
}

void Restore(Core::System& system) {
    std::scoped_lock lock{mutex};
    if (kept.program_id == 0) {
        return;
    }
    std::shared_ptr<Kernel::Process> process;
    for (const auto& candidate : system.Kernel().GetProcessList()) {
        if (candidate->codeset && candidate->codeset->program_id == kept.program_id) {
            process = candidate;
            break;
        }
    }
    if (!process) {
        return;
    }
    Kernel::CodeSet& state = *process->codeset;
    const Segment& text = kept.segments[0];
    const Segment& ro = kept.segments[1];
    const Segment& data = kept.segments[2];

    // The same version of the game: its code laid out as this boot's, and the same but for what
    // patches wrote
    for (std::size_t i = 0; i < 2; i++) {
        if (state.segments[i].addr != kept.segments[i].addr ||
            state.segments[i].size != kept.segments[i].size ||
            state.segments[i].offset != kept.segments[i].offset) {
            Refuse("it was saved with another version of the game");
            return;
        }
    }
    if (state.DataSegment().addr != data.addr || state.DataSegment().offset != data.offset) {
        Refuse("it was saved with another version of the game");
        return;
    }
    const std::size_t differing =
        CountDiffering(state.memory, kept.cartridge, text.offset, text.size) +
        CountDiffering(state.memory, kept.cartridge, ro.offset, ro.size);
    if (differing > MAX_PATCHED_BYTES) {
        Refuse("it was saved with another version of the game");
        return;
    }

    auto& memory = system.Memory();

    // The memory a mod keeps its own state in, after the game's .bss, where the state has less
    const u32 state_data_size = state.DataSegment().size;
    u32 mapped = 0;
    if (state_data_size < data.size) {
        VAddr out{};
        const Result result = process->HeapAllocate(
            &out, data.addr + state_data_size, data.size - state_data_size,
            Kernel::VMAPermission::ReadWrite, Kernel::MemoryState::Private, true);
        if (result != ResultSuccess) {
            Refuse("the memory it needs is not free in it");
            return;
        }
        mapped = data.size - state_data_size;
    }

    // Text and read-only data as this boot made them: the game never writes them
    std::vector<std::pair<VAddr, u32>> rewritten;
    std::size_t rewritten_bytes = 0;
    std::vector<u8> current;
    for (const Segment* segment : {&text, &ro}) {
        current.resize(segment->size);
        memory.ReadBlock(*process, segment->addr, current.data(), segment->size);
        const u8* want = kept.made.data() + segment->offset;
        u32 i = 0;
        while (i < segment->size) {
            if (current[i] == want[i]) {
                i++;
                continue;
            }
            u32 end = i + 1;
            while (end < segment->size && current[end] != want[end]) {
                end++;
            }
            memory.WriteBlock(*process, segment->addr + i, want + i, end - i);
            rewritten.emplace_back(segment->addr + i, end - i);
            rewritten_bytes += end - i;
            i = end;
        }
    }

    // Of the writable data: what this boot's patches set, and what the state's boot's patches
    // set that this boot's did not, where the game still has the value it started with
    std::size_t data_bytes = 0;
    const u32 data_size = std::min(data.size, state_data_size);
    current.resize(data_size);
    memory.ReadBlock(*process, data.addr, current.data(), data_size);
    for (u32 i = 0; i < data_size; i++) {
        const std::size_t at = data.offset + i;
        const u8 cartridge = at < kept.cartridge.size() ? kept.cartridge[at] : 0;
        const u8 want = at < kept.made.size() ? kept.made[at] : 0;
        const u8 started = at < state.memory.size() ? state.memory[at] : 0;
        if ((want == cartridge && started == cartridge) || started == want ||
            current[i] != started) {
            continue;
        }
        memory.WriteBlock(*process, data.addr + i, &want, 1);
        data_bytes++;
    }

    // Where the code changed, the mod's own memory starts anew, as at a boot: what an older
    // version of it, or another mod, left there would be read the wrong way
    if (rewritten_bytes != 0 && data.size > kept.own_data_size) {
        const std::vector<u8> zeros(data.size - kept.own_data_size, 0);
        memory.WriteBlock(*process, data.addr + kept.own_data_size, zeros.data(), zeros.size());
    }

    // The process's code set as this boot's, for states saved from here on
    const std::size_t total = std::max(kept.made.size(), state.memory.size());
    state.memory.resize(total, 0);
    std::copy(kept.made.begin(), kept.made.end(), state.memory.begin());
    state.DataSegment().size = std::max(state_data_size, data.size);

    for (const auto& [address, size] : rewritten) {
        for (u32 core = 0; core < system.GetNumCores(); core++) {
            system.GetCore(core).InvalidateCacheRange(address, size);
        }
    }

    if (rewritten_bytes == 0 && data_bytes == 0 && mapped == 0) {
        LOG_INFO(Loader, "Save state: the game's code is this boot's ({})",
                 kept.patch.empty() ? "no patch" : kept.patch);
        return;
    }
    LOG_INFO(Loader,
             "Save state: the game's code made as this boot made it ({}): {} bytes of code in {} "
             "places rewritten, {} bytes of data, {} bytes of memory mapped for the mod",
             kept.patch.empty() ? "no patch" : kept.patch, rewritten_bytes, rewritten.size(),
             data_bytes, mapped);
}

} // namespace Loader::BootCode
