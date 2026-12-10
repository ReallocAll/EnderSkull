#include "animated_skin.h"
#include "appearance.h"
#include "bedrock_lookup.h"
#include "chunk_cache.h"
#include "frame_display.h"
#include "java_worker.h"
#include "messages.h"
#include "packets.h"
#include "stand_display.h"
#include "wear.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <endstone/endstone.hpp>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace enderskull {
namespace {

namespace msg = messages;

constexpr char kAvatarPermission[] = "enderskull.avatar";
constexpr auto kHeadItem = endstone::ItemTypeId::minecraft("player_head");
constexpr std::string_view kHeadBlock = "minecraft:player_head";
const std::string kSkinTag = "EnderSkull";
constexpr std::uint64_t kRefreshTicks = 5;
constexpr int kRadius = 24;
constexpr std::size_t kMaxVisible = 16;
constexpr ActorId kFirstActor = ActorId{1} << 61;
constexpr auto kAvatarWait = std::chrono::seconds(45);
constexpr auto kAvatarRejoinWait = std::chrono::seconds(60);
constexpr auto kAvatarLifetime = std::chrono::seconds(60);
constexpr auto kPackHandshakeLifetime = std::chrono::seconds(90);
constexpr std::uint64_t kAnimatedHeadRevealFrames = 4;
constexpr std::uint64_t kWearReconcileTicks = 20;
constexpr std::size_t kWearViewLimit = 8;

using Clock = std::chrono::steady_clock;
using PlacementKey = std::pair<std::string, BlockPos>;
struct FrameSkin {
    std::optional<std::string> stored;
    std::optional<std::string> animated;
    std::optional<HeadModel> model;
    bool stored_loaded = false;
    bool animated_loaded = false;
};

using FrameSkins = std::unordered_map<std::string, FrameSkin>;

struct PendingChange {
    bool expect_head;
    std::optional<Head> placement;
};

struct AvatarAnchor {
    Point position;
    float yaw;
};

struct AvatarActor {
    ActorUuid uuid;
    ActorId actor;
    Clock::time_point expires;
    std::shared_ptr<const AvatarAppearance> appearance;
    AvatarAnchor anchor;
    AvatarSkinIds ids;
    AvatarForm form;
    std::uint64_t reveal_frame;
    bool revealed = false;
};

struct AvatarRequest {
    Clock::time_point expires;
    AvatarSkinIds ids;
    AvatarForm form;
    bool rejoin;
    bool give;
};

class WearAudience {
  public:
    void addPlayer(const endstone::Player &player)
    {
        const auto unique = player.getId();
        const auto runtime = player.getRuntimeId();
        const std::scoped_lock lock(mutex_);
        if (const auto it = ids_.find(unique); it != ids_.end() && it->second != runtime) {
            forgetRuntime(it->second);
        }
        ids_.insert_or_assign(unique, runtime);
        equipment_.watch(runtime);  // Join, respawn or dimension change: re-read the committed slot.
    }

    void forgetPlayer(const endstone::Player &player)
    {
        const auto unique = player.getId();
        const auto address = player.getAddress();
        const std::scoped_lock lock(mutex_);
        if (const auto it = ids_.find(unique); it != ids_.end()) {
            forgetRuntime(it->second);
            ids_.erase(it);
        }
        viewers_.erase(address);
    }

    void observe(protocol::PacketId id, const endstone::SocketAddress &address, std::string_view payload)
    {
        if (address.getHostname().empty() || !address.getPort()) {
            return;
        }
        if (id == protocol::PacketId::MobArmorEquipment) {
            if (const auto owner = protocol::armorOwnerRuntimeId(payload)) {
                const std::scoped_lock lock(mutex_);
                equipment_.mark(*owner);  // The payload names the wearer, not the packet recipient.
            }
        }
        else if (id == protocol::PacketId::AddPlayer) {
            const auto runtime = protocol::addedPlayerRuntimeId(payload);
            if (!runtime || !*runtime || *runtime >= static_cast<std::uint64_t>(kFirstActor)) {
                return;  // Do not track our own synthetic avatars.
            }
            const std::scoped_lock lock(mutex_);
            auto it = viewers_.find(address);
            if (it == viewers_.end() && viewers_.size() < 256) {
                it = viewers_.try_emplace(address).first;
            }
            if (it != viewers_.end() && it->second.size() < 256) {
                it->second.insert(*runtime);
            }
        }
        else if (id == protocol::PacketId::RemoveActor) {
            const auto unique = protocol::removedActorId(payload);
            if (!unique || *unique >= kFirstActor) {
                return;
            }
            const std::scoped_lock lock(mutex_);
            const auto net = ids_.find(*unique);
            const auto it = viewers_.find(address);
            if (net != ids_.end() && it != viewers_.end()) {
                it->second.erase(net->second);
            }
        }
        else if (id == protocol::PacketId::ChangeDimension) {
            const std::scoped_lock lock(mutex_);
            viewers_.erase(address);
        }
    }

    [[nodiscard]] bool sees(const endstone::SocketAddress &address, std::uint64_t runtime) const
    {
        const std::scoped_lock lock(mutex_);
        const auto it = viewers_.find(address);
        return it != viewers_.end() && it->second.contains(runtime);
    }

    [[nodiscard]] EquipmentChanges::Ids takeEquipmentChanges()
    {
        const std::scoped_lock lock(mutex_);
        return equipment_.take();
    }

    void clear()
    {
        const std::scoped_lock lock(mutex_);
        viewers_.clear();
        ids_.clear();
        equipment_ = {};
    }

  private:
    void forgetRuntime(std::uint64_t runtime)
    {
        equipment_.forget(runtime);
        for (auto &[address, known] : viewers_) {
            known.erase(runtime);
        }
    }

