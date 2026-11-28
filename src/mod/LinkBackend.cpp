#include "mod/LinkBackend.h"

#include <ll/api/command/CommandHandle.h>
#include <ll/api/command/CommandRegistrar.h>
#include <ll/api/command/SoftEnum.h>
#include <ll/api/memory/Hook.h>
#include <ll/api/mod/RegisterHelper.h>
#include <ll/api/service/Bedrock.h>

#include <mc/certificates/identity/PlayerAuthenticationInfo.h>
#include <mc/common/Globals.h>
#include <mc/deps/ecs/gamerefs_entity/EntityContext.h>
#include <mc/deps/ecs/gamerefs_entity/GameRefsEntity.h>
#include <mc/certificates/identity/PlayerAuthenticationType.h>
#include <mc/network/ConnectionRequest.h>
#include <mc/network/ServerNetworkHandler.h>
#include <mc/network/packet/LoginPacket.h>
#include <mc/server/commands/CommandOrigin.h>
#include <mc/server/commands/CommandOutput.h>
#include <mc/server/commands/CommandPermissionLevel.h>
#include <mc/server/commands/CommandSelector.h>
#include <mc/world/actor/player/Player.h>

#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>

namespace link_backend {

/// Tag type for the transfer target. It carries no enumerators of its own: the
/// gateway reports which servers exist, and those become the soft enum's values,
/// so the command always offers exactly the reachable backends.
enum class CrossLinkServer {};

/// `/cltransfer <player selector> <server tag>` — the entry point for a handoff.
/// The gateway plugin only listens on the control channel, so without a command
/// like this nothing on the BDS side can start one. A named namespace on purpose:
/// the command reflection needs a type with linkage.
struct TransferParams {
    CommandSelector<Player>                player;
    ll::command::SoftEnum<CrossLinkServer> target;
};

namespace {

/// The default `AgentConfig` writes this into config.json; it is compared against
/// so a fresh install gets a clear warning instead of a confusing auth failure.
constexpr std::string_view kPlaceholderToken = "replace-with-the-same-token-as-crosslink";

bool startsWith(std::string_view value, std::string_view prefix) {
    return !prefix.empty() && value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

/// Recovers the XUID the gateway smuggled through a client property field.
std::string carrierXuid(std::string const& value, std::string_view xuidPrefix, std::string_view devicePrefix) {
    if (startsWith(value, xuidPrefix)) return value.substr(xuidPrefix.size());
    if (startsWith(value, devicePrefix)) return value.substr(devicePrefix.size());
    // Legacy prefixes from the predecessor project.
    if (startsWith(value, "MeshGate-XUID:")) return value.substr(14);
    if (startsWith(value, "meshgate:xuid:")) return value.substr(14);
    return {};
}

/// Mojang's offline UUID for an XUID: MD5 of a fixed prefix plus the decimal id,
/// with the version and variant nibbles forced to UUID v3. BDS exported this as
/// makePlayerUUIDForXUID until 26.60 dropped it, so it is computed here — the
/// gateway derives the same value, and the two must agree or player data forks.
[[nodiscard]] mce::UUID uuidFromXuid(std::string const& xuid) {
    const std::string input = "pocket-auth-1-xuid:" + xuid;
    std::array<unsigned char, 16> digest{};

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_MD5_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())), static_cast<ULONG>(input.size()), 0);
            BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(algorithm, 0);
    }

    digest[6] = static_cast<unsigned char>((digest[6] & 0x0FU) | 0x30U);
    digest[8] = static_cast<unsigned char>((digest[8] & 0x3FU) | 0x80U);

    std::uint64_t high = 0;
    std::uint64_t low = 0;
    for (std::size_t index = 0; index < 8; ++index) {
        high = (high << 8U) | digest[index];
        low = (low << 8U) | digest[index + 8];
    }
    return mce::UUID{high, low};
}

