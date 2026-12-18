// Copyright 2017-2025 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <boost/serialization/shared_ptr.hpp>
#include <boost/serialization/split_member.hpp>
#include <boost/serialization/string.hpp>
#include <boost/serialization/unordered_map.hpp>
#include "core/hle/kernel/client_port.h"
#include "core/hle/kernel/object.h"
#include "core/hle/kernel/server_port.h"
#include "core/hle/result.h"
#include "core/hle/service/service.h"
#include "core/memory.h"

namespace Core {
class System;
}

namespace Kernel {
class ClientSession;
class SessionRequestHandler;
} // namespace Kernel

namespace Service::SM {

class SRV;

constexpr Result ResultServiceNotRegistered(1, ErrorModule::SRV, ErrorSummary::WouldBlock,
                                            ErrorLevel::Temporary); // 0xD0406401
constexpr Result ResultMaxConnectionsReached(2, ErrorModule::SRV, ErrorSummary::WouldBlock,
                                             ErrorLevel::Temporary); // 0xD0406402
constexpr Result ResultInvalidNameSize(5, ErrorModule::SRV, ErrorSummary::WrongArgument,
                                       ErrorLevel::Permanent); // 0xD9006405
constexpr Result ResultAccessDenied(6, ErrorModule::SRV, ErrorSummary::InvalidArgument,
                                    ErrorLevel::Permanent); // 0xD8E06406
constexpr Result ResultNameContainsNul(7, ErrorModule::SRV, ErrorSummary::WrongArgument,
                                       ErrorLevel::Permanent); // 0xD9006407
constexpr Result ResultAlreadyRegistered(ErrorDescription::AlreadyExists, ErrorModule::OS,
                                         ErrorSummary::WrongArgument,
                                         ErrorLevel::Permanent); // 0xD9001BFC

class ServiceManager {
public:
    static void InstallInterfaces(Core::System& system);

    explicit ServiceManager(Core::System& system);

    Result RegisterService(std::shared_ptr<Kernel::ServerPort>* out_server_port, std::string name,
                           u32 max_sessions);
    Result GetServicePort(std::shared_ptr<Kernel::ClientPort>* out_client_port,
                          const std::string& name);
    Result ConnectToService(std::shared_ptr<Kernel::ClientSession>* out_client_session,
                            const std::string& name);
    // For IPC Recorder
    std::string GetServiceNameByPortId(u32 port) const;

    const std::unordered_map<std::string, std::shared_ptr<Kernel::ClientPort>>&
    GetRegisteredServices() const {
        return registered_services;
    }

    /// Prepares ServiceManager for an in-place Run-Ahead rollback: preserves all idle services
    /// that were omitted from the Run-Ahead checkpoint and drops only the active services that
    /// will be deserialized immediately afterwards.
    void PrepareForRunAheadRestore() {
        preserved_idle_services.clear();
        preserved_idle_services.reserve(registered_services.size());
        for (auto& [name, port] : registered_services) {
            if (run_ahead_serialized_services.find(name) == run_ahead_serialized_services.end()) {
                preserved_idle_services.emplace(name, std::move(port));
            }
        }
        registered_services.clear();
        registered_services_inverse.clear();
    }

    template <typename T>
    std::shared_ptr<T> GetService(const std::string& service_name) const {
        static_assert(std::is_base_of_v<Kernel::SessionRequestHandler, T>,
                      "Not a base of ServiceFrameworkBase");
        auto service = registered_services.find(service_name);
        if (service == registered_services.end()) {
            LOG_DEBUG(Service, "Can't find service: {}", service_name);
            return nullptr;
        }
        auto port = service->second->GetServerPort();
        if (port == nullptr) {
            return nullptr;
        }
        return std::static_pointer_cast<T>(port->hle_handler);
    }

private:
    Core::System& system;
    std::weak_ptr<SRV> srv_interface;

    /// Map of registered services, retrieved using GetServicePort or ConnectToService.
    std::unordered_map<std::string, std::shared_ptr<Kernel::ClientPort>> registered_services;

    // For IPC Recorder
    /// client port Object id -> service name
    std::unordered_map<u32, std::string> registered_services_inverse;

    /// Names of active services included in the most recent Run-Ahead checkpoint.
    mutable std::unordered_set<std::string> run_ahead_serialized_services;
    /// Idle services preserved in place across an in-place Run-Ahead rollback.
    std::unordered_map<std::string, std::shared_ptr<Kernel::ClientPort>> preserved_idle_services;