    mutable std::mutex mutex_;
    EquipmentChanges equipment_;
    std::unordered_map<ActorId, std::uint64_t> ids_;
    std::unordered_map<endstone::SocketAddress, std::unordered_set<std::uint64_t>> viewers_;
};

struct BedrockRequest {
    std::string key;
    std::string display_name;
};

struct Viewer {
    WearView wear;
    HelmetWear helmet;
    HeadView view;
    std::string dimension;
    std::uint64_t ready_frame = 0;
    std::optional<JavaKey> java_request;
    std::optional<BedrockRequest> bedrock_request;
    std::optional<AvatarRequest> avatar_request;
    std::optional<AvatarActor> avatar;
    bool head_mask = false;
};

std::string dimensionKey(const endstone::Dimension &dimension)
{
    return dimension.getLevel().getName() + ':' + dimension.getName();
}

template <typename Block> BlockPos blockPosition(const Block &block)
{
    return {block.getX(), block.getY(), block.getZ()};
}

ChunkPos chunkPosition(const endstone::Chunk &chunk)
{
    return {chunk.getX(), chunk.getZ()};
}

bool hasHead(endstone::Dimension &dimension, BlockPos pos)
{
    const auto block = dimension.getBlockAt(pos.x, pos.y, pos.z);
    return block && block->getType() == kHeadBlock;
}

std::optional<std::string> skullSkinKey(const std::optional<endstone::ItemStack> &item)
{
    if (!item || item->getType().getId() != kHeadItem) {
        return std::nullopt;
    }
    const auto tag = item->getNbt();
    if (tag.contains(kSkinTag)) {
        if (const auto *skin = tag.at(kSkinTag).get_if<endstone::StringTag>()) {
            return skin->value();
        }
    }
    return std::nullopt;
}

ActorUuid avatarPlayerId(const endstone::Player &player)
{
    const auto id = player.getUniqueId();
    ActorUuid uuid{};
    std::ranges::copy(id, uuid.begin());
    return uuid;
}

void send(const endstone::Player &viewer, const protocol::Packet &packet)
{
    viewer.sendPacket(static_cast<int>(packet.id), packet.payload);
}

void removeHeadActor(const endstone::Player &viewer, const HeadActor &actor)
{
    if (!actor.list_entry) {
        send(viewer, protocol::remove(actor.id));
        return;
    }
    for (const auto &packet : protocol::despawnAvatar(*actor.list_entry, actor.id)) {
        send(viewer, packet);
    }
}

void clearView(const endstone::Player &viewer, Viewer &state)
{
    state.view.clear([&viewer](const HeadActor &actor) { removeHeadActor(viewer, actor); });
}

AvatarAnchor previewAnchor(const endstone::Player &viewer)
{
    const auto location = viewer.getLocation();
    const auto yaw = location.getYaw();
    const auto angle = yaw * (std::numbers::pi_v<float> / 180.0F);
    constexpr float distance = 3.0F;
    return {{location.getX() - std::sin(angle) * distance, location.getY(),
             location.getZ() + std::cos(angle) * distance},
            yaw + 180.0F};
}

msg::Language serverLanguage(const endstone::Server &server)
{
    return msg::fromLocale(server.getLanguage().getLocale());
}

template <typename Phrase, typename... Args>
void reply(const endstone::CommandSender &sender, const Phrase &phrase, const Args &...args)
{
    sender.sendMessage(std::string(phrase.get(serverLanguage(sender.getServer()), args...)));
}

template <typename Phrase, typename... Args>
void replyError(const endstone::CommandSender &sender, const Phrase &phrase, const Args &...args)
{
    sender.sendErrorMessage(std::string(phrase.get(serverLanguage(sender.getServer()), args...)));
}

void sendUsage(const endstone::CommandSender &sender)
{
    const auto language = serverLanguage(sender.getServer());
    for (const auto &line : msg::kHelp) {
        sender.sendMessage(std::string(line.get(language)));
    }
    if (sender.hasPermission(kAvatarPermission)) {
        for (const auto &line : msg::kAvatarHelp) {
            sender.sendMessage(std::string(line.get(language)));
        }
    }
}

msg::Text javaErrorText(JavaError error)
{
    switch (error) {
    case JavaError::UnknownPlayer:
        return msg::kJavaPlayerNotFound;
    case JavaError::NoSkin:
        return msg::kJavaNoSkin;
    case JavaError::MissingTexture:
        return msg::kJavaTextureNotFound;
    case JavaError::InvalidTexture:
        return msg::kJavaInvalidTexture;
    case JavaError::Unavailable:
        return msg::kMojangUnavailable;
    }
    return msg::kJavaLookupFailed;
}

msg::Text bedrockErrorText(BedrockError error)
{
    switch (error) {
    case BedrockError::InvalidGamertag:
        return msg::kInvalidGamertag;
    case BedrockError::UnknownGamertag:
        return msg::kUnknownGamertag;
    case BedrockError::NoModel:
        return msg::kNoModel;
    case BedrockError::UnsupportedModel:
        return msg::kUnsupportedModel;
    case BedrockError::ResolverUnavailable:
        return msg::kXboxUnavailable;
    case BedrockError::ModelUnavailable:
        return msg::kModelUnavailable;
    }
    return msg::kBedrockLookupFailed;
}

}  // namespace

