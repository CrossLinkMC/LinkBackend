#pragma once

// BDS side of a CrossLink handoff. The gateway drives the client-facing half;
// this agent freezes the source player, saves and releases them, and keeps each
// operation idempotent so a retry or an abort cannot apply twice.

#include "api/LinkBackendApi.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace link_backend {

class LinkBackendMod;

class HandoffAgent {
public:
    explicit HandoffAgent(LinkBackendMod& mod);
    ~HandoffAgent();

    HandoffAgent(HandoffAgent const&)            = delete;
    HandoffAgent& operator=(HandoffAgent const&) = delete;

    void registerAll();

private:
    Json onPrepare(Json const& payload);
    Json onDetach(Json const& payload);
    Json onBind(Json const& payload);
    Json onCommit(Json const& payload);
    Json onAbort(Json const& payload);

    LinkBackendMod& mMod;

    std::mutex mMutex;
    struct Operation {
        std::string xuid;
        std::string playerName;
        bool prepared{};
        bool detached{};
        bool committed{};
    };
    std::unordered_map<std::string, Operation> mOperations;
    std::vector<std::uint64_t>                 mRegistrations;
};

} // namespace link_backend