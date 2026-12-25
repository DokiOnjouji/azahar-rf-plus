// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <catch2/catch_test_macros.hpp>
#include "core/heuristics/savestate_compatibility_policy.h"

namespace Core {

TEST_CASE("SaveStateCompatibilityPolicy: legacy Azahar RF slots are never flagged",
          "[core][savestate]") {
    SaveStateCompatibilityPolicy::RuntimeContext ctx{};
    ctx.game_booted = true;
    ctx.is_new_3ds = true;
    ctx.memory_mode = 1;
    ctx.base_code_hash = 0x1122334455667788ULL;
    ctx.mod_name = "60 FPS + Free camera";

    SECTION("Local dev 7-char hex build_name with empty build_version") {
        SaveStateCompatibilityPolicy::HeaderInput saved{};
        saved.build_name = "11eceda";
        saved.build_version = "";
        saved.has_azrf_meta = false;

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
        REQUIRE(res.risk_flags == SaveStateCompatibilityPolicy::RiskNone);
        REQUIRE(res.summary.empty());
    }

    SECTION("Local dev 7-char hex build_name with '0' build_version") {
        SaveStateCompatibilityPolicy::HeaderInput saved{};
        saved.build_name = "29b7472";
        saved.build_version = "0";
        saved.has_azrf_meta = false;

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
    }

    SECTION("Legacy Azahar RF RC build_name (<hex>-rc)") {
        SaveStateCompatibilityPolicy::HeaderInput saved{};
        saved.build_name = "c6b535df8-rc";
        saved.build_version = "";
        saved.has_azrf_meta = false;

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
    }

    SECTION("Legacy Azahar RF RC build_name with build_version '0'") {
        SaveStateCompatibilityPolicy::HeaderInput saved{};
        saved.build_name = "e405eaba5-rc";
        saved.build_version = "0";
        saved.has_azrf_meta = false;

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
    }
}

TEST_CASE("SaveStateCompatibilityPolicy: foreign mainline and emulator headers are flagged",
          "[core][savestate]") {
    SaveStateCompatibilityPolicy::RuntimeContext ctx{};
    ctx.game_booted = false;
    ctx.is_new_3ds = true;

    const char* foreign_versions[] = {
        "2121.0",        "2122.1",      "2124.0-rc1", "2127.1",   "2128.0-alpha1",
        "Canary-2798",   "Nightly-2104", "Citra-1.0",  "Lime3DS", "Mandarine-1.2",
        "PabloMK7-r608", "Borked3DS",
    };

    for (const char* ver : foreign_versions) {
        SaveStateCompatibilityPolicy::HeaderInput saved{};
        saved.build_name = "Azahar";
        saved.build_version = ver;
        saved.has_azrf_meta = false;

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        INFO("Testing foreign version: " << ver);
        REQUIRE(res.HasRisk());
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskForeignBuild) != 0);
        REQUIRE_FALSE(res.summary.empty());
    }

    SECTION("Foreign tag in build_name with empty build_version") {
        SaveStateCompatibilityPolicy::HeaderInput saved{};
        saved.build_name = "2124.0";
        saved.build_version = "";
        saved.has_azrf_meta = false;

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskForeignBuild) != 0);
    }

    SECTION("Non-foreign numeric strings outside 2100..2299 are not false-positived") {
        SaveStateCompatibilityPolicy::HeaderInput saved{};
        saved.build_name = "1999.0";
        saved.build_version = "0";
        saved.has_azrf_meta = false;

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
    }
}

TEST_CASE("SaveStateCompatibilityPolicy: AZRF metadata matching and safe widescreen toggle",
          "[core][savestate]") {
    SaveStateCompatibilityPolicy::HeaderInput saved{};
    saved.build_name = "abcdef123-rc";
    saved.has_azrf_meta = true;
    saved.meta_version = SaveStateCompatibilityPolicy::Thresholds::META_VERSION;
    saved.schema_version = SaveStateCompatibilityPolicy::Thresholds::CURRENT_SCHEMA_VERSION;
    saved.is_new_3ds = true;
    saved.memory_mode = 2;
    saved.base_code_hash = 0xCAFEBABE12345678ULL;
    saved.patched_code_hash = 0xDEADBEEF87654321ULL;
    saved.extra_bss_size = 0x4000;
    saved.mod_name = "60 FPS";

    SaveStateCompatibilityPolicy::RuntimeContext ctx{};
    ctx.game_booted = true;
    ctx.is_new_3ds = true;
    ctx.memory_mode = 2;
    ctx.base_code_hash = 0xCAFEBABE12345678ULL;
    ctx.patched_code_hash = 0xDEADBEEF87654321ULL;
    ctx.extra_bss_size = 0x4000;
    ctx.mod_name = "60 FPS";

    SECTION("Exact match across different git commits is clean") {
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
    }

    SECTION("Toggling 16:9 widescreen alone does not trigger mod mismatch") {
        ctx.mod_name = "60 FPS + 16:9";
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
    }

    SECTION("Toggling standalone widescreen on/off is clean") {
        saved.mod_name = "";
        ctx.mod_name = "16:9";
        REQUIRE_FALSE(SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx).HasRisk());

        saved.mod_name = "Widescreen";
        ctx.mod_name = "";
        REQUIRE_FALSE(SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx).HasRisk());
    }

    SECTION("Pre-boot library mode ignores code/mod fields and only checks schema & hardware") {
        ctx.game_booted = false;
        ctx.base_code_hash = 0;
        ctx.memory_mode = 0;
        ctx.extra_bss_size = 0;
        ctx.mod_name = "";

        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE_FALSE(res.HasRisk());
    }
}

