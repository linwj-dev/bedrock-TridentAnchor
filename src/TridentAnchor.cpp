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
#include "ll/api/memory/Hook.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/mod/RegisterHelper.h"
#include "mc/dataloadhelper/DataLoadHelper.h"
#include "mc/deps/ecs/WeakEntityRef.h"
#include "mc/deps/game_refs/OwnerPtr.h"
#include "mc/deps/nbt/CompoundTag.h"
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
constexpr int maxWaitTicks = 6;
constexpr float epsilon = 0.002f;
constexpr float maxSupportGap = 0.10f;
constexpr float maxSavedSpeed = 0.025f;
constexpr float maxSideDrift = 0.20f;
constexpr float maxSideSpeed = 0.12f;
constexpr float minDrop = 0.03f;
constexpr float maxDrop = 2.0f;

struct PendingLoad {
    WeakEntityRef entity;
    Vec3 savedPosition;
    DimensionType dimension;
    int ticksRemaining = maxWaitTicks;
    bool sawReadyChunk = false;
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

std::optional<Vec3> readVector(CompoundTag const& tag, std::string_view key) {
    auto const* value = tag.get(key);
    if (!value || value->getId() != Tag::List) {
        return std::nullopt;
    }

    auto const& list = static_cast<ListTag const&>(*value);
    if (list.size() != 3 || list[0].getId() != Tag::Float || list[1].getId() != Tag::Float
        || list[2].getId() != Tag::Float) {
        return std::nullopt;
    }

    return Vec3{
        static_cast<FloatTag const&>(*list[0]).data,
        static_cast<FloatTag const&>(*list[1]).data,
        static_cast<FloatTag const&>(*list[2]).data,
    };
}

std::optional<Vec3> readSavedPosition(CompoundTag const& tag, ChunkPos const& chunkPosition) {
    auto const position = readVector(tag, "Pos");
    auto const motion = readVector(tag, "Motion");
    if (!position || !isWorldPosition(*position) || ChunkPos{*position} != chunkPosition || !motion
        || !isFinite(*motion)) {
        return std::nullopt;
    }

    if (motion->x * motion->x + motion->y * motion->y + motion->z * motion->z > maxSavedSpeed * maxSavedSpeed) {
        return std::nullopt;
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

    auto result = origin(tag, helper, heightRange, chunk);
    if (!position) {
        return result;
    }

    auto actor = result.tryUnwrap<Actor>();
    if (!actor || !actor->isType(ActorType::Trident)) {
        return result;
    }

    try {
        std::lock_guard lock(pendingMutex);
        if (enabled.load() && pending.size() < maxPending) {
            pending.push_back({result->getWeakRef(), *position, chunk->mDimension.getDimensionId()});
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

bool overlaps(AABB const& first, AABB const& second) {
    return first.min.x < second.max.x - epsilon && first.max.x > second.min.x + epsilon
        && first.min.y < second.max.y - epsilon && first.max.y > second.min.y + epsilon
        && first.min.z < second.max.z - epsilon && first.max.z > second.min.z + epsilon;
}

bool containsInterior(AABB const& box, Vec3 const& position) {
    return position.x > box.min.x + epsilon && position.x < box.max.x - epsilon
        && position.y > box.min.y + epsilon && position.y < box.max.y - epsilon
        && position.z > box.min.z + epsilon && position.z < box.max.z - epsilon;
}

bool isTrapdoorSurface(Block const& block, AABB const& shape, AABB const& target, Vec3 const& saved) {
    float const gap = target.min.y - shape.max.y;
    return block.hasProperty(BlockProperty::Trapdoor) && shape.max.y - shape.min.y > epsilon
        && shape.max.y - shape.min.y <= 0.25f && shape.max.x - shape.min.x >= 0.90f
        && shape.max.z - shape.min.z >= 0.90f && gap >= -epsilon && gap <= maxSupportGap
        && saved.x > shape.min.x + epsilon && saved.x < shape.max.x - epsilon
        && saved.z > shape.min.z + epsilon && saved.z < shape.max.z - epsilon;
}

bool checkLoad(Level& level, PendingLoad& load, std::vector<BlockSourceVisitor::CollisionShape>& shapes) {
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
        || size.x > 1.0f || size.y > 1.0f || size.z > 1.0f || !body.contains(current)) {
        return false;
    }

    AABB const target{body.min + shift, body.max + shift};
    AABB query{target};
    query.min.y -= maxSupportGap + epsilon;
    query.merge(body);

    auto const& source = actor->getDimension().getBlockSourceFromMainChunkSource();
    if (!chunksReady(source, query)) {
        load.sawReadyChunk = false;
        return true;
    }
    if (!load.sawReadyChunk) {
        load.sawReadyChunk = true;
        return true;
    }
    if (std::abs(shift.x) <= epsilon && std::abs(shift.y) <= epsilon && std::abs(shift.z) <= epsilon) {
        return false;
    }

    if (EnchantUtils::hasEnchant(Enchant::Type::Loyalty, *static_cast<ThrownTrident&>(*actor).mTrident)) {
        return false;
    }

    bool hasTrapdoor = false;
    bool crossedTrapdoor = false;
    bool embedded = false;
    shapes.clear();
    source.fetchCollisionShapesAndBlocks(shapes, query, false, nullptr, nullptr);
    for (auto const& entry : shapes) {
        auto const& shape = *entry.mAABB;
        auto const* block = entry.mMaybeBlock;
        if (entry.mIsUnloadedChunk || overlaps(target, shape) || (block && block->getBlockType().isMovingBlock())) {
            return false;
        }
        embedded |= block && containsInterior(shape, current);
        if (block && isTrapdoorSurface(*block, shape, target, load.savedPosition)) {
            hasTrapdoor = true;
            bool const below = body.max.y <= shape.min.y + epsilon;
            crossedTrapdoor |= shift.y >= minDrop && (below || overlaps(body, shape));
        }
    }

    if (hasTrapdoor && (crossedTrapdoor || embedded) && enabled.load()) {
        actor->teleport(load.savedPosition, load.dimension);
        auto restored = load.entity.tryUnwrap<Actor>();
        if (restored && restored->isInWorld() && restored->getDimensionId() == load.dimension
            && speed.y < 0.0f && restored->distanceToSqr(load.savedPosition) <= epsilon * epsilon) {
            restored->lerpMotion(Vec3{speed.x, 0.0f, speed.z});
        }
    }
    return false;
}

void onServerTick(ll::event::ServerLevelTickEvent& event) {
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
            --load.ticksRemaining;
            return !checkLoad(event.level(), load, shapes) || load.ticksRemaining == 0;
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
        if (ll::getLoaderVersion() != ll::data::Version{"26.60.8"}) {
            mSelf.getLogger().error("TridentAnchor requires LeviLamina 26.60.8.");
            return false;
        }
        return true;
    }

    bool enable() {
        auto& bus = ll::event::EventBus::getInstance();
        mListener = bus.emplaceListener<ll::event::ServerLevelTickEvent>(onServerTick);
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