/// The gateway has to be the only thing streaming world data. A client generating
/// its own terrain builds it for a world it is about to leave, which shows up as
/// artifacts right after a handoff.
///
/// Read from the properties file instead of hooking the server: the symbol that
/// carries this setting moves between BDS versions, and a missing symbol would
/// stop the whole mod from loading.
bool clientSideChunkGenEnabled() {
    for (const auto* name : {"server.properties", "server_properties.txt"}) {
        std::ifstream input{name};
        if (!input) continue;
        std::string line;
        while (std::getline(input, line)) {
            if (line.rfind("client-side-chunk-generation-enabled", 0) != 0) continue;
            const auto equals = line.find('=');
            if (equals == std::string::npos) continue;
            auto value = line.substr(equals + 1);
            while (!value.empty() && (value.back() == '\r' || value.back() == ' ')) value.pop_back();
            return value == "true";
        }
    }
    return false;
}

/// The gateway reports the reachable backends in its hello ack; mirror them into
/// the command's tag so the offered values are always the real topology.
void refreshTransferTargets(LinkBackendMod& mod) {
    std::vector<std::string> servers;
    const auto info = mod.gatewayInfo();
    if (const auto found = info.find("servers"); found != info.end() && found->is_array()) {
        for (auto const& entry : *found) {
            if (entry.is_string()) servers.push_back(entry.get<std::string>());
        }
    }
    ll::command::CommandRegistrar::getServerInstance().setSoftEnumValues(
        ll::command::enum_name_v<CrossLinkServer>,
        servers
    );
}

} // namespace

LinkBackendMod& LinkBackendMod::getInstance() {
    static LinkBackendMod instance;
    return instance;
}

std::string LinkBackendMod::carrierPrefix(std::string_view which) const {
    return which == "device" ? mConfig.deviceCarrierPrefix : mConfig.xuidCarrierPrefix;
}

void LinkBackendMod::rememberIdentity(std::string const& xuid, std::string const& name) {
    if (xuid.empty()) return;
    std::lock_guard lock{mIdentityMutex};
    mXuidToName[xuid] = name;
    if (!name.empty()) mNameToXuid[name] = xuid;
}

bool LinkBackendMod::connected() const noexcept { return mClient && mClient->connected(); }

std::string LinkBackendMod::serverId() const { return mClientConfig.serverId; }

Json LinkBackendMod::gatewayInfo() const { return mClient ? mClient->gatewayInfo() : Json::object(); }

bool LinkBackendMod::requestTransfer(
    std::string const& xuid,
    std::string const& playerName,
    std::string const& target,
    Json&              reply,
    std::string&       error
) {
    if (!mClient) {
        error = "the control client is not running";
        return false;
    }
    auto payload = Json::object();
    payload["xuid"] = xuid;
    payload["playerName"] = playerName;
    payload["identity"] = xuid.empty() ? playerName : xuid;
    payload["target"] = target;
    payload["source"] = mClientConfig.serverId;
    return mClient->request("crosslink.transfer.request", std::move(payload), reply, error);
}

void LinkBackendMod::requestTransferAsync(
    std::string const& xuid,
    std::string const& playerName,
    std::string const& target,
    ReplyHandler       handler
) {
    if (!mClient) {
        if (handler) handler(false, Json::object(), "the control client is not running");
        return;
    }
    auto payload = Json::object();
    payload["xuid"] = xuid;
    payload["playerName"] = playerName;
    payload["identity"] = xuid.empty() ? playerName : xuid;
    payload["target"] = target;
    payload["source"] = mClientConfig.serverId;
    mClient->requestAsync("crosslink.transfer.request", std::move(payload), std::move(handler));
}

std::uint64_t LinkBackendMod::onGatewayRequest(std::string const& kind, RequestHandler handler) {
    return mClient ? mClient->onGatewayRequest(kind, std::move(handler)) : 0;
}

bool LinkBackendMod::offGatewayRequest(std::uint64_t registration) {
    return mClient && mClient->offGatewayRequest(registration);
}

std::uint64_t LinkBackendMod::onConnectionChange(std::function<void(bool)> observer) {
    return mClient ? mClient->onConnectionChange(std::move(observer)) : 0;
}

bool LinkBackendMod::offConnectionChange(std::uint64_t registration) {
    return mClient && mClient->offConnectionChange(registration);
}

