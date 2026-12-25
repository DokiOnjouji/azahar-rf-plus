// Copyright 2020-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <array>
#include <chrono>
#include <limits>
#include <sstream>
#include <string_view>
#include <cryptopp/hex.h>
#include <fmt/ranges.h>
#include <xxhash.h>
#include "common/archives.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/swap.h"
#include "common/zstd_compression.h"
#include "core/arm/arm_interface.h"
#include "core/core.h"
#include "core/file_sys/bundled_mods.h"
#include "core/heuristics/savestate_compatibility_policy.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/loader/boot_code.h"
#include "core/loader/loader.h"
#include "core/memory.h"
#include "core/movie.h"
#include "core/savestate.h"
#include "network/network.h"

namespace Core {

#pragma pack(push, 1)
struct AzrfSaveStateMetaV1 {
    std::array<u8, 4> magic{};       ///< {'A', 'Z', 'R', 'F'}
    u16_le meta_version{};           ///< SaveStateCompatibilityPolicy::Thresholds::META_VERSION
    u16_le schema_version{};         ///< SaveStateCompatibilityPolicy::Thresholds::CURRENT_SCHEMA_VERSION
    u32_le hw_flags{};               ///< bit 0: is_new_3ds, bits 8..15: mem_mode, bit 16: ext_code, bit 17: ext_exhdr
    u32_le extra_bss_size{};         ///< Extra .bss bytes allocated beyond the game's own .bss
    u64_le base_code_hash{};         ///< CityHash64 of unpatched cartridge .text + .rodata
    u64_le patched_code_hash{};      ///< CityHash64 of patched boot .text + .rodata
    std::array<char, 64> mod_name{}; ///< Null-terminated active mod summary
    u64_le payload_size{};           ///< Compressed ZSTD payload byte count (0 = absent / legacy)
    u64_le payload_xxh3{};           ///< XXH3-64 hash of compressed ZSTD payload bytes
    std::array<u8, 16> spare{};      ///< Reserved zeroed bytes for forward extension
};
static_assert(sizeof(AzrfSaveStateMetaV1) == 128, "AzrfSaveStateMetaV1 must be 128 bytes");

struct CSTHeader {
    std::array<u8, 4> filetype{};    /// Unique Identifier to check the file type (always "CST"0x1B)
    u64_le program_id{};             /// ID of the ROM being executed. Also called title_id
    std::array<u8, 20> revision{};   /// Git hash of the revision this savestate was created with
    u64_le time{};                   /// The time when this save state was created
    std::array<u8, 20> build_name{}; /// The build name (Canary/Nightly) with the version number
    u32_le zero{};                   /// Should be zero, just in case.
    std::array<u8, 20> build_version{}; /// Latest build version, used as compatibility.
    u32_le zero_2{};                    /// Should be zero, just in case.