class EnderSkullPlugin : public endstone::Plugin {
  public:
    void onEnable() override
    {
        auto &server = getServer();
        const auto *level = server.getLevel();
        if (server.getProtocolVersion() != protocol::kVersion || !level) {
            getLogger().warning(
                msg::kWorldRequired.get(serverLanguage(server), protocol::kGameVersion, protocol::kVersion));
            return;
        }

        std::filesystem::create_directories(getDataFolder());
        store_.emplace(getDataFolder() / "skulls.sqlite3");
        std::error_code ec;
        offline_bedrock_ = std::filesystem::is_regular_file(getDataFolder() / "bedrock-offline.enabled", ec);
        if (offline_bedrock_) {
            getLogger().info(msg::kOfflineEnabled.get(serverLanguage(server)));
        }
        for (auto *dimension : level->getDimensions()) {
            const auto id = dimensionKey(*dimension);
            for (const auto &chunk : dimension->getLoadedChunks()) {
                chunks_.load(id, chunkPosition(*chunk));
            }
        }
        for (const auto *player : server.getOnlinePlayers()) {
            viewers_[player->getUniqueId()].ready_frame = frame_ + 1;
            wear_audience_.addPlayer(*player);
            stand_display_.join(*player);
            frame_display_.join(*player);
        }

        registerEvent(&EnderSkullPlugin::onPlace, *this, endstone::EventPriority::Monitor, true);
        registerEvent(&EnderSkullPlugin::onBreak, *this, endstone::EventPriority::Monitor, true);
        registerEvent(&EnderSkullPlugin::onChunkLoad, *this);
        registerEvent(&EnderSkullPlugin::onChunkUnload, *this);
        registerEvent(&EnderSkullPlugin::onJoin, *this);
        registerEvent(&EnderSkullPlugin::onQuit, *this);
        registerEvent(&EnderSkullPlugin::onDimension, *this);
        registerEvent(&EnderSkullPlugin::onRespawn, *this);
        registerEvent(&EnderSkullPlugin::onDisplayPacket, *this, endstone::EventPriority::Highest, true);
        ensureAvatarListener();  // Observe committed equipment and visibility; never edit inventory packets.
        refresh_task_ =
            server.getScheduler().runTaskTimer(*this, [this] { refresh(); }, kRefreshTicks, kRefreshTicks);
        wear_task_ = server.getScheduler().runTaskTimer(
            *this,
            [this] {
                refreshWear();
                try {
                    stand_display_.refresh(getServer(), *store_, next_actor_);
                    frame_display_.refresh(getServer(), *store_, chunks_, next_actor_);
                }
                catch (const std::exception &error) {
                    getLogger().error(msg::kRefreshFailed.get(serverLanguage(getServer()), error.what()));
                }
            },
            1, 1);
    }

    void onDisable() override
    {
        if (refresh_task_) {
            refresh_task_->cancel();
            refresh_task_.reset();
        }
        if (wear_task_) {
            wear_task_->cancel();
            wear_task_.reset();
        }
        bedrock_.reset();
        java_.reset();
        if (!store_) {
            return;
        }
        stand_display_.clear(getServer());
        frame_display_.clear(getServer());
        for (const auto *player : getServer().getOnlinePlayers()) {
            if (const auto it = viewers_.find(player->getUniqueId()); it != viewers_.end()) {
                clearAvatar(*player, it->second);
                clearView(*player, it->second);
                clearWear(*player, it->second);
            }
        }
        wear_audience_.clear();
        had_worn_ = false;
        avatar_capture_.clear();
        classic_arms_.clear();
        avatar_rejoins_.clear();
        {
            const std::scoped_lock lock(pack_mutex_);
            head_mask_connections_.clear();
        }
        avatar_listener_ = false;
        try {
            commitPending();
        }
        catch (const std::exception &error) {
            getLogger().error(msg::kShutdownSaveFailed.get(serverLanguage(getServer()), error.what()));
        }
        viewers_.clear();
        chunks_.clear();
        pending_.clear();
        store_.reset();
    }

    bool onCommand(endstone::CommandSender &sender, const endstone::Command &,
                   const std::vector<std::string> &args) override
    {
        const auto mode = args.empty() ? std::string_view{} : std::string_view(args.front());
        if (mode == "help") {
            sendUsage(sender);
            return true;
        }
        auto *player = sender.asPlayer();
        if (!player) {
            replyError(sender, msg::kInGameOnly);
            return true;
        }
        if (!store_ || !protocol::supports(player->getGameVersion())) {
            replyError(sender, msg::kUnsupportedClient, protocol::kGameVersion);
            return true;
        }

        try {
            if (mode == "avatar") {
                handleAvatar(*player, args);
                return true;
            }
            if (mode == "java" || mode == "texture") {
                if (args.size() != 2) {
                    sendUsage(sender);
                }
                else {
                    requestJava(*player, mode == "java" ? JavaSource::Player : JavaSource::Texture, args[1]);
                }
                return true;
            }

            const std::size_t index = mode == "bedrock" ? 1 : 0;
            if (args.size() > index + 1) {
                sendUsage(sender);
                return true;
            }
            const auto *source = args.size() == index ? player : getServer().getPlayer(args[index]);
            if (source) {
                giveBedrockHead(*player, *source);
            }
            else if (mode == "bedrock") {
                requestBedrock(*player, args[index]);
            }
            else {
                replyError(sender, msg::kNoOnlinePlayer);
            }
        }
        catch (const std::exception &error) {
            reportCreateError(sender, error);
        }
        return true;
    }

  private:
    void reportCreateError(endstone::CommandSender &sender, const std::exception &error)
    {
        getLogger().error(msg::kLogCreateFailed.get(serverLanguage(getServer()), error.what()));
        replyError(sender, msg::kCreateFailed);
    }

    void readHelmet(const endstone::Player &player, HelmetWear &state)
    {
        state.update(skullSkinKey(player.getInventory().getHelmet()), wear_revision_,
                     [&](std::string_view id) { return loadAnimatedSkin(*store_, id); });
    }

    static void removeWear(const endstone::Player &player, const WearActor &actor)
    {
        for (const auto &packet : protocol::despawnAvatar(actor.uuid, actor.id)) {
            send(player, packet);
        }
    }

    static void clearWear(const endstone::Player &player, Viewer &state)
    {
        state.wear.clear([&](const WearActor &actor) { removeWear(player, actor); });
    }