TEST_CASE("SaveStateCompatibilityPolicy: AZRF metadata mismatches are accurately flagged",
          "[core][savestate]") {
    SaveStateCompatibilityPolicy::HeaderInput saved{};
    saved.has_azrf_meta = true;
    saved.meta_version = SaveStateCompatibilityPolicy::Thresholds::META_VERSION;
    saved.schema_version = SaveStateCompatibilityPolicy::Thresholds::CURRENT_SCHEMA_VERSION;
    saved.is_new_3ds = true;
    saved.memory_mode = 1;
    saved.base_code_hash = 0x1111111111111111ULL;
    saved.mod_name = "";

    SaveStateCompatibilityPolicy::RuntimeContext ctx{};
    ctx.game_booted = true;
    ctx.is_new_3ds = true;
    ctx.memory_mode = 1;
    ctx.base_code_hash = 0x1111111111111111ULL;
    ctx.mod_name = "";

    SECTION("Schema version mismatch") {
        saved.schema_version =
            SaveStateCompatibilityPolicy::Thresholds::CURRENT_SCHEMA_VERSION + 1;
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskSchemaMismatch) != 0);
        REQUIRE_FALSE(res.summary.empty());
    }

    SECTION("Old 3DS vs New 3DS mismatch (even pre-boot)") {
        saved.is_new_3ds = false;
        ctx.game_booted = false;
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskHardwareMismatch) != 0);
    }

    SECTION("Memory mode mismatch while booted") {
        ctx.memory_mode = 3;
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskHardwareMismatch) != 0);
    }

    SECTION("Cartridge / game update base code hash mismatch") {
        ctx.base_code_hash = 0x2222222222222222ULL;
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskCodeVersionMismatch) != 0);
    }

    SECTION("High-risk mod toggle (Issue #20 OoT3D 60 FPS + Free camera)") {
        ctx.mod_name = "60 FPS + Free camera";
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskModMismatch) != 0);
        REQUIRE(res.summary.find("60 FPS + Free camera") != std::string::npos);
    }

    SECTION("External code patch or exheader toggle") {
        ctx.has_external_code_patch = true;
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskModMismatch) != 0);
    }

    SECTION("Mod .bss layout size mismatch") {
        ctx.extra_bss_size = 0x2000;
        const auto res = SaveStateCompatibilityPolicy::EvaluateHeader(saved, ctx);
        REQUIRE((res.risk_flags & SaveStateCompatibilityPolicy::RiskModMismatch) != 0);
    }
}