    static std::string_view ServiceFamily(std::string_view name) {
        if (name == "ir:rst" || name == "gsp::Gpu" || name == "gsp::Lcd") {
            return name;
        }
        const auto pos = name.find(':');
        const std::string_view prefix =
            (pos == std::string_view::npos) ? name : name.substr(0, pos);
        if (prefix == "ns") {
            return "APT";
        }
        if (prefix == "y2r") {
            return "cam";
        }
        return prefix;
    }

    static bool IsAlwaysActiveFamily(std::string_view family) {
        return family == "APT" || family == "hid" || family == "ir:rst" || family == "gsp::Gpu" ||
               family == "dsp";
    }

    template <class Archive>
    void save(Archive& ar, const unsigned int file_version) const {
        DEBUG_SERIALIZATION_POINT;
        if (Memory::MemorySystem::ActiveRunAheadCheckpointMode()) {
            std::unordered_set<std::string_view> active_families;
            for (const auto& [name, port] : registered_services) {
                if (!port) {
                    continue;
                }
                const std::string_view fam = ServiceFamily(name);
                if (active_families.find(fam) != active_families.end()) {
                    continue;
                }
                const auto server = port->GetServerPort();
                const bool has_waiters = server && (!server->pending_sessions.empty() ||
                                                    !server->GetWaitingThreads().empty());
                if (IsAlwaysActiveFamily(fam) || port->GetActiveSessions() > 0 ||
                    port.use_count() > 1 || has_waiters) {
                    active_families.insert(fam);
                }
            }
            run_ahead_serialized_services.clear();
            u32 active_count = 0;
            for (const auto& [name, port] : registered_services) {
                if (active_families.find(ServiceFamily(name)) != active_families.end()) {
                    run_ahead_serialized_services.insert(name);
                    ++active_count;
                }
            }
            ar << active_count;
            static u32 sm_prof_frames = 0;
            const bool log_sm_prof = (++sm_prof_frames % 300u == 1u);
            std::vector<std::pair<u64, std::string_view>> svc_times;
            if (log_sm_prof) {
                svc_times.reserve(active_count);
            }
            for (const auto& [name, port] : registered_services) {
                if (run_ahead_serialized_services.find(name) !=
                    run_ahead_serialized_services.end()) {
                    const auto st0 =
                        log_sm_prof ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
                    ar << name;
                    ar << port;
                    if (log_sm_prof) {
                        const auto us = static_cast<u64>(
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - st0)
                                .count());
                        svc_times.emplace_back(us, name);
                    }
                }
            }
            if (log_sm_prof && !svc_times.empty()) {
                std::sort(svc_times.begin(), svc_times.end(),
                          [](const auto& a, const auto& b) { return a.first > b.first; });
                std::string top;
                const std::size_t n = std::min<std::size_t>(svc_times.size(), 8);
                for (std::size_t i = 0; i < n; ++i) {
                    if (i > 0) {
                        top += ' ';
                    }
                    top += fmt::format("{}={}us", svc_times[i].second, svc_times[i].first);
                }
                LOG_INFO(Service, "[RUNAHEAD-SM] active={}/{} top: {}", active_count,
                         registered_services.size(), top);
            }
            return;
        }
        ar << registered_services;
    }

    template <class Archive>
    void load(Archive& ar, const unsigned int file_version) {
        DEBUG_SERIALIZATION_POINT;
        if (Memory::MemorySystem::ActiveRunAheadCheckpointMode()) {
            u32 active_count = 0;
            ar >> active_count;
            registered_services.clear();
            registered_services.reserve(active_count + preserved_idle_services.size());
            for (u32 i = 0; i < active_count; ++i) {
                std::string name;
                std::shared_ptr<Kernel::ClientPort> port;
                ar >> name;
                ar >> port;
                registered_services.emplace(std::move(name), std::move(port));
            }
            for (auto& [name, port] : preserved_idle_services) {
                registered_services.emplace(name, std::move(port));
            }
            preserved_idle_services.clear();
            registered_services_inverse.clear();
            registered_services_inverse.reserve(registered_services.size());
            for (const auto& pair : registered_services) {
                if (pair.second) {
                    registered_services_inverse.emplace(pair.second->GetObjectId(), pair.first);
                }
            }
            return;
        }
        ar >> registered_services;
        registered_services_inverse.clear();
        registered_services_inverse.reserve(registered_services.size());
        for (const auto& pair : registered_services) {
            registered_services_inverse.emplace(pair.second->GetObjectId(), pair.first);
        }
    }

    BOOST_SERIALIZATION_SPLIT_MEMBER()

    friend class boost::serialization::access;
};

} // namespace Service::SM
