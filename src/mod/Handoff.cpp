#include "mod/Handoff.h"

#include "mod/LinkBackend.h"

#include <ll/api/service/Bedrock.h>
#include <ll/api/thread/ServerThreadExecutor.h>

#include <mc/deps/ecs/gamerefs_entity/EntityContext.h>
#include <mc/entity/components/PlayerLoadingScreenComponent.h>
#include <mc/network/MinecraftPackets.h>
#include <mc/network/ServerNetworkHandler.h>
#include <mc/network/connection/DisconnectFailReason.h>
#include <mc/network/packet/ServerboundLoadingScreenPacket.h>
#include <mc/server/commands/PlayerPermissionLevel.h>
#include <mc/world/actor/player/AbilitiesIndex.h>
#include <mc/world/actor/player/LayeredAbilities.h>
#include <mc/world/actor/player/Player.h>
#include <mc/world/level/Level.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <utility>

namespace link_backend {
namespace {

constexpr std::string_view kPrepare = "crosslink.handoff.prepare";
constexpr std::string_view kDetach  = "crosslink.handoff.detach";
constexpr std::string_view kBind    = "crosslink.handoff.bind";
constexpr std::string_view kCommit  = "crosslink.handoff.commit";
constexpr std::string_view kAbort   = "crosslink.handoff.abort";

constexpr std::array<AbilitiesIndex, 6> kInteractionAbilities{
    AbilitiesIndex::Build,
    AbilitiesIndex::Mine,
    AbilitiesIndex::DoorsAndSwitches,
    AbilitiesIndex::OpenContainers,
    AbilitiesIndex::AttackPlayers,
    AbilitiesIndex::AttackMobs,
};

[[nodiscard]] Player* findPlayer(std::string const& xuid, std::string const& name) {
    auto level = ll::service::getLevel();
    if (!level) return nullptr;
    Player* found = nullptr;
    level->forEachPlayer([&](Player& player) {
        if (!xuid.empty() && player.getXuid() == xuid) {
            found = &player;
            return false;
        }
        if (!name.empty() && player.getNameTag() == name) {
            found = &player;
            return false;
        }
        return true;
    });
    return found;
}

/// BDS state may only be touched on the server thread, while a control handler
/// runs on the reader thread. The state is shared so a timed-out wait cannot leave
/// the task writing into a dead frame.
template <typename Fn>
[[nodiscard]] bool runOnServerThread(Fn&& fn, std::chrono::milliseconds delay = {}) {
    struct State {
        std::mutex              mutex;
        std::condition_variable ready;
        bool                    done{};
    };
    auto state = std::make_shared<State>();
    auto task = [state, fn = std::forward<Fn>(fn)]() mutable {
        fn();
        {
            std::lock_guard lock{state->mutex};
            state->done = true;
        }
        state->ready.notify_all();
    };
    const auto& executor = ll::thread::ServerThreadExecutor::getDefault();
    std::shared_ptr<ll::data::CancellableCallback> scheduled;
    if (delay.count() == 0) executor.execute(std::move(task));
    else scheduled = executor.executeAfter(std::move(task), delay);
    std::unique_lock lock{state->mutex};
    return state->ready.wait_for(lock, std::chrono::seconds(5), [&] { return state->done; });
}

[[nodiscard]] Json accepted() {
    Json reply = Json::object();
    reply["accepted"] = true;
    return reply;
}

[[nodiscard]] Json refused(std::string_view reason) {
    Json reply = Json::object();
    reply["accepted"] = false;
    reply["reason"] = std::string{reason};
    return reply;
}

} // namespace

HandoffAgent::HandoffAgent(LinkBackendMod& mod) : mMod(mod) {}

HandoffAgent::~HandoffAgent() {
    for (const auto registration : mRegistrations) mMod.offGatewayRequest(registration);
}

void HandoffAgent::registerAll() {
    mRegistrations.push_back(mMod.onGatewayRequest(std::string{kPrepare}, [this](Json const& p) { return onPrepare(p); }));
    mRegistrations.push_back(mMod.onGatewayRequest(std::string{kDetach}, [this](Json const& p) { return onDetach(p); }));
    mRegistrations.push_back(mMod.onGatewayRequest(std::string{kBind}, [this](Json const& p) { return onBind(p); }));
    mRegistrations.push_back(mMod.onGatewayRequest(std::string{kCommit}, [this](Json const& p) { return onCommit(p); }));
    mRegistrations.push_back(mMod.onGatewayRequest(std::string{kAbort}, [this](Json const& p) { return onAbort(p); }));
}

Json HandoffAgent::onPrepare(Json const& payload) {
    const auto operationId = payload.value("operationId", std::string{});
    const auto xuid = payload.value("xuid", std::string{});
    const auto name = payload.value("playerName", std::string{});

    {
        std::lock_guard lock{mMutex};
        if (const auto found = mOperations.find(operationId); found != mOperations.end() && found->second.prepared) {
            return accepted();
        }
    }

    auto found = std::make_shared<bool>(false);
    const bool ran = runOnServerThread([xuid, name, found] { *found = findPlayer(xuid, name) != nullptr; });
    if (!ran) return refused("the server thread did not run prepare in time");
    if (!*found) return refused("the player is not on this server");

    // Input is gated by the gateway, without persisting a temporary permission override.
    std::lock_guard lock{mMutex};
    auto& operation = mOperations[operationId];
    operation.xuid = xuid;
    operation.playerName = name;
    operation.prepared = true;
    mMod.getSelf().getLogger().info("handoff {}: prepared '{}' without changing abilities", operationId, name);
    return accepted();
}

Json HandoffAgent::onDetach(Json const& payload) {
    const auto operationId = payload.value("operationId", std::string{});
    const auto xuid = payload.value("xuid", std::string{});
    const auto name = payload.value("playerName", std::string{});

    {
        std::lock_guard lock{mMutex};
        auto& operation = mOperations[operationId];
        operation.xuid = xuid;
        operation.playerName = name;
        if (operation.detached) return accepted();
    }

    struct Outcome {
        bool found{};
        bool released{};
    };
    auto outcome = std::make_shared<Outcome>();
    const bool ran = runOnServerThread([xuid, name, outcome] {
        auto* player = findPlayer(xuid, name);
        if (player == nullptr) return;
        outcome->found = true;
        auto handler = ll::service::getServerNetworkHandler();
        if (!handler) return;
        handler->disconnectClient(
            player->getNetworkIdentifier(),
            player->getClientSubId(),
            ::Connection::DisconnectFailReason::Unknown
        );
        outcome->released = true;
    });

    if (!ran) return refused("the server thread did not run the detach in time");
    if (!outcome->found) return refused("the player is not on this server");
    if (!outcome->released) return refused("no server network handler");

    std::lock_guard lock{mMutex};
    mOperations[operationId].detached = true;
    mMod.getSelf().getLogger().info("handoff {}: saved and released '{}'", operationId, name);
    return accepted();
}

Json HandoffAgent::onBind(Json const& payload) {
    // Sent to the target while it is still prewarming: the player has not logged
    // in yet, so there is nothing to restore. Record the arrival so commit and a
    // late abort can be matched to it.
    const auto operationId = payload.value("operationId", std::string{});
    std::lock_guard lock{mMutex};
    auto& operation = mOperations[operationId];
    operation.xuid = payload.value("xuid", std::string{});
    operation.playerName = payload.value("playerName", std::string{});
    return accepted();
}

Json HandoffAgent::onCommit(Json const& payload) {
    const auto operationId = payload.value("operationId", std::string{});
    const auto xuid = payload.value("xuid", std::string{});
    const auto name = payload.value("playerName", std::string{});

    const bool loadingEnded = runOnServerThread([xuid, name] {
        auto* player = findPlayer(xuid, name);
        const auto handler = ll::service::getServerNetworkHandler();
        if (!player || !handler) return;
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ServerboundLoadingScreenPacket);
        auto& end = static_cast<ServerboundLoadingScreenPacket&>(*packet);
        end.mSenderSubId = player->getClientSubId();
        end.mServerboundLoadingScreenPacketType = ServerboundLoadingScreenPacketType::EndLoadingScreen;
        if (const auto loading = player->getEntityContext().tryGetComponent<PlayerLoadingScreenComponent>()) {
            end.mLoadingScreenId = loading->mLoadingScreenId;
        }
        handler->handle(player->getNetworkIdentifier(), end);
    });
    if (!loadingEnded) return refused("the server thread did not finish target loading in time");