bool LinkBackendMod::xuidOf(std::string const& playerName, std::string& xuid) const {
    std::lock_guard lock{mIdentityMutex};
    const auto found = mNameToXuid.find(playerName);
    if (found == mNameToXuid.end()) return false;
    xuid = found->second;
    return true;
}

std::string LinkBackendMod::nameOfXuid(std::string const& xuid) const {
    std::lock_guard lock{mIdentityMutex};
    const auto found = mXuidToName.find(xuid);
    return found == mXuidToName.end() ? std::string{} : found->second;
}

bool LinkBackendMod::load() {
    auto& self = getSelf();
    const auto path = self.getConfigDir() / "config.json";

    // ll::config writes a fully defaulted file when it is missing, and merges an
    // older file into the current defaults otherwise, so adding a field never
    // invalidates an existing deployment. It returns false when it had to rewrite.
    if (!ll::config::loadConfig(mConfig, path)) {
        self.getLogger().info("updated {} to configuration version {}", path.string(), mConfig.version);
    }

    mClientConfig.host = mConfig.gatewayHost;
    mClientConfig.port = static_cast<std::uint16_t>(mConfig.gatewayPort);
    mClientConfig.token = mConfig.token;
    mClientConfig.serverId = mConfig.serverId;
    mClientConfig.heartbeatSeconds = mConfig.heartbeatSeconds;
    mClientConfig.requestTimeoutSeconds = mConfig.requestTimeoutSeconds;
    mClientConfig.reconnectSeconds = mConfig.reconnectSeconds;
    if (auto const& version = self.getManifest().version) {
        mClientConfig.agentVersion = std::format("{}.{}.{}", version->major, version->minor, version->patch);
    }

    if (mConfig.token == kPlaceholderToken) {
        self.getLogger().warn("config.token is still the placeholder; the gateway will refuse this agent");
    } else if (mConfig.token.size() < 32) {
        self.getLogger().error("config.token is shorter than 32 characters; the gateway will refuse this agent");
    }
    if (mConfig.serverId.empty()) {
        self.getLogger().error("config.serverId is empty; it must match a server id in the gateway configuration");
    }

    mClient = std::make_unique<ControlClient>(mClientConfig);
    self.getLogger().info(
        "LinkBackend loaded as server '{}' -> gateway {}:{}",
        mClientConfig.serverId,
        mClientConfig.host,
        mClientConfig.port
    );
    return true;
}

bool LinkBackendMod::enable() {
    auto& self = getSelf();
    if (clientSideChunkGenEnabled()) {
        self.getLogger().warn(
            "client-side-chunk-generation-enabled is true; set it to false in server.properties, otherwise clients "
            "generate terrain for a world they are about to leave"
        );
    }
    mClient->onConnectionChange([this](bool connected) {
        auto& logger = getSelf().getLogger();
        if (connected) {
            const auto info = mClient->gatewayInfo();
            logger.info(
                "connected to CrossLink (protocol {}, game {}, transport {})",
                info.value("protocolVersion", 0),
                info.value("gameVersion", std::string{"?"}),
                info.value("transport", std::string{"?"})
            );
            refreshTransferTargets(*this);
        } else {
            logger.warn("lost the CrossLink control connection, retrying every {}s", mClientConfig.reconnectSeconds);
        }
    });
    mClient->start();

    mHandoff = std::make_unique<HandoffAgent>(*this);
    mHandoff->registerAll();

    auto& registrar = ll::command::CommandRegistrar::getServerInstance();
    auto& command = registrar.getOrCreateCommand(
        "cltransfer",
        "Transfer players to another CrossLink backend",
        ::CommandPermissionLevel::GameDirectors
    );
    command.overload<TransferParams>()
        .required("player")
        .required("target")
        .execute([](CommandOrigin const& origin, CommandOutput& output, TransferParams const& params) {
            auto& mod = LinkBackendMod::getInstance();
            const std::string target = params.target;
            // A handoff to the server a player already occupies is never valid.
            if (target == mod.serverId()) {
                output.error("players are already on '{}'", target);
                return;
            }
            const auto selected = params.player.results(origin);
            if (selected.empty()) {
                output.error("no players matched the selector");
                return;
            }
            std::size_t requested = 0;
            for (auto* player : selected) {
                if (player == nullptr) continue;
                const std::string name = player->getNameTag();
                std::string xuid = player->getXuid();
                if (xuid.empty()) mod.xuidOf(name, xuid);
                // Async on purpose: a blocking request would stall the server
                // thread for the whole agent timeout, once per selected player.
                mod.requestTransferAsync(
                    xuid,
                    name,
                    target,
                    [name, target](bool ok, Json const&, std::string const& error) {
                        auto& logger = LinkBackendMod::getInstance().getSelf().getLogger();
                        if (ok) {
                            logger.info("transfer of '{}' to '{}' accepted by the gateway", name, target);
                        } else {
                            logger.warn("transfer of '{}' to '{}' failed: {}", name, target, error);
                        }
                    }
                );
                ++requested;
            }
            output.success("requested transfer of {} player(s) to '{}'", requested, target);
        });

    self.getLogger().info("enabled");
    return true;
}

