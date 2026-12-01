// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include "core/arm/nce/nce_session.h"

#include <cstring>
#include "common/logging/log.h"
#include "core/arm/nce/nce_support.h"

namespace Core::NCE {

std::unique_ptr<Session> Session::Start(Memory::MemorySystem& memory, u32 num_cores) {
    if (!NativeExecutionWanted()) {
        return nullptr;
    }
    const int descriptor = memory.GetHostPoolDescriptor();
    const std::span<u8> pool = memory.GetHostPool();
    if (descriptor < 0 || pool.empty() || !memory.UsesHostMmu()) {
        LOG_WARNING(Core_ARM11, "Native code execution: the emulated memory has no descriptor "
                                "to share, the JIT runs the game");
        return nullptr;
    }
    Host::Options options;
    options.runner_path = RunnerPath();
    options.backing_fd = descriptor;
    options.backing_size = pool.size();
    options.num_cores = num_cores;
    // The runner's thread for the programs on the fast processors that run 32-bit code, like the
    // emulation thread. (Both on the three of a Snapdragon 865 that share one clock, so that
    // one's work keeps the clock up for the other, left the threads that draw one processor
    // less: the emulation thread's waits for them went from 0.7 to 3.5 ms a frame in Monster
    // Hunter 4 Ultimate. On the prime core alone, see RunnerCoreMask.)
    options.cpu_mask = static_cast<u32>(Tunable("cores", static_cast<long>(RunnerCoreMask())));
    // How the runner's thread waits between runs. Watching for the next for a few microseconds,
    // in which most come (the emulator has only a supervisor call to answer, most of the time).
    // Then at rest, its processor idle between events, from which it begins a run within a
    // microsecond too (the emulator sends an event with the command): for what an emulated
    // frame leaves between two runs (the frame limiter's sleep, a wait for the GPU) and a while
    // more. Then asleep in the kernel, from where it takes 50 to 150 us and more to begin a run,
    // on a processor that has been slowed down meanwhile.
    options.spin_us = 400;
    options.watch_us = static_cast<u32>(Tunable("watch_us", 10));
    options.rest_rounds = static_cast<u32>(Tunable("rest_rounds", 20'000));
    options.thread_nice = static_cast<s32>(Tunable("nice", -10));
    // Which stores into pages the renderer keeps the runner may make itself (profiling builds
    // can leave it out, to set the two side by side: `debug.azahar.nce_stores` 0)
    if (const auto guard = memory.GetWriteGuard(); guard && Tunable("stores", 1) != 0) {
        options.guard_offset = guard->offset;
        options.guard_pages = guard->pages;
        if (guard->edge_slots == NCE_EDGE_SLOTS && guard->edge_probes == NCE_EDGE_PROBES) {
            options.edge_offset = guard->edge_offset;
        }
        options.fcram_offset = guard->fcram_offset;
        options.fcram_size = guard->fcram_size;
        options.vram_offset = guard->vram_offset;
        options.vram_size = guard->vram_size;
        options.linear_address = guard->linear_address;
        options.linear_size = guard->linear_size;
        options.new_linear_address = guard->new_linear_address;
        options.new_linear_size = guard->new_linear_size;
        options.vram_address = guard->vram_address;
    }
    std::string error;
    std::unique_ptr<Session> session{new Session(memory)};
    if (const auto offset = memory.GetKernelPagesCopy()) {
        session->kernel_pages_offset = *offset;
        session->kernel_pages = pool.data() + *offset;
    }
    session->host = Host::Start(options, error);
    if (!session->host) {
        LOG_WARNING(Core_ARM11, "Native code execution not available, the JIT runs the game: {}",
                    error);
        return nullptr;
    }
    const u32 features = session->host->Features();
    LOG_INFO(Core_ARM11,
             "Native code execution: the game's code runs on the host's processor ({} cores, on "
             "host processors {:x} of those that run 32-bit code, {:x}; short-vector length {} by "
             "the host; a read of the timer costs the runner {} ns)",
             num_cores, options.cpu_mask, Aarch32CoreMask(),
             (features & NCE_FEATURE_FPSCR_LEN_IGNORED) ? "ignored" : "kept",
             session->host->RunnerCounterReadNs());
    return session;
}

Session::~Session() {
    std::scoped_lock lock{attach_mutex};
    if (attached) {
        memory.MirrorPageTable(*attached, nullptr);
        attached.reset();
    }
}

void Session::Attach(const std::shared_ptr<Memory::PageTable>& page_table) {
    std::scoped_lock lock{attach_mutex};
    if (attached == page_table) {
        return;
    }
    if (attached) {
        memory.MirrorPageTable(*attached, nullptr);
    }
    attached = page_table;
    if (attached) {
        // Laid out anew from the table (SetMirror begins with Reset)
        memory.MirrorPageTable(*attached, this);
    } else {
        Reset();
    }
}

void Session::InvalidateCode(u32 address, u32 length) {
    host->Invalidate(address, length);
}

namespace {

/// The kernel's two pages, which the page table's view leaves empty (they are not in the host
/// pool) and the runner shows from their copy
constexpr std::size_t KERNEL_PAGES_START = Memory::CONFIG_MEMORY_VADDR;
constexpr std::size_t KERNEL_PAGES_END = Memory::SHARED_PAGE_VADDR + Memory::SHARED_PAGE_SIZE;
static_assert(Memory::SHARED_PAGE_VADDR == Memory::CONFIG_MEMORY_VADDR + Memory::CONFIG_MEMORY_SIZE);

} // Anonymous namespace

void Session::SyncKernelPages(const u8* config_page, const u8* shared_page) {
    if (!kernel_pages) {
        return;
    }
    u8* const shared_copy = kernel_pages + Memory::CONFIG_MEMORY_SIZE;
    if (!kernel_pages_copied) {
        std::memcpy(kernel_pages, config_page, Memory::CONFIG_MEMORY_SIZE);
        std::memcpy(shared_copy, shared_page, Memory::SHARED_PAGE_SIZE);
        kernel_pages_copied = true;
        return;
    }
    // Before every run: only the start of each page holds anything (ConfigMem::ConfigMemDef up
    // to 0x6C, SharedPage::SharedPageDef up to 0xB0, padding behind), and it is mostly unchanged
    constexpr std::size_t USED = 0x100;
    if (std::memcmp(kernel_pages, config_page, USED) != 0) {
        std::memcpy(kernel_pages, config_page, USED);
    }
    if (std::memcmp(shared_copy, shared_page, USED) != 0) {
        std::memcpy(shared_copy, shared_page, USED);
    }
}

void Session::Map(std::size_t offset, std::size_t backing_offset, std::size_t length,
                  bool writable) {
    if (offset >= NCE_GUEST_TOP) {
        return;
    }
    const std::size_t here = std::min<std::size_t>(length, NCE_GUEST_TOP - offset);
    host->Map(static_cast<u32>(offset), backing_offset, static_cast<u32>(here), writable);
}

void Session::Unmap(std::size_t offset, std::size_t length) {
    if (offset >= NCE_GUEST_TOP) {
        return;
    }
    std::size_t end = std::min<std::size_t>(offset + length, NCE_GUEST_TOP);
    // Around the kernel's pages, which stay
    if (kernel_pages && offset < KERNEL_PAGES_END && end > KERNEL_PAGES_START) {
        if (offset < KERNEL_PAGES_START) {
            host->Unmap(static_cast<u32>(offset), static_cast<u32>(KERNEL_PAGES_START - offset));
        }
        if (end > KERNEL_PAGES_END) {
            host->Unmap(static_cast<u32>(KERNEL_PAGES_END),
                        static_cast<u32>(end - KERNEL_PAGES_END));
        }
        return;
    }
    host->Unmap(static_cast<u32>(offset), static_cast<u32>(end - offset));
}

void Session::Reset() {
    host->Reset();
    if (kernel_pages) {
        host->Map(static_cast<u32>(KERNEL_PAGES_START), kernel_pages_offset,
                  static_cast<u32>(KERNEL_PAGES_END - KERNEL_PAGES_START), false);
    }
}

} // namespace Core::NCE
