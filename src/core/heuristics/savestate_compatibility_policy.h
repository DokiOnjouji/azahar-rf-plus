// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Core {

/**
 * Pure-C++ save-state compatibility and integrity policy.
 *
 * Distinguishes safe Azahar RF save states (including pre-metadata Azahar RF slots) from
 * save states that carry concrete risk of guest corruption or crashes (e.g. Issue #20):
 * - Foreign emulator / mainline Azahar release headers (212x.y, Citra Canary/Nightly, etc.)
 *   without false-positiving on legacy Azahar RF hex-rev or *-rc slots.
 * - Explicit Azahar RF serialization schema version mismatches (not git commit churn).
 * - Hardware mode (New 3DS / memory mode), base cartridge code version, or high-risk mod /
 *   .bss / external-patch mismatches.
 * - Load-time structural hazards: trailing unconsumed ZSTD bytes (silent archive drift),
 *   heavy BootCode .data/.bss rewrites or refusals, and unmapped restored thread PC/SP.
 * - Post-load crash attribution when a guest fatal error occurs shortly after loading a
 *   flagged or rewritten slot.
 */
class SaveStateCompatibilityPolicy {
public:
    struct Thresholds {
        /// Magic byte 0 ('A') marking an Azahar RF metadata block inside CSTHeader::reserved.
        static constexpr std::uint8_t META_MAGIC_0 = 'A';

        /// Magic byte 1 ('Z') marking an Azahar RF metadata block inside CSTHeader::reserved.
        static constexpr std::uint8_t META_MAGIC_1 = 'Z';

        /// Magic byte 2 ('R') marking an Azahar RF metadata block inside CSTHeader::reserved.
        static constexpr std::uint8_t META_MAGIC_2 = 'R';

        /// Magic byte 3 ('F') marking an Azahar RF metadata block inside CSTHeader::reserved.
        static constexpr std::uint8_t META_MAGIC_3 = 'F';

        /// Version of the fixed-size Azahar RF metadata layout stored in CSTHeader::reserved.
        static constexpr std::uint16_t META_VERSION = 1;

        /// Explicit save-state serialization schema version; bumped only when Boost archive
        /// layout changes so routine Azahar RF releases never trigger false-positive warnings.
        static constexpr std::uint16_t CURRENT_SCHEMA_VERSION = 1;

        /// Lower bound (inclusive) of the 4-digit mainline Azahar release series (e.g. 2120.x)
        /// used to positively identify foreign mainline release headers without matching legacy
        /// Azahar RF hex-rev or *-rc slots.
        static constexpr std::uint32_t FOREIGN_RELEASE_SERIES_MIN = 2100;

        /// Upper bound (inclusive) of the 4-digit mainline Azahar release series.
        static constexpr std::uint32_t FOREIGN_RELEASE_SERIES_MAX = 2299;

        /// Maximum null-terminated ASCII payload length stored in the header mod_name buffer.
        static constexpr std::size_t MAX_MOD_NAME_LEN = 63;

        /// Minimum number of .data bytes rewritten by BootCode::Restore on a live save state
        /// before flagging HeavyDataRewrite; trivial constant reconciliations touch <64 bytes,
        /// while structural mod swaps (e.g. Issue #20 OoT3D 44 KB .data rewrite) risk corrupting
        /// live guest heap/struct pointers.
        static constexpr std::size_t HIGH_RISK_DATA_REWRITE_BYTES = 1024;

        /// Minimum number of .text/.rodata bytes rewritten on a legacy (non-AZRF) save state
        /// to arm post-load crash attribution without warning up front unless a crash occurs.
        static constexpr std::size_t LEGACY_CODE_REWRITE_TRACK_BYTES = 256;

        /// Time window (ms) after loading a risky or rewritten save state during which a guest
        /// fatal error (ERR:F) or core exception is attributed to that slot (Issue #20 crashed
        /// ~8.5 s post-load; 60 s covers scene transitions without blaming unrelated later crashes).
        static constexpr std::uint64_t CRASH_ATTRIBUTION_WINDOW_MS = 60'000;
    };