bool LinkBackendMod::disable() {
    mHandoff.reset();
    if (mClient) mClient->stop();
    getSelf().getLogger().info("disabled");
    return true;
}

bool LinkBackendMod::unload() {
    mClient.reset();
    return true;
}

} // namespace link_backend

namespace {

using link_backend::LinkBackendMod;
using link_backend::carrierXuid;

/// Reads the gateway's identity carriers back out of the login and hands BDS a
/// fully authenticated player, so a transfer keeps the same XUID on every server.
bool injectIdentity(ConnectionRequest const& request, PlayerAuthenticationInfo& info) {
    auto& mod = LinkBackendMod::getInstance();
    const auto xuid = carrierXuid(request.getDeviceModel(), mod.carrierPrefix("xuid"), mod.carrierPrefix("device"));
    const auto deviceXuid = xuid.empty() ? carrierXuid(request.getDeviceId(), mod.carrierPrefix("xuid"), mod.carrierPrefix("device")) : xuid;
    if (deviceXuid.empty()) return false;

    info.Xuid = deviceXuid;
    info.XboxLiveName = request.getThirdPartyName();
    info.PlayFabId = request.getPlatformOnlineId();
    info.PublicKey = {};
    info.AuthenticatedUuid = link_backend::uuidFromXuid(deviceXuid);
    mod.rememberIdentity(deviceXuid, request.getThirdPartyName());
    return true;
}

} // namespace

LL_AUTO_TYPE_INSTANCE_HOOK(
    LinkBackendValidateLoginHook,
    HookPriority::Normal,
    ServerNetworkHandler,
    &ServerNetworkHandler::$_validateLoginPacket,
    std::optional<PlayerAuthenticationInfo>,
    NetworkIdentifier const& source,
    LoginPacket const& packet
) {
    auto validated = origin(source, packet);
    auto const& request = packet.mConnectionRequest.get();
    if (!validated || !request) return validated;
    if (injectIdentity(*request, *validated)) {
        const_cast<ConnectionRequest&>(*request).mAuthenticationType = PlayerAuthenticationType::Full;
    }
    return validated;
}

LL_AUTO_TYPE_INSTANCE_HOOK(
    LinkBackendCreatePlayerHook,
    HookPriority::Normal,
    ServerNetworkHandler,
    &ServerNetworkHandler::createNewPlayer,
    OwnerPtr<EntityContext>,
    NetworkIdentifier const& source,
    ConnectionRequest const& connectionRequest,
    PlayerAuthenticationInfo const& playerInfo
) {
    auto enriched = playerInfo;
    if (!injectIdentity(connectionRequest, enriched)) return origin(source, connectionRequest, playerInfo);
    auto normalized = connectionRequest;
    normalized.mAuthenticationType = PlayerAuthenticationType::Full;
    return origin(source, normalized, enriched);
}

LL_REGISTER_MOD(link_backend::LinkBackendMod, link_backend::LinkBackendMod::getInstance())

// The single narrow ABI surface other LeviLamina mods link against.
LINK_BACKEND_EXPORT link_backend::IAgentApi* linkBackendApi() { return &link_backend::LinkBackendMod::getInstance(); }

LINK_BACKEND_EXPORT std::uint32_t linkBackendApiVersion() { return LINK_BACKEND_API_VERSION; }