    AzrfSaveStateMetaV1 azrf_meta{}; /// Azahar RF compatibility metadata (all zeros in legacy files)
    std::array<u8, 40> reserved{};   /// Make heading 256 bytes so it has consistent size
};
static_assert(sizeof(CSTHeader) == 256, "CSTHeader should be 256 bytes");
#pragma pack(pop)

constexpr std::array<u8, 4> header_magic_bytes{{'C', 'S', 'T', 0x1B}};
constexpr std::array<u8, 4> azrf_meta_magic{{
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_0,
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_1,
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_2,
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_3,
}};
constexpr u32 AZRF_HW_FLAG_NEW_3DS = 1u << 0;
constexpr u32 AZRF_HW_FLAG_EXT_CODE = 1u << 16;
constexpr u32 AZRF_HW_FLAG_EXT_EXHEADER = 1u << 17;

static std::string FixedNullTerminatedString(const char* data, std::size_t max_len) {
    const std::size_t len = strnlen(data, max_len);
    return std::string(data, len);
}

static SaveStateCompatibilityPolicy::RuntimeContext BuildRuntimeContext(u64 program_id) {
    SaveStateCompatibilityPolicy::RuntimeContext ctx{};
    ctx.is_new_3ds = Settings::values.is_new_3ds.GetValue();

    const System& system = System::GetInstance();
    if (system.IsPoweredOn()) {
        u64 active_title_id = 0;
        if (system.GetAppLoader().ReadProgramId(active_title_id) == Loader::ResultStatus::Success &&
            active_title_id == program_id) {
            ctx.game_booted = true;
            ctx.memory_mode = system.GetCurrentMemoryMode();
            const auto snap = Loader::BootCode::CurrentSnapshot(program_id);
            if (snap.valid) {
                ctx.base_code_hash = snap.base_code_hash;
                ctx.patched_code_hash = snap.patched_code_hash;
                ctx.extra_bss_size = snap.extra_bss_size;
                ctx.has_external_code_patch = snap.has_external_code_patch;
                ctx.has_external_exheader = snap.has_external_exheader;
                ctx.mod_name = snap.mod_name;
            }
        }
    }
    return ctx;
}

static void FillAzrfMeta(AzrfSaveStateMetaV1& meta, u64 program_id, u8 memory_mode) {
    meta = {};
    meta.magic = azrf_meta_magic;
    meta.meta_version = SaveStateCompatibilityPolicy::Thresholds::META_VERSION;
    meta.schema_version = SaveStateCompatibilityPolicy::Thresholds::CURRENT_SCHEMA_VERSION;
    u32 flags = 0;
    if (Settings::values.is_new_3ds.GetValue()) {
        flags |= AZRF_HW_FLAG_NEW_3DS;
    }
    flags |= (static_cast<u32>(memory_mode) & 0xFFu) << 8;
    const auto snap = Loader::BootCode::CurrentSnapshot(program_id);
    if (snap.valid) {
        if (snap.has_external_code_patch) {
            flags |= AZRF_HW_FLAG_EXT_CODE;
        }
        if (snap.has_external_exheader) {
            flags |= AZRF_HW_FLAG_EXT_EXHEADER;
        }
        meta.extra_bss_size = snap.extra_bss_size;
        meta.base_code_hash = snap.base_code_hash;
        meta.patched_code_hash = snap.patched_code_hash;
        const std::size_t copy_len =
            std::min(snap.mod_name.size(), SaveStateCompatibilityPolicy::Thresholds::MAX_MOD_NAME_LEN);
        std::memcpy(meta.mod_name.data(), snap.mod_name.data(), copy_len);
    }
    meta.hw_flags = flags;
}

static bool HasAzrfMeta(const CSTHeader& header) {
    return header.azrf_meta.magic == azrf_meta_magic;
}

static void VerifyCompressedPayloadXxh3(FileUtil::IOFile& file, u64 expected_size,
                                        u64 expected_hash) {
    constexpr std::array<u8, 4> zstd_magic{0x28, 0xB5, 0x2F, 0xFD};
    const u64 file_size = file.GetSize();
    if (file_size < sizeof(CSTHeader) || (file_size - sizeof(CSTHeader)) != expected_size ||
        expected_size < zstd_magic.size()) {
        throw std::runtime_error("Corrupted or truncated savestate payload");
    }
    XXH3_state_t* const state = XXH3_createState();
    if (!state) {
        throw std::runtime_error("Could not allocate payload verifier");
    }
    SCOPE_EXIT({ XXH3_freeState(state); });
    XXH3_64bits_reset(state);

    std::array<u8, 128 * 1024> buf{};
    u64 total_read = 0;
    while (total_read < expected_size) {
        const std::size_t to_read =
            static_cast<std::size_t>(std::min<u64>(buf.size(), expected_size - total_read));
        const std::size_t n = file.ReadBytes(buf.data(), to_read);
        if (!file.IsGood() || n == 0) {
            throw std::runtime_error("Truncated savestate payload");
        }
        if (total_read == 0 && (n < zstd_magic.size() ||
                                !std::equal(zstd_magic.begin(), zstd_magic.end(), buf.begin()))) {
            throw std::runtime_error("Corrupted or truncated savestate payload");
        }
        XXH3_64bits_update(state, buf.data(), n);
        total_read += n;
    }
    if (XXH3_64bits_digest(state) != expected_hash) {
        throw std::runtime_error("Corrupted savestate payload (checksum mismatch)");
    }
}

static bool IsLegacyAzaharRfTag(std::string_view tag) {
    // Azahar RF CI release tags have the form "<hex>-rc" (e.g. "c6b535df8-rc"), and local/dev
    // builds have empty or "0" build_version with a 7-9 char hex build_name.
    if (tag.empty() || tag == "0") {
        return true;
    }
    if (tag.size() >= 10 && tag.ends_with("-rc")) {
        const std::string_view prefix = tag.substr(0, tag.size() - 3);
        return std::all_of(prefix.begin(), prefix.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        });
    }
    return false;
}