    enum RiskFlags : std::uint32_t {
        RiskNone = 0,
        RiskForeignBuild = 1u << 0,        ///< Mainline Azahar / Citra / Lime3DS release header
        RiskSchemaMismatch = 1u << 1,      ///< AZRF schema_version differs from current
        RiskHardwareMismatch = 1u << 2,    ///< New 3DS or memory_mode mismatch
        RiskCodeVersionMismatch = 1u << 3, ///< Base cartridge/update .code hash mismatch
        RiskModMismatch = 1u << 4,         ///< High-risk mod / .bss / external patch mismatch
        RiskTrailingPayload = 1u << 5,     ///< Unconsumed uncompressed bytes left after load
        RiskHeavyDataRewrite = 1u << 6,    ///< Large .data/.bss rewrite or BootCode refusal
        RiskUnmappedThread = 1u << 7,      ///< Restored guest thread PC or SP is unmapped
    };

    struct HeaderInput {
        std::string_view build_name{};
        std::string_view build_version{};
        bool has_azrf_meta = false;
        std::uint16_t meta_version = 0;
        std::uint16_t schema_version = 0;
        bool is_new_3ds = false;
        std::uint8_t memory_mode = 0;
        bool has_external_code_patch = false;
        bool has_external_exheader = false;
        std::uint32_t extra_bss_size = 0;
        std::uint64_t base_code_hash = 0;
        std::uint64_t patched_code_hash = 0;
        std::string mod_name{};
    };

    struct RuntimeContext {
        /// True when evaluated while a game is actively booted (so code hashes, memory_mode,
        /// and exact active mods are known); false when listing slots from the game library.
        bool game_booted = false;
        bool is_new_3ds = false;
        std::uint8_t memory_mode = 0;
        bool has_external_code_patch = false;
        bool has_external_exheader = false;
        std::uint32_t extra_bss_size = 0;
        std::uint64_t base_code_hash = 0;
        std::uint64_t patched_code_hash = 0;
        std::string mod_name{};
    };

    struct EvaluationResult {
        std::uint32_t risk_flags = RiskNone;
        std::string summary{};

        [[nodiscard]] bool HasRisk() const noexcept {
            return risk_flags != RiskNone;
        }
    };

    struct LoadOutcomeInput {
        std::uint32_t header_risk_flags = RiskNone;
        bool has_azrf_meta = false;
        std::size_t trailing_uncompressed_bytes = 0;
        bool boot_code_refused = false;
        std::string_view boot_code_refusal_reason{};
        std::size_t boot_code_rewritten_bytes = 0;
        std::size_t boot_code_data_bytes = 0;
        std::uint32_t boot_code_mapped_bss_bytes = 0;
        bool unmapped_thread_context = false;
    };

    struct LoadOutcomeResult {
        std::uint32_t load_risk_flags = RiskNone;
        std::uint32_t combined_risk_flags = RiskNone;
        bool legacy_code_rewritten = false;
        std::string notice{};

        [[nodiscard]] bool HasLoadRisk() const noexcept {
            return load_risk_flags != RiskNone;
        }
    };

    static bool IsForeignReleaseToken(std::string_view token) {
        token = Trim(token);
        if (token.empty()) {
            return false;
        }
        // Mainline Azahar numeric release format: e.g. "2122.1", "2124.0-rc1", "2128.0-alpha1".
        if (token.size() >= 6 && IsAsciiDigit(token[0]) && IsAsciiDigit(token[1]) &&
            IsAsciiDigit(token[2]) && IsAsciiDigit(token[3]) && token[4] == '.' &&
            IsAsciiDigit(token[5])) {
            const std::uint32_t series =
                static_cast<std::uint32_t>(token[0] - '0') * 1000u +
                static_cast<std::uint32_t>(token[1] - '0') * 100u +
                static_cast<std::uint32_t>(token[2] - '0') * 10u +
                static_cast<std::uint32_t>(token[3] - '0');
            if (series >= Thresholds::FOREIGN_RELEASE_SERIES_MIN &&
                series <= Thresholds::FOREIGN_RELEASE_SERIES_MAX) {
                return true;
            }
        }

        // Known foreign emulator build names (case-insensitive prefix).
        constexpr std::array<std::string_view, 7> foreign_prefixes = {
            "canary", "nightly", "citra", "lime3ds", "mandarine", "pablomk7", "borked3ds",
        };
        for (const auto prefix : foreign_prefixes) {
            if (StartsWithIgnoreCase(token, prefix)) {
                return true;
            }
        }
        return false;
    }

    static bool IsForeignBuildSignature(std::string_view build_name,
                                        std::string_view build_version) {
        return IsForeignReleaseToken(build_version) || IsForeignReleaseToken(build_name);
    }

