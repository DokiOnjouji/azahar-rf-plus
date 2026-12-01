// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <memory>
#include <mutex>
#include "common/common_types.h"
#include "core/arm/nce/nce_host.h"
#include "core/memory.h"

namespace Core::NCE {

/**
 * Native code execution for one session of the emulator: the runner, and the emulated address
 * space laid out in it as in the page table of the process that runs. Shared by the cores
 * (ARM_Native), which run one at a time.
 */
class Session final : public Memory::PageViewMirror {
public:
    /// Starts the runner with the emulated memory's descriptor. Null if native execution is not
    /// wanted or cannot start (said in the log); the cores then use the JIT.
    static std::unique_ptr<Session> Start(Memory::MemorySystem& memory, u32 num_cores);

    ~Session() override;

    Host& GetHost() {
        return *host;
    }

    /// The runner's address space follows this page table from now on. Cheap if it already
    /// does.
    void Attach(const std::shared_ptr<Memory::PageTable>& page_table);

    /// The code of the running process may have changed: what the runner's processor holds of it
    /// is dropped
    void InvalidateCode(u32 address, u32 length);

    /// The kernel's configuration page and shared page are not emulated memory: the runner shows
    /// a copy of them, read-only like the pages themselves, which this brings up to date. Before
    /// every run.
    void SyncKernelPages(const u8* config_page, const u8* shared_page);

    // Memory::PageViewMirror
    void Map(std::size_t offset, std::size_t backing_offset, std::size_t length,
             bool writable) override;
    void Unmap(std::size_t offset, std::size_t length) override;
    void Reset() override;

private:
    explicit Session(Memory::MemorySystem& memory_) : memory{memory_} {}

    Memory::MemorySystem& memory;
    std::unique_ptr<Host> host;
    std::shared_ptr<Memory::PageTable> attached;
    std::mutex attach_mutex;
    /// The copy of the kernel's two pages in the host pool, and where it is there
    u8* kernel_pages = nullptr;
    std::size_t kernel_pages_offset = 0;
    bool kernel_pages_copied = false;
};

} // namespace Core::NCE