static u64 SteadyNowMs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

static std::string GetSaveStatePath(u64 program_id, u64 movie_id, u32 slot) {
    if (movie_id) {
        return fmt::format("{}{:016X}.movie{:016X}.{:02d}.cst",
                           FileUtil::GetUserPath(FileUtil::UserPath::StatesDir), program_id,
                           movie_id, slot);
    } else {
        return fmt::format("{}{:016X}.{:02d}.cst",
                           FileUtil::GetUserPath(FileUtil::UserPath::StatesDir), program_id, slot);
    }
}

static bool ValidateSaveState(const CSTHeader& header, SaveStateInfo& info, u64 program_id,
                              u64 movie_id) {
    const auto path = GetSaveStatePath(program_id, movie_id, info.slot);
    if (header.filetype != header_magic_bytes) {
        LOG_WARNING(Core, "Invalid save state file {}", path);
        return false;
    }
    info.time = header.time;

    if (header.program_id != program_id) {
        LOG_WARNING(Core, "Save state file isn't for the current game {}", path);
        return false;
    }
    const std::string revision = fmt::format("{:02x}", fmt::join(header.revision, ""));
    const std::string build_name =
        header.zero == 0 ? FixedNullTerminatedString(
                               reinterpret_cast<const char*>(header.build_name.data()),
                               header.build_name.size())
                         : "";
    const std::string build_version =
        header.zero_2 == 0 ? FixedNullTerminatedString(
                                 reinterpret_cast<const char*>(header.build_version.data()),
                                 header.build_version.size())
                           : "";

    info.build_name = build_name;
    info.build_version = build_version;

    const bool has_meta = HasAzrfMeta(header);
    const std::string meta_mod_name =
        has_meta ? FixedNullTerminatedString(header.azrf_meta.mod_name.data(),
                                             header.azrf_meta.mod_name.size())
                 : std::string{};
    const u32 hw_flags = has_meta ? static_cast<u32>(header.azrf_meta.hw_flags) : 0u;

    SaveStateCompatibilityPolicy::HeaderInput header_input{
        .build_name = build_name,
        .build_version = build_version,
        .has_azrf_meta = has_meta,
        .meta_version = has_meta ? static_cast<u16>(header.azrf_meta.meta_version) : u16{0},
        .schema_version = has_meta ? static_cast<u16>(header.azrf_meta.schema_version) : u16{0},
        .is_new_3ds = (hw_flags & AZRF_HW_FLAG_NEW_3DS) != 0,
        .memory_mode = static_cast<u8>((hw_flags >> 8) & 0xFFu),
        .has_external_code_patch = (hw_flags & AZRF_HW_FLAG_EXT_CODE) != 0,
        .has_external_exheader = (hw_flags & AZRF_HW_FLAG_EXT_EXHEADER) != 0,
        .extra_bss_size = has_meta ? static_cast<u32>(header.azrf_meta.extra_bss_size) : 0u,
        .base_code_hash = has_meta ? static_cast<u64>(header.azrf_meta.base_code_hash) : 0u,
        .patched_code_hash = has_meta ? static_cast<u64>(header.azrf_meta.patched_code_hash) : 0u,
        .mod_name = meta_mod_name,
    };

    const auto runtime_ctx = BuildRuntimeContext(program_id);
    const auto eval = SaveStateCompatibilityPolicy::EvaluateHeader(header_input, runtime_ctx);
    info.risk_flags = eval.risk_flags;
    info.warning_summary = eval.summary;

    if (revision == Common::g_scm_rev && !eval.HasRisk()) {
        info.status = SaveStateInfo::ValidationStatus::OK;
    } else if (has_meta) {
        const bool schema_ok =
            (eval.risk_flags & SaveStateCompatibilityPolicy::RiskSchemaMismatch) == 0;
        info.status = schema_ok ? SaveStateInfo::ValidationStatus::RevisionMismatch
                                : SaveStateInfo::ValidationStatus::BuildMismatch;
    } else {
        const std::string_view current_build_version{Common::g_build_version};
        const bool foreign =
            (eval.risk_flags & SaveStateCompatibilityPolicy::RiskForeignBuild) != 0;
        const bool rf_legacy_ok = !foreign && IsLegacyAzaharRfTag(info.build_version);
        const bool build_matches = current_build_version == info.build_version ||
                                   (info.build_version.empty() && current_build_version == "0") ||
                                   rf_legacy_ok;
        info.status = build_matches ? SaveStateInfo::ValidationStatus::RevisionMismatch
                                    : SaveStateInfo::ValidationStatus::BuildMismatch;
    }
    return true;
}