    /// Normalizes a human-readable mod list (e.g. "60 FPS + 16:9") by stripping safe widescreen-only
    /// tokens so toggling 16:9 alone does not trigger a false-positive mod-mismatch warning.
    static std::string NormalizeModSummary(std::string_view raw) {
        std::string out;
        std::size_t pos = 0;
        while (pos < raw.size()) {
            const std::size_t plus = raw.find('+', pos);
            std::string_view part =
                (plus == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, plus - pos);
            part = Trim(part);
            if (!part.empty() && !EqualsIgnoreCase(part, "16:9") &&
                !EqualsIgnoreCase(part, "wide169") && !EqualsIgnoreCase(part, "widescreen")) {
                if (!out.empty()) {
                    out += " + ";
                }
                out.append(part.data(), part.size());
            }
            if (plus == std::string_view::npos) {
                break;
            }
            pos = plus + 1;
        }
        return out;
    }

    static EvaluationResult EvaluateHeader(const HeaderInput& saved,
                                           const RuntimeContext& current) {
        EvaluationResult result{};
        if (!saved.has_azrf_meta) {
            // Legacy header (no AZRF metadata block): only warn when build_name/build_version
            // positively identifies a foreign release (e.g. mainline Azahar 212x.y or Citra),
            // leaving legacy Azahar RF hex-rev and *-rc save states unmarked.
            if (IsForeignBuildSignature(saved.build_name, saved.build_version)) {
                result.risk_flags |= RiskForeignBuild;
                const std::string_view label =
                    !Trim(saved.build_version).empty() ? Trim(saved.build_version)
                                                       : Trim(saved.build_name);
                AppendReason(result.summary,
                             "Created on another build (" + std::string(label) + ")");
            }
            return result;
        }

        if (saved.meta_version != Thresholds::META_VERSION ||
            saved.schema_version != Thresholds::CURRENT_SCHEMA_VERSION) {
            result.risk_flags |= RiskSchemaMismatch;
            AppendReason(result.summary,
                         "Different save-state format version (saved v" +
                             std::to_string(saved.schema_version) + ", current v" +
                             std::to_string(Thresholds::CURRENT_SCHEMA_VERSION) + ")");
        }

        if (saved.is_new_3ds != current.is_new_3ds) {
            result.risk_flags |= RiskHardwareMismatch;
            AppendReason(result.summary,
                         std::string("Different console mode (saved: ") +
                             (saved.is_new_3ds ? "New 3DS" : "Old 3DS") + ", current: " +
                             (current.is_new_3ds ? "New 3DS" : "Old 3DS") + ")");
        } else if (current.game_booted && saved.memory_mode != 0 && current.memory_mode != 0 &&
                   saved.memory_mode != current.memory_mode) {
            result.risk_flags |= RiskHardwareMismatch;
            AppendReason(result.summary, "Different 3DS memory mode");
        }

        if (current.game_booted) {
            if (saved.base_code_hash != 0 && current.base_code_hash != 0 &&
                saved.base_code_hash != current.base_code_hash) {
                result.risk_flags |= RiskCodeVersionMismatch;
                AppendReason(result.summary, "Different game version or update");
            }

            const std::string saved_mods = NormalizeModSummary(saved.mod_name);
            const std::string current_mods = NormalizeModSummary(current.mod_name);
            const bool bss_changed = saved.extra_bss_size != current.extra_bss_size;
            const bool ext_changed =
                saved.has_external_code_patch != current.has_external_code_patch ||
                saved.has_external_exheader != current.has_external_exheader;
            const bool mods_changed = saved_mods != current_mods;
            if (bss_changed || ext_changed || mods_changed) {
                result.risk_flags |= RiskModMismatch;
                const std::string from_label = saved_mods.empty() ? "none" : saved_mods;
                const std::string to_label = current_mods.empty() ? "none" : current_mods;
                if (mods_changed) {
                    AppendReason(result.summary,
                                 "Different active mods (saved: " + from_label +
                                     ", active: " + to_label + ")");
                } else if (ext_changed) {
                    AppendReason(result.summary, "Different external code/exheader patches");
                } else {
                    AppendReason(result.summary, "Different mod memory layout (.bss)");
                }
            }
        }

        return result;
    }

