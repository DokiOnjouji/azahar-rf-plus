// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include "core/arm/nce/nce_support.h"

#include <algorithm>
#include <vector>
#include "common/settings.h"
#include "common/trace_markers.h"

#if defined(__ANDROID__) && defined(__aarch64__)
#include <cstdio>
#include <cstdlib>
#include <string>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <unistd.h>
#define CITRA_NCE_HOST 1
#endif

namespace Core::NCE {

#ifdef CITRA_NCE_HOST

namespace {

bool HostRuns32BitCode() {
    char value[PROP_VALUE_MAX]{};
    return __system_property_get("ro.product.cpu.abilist32", value) > 0 && value[0] != '\0';
}

/// The host's processors, a bit each (as many as the system has, up to 32)
unsigned AllCores() {
    const long count = sysconf(_SC_NPROCESSORS_CONF);
    if (count <= 0) {
        return 0;
    }
    return count >= 32 ? ~0u : (1u << count) - 1;
}

/// A list of processors as the kernel writes one ("0-3,5"), a bit each; processors from 32 on
/// are left out
unsigned ParseCoreList(const char* text) {
    unsigned mask = 0;
    const char* at = text;
    while (*at != '\0' && *at != '\n') {
        char* end = nullptr;
        const long first = std::strtol(at, &end, 10);
        if (end == at) {
            break;
        }
        long last = first;
        at = end;
        if (*at == '-') {
            last = std::strtol(at + 1, &end, 10);
            if (end == at + 1) {
                break;
            }
            at = end;
        }
        for (long cpu = std::max(first, 0L); cpu <= last && cpu < 32; cpu++) {
            mask |= 1u << cpu;
        }
        if (*at == ',') {
            at++;
        }
    }
    return mask;
}

} // Anonymous namespace

unsigned Aarch32CoreMask() {
    static const unsigned mask = [] {
        // (profiling builds: a mask to stand for the kernel's list, to try a host whose
        // processors are not all alike on one whose are: `debug.azahar.nce_aarch32`)
        if (const long forced = Tunable("aarch32", -1); forced >= 0) {
            return static_cast<unsigned>(forced) & AllCores();
        }
        // Where the processors are not all alike in this, the kernel lists those that can
        // (Linux 5.10 and on as Android has it); without the list, all of them can
        std::FILE* const file = std::fopen("/sys/devices/system/cpu/aarch32_el0", "r");
        if (!file) {
            return AllCores();
        }
        char text[256]{};
        const bool read = std::fgets(text, sizeof(text), file) != nullptr;
        std::fclose(file);
        return read ? ParseCoreList(text) & AllCores() : 0u;
    }();
    return mask;
}

std::string RunnerPath() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(&RunnerPath), &info) == 0 ||
        info.dli_fname == nullptr) {
        return {};
    }
    std::string path = info.dli_fname;
    const auto slash = path.rfind('/');
    if (slash == std::string::npos || path.find(".apk!") != std::string::npos) {
        // Loaded from inside the package: nothing beside it to start
        return {};
    }
    return path.substr(0, slash) + "/libnce_runner.so";
}

bool NativeExecutionWanted() {
    if (!Settings::values.use_cpu_jit.GetValue() ||
        !Settings::values.use_native_execution.GetValue() ||
        (Common::TraceMarkers::Experiments5() & Common::TraceMarkers::NoNativeExecution) != 0) {
        return false;
    }
    static const bool possible = [] {
        if (!HostRuns32BitCode() || Aarch32CoreMask() == 0) {
            return false;
        }
        const std::string path = RunnerPath();
        return !path.empty() && access(path.c_str(), X_OK) == 0;
    }();
    return possible;
}

namespace {

/// The highest clock of each of the host's processors, in kHz, as the system gives it
std::vector<long> MaxFrequencies() {
    std::vector<long> max_freqs;
    for (int cpu = 0; cpu < 32; cpu++) {
        char name[96];
        std::snprintf(name, sizeof(name), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq",
                      cpu);
        std::FILE* const file = std::fopen(name, "r");
        if (!file) {
            break;
        }
        long freq = 0;
        const bool read = std::fscanf(file, "%ld", &freq) == 1;
        std::fclose(file);
        if (!read) {
            break;
        }
        max_freqs.push_back(freq);
    }
    return max_freqs;
}

} // Anonymous namespace

unsigned RunnerCoreMask() {
    const unsigned all = AllCores();
    const unsigned able = Aarch32CoreMask();
    // Where only some can run 32-bit code, the runner is held to those whatever else is known
    const unsigned fallback = (able & all) == all ? 0u : able;
    const std::vector<long> max_freqs = MaxFrequencies();
    long slowest = 0;
    for (std::size_t cpu = 0; cpu < max_freqs.size() && cpu < 32; cpu++) {
        if (((able >> cpu) & 1u) != 0 && (slowest == 0 || max_freqs[cpu] < slowest)) {
            slowest = max_freqs[cpu];
        }
    }
    unsigned mask = 0;
    int count = 0;
    for (std::size_t cpu = 0; cpu < max_freqs.size() && cpu < 32; cpu++) {
        if (((able >> cpu) & 1u) != 0 && max_freqs[cpu] > slowest) {
            mask |= 1u << cpu;
            count++;
        }
    }
    return count >= 2 ? mask : fallback;
}

long Tunable(const char* name, long fallback) {
#ifdef CITRA_ENABLE_TRACE_MARKERS
    char value[PROP_VALUE_MAX]{};
    const std::string property = std::string("debug.azahar.nce_") + name;
    if (__system_property_get(property.c_str(), value) > 0 && value[0] != '\0') {
        return std::strtol(value, nullptr, 0);
    }
#else
    (void)name;
#endif
    return fallback;
}

#else

long Tunable(const char*, long fallback) {
    return fallback;
}

unsigned Aarch32CoreMask() {
    return 0;
}

unsigned RunnerCoreMask() {
    return 0;
}

bool NativeExecutionWanted() {
    return false;
}

std::string RunnerPath() {
    return {};
}

#endif

} // namespace Core::NCE