std::vector<SaveStateInfo> ListSaveStates(u64 program_id, u64 movie_id) {
    std::vector<SaveStateInfo> result;
    result.reserve(SaveStateSlotCount);
    for (u32 slot = 0; slot <= SaveStateSlotCount; ++slot) {
        const auto path = GetSaveStatePath(program_id, movie_id, slot);
        if (!FileUtil::Exists(path)) {
            continue;
        }

        SaveStateInfo info;
        info.slot = slot;

        FileUtil::IOFile file(path, "rb");
        if (!file) {
            LOG_ERROR(Core, "Could not open file {}", path);
            continue;
        }
        CSTHeader header;
        if (file.GetSize() < sizeof(header)) {
            LOG_ERROR(Core, "File too small {}", path);
            continue;
        }
        if (file.ReadBytes(&header, sizeof(header)) != sizeof(header)) {
            LOG_ERROR(Core, "Could not read from file {}", path);
            continue;
        }
        if (!ValidateSaveState(header, info, program_id, movie_id)) {
            continue;
        }

        result.emplace_back(std::move(info));
    }
    return result;
}

SaveStateInfo GetSaveStateInfo(u64 program_id, u64 movie_id, u32 slot) {
    SaveStateInfo info{};
    info.slot = std::numeric_limits<u32>::max();

    const auto path = GetSaveStatePath(program_id, movie_id, slot);
    if (!FileUtil::Exists(path)) {
        return info;
    }

    FileUtil::IOFile file(path, "rb");
    if (!file) {
        LOG_ERROR(Core, "Could not open file {}", path);
        return info;
    }
    CSTHeader header;
    if (file.GetSize() < sizeof(header)) {
        LOG_ERROR(Core, "File too small {}", path);
        return info;
    }
    if (file.ReadBytes(&header, sizeof(header)) != sizeof(header)) {
        LOG_ERROR(Core, "Could not read from file {}", path);
        return info;
    }
    if (ValidateSaveState(header, info, program_id, movie_id)) {
        info.slot = slot;
    }
    return info;
}