    void refreshWear()
    {
        ++wear_tick_;
        const bool reconcile = wear_tick_ % kWearReconcileTicks == 0;
        const auto dirty = wear_audience_.takeEquipmentChanges();
        if (!reconcile && dirty.empty() && !had_worn_) {
            return;
        }
        const bool previously_worn = std::exchange(had_worn_, false);
        try {
            const auto players = getServer().getOnlinePlayers();
            struct Target {
                std::uint64_t id;
                endstone::SocketAddress address;
                std::string dimension;
                Point feet;
                WearTarget wear;
            };
            std::vector<Target> active;
            for (const auto *owner : players) {
                const auto it = viewers_.find(owner->getUniqueId());
                if (it == viewers_.end() || !owner->isValid() || owner->isDead()) {
                    continue;
                }
                const auto runtime = owner->getRuntimeId();
                auto &helmet = it->second.helmet;
                if (reconcile || dirty.contains(runtime)) {
                    readHelmet(*owner, helmet);
                }
                if (!helmet.visual()) {
                    continue;
                }
                had_worn_ = true;
                if (it->second.ready_frame > frame_ || owner->isSneaking() || owner->isGliding() ||
                    owner->isFlying() || owner->isInWater() || owner->isInLava() ||
                    owner->getGameMode() == endstone::GameMode::Spectator) {
                    continue;
                }
                const auto address = owner->getAddress();
                const auto location = owner->getLocation();
                const Point feet{location.getX(), location.getY(), location.getZ()};
                const auto pose = wearPose(feet, location.getPitch(), location.getYaw());
                if (pose && !address.getHostname().empty() && address.getPort() != 0) {
                    active.push_back({runtime,
                                      address,
                                      dimensionKey(owner->getDimension()),
                                      feet,
                                      {helmet.revision(), *pose, *helmet.visual()}});
                }
            }
            if (!previously_worn && !had_worn_) {
                return;
            }
            for (const auto *viewer : players) {
                const auto it = viewers_.find(viewer->getUniqueId());
                if (it == viewers_.end() || it->second.ready_frame > frame_ ||
                    !protocol::supports(viewer->getGameVersion())) {
                    continue;
                }
                const auto here = viewer->getLocation();
                const Point position{here.getX(), here.getY(), here.getZ()};
                const auto dimension = dimensionKey(viewer->getDimension());
                const auto address = viewer->getAddress();
                const auto viewer_id = viewer->getRuntimeId();
                WearTargets targets;
                for (const auto &target : active) {
                    // No wearer or same-connection split-screen recipient ever gets this fake actor.
                    if (!otherWearClient(viewer_id, target.id, target.address == address) ||
                        target.dimension != dimension ||
                        distanceSquared(position, target.feet) > kRadius * kRadius ||
                        !wear_audience_.sees(address, target.id)) {
                        continue;
                    }
                    targets.emplace(target.id, target.wear);
                    if (targets.size() == kWearViewLimit) {
                        break;
                    }
                }
                it->second.wear.refresh(
                    viewer_id, targets, next_actor_, wear_tick_,
                    [&](ActorId id, const WearTarget &target) {
                        const WearActor actor{randomActorUuid(), id};
                        for (const auto &packet :
                             protocol::spawnWornPersona(actor.uuid, id, target.pose, target.skin)) {
                            send(*viewer, packet);
                        }
                        return actor;
                    },
                    [&](ActorId id, const WearPose &pose) {
                        send(*viewer, protocol::moveWornPersona(id, pose));
                    },
                    [&](ActorId id) { send(*viewer, protocol::reveal(id)); },
                    [&](ActorId id) {
                        for (const auto &packet : protocol::animatePersonaHead(id)) {
                            send(*viewer, packet);
                        }
                    },
                    [&](const WearActor &actor) { removeWear(*viewer, actor); });
            }
        }
        catch (const std::exception &error) {
            had_worn_ = true;
            getLogger().error(msg::kRefreshWearFailed.get(serverLanguage(getServer()), error.what()));
        }
    }

    void handleAvatar(endstone::Player &viewer, const std::vector<std::string> &args)
    {
        if (!viewer.hasPermission(kAvatarPermission)) {
            replyError(viewer, msg::kAvatarPermission);
            return;
        }
        const auto option = args.size() >= 2 ? std::string_view(args[1]) : std::string_view{};
        const bool explicit_ids = option == "original" || option == "named";
        const bool explicit_form = option == "head" || option == "full";
        const bool give = option == "give";
        const bool wants_rejoin = option == "rejoin";
        const bool clear = option == "clear";
        const std::size_t source_index = explicit_ids || explicit_form || give ? 2 : 1;
        const bool self = args.size() == source_index;
        const bool rejoin = wants_rejoin || ((explicit_form || give) && self);
        const auto ids = option == "original" ? AvatarSkinIds::Original : AvatarSkinIds::Preview;
        const auto form = option == "head" || give ? AvatarForm::Head : AvatarForm::Full;
        if (args.size() > source_index + 1 || ((wants_rejoin || clear) && args.size() != 2)) {
            sendUsage(viewer);
            return;
        }
        const auto it = viewers_.find(viewer.getUniqueId());
        if (it == viewers_.end() || it->second.ready_frame > frame_) {
            replyError(viewer, msg::kClientNotReady);
            return;
        }
        auto &state = it->second;
        if (clear) {
            clearAvatar(viewer, state);
            reply(viewer, msg::kAvatarCleared);
            return;
        }

        if (form == AvatarForm::Head && !state.head_mask && !give) {
            replyError(viewer, msg::kHeadMaskRequired);
            return;
        }
        if (give && self && state.avatar) {
            givePersonaHead(viewer, *state.avatar->appearance);
            return;
        }
        if ((explicit_ids || explicit_form) && self && state.avatar) {
            const auto previous = *state.avatar;
            showAvatar(viewer, state, previous.appearance, explicit_ids ? ids : previous.ids,
                       explicit_form ? form : previous.form, previous.anchor);
            return;
        }

        const auto *source = rejoin || self ? &viewer : getServer().getPlayer(args[source_index]);
        if (!source) {
            replyError(viewer, msg::kNoOnlinePlayer);
            return;
        }
        ensureAvatarListener();
        if (!avatar_capture_.arm(avatarPlayerId(viewer), avatarPlayerId(*source))) {
            replyError(viewer, msg::kAvatarBusy);
            return;
        }
        state.avatar_request.emplace(Clock::now() + (rejoin ? kAvatarRejoinWait : kAvatarWait), ids, form,
                                     rejoin, give);
        removeAvatar(viewer, state);
        if (rejoin) {
            reply(viewer, msg::kAvatarRejoin, kAvatarRejoinWait.count());
        }
        else {
            reply(viewer, msg::kAvatarWaiting, source->getName(), kAvatarWait.count());
        }
    }