    static LoadOutcomeResult EvaluateLoadOutcome(const LoadOutcomeInput& outcome) {
        LoadOutcomeResult result{};
        if (outcome.trailing_uncompressed_bytes > 0) {
            result.load_risk_flags |= RiskTrailingPayload;
            AppendReason(result.notice,
                         "Save state had unexpected trailing data (format drift)");
        }
        if (outcome.boot_code_refused) {
            result.load_risk_flags |= RiskHeavyDataRewrite;
            if (!outcome.boot_code_refusal_reason.empty()) {
                AppendReason(result.notice,
                             "Game code/mod mismatch (" +
                                 std::string(outcome.boot_code_refusal_reason) + ")");
            } else {
                AppendReason(result.notice, "Game code/mod mismatch prevented patch restoration");
            }
        } else if (outcome.boot_code_data_bytes >= Thresholds::HIGH_RISK_DATA_REWRITE_BYTES ||
                   outcome.boot_code_mapped_bss_bytes > 0) {
            result.load_risk_flags |= RiskHeavyDataRewrite;
            AppendReason(result.notice,
                         "Mod/data layout differed from when this slot was saved (" +
                             std::to_string(outcome.boot_code_data_bytes) +
                             " bytes of data rewritten)");
        }
        if (outcome.unmapped_thread_context) {
            result.load_risk_flags |= RiskUnmappedThread;
            AppendReason(result.notice,
                         "Restored guest CPU thread points to unmapped memory");
        }
        if (!outcome.has_azrf_meta &&
            outcome.boot_code_rewritten_bytes >= Thresholds::LEGACY_CODE_REWRITE_TRACK_BYTES) {
            result.legacy_code_rewritten = true;
        }
        result.combined_risk_flags = outcome.header_risk_flags | result.load_risk_flags;
        return result;
    }

    void Reset() noexcept {
        loaded = false;
        loaded_slot = 0;
        loaded_time_ms = 0;
        loaded_risk_flags = RiskNone;
        loaded_legacy_rewritten = false;
        loaded_summary.clear();
    }

    void RecordLoadedSlot(std::uint32_t slot, std::uint32_t combined_risk_flags,
                          bool legacy_code_rewritten, std::uint64_t now_ms,
                          std::string summary) {
        loaded = true;
        loaded_slot = slot;
        loaded_time_ms = now_ms;
        loaded_risk_flags = combined_risk_flags;
        loaded_legacy_rewritten = legacy_code_rewritten;
        loaded_summary = std::move(summary);
    }

    /// Returns a user-facing attribution string if a guest crash occurs shortly after loading a
    /// risky or rewritten save state; empty string otherwise (zero false positives on clean runs).
    [[nodiscard]] std::string CheckCrashAttribution(std::uint64_t now_ms) const {
        if (!loaded || (loaded_risk_flags == RiskNone && !loaded_legacy_rewritten)) {
            return {};
        }
        if (now_ms < loaded_time_ms ||
            (now_ms - loaded_time_ms) > Thresholds::CRASH_ATTRIBUTION_WINDOW_MS) {
            return {};
        }
        std::string msg = "This crash occurred shortly after loading save state slot " +
                          std::to_string(loaded_slot);
        if (!loaded_summary.empty()) {
            msg += " (" + loaded_summary + ")";
        }
        msg += ". The save state may be compromised or incompatible; try restarting from an "
               "in-game save.";
        return msg;
    }

    [[nodiscard]] bool HasTrackedLoad() const noexcept {
        return loaded;
    }

    [[nodiscard]] std::uint32_t LastLoadedRiskFlags() const noexcept {
        return loaded_risk_flags;
    }

private:
    static bool IsAsciiDigit(char c) noexcept {
        return c >= '0' && c <= '9';
    }

    static char ToLowerAscii(char c) noexcept {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }

    static std::string_view Trim(std::string_view s) noexcept {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
            s.remove_prefix(1);
        }
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
            s.remove_suffix(1);
        }
        return s;
    }

    static bool StartsWithIgnoreCase(std::string_view s, std::string_view prefix) noexcept {
        if (s.size() < prefix.size()) {
            return false;
        }
        for (std::size_t i = 0; i < prefix.size(); ++i) {
            if (ToLowerAscii(s[i]) != ToLowerAscii(prefix[i])) {
                return false;
            }
        }
        return true;
    }

    static bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) {
                return false;
            }
        }
        return true;
    }

    static void AppendReason(std::string& dst, const std::string& reason) {
        if (!dst.empty()) {
            dst += "; ";
        }
        dst += reason;
    }

    bool loaded = false;
    std::uint32_t loaded_slot = 0;
    std::uint64_t loaded_time_ms = 0;
    std::uint32_t loaded_risk_flags = RiskNone;
    bool loaded_legacy_rewritten = false;
    std::string loaded_summary{};
};

} // namespace Core