void System::SaveState(u32 slot) const {
    if (app_loader) {
        if (!app_loader->SupportsSaveStates()) {
            throw std::runtime_error("Savestates are not supported by the current application "
                                     "loader (Artic Base).");
        }
    }

    const u64 movie_id = movie.GetCurrentMovieID();
    const auto path = GetSaveStatePath(title_id, movie_id, slot);
    if (!FileUtil::CreateFullPath(path)) {
        throw std::runtime_error("Could not create path " + path);
    }

    const bool use_atomic_tmp = FileUtil::CanAtomicRename();
    const std::string write_path = use_atomic_tmp ? (path + ".azahar_tmp") : path;

    FileUtil::IOFile file(write_path, "wb");
    if (!file.IsOpen()) {
        throw std::runtime_error("Could not open file " + write_path);
    }

    // Serialize and compress straight to the file: the full uncompressed state is never held in
    // memory. Holding it (plus the compressed copy) spiked transient memory use by several
    // hundred MB per save, enough for low-memory killers to take the app down on devices with
    // little RAM. The load path already streams the same way.
    try {
        CSTHeader header{};
        header.filetype = header_magic_bytes;
        header.program_id = title_id;
        std::string rev_bytes;
        CryptoPP::StringSource ss(Common::g_scm_rev, true,
                                  new CryptoPP::HexDecoder(new CryptoPP::StringSink(rev_bytes)));
        std::memcpy(header.revision.data(), rev_bytes.data(), sizeof(header.revision));
        header.time = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
        const std::string build_fullname = Common::g_build_fullname;
        std::memset(header.build_name.data(), 0, sizeof(header.build_name));
        std::memcpy(header.build_name.data(), build_fullname.c_str(),
                    std::min(build_fullname.length(), sizeof(header.build_name) - 1));

        const std::string build_version = Common::g_build_version;
        std::memset(header.build_version.data(), 0, sizeof(header.build_version));
        std::memcpy(header.build_version.data(), build_version.c_str(),
                    std::min(build_version.length(), sizeof(header.build_version) - 1));
        FillAzrfMeta(header.azrf_meta, title_id, GetCurrentMemoryMode());

        if (file.WriteBytes(&header, sizeof(header)) != sizeof(header)) {
            throw std::runtime_error("Could not write to file " + path);
        }

        XXH3_state_t* const xxh3_state = XXH3_createState();
        SCOPE_EXIT({
            if (xxh3_state) {
                XXH3_freeState(xxh3_state);
            }
        });
        if (xxh3_state) {
            XXH3_64bits_reset(xxh3_state);
        }
        u64 payload_size = 0;

        Common::Compression::ZstdOStreamBuf zstd_buf{
            [&file, xxh3_state, &payload_size](const u8* src, std::size_t len) -> std::size_t {
                const std::size_t written = file.WriteBytes(src, len);
                if (!file.IsGood()) {
                    return std::numeric_limits<std::size_t>::max();
                }
                payload_size += written;
                if (xxh3_state && written > 0) {
                    XXH3_64bits_update(xxh3_state, src, written);
                }
                return written;
            }};
        std::ostream sstream{&zstd_buf};
        sstream.exceptions(std::ios_base::badbit);

        oarchive oa{sstream};
        oa&* this;

        if (!zstd_buf.Complete()) {
            throw std::runtime_error("Could not write to file " + path);
        }
        if (xxh3_state && payload_size > 0 && file.Seek(0, SEEK_SET)) {
            header.azrf_meta.payload_size = payload_size;
            header.azrf_meta.payload_xxh3 = XXH3_64bits_digest(xxh3_state);
            if (file.WriteBytes(&header, sizeof(header)) != sizeof(header)) {
                throw std::runtime_error("Could not finalize header for " + path);
            }
        }
        if (!(file.IsGood() && file.Sync() && file.Close())) {
            throw std::runtime_error("Could not write to file " + path);
        }
    } catch (...) {
        file.Close();
        if (use_atomic_tmp) {
            FileUtil::Delete(write_path);
        }
        throw;
    }

    if (use_atomic_tmp) {
        if (!FileUtil::Rename(write_path, path)) {
            FileUtil::Delete(write_path);
            throw std::runtime_error("Could not atomically commit save state " + path);
        }
        FileUtil::SyncDirectory(std::string(FileUtil::GetParentPath(path)));
    }
}