    void ensureAvatarListener()
    {
        if (!avatar_listener_) {
            registerEvent(&EnderSkullPlugin::onAvatarPacket, *this, endstone::EventPriority::Monitor, true);
            avatar_listener_ = true;
        }
    }

    void onDisplayPacket(endstone::PacketSendEvent &event)
    {
        stand_display_.observe(event);
        frame_display_.observe(event);
    }

    void onAvatarPacket(endstone::PacketSendEvent &event)
    {
        const auto id = static_cast<protocol::PacketId>(event.getPacketId());
        if (event.getSubClientId() == 0 &&
            (id == protocol::PacketId::MobArmorEquipment || id == protocol::PacketId::AddPlayer ||
             id == protocol::PacketId::RemoveActor || id == protocol::PacketId::ChangeDimension)) {
            wear_audience_.observe(id, event.getAddress(), event.getPayload());
        }
        if (id == protocol::PacketId::PlayerList || id == protocol::PacketId::PlayerSkin) {
            observeAppearancePacket(id, event.getPayload(), classic_arms_, avatar_capture_);
        }
        else if (id == protocol::PacketId::ResourcePackStack && event.getSubClientId() == 0) {
            const auto address = event.getAddress();
            if (address.getHostname().empty() || address.getPort() == 0) {
                return;
            }
            const std::scoped_lock lock(pack_mutex_);
            const auto now = Clock::now();
            std::erase_if(head_mask_connections_, [&](const auto &entry) { return entry.second <= now; });
            head_mask_connections_.erase(address);
            if (head_mask_connections_.size() < 256 && protocol::requiresHeadMaskPack(event.getPayload())) {
                head_mask_connections_.emplace(address, now + kPackHandshakeLifetime);
            }
        }
    }

    bool takeHeadMask(const endstone::Player &player)
    {
        const std::scoped_lock lock(pack_mutex_);
        auto connection = head_mask_connections_.extract(player.getAddress());
        return !connection.empty() && connection.mapped() > Clock::now();
    }

    static void removeAvatar(const endstone::Player &viewer, Viewer &state)
    {
        if (!state.avatar) {
            return;
        }
        const auto old = *state.avatar;
        state.avatar.reset();
        for (const auto &packet : protocol::despawnAvatar(old.uuid, old.actor)) {
            send(viewer, packet);
        }
    }

    void clearAvatar(const endstone::Player &viewer, Viewer &state)
    {
        if (state.avatar_request) {
            avatar_capture_.cancel(avatarPlayerId(viewer));
            state.avatar_request.reset();
        }
        removeAvatar(viewer, state);
    }

    void refreshAvatar(endstone::Player &viewer, Viewer &state)
    {
        if (!state.avatar_request && !state.avatar) {
            return;
        }
        const auto now = Clock::now();
        if (state.avatar) {
            if (now >= state.avatar->expires) {
                removeAvatar(viewer, state);
            }
            else if (!state.avatar->revealed && frame_ >= state.avatar->reveal_frame) {
                send(viewer, protocol::reveal(state.avatar->actor));
                state.avatar->revealed = true;
            }
        }
        if (!state.avatar_request) {
            return;
        }
        if (now >= state.avatar_request->expires) {
            clearAvatar(viewer, state);
            replyError(viewer, msg::kAvatarTimeout);
            return;
        }
        if (state.avatar_request->rejoin) {
            return;  // Sample the next arrival, not the current connection.
        }
        auto appearance = avatar_capture_.take(avatarPlayerId(viewer));
        if (!appearance) {
            return;
        }

        const auto request = *state.avatar_request;
        state.avatar_request.reset();
        if (request.form == AvatarForm::Head && !state.head_mask && !request.give) {
            replyError(viewer, msg::kRejoinNoHeadMask);
            return;
        }
        if (request.give) {
            try {
                givePersonaHead(viewer, *appearance);
            }
            catch (const std::exception &error) {
                reportCreateError(viewer, error);
            }
            return;
        }
        showAvatar(viewer, state, std::move(appearance), request.ids, request.form, previewAnchor(viewer));
    }

    void showAvatar(endstone::Player &viewer, Viewer &state,
                    std::shared_ptr<const AvatarAppearance> appearance, AvatarSkinIds ids, AvatarForm form,
                    AvatarAnchor anchor)
    {
        const auto uuid = randomActorUuid();
        const auto actor = next_actor_++;
        const auto packets =
            protocol::spawnAvatar(uuid, actor, anchor.position, anchor.yaw, *appearance, ids, form);
        removeAvatar(viewer, state);
        // Persona pieces load asynchronously on the client. Avoid immediately showing its fallback skin.
        const auto delay = form == AvatarForm::Head && appearance->persona ? kAnimatedHeadRevealFrames : 1;
        state.avatar.emplace(uuid, actor, Clock::now() + kAvatarLifetime, appearance, anchor, ids, form,
                             frame_ + delay);
        for (const auto &packet : packets) {
            send(viewer, packet);
        }
        const auto language = serverLanguage(getServer());
        const auto detail = (form == AvatarForm::Head ? msg::kHeadOnly : msg::kFullBody).get(language);
        const auto skin_id =
            (ids == AvatarSkinIds::Original ? msg::kOriginalId : msg::kSeparateId).get(language);
        reply(viewer, msg::kAvatarShown, appearance->persona ? "Persona" : "Bedrock", detail, skin_id,
              kAvatarLifetime.count());
    }

