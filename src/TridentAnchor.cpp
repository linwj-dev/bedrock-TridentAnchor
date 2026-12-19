#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <new>
#include <optional>
#include <string_view>
#include <vector>

#include "ll/api/Versions.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "ll/api/io/Logger.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/mod/RegisterHelper.h"
#include "mc/dataloadhelper/DataLoadHelper.h"
#include "mc/deps/ecs/WeakEntityRef.h"
#include "mc/deps/game_refs/OwnerPtr.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/DoubleTag.h"
#include "mc/deps/nbt/FloatTag.h"
#include "mc/deps/nbt/ListTag.h"
#include "mc/deps/vanilla_components/block_source_visitor/CollisionShape.h"
#include "mc/world/actor/ActorFactory.h"
#include "mc/world/actor/ActorType.h"
#include "mc/world/actor/projectile/ThrownTrident.h"
#include "mc/world/item/enchanting/Enchant.h"
#include "mc/world/item/enchanting/EnchantUtils.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

namespace trident_anchor {
namespace {

constexpr std::size_t maxPending = 256;
constexpr int maxWaitTicks = 40;
constexpr int maxReadyTicks = 12;
constexpr int maxRestorations = 2;
constexpr float epsilon = 0.002f;
constexpr float maxSupportGap = 0.1875f;
constexpr float maxSupportOverlap = 0.125f;
constexpr float surfaceClearance = 0.005f;
constexpr float maxSavedSpeed = 0.025f;
constexpr float maxSideDrift = 0.20f;
constexpr float maxSideSpeed = 0.12f;
constexpr float minDrop = 0.03f;
constexpr float maxDrop = 2.0f;

struct SupportBlock {
    BlockPos position;
    uint64 state;