void System::LoadState(u32 slot, bool allow_risky) {
    if (app_loader) {
        if (!app_loader->SupportsSaveStates()) {
            throw std::runtime_error("Savestates are not supported by the current application "
                                     "loader (Artic Base)");
        }
    }
    auto room_member = Network::GetRoomMember().lock();
    if (room_member && room_member->IsConnected()) {
        throw std::runtime_error("Unable to load while connected to multiplayer");
    }

    const auto t0 = std::chrono::steady_clock::now();
    const u64 movie_id = movie.GetCurrentMovieID();
    const auto path = GetSaveStatePath(title_id, movie_id, slot);

    FileUtil::IOFile file(path, "rb");
    if (!file) {
        throw std::runtime_error("Could not open file at " + path);
    }

    // load header
    CSTHeader header;
    if (file.ReadBytes(&header, sizeof(header)) != sizeof(header)) {
        throw std::runtime_error("Could not read from file at " + path);
    }

    // validate header
    SaveStateInfo info;
    info.slot = slot;
    if (!ValidateSaveState(header, info, title_id, movie_id)) {
        throw std::runtime_error("Invalid savestate");
    }
    if (info.status == SaveStateInfo::ValidationStatus::BuildMismatch && !allow_risky) {
        throw std::runtime_error("Savestate build mismatch");
    }
    if (info.risk_flags != 0) {
        LOG_WARNING(Core, "Loading save state slot {} with compatibility risk flags 0x{:X}: {}",
                    slot, info.risk_flags, info.warning_summary);
    }

    const auto read_file = [&file](u8* dst, std::size_t len) -> std::size_t {
        const std::size_t n = file.ReadBytes(dst, len);
        if (!file.IsGood()) {
            return std::numeric_limits<std::size_t>::max();
        }
        return n;
    };

    // Verify payload integrity before Shutdown(true) tears down the running game.
    // Azahar RF states embed a compressed-payload XXH3-64 hash + size in CSTHeader::azrf_meta,
    // avoiding double ZSTD decompression while warming the page cache (~5-15 ms vs ~250-400 ms).
    // Legacy states without an embedded payload hash fall back to full ZSTD stream verification.
    if (HasAzrfMeta(header) && header.azrf_meta.payload_size != 0) {
        VerifyCompressedPayloadXxh3(file, header.azrf_meta.payload_size,
                                    header.azrf_meta.payload_xxh3);
    } else {
        Common::Compression::VerifyZstdStream(read_file);
    }
    if (!file.Seek(static_cast<s64>(sizeof(header)), SEEK_SET)) {
        throw std::runtime_error("Could not read from file at " + path);
    }

    const auto t_verified = std::chrono::steady_clock::now();
    Common::Compression::ZstdIStreamBuf zstd_buf{read_file};
    std::istream sstream{&zstd_buf};
    sstream.exceptions(std::ios_base::badbit);

    last_boot_code_restore_report = {};
    // Deserialize directly from streaming ZSTD decompression (zero full-state RAM copies)
    iarchive ia{sstream};
    ia&* this;
    // Drain end-of-frame trailer so ZSTD always verifies the content checksum and frame completion,
    // and check for unexpected trailing uncompressed bytes (silent serialization drift).
    std::size_t trailing_bytes = 0;
    while (zstd_buf.sbumpc() != std::char_traits<char>::eof()) {
        trailing_bytes++;
        if (trailing_bytes >= 64) {
            break;
        }
    }

    // Sanity-check restored active application threads' PC/SP against mapped guest virtual memory.
    bool unmapped_thread_context = false;
    if (kernel && memory) {
        const u32 num_cores = GetNumCores();
        for (u32 core_id = 0; core_id < num_cores && !unmapped_thread_context; ++core_id) {
            const auto& tm = kernel->GetThreadManager(core_id);
            const Kernel::Thread* current_thread = tm.GetCurrentThread();
            for (const auto& thread : tm.GetThreadList()) {
                if (!thread || thread->status == Kernel::ThreadStatus::Dead ||
                    thread->status == Kernel::ThreadStatus::Dormant) {
                    continue;
                }
                const auto proc = thread->owner_process.lock();
                if (!proc || !proc->codeset || proc->codeset->program_id != title_id) {
                    continue;
                }
                const bool is_current = (thread.get() == current_thread);
                const bool use_live_cpu =
                    is_current && core_id < cpu_cores.size() && cpu_cores[core_id] != nullptr;
                const VAddr pc =
                    (use_live_cpu ? cpu_cores[core_id]->GetPC() : thread->context.cpu_registers[15]) &
                    ~1u;
                const VAddr sp = use_live_cpu ? cpu_cores[core_id]->GetReg(13)
                                              : thread->context.cpu_registers[13];
                // On ARM32 full-descending stacks, a newly created or empty-stack thread may have
                // SP equal to the exclusive top-of-stack boundary (so SP-4 is mapped while SP is
                // one byte past the page end). Accept either SP or SP-4 as mapped.
                const bool sp_valid =
                    sp == 0 || memory->IsValidVirtualAddress(*proc, sp) ||
                    (sp >= 4 && memory->IsValidVirtualAddress(*proc, sp - 4));
                if (pc == 0 || !memory->IsValidVirtualAddress(*proc, pc) || !sp_valid) {
                    LOG_WARNING(Core,
                                "Save state slot {} thread '{}' has unmapped context (PC=0x{:08X}, "
                                "SP=0x{:08X})",
                                slot, thread->name, pc, sp);
                    unmapped_thread_context = true;
                    break;
                }
            }
        }
    }

    const auto outcome = SaveStateCompatibilityPolicy::EvaluateLoadOutcome({
        .header_risk_flags = info.risk_flags,
        .has_azrf_meta = HasAzrfMeta(header),
        .trailing_uncompressed_bytes = trailing_bytes,
        .boot_code_refused = last_boot_code_restore_report.refused,
        .boot_code_refusal_reason = last_boot_code_restore_report.refusal_reason,
        .boot_code_rewritten_bytes = last_boot_code_restore_report.code_rewritten_bytes,
        .boot_code_data_bytes = last_boot_code_restore_report.data_rewritten_bytes,
        .boot_code_mapped_bss_bytes = last_boot_code_restore_report.mapped_bss_bytes,
        .unmapped_thread_context = unmapped_thread_context,
    });

    std::string combined_summary = info.warning_summary;
    if (!outcome.notice.empty()) {
        if (!combined_summary.empty()) {
            combined_summary += "; ";
        }
        combined_summary += outcome.notice;
        LOG_WARNING(Core, "Save state slot {} load-time integrity warning: {}", slot,
                    outcome.notice);
        if (!last_boot_code_restore_report.refused) {
            FileSys::BundledMods::AddNotice(
                fmt::format("Save state slot {} warning: {}. If the game crashes, restart from an "
                            "in-game save.",
                            slot, outcome.notice));
        }
    }
    savestate_compat_policy.RecordLoadedSlot(slot, outcome.combined_risk_flags,
                                             outcome.legacy_code_rewritten, SteadyNowMs(),
                                             std::move(combined_summary));

    const auto t_done = std::chrono::steady_clock::now();
    const auto total_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_done - t0).count();
    const auto verify_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_verified - t0).count();
    const auto deser_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_done - t_verified).count();
    LOG_INFO(Core, "LoadState slot {} finished in {} ms (verify {} ms, stream+restore {} ms)", slot,
             total_ms, verify_ms, deser_ms);
}