    void requestBedrock(endstone::Player &player, const std::string &name)
    {
        if (!offline_bedrock_) {
            replyError(player, msg::kOfflineDisabled);
            return;
        }
        auto key = bedrockGamertag(name);
        if (!key) {
            replyError(player, msg::kInvalidGamertag);
            return;
        }
        const auto it = viewers_.find(player.getUniqueId());
        if (it == viewers_.end()) {
            replyError(player, msg::kClientNotReady);
            return;
        }
        if (it->second.bedrock_request) {
            reply(player, msg::kBedrockPending);
            return;
        }
        if (!bedrock_) {
            bedrock_.emplace();
        }
        if (!bedrock_->submit(*key)) {
            replyError(player, msg::kBedrockBusy);
            return;
        }
        it->second.bedrock_request = BedrockRequest{std::move(*key), name};
        reply(player, msg::kBedrockSearching);
    }

    void deliverBedrock()
    {
        if (!bedrock_) {
            return;
        }
        const auto completed = bedrock_->takeCompleted();
        if (completed.empty()) {
            return;
        }
        for (auto *player : getServer().getOnlinePlayers()) {
            const auto viewer = viewers_.find(player->getUniqueId());
            if (viewer == viewers_.end() || !viewer->second.bedrock_request) {
                continue;
            }
            auto &request = viewer->second.bedrock_request;
            const auto result = std::ranges::find(completed, request->key, &BedrockWorker::Completion::key);
            if (result == completed.end()) {
                continue;
            }
            auto name = std::move(request->display_name);
            request.reset();
            try {
                if (const auto *model = std::get_if<HeadModel>(&result->result)) {
                    if (const auto id = store_->saveModel(*model)) {
                        giveHeadItem(*player, *id, msg::kPlayerHead.get(serverLanguage(getServer()), name));
                    }
                    else {
                        replyError(*player, msg::kModelSaveFailed);
                    }
                }
                else {
                    replyError(*player, bedrockErrorText(std::get<BedrockError>(result->result)));
                }
            }
            catch (const std::exception &error) {
                reportCreateError(*player, error);
            }
        }
    }

    void requestJava(endstone::Player &player, JavaSource source, std::string_view value)
    {
        auto key = makeJavaKey(source, value);
        if (!key) {
            replyError(player, source == JavaSource::Player ? msg::kBadJavaName : msg::kBadTextureInput);
            return;
        }
        const auto it = viewers_.find(player.getUniqueId());
        if (it == viewers_.end()) {
            replyError(player, msg::kClientNotReady);
            return;
        }
        if (it->second.java_request) {
            reply(player, msg::kJavaPending);
            return;
        }
        if (!java_) {
            java_.emplace();
        }
        if (!java_->submit(*key)) {
            replyError(player, msg::kJavaBusy);
            return;
        }
        it->second.java_request = std::move(*key);
        reply(player, msg::kJavaSearching);
    }

    void deliverJava()
    {
        if (!java_) {
            return;
        }
        const auto completed = java_->takeCompleted();
        if (completed.empty()) {
            return;
        }
        for (auto *player : getServer().getOnlinePlayers()) {
            const auto it = viewers_.find(player->getUniqueId());
            if (it == viewers_.end() || !it->second.java_request) {
                continue;
            }
            const auto result = std::ranges::find(completed, *it->second.java_request, &JavaCompletion::key);
            if (result == completed.end()) {
                continue;
            }
            it->second.java_request.reset();
            try {
                if (const auto *skin = std::get_if<JavaSkin>(&result->result)) {
                    const auto language = serverLanguage(getServer());
                    const auto title = skin->player_name.empty()
                                           ? std::string(msg::kJavaTextureHead.get(language))
                                           : msg::kPlayerHead.get(language, skin->player_name);
                    giveHead(*player, skin->texture, title);
                }
                else {
                    replyError(*player, javaErrorText(std::get<JavaError>(result->result)));
                }
            }
            catch (const std::exception &error) {
                reportCreateError(*player, error);
            }
        }
    }

    void giveBedrockHead(endstone::Player &player, const endstone::Player &source)
    {
        const auto skin = source.getSkin();
        const auto &image = skin.getImage();
        const auto slim =
            classic_arms_.slim(avatarPlayerId(source), image.getData(), image.getWidth(), image.getHeight())
                .value_or(false);
        const auto texture =
            captureTexture(image.getData(), image.getWidth(), image.getHeight(), image.getDepth(), slim);
        if (texture) {
            giveHead(player, *texture, msg::kPlayerHead.get(serverLanguage(getServer()), source.getName()));
        }
        else {
            replyError(player, msg::kUnsupportedBedrockSkin);
        }
    }

    void giveHead(endstone::Player &player, const Texture &texture, std::string_view title)
    {
        store_->saveSkin(texture);
        giveHeadItem(player, texture.key, title);
    }

    void givePersonaHead(endstone::Player &player, const AvatarAppearance &appearance)
    {
        if (!appearance.persona) {
            replyError(player, msg::kNotPersona);
            return;
        }
        const auto key = store_->savePersona(appearance);
        if (!key) {
            replyError(player, msg::kPersonaSaveFailed);
            return;
        }
        giveHeadItem(player, *key, msg::kPersonaHead.get(serverLanguage(getServer())));
    }

    static void giveHeadItem(endstone::Player &player, const std::string &key, std::string_view title)
    {
        endstone::ItemStack item(kHeadItem);
        if (auto meta = item.getItemMeta()) {
            meta->setDisplayName(std::string(title));
            item.setItemMeta(meta.get());
        }
        auto tag = item.getNbt();
        tag.insert_or_assign(kSkinTag, endstone::StringTag(key));
        item.setNbt(tag);
        if (player.getInventory().addItem(std::move(item)).empty()) {
            reply(player, msg::kIssued, title);
        }
        else {
            replyError(player, msg::kInventoryFull);
        }
    }