    struct Outcome {
        bool found{};
        int permission{};
        int gameType{};
        std::string before;
        std::string after;
        bool rebuilt{};
        bool loadingRestricted{};
    };
    auto outcome = std::make_shared<Outcome>();
    bool ran = false;
    for (int attempt = 0; attempt < 20; ++attempt) {
        ran = runOnServerThread([xuid, name, outcome] {
            auto* player = findPlayer(xuid, name);
            outcome->found = player != nullptr;
            if (!player) return;
            auto& abilities = player->getAbilities();
            outcome->loadingRestricted = false;
            for (const auto index : kInteractionAbilities) {
                const auto& ability = abilities.getAbility(AbilitiesLayer::LoadingScreen, index);
                if (ability.mType == Ability::Type::Bool && !ability.mValue->mBoolVal) {
                    outcome->loadingRestricted = true;
                }
            }
            if (outcome->loadingRestricted) return;
            const auto permission = abilities.mPermissions->mPlayerPermissions;
            outcome->permission = static_cast<int>(permission);
            outcome->gameType = static_cast<int>(player->getPlayerGameType());
            const auto interactionBits = [&abilities] {
                std::string bits;
                for (const auto ability : kInteractionAbilities) bits.push_back(abilities.getBool(ability) ? '1' : '0');
                return bits;
            };
            outcome->before = interactionBits();
            bool frozenBase = true;
            for (const auto index : kInteractionAbilities) {
                const auto& ability = abilities.getAbility(AbilitiesLayer::Base, index);
                frozenBase = frozenBase && ability.mType == Ability::Type::Bool && !ability.mValue->mBoolVal;
            }
            // Old releases persisted temporary freezes in the Base layer.
            if (frozenBase && outcome->before == "000000"
                && (permission == PlayerPermissionLevel::Member || permission == PlayerPermissionLevel::Operator)) {
                for (const auto index : kInteractionAbilities) {
                    abilities.getAbility(AbilitiesLayer::Base, index).mValue->mBoolVal = true;
                    auto& cached = abilities.getAbility(AbilitiesLayer::CustomCache, index);
                    if (cached.mType == Ability::Type::Bool) cached.mValue->mBoolVal = true;
                }
                outcome->rebuilt = interactionBits() != outcome->before;
            }
            outcome->after = interactionBits();
            if (auto level = ll::service::getLevel()) level->sendAllPlayerAbilities(*player);
            player->sendInventory(true);
        }, std::chrono::milliseconds{100});
        if (!ran || !outcome->found || !outcome->loadingRestricted) break;
    }
    if (!ran || !outcome->found) return refused("could not synchronize target player abilities");
    if (outcome->loadingRestricted) return refused("the target player is still restricted by its loading screen");

    {
        std::lock_guard lock{mMutex};
        std::erase_if(mOperations, [&](auto const& entry) {
            const auto& operation = entry.second;
            const bool samePlayer = !xuid.empty() ? operation.xuid == xuid : operation.playerName == name;
            return entry.first == operationId || (samePlayer && operation.detached);
        });
    }
    mMod.getSelf().getLogger().info(
        "handoff {}: committed '{}' (permission {}, interaction abilities {} -> {}, rebuilt {})",
        operationId, name, outcome->permission, outcome->before, outcome->after, outcome->rebuilt
    );
    auto reply = accepted();
    reply["permissionLevel"] = outcome->permission;
    reply["playerGameType"] = outcome->gameType;
    reply["interactionAbilitiesBefore"] = outcome->before;
    reply["interactionAbilities"] = outcome->after;
    reply["permissionsRebuilt"] = outcome->rebuilt;
    return reply;
}

Json HandoffAgent::onAbort(Json const& payload) {
    const auto operationId = payload.value("operationId", std::string{});
    std::lock_guard lock{mMutex};
    mOperations.erase(operationId);
    mMod.getSelf().getLogger().info("handoff {}: aborted without changing player abilities", operationId);
    return accepted();
}

} // namespace link_backend