std::vector<u8> System::SaveStateBuffer() const {
    std::ostringstream sstream{std::ios_base::binary};
    // Serialize
    oarchive oa{sstream};
    oa&* this;

    const std::string& str{sstream.str()};
    const auto data = std::span<const u8>{reinterpret_cast<const u8*>(str.data()), str.size()};
    auto buffer = Common::Compression::CompressDataZSTDDefault(data);
    if (buffer.empty()) {
        throw std::runtime_error("Could not compress save state");
    }

    CSTHeader header{};
    header.filetype = header_magic_bytes;
    header.program_id = title_id;
    std::string rev_bytes;
    CryptoPP::StringSource ss(Common::g_scm_rev, true,
                              new CryptoPP::HexDecoder(new CryptoPP::StringSink(rev_bytes)));
    std::memcpy(header.revision.data(), rev_bytes.data(), sizeof(header.revision));
    header.time = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    const std::string build_fullname = Common::g_build_fullname;
    std::memset(header.build_name.data(), 0, sizeof(header.build_name));
    std::memcpy(header.build_name.data(), build_fullname.c_str(),
                std::min(build_fullname.length(), sizeof(header.build_name) - 1));

    const std::string build_version = Common::g_build_version;
    std::memset(header.build_version.data(), 0, sizeof(header.build_version));
    std::memcpy(header.build_version.data(), build_version.c_str(),
                std::min(build_version.length(), sizeof(header.build_version) - 1));
    FillAzrfMeta(header.azrf_meta, title_id, GetCurrentMemoryMode());
    header.azrf_meta.payload_size = static_cast<u64>(buffer.size());
    header.azrf_meta.payload_xxh3 = XXH3_64bits(buffer.data(), buffer.size());

    std::vector<u8> result((u8*)&header, (u8*)&header + sizeof(header));
    std::copy(buffer.begin(), buffer.end(), std::back_inserter(result));

    return result;
}