    void onPlace(endstone::BlockPlaceEvent &event)
    {
        // Endstone exposes the proposed placement before Bedrock mutates the block.
        const auto &block = event.getBlockPlacedState();
        if (block.getType() != kHeadBlock) {
            return;
        }
        const auto pos = blockPosition(block);
        std::optional<Head> placement;
        if (auto skin = skullSkinKey(event.getPlayer().getInventory().getItemInMainHand());
            skin && store_->hasSkin(*skin)) {
            const auto &against = event.getBlockAgainst();
            const auto yaw = event.getPlayer().getLocation().getYaw();
            placement =
                Head{std::move(*skin), headFacing(yaw, pos.x - against.getX(), pos.z - against.getZ())};
        }
        pending_.insert_or_assign({dimensionKey(block.getDimension()), pos},
                                  PendingChange{true, std::move(placement)});
    }

    void onBreak(endstone::BlockBreakEvent &event)
    {
        const auto &block = event.getBlock();
        if (block.getType() == kHeadBlock) {
            pending_.insert_or_assign({dimensionKey(block.getDimension()), blockPosition(block)},
                                      PendingChange{false, std::nullopt});
        }
    }

    void commitPending()
    {
        const auto *level = getServer().getLevel();
        if (pending_.empty() || !level) {
            return;
        }
        std::map<std::string, endstone::Dimension *> dimensions;
        for (auto *dimension : level->getDimensions()) {
            dimensions.emplace(dimensionKey(*dimension), dimension);
        }
        for (auto it = pending_.begin(); it != pending_.end();) {
            const auto &[key, change] = *it;
            const auto &[dimension, pos] = key;
            if (const auto found = dimensions.find(dimension);
                found != dimensions.end() && chunks_.contains(dimension, chunkPosition(pos)) &&
                hasHead(*found->second, pos) == change.expect_head) {
                if (change.placement) {
                    store_->setHead(dimension, pos, *change.placement);
                }
                else {
                    store_->eraseHead(dimension, pos);
                }
                chunks_.invalidate(dimension, chunkPosition(pos));
            }
            it = pending_.erase(it);
        }
    }

    void onChunkLoad(endstone::ChunkLoadEvent &event)
    {
        const auto &chunk = event.getChunk();
        chunks_.load(dimensionKey(chunk.getDimension()), chunkPosition(chunk));
    }

    void onChunkUnload(endstone::ChunkUnloadEvent &event)
    {
        const auto &chunk = event.getChunk();
        const auto dimension = dimensionKey(chunk.getDimension());
        const auto pos = chunkPosition(chunk);
        chunks_.unload(dimension, pos);
        frame_display_.unload(dimension, pos);
    }

    void onJoin(endstone::PlayerJoinEvent &event)
    {
        const auto &player = event.getPlayer();
        auto &viewer = viewers_[player.getUniqueId()];
        viewer.ready_frame = frame_ + 1;
        viewer.java_request.reset();
        viewer.bedrock_request.reset();
        viewer.head_mask = takeHeadMask(player);
        wear_audience_.addPlayer(player);
        stand_display_.join(player);
        frame_display_.join(player);
        if (!avatar_rejoins_.empty()) {
            const auto id = avatarPlayerId(player);
            if (const auto it = avatar_rejoins_.find(id); it != avatar_rejoins_.end()) {
                viewer.avatar_request = it->second;
                avatar_rejoins_.erase(it);
            }
        }
    }

    void onQuit(endstone::PlayerQuitEvent &event)
    {
        const auto &player = event.getPlayer();
        stand_display_.forget(player);
        frame_display_.forget(player);
        classic_arms_.erase(avatarPlayerId(player));
        wear_audience_.forgetPlayer(player);
        if (const auto it = viewers_.find(player.getUniqueId()); it != viewers_.end()) {
            if (const auto &request = it->second.avatar_request) {
                const auto id = avatarPlayerId(player);
                if (request->rejoin && Clock::now() < request->expires && avatar_capture_.arm(id, id)) {
                    auto retry = *request;
                    retry.rejoin = false;
                    avatar_rejoins_.insert_or_assign(id, retry);
                }
                else {
                    avatar_capture_.cancel(id);
                }
            }
            viewers_.erase(it);
        }
    }

    void onDimension(endstone::PlayerDimensionChangeEvent &event)
    {
        resetViewer(event.getPlayer());
    }

    void onRespawn(endstone::PlayerRespawnEvent &event)
    {
        resetViewer(event.getPlayer());
    }

    void resetViewer(const endstone::Player &player)
    {
        wear_audience_.addPlayer(player);
        if (const auto it = viewers_.find(player.getUniqueId()); it != viewers_.end()) {
            it->second.helmet.reset();
            clearAvatar(player, it->second);
            clearView(player, it->second);
            clearWear(player, it->second);
            it->second.dimension.clear();
            it->second.ready_frame = frame_ + 2;
        }
    }

    void refresh()
    {
        ++frame_;
        try {
            if (!avatar_rejoins_.empty()) {
                const auto now = Clock::now();
                std::erase_if(avatar_rejoins_, [&](const auto &entry) {
                    if (entry.second.expires > now) {
                        return false;
                    }
                    avatar_capture_.cancel(entry.first);
                    return true;
                });
            }
            deliverJava();
            deliverBedrock();
            commitPending();
            FrameSkins skins;
            for (auto *player : getServer().getOnlinePlayers()) {
                const auto it = viewers_.find(player->getUniqueId());
                if (it == viewers_.end() || it->second.ready_frame > frame_) {
                    continue;
                }
                const auto version = player->getGameVersion();
                if (protocol::supports(version)) {
                    refreshAvatar(*player, it->second);
                    refreshViewer(*player, it->second, version, skins);
                }
            }
        }
        catch (const std::exception &error) {
            getLogger().error(msg::kRefreshFailed.get(serverLanguage(getServer()), error.what()));
        }
    }