    bool operator==(SupportBlock const&) const = default;
};

struct PendingLoad {
    WeakEntityRef entity;
    Vec3 savedPosition;
    Vec2 savedRotation;
    DimensionType dimension;
    int age = 0;
    int readyTicks = 0;
    int restorations = 0;
    std::optional<SupportBlock> support;
};

std::atomic_bool enabled{false};
std::mutex pendingMutex;
std::vector<PendingLoad> pending;

bool isFinite(Vec3 const& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool isWorldPosition(Vec3 const& pos) {
    return isFinite(pos) && std::abs(pos.x) <= 30'000'000.0f && std::abs(pos.z) <= 30'000'000.0f
        && std::abs(pos.y) <= 4096.0f;
}

bool isNearlyStationary(Vec3 const& motion) {
    return motion.x * motion.x + motion.y * motion.y + motion.z * motion.z <= maxSavedSpeed * maxSavedSpeed;
}

std::optional<float> readFloat(UniqueTagPtr const& value) {
    if (value.getId() == Tag::Float) {
        auto const number = static_cast<FloatTag const&>(*value).data;
        if (std::isfinite(number)) {
            return number;
        }
    } else if (value.getId() == Tag::Double) {
        auto const number = static_cast<DoubleTag const&>(*value).data;
        if (std::isfinite(number) && std::abs(number) <= 30'000'000.0) {
            return static_cast<float>(number);
        }
    }
    return std::nullopt;
}

std::optional<Vec3> readVector(CompoundTag const& tag, std::string_view key) {
    auto const* value = tag.get(key);
    if (!value || value->getId() != Tag::List) {
        return std::nullopt;
    }

    auto const& list = static_cast<ListTag const&>(*value);
    if (list.size() != 3) {
        return std::nullopt;
    }

    auto const x = readFloat(list[0]);
    auto const y = readFloat(list[1]);
    auto const z = readFloat(list[2]);
    if (!x || !y || !z) {
        return std::nullopt;
    }
    return Vec3{*x, *y, *z};
}

std::optional<Vec3> readSavedPosition(CompoundTag const& tag, ChunkPos const& chunkPosition) {
    auto const position = readVector(tag, "Pos");
    if (!position || !isWorldPosition(*position) || ChunkPos{*position} != chunkPosition) {
        return std::nullopt;
    }
    if (tag.get("Motion")) {
        auto const motion = readVector(tag, "Motion");
        if (!motion || !isNearlyStationary(*motion)) {
            return std::nullopt;
        }
    }
    return position;
}

LL_TYPE_INSTANCE_HOOK(
    LoadChunkActor,
    ll::memory::HookPriority::Normal,
    ActorFactory,
    &ActorFactory::loadActor,
    OwnerPtr<EntityContext>,
    CompoundTag* tag,
    DataLoadHelper& helper,
    DimensionHeightRange const& heightRange,
    LevelChunk const* chunk
) {
    auto const position = enabled.load() && tag && chunk && helper.getType() == DataLoadHelperType::Default
        ? readSavedPosition(*tag, *chunk->mPosition)
        : std::nullopt;
    bool const hasSavedMotion = position && tag->get("Motion");

    auto result = origin(tag, helper, heightRange, chunk);
    if (!position) {
        return result;
    }

    auto actor = result.tryUnwrap<Actor>();
    if (!actor || !actor->isType(ActorType::Trident)
        || (!hasSavedMotion && !isNearlyStationary(actor->getVelocity()))) {
        return result;
    }

    Vec2 const rotation = actor->getRotation();
    if (!std::isfinite(rotation.x) || !std::isfinite(rotation.y)) {
        return result;
    }

    try {
        std::lock_guard lock(pendingMutex);
        if (enabled.load() && pending.size() < maxPending) {
            pending.push_back({result->getWeakRef(), *position, rotation, chunk->mDimension.getDimensionId()});
        }
    } catch (std::bad_alloc const&) {
        return result;
    }
    return result;
}

bool chunksReady(BlockSource const& source, AABB const& box) {
    if (!isWorldPosition(box.min) || !isWorldPosition(box.max) || box.min.y < source.getMinHeight()
        || box.max.y >= source.getMaxHeight()) {
        return false;
    }

    ChunkPos const first{box.min};
    ChunkPos const last{box.max};
    for (int chunkX = first.x; chunkX <= last.x; ++chunkX) {
        for (int chunkZ = first.z; chunkZ <= last.z; ++chunkZ) {
            auto const* chunk = source.getChunk(chunkX, chunkZ);
            if (!chunk || chunk->mLoadState->load() != ChunkState::Loaded) {
                return false;
            }
        }
    }
    return true;
}

bool overlapsHorizontally(AABB const& first, AABB const& second) {
    return first.min.x < second.max.x - epsilon && first.max.x > second.min.x + epsilon
        && first.min.z < second.max.z - epsilon && first.max.z > second.min.z + epsilon;
}

bool overlaps(AABB const& first, AABB const& second) {
    return overlapsHorizontally(first, second)
        && first.min.y < second.max.y - epsilon && first.max.y > second.min.y + epsilon;
}

bool isTrapdoorSurface(Block const& block, AABB const& shape, AABB const& target, Vec3 const& saved) {
    float const gap = target.min.y - shape.max.y;
    return block.hasProperty(BlockProperty::Trapdoor) && shape.max.y - shape.min.y > epsilon
        && shape.max.y - shape.min.y <= 0.25f && shape.max.x - shape.min.x >= 0.90f
        && shape.max.z - shape.min.z >= 0.90f && gap >= -maxSupportOverlap && gap <= maxSupportGap
        && saved.y >= shape.max.y - epsilon
        && saved.x > shape.min.x + epsilon && saved.x < shape.max.x - epsilon
        && saved.z > shape.min.z + epsilon && saved.z < shape.max.z - epsilon
        && overlapsHorizontally(target, shape);
}

bool checkLoad(
    Level& level,
    PendingLoad& load,
    std::vector<BlockSourceVisitor::CollisionShape>& shapes,
    ll::io::Logger& logger
) {
    auto actor = load.entity.tryUnwrap<Actor>();
    if (!actor) {
        return false;
    }
    if (!actor->isInWorld()) {
        return true;
    }
    if (&actor->getLevel() != &level || actor->getDimensionId() != load.dimension
        || !actor->isType(ActorType::Trident)) {
        return false;
    }

    Vec3 const current = actor->getPosition();
    if (!isWorldPosition(current)) {
        return false;
    }

    Vec3 const shift = load.savedPosition - current;
    Vec3 const speed = actor->getVelocity();
    if (std::abs(shift.x) > maxSideDrift || std::abs(shift.z) > maxSideDrift || shift.y < -epsilon
        || shift.y > maxDrop || !isFinite(speed) || std::abs(speed.x) > maxSideSpeed
        || std::abs(speed.z) > maxSideSpeed || speed.y > maxSavedSpeed) {
        return false;
    }

    AABB const body = actor->getAABB();
    Vec3 const size = body.max - body.min;
    if (!isFinite(size) || size.x <= 0 || size.y <= 0 || size.z <= 0
        || size.x > 1.0f || size.y > 1.0f || size.z > 1.0f
        || std::abs(current.x - body.min.x) > 1.0f || std::abs(current.y - body.min.y) > 1.0f
        || std::abs(current.z - body.min.z) > 1.0f) {
        return false;
    }

    AABB const target{body.min + shift, body.max + shift};
    AABB query{target};
    query.min.y -= maxSupportGap + surfaceClearance;
    query.max.y += maxSupportOverlap + surfaceClearance;
    query.merge(body);

    auto const& source = actor->getDimension().getBlockSourceFromMainChunkSource();
    if (!chunksReady(source, query)) {
        return load.readyTicks == 0;
    }

    if (EnchantUtils::hasEnchant(Enchant::Type::Loyalty, *static_cast<ThrownTrident&>(*actor).mTrident)) {
        return false;
    }

    BlockSourceVisitor::CollisionShape const* support = nullptr;
    shapes.clear();
    source.fetchCollisionShapesAndBlocks(shapes, query, false, nullptr, nullptr);
    for (auto const& entry : shapes) {
        auto const& shape = *entry.mAABB;
        auto const* block = entry.mMaybeBlock;
        if (entry.mIsUnloadedChunk || (block && block->getBlockType().isMovingBlock())) {
            return false;
        }
        if (block && isTrapdoorSurface(*block, shape, target, load.savedPosition)) {
            if (support) {
                return false;
            }
            support = &entry;
        } else if (overlaps(target, shape)) {
            return false;
        }
    }
    if (!support) {
        return false;
    }

    auto const* supportBlock = support->mMaybeBlock;
    SupportBlock const observed{*support->mBlockPos, supportBlock->mSerializationIdHash};
    if (load.support && *load.support != observed) {
        return false;
    }
    load.support = observed;

    auto const& surface = *support->mAABB;
    float const lift = std::max(0.0f, surface.max.y + surfaceClearance - target.min.y);
    Vec3 const rise{0.0f, lift, 0.0f};
    Vec3 const destination = load.savedPosition + rise;
    AABB const destinationBody{target.min + rise, target.max + rise};
    if (std::ranges::any_of(shapes, [&](auto const& entry) { return overlaps(destinationBody, *entry.mAABB); })) {
        return false;
    }

    ++load.readyTicks;
    bool const sankThroughSurface = shift.y >= minDrop && body.min.y < surface.max.y - epsilon
        && overlapsHorizontally(body, surface);
    if (load.readyTicks == 1 || !sankThroughSurface) {
        return load.readyTicks < maxReadyTicks;
    }

    if (!enabled.load()) {
        return false;
    }
    actor->teleport(destination, load.dimension, load.savedRotation);
    auto restored = load.entity.tryUnwrap<Actor>();
    if (!restored || !restored->isInWorld() || restored->getDimensionId() != load.dimension
        || restored->distanceToSqr(destination) > epsilon * epsilon) {
        return false;
    }
    auto const restoredSpeed = restored->getVelocity();
    if (isFinite(restoredSpeed) && restoredSpeed.y < 0.0f) {
        restored->lerpMotion(Vec3{restoredSpeed.x, 0.0f, restoredSpeed.z});
    }

    load.savedPosition = destination;
    ++load.restorations;
    logger.debug("Restored trident at ({}, {}, {}), drop {}, attempt {}.",
                 destination.x, destination.y, destination.z, shift.y, load.restorations);
    return load.restorations < maxRestorations && load.readyTicks < maxReadyTicks;
}

void onServerTick(ll::event::ServerLevelTickEvent& event, ll::io::Logger& logger) {
    if (!enabled.load()) {
        return;
    }

    std::vector<PendingLoad> batch;
    {
        std::lock_guard lock(pendingMutex);
        batch.swap(pending);
    }
    if (batch.empty()) {
        return;
    }

    try {
        std::vector<BlockSourceVisitor::CollisionShape> shapes;
        std::erase_if(batch, [&](PendingLoad& load) {
            return ++load.age > maxWaitTicks || !checkLoad(event.level(), load, shapes, logger);
        });

        std::lock_guard lock(pendingMutex);
        if (enabled.load()) {
            auto const count = std::min(batch.size(), maxPending - pending.size());
            pending.insert(pending.end(), batch.begin(), batch.begin() + static_cast<std::ptrdiff_t>(count));
        }
    } catch (std::bad_alloc const&) {
        return;
    }
}

class TridentAnchor {
public:
    TridentAnchor() : mSelf(*ll::mod::NativeMod::current()) {}

    bool load() {
        auto const runtimeVersion = ll::getLoaderVersion();
        if (runtimeVersion != ll::data::Version{TRIDENT_ANCHOR_LEVILAMINA_VERSION}) {
            mSelf.getLogger().error(
                "This build requires LeviLamina {} (found {}).",
                TRIDENT_ANCHOR_LEVILAMINA_VERSION,
                runtimeVersion.to_string()
            );
            return false;
        }
        return true;
    }

    bool enable() {
        auto& bus = ll::event::EventBus::getInstance();
        mListener = bus.emplaceListener<ll::event::ServerLevelTickEvent>(
            [this](ll::event::ServerLevelTickEvent& event) { onServerTick(event, mSelf.getLogger()); }
        );
        if (!mListener) {
            mSelf.getLogger().error("Could not register the server tick listener.");
            return false;
        }
        if (LoadChunkActor::hook() != 0) {
            bus.removeListener(mListener);
            mListener.reset();
            mSelf.getLogger().error("Could not hook the chunk actor loader.");
            return false;
        }

        enabled.store(true);
        return true;
    }

    bool disable() {
        enabled.store(false);
        if (!LoadChunkActor::unhook()) {
            enabled.store(true);
            mSelf.getLogger().error("Could not detach the chunk actor loader hook.");
            return false;
        }
        ll::event::EventBus::getInstance().removeListener(mListener);
        mListener.reset();
        std::lock_guard lock(pendingMutex);
        pending.clear();
        return true;
    }

private:
    ll::mod::NativeMod& mSelf;
    ll::event::ListenerPtr mListener;
};

TridentAnchor& getMod() {
    static TridentAnchor mod;
    return mod;
}

}
}

LL_REGISTER_MOD(trident_anchor::TridentAnchor, trident_anchor::getMod());