bool System::LoadStateBuffer(std::vector<u8> buffer) {
    CSTHeader header;

    if (buffer.size() < sizeof(header)) {
        LOG_ERROR(Core, "Save state too small");
        return false;
    }

    header = *((CSTHeader*)buffer.data());

    if (header.filetype != header_magic_bytes) {
        LOG_ERROR(Core, "Invalid save state");
        return false;
    }

    if (header.program_id != title_id) {
        LOG_ERROR(Core, "Save state isn't for the current game");
        return false;
    }
    std::string revision = fmt::format("{:02x}", fmt::join(header.revision, ""));
    if (revision != Common::g_scm_rev) {
        LOG_ERROR(Core,
                  "Save state file created from a different revision (core: {}, savestate: {})",
                  Common::g_scm_rev, revision);
        return false;
    }

    const std::span<const u8> compressed{buffer.data() + sizeof(CSTHeader),
                                         buffer.size() - sizeof(CSTHeader)};
    constexpr std::array<u8, 4> zstd_magic{0x28, 0xB5, 0x2F, 0xFD};
    if (compressed.size() < zstd_magic.size() ||
        !std::equal(zstd_magic.begin(), zstd_magic.end(), compressed.begin())) {
        LOG_ERROR(Core, "Corrupted or truncated save state payload");
        return false;
    }
    Common::Compression::ZstdIStreamBuf zstd_buf{compressed};
    std::istream sstream{&zstd_buf};
    sstream.exceptions(std::ios_base::badbit);

    // Deserialize
    iarchive ia{sstream};
    ia&* this;
    // Drain end-of-frame trailer so ZSTD always verifies the content checksum and frame completion.
    zstd_buf.sgetc();

    return true;
}

} // namespace Core