    void refreshViewer(const endstone::Player &player, Viewer &state, std::string_view version,
                       FrameSkins &skins)
    {
        auto &dimension = player.getDimension();
        auto dimension_id = dimensionKey(dimension);
        if (state.dimension != dimension_id) {
            clearView(player, state);
            state.dimension = std::move(dimension_id);
        }
        const auto location = player.getLocation();
        const Point center{location.getX() - 0.5F, location.getY(), location.getZ() - 0.5F};
        const auto nearby = chunks_.nearby(
            state.dimension, center, kRadius, kMaxVisible,
            [&](ChunkPos chunk) { return store_->loadChunk(state.dimension, chunk); },
            [&](BlockPos pos, const Head &) { return hasHead(dimension, pos); });

        bool large_spawned = false;  // Stagger visual snapshots when a viewer enters range.
        state.view.refresh(
            nearby, next_actor_, frame_,
            [&](ActorId actor, BlockPos pos, const Head &head) -> std::optional<HeadActor> {
                const bool persona = isPersonaKey(head.skin_key);
                const bool model = isModelKey(head.skin_key);
                if (large_spawned && (persona || model || isClassicSkinKey(head.skin_key))) {
                    return std::nullopt;
                }
                const auto [it, inserted] = skins.try_emplace(head.skin_key);
                auto &skin = it->second;
                if (inserted) {
                    if (model) {
                        skin.model = store_->loadModel(head.skin_key);
                    }
                    else if (!persona) {
                        skin.animated = loadAnimatedSkin(*store_, head.skin_key);
                        if (!skin.animated) {
                            skin.stored = store_->loadSkin(head.skin_key);
                        }
                    }
                }
                if (model) {
                    if (!skin.model) {
                        return std::nullopt;
                    }
                    const auto uuid = randomActorUuid();
                    for (const auto &packet :
                         protocol::spawnModel(uuid, actor, modelPosition(pos, head.facing), head.facing.yaw,
                                              head.skin_key, *skin.model, version)) {
                        send(player, packet);
                    }
                    large_spawned = true;
                    return HeadActor{actor, frame_ + 2, uuid};
                }
                if (persona || skin.animated) {
                    const bool animated = !persona || !state.head_mask;
                    if (persona && animated && !skin.animated_loaded) {
                        skin.animated = skin.stored ? prepareAnimatedPersona(head.skin_key, *skin.stored)
                                                    : store_->loadAnimatedPersona(head.skin_key);
                        skin.animated_loaded = true;
                    }
                    else if (persona && !animated && !skin.stored_loaded) {
                        skin.stored = store_->loadPersona(head.skin_key);
                        skin.stored_loaded = true;
                    }
                    const auto &visual = animated ? skin.animated : skin.stored;
                    if (!visual) {
                        return std::nullopt;
                    }
                    const auto mode =
                        animated ? protocol::PersonaPlacement::Animated : protocol::PersonaPlacement::Masked;
                    const auto uuid = randomActorUuid();
                    for (const auto &packet :
                         protocol::spawnPlacedPersona(uuid, actor, pos, head.facing, *visual, mode)) {
                        send(player, packet);
                    }
                    large_spawned = true;
                    const auto reveal = frame_ + kAnimatedHeadRevealFrames;
                    return HeadActor{actor, reveal, uuid, animated ? reveal + 2 : 0};
                }
                if (!skin.stored || textureWidth(skin.stored->size()) == 0) {
                    return std::nullopt;
                }
                const auto uuid = randomActorUuid();
                for (const auto &packet :
                     protocol::spawn(uuid, actor, modelPosition(pos, head.facing), head.facing.yaw,
                                     head.skin_key, *skin.stored, version)) {
                    send(player, packet);
                }
                return HeadActor{actor, frame_ + 1, {}};
            },
            [&](ActorId actor) { send(player, protocol::reveal(actor)); },
            [&](const HeadActor &actor) { removeHeadActor(player, actor); },
            [&](ActorId actor) {
                for (const auto &packet : protocol::animatePersonaHead(actor)) {
                    send(player, packet);
                }
            });
    }

    std::optional<Store> store_;
    std::optional<JavaWorker> java_;
    std::optional<BedrockWorker> bedrock_;
    bool offline_bedrock_ = false;
    std::shared_ptr<endstone::Task> refresh_task_, wear_task_;
    WearAudience wear_audience_;
    StandDisplay stand_display_;
    FrameDisplay frame_display_;
    std::uint64_t wear_tick_ = 0, wear_revision_ = 0;
    bool had_worn_ = false;
    std::map<PlacementKey, PendingChange> pending_;
    ChunkCache chunks_;
    AvatarCapture avatar_capture_;
    ClassicArmHints classic_arms_;
    std::map<ActorUuid, AvatarRequest> avatar_rejoins_;
    std::mutex pack_mutex_;
    std::unordered_map<endstone::SocketAddress, Clock::time_point> head_mask_connections_;
    bool avatar_listener_ = false;
    std::unordered_map<endstone::UUID, Viewer> viewers_;
    std::uint64_t frame_ = 0;
    ActorId next_actor_ = kFirstActor;
};

}  // namespace enderskull

ENDSTONE_PLUGIN("enderskull", "0.9.0", enderskull::EnderSkullPlugin)
{
    description = "EnderSkull: Bedrock / Java / Persona";
    command("sk")
        .description("Get player heads and preview Persona appearances")
        // Bedrock 2225 resolves overlapping optional overloads too early. Dispatch a single grammar here.
        .usages("/sk [mode_or_player: str] [value: str] [player: str]")
        .aliases("enderskull")
        .permissions("enderskull.use");
    permission("enderskull.use")
        .description("Use EnderSkull commands")
        .default_(endstone::PermissionDefault::Operator);
    permission(enderskull::kAvatarPermission)
        .description("Preview Persona appearances and get Persona heads")
        .default_(endstone::PermissionDefault::Operator);
}