TEST_CASE("SaveStateCompatibilityPolicy: load-time structural hazard evaluation",
          "[core][savestate]") {
    SECTION("Clean load produces zero flags and empty notice") {
        SaveStateCompatibilityPolicy::LoadOutcomeInput in{};
        in.has_azrf_meta = true;
        in.boot_code_data_bytes = 32;
        const auto out = SaveStateCompatibilityPolicy::EvaluateLoadOutcome(in);
        REQUIRE_FALSE(out.HasLoadRisk());
        REQUIRE(out.combined_risk_flags == SaveStateCompatibilityPolicy::RiskNone);
        REQUIRE_FALSE(out.legacy_code_rewritten);
        REQUIRE(out.notice.empty());
    }

    SECTION("Trailing uncompressed ZSTD bytes flags RiskTrailingPayload") {
        SaveStateCompatibilityPolicy::LoadOutcomeInput in{};
        in.has_azrf_meta = true;
        in.trailing_uncompressed_bytes = 128;
        const auto out = SaveStateCompatibilityPolicy::EvaluateLoadOutcome(in);
        REQUIRE((out.load_risk_flags & SaveStateCompatibilityPolicy::RiskTrailingPayload) != 0);
        REQUIRE_FALSE(out.notice.empty());
    }

    SECTION("Issue #20 heavy .data rewrite (44177 bytes) flags RiskHeavyDataRewrite") {
        SaveStateCompatibilityPolicy::LoadOutcomeInput in{};
        in.has_azrf_meta = false;
        in.boot_code_rewritten_bytes = 2200;
        in.boot_code_data_bytes = 44177;
        const auto out = SaveStateCompatibilityPolicy::EvaluateLoadOutcome(in);
        REQUIRE((out.load_risk_flags & SaveStateCompatibilityPolicy::RiskHeavyDataRewrite) != 0);
        REQUIRE(out.legacy_code_rewritten);
        REQUIRE_FALSE(out.notice.empty());
    }

    SECTION("BootCode refusal flags RiskHeavyDataRewrite with refusal reason") {
        SaveStateCompatibilityPolicy::LoadOutcomeInput in{};
        in.boot_code_refused = true;
        in.boot_code_refusal_reason = "different game version";
        const auto out = SaveStateCompatibilityPolicy::EvaluateLoadOutcome(in);
        REQUIRE((out.load_risk_flags & SaveStateCompatibilityPolicy::RiskHeavyDataRewrite) != 0);
        REQUIRE(out.notice.find("different game version") != std::string::npos);
    }

    SECTION("Unmapped restored thread PC/SP flags RiskUnmappedThread") {
        SaveStateCompatibilityPolicy::LoadOutcomeInput in{};
        in.unmapped_thread_context = true;
        const auto out = SaveStateCompatibilityPolicy::EvaluateLoadOutcome(in);
        REQUIRE((out.load_risk_flags & SaveStateCompatibilityPolicy::RiskUnmappedThread) != 0);
    }

    SECTION("Legacy slot with code rewrite only arms silent attribution without upfront warning") {
        SaveStateCompatibilityPolicy::LoadOutcomeInput in{};
        in.has_azrf_meta = false;
        in.boot_code_rewritten_bytes =
            SaveStateCompatibilityPolicy::Thresholds::LEGACY_CODE_REWRITE_TRACK_BYTES;
        in.boot_code_data_bytes = 64;
        const auto out = SaveStateCompatibilityPolicy::EvaluateLoadOutcome(in);
        REQUIRE_FALSE(out.HasLoadRisk());
        REQUIRE(out.legacy_code_rewritten);
        REQUIRE(out.notice.empty());
    }
}

TEST_CASE("SaveStateCompatibilityPolicy: post-load crash attribution window and Reset()",
          "[core][savestate]") {
    SaveStateCompatibilityPolicy policy;
    REQUIRE_FALSE(policy.HasTrackedLoad());
    REQUIRE(policy.CheckCrashAttribution(10'000).empty());

    SECTION("Clean slot never attributes a later crash") {
        policy.RecordLoadedSlot(1, SaveStateCompatibilityPolicy::RiskNone, false, 100'000, "");
        REQUIRE(policy.HasTrackedLoad());
        REQUIRE(policy.CheckCrashAttribution(105'000).empty());
    }

    SECTION("Risky slot attributes crashes within 60 s window and expires afterward") {
        policy.RecordLoadedSlot(2, SaveStateCompatibilityPolicy::RiskHeavyDataRewrite, true,
                                100'000, "44177 bytes of data rewritten");

        // 8.5 s post-load (matching Issue #20) -> attributed.
        const auto msg = policy.CheckCrashAttribution(108'500);
        REQUIRE_FALSE(msg.empty());
        REQUIRE(msg.find("slot 2") != std::string::npos);
        REQUIRE(msg.find("44177 bytes") != std::string::npos);

        // Exactly on window edge -> attributed.
        REQUIRE_FALSE(
            policy
                .CheckCrashAttribution(
                    100'000 + SaveStateCompatibilityPolicy::Thresholds::CRASH_ATTRIBUTION_WINDOW_MS)
                .empty());

        // Past window edge -> expired (no false positive on unrelated later crash).
        REQUIRE(policy
                    .CheckCrashAttribution(
                        100'000 +
                        SaveStateCompatibilityPolicy::Thresholds::CRASH_ATTRIBUTION_WINDOW_MS + 1)
                    .empty());

        // Reset clears tracking state cleanly.
        policy.Reset();
        REQUIRE_FALSE(policy.HasTrackedLoad());
        REQUIRE(policy.LastLoadedRiskFlags() == SaveStateCompatibilityPolicy::RiskNone);
        REQUIRE(policy.CheckCrashAttribution(105'000).empty());
    }
}

} // namespace Core
