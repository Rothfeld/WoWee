#include "game/entity_controller.hpp"
#include "game/social_handler.hpp"
#include "game/corpse_fields.hpp"
#include "game/spline_flight.hpp"
#include "game/spline_packet.hpp"
#include "core/env_flag.hpp"
#include "game/game_handler.hpp"
#include "game/game_object_interaction.hpp"
#include "game/protocol_constants.hpp"
#include "game/game_utils.hpp"
#include "game/packet_parsers.hpp"
#include "game/entity.hpp"
#include "game/update_field_table.hpp"
#include "game/update_field_helpers.hpp"
#include "game/opcode_table.hpp"
#include "game/chat_handler.hpp"
#include "game/transport_manager.hpp"
#include "game/movement_handler.hpp"
#include "core/logger.hpp"
#include "core/coordinates.hpp"
#include "network/world_socket.hpp"
#include "rendering/animation_controller.hpp"
#include <algorithm>
#include <bit>
#include <set>
#include <cstring>
#include <stdexcept>
#include <zlib.h>

namespace wowee {
namespace game {

namespace {

uint16_t gameObjectStateField() {
    const bool tbc = isActiveExpansion("tbc");
    const uint16_t field = fieldIndex(tbc ? UF::GAMEOBJECT_STATE : UF::GAMEOBJECT_BYTES_1);
    if (tbc && field == 0xFFFF) {
        LOG_ERROR("TBC update-field table lacks GAMEOBJECT_STATE; sync packaged update_fields.json");
        throw std::runtime_error("Missing TBC GAMEOBJECT_STATE mapping");
    }
    return field;
}

// The per-power events, indexed by power type (UNIT_FIELD_POWER1 + type).
// FrameXML registers only the one its bar shows, so a rogue's frame is not
// woken by every mana tick in the party.
constexpr const char* kPowerEvents[7] = {
    "UNIT_MANA", "UNIT_RAGE", "UNIT_FOCUS", "UNIT_ENERGY",
    "UNIT_HAPPINESS", "UNIT_RUNIC_POWER", "UNIT_RUNIC_POWER"
};
// The maximum a bar is scaled against, which FrameXML redraws on.
constexpr const char* kMaxPowerEvents[7] = {
    "UNIT_MAXMANA", "UNIT_MAXRAGE", "UNIT_MAXFOCUS", "UNIT_MAXENERGY",
    "UNIT_MAXHAPPINESS", "UNIT_MAXRUNIC_POWER", "UNIT_MAXRUNIC_POWER"
};

std::vector<std::string> unitEventTokens(const GameHandler& owner, uint64_t guid) {
    std::vector<std::string> tokens;
    const auto primary = owner.guidToUnitId(guid);
    if (!primary.empty()) tokens.push_back(primary);
    for (auto& token : groupUnitTokens(owner.getPartyData(), owner.getPlayerGuid(), guid))
        tokens.push_back(std::move(token));
    return tokens;
}

void restoreMovementSpline(const UpdateBlock& block, Entity& entity, const EntityManager& entities) {
    if (entity.getType() != ObjectType::UNIT || block.splinePath.size() < 2 ||
        block.splineDurationMs == 0 || (block.splineFlags & 1u) != 0) return;
    std::vector<std::array<float, 3>> path;
    path.reserve(block.splinePath.size());
    for (const auto& point : block.splinePath) {
        const auto p = core::coords::serverToCanonical({point[0], point[1], point[2]});
        path.push_back({p.x, p.y, p.z});
    }
    float initialOrientation = entity.getOrientation();
    {
        const float dx = path[1][0] - path[0][0];
        const float dy = path[1][1] - path[0][1];
        if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) {
            initialOrientation = std::atan2(-dy, dx);
        }
    }
    std::optional<float> finalOrientation;
    uint64_t facingTargetGuid = 0;
    if (block.splineHasFinalAngle) {
        finalOrientation = core::coords::serverToCanonicalYaw(block.splineFinalAngle);
    } else if (block.splineHasFinalPoint) {
        const auto spot = core::coords::serverToCanonical({
            block.splineFinalPoint[0], block.splineFinalPoint[1], block.splineFinalPoint[2]});
        const float dx = spot.x - path.back()[0];
        const float dy = spot.y - path.back()[1];
        if (dx * dx + dy * dy > 0.0001f) {
            finalOrientation = std::atan2(-dy, dx);
        }
    } else if (block.splineHasFinalTarget && block.splineFinalTarget != 0) {
        facingTargetGuid = block.splineFinalTarget;
        if (auto target = entities.getEntity(facingTargetGuid)) {
            const float startDx = target->getX() - path.front()[0];
            const float startDy = target->getY() - path.front()[1];
            if (std::abs(startDx) > 0.01f || std::abs(startDy) > 0.01f) {
                initialOrientation = std::atan2(-startDy, startDx);
            }
            const float dx = target->getX() - path.back()[0];
            const float dy = target->getY() - path.back()[1];
            if (dx * dx + dy * dy > 0.0001f) {
                finalOrientation = std::atan2(-dy, dx);
            }
        }
    }
    const bool wotlkFlags = isActiveExpansion("wotlk");
    const uint32_t cyclicBit = wotlkFlags ? SplineFlagWotlk::CYCLIC : SplineFlag::CYCLIC;
    const uint32_t enterCycleBit = wotlkFlags ? SplineFlagWotlk::ENTER_CYCLE : SplineFlag::ENTER_CYCLE;
    const bool cyclic = (block.splineFlags & cyclicBit) != 0;
    const bool enterCycle = cyclic && (block.splineFlags & enterCycleBit) != 0;
    const bool smooth = (wotlkFlags
        ? (block.splineFlags & SplineFlagWotlk::CATMULLROM) != 0
        : (block.splineFlags & SplineFlag::FLYING_TBC) != 0) &&
        (cyclic || path.size() >= 3);
    entity.startServerSpline(path, initialOrientation, block.splineDurationMs / 1000.0f,
                             smooth, facingTargetGuid == 0, block.splineFlags,
                             facingTargetGuid, finalOrientation, cyclic, enterCycle);
    entity.updateMovement(std::min(block.splineElapsedMs, block.splineDurationMs) / 1000.0f);
    LOG_DEBUG("Restored movement spline: guid=0x", std::hex, block.guid, std::dec,
              " elapsed=", block.splineElapsedMs, " duration=", block.splineDurationMs,
              " nodes=", path.size(), " position=(", entity.getX(), ",", entity.getY(), ",", entity.getZ(), ")");
}

// The block's movement flags, flying while it follows a TBC Flying spline
// (spline_flight.hpp).
uint32_t unitCreateMoveFlags(const UpdateBlock& block) {
    if (!isActiveExpansion("tbc")) return block.moveFlags;
    return createBlockUnitMoveFlags(block.moveFlags, block.splineFlags,
                                    static_cast<uint32_t>(block.splinePath.size()),
                                    block.splineDurationMs,
                                    static_cast<uint32_t>(MovementFlags::FLYING));
}

int updateObjectBlocksBudgetPerUpdate(WorldState state) {
    static const int inWorldBudget =
        core::envIntClamped("WOWEE_NET_MAX_UPDATE_OBJECT_BLOCKS", 24, 1, 2048);
    static const int loginBudget =
        core::envIntClamped("WOWEE_NET_MAX_UPDATE_OBJECT_BLOCKS_LOGIN", 128, 1, 4096);
    return state == WorldState::IN_WORLD ? inWorldBudget : loginBudget;
}

float slowUpdateObjectBlockLogThresholdMs() {
    static const int thresholdMs =
        core::envIntClamped("WOWEE_NET_SLOW_UPDATE_BLOCK_LOG_MS", 10, 1, 60000);
    return static_cast<float>(thresholdMs);
}

} // anonymous namespace

EntityController::EntityController(GameHandler& owner)
    : owner_(owner) { initTypeHandlers(); }

void EntityController::registerOpcodes(DispatchTable& table) {
    // World object updates - accept during ENTERING_WORLD too so that entity
    // packets arriving before SMSG_LOGIN_VERIFY_WORLD are parsed and queued
    // rather than silently dropped (the budget system processes them later once
    // the state transitions to IN_WORLD).
    auto inWorldOrEntering = [this]() {
        auto s = owner_.getState();
        return s == WorldState::IN_WORLD || s == WorldState::ENTERING_WORLD;
    };
    table[Opcode::SMSG_UPDATE_OBJECT] = [this, inWorldOrEntering](network::Packet& packet) {
        LOG_DEBUG("Received SMSG_UPDATE_OBJECT, state=", static_cast<int>(owner_.getState()), " size=", packet.getSize());
        if (inWorldOrEntering()) handleUpdateObject(packet);
    };
    table[Opcode::SMSG_COMPRESSED_UPDATE_OBJECT] = [this, inWorldOrEntering](network::Packet& packet) {
        LOG_DEBUG("Received SMSG_COMPRESSED_UPDATE_OBJECT, state=", static_cast<int>(owner_.getState()), " size=", packet.getSize());
        if (inWorldOrEntering()) handleCompressedUpdateObject(packet);
    };
    table[Opcode::SMSG_DESTROY_OBJECT] = [this, inWorldOrEntering](network::Packet& packet) {
        if (inWorldOrEntering()) handleDestroyObject(packet);
    };

    // Entity queries
    table[Opcode::SMSG_NAME_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handleNameQueryResponse(packet);
    };
    table[Opcode::SMSG_CREATURE_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handleCreatureQueryResponse(packet);
    };
    table[Opcode::SMSG_GAMEOBJECT_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handleGameObjectQueryResponse(packet);
    };
    table[Opcode::SMSG_GAMEOBJECT_PAGETEXT] = [this](network::Packet& packet) {
        handleGameObjectPageText(packet);
    };
    table[Opcode::SMSG_PAGE_TEXT_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handlePageTextQueryResponse(packet);
    };
}

void EntityController::clearAll() {
    pendingUpdateObjectWork_.clear();
    playerNameCache.clear();
    playerClassRaceCache_.clear();
    pendingNameQueries.clear();
    creatureInfoCache.clear();
    pendingCreatureQueries.clear();
    gameObjectInfoCache_.clear();
    pendingGameObjectQueries_.clear();
    transportGuids_.clear();
    serverUpdatedTransportGuids_.clear();
    lastFieldUnitAuras_.clear();
    entityManager.clear();
    playerFeigningDeath_ = false;
}

// ============================================================
// Update Object Pipeline
// ============================================================

void EntityController::enqueueUpdateObjectWork(UpdateObjectData&& data) {
    pendingUpdateObjectWork_.push_back(PendingUpdateObjectWork{.data = std::move(data)});
}
void EntityController::processPendingUpdateObjectWork(const std::chrono::steady_clock::time_point& start,
                                                 float budgetMs) {
    if (pendingUpdateObjectWork_.empty()) {
        return;
    }

    const int maxBlocksThisUpdate = updateObjectBlocksBudgetPerUpdate(owner_.getState());
    int processedBlocks = 0;

    while (!pendingUpdateObjectWork_.empty() && processedBlocks < maxBlocksThisUpdate) {
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        if (elapsedMs >= budgetMs) {
            break;
        }

        auto& work = pendingUpdateObjectWork_.front();
        if (!work.outOfRangeProcessed) {
            auto outOfRangeStart = std::chrono::steady_clock::now();
            processOutOfRangeObjects(work.data.outOfRangeGuids);
            float outOfRangeMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - outOfRangeStart).count();
            if (outOfRangeMs > slowUpdateObjectBlockLogThresholdMs()) {
                LOG_WARNING("SLOW update-object out-of-range handling: ", outOfRangeMs,
                            "ms guidCount=", work.data.outOfRangeGuids.size());
            }
            work.outOfRangeProcessed = true;
        }

        while (work.nextBlockIndex < work.data.blocks.size() && processedBlocks < maxBlocksThisUpdate) {
            elapsedMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            if (elapsedMs >= budgetMs) {
                break;
            }

            const UpdateBlock& block = work.data.blocks[work.nextBlockIndex];
            auto blockStart = std::chrono::steady_clock::now();
            applyUpdateObjectBlock(block, work.newItemCreated);
            float blockMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - blockStart).count();
            if (blockMs > slowUpdateObjectBlockLogThresholdMs()) {
                LOG_WARNING("SLOW update-object block apply: ", blockMs,
                            "ms index=", work.nextBlockIndex,
                            " type=", static_cast<int>(block.updateType),
                            " guid=0x", std::hex, block.guid, std::dec,
                            " objectType=", static_cast<int>(block.objectType),
                            " fieldCount=", block.fields.size(),
                            " hasMovement=", block.hasMovement ? 1 : 0);
            }
            ++work.nextBlockIndex;
            ++processedBlocks;
        }

        if (work.nextBlockIndex >= work.data.blocks.size()) {
            finalizeUpdateObjectBatch(work.newItemCreated);
            pendingUpdateObjectWork_.pop_front();
            continue;
        }
        break;
    }

    if (!pendingUpdateObjectWork_.empty()) {
        const auto& work = pendingUpdateObjectWork_.front();
        LOG_DEBUG("GameHandler update-object budget reached (remainingBatches=",
                  pendingUpdateObjectWork_.size(), ", nextBlockIndex=", work.nextBlockIndex,
                  "/", work.data.blocks.size(), ", owner_.getState()=", worldStateName(owner_.getState()), ")");
    }
}
void EntityController::handleUpdateObject(network::Packet& packet) {
    UpdateObjectData data;
    if (!owner_.getPacketParsers()->parseUpdateObject(packet, data)) {
        static int updateObjErrors = 0;
        if (++updateObjErrors <= 5)
            LOG_WARNING("Failed to parse SMSG_UPDATE_OBJECT");
        if (data.blocks.empty()) return;
        // Fall through: process any blocks that were successfully parsed before the failure.
    }

    for (const auto& block : data.blocks) {
        if (block.hasTransportClock && owner_.getTransportManager())
            owner_.getTransportManager()->applyTransportTimestamp(
                block.guid, block.transportClockMs, packet.getReceivedAt());
    }
    enqueueUpdateObjectWork(std::move(data));
}

void EntityController::processOutOfRangeObjects(const std::vector<uint64_t>& guids) {
    // Process out-of-range objects first
    bool inventoryChanged = false;
    for (uint64_t guid : guids) {
        // An item leaving is how the server says it is gone. Selling one, or
        // handing it to a quest, takes it out of range rather than destroying
        // it, and handleDestroyObject is the only path that was clearing the
        // online item tracking - so a sold item stayed in the picture the bags
        // are drawn from and went on being drawn in the slot it left.
        //
        // Before the entity check, because an item need not be in the entity
        // manager at all: the partial updates that carry them are tracked in
        // onlineItems_ alone, which is why the values path has a branch for
        // exactly that case.
        owner_.containerContentsRef().erase(guid);
        if (owner_.onlineItemsRef().erase(guid)) inventoryChanged = true;

        auto entity = entityManager.getEntity(guid);
        if (!entity) continue;

        const bool isKnownTransport = transportGuids_.count(guid) > 0;
        if (isKnownTransport) {
            // Keep transports alive across out-of-range flapping.
            // Boats/zeppelins are global movers and removing them here can make
            // them disappear until a later movement snapshot happens to recreate them.
            const bool playerAboardNow = (owner_.playerTransportGuidRef() == guid);
            const bool stickyAboard = (owner_.playerTransportStickyGuidRef() == guid && owner_.playerTransportStickyTimerRef() > 0.0f);
            const bool movementSaysAboard = (owner_.movementInfoRef().transportGuid == guid);
            LOG_INFO("Preserving transport on out-of-range: 0x",
                     std::hex, guid, std::dec,
                     " now=", playerAboardNow,
                     " sticky=", stickyAboard,
                     " movement=", movementSaysAboard);
            continue;
        }

        LOG_DEBUG("Entity went out of range: 0x", std::hex, guid, std::dec);
        // CMaNGOS removes an expired totem this way (out-of-range block in
        // SMSG_UPDATE_OBJECT), not with SMSG_DESTROY_OBJECT.
        owner_.releaseTotem(guid);
        uint64_t removedPetSummoner = 0;
        // Trigger despawn callbacks before removing entity
        if (entity->getType() == ObjectType::UNIT) {
            if (const uint16_t lo = fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_LO); lo != 0xFFFF) {
                removedPetSummoner = static_cast<uint64_t>(entity->getField(lo)) |
                                     (static_cast<uint64_t>(entity->getField(fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_HI))) << 32);
            }
            owner_.mirrorImageDataRef().erase(guid);
            if (owner_.creatureDespawnCallbackRef()) {
                owner_.creatureDespawnCallbackRef()(guid);
            }
        } else if (entity->getType() == ObjectType::PLAYER) {
            mirrorGroupMemberState(*entity);
            if (owner_.playerDespawnCallbackRef()) owner_.playerDespawnCallbackRef()(guid);
            owner_.otherPlayerVisibleItemEntriesRef().erase(guid);
            owner_.otherPlayerVisibleEnchantsRef().erase(guid);
            owner_.otherPlayerVisibleDirtyRef().erase(guid);
            owner_.otherPlayerMoveTimeMsRef().erase(guid);
            owner_.inspectedPlayerItemEntriesRef().erase(guid);
            owner_.pendingAutoInspectRef().erase(guid);
            // Clear pending name query so the query is re-sent when this player
            // comes back into range (entity is recreated as a new object).
            pendingNameQueries.erase(guid);
            if (owner_.getSocialHandler()) owner_.getSocialHandler()->requestPartyMemberStats(guid);
        } else if (entity->getType() == ObjectType::GAMEOBJECT && owner_.gameObjectDespawnCallbackRef()) {
            owner_.gameObjectDespawnCallbackRef()(guid);
        } else if (entity->getType() == ObjectType::CORPSE && owner_.playerDespawnCallbackRef()) {
            owner_.playerDespawnCallbackRef()(guid);
        } else if (entity->getType() == ObjectType::DYNAMICOBJECT && owner_.getSpellHandler()) {
            owner_.getSpellHandler()->hidePersistentArea(guid);
        }
        transportGuids_.erase(guid);
        serverUpdatedTransportGuids_.erase(guid);
        owner_.clearTransportAttachment(guid);
        if (owner_.playerTransportGuidRef() == guid) {
            owner_.clearPlayerTransport();
        }
        entityManager.removeEntity(guid);
        lastFieldUnitAuras_.erase(guid);
        if (removedPetSummoner != 0 && removedPetSummoner != owner_.getPlayerGuid()) {
            for (const auto& token : unitEventTokens(owner_, removedPetSummoner)) {
                if (token.rfind("party", 0) == 0 || token.rfind("raid", 0) == 0) {
                    owner_.fireAddonEvent("UNIT_PET", {token});
                }
            }
        }
        if (owner_.getSpellHandler() && guid != owner_.getPlayerGuid() && !owner_.isGroupMember(guid)) {
            owner_.getSpellHandler()->removeUnitAuraCache(guid);
        }
        if (guid == owner_.getTargetGuid() && !owner_.isGroupMember(guid)) owner_.clearTarget();
        if (guid == owner_.getFocusGuid() && !owner_.isGroupMember(guid)) pendingEvents_.emit("UNIT_AURA", {"focus"});
        if (owner_.getCombatHandler()) {
            if (guid == owner_.getCombatHandler()->getAutoAttackTargetGuid())
                owner_.stopAutoAttack();
            owner_.getCombatHandler()->removeHostileAttacker(guid);
        }
    }

    // Once, after the whole batch: a vendor sale can take several items out of
    // range together, and rebuilding per item would redraw the bags as many
    // times for one answer.
    if (inventoryChanged) owner_.rebuildOnlineInventory();
}

// ============================================================
// Extracted helper methods
// ============================================================

bool EntityController::getPlayerAppearance(uint64_t guid, uint8_t& outRace,
                                           uint8_t& outGender,
                                           uint32_t& outAppearanceBytes,
                                           uint8_t& outFacial) const {
    auto entity = const_cast<EntityController*>(this)->getEntityManager().getEntity(guid);
    if (!entity) return false;
    // Players only, and this is not a formality. extractPlayerAppearance falls
    // back to scanning the fields for something that *looks* like packed
    // appearance when the named ones are absent, and the test is loose - any
    // field whose four bytes are small enough. On a creature it matches almost
    // immediately, and the answer is race zero with somebody's health for hair.
    //
    // That fallback is safe where it was written, because the spawn path only
    // reaches it after deciding the object is a player. This is a second
    // caller, and it has to decide the same thing for itself.
    if (entity->getType() != ObjectType::PLAYER) return false;
    return extractPlayerAppearance(entity->getFields(), outRace, outGender,
                                   outAppearanceBytes, outFacial);
}

bool EntityController::extractPlayerAppearance(const FlatFieldMap& fields,
                                               uint8_t& outRace,
                                               uint8_t& outGender,
                                               uint32_t& outAppearanceBytes,
                                               uint8_t& outFacial) const {
    outRace = 0;
    outGender = 0;
    outAppearanceBytes = 0;
    outFacial = 0;

    // A field the table names is known even when the map lacks it: update
    // blocks carry only non-zero values, so an absent PLAYER_BYTES is skin,
    // face, hair style and hair colour all zero. Treating that as "unknown"
    // sent a bald default-faced character into the scan below, which took the
    // first small field it met (30 for Edrich) as the appearance and drew the
    // target portrait with a skin that does not exist - plain white.
    auto readField = [&](uint16_t idx, uint32_t& out) -> bool {
        if (idx == 0xFFFF) return false;
        auto it = fields.find(idx);
        out = it == fields.end() ? 0u : it->second;
        return true;
    };

    uint32_t bytes0 = 0;
    uint32_t pbytes = 0;
    uint32_t pbytes2 = 0;

    const uint16_t ufBytes0 = fieldIndex(UF::UNIT_FIELD_BYTES_0);
    const uint16_t ufPbytes = fieldIndex(UF::PLAYER_BYTES);
    const uint16_t ufPbytes2 = fieldIndex(UF::PLAYER_BYTES_2);

    bool haveBytes0 = readField(ufBytes0, bytes0);
    bool havePbytes = readField(ufPbytes, pbytes);
    bool havePbytes2 = readField(ufPbytes2, pbytes2);

    // Heuristic fallback: Turtle can run with unusual build numbers; if the JSON table is missing,
    // try to locate plausible packed fields by scanning.
    if (!haveBytes0) {
        for (const auto& [idx, v] : fields) {
            uint8_t race = static_cast<uint8_t>(v & 0xFF);
            uint8_t cls = static_cast<uint8_t>((v >> 8) & 0xFF);
            uint8_t gender = static_cast<uint8_t>((v >> 16) & 0xFF);
            uint8_t power = static_cast<uint8_t>((v >> 24) & 0xFF);
            if (race >= 1 && race <= 20 &&
                cls >= 1 && cls <= 20 &&
                gender <= 1 &&
                power <= 10) {
                bytes0 = v;
                haveBytes0 = true;
                break;
            }
        }
    }
    if (!havePbytes) {
        for (const auto& [idx, v] : fields) {
            uint8_t skin = static_cast<uint8_t>(v & 0xFF);
            uint8_t face = static_cast<uint8_t>((v >> 8) & 0xFF);
            uint8_t hair = static_cast<uint8_t>((v >> 16) & 0xFF);
            uint8_t color = static_cast<uint8_t>((v >> 24) & 0xFF);
            if (skin <= 50 && face <= 50 && hair <= 100 && color <= 50) {
                pbytes = v;
                havePbytes = true;
                break;
            }
        }
    }
    if (!havePbytes2) {
        for (const auto& [idx, v] : fields) {
            uint8_t facial = static_cast<uint8_t>(v & 0xFF);
            if (facial <= 100) {
                pbytes2 = v;
                havePbytes2 = true;
                break;
            }
        }
    }

    // Race zero is no race: UNIT_FIELD_BYTES_0 has not arrived yet.
    if (!haveBytes0 || !havePbytes || (bytes0 & 0xFF) == 0) return false;

    outRace = static_cast<uint8_t>(bytes0 & 0xFF);
    outGender = static_cast<uint8_t>((bytes0 >> 16) & 0xFF);
    outAppearanceBytes = pbytes;
    outFacial = havePbytes2 ? static_cast<uint8_t>(pbytes2 & 0xFF) : 0;
    return true;
}

void EntityController::maybeDetectCoinageIndex(const FlatFieldMap& oldFields,
                                               const FlatFieldMap& newFields) {
    if (owner_.pendingMoneyDeltaRef() == 0 || owner_.pendingMoneyDeltaTimerRef() <= 0.0f) return;
    if (oldFields.empty() || newFields.empty()) return;

    constexpr uint32_t kMaxPlausibleCoinage = 2147483647u;
    std::vector<uint16_t> candidates;
    candidates.reserve(8);

    for (const auto& [idx, newVal] : newFields) {
        auto itOld = oldFields.find(idx);
        if (itOld == oldFields.end()) continue;
        uint32_t oldVal = itOld->second;
        if (newVal < oldVal) continue;
        uint32_t delta = newVal - oldVal;
        if (delta != owner_.pendingMoneyDeltaRef()) continue;
        if (newVal > kMaxPlausibleCoinage) continue;
        candidates.push_back(idx);
    }

    if (candidates.empty()) return;

    uint16_t current = fieldIndex(UF::PLAYER_FIELD_COINAGE);
    uint16_t chosen = candidates[0];
    if (std::find(candidates.begin(), candidates.end(), current) != candidates.end()) {
        chosen = current;
    } else {
        std::sort(candidates.begin(), candidates.end());
        chosen = candidates[0];
    }

    if (chosen != current && current != 0xFFFF) {
        owner_.updateFieldTableRef().setIndex(UF::PLAYER_FIELD_COINAGE, chosen);
        LOG_WARNING("Auto-detected PLAYER_FIELD_COINAGE index: ", chosen, " (was ", current, ")");
    }

    owner_.pendingMoneyDeltaRef() = 0;
    owner_.pendingMoneyDeltaTimerRef() = 0.0f;
}

// ============================================================
// Update type dispatch
// ============================================================

void EntityController::applyUpdateObjectBlock(const UpdateBlock& block, bool& newItemCreated) {
    switch (block.updateType) {
        case UpdateType::CREATE_OBJECT:
        case UpdateType::CREATE_OBJECT2:
            handleCreateObject(block, newItemCreated);
            break;
        case UpdateType::VALUES:
            handleValuesUpdate(block);
            break;
        case UpdateType::MOVEMENT:
            handleMovementUpdate(block);
            break;
        default:
            break;
    }
}

// ============================================================
// Concern-specific helpers
// ============================================================

// Non-player transport child attachment - identical in CREATE/VALUES/MOVEMENT
void EntityController::updateNonPlayerTransportAttachment(const UpdateBlock& block,
                                                           const std::shared_ptr<Entity>& entity,
                                                           ObjectType entityType) {
    if (block.guid == owner_.getPlayerGuid()) return;
    if (entityType != ObjectType::UNIT && entityType != ObjectType::GAMEOBJECT) return;

    if (block.onTransport && block.transportGuid != 0) {
        const glm::vec3 serverOffset(block.transportX, block.transportY, block.transportZ);
        const bool transportResolved = owner_.getTransportManager() &&
            owner_.getTransportManager()->getTransport(block.transportGuid);
        // Preserve the raw wire offset if the child arrives before its parent
        // transport during a map load. Its coordinate convention depends on
        // whether that parent is an M2 or WMO and can only be decided once the
        // transport has registered.
        glm::vec3 localOffset = transportResolved
            ? owner_.getTransportManager()->serverToTransportLocal(block.transportGuid, serverOffset)
            : serverOffset;
        const bool hasLocalOrientation = (block.updateFlags & 0x0020) != 0; // UPDATEFLAG_LIVING
        float localOriCanonical = core::coords::normalizeAngleRad(-block.transportO);
        owner_.setTransportAttachment(block.guid, entityType, block.transportGuid,
                               localOffset, hasLocalOrientation, localOriCanonical,
                               !transportResolved);
        if (owner_.getTransportManager() && owner_.getTransportManager()->getTransport(block.transportGuid)) {
            glm::vec3 composed = owner_.getTransportManager()->getPlayerWorldPosition(block.transportGuid, localOffset);
            entity->setPosition(composed.x, composed.y, composed.z, entity->getOrientation());
        }
    } else {
        owner_.clearTransportAttachment(block.guid);
    }
}

//     Rebuild playerAuras from UNIT_FIELD_AURAS (Classic/TBC-era clients).
//     A values update rebuilds only when its block carries an aura field;
//     entity->getFields() is read for the full accumulated state.
//     TBC uses 40 positive and 16 negative slots; aura flags contain effect
//     bits, not the WotLK harmful flag. Classic uses 32 positive and 16 negative.
void EntityController::syncPreWotlkAurasFromFields(const std::shared_ptr<Entity>& entity,
                                                   const UpdateBlock* changed) {
    if (!isPreWotlk() || !owner_.getSpellHandler()) return;

    const uint16_t ufAuras     = fieldIndex(UF::UNIT_FIELD_AURAS);
    const uint16_t ufAuraFlags = fieldIndex(UF::UNIT_FIELD_AURAFLAGS);
    // One byte per slot, the stack count minus one (CMaNGOS
    // SpellAuraHolder::UpdateAuraApplication). Absent is zero: one stack.
    const uint16_t ufAuraApps  = fieldIndex(UF::UNIT_FIELD_AURAAPPLICATIONS);
    const uint16_t ufBytes2    = fieldIndex(UF::UNIT_FIELD_BYTES_2);
    if (ufAuras == 0xFFFF) return;

    const bool tbc = isActiveExpansion("tbc");
    const int auraSlots = preWotlkVisibleAuraSlots(tbc);
    const bool localPlayer = entity->getGuid() == owner_.getPlayerGuid();
    const auto* cached = localPlayer ? &owner_.getPlayerAuras() : owner_.getUnitAuras(entity->getGuid());
    const auto previousAuras = cached ? *cached : std::vector<AuraSlot>{};
    const auto& allFields = entity->getFields();
    uint32_t unitBytes2 = 0;
    if (ufBytes2 != 0xFFFF) {
        if (const auto b2It = allFields.find(ufBytes2); b2It != allFields.end()) {
            unitBytes2 = b2It->second;
        }
    }
    const int positiveSlots = preWotlkPositiveAuraSlots(tbc, unitBytes2);
    bool hasAuraField = false;
    for (const auto& [fk, fv] : allFields) {
        if (fk >= ufAuras && fk < ufAuras + auraSlots) { hasAuraField = true; break; }
    }
    const bool hadPreviousAura = std::any_of(
        previousAuras.begin(), previousAuras.end(),
        [](const AuraSlot& s) { return !s.isEmpty(); });
    if (!hasAuraField && !hadPreviousAura) return;
    // Every rage tick of a warrior is a values update of the player. Native
    // 2.4.3 fires UNIT_AURA and PLAYER_AURAS_CHANGED when an aura comes or
    // goes, not on each UNIT_RAGE; rebuilding on any update fired both with
    // every tick. The pending durations are spent as a rebuild would.
    if (changed) {
        const auto touches = [&](uint16_t first, int count) {
            if (first == 0xFFFF) return false;
            for (const auto& [fk, fv] : changed->fields) {
                (void)fv;
                if (fk >= first && fk < first + count) return true;
            }
            return false;
        };
        if (!touches(ufAuras, auraSlots) && !touches(ufAuraFlags, (auraSlots + 3) / 4) &&
            !touches(ufAuraApps, (auraSlots + 3) / 4) && !(tbc && touches(ufBytes2, 1))) {
            if (localPlayer) owner_.getSpellHandler()->pendingPlayerAuraDurations().clear();
            return;
        }
    }

    std::vector<AuraSlot> rebuilt(auraSlots);
    uint64_t nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    for (int slot = 0; slot < auraSlots; ++slot) {
        auto it = allFields.find(static_cast<uint16_t>(ufAuras + slot));
        if (it != allFields.end() && it->second != 0) {
            AuraSlot& a = rebuilt[slot];
            a.spellId = it->second;
            // Read aura flag byte: packed 4-per-uint32 at ufAuraFlags
            uint8_t aFlag = 0;
            if (ufAuraFlags != 0xFFFF) {
                auto fit = allFields.find(static_cast<uint16_t>(ufAuraFlags + slot / 4));
                if (fit != allFields.end())
                    aFlag = static_cast<uint8_t>((fit->second >> ((slot % 4) * 8)) & 0xFF);
            }
            a.flags = (aFlag & ~0x80u) | (slot >= positiveSlots ? 0x80u : 0u);
            if (ufAuraApps != 0xFFFF) {
                auto ait = allFields.find(static_cast<uint16_t>(ufAuraApps + slot / 4));
                const uint32_t packed = ait != allFields.end() ? ait->second : 0u;
                a.charges = static_cast<uint8_t>(((packed >> ((slot % 4) * 8)) & 0xFF) + 1);
            }
            a.durationMs = -1;
            a.maxDurationMs = -1;
            auto& pending = owner_.getSpellHandler()->pendingPlayerAuraDurations();
            const auto pendingIt = localPlayer ? pending.find(static_cast<uint8_t>(slot)) : pending.end();
            const bool sameAura = static_cast<size_t>(slot) < previousAuras.size() &&
                                  previousAuras[slot].spellId == a.spellId;
            if (!sameAura && pendingIt != pending.end()) {
                // A new aura in this slot, whose duration came first - also
                // when it replaced the aura that held the slot.
                a.durationMs = pendingIt->second.durationMs;
                a.maxDurationMs = pendingIt->second.durationMs;
                a.receivedAtMs = pendingIt->second.receivedAtMs;
                a.casterGuid = localPlayer ? owner_.getPlayerGuid() : 0;
            } else if (sameAura) {
                a.durationMs = previousAuras[slot].durationMs;
                a.maxDurationMs = previousAuras[slot].maxDurationMs;
                a.receivedAtMs = previousAuras[slot].receivedAtMs;
                a.playerCast = previousAuras[slot].playerCast;
                a.casterGuid = previousAuras[slot].casterGuid;
            } else {
                a.receivedAtMs = nowMs;
                a.casterGuid = localPlayer ? owner_.getPlayerGuid() : 0;
            }
        }
    }
    // A pending duration is for the aura the next aura-field change puts in
    // its slot, or for the aura already there; either way this rebuild was
    // its one use. Kept longer, a duration for an aura that was only
    // refreshed (Reliquary of Souls' Fixate 41295, re-cast every few
    // seconds, its fields unchanged) waited in its slot and was handed to
    // the next, unrelated aura there: an old receive time, so "0 s" under an
    // aura whose duration the server never sends (Fixate 41294 carries
    // SPELL_ATTR_EX5_DO_NOT_DISPLAY_DURATION).
    if (localPlayer) owner_.getSpellHandler()->pendingPlayerAuraDurations().clear();
    // COMBAT_TEXT_UPDATE SPELL_AURA_START / SPELL_AURA_END, _HARMFUL for the
    // negative slots, with the spell's name (build 8606: Power Word: Fortitude,
    // Rejuvenation, Weakened Soul, Rapid Killing). Driven exclusively by live
    // UNIT_FIELD_AURAS VALUES updates (`changed != nullptr`) against the last
    // UNIT_FIELD_AURAS snapshot — never by SMSG_SET_EXTRA_AURA_INFO /
    // SMSG_CLEAR_EXTRA_AURA_INFO, which CMaNGOS sends on every same-tick
    // AURA_REMOVE_BY_STACK refresh even though UNIT_FIELD_AURAS stays unchanged.
    // Evaluated before the `same` early-return so a prior SMSG_SET_EXTRA_AURA_INFO
    // populating playerAuras_ never suppresses the first SPELL_AURA_START.
    {
        auto& lastField = localPlayer
            ? owner_.getSpellHandler()->lastFieldPlayerAurasMut()
            : lastFieldUnitAuras_[entity->getGuid()];
        if (changed != nullptr) {
            if (localPlayer) {
                const auto has = [](const std::vector<AuraSlot>& list, uint32_t spellId) {
                    return std::any_of(list.begin(), list.end(),
                                       [&](const AuraSlot& a) { return a.spellId == spellId; });
                };
                const auto announce = [&](const AuraSlot& a, const char* change) {
                    const std::string& name = owner_.auraCombatTextName(a.spellId);
                    if (name.empty()) return;
                    const std::string type = std::string("SPELL_AURA_") + change + ((a.flags & 0x80u) ? "_HARMFUL" : "");
                    pendingEvents_.emit("COMBAT_TEXT_UPDATE", {type, name});
                };
                for (const auto& a : rebuilt)
                    if (!a.isEmpty() && !has(lastField, a.spellId)) announce(a, "START");
                for (const auto& a : lastField)
                    if (!a.isEmpty() && !has(rebuilt, a.spellId)) announce(a, "END");
            }
            if (!isClassicLikeExpansion()) {
                if (auto* ch = owner_.getCombatHandler()) {
                    const uint64_t dstGuid = entity->getGuid();
                    auto queueAuraLog = [&](CombatLogSubevent sub, uint32_t spellId, bool debuff, int32_t stacks = 0) {
                        const auto args = ch->buildAuraCombatLogArgs(sub, 0, dstGuid, spellId, debuff, stacks);
                        if (!args.empty()) {
                            pendingEvents_.emit("COMBAT_LOG_EVENT_UNFILTERED", args);
                            pendingEvents_.emit("COMBAT_LOG_EVENT", args);
                        }
                    };
                    for (int slot = 0; slot < auraSlots; ++slot) {
                        const AuraSlot oldA = static_cast<size_t>(slot) < lastField.size()
                                                  ? lastField[static_cast<size_t>(slot)]
                                                  : AuraSlot{};
                        const AuraSlot& newA = rebuilt[static_cast<size_t>(slot)];
                        if (oldA.spellId != 0 && newA.spellId != oldA.spellId) {
                            queueAuraLog(CombatLogSubevent::AuraRemoved, oldA.spellId,
                                         (oldA.flags & 0x80u) != 0);
                        }
                        if (newA.spellId != 0 && newA.spellId != oldA.spellId) {
                            queueAuraLog(CombatLogSubevent::AuraApplied, newA.spellId,
                                         (newA.flags & 0x80u) != 0);
                        } else if (newA.spellId != 0 && newA.spellId == oldA.spellId &&
                                   newA.charges != oldA.charges) {
                            queueAuraLog(newA.charges > oldA.charges
                                             ? CombatLogSubevent::AuraAppliedDose
                                             : CombatLogSubevent::AuraRemovedDose,
                                         newA.spellId, (newA.flags & 0x80u) != 0,
                                         static_cast<int32_t>(newA.charges));
                        }
                    }
                }
            }
        }
        lastField = rebuilt;
    }
    // Every values update of the unit lands here, a mana tick every two
    // seconds among them. UNIT_AURA is news of a change: native 2.4.3 fires
    // none while the auras stay as they are.
    const auto same = [](const AuraSlot& a, const AuraSlot& b) {
        return a.spellId == b.spellId && a.flags == b.flags && a.charges == b.charges &&
               a.durationMs == b.durationMs && a.maxDurationMs == b.maxDurationMs &&
               a.receivedAtMs == b.receivedAtMs && a.casterGuid == b.casterGuid &&
               a.playerCast == b.playerCast;
    };
    if (cached && previousAuras.size() == rebuilt.size() &&
        std::equal(rebuilt.begin(), rebuilt.end(), previousAuras.begin(), same))
        return;
    if (!localPlayer) {
        owner_.getSpellHandler()->mirrorAurasByGuid(entity->getGuid(), rebuilt);
        // Every token the unit answers to, party and raid slots included.
        // CMaNGOS sends SMSG_PARTY_MEMBER_STATS only to members who cannot see
        // the player (Group::UpdatePlayerOutOfRange); a member in view changes
        // auras through these fields alone. Firing only target and focus left
        // PartyMemberFrame's RefreshBuffs unasked, so a fight's debuffs
        // stayed on the party frame after they were gone (pair 8: Hunter's
        // Mark kept showing curse; UnitDebuff("party1") already answered
        // right).
        for (const auto& token : unitEventTokens(owner_, entity->getGuid()))
            pendingEvents_.emit("UNIT_AURA", {token});
        // guidToUnitId names target first; a focus that is also the target.
        if (entity->getGuid() == owner_.getFocusGuid() && entity->getGuid() == owner_.getTargetGuid())
            pendingEvents_.emit("UNIT_AURA", {"focus"});
        return;
    }
    owner_.getSpellHandler()->getPlayerAurasMut() = std::move(rebuilt);
    if (entity->getGuid() == owner_.getTargetGuid()) {
        owner_.getSpellHandler()->restoreTargetAuras(entity->getGuid());
        pendingEvents_.emit("UNIT_AURA", {"target"});
    }
    LOG_DEBUG("[pre-WotLK] Rebuilt playerAuras from UNIT_FIELD_AURAS");
    owner_.getSpellHandler()->refreshRestorationState();
    // How many the player actually has, said once. "BuffButton1 - NOT BUILT"
    // means the interface asked UnitAura for the first buff and got nothing,
    // and a character with no buffs is the correct reason for that - this
    // separates it from the interface never having asked.
    static bool saidAuraCount = false;
    if (!saidAuraCount) {
        saidAuraCount = true;
        LOG_WARNING("player auras on first rebuild: ", owner_.getPlayerAuras().size());
    }
    pendingEvents_.emit("UNIT_AURA", {"player"});
    // The 1.12 name for the same news, carrying no unit - which is how a
    // vanilla interface hears that its buffs changed at all.
    pendingEvents_.emit("PLAYER_AURAS_CHANGED", {});
    owner_.announceCompanionChange();
    // Tracking is one of these auras, and the minimap's tracking icon is drawn
    // from whichever tracking spell is active - GetTrackingTexture walks the
    // player's tracking spells and asks exactly this aura list. The icon
    // updates on MINIMAP_UPDATE_TRACKING and nothing else, so it never changed.
    //
    // Here rather than at SetTracking, and that is what makes it complete
    // rather than half: both routes end in the aura arriving, whether the
    // spell was cast from the interface's dropdown or from a button. Only
    // when a tracking aura came or went: 2.4.3 fired none for the skill and
    // inventory updates of three First Aid crafts.
    std::vector<uint32_t> tracking;
    for (const auto& aura : owner_.getPlayerAuras()) {
        const auto* se = owner_.getSpellNameEntry(aura.spellId);
        if (!se) continue;
        for (const uint32_t name : se->effectAuraIds)
            if (name == 44 || name == 45) { tracking.push_back(aura.spellId); break; }
    }
    if (tracking != trackingAuras_) {
        trackingAuras_ = std::move(tracking);
        pendingEvents_.emit("MINIMAP_UPDATE_TRACKING", {});
    }
}

// Detect player mount/dismount from UNIT_FIELD_MOUNTDISPLAYID changes
void EntityController::detectPlayerMountChange(uint32_t newMountDisplayId,
                                                const FlatFieldMap& blockFields,
                                                bool isLiveUpdate) {
    // Live-confirmed: CMaNGOS can push a player values-update mid-taxi-flight
    // that zeroes UNIT_FIELD_MOUNTDISPLAYID before the client's own flight
    // simulation actually finishes (same early-completion behavior already
    // seen and guarded for SMSG_DISMOUNT) - obeying it here cut the mount
    // animation while MovementHandler::updateClientTaxi() kept flying the
    // real path for several more seconds. But some cores finalize taxi
    // flights server-side, so a bare "ignore while flying" guard could let
    // the client fly past a genuine server landing if local spline timing
    // ever drifts. Distinguish using the server's own UNIT_FLAG_TAXI_FLIGHT,
    // same as the SMSG_DISMOUNT guard: still set means premature (ignore,
    // let the client spline finish naturally); already cleared means the
    // server considers the flight over (honor it now).
    const bool onRealTaxiFlight = owner_.getMovementHandler() && owner_.getMovementHandler()->isOnTaxiFlight();
    if (onRealTaxiFlight && newMountDisplayId == 0) {
        bool serverStillTaxiing = false;
        auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        auto playerUnit = std::dynamic_pointer_cast<Unit>(playerEntity);
        if (playerUnit) {
            serverStillTaxiing = (playerUnit->getUnitFlags() & UNIT_FLAG_TAXI_FLIGHT) != 0;
        }
        const bool nearDestination = owner_.getMovementHandler()->isNearTaxiDestination();
        if (serverStillTaxiing || !nearDestination) {
            owner_.getMovementHandler()->deferServerTaxiCompletion();
            if (!nearDestination) {
                LOG_WARNING("Deferring premature taxi mount clear until landing zone");
            }
            return;
        }
        // Authoritative server completion ahead of our own spline - stop the
        // client flight now rather than snapping to a final waypoint that may
        // not match where the server actually stopped us.
        owner_.getMovementHandler()->finishClientTaxiFlight(/*snapToFinalWaypoint=*/false);
        return;
    }
    uint32_t old = owner_.currentMountDisplayIdRef();

    // A dismount the player just asked for has not reached this field yet: it
    // keeps its old value for a few frames. Taking that at face value put them
    // straight back on the mount, and the restored value then made the server's
    // own SMSG_DISMOUNT read as transient and get discarded - so the mount
    // blinked off, back on, and off again, with the character left holding the
    // seated rider pose in between.
    auto* mh = owner_.getMovementHandler();
    if (newMountDisplayId != 0 && mh && mh->isDismountPending()) {
        return;
    }
    // The server agrees: nothing left to wait for.
    if (newMountDisplayId == 0 && mh) mh->clearDismountPending();

    if (old != 0 && newMountDisplayId == 0) {
        LOG_WARNING("Authoritative mount field cleared: oldDisplay=", old,
                    " casting=", owner_.isCasting(),
                    " channeling=", owner_.isChanneling(),
                    " spell=", owner_.getCurrentCastSpellId());
    }
    owner_.currentMountDisplayIdRef() = newMountDisplayId;
    if (newMountDisplayId != old && owner_.mountCallbackRef()) owner_.mountCallbackRef()(newMountDisplayId);
    if (isLiveUpdate && old == 0 && newMountDisplayId != 0 && owner_.mountPoofCallbackRef()) {
        owner_.mountPoofCallbackRef()(owner_.getPlayerGuid());
    }
    if (newMountDisplayId != old)
        pendingEvents_.emit("UNIT_MODEL_CHANGED", {"player"});
    if (old == 0 && newMountDisplayId != 0) {
        // Just mounted - find the mount aura (indefinite duration, self-cast).
        // Prefer the spell the player just cast: the blind scan below keeps the
        // last matching aura, which is as likely to be a racial or a tracking
        // buff as the mount, and the id has to be right or pressing the mount
        // again cannot be recognised as a dismount.
        owner_.mountAuraSpellIdRef() = 0;
        uint32_t justCast = 0;
        if (owner_.getSpellHandler()) {
            justCast = owner_.getSpellHandler()->getLastGroundCastSpellId();
            for (const auto& a : owner_.getSpellHandler()->getPlayerAuras()) {
                if (!a.isEmpty() && a.maxDurationMs < 0 && a.casterGuid == owner_.getPlayerGuid()) {
                    if (justCast != 0 && a.spellId == justCast) {
                        owner_.mountAuraSpellIdRef() = a.spellId;
                        break;
                    }
                    owner_.mountAuraSpellIdRef() = a.spellId;
                }
            }
        }
        // The spell that was cast, before either blind scan gets a turn.
        //
        // Both scans keep whichever indefinite aura they happen to see last,
        // which is as likely to be a racial or a tracking buff as the mount -
        // and on the pre-WotLK path the aura list this checks is often empty, so
        // the cast id was being discarded in favour of a guess. Getting it wrong
        // is not cosmetic: pressing the mount again is recognised as a dismount
        // by comparing against exactly this, so a wrong id dismounted the player
        // and put them straight back on, and the button appeared to do nothing.
        if (justCast != 0) owner_.mountAuraSpellIdRef() = justCast;
        owner_.mountedByCastSpellIdRef() = 0;
        if (const auto* cast = justCast ? owner_.getSpellNameEntry(justCast) : nullptr) {
            constexpr uint32_t kAuraMounted = 78;
            for (uint32_t aura : cast->effectAuraIds)
                if (aura == kAuraMounted) owner_.mountedByCastSpellIdRef() = justCast;
        }

        // Pre-WotLK fallback: scan UNIT_FIELD_AURAS from same update block
        if (owner_.mountAuraSpellIdRef() == 0) {
            const uint16_t ufAuras = fieldIndex(UF::UNIT_FIELD_AURAS);
            if (ufAuras != 0xFFFF) {
                for (const auto& [fk, fv] : blockFields) {
                    if (fk >= ufAuras && fk < ufAuras + 48 && fv != 0) {
                        owner_.mountAuraSpellIdRef() = fv;
                        break;
                    }
                }
            }
        }
        LOG_INFO("Mount detected: displayId=", newMountDisplayId, " auraSpellId=", owner_.mountAuraSpellIdRef());
    }
    if (old != 0 && newMountDisplayId == 0) {
        owner_.mountedByCastSpellIdRef() = 0;
        // Only clear the specific mount aura, not all indefinite auras.
        // Previously this cleared every aura with maxDurationMs < 0, which
        // would strip racial passives, tracking, and zone buffs on dismount.
        uint32_t mountSpell = owner_.mountAuraSpellIdRef();
        owner_.mountAuraSpellIdRef() = 0;
        if (mountSpell != 0 && owner_.getSpellHandler()) {
            for (auto& a : owner_.getSpellHandler()->getPlayerAurasMut()) {
                if (!a.isEmpty() && a.spellId == mountSpell) {
                    a = AuraSlot{};
                    break;
                }
            }
        }
    }
}

namespace {
/// A float field arrives as the raw uint32 its bits spell. Named once rather
/// than written out at each of the scale fields -- which two of them still
/// did, in memcpy form, until this was pointed at them.
float bitsToFloat(uint32_t raw) {
    return std::bit_cast<float>(raw);
}
}  // namespace

// Resolve cached field indices once per handler call.
EntityController::UnitFieldIndices EntityController::UnitFieldIndices::resolve() {
    return UnitFieldIndices{
        .health = fieldIndex(UF::UNIT_FIELD_HEALTH),
        .maxHealth = fieldIndex(UF::UNIT_FIELD_MAXHEALTH),
        .powerBase = fieldIndex(UF::UNIT_FIELD_POWER1),
        .maxPowerBase = fieldIndex(UF::UNIT_FIELD_MAXPOWER1),
        .level = fieldIndex(UF::UNIT_FIELD_LEVEL),
        .faction = fieldIndex(UF::UNIT_FIELD_FACTIONTEMPLATE),
        .flags = fieldIndex(UF::UNIT_FIELD_FLAGS),
        .flags2 = fieldIndex(UF::UNIT_FIELD_FLAGS_2),
        .dynFlags = fieldIndex(UF::UNIT_DYNAMIC_FLAGS),
        .auraState = fieldIndex(UF::UNIT_FIELD_AURASTATE),
        .displayId = fieldIndex(UF::UNIT_FIELD_DISPLAYID),
        .mountDisplayId = fieldIndex(UF::UNIT_FIELD_MOUNTDISPLAYID),
        .npcFlags = fieldIndex(UF::UNIT_NPC_FLAGS),
        .npcEmoteState = fieldIndex(UF::UNIT_NPC_EMOTESTATE),
        // In the struct's own order: this is an aggregate initializer, so a
        // pair added in the wrong place here silently assigns two other fields.
        .boundingRadius = fieldIndex(UF::UNIT_FIELD_BOUNDINGRADIUS),
        .combatReach = fieldIndex(UF::UNIT_FIELD_COMBATREACH),
        .bytes0 = fieldIndex(UF::UNIT_FIELD_BYTES_0),
        .bytes1 = fieldIndex(UF::UNIT_FIELD_BYTES_1),
        .bytes2 = fieldIndex(UF::UNIT_FIELD_BYTES_2),
        .petXp = fieldIndex(UF::UNIT_FIELD_PETEXPERIENCE),
        .petNextLevelXp = fieldIndex(UF::UNIT_FIELD_PETNEXTLEVELEXP),
        .petTrainingPoints = fieldIndex(UF::UNIT_TRAINING_POINTS),
        .stat0 = fieldIndex(UF::UNIT_FIELD_STAT0),
        .resistances = fieldIndex(UF::UNIT_FIELD_RESISTANCES),
        .attackPower = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER),
        .attackPowerMods = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER_MODS),
        .attackPowerMult = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER_MULTIPLIER),
        .minDamage = fieldIndex(UF::UNIT_FIELD_MINDAMAGE),
        .maxDamage = fieldIndex(UF::UNIT_FIELD_MAXDAMAGE),
        .baseAttackTime = fieldIndex(UF::UNIT_FIELD_BASEATTACKTIME)
    };
}

void EntityController::setPlayerShapeshiftForm(uint8_t newForm) {
    const uint8_t oldForm = owner_.shapeshiftFormIdRef();
    if (newForm != oldForm) {
        owner_.shapeshiftFormIdRef() = newForm;
        LOG_INFO("Shapeshift form changed: ", static_cast<int>(newForm));
        // The bonus bar first, then the stance bar, and nothing else:
        // native 2.4.3 fires UPDATE_BONUS_ACTIONBAR, UPDATE_SHAPESHIFT_FORM
        // for Defensive Stance and for Stealth. UPDATE_BONUS_ACTIONBAR shows
        // and hides the form's bar and actionbutton.lua repages on it;
        // UPDATE_SHAPESHIFT_FORMS is for the list of forms changing (a form
        // learned), and the main page did not change.
        pendingEvents_.emit("UPDATE_BONUS_ACTIONBAR", {});
        pendingEvents_.emit("UPDATE_SHAPESHIFT_FORM", {});
        constexpr uint8_t kFormStealth = 30;
        if ((oldForm == kFormStealth) != (newForm == kFormStealth)) {
            pendingEvents_.emit("UPDATE_STEALTH", {});
        }
    }
}

EntityController::PlayerFieldIndices EntityController::PlayerFieldIndices::resolve() {
    const uint16_t fieldBytes2 = fieldIndex(UF::PLAYER_FIELD_BYTES2);
    // PLAYER_FIELD_WATCHED_FACTION_INDEX immediately follows PLAYER_FIELD_BYTES2
    // (TBC: UNIT_END + 0x0504 -> 0x0505; WotLK: UNIT_END + 0x04A3 -> 0x04A4).
    const uint16_t watchedFaction = (fieldBytes2 != 0xFFFF)
        ? static_cast<uint16_t>(fieldBytes2 + 1)
        : static_cast<uint16_t>(0xFFFF);
    return PlayerFieldIndices{
        .xp = fieldIndex(UF::PLAYER_XP),
        .nextXp = fieldIndex(UF::PLAYER_NEXT_LEVEL_XP),
        .restedXp = fieldIndex(UF::PLAYER_REST_STATE_EXPERIENCE),
        .level = fieldIndex(UF::UNIT_FIELD_LEVEL),
        .coinage = fieldIndex(UF::PLAYER_FIELD_COINAGE),
        .honor = fieldIndex(UF::PLAYER_FIELD_HONOR_CURRENCY),
        .arena = fieldIndex(UF::PLAYER_FIELD_ARENA_CURRENCY),
        .playerFlags = fieldIndex(UF::PLAYER_FLAGS),
        .armor = fieldIndex(UF::UNIT_FIELD_RESISTANCES),
        .pBytes = fieldIndex(UF::PLAYER_BYTES),
        .pBytes2 = fieldIndex(UF::PLAYER_BYTES_2),
        .pBytes3 = fieldIndex(UF::PLAYER_BYTES_3),
        .chosenTitle = fieldIndex(UF::PLAYER_CHOSEN_TITLE),
        .knownTitles = fieldIndex(UF::PLAYER__FIELD_KNOWN_TITLES),
        .watchedFaction = watchedFaction,
        .stats = {fieldIndex(UF::UNIT_FIELD_STAT0), fieldIndex(UF::UNIT_FIELD_STAT1),
         fieldIndex(UF::UNIT_FIELD_STAT2), fieldIndex(UF::UNIT_FIELD_STAT3),
         fieldIndex(UF::UNIT_FIELD_STAT4)},
        .meleeAP = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER),
        .meleeAPMods = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER_MODS),
        .meleeAPMult = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER_MULTIPLIER),
        .rangedAP = fieldIndex(UF::UNIT_FIELD_RANGED_ATTACK_POWER),
        .rangedAPMods = fieldIndex(UF::UNIT_FIELD_RANGED_ATTACK_POWER_MODS),
        .rangedAPMult = fieldIndex(UF::UNIT_FIELD_RANGED_ATTACK_POWER_MULTIPLIER),
        .minDamage = fieldIndex(UF::UNIT_FIELD_MINDAMAGE),
        .maxDamage = fieldIndex(UF::UNIT_FIELD_MAXDAMAGE),
        .minRangedDamage = fieldIndex(UF::UNIT_FIELD_MINRANGEDDAMAGE),
        .maxRangedDamage = fieldIndex(UF::UNIT_FIELD_MAXRANGEDDAMAGE),
        .baseAttackTime = fieldIndex(UF::UNIT_FIELD_BASEATTACKTIME),
        .rangedAttackTime = fieldIndex(UF::UNIT_FIELD_RANGEDATTACKTIME),
        .spDmg1 = fieldIndex(UF::PLAYER_FIELD_MOD_DAMAGE_DONE_POS),
        .healBonus = fieldIndex(UF::PLAYER_FIELD_MOD_HEALING_DONE_POS),
        .blockPct = fieldIndex(UF::PLAYER_BLOCK_PERCENTAGE),
        .dodgePct = fieldIndex(UF::PLAYER_DODGE_PERCENTAGE),
        .parryPct = fieldIndex(UF::PLAYER_PARRY_PERCENTAGE),
        .critPct = fieldIndex(UF::PLAYER_CRIT_PERCENTAGE),
        .rangedCritPct = fieldIndex(UF::PLAYER_RANGED_CRIT_PERCENTAGE),
        .sCrit1 = fieldIndex(UF::PLAYER_SPELL_CRIT_PERCENTAGE1),
        .rating1 = fieldIndex(UF::PLAYER_FIELD_COMBAT_RATING_1),
        .expertise = fieldIndex(UF::PLAYER_EXPERTISE),
        .offhandExpertise = fieldIndex(UF::PLAYER_OFFHAND_EXPERTISE),
        // Mana is power index 0, so the flat modifier and its interrupted
        // (while-casting) twin sit at the base of each seven-wide array.
        .manaRegen = fieldIndex(UF::UNIT_FIELD_POWER_REGEN_FLAT_MODIFIER),
        .manaRegenCasting = fieldIndex(UF::UNIT_FIELD_POWER_REGEN_INTERRUPTED_FLAT_MODIFIER),
        .characterPoints1 = fieldIndex(UF::PLAYER_CHARACTER_POINTS1),
        .selfResSpell = fieldIndex(UF::PLAYER_SELF_RES_SPELL)
    };
}

// Create the appropriate Entity subclass from the block's object type.
std::shared_ptr<Entity> EntityController::createEntityFromBlock(const UpdateBlock& block) {
    switch (block.objectType) {
        case ObjectType::PLAYER:
            return std::make_shared<Player>(block.guid);
        case ObjectType::UNIT:
            return std::make_shared<Unit>(block.guid);
        case ObjectType::GAMEOBJECT:
            return std::make_shared<GameObject>(block.guid);
        default: {
            auto entity = std::make_shared<Entity>(block.guid);
            entity->setType(block.objectType);
            return entity;
        }
    }
}

//     Track player-on-transport state from movement blocks.
//     Consolidates near-identical logic from CREATE and MOVEMENT handlers.
//     When updateMovementInfoPos is true (MOVEMENT), movementInfo.x/y/z are set
//     to the raw canonical position when not on a resolved transport.
//     When false (CREATE), movementInfo is only set for resolved transport positions.
void EntityController::applyPlayerTransportState(const UpdateBlock& block,
                                                   const std::shared_ptr<Entity>& entity,
                                                   const glm::vec3& canonicalPos, float oCanonical,
                                                   bool updateMovementInfoPos) {
    // Reject server-pushed position corrections to near-origin on map 0.
    // The server stores a corrupted position from a faulty area-trigger
    // destination; accepting it lets heartbeats reinforce the bad save.
    auto positionIsBad = [&](float x, float y, float z) {
        return isCorruptOriginPosition(owner_.getCurrentMapId(), x, y, z);
    };

    // What the server says about the player and transports, when it changes.
    //
    // The attach below is the only way a WMO transport ever picks the player
    // up, and it is gated entirely on this flag. "The zeppelin leaves without
    // me" is either this flag never arriving or the attach being refused
    // underneath it, and neither said anything at all.
    {
        static uint32_t lastFlags = 0xFFFFFFFFu;
        if (block.moveFlags != lastFlags) {
            lastFlags = block.moveFlags;
            LOG_WARNING("Player moveFlags=0x", std::hex, block.moveFlags, std::dec,
                        " onTransport=", block.onTransport ? 1 : 0,
                        " transportGuid=0x", std::hex, block.transportGuid, std::dec);
        }
    }

    if (block.onTransport) {
        // Convert transport offset from server → canonical coordinates
        glm::vec3 serverOffset(block.transportX, block.transportY, block.transportZ);
        glm::vec3 canonicalOffset = owner_.getTransportManager()
            ? owner_.getTransportManager()->serverToTransportLocal(block.transportGuid, serverOffset)
            : core::coords::serverToCanonical(serverOffset);
        owner_.setPlayerOnTransport(block.transportGuid, canonicalOffset);
        if (owner_.getTransportManager() && owner_.getTransportManager()->getTransport(owner_.playerTransportGuidRef())) {
            auto* tr = owner_.getTransportManager()->getTransport(owner_.playerTransportGuidRef());
            glm::vec3 composed = owner_.getTransportManager()->getPlayerWorldPosition(owner_.playerTransportGuidRef(), owner_.playerTransportOffsetRef());
            const float composedYaw = !tr->isM2
                ? core::coords::normalizeAngleRad(tr->canonicalYawRad() + block.transportO)
                : oCanonical;
            entity->setPosition(composed.x, composed.y, composed.z, composedYaw);
            owner_.movementInfoRef().x = composed.x;
            owner_.movementInfoRef().y = composed.y;
            owner_.movementInfoRef().z = composed.z;
            owner_.movementInfoRef().orientation = composedYaw;
            if (!tr->isM2 && owner_.getMovementHandler()) {
                owner_.getMovementHandler()->commitTransportArrival(
                    composed, composedYaw, owner_.playerTransportGuidRef(), block.transportO);
            }
        } else {
            if (!owner_.hasPendingPlayerTransportWorldTransfer() && block.transportGuid != 0) {
                owner_.armDeferredPlayerTransportAttachment(
                    owner_.getCurrentMapId(), block.transportGuid, 0, serverOffset, block.transportO);
            }
            if (updateMovementInfoPos) {
                if (positionIsBad(canonicalPos.x, canonicalPos.y, canonicalPos.z)) {
                    LOG_WARNING("REJECTED player UPDATE_OBJECT to near-origin canonical=(",
                                canonicalPos.x, ", ", canonicalPos.y, ", ", canonicalPos.z, ")");
                } else {
                    owner_.movementInfoRef().x = canonicalPos.x;
                    owner_.movementInfoRef().y = canonicalPos.y;
                    owner_.movementInfoRef().z = canonicalPos.z;
                }
            }
        }
        LOG_INFO("Player on transport: 0x", std::hex, owner_.playerTransportGuidRef(), std::dec,
                " offset=(", owner_.playerTransportOffsetRef().x, ", ", owner_.playerTransportOffsetRef().y,
                ", ", owner_.playerTransportOffsetRef().z, ")");
    } else {
        if (updateMovementInfoPos) {
            if (positionIsBad(canonicalPos.x, canonicalPos.y, canonicalPos.z)) {
                LOG_WARNING("REJECTED player UPDATE_OBJECT to near-origin canonical=(",
                            canonicalPos.x, ", ", canonicalPos.y, ", ", canonicalPos.z, ")");
            } else {
                owner_.movementInfoRef().x = canonicalPos.x;
                owner_.movementInfoRef().y = canonicalPos.y;
                owner_.movementInfoRef().z = canonicalPos.z;
            }
        }
        // Don't clear client-detected transport boarding. The server does not know
        // about locally animated M2 trams or TaxiPathNode WMO ships until our next
        // movement heartbeat publishes the attachment.
        bool isClientAnimatedTransport = false;
        if (owner_.playerTransportGuidRef() != 0 && owner_.getTransportManager()) {
            auto* tr = owner_.getTransportManager()->getTransport(owner_.playerTransportGuidRef());
            // The same question the boarding check asks, asked the same way:
            // these three used to spell the condition out separately and a
            // rider admitted by one would be thrown off by another.
            isClientAnimatedTransport = tr && tr->carriesRiders();
        }
        if (owner_.playerTransportGuidRef() != 0 && !isClientAnimatedTransport) {
            LOG_INFO("Player left transport");
            owner_.clearPlayerTransport();
        }
    }
}

//     Apply unit fields during CREATE - sets health/power/level/flags/displayId/etc.
//     Returns true if the entity is initially dead (health=0 or DYNFLAG_DEAD).
bool EntityController::applyUnitFieldsOnCreate(const UpdateBlock& block,
                                                 std::shared_ptr<Unit>& unit,
                                                 const UnitFieldIndices& ufi) {
    bool unitInitiallyDead = false;
    for (const auto& [key, val] : block.fields) {
        // Check all specific fields BEFORE power/maxpower range checks.
        // In Classic, power indices (23-27) are adjacent to maxHealth (28),
        // and maxPower indices (29-33) are adjacent to level (34) and faction (35).
        // A range check like "key >= powerBase && key < powerBase+7" would
        // incorrectly capture maxHealth/level/faction in Classic's tight layout.
        // The events FrameXML's unit frames update on. Each carries the unit id
        // as its first argument, which is how a frame knows whether the change
        // was to the unit it is showing.
        auto emitForUnit = [&](const char* event) {
            if (!owner_.addonEventCallbackRef()) return;
            for (const auto& uid : unitEventTokens(owner_, block.guid))
                pendingEvents_.emit(event, {uid});
        };

        if (key == ufi.health) {
            unit->setHealth(val);
            emitForUnit("UNIT_HEALTH");
            if ((block.objectType == ObjectType::UNIT ||
                 block.objectType == ObjectType::PLAYER) && val == 0) {
                unitInitiallyDead = true;
            }
            if (block.guid == owner_.getPlayerGuid() && val == 0) {
                owner_.playerDeadRef() = true;
                LOG_INFO("Player logged in dead");
            }
        } else if (key == ufi.maxHealth) {
            unit->setMaxHealth(val);
            emitForUnit("UNIT_MAXHEALTH");
        }
        else if (key == ufi.level) {
            unit->setLevel(val);
            emitForUnit("UNIT_LEVEL");
        } else if (key == ufi.faction) {
            unit->setFactionTemplate(val);
            if (owner_.addonEventCallbackRef()) {
                auto uid = owner_.guidToUnitId(block.guid);
                if (!uid.empty())
                    pendingEvents_.emit("UNIT_FACTION", {uid});
            }
        }
        else if (key == ufi.flags) {
            unit->setUnitFlags(val);
            emitForUnit("UNIT_FLAGS");
            // Blizzard player/party PvP icons listen to UNIT_FACTION.
            emitForUnit("UNIT_FACTION");
        }
        else if (ufi.flags2 != 0xFFFF && key == ufi.flags2) {
            unit->setUnitFlags2(val);
        }
        else if (ufi.auraState != 0xFFFF && key == ufi.auraState) {
            unit->setAuraState(val);
        }
        else if (key == ufi.bytes0) {
            unit->setPowerType(static_cast<uint8_t>((val >> 24) & 0xFF));
            // Which bar to show at all - a druid shifting form changes it.
            emitForUnit("UNIT_DISPLAYPOWER");
        } else if (key == ufi.boundingRadius) {
            unit->setBoundingRadius(bitsToFloat(val));
        } else if (key == ufi.combatReach) {
            unit->setCombatReach(bitsToFloat(val));
        } else if (key == ufi.displayId) {
            unit->setDisplayId(val);
            if (owner_.addonEventCallbackRef()) {
                auto uid = owner_.guidToUnitId(block.guid);
                if (!uid.empty()) {
                    pendingEvents_.emit("UNIT_MODEL_CHANGED", {uid});
                    // The portrait is drawn from the display id, so a unit that
                    // changes model - a shapeshift, a polymorph, a mount -
                    // needs its portrait redrawn too. Six frames listen for
                    // this and none of them had ever heard it.
                    pendingEvents_.emit("UNIT_PORTRAIT_UPDATE", {uid});
                }
            }
        }
        else if (key == ufi.npcFlags) { unit->setNpcFlags(val); }
        // UNIT_FIELD_BYTES_1 byte 2 (vis flags): a unit created already
        // stealthed carries CREEP here; only reading it on later updates left
        // permanently stealthed creatures (Wildspawn Shadowstalker, Sneak 22766)
        // drawn opaque.
        else if (ufi.bytes1 != 0xFFFF && key == ufi.bytes1) {
            unit->setStandState(static_cast<uint8_t>(val & 0xFFu));
            const uint8_t visFlags = static_cast<uint8_t>((val >> 16) & 0xFF);
            unit->setVisibilityFlags(visFlags);
            if (block.guid == owner_.getPlayerGuid() && owner_.stealthStateCallbackRef()) {
                owner_.stealthStateCallbackRef()((visFlags & UNIT_VIS_FLAG_CREEP) != 0);
            }
        }
        else if (key == ufi.npcEmoteState) { unit->setNpcEmoteState(val); }
        else if (ufi.bytes2 != 0xFFFF && key == ufi.bytes2) {
            if (block.guid == owner_.getPlayerGuid()) {
                setPlayerShapeshiftForm(static_cast<uint8_t>((val >> 24) & 0xFF));
            }
        }
        else if (key == ufi.dynFlags) {
            unit->setDynamicFlags(val);
            if ((block.objectType == ObjectType::UNIT ||
                 block.objectType == ObjectType::PLAYER) &&
                ((val & UNIT_DYNFLAG_DEAD) != 0 || (val & UNIT_DYNFLAG_LOOTABLE) != 0)) {
                unitInitiallyDead = true;
            }
        }
        // Power/maxpower range checks AFTER all specific fields
        else if (key >= ufi.powerBase && key < ufi.powerBase + ufi.powerCount()) {
            const auto powerType = static_cast<uint8_t>(key - ufi.powerBase);
            unit->setPowerByType(powerType, val);
            if (powerType < 7) emitForUnit(kPowerEvents[powerType]);
        } else if (key >= ufi.maxPowerBase && key < ufi.maxPowerBase + ufi.powerCount()) {
            unit->setMaxPowerByType(static_cast<uint8_t>(key - ufi.maxPowerBase), val);
            if (const auto t = static_cast<uint8_t>(key - ufi.maxPowerBase); t < 7)
                emitForUnit(kMaxPowerEvents[t]);
        }
        else if (key == ufi.mountDisplayId) {
            if (block.guid == owner_.getPlayerGuid()) {
                detectPlayerMountChange(val, block.fields, /*isLiveUpdate=*/false);
            } else if (owner_.otherPlayerMountCallbackRef()) {
                owner_.otherPlayerMountCallbackRef()(block.guid, val);
            }
            unit->setMountDisplayId(val);
        }
    }
    // Initial update masks commonly omit fields whose value is zero. A dead unit
    // can therefore arrive without UNIT_FIELD_HEALTH even though its default
    // client-side health is zero; the dynamic corpse bits remain authoritative.
    if ((block.objectType == ObjectType::UNIT || block.objectType == ObjectType::PLAYER) &&
        isUnitCorpseState(unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags())) {
        unitInitiallyDead = true;
    }
    return unitInitiallyDead;
}

// Feign Death sets UNIT_DYNFLAG_DEAD and takes it away again with health
// untouched; TBC and later also set UNIT_FLAG2_FEIGN_DEATH beside it. Read as a
// death, it raised the release spirit popup, and its end a resurrection.
static bool isFeigningDeath(const Entity& entity, const Unit& unit) {
    constexpr uint32_t UNIT_FLAG2_FEIGN_DEATH = 0x1;
    const uint16_t flags2 = fieldIndex(UF::UNIT_FIELD_FLAGS_2);
    return (flags2 != 0xFFFF && (entity.getField(flags2) & UNIT_FLAG2_FEIGN_DEATH) != 0) ||
           unit.getHealth() > 0;
}

// Consolidates player-death state into one place so both the health==0 and
// dynFlags UNIT_DYNFLAG_DEAD paths share the same corpse-caching logic.
// Classic WoW does not send SMSG_DEATH_RELEASE_LOC, so this cached position
// is the primary source for canReclaimCorpse().
void EntityController::markPlayerDead(const char* source) {
    playerFeigningDeath_ = false;
    owner_.playerDeadRef() = true;
    owner_.releasedSpiritRef() = false;
    // owner_.movementInfoRef() is canonical (x=north, y=west); corpseX_/Y_ are
    // raw server coords (x=west, y=north) - swap axes.
    owner_.corpseXRef()     = owner_.movementInfoRef().y;
    owner_.corpseYRef()     = owner_.movementInfoRef().x;
    owner_.corpseZRef()     = owner_.movementInfoRef().z;
    owner_.corpseMapIdRef() = owner_.currentMapIdRef();
    owner_.corpsePositionValidRef() = true;
    owner_.latchReleaseTimer(source);
    LOG_INFO("Player died (", source, "). Corpse cached at server=(",
             owner_.corpseXRef(), ",", owner_.corpseYRef(), ",", owner_.corpseZRef(),
             ") map=", owner_.corpseMapIdRef());
}

// 3c: Apply unit fields during VALUES update - tracks health/power/display changes
//     and fires events for transitions (death, resurrect, level up, etc.).
EntityController::UnitFieldUpdateResult EntityController::applyUnitFieldsOnUpdate(
        const UpdateBlock& block, const std::shared_ptr<Entity>& entity,
        std::shared_ptr<Unit>& unit, const UnitFieldIndices& ufi) {
    UnitFieldUpdateResult result;
    result.oldDisplayId = unit->getDisplayId();
    uint32_t oldHealth = unit->getHealth();
    auto isUnitActuallyDead = [&](uint32_t hp, uint32_t maxHp, uint32_t dyn) {
        if (hp == 0 && maxHp > 0) return true;
        if ((dyn & UNIT_DYNFLAG_DEAD) != 0) {
            constexpr uint32_t kFeignFlag2 = 0x1u;
            const uint16_t f2 = fieldIndex(UF::UNIT_FIELD_FLAGS_2);
            const bool feigning = (f2 != 0xFFFF && (entity->getField(f2) & kFeignFlag2) != 0) || hp > 0;
            if (!feigning) return true;
        }
        return false;
    };
    const bool wasDeadBeforeUpdate =
        isUnitActuallyDead(oldHealth, unit->getMaxHealth(), unit->getDynamicFlags());
    const bool alreadyProneBeforeUpdate =
        isUnitAlreadyProneForDeath(unit->getDynamicFlags(),
                                   unit->getStandState(),
                                   unit->getNpcEmoteState());
    bool petExperienceChanged = false;
    bool petStatsChanged = false;
    // The unit events go out as each field is applied, so the interface hears
    // them in field order, one per changed field, as 2.4.3 fires them: a
    // druid's shift into Cat Form (mana, rage and energy in one block) is
    // UNIT_MANA, UNIT_RAGE, UNIT_ENERGY, UNIT_DISPLAYPOWER, then
    // UPDATE_SHAPESHIFT_FORM; a level-up UNIT_HEALTH, UNIT_MANA, UNIT_MAXMANA
    // (pair 13). One event for the last power of the block left the others
    // unannounced - in Cat Form the mana ticks fired only UNIT_ENERGY.
    auto unitTokens = unitEventTokens(owner_, block.guid);
    auto emitForUnit = [&](const char* event) {
        for (const auto& uid : unitTokens) pendingEvents_.emit(event, {uid});
    };
    auto dropTargetFromBlock = [&]() {
        owner_.clearTarget();
        unitTokens = unitEventTokens(owner_, block.guid);
        pendingEvents_.dropUnitToken("target");
    };
    for (const auto& [key, val] : block.fields) {
        if (key == ufi.health) {
            unit->setHealth(val);
            result.healthChanged = true;
            if (block.guid == owner_.getPlayerGuid() && val != oldHealth) {
                LOG_DEBUG("Player health from server: ", oldHealth, " -> ", val,
                          " max=", unit->getMaxHealth());
            }
            if (val == 0) {
                if (owner_.getCombatHandler() && block.guid == owner_.getCombatHandler()->getAutoAttackTargetGuid()) {
                    owner_.stopAutoAttack();
                }
                if (owner_.getCombatHandler()) owner_.getCombatHandler()->removeHostileAttacker(block.guid);
                // The target dying drops it before UNIT_HEALTH is queued so
                // Native 2.4.3's exact event sequence holds: PLAYER_TARGET_CHANGED
                // (with UnitExists("target") == nil) fires once and no trailing
                // UNIT_HEALTH("target") fires for a now-empty target slot, while
                // group/focus/pet tokens on the same unit still receive UNIT_HEALTH.
                if (oldHealth > 0 && block.guid == owner_.getTargetGuid() &&
                    block.guid != owner_.getPlayerGuid()) {
                    dropTargetFromBlock();
                }
                emitForUnit("UNIT_HEALTH");
                if (block.guid == owner_.getPlayerGuid()) {
                    markPlayerDead("health=0");
                    owner_.stopAutoAttack();
                    pendingEvents_.emit("PLAYER_DEAD", {});
                }
                if ((entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) && owner_.npcDeathCallbackRef()) {
                    // A unit already prone before this update (Permanent Feign
                    // Death 29266, UNIT_STAND_STATE_DEAD smolder such as Molten
                    // Core Core Hounds before Suicide(), or EMOTE_STATE_DEAD)
                    // stays lying in anim::DEAD instead of popping upright to
                    // replay the standing->falling DEATH animation.
                    owner_.npcDeathCallbackRef()(block.guid, alreadyProneBeforeUpdate);
                    result.npcDeathNotified = true;
                }
            } else {
                emitForUnit("UNIT_HEALTH");
                if (oldHealth == 0 && val > 0) {
                    if (block.guid == owner_.getPlayerGuid()) {
                        bool wasGhost = owner_.releasedSpiritRef();
                        owner_.playerDeadRef() = false;
                        owner_.clearReleaseTimer();
                        owner_.selfResAvailableRef() = false;
                        owner_.selfResSpellIdRef() = 0;
                        if (!wasGhost) {
                            LOG_INFO("Player resurrected!");
                            pendingEvents_.emit("PLAYER_ALIVE", {});
                        } else {
                            LOG_INFO("Player entered ghost form");
                            owner_.releasedSpiritRef() = false;
                            pendingEvents_.emit("PLAYER_UNGHOST", {});
                        }
                    }
                    if ((entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) && owner_.npcRespawnCallbackRef()) {
                        owner_.npcRespawnCallbackRef()(block.guid);
                        result.npcRespawnNotified = true;
                    }
                }
            }
        // Specific fields checked BEFORE power/maxpower range checks
        // (Classic packs maxHealth/level/faction adjacent to power indices)
        } else if (key == ufi.maxHealth) {
            unit->setMaxHealth(val);
            // A health bar redraws on UNIT_HEALTH alone; once per block.
            if (!result.healthChanged) emitForUnit("UNIT_HEALTH");
            result.healthChanged = true;
            result.maxHealthChanged = true;
            emitForUnit("UNIT_MAXHEALTH");
        }
        else if (key == ufi.bytes0) {
            uint8_t oldPT = unit->getPowerType();
            unit->setPowerType(static_cast<uint8_t>((val >> 24) & 0xFF));
            if (unit->getPowerType() != oldPT) emitForUnit("UNIT_DISPLAYPOWER");
        } else if (key == ufi.flags) {
            uint32_t oldFlags = unit->getUnitFlags();
            unit->setUnitFlags(val);
            for (const auto& uid : unitEventTokens(owner_, block.guid)) {
                pendingEvents_.emit("UNIT_FLAGS", {uid});
                if ((oldFlags ^ val) & 0x00001000u)
                    pendingEvents_.emit("UNIT_FACTION", {uid});
            }
            if (block.guid == owner_.getTargetGuid() &&
                block.guid != owner_.getPlayerGuid() &&
                (oldFlags & UNIT_FLAG_NOT_SELECTABLE) == 0 &&
                (val & UNIT_FLAG_NOT_SELECTABLE) != 0) {
                dropTargetFromBlock();
            }
            // UNIT_FIELD_FLAGS is the server's authoritative combat state. Spell-only
            // attackers do not necessarily produce SMSG_ATTACKSTOP, so retaining them
            // after this bit clears leaves the client permanently "in combat".
            if (block.guid == owner_.getPlayerGuid() &&
                (oldFlags & UNIT_FLAG_IN_COMBAT) != 0 &&
                (val & UNIT_FLAG_IN_COMBAT) == 0 && owner_.getCombatHandler()) {
                owner_.getCombatHandler()->clearHostileAttackers();
            }
            // Entering and leaving combat, which the interface names after the
            // health regeneration that stops and starts with it. Registered for
            // seven times across FrameXML and the addons and fired by nothing:
            // it is how a panel knows to lock itself, and how anything that
            // must not change mid-fight finds out the fight has started.
            if (block.guid == owner_.getPlayerGuid()) {
                const bool was = (oldFlags & UNIT_FLAG_IN_COMBAT) != 0;
                const bool now = (val & UNIT_FLAG_IN_COMBAT) != 0;
                if (was != now) {
                    pendingEvents_.emit(now ? "PLAYER_REGEN_DISABLED"
                                            : "PLAYER_REGEN_ENABLED", {});
                }
            }
            // Detect stun state change on local player
            constexpr uint32_t UNIT_FLAG_STUNNED = 0x00040000;
            if (block.guid == owner_.getPlayerGuid()) {
                bool wasStunned = (oldFlags & UNIT_FLAG_STUNNED) != 0;
                bool nowStunned = (val & UNIT_FLAG_STUNNED) != 0;
                // The server stuns the player for the logout countdown, to root them
                // in place - it sits them down in the same breath. That is a movement
                // restriction, not a stun: playing the stun animation over it leaves
                // the character slumped rather than seated. Clearing the flag is still
                // honoured, so a cancelled logout recovers.
                if (nowStunned && owner_.isLoggingOut()) {
                    nowStunned = false;
                }
                if (wasStunned != nowStunned) {
                    if (owner_.getSpellHandler()) {
                        owner_.getSpellHandler()->onPlayerStunChanged(nowStunned);
                    }
                    if (owner_.stunStateCallbackRef()) {
                        owner_.stunStateCallbackRef()(nowStunned);
                    }
                }
            }
            // Server-authoritative kneel-loot flag (corpse / chest looting).
            // Pick Pocket, Fishing, Skinning, Disenchanting, Prospecting, and
            // item containers do not set UNIT_FLAG_LOOTING.
            if (block.guid == owner_.getPlayerGuid() && owner_.lootWindowCallbackRef()) {
                const bool wasLooting = (oldFlags & UNIT_FLAG_LOOTING) != 0;
                const bool nowLooting = (val & UNIT_FLAG_LOOTING) != 0;
                if (wasLooting != nowLooting) {
                    owner_.lootWindowCallbackRef()(nowLooting);
                }
            }
        }
        else if (ufi.auraState != 0xFFFF && key == ufi.auraState) {
            const uint32_t oldAuraState = unit->getAuraState();
            unit->setAuraState(val);
            if (val != oldAuraState) {
                const uint32_t addedBits = val & ~oldAuraState;
                const bool isPlayer = (block.guid == owner_.getPlayerGuid());
                const bool isTarget = (block.guid == owner_.getTargetGuid());
                if (isPlayer || isTarget) {
                    pendingEvents_.emit("SPELL_UPDATE_USABLE", {});
                    if (addedBits != 0) {
                        std::unordered_set<std::string> announced;
                        for (uint32_t spellId : owner_.getKnownSpells()) {
                            const auto* entry = owner_.getSpellNameEntry(spellId);
                            if (!entry || (entry->attr & 0x40u) != 0) continue;
                            const uint32_t state = isPlayer ? entry->casterAuraState : entry->targetAuraState;
                            if (state == 0 || (addedBits & (1u << (state - 1))) == 0) continue;
                            if (!entry->name.empty() && announced.insert(entry->name).second)
                                pendingEvents_.emit("COMBAT_TEXT_UPDATE", {"SPELL_ACTIVE", entry->name});
                        }
                    }
                }
            }
        }
        else if (ufi.bytes1 != 0xFFFF && key == ufi.bytes1) {
            unit->setStandState(static_cast<uint8_t>(val & 0xFFu));
            const uint8_t oldVisibilityFlags = unit->getVisibilityFlags();
            const uint8_t newVisibilityFlags = static_cast<uint8_t>((val >> 16) & 0xFF);
            unit->setVisibilityFlags(newVisibilityFlags);

            if (block.guid == owner_.getPlayerGuid()) {
                const bool wasStealthed = (oldVisibilityFlags & UNIT_VIS_FLAG_CREEP) != 0;
                const bool nowStealthed = (newVisibilityFlags & UNIT_VIS_FLAG_CREEP) != 0;
                if (wasStealthed != nowStealthed) {
                    if (owner_.stealthStateCallbackRef()) {
                        owner_.stealthStateCallbackRef()(nowStealthed);
                    }
                    pendingEvents_.emit("UPDATE_STEALTH", {});
                }

                // Where the expansion keeps the form here; WotLK moved it to
                // BYTES_2 and uses this byte for the animation tier, which a
                // ghost sets to 1 - read as a form, releasing spirit paged the
                // action bar to an empty bonus bar.
                if (ufi.bytes2 == 0xFFFF) setPlayerShapeshiftForm(static_cast<uint8_t>((val >> 24) & 0xFF));
            }
        }
        else if (ufi.bytes2 != 0xFFFF && key == ufi.bytes2) {
            if (block.guid == owner_.getPlayerGuid()) {
                setPlayerShapeshiftForm(static_cast<uint8_t>((val >> 24) & 0xFF));
            }
        }
        else if (key == ufi.dynFlags) {
            uint32_t oldDyn = unit->getDynamicFlags();
            unit->setDynamicFlags(val);
            if (block.guid == owner_.getPlayerGuid()) {
                bool wasDead = (oldDyn & UNIT_DYNFLAG_DEAD) != 0;
                bool nowDead = (val & UNIT_DYNFLAG_DEAD) != 0;
                if (!wasDead && nowDead && isFeigningDeath(*entity, *unit)) {
                    playerFeigningDeath_ = true;
                    owner_.stopAutoAttack();
                } else if (wasDead && !nowDead && playerFeigningDeath_) {
                    playerFeigningDeath_ = false;
                } else if (!wasDead && nowDead) {
                    markPlayerDead("dynFlags");
                    // And tell the interface, which the health=0 path did and
                    // this one did not. The server marks a death either way -
                    // sometimes by dropping health to zero, sometimes by
                    // setting UNIT_DYNFLAG_DEAD, and not always both - and only
                    // the health path fired PLAYER_DEAD. When death came by the
                    // flag alone, the player was dead in every internal sense
                    // (could not attack, health read zero) but the interface
                    // never heard it: no release-spirit popup, until the server
                    // gave up waiting and pulled the corpse to the graveyard.
                    // FrameXML guards the popup on its own visibility, so a
                    // second PLAYER_DEAD from the health path is harmless.
                    owner_.stopAutoAttack();
                    pendingEvents_.emit("PLAYER_DEAD", {});
                    if (!result.npcDeathNotified && owner_.npcDeathCallbackRef()) {
                        owner_.npcDeathCallbackRef()(block.guid, alreadyProneBeforeUpdate);
                        result.npcDeathNotified = true;
                    }
                } else if (unitDynDeadClearIsRespawn(oldDyn, val, unit->getHealth(), unit->getMaxHealth())) {
                    owner_.playerDeadRef() = false;
                    owner_.releasedSpiritRef() = false;
                    owner_.clearReleaseTimer();
                    owner_.selfResAvailableRef() = false;
                    owner_.selfResSpellIdRef() = 0;
                    LOG_INFO("Player resurrected (dynamic flags)");
                    // The other side of the same signal. PLAYER_ALIVE is what
                    // hides the death popup and restores the interface, and
                    // firing PLAYER_DEAD without ever firing this left the
                    // popup up through a resurrection that came by the flag.
                    pendingEvents_.emit("PLAYER_ALIVE", {});
                }
            } else if (entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) {
                bool wasDead = (oldDyn & UNIT_DYNFLAG_DEAD) != 0;
                bool nowDead = (val & UNIT_DYNFLAG_DEAD) != 0;
                if (!wasDead && nowDead) {
                    if (!result.npcDeathNotified && owner_.npcDeathCallbackRef()) {
                        owner_.npcDeathCallbackRef()(block.guid, alreadyProneBeforeUpdate);
                        result.npcDeathNotified = true;
                    }
                } else if (unitDynDeadClearIsRespawn(oldDyn, val, unit->getHealth(), unit->getMaxHealth())) {
                    if (!result.npcRespawnNotified && owner_.npcRespawnCallbackRef()) {
                        owner_.npcRespawnCallbackRef()(block.guid);
                        result.npcRespawnNotified = true;
                    }
                }
            }
        } else if (ufi.flags2 != 0xFFFF && key == ufi.flags2) {
            const bool wasMirror = unit->isMirrorImage();
            const bool nowMirror = (val & Unit::kUnitFlag2MirrorImage) != 0;
            if (!wasMirror && nowMirror) result.mirrorImageGained = true;
            else if (wasMirror && !nowMirror) result.mirrorImageLost = true;
            unit->setUnitFlags2(val);
        } else if (key == ufi.level) {
            uint32_t oldLvl = unit->getLevel();
            unit->setLevel(val);
            if (val != oldLvl) {
                auto uid = owner_.guidToUnitId(block.guid);
                if (!uid.empty())
                    pendingEvents_.emit("UNIT_LEVEL", {uid});
            }
            if (block.guid != owner_.getPlayerGuid() &&
                entity->getType() == ObjectType::PLAYER &&
                val > oldLvl && oldLvl > 0 &&
                owner_.otherPlayerLevelUpCallbackRef()) {
                owner_.otherPlayerLevelUpCallbackRef()(block.guid, val);
            }
        }
        else if (key == ufi.faction) {
            const uint32_t oldFt = unit->getFactionTemplate();
            unit->setFactionTemplate(val);
            if (block.guid == owner_.getPlayerGuid()) {
                owner_.notePlayerFactionTemplate(val);
                if (val != oldFt) {
                    pendingEvents_.emit("UNIT_FACTION", {"player"});
                    if (owner_.getTargetGuid() != 0)
                        pendingEvents_.emit("UNIT_FACTION", {"target"});
                }
            } else {
                unit->setHostile(owner_.isUnitHostileToPlayer(*unit));
                if (val != oldFt) {
                    auto uid = owner_.guidToUnitId(block.guid);
                    if (!uid.empty())
                        pendingEvents_.emit("UNIT_FACTION", {uid});
                }
            }
        } else if (key == ufi.boundingRadius) {
            unit->setBoundingRadius(bitsToFloat(val));
        } else if (key == ufi.combatReach) {
            unit->setCombatReach(bitsToFloat(val));
        } else if (key == ufi.displayId) {
            if (val != unit->getDisplayId()) {
                unit->setDisplayId(val);
                result.displayIdChanged = true;
            }
        } else if (key == ufi.mountDisplayId) {
            if (block.guid == owner_.getPlayerGuid()) {
                detectPlayerMountChange(val, block.fields, /*isLiveUpdate=*/true);
            } else {
                const uint32_t oldMount = unit->getMountDisplayId();
                if (val != oldMount && owner_.otherPlayerMountCallbackRef()) {
                    owner_.otherPlayerMountCallbackRef()(block.guid, val);
                }
                if (oldMount == 0 && val != 0 && owner_.mountPoofCallbackRef()) {
                    owner_.mountPoofCallbackRef()(block.guid);
                }
            }
            unit->setMountDisplayId(val);
        } else if (ufi.attackPower != 0xFFFF && key == ufi.attackPower &&
                   block.guid == owner_.petGuidRef()) {
            owner_.petAttackPowerRef() = static_cast<int32_t>(val);
            petStatsChanged = true;
            pendingEvents_.emit("UNIT_ATTACK_POWER", {"pet"});
            pendingEvents_.emit("UNIT_ATTACK", {"pet"});
        } else if (((ufi.attackPowerMods != 0xFFFF && key == ufi.attackPowerMods) ||
                    (ufi.attackPowerMult != 0xFFFF && key == ufi.attackPowerMult)) &&
                   block.guid == owner_.petGuidRef()) {
            petStatsChanged = true;
            pendingEvents_.emit("UNIT_ATTACK_POWER", {"pet"});
            pendingEvents_.emit("UNIT_ATTACK", {"pet"});
        } else if (ufi.minDamage != 0xFFFF && key == ufi.minDamage &&
                   block.guid == owner_.petGuidRef()) {
            // A float, sent as its bits like every other float field.
            std::memcpy(&owner_.petMinDamageRef(), &val, 4);
            petStatsChanged = true;
            pendingEvents_.emit("UNIT_DAMAGE", {"pet"});
        } else if (ufi.maxDamage != 0xFFFF && key == ufi.maxDamage &&
                   block.guid == owner_.petGuidRef()) {
            std::memcpy(&owner_.petMaxDamageRef(), &val, 4);
            petStatsChanged = true;
            pendingEvents_.emit("UNIT_DAMAGE", {"pet"});
        } else if (ufi.baseAttackTime != 0xFFFF &&
                   (key == ufi.baseAttackTime || key == ufi.baseAttackTime + 1) &&
                   block.guid == owner_.petGuidRef()) {
            petStatsChanged = true;
            pendingEvents_.emit("UNIT_ATTACK_SPEED", {"pet"});
        } else if (ufi.stat0 != 0xFFFF && key >= ufi.stat0 && key < ufi.stat0 + 5 &&
                   block.guid == owner_.petGuidRef()) {
            // The pet's own five, not the player's. The paperdoll's pet tab
            // reads them through UnitStat("pet"), which used to answer from the
            // player - so a hunter's pet listed its owner's Strength.
            owner_.petStatsRef()[key - ufi.stat0] = static_cast<int32_t>(val);
            petStatsChanged = true;
        } else if (ufi.resistances != 0xFFFF && key >= ufi.resistances &&
                   key < ufi.resistances + 7 && block.guid == owner_.petGuidRef()) {
            // Armor is index zero and the six schools follow it, the same shape
            // as the player's.
            owner_.petResistancesRef()[key - ufi.resistances] = static_cast<int32_t>(val);
            petStatsChanged = true;
            if (key == ufi.resistances) pendingEvents_.emit("UNIT_DEFENSE", {"pet"});
        } else if (ufi.petXp != 0xFFFF && key == ufi.petXp &&
                   block.guid == owner_.petGuidRef()) {
            // Only the player's own pet. Every unit carries these fields and
            // only one of them has an experience bar to draw.
            if (owner_.petExperienceRef() != val) {
                owner_.petExperienceRef() = val;
                petExperienceChanged = true;
            }
        } else if (ufi.petNextLevelXp != 0xFFFF && key == ufi.petNextLevelXp &&
                   block.guid == owner_.petGuidRef()) {
            if (owner_.petNextLevelExpRef() != val) {
                owner_.petNextLevelExpRef() = val;
                petExperienceChanged = true;
            }
        } else if (ufi.petTrainingPoints != 0xFFFF && key == ufi.petTrainingPoints &&
                   block.guid == owner_.petGuidRef()) {
            pendingEvents_.emit("UNIT_PET_TRAINING_POINTS", {});
        } else if (key == ufi.npcFlags) { unit->setNpcFlags(val); }
        else if (key == ufi.npcEmoteState) {
            uint32_t oldEmote = unit->getNpcEmoteState();
            unit->setNpcEmoteState(val);
            // Fire emote animation callback so entity_spawner can update the NPC's idle anim
            if (val != oldEmote) {
                uint32_t animId = val != 0 ? rendering::AnimationController::getEmoteAnimByEmotesId(val) : 0;
                if (val == 0 || animId != 0) {
                    // UNIT_NPC_EMOTESTATE is persistent by definition - a zero
                    // here genuinely clears the state loop.
                    owner_.playServerEmote(block.guid, animId, /*isState=*/true, val);
                } else {
                    LOG_DEBUG("UNIT_NPC_EMOTESTATE emoteId=", val, " had no Emotes.dbc animation mapping");
                }
            }
        }
        // Power/maxpower range checks AFTER all specific fields
        else if (key >= ufi.powerBase && key < ufi.powerBase + ufi.powerCount()) {
            const auto powerType = static_cast<uint8_t>(key - ufi.powerBase);
            unit->setPowerByType(powerType, val);
            result.powerChanged = true;
            if (powerType < 7) emitForUnit(kPowerEvents[powerType]);
        } else if (key >= ufi.maxPowerBase && key < ufi.maxPowerBase + ufi.powerCount()) {
            const auto powerType = static_cast<uint8_t>(key - ufi.maxPowerBase);
            unit->setMaxPowerByType(powerType, val);
            result.powerChanged = true;
            if (powerType < 7) emitForUnit(kMaxPowerEvents[powerType]);
        }
    }

    if (!wasDeadBeforeUpdate && !isClassicLikeExpansion() &&
        (entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) &&
        isUnitActuallyDead(unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags())) {
        if (auto* ch = owner_.getCombatHandler()) {
            const bool isTotem = entity->getType() == ObjectType::UNIT &&
                                 unit->getEntry() != 0 &&
                                 getCreatureType(unit->getEntry()) == 11u;
            const auto args = ch->buildDeathCombatLogArgs(block.guid, isTotem);
            if (!args.empty()) {
                pendingEvents_.emit("COMBAT_LOG_EVENT_UNFILTERED", args);
                pendingEvents_.emit("COMBAT_LOG_EVENT", args);
            }
        }
    }

    // No UNIT_POWER: that generic event is Cataclysm's, and 2.4.3 never fires
    // it (pair 13, registered by a probe addon).
    // ACTIONBAR_UPDATE_USABLE comes from SpellHandler::updateTimers, only when
    // a button's answer changed.
    if (result.powerChanged && block.guid == owner_.getPlayerGuid())
        pendingEvents_.emit("SPELL_UPDATE_USABLE", {});

    // Fire player health callback for wounded-idle animation
    if (result.healthChanged && block.guid == owner_.getPlayerGuid() && owner_.playerHealthCallbackRef()) {
        owner_.playerHealthCallbackRef()(unit->getHealth(), unit->getMaxHealth());
    }

    // The pet frame's experience bar reads GetPetExperience and redraws on
    // this; without it the bar was filled once when the pet was summoned and
    // never moved again.
    if (petExperienceChanged && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("UNIT_PET_EXPERIENCE", {"pet"});
    }
    // The pet tab redraws its stat block on these, named for the pet.
    if (petStatsChanged && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("UNIT_STATS", {"pet"});
        owner_.addonEventCallbackRef()("UNIT_RESISTANCES", {"pet"});
    }

    return result;
}

//     Apply player stat fields (XP, coinage, combat stats, etc.).
//     Shared between CREATE and VALUES - isCreate controls event firing differences.
bool EntityController::applyPlayerStatFields(const FlatFieldMap& fields,
                                               const PlayerFieldIndices& pfi,
                                               bool isCreate) {
    bool slotsChanged = false;
    // Whether anything the character sheet prints actually moved. The sheet
    // refreshes on events, not on a timer, so a stat that changes without one
    // being fired leaves the panel showing the old number until something else
    // happens to redraw it.
    bool statsChanged = false;
    bool ratingsChanged = false;
    bool powerChanged = false;
    bool rangedPowerChanged = false;
    bool damageChanged = false;
    bool rangedDamageChanged = false;
    bool attackSpeedChanged = false;
    bool defenseChanged = false;
    bool resistancesChanged = false;
    bool spellBonusChanged = false;
    for (const auto& [key, val] : fields) {
        if (key == pfi.xp) {
            owner_.playerXpRef() = val;
            if (!isCreate) {
                LOG_DEBUG("XP updated: ", val);
                pendingEvents_.emit("PLAYER_XP_UPDATE", {std::to_string(val)});
            }
        }
        else if (key == pfi.nextXp) {
            owner_.playerNextLevelXpRef() = val;
            if (!isCreate) LOG_DEBUG("Next level XP updated: ", val);
        }
        else if (pfi.restedXp != 0xFFFF && key == pfi.restedXp) {
            owner_.playerRestedXpRef() = val;
            if (!isCreate) pendingEvents_.emit("UPDATE_EXHAUSTION", {});
        }
        else if (key == pfi.level) {
            owner_.serverPlayerLevelRef() = val;
            if (!isCreate) LOG_DEBUG("Level updated: ", val);
            for (auto& ch : owner_.charactersRef()) {
                if (ch.guid == owner_.getPlayerGuid()) { ch.level = val; break; }
            }
        }
        else if (pfi.characterPoints1 != 0xFFFF && key == pfi.characterPoints1) {
            if (auto* spells = owner_.getSpellHandler()) spells->setCharacterPointsField(val);
        }
        else if (pfi.selfResSpell != 0xFFFF && key == pfi.selfResSpell) {
            owner_.selfResSpellIdRef() = val;
            LOG_DEBUG("PLAYER_SELF_RES_SPELL ", isCreate ? "from create: " : "updated: ", val);
        }
        else if (key == pfi.coinage) {
            uint64_t oldMoney = owner_.playerMoneyCopperRef();
            owner_.playerMoneyCopperRef() = val;
            LOG_DEBUG("Money ", isCreate ? "set from update fields: " : "updated via VALUES: ", val, " copper");
            if (val != oldMoney) {
                // The original refreshes an open trainer (affordability) just
                // before PLAYER_MONEY.
                if (owner_.isTrainerWindowOpen()) pendingEvents_.emit("TRAINER_UPDATE", {});
                pendingEvents_.emit("PLAYER_MONEY", {});
            }
        }
        else if (pfi.honor != 0xFFFF && key == pfi.honor) {
            owner_.playerHonorPointsRef() = val;
            LOG_DEBUG("Honor points ", isCreate ? "from update fields: " : "updated: ", val);
        }
        else if (pfi.arena != 0xFFFF && key == pfi.arena) {
            owner_.playerArenaPointsRef() = val;
            LOG_DEBUG("Arena points ", isCreate ? "from update fields: " : "updated: ", val);
        }
        else if (pfi.armor != 0xFFFF && key == pfi.armor) {
            const int32_t armorVal = static_cast<int32_t>(val);
            if (owner_.playerArmorRatingRef() != armorVal) {
                resistancesChanged = true;
                defenseChanged = true;
            }
            owner_.playerArmorRatingRef() = armorVal;
            if (isCreate) LOG_DEBUG("Armor rating from update fields: ", owner_.playerArmorRatingRef());
        }
        else if (pfi.armor != 0xFFFF && key > pfi.armor && key <= pfi.armor + 6) {
            const int32_t resVal = static_cast<int32_t>(val);
            // Armor is the first of the seven - pfi.armor is
            // UNIT_FIELD_RESISTANCES and the six schools follow it - which is
            // why one event covers the block.
            if (owner_.playerResistancesArr()[key - pfi.armor - 1] != resVal) resistancesChanged = true;
            owner_.playerResistancesArr()[key - pfi.armor - 1] = resVal;
        }
        else if (pfi.pBytes2 != 0xFFFF && key == pfi.pBytes2) {
            uint8_t bankBagSlots = static_cast<uint8_t>((val >> 16) & 0xFF);
            owner_.inventoryRef().setPurchasedBankBagSlots(bankBagSlots);
            // Byte 3 is the XP rest state (1 rested, 2 normal), not whether
            // the player is resting - that is PLAYER_FLAGS 0x20, read below.
            if (isCreate) {
                LOG_DEBUG("PLAYER_BYTES_2 (CREATE): raw=0x", std::hex, val, std::dec,
                           " bankBagSlots=", static_cast<int>(bankBagSlots));
            } else {
                // Byte 0 (bits 0-7): facial hair / piercings
                uint8_t facialHair = static_cast<uint8_t>(val & 0xFF);
                for (auto& ch : owner_.charactersRef()) {
                    if (ch.guid == owner_.getPlayerGuid()) { ch.facialFeatures = facialHair; break; }
                }
                LOG_DEBUG("PLAYER_BYTES_2 (VALUES): raw=0x", std::hex, val, std::dec,
                           " bankBagSlots=", static_cast<int>(bankBagSlots),
                           " facial=", static_cast<int>(facialHair));
                if (owner_.appearanceChangedCallbackRef())
                    owner_.appearanceChangedCallbackRef()();
                if (owner_.playerModelRebuildCallbackRef())
                    owner_.playerModelRebuildCallbackRef()();
            }
        }
        else if (pfi.pBytes3 != 0xFFFF && key == pfi.pBytes3) {
            const uint16_t prevDrunk = owner_.getPlayerDrunkValue();
            const auto pb3 = decodePlayerBytes3(val);
            owner_.playerDrunkValueRef() = pb3.drunkValue;
            owner_.playerDrunkStateRef() = pb3.drunkState;
            owner_.playerArenaFactionRef() = pb3.arenaFaction;
            owner_.applyIntoxication(pb3.intoxication);
            if (!isCreate && prevDrunk != pb3.drunkValue && owner_.getTargetGuid() != 0) {
                owner_.fireAddonEvent("UNIT_LEVEL", {"target"});
            }
            LOG_DEBUG("PLAYER_BYTES_3 ", isCreate ? "(CREATE): " : "(VALUES): ",
                      "raw=0x", std::hex, val, std::dec,
                      " gender=", static_cast<int>(pb3.gender),
                      " drunk=", pb3.drunkValue,
                      " state=", static_cast<int>(pb3.drunkState),
                      " arenaFaction=", static_cast<int>(pb3.arenaFaction));
        }
        else if (pfi.chosenTitle != 0xFFFF && key == pfi.chosenTitle) {
            owner_.chosenTitleBitRef() = static_cast<int32_t>(val);
            LOG_DEBUG("PLAYER_CHOSEN_TITLE ", isCreate ? "from update fields: " : "updated: ",
                      owner_.chosenTitleBitRef());
        }
        else if (pfi.watchedFaction != 0xFFFF && key == pfi.watchedFaction) {
            const int32_t repListId = static_cast<int32_t>(val);
            const uint32_t newFactionId = (repListId >= 0)
                ? owner_.getFactionIdByRepListId(static_cast<uint32_t>(repListId))
                : 0u;
            if (owner_.watchedFactionIdRef() != newFactionId) {
                owner_.watchedFactionIdRef() = newFactionId;
                pendingEvents_.emit("UPDATE_FACTION", {});
            }
            LOG_DEBUG("PLAYER_FIELD_WATCHED_FACTION_INDEX ", isCreate ? "(CREATE): " : "(VALUES): ",
                      "repListId=", repListId, " factionId=", newFactionId);
        }
        else if (pfi.knownTitles != 0xFFFF && (key == pfi.knownTitles || key == pfi.knownTitles + 1)) {
            const uint32_t wordIdx = static_cast<uint32_t>(key - pfi.knownTitles);
            if (syncKnownTitleBitsWord(owner_.knownTitleBitsRef(), wordIdx, val)) {
                pendingEvents_.emit("KNOWN_TITLES_UPDATE", {});
            }
            LOG_DEBUG("PLAYER__FIELD_KNOWN_TITLES[", wordIdx, "] ",
                      isCreate ? "(CREATE): " : "(VALUES): ",
                      "mask=0x", std::hex, val, std::dec,
                      " knownCount=", owner_.knownTitleBitsRef().size());
        }
        // VALUES-only fields: PLAYER_BYTES (appearance) and PLAYER_FLAGS (ghost state)
        else if (!isCreate && pfi.pBytes != 0xFFFF && key == pfi.pBytes) {
            // PLAYER_BYTES changed (barber shop, polymorph, etc.)
            for (auto& ch : owner_.charactersRef()) {
                if (ch.guid == owner_.getPlayerGuid()) { ch.appearanceBytes = val; break; }
            }
            if (owner_.appearanceChangedCallbackRef())
                owner_.appearanceChangedCallbackRef()();
            if (owner_.playerModelRebuildCallbackRef())
                owner_.playerModelRebuildCallbackRef()();
        }
        else if (key == pfi.playerFlags) {
          // Resting is read on create as well as on change, because a player
          // who logs in inside an inn is already resting and there is no later
          // transition to notice. The ghost handling below stays on updates
          // only: it drives release and resurrection, which are transitions.
          constexpr uint32_t PLAYER_FLAGS_RESTING = 0x00000020;
          const bool nowResting = (val & PLAYER_FLAGS_RESTING) != 0;
          if (nowResting != owner_.isRestingRef()) {
              owner_.isRestingRef() = nowResting;
              pendingEvents_.emit("PLAYER_UPDATE_RESTING", {});
          }
          // Away and busy: the original prints its AFK/DND lines when these
          // move, not when the command is typed.
          owner_.onAwayFlags((val & 0x02u) != 0, (val & 0x04u) != 0, !isCreate);
          // The helm and cloak switches, which the realm keeps and this client
          // never read back. Both are set by CMSG_SHOWING_HELM/CLOAK and come
          // home in PLAYER_FLAGS, so the realm had them right the whole time -
          // helmVisible_ simply started true every session and was written by
          // nothing but the toggle. Hide the helm, log out, and it was back.
          //
          // On create as well as on change, for the reason resting is: the
          // flags arrive with the player and there is no later transition.
          //
          // The flag says *hide*, so it is inverted here.
          {
            constexpr uint32_t PLAYER_FLAGS_HIDE_HELM  = 0x00000400;
            constexpr uint32_t PLAYER_FLAGS_HIDE_CLOAK = 0x00000800;
            const bool helm  = (val & PLAYER_FLAGS_HIDE_HELM) == 0;
            const bool cloak = (val & PLAYER_FLAGS_HIDE_CLOAK) == 0;
            if (helm != owner_.helmVisibleRef() || cloak != owner_.cloakVisibleRef()) {
                owner_.helmVisibleRef() = helm;
                owner_.cloakVisibleRef() = cloak;
                // The same rebuild the toggle asks for: the flag on its own
                // changes nothing on screen, and the hair under a helm has to
                // come back with it.
                owner_.markOnlineEquipmentDirty();
                LOG_INFO("PLAYER_FLAGS: helm ", helm ? "shown" : "hidden",
                         ", cloak ", cloak ? "shown" : "hidden");
            }
          }
          {
            // Not gated on !isCreate, and that is the whole of a bug: logging
            // in already dead delivers the player as a CREATE block, so the
            // ghost flag it carries was never read. releasedSpirit_ stayed
            // false, canReclaimCorpse refused, and a player who logged in
            // standing on their own corpse could not take it back - the one
            // case where the flag arrives without a transition to notice.
            constexpr uint32_t PLAYER_FLAGS_GHOST = 0x00000010;
            bool wasGhost = owner_.releasedSpiritRef();
            bool nowGhost = (val & PLAYER_FLAGS_GHOST) != 0;
            if (!wasGhost && nowGhost) {
                owner_.releasedSpiritRef() = true;
                owner_.clearReleaseTimer();
                LOG_INFO("Player entered ghost form (PLAYER_FLAGS)");
            } else if (wasGhost && !nowGhost) {
                owner_.releasedSpiritRef() = false;
                owner_.playerDeadRef() = false;
                owner_.clearReleaseTimer();
                owner_.repopPendingRef() = false;
                owner_.resurrectPendingRef() = false;
                owner_.selfResAvailableRef() = false;
                owner_.selfResSpellIdRef() = 0;
                owner_.corpseMapIdRef() = 0;  // corpse reclaimed
                owner_.corpsePositionValidRef() = false;
                owner_.corpseGuidRef() = 0;
                owner_.corpseReclaimAvailableMsRef() = 0;
                LOG_INFO("Player resurrected (PLAYER_FLAGS ghost cleared)");
                pendingEvents_.emit("PLAYER_ALIVE", {});
            }
            // Which unit's flags, because that is the only thing the
            // handlers do with it: TargetFrame compares arg1 against its
            // own unit before redrawing the away and busy markers, so an
            // absent one matched no frame and none of them ever redrew.
            // The event only where something changed. A create block is the
            // interface being told what is, not what moved, and every frame
            // reads the current values when it is built.
            if (!isCreate) pendingEvents_.emit("PLAYER_FLAGS_CHANGED", {"player"});
          }
        }
        else if (pfi.meleeAP  != 0xFFFF && key == pfi.meleeAP)  {
            const int32_t ap = static_cast<int32_t>(val);
            if (owner_.playerMeleeAPRef() != ap) powerChanged = true;
            owner_.playerMeleeAPRef() = ap;
        }
        else if (pfi.meleeAPMods != 0xFFFF && key == pfi.meleeAPMods) {
            const int32_t pos = static_cast<int16_t>(val & 0xFFFFu);
            const int32_t neg = static_cast<int16_t>((val >> 16) & 0xFFFFu);
            if (owner_.playerMeleeAPPosRef() != pos || owner_.playerMeleeAPNegRef() != neg) {
                powerChanged = true;
            }
            owner_.playerMeleeAPPosRef() = pos;
            owner_.playerMeleeAPNegRef() = neg;
        }
        else if (pfi.meleeAPMult != 0xFFFF && key == pfi.meleeAPMult) {
            float mult = 0.0f;
            std::memcpy(&mult, &val, 4);
            if (owner_.playerMeleeAPMultRef() != mult) powerChanged = true;
            owner_.playerMeleeAPMultRef() = mult;
        }
        else if (pfi.rangedAP != 0xFFFF && key == pfi.rangedAP) {
            const int32_t ap = static_cast<int32_t>(val);
            // Its own flag, because its own event is the one that lands.
            if (owner_.playerRangedAPRef() != ap) rangedPowerChanged = true;
            owner_.playerRangedAPRef() = ap;
        }
        else if (pfi.rangedAPMods != 0xFFFF && key == pfi.rangedAPMods) {
            const int32_t pos = static_cast<int16_t>(val & 0xFFFFu);
            const int32_t neg = static_cast<int16_t>((val >> 16) & 0xFFFFu);
            if (owner_.playerRangedAPPosRef() != pos || owner_.playerRangedAPNegRef() != neg) {
                rangedPowerChanged = true;
            }
            owner_.playerRangedAPPosRef() = pos;
            owner_.playerRangedAPNegRef() = neg;
        }
        else if (pfi.rangedAPMult != 0xFFFF && key == pfi.rangedAPMult) {
            float mult = 0.0f;
            std::memcpy(&mult, &val, 4);
            if (owner_.playerRangedAPMultRef() != mult) rangedPowerChanged = true;
            owner_.playerRangedAPMultRef() = mult;
        }
        else if ((pfi.minDamage != 0xFFFF && (key == pfi.minDamage || key == pfi.minDamage + 2 || key == pfi.minDamage + 3)) ||
                 (pfi.maxDamage != 0xFFFF && key == pfi.maxDamage)) {
            damageChanged = true;
        }
        else if ((pfi.minRangedDamage != 0xFFFF && key == pfi.minRangedDamage) ||
                 (pfi.maxRangedDamage != 0xFFFF && key == pfi.maxRangedDamage)) {
            rangedDamageChanged = true;
        }
        else if ((pfi.baseAttackTime != 0xFFFF && (key == pfi.baseAttackTime || key == pfi.baseAttackTime + 1)) ||
                 (pfi.rangedAttackTime != 0xFFFF && key == pfi.rangedAttackTime)) {
            attackSpeedChanged = true;
        }
        else if (pfi.spDmg1   != 0xFFFF && key >= pfi.spDmg1 && key < pfi.spDmg1 + 7) {
            const int32_t dmgVal = static_cast<int32_t>(val);
            if (owner_.playerSpellDmgBonusArr()[key - pfi.spDmg1] != dmgVal)
                spellBonusChanged = true;
            owner_.playerSpellDmgBonusArr()[key - pfi.spDmg1] = dmgVal;
        }
        else if (pfi.healBonus != 0xFFFF && key == pfi.healBonus) {
            const int32_t healVal = static_cast<int32_t>(val);
            if (owner_.playerHealBonusRef() != healVal) spellBonusChanged = true;
            owner_.playerHealBonusRef() = healVal;
        }
        // Percentage stats are stored as IEEE 754 floats packed into uint32 update fields.
        // memcpy reinterprets the bits; clamp to [0..100] to guard against NaN/Inf from
        // corrupted packets reaching the UI (display-only, no gameplay logic depends on these).
        // Points, not a percentage, so read straight rather than through the
        // float reinterpretation the lines below need.
        // Mana regen per second, sent already computed by the server (spirit,
        // intellect, mp5 from gear and any while-casting talent are all folded
        // in) as float bits, one figure while not casting and one during the
        // five-second rule. A change refreshes the stat panel like any stat.
        else if (pfi.manaRegen != 0xFFFF && key == pfi.manaRegen) {
            float mr; std::memcpy(&mr, &val, 4);
            if (owner_.playerManaRegenRef() != mr) statsChanged = true;
            owner_.playerManaRegenRef() = mr;
        }
        else if (pfi.manaRegenCasting != 0xFFFF && key == pfi.manaRegenCasting) {
            float mr; std::memcpy(&mr, &val, 4);
            if (owner_.playerManaRegenCastingRef() != mr) statsChanged = true;
            owner_.playerManaRegenCastingRef() = mr;
        }
        else if (pfi.expertise != 0xFFFF && key == pfi.expertise) { owner_.playerExpertiseRef() = static_cast<int32_t>(val); }
        else if (pfi.offhandExpertise != 0xFFFF && key == pfi.offhandExpertise) { owner_.playerOffhandExpertiseRef() = static_cast<int32_t>(val); }
        else if (pfi.blockPct != 0xFFFF && key == pfi.blockPct) { std::memcpy(&owner_.playerBlockPctRef(), &val, 4); owner_.playerBlockPctRef() = std::clamp(owner_.playerBlockPctRef(), 0.0f, 100.0f); }
        else if (pfi.dodgePct != 0xFFFF && key == pfi.dodgePct) { std::memcpy(&owner_.playerDodgePctRef(), &val, 4); owner_.playerDodgePctRef() = std::clamp(owner_.playerDodgePctRef(), 0.0f, 100.0f); }
        else if (pfi.parryPct != 0xFFFF && key == pfi.parryPct) { std::memcpy(&owner_.playerParryPctRef(), &val, 4); owner_.playerParryPctRef() = std::clamp(owner_.playerParryPctRef(), 0.0f, 100.0f); }
        else if (pfi.critPct  != 0xFFFF && key == pfi.critPct)  { std::memcpy(&owner_.playerCritPctRef(),  &val, 4); owner_.playerCritPctRef()  = std::clamp(owner_.playerCritPctRef(),  0.0f, 100.0f); }
        else if (pfi.rangedCritPct != 0xFFFF && key == pfi.rangedCritPct) { std::memcpy(&owner_.playerRangedCritPctRef(), &val, 4); owner_.playerRangedCritPctRef() = std::clamp(owner_.playerRangedCritPctRef(), 0.0f, 100.0f); }
        else if (pfi.sCrit1   != 0xFFFF && key >= pfi.sCrit1 && key < pfi.sCrit1 + 7) {
            std::memcpy(&owner_.playerSpellCritPctArr()[key - pfi.sCrit1], &val, 4);
        }
        else if (pfi.rating1  != 0xFFFF && key >= pfi.rating1 && key < pfi.rating1 + 25) {
            const int32_t r = static_cast<int32_t>(val);
            if (owner_.playerCombatRatingsRef()[key - pfi.rating1] != r) {
                ratingsChanged = true;
                if (key - pfi.rating1 == 1) defenseChanged = true;
            }
            owner_.playerCombatRatingsRef()[key - pfi.rating1] = r;
        }
        else {
            for (int si = 0; si < 5; ++si) {
                if (pfi.stats[si] != 0xFFFF && key == pfi.stats[si]) {
                    const int32_t sv = static_cast<int32_t>(val);
                    if (owner_.playerStatsArr()[si] != sv) statsChanged = true;
                    owner_.playerStatsArr()[si] = sv;
                    break;
                }
            }
        }
        // Do not synthesize quest-log entries from raw update-field slots.
        // Slot layouts differ on some classic-family realms and can produce
        // phantom "already accepted" quests that block quest acceptance.
    }
    if (owner_.applyInventoryFields(fields)) slotsChanged = true;

    // Announced only on an update, never on the create block: at create the
    // sheet has not been built yet, and every field looks like a change.
    //
    // PaperDollFrame listens for these and calls PaperDollFrame_UpdateStats
    // from each. Without them the panels were filled once at login and then
    // never again - a new weapon or a stat buff left the old numbers on screen
    // with nothing to say they were stale.
    if (!isCreate) {
        if (statsChanged)   pendingEvents_.emit("UNIT_STATS", {"player"});
        if (ratingsChanged) pendingEvents_.emit("COMBAT_RATING_UPDATE", {});
        if (powerChanged)   pendingEvents_.emit("UNIT_ATTACK_POWER", {"player"});
        // The ranged half separately, because the two are not
        // interchangeable to the sheet. PaperDollFrame registers
        // UNIT_ATTACK_POWER and then handles it nowhere - it is absent from
        // the branch that calls PaperDollFrame_UpdateStats and from every
        // other branch in the file, in this FrameXML and in the pet one. So
        // sending it for a ranged change refreshed nothing at all: a hunter
        // could gain or lose ranged attack power and the character sheet went
        // on showing the old number.
        //
        // UNIT_RANGED_ATTACK_POWER is in that branch, and is what the value
        // actually changed, so it is both the effective event and the true
        // one.
        if (rangedPowerChanged) {
            pendingEvents_.emit("UNIT_RANGED_ATTACK_POWER", {"player"});
        }
        if (damageChanged)       pendingEvents_.emit("UNIT_DAMAGE", {"player"});
        if (rangedDamageChanged) pendingEvents_.emit("UNIT_RANGEDDAMAGE", {"player"});
        if (attackSpeedChanged)  pendingEvents_.emit("UNIT_ATTACK_SPEED", {"player"});
        if (damageChanged || attackSpeedChanged || powerChanged || rangedPowerChanged || slotsChanged) {
            pendingEvents_.emit("UNIT_ATTACK", {"player"});
        }
        if (defenseChanged)      pendingEvents_.emit("UNIT_DEFENSE", {"player"});
        // Armor with the six resistances behind it, and the spell power and
        // healing bonus. The paperdoll refreshes its resistance panel from
        // UNIT_RESISTANCES alone - UNIT_DEFENSE is the *pet* sheet's event, not
        // this one - and its spell-power panel shares a branch with UNIT_STATS,
        // which only fires when one of the five base stats moves. So a spell
        // power buff that touched no stat, or a resistance aura, left the old
        // number on the sheet until the next login.
        if (resistancesChanged) pendingEvents_.emit("UNIT_RESISTANCES", {"player"});
        if (spellBonusChanged)  pendingEvents_.emit("PLAYER_DAMAGE_DONE_MODS", {"player"});
    }
    return slotsChanged;
}

//     Dispatch entity spawn callbacks for units/players.
//     Consolidates player/creature spawn callback invocation from CREATE and VALUES handlers.
//     isDead = unitInitiallyDead (CREATE) or computed isDeadNow && !npcDeathNotified (VALUES).
void EntityController::dispatchEntitySpawn(uint64_t guid, ObjectType objectType,
                                            const std::shared_ptr<Entity>& entity,
                                            const std::shared_ptr<Unit>& unit,
                                            bool isDead) {
    if (objectType == ObjectType::PLAYER && guid == owner_.getPlayerGuid()) {
        return;  // Skip local player - spawned separately via spawnPlayerCharacter()
    }
    if (objectType == ObjectType::PLAYER) {
        if (owner_.playerSpawnCallbackRef()) {
            uint8_t race = 0, gender = 0, facial = 0;
            uint32_t appearanceBytes = 0;
            if (extractPlayerAppearance(entity->getFields(), race, gender, appearanceBytes, facial)) {
                owner_.playerSpawnCallbackRef()(guid, unit->getDisplayId(), race, gender,
                                    appearanceBytes, facial,
                                    unit->getX(), unit->getY(), unit->getZ(), unit->getOrientation());
            } else {
                LOG_WARNING("[Spawn] PLAYER guid=0x", std::hex, guid, std::dec,
                          " displayId=", unit->getDisplayId(), " appearance extraction failed - model will not render");
            }
        }
    } else if (owner_.creatureSpawnCallbackRef()) {
        LOG_DEBUG("[Spawn] UNIT guid=0x", std::hex, guid, std::dec,
                  " displayId=", unit->getDisplayId(), " at (",
                  unit->getX(), ",", unit->getY(), ",", unit->getZ(), ")");
        float unitScale = 1.0f;
        uint16_t scaleIdx = fieldIndex(UF::OBJECT_FIELD_SCALE_X);
        if (scaleIdx != 0xFFFF) {
            // raw == 0 means the field was never populated (IEEE 754 0.0f is all-zero bits).
            // Keep the default 1.0f rather than setting scale to 0 and making the entity invisible.
            uint32_t raw = entity->getField(scaleIdx);
            if (raw != 0) {
                unitScale = bitsToFloat(raw);
                if (unitScale <= 0.01f || unitScale > 100.0f) unitScale = 1.0f;
            }
        }
        owner_.creatureSpawnCallbackRef()(guid, unit->getDisplayId(),
            unit->getX(), unit->getY(), unit->getZ(), unit->getOrientation(), unitScale);
    }
    if (isDead && owner_.npcDeathCallbackRef()) {
        owner_.npcDeathCallbackRef()(guid, true);
    }
    // Query quest giver status for NPCs with questgiver flag (0x02)
    if (objectType == ObjectType::UNIT && (unit->getNpcFlags() & NPC_FLAG_QUESTGIVER) &&
        owner_.getSocket()) {
        network::Packet qsPkt(wireOpcode(Opcode::CMSG_QUESTGIVER_STATUS_QUERY));
        qsPkt.writeUInt64(guid);
        owner_.getSocket()->send(qsPkt);
    }
}

// Track online item/container objects during CREATE.
void EntityController::trackItemOnCreate(const UpdateBlock& block, bool& newItemCreated) {
    auto entryIt = block.fields.find(fieldIndex(UF::OBJECT_FIELD_ENTRY));
    auto stackIt = block.fields.find(fieldIndex(UF::ITEM_FIELD_STACK_COUNT));
    auto durIt   = block.fields.find(fieldIndex(UF::ITEM_FIELD_DURABILITY));
    auto maxDurIt= block.fields.find(fieldIndex(UF::ITEM_FIELD_MAXDURABILITY));
    // ITEM_FIELD_FLAGS is 7 fields after STACK_COUNT (DURATION + 5×SPELL_CHARGES = 6, then
    // FLAGS) across every expansion; the enchant block that follows starts at +8.
    const uint16_t flagsField = (fieldIndex(UF::ITEM_FIELD_STACK_COUNT) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 7u) : 0xFFFFu;
    // ITEM_FIELD_RANDOM_PROPERTIES_ID sits just before ITEM_FIELD_DURABILITY: pre-WotLK an
    // ITEM_TEXT_ID field separates them (DUR-2), WotLK dropped that field so it is DUR-1.
    const uint16_t randPropField = (fieldIndex(UF::ITEM_FIELD_DURABILITY) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_DURABILITY) - (isPreWotlk() ? 2u : 1u))
        : 0xFFFFu;
    // ITEM_FIELD_PROPERTY_SEED (the random-suffix stat scale) sits immediately before
    // RANDOM_PROPERTIES_ID; the client multiplies each suffix allocation % by it.
    const uint16_t seedField = (randPropField != 0xFFFF && randPropField > 0)
        ? static_cast<uint16_t>(randPropField - 1u) : 0xFFFFu;
    auto flagsIt    = (flagsField != 0xFFFF)    ? block.fields.find(flagsField)    : block.fields.end();
    auto randPropIt = (randPropField != 0xFFFF) ? block.fields.find(randPropField) : block.fields.end();
    auto seedIt     = (seedField != 0xFFFF)     ? block.fields.find(seedField)     : block.fields.end();
    const uint16_t enchBase = (fieldIndex(UF::ITEM_FIELD_STACK_COUNT) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 8u) : 0xFFFFu;
    auto permEnchIt  = (enchBase != 0xFFFF) ? block.fields.find(enchBase)       : block.fields.end();
    auto tempEnchIt  = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 3u)  : block.fields.end();
    auto tempChargesIt = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 5u) : block.fields.end();
    auto sock1EnchIt = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 6u)  : block.fields.end();
    auto sock2EnchIt = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 9u)  : block.fields.end();
    auto sock3EnchIt = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 12u) : block.fields.end();
    if (entryIt != block.fields.end() && entryIt->second != 0) {
        // Preserve existing info when doing partial updates
        GameHandler::OnlineItemInfo prev = owner_.onlineItemsRef().count(block.guid)
            ? owner_.onlineItemsRef()[block.guid] : GameHandler::OnlineItemInfo{};
        GameHandler::OnlineItemInfo info = prev;
        info.entry = entryIt->second;
        if (stackIt    != block.fields.end()) info.stackCount            = stackIt->second;
        if (durIt      != block.fields.end()) info.curDurability         = durIt->second;
        if (maxDurIt   != block.fields.end()) info.maxDurability         = maxDurIt->second;
        if (permEnchIt != block.fields.end()) info.permanentEnchantId    = permEnchIt->second;
        if (tempEnchIt != block.fields.end()) info.temporaryEnchantId    = tempEnchIt->second;
        if (tempChargesIt != block.fields.end()) info.temporaryEnchantCharges = tempChargesIt->second;
        if (sock1EnchIt != block.fields.end()) info.socketEnchantIds[0]  = sock1EnchIt->second;
        if (sock2EnchIt != block.fields.end()) info.socketEnchantIds[1]  = sock2EnchIt->second;
        if (sock3EnchIt != block.fields.end()) info.socketEnchantIds[2]  = sock3EnchIt->second;
        if (flagsIt    != block.fields.end()) info.flags                 = flagsIt->second;
        if (randPropIt != block.fields.end()) info.randomPropertyId      = static_cast<int32_t>(randPropIt->second);
        if (seedIt     != block.fields.end()) info.suffixFactor          = seedIt->second;
        auto [itemIt, isNew] = owner_.onlineItemsRef().insert_or_assign(block.guid, info);
        // A CREATE_OBJECT that re-sends an already-tracked item with a changed stack
        // count (AzerothCore does this when crafting consumes a reagent) must still
        // refresh the built inventory - otherwise bag and crafting-window counts stay
        // stale until some later rebuild. Flag the batch rebuild on any tracked change,
        // not just brand-new items.
        const bool itemChanged = isNew ||
            info.stackCount        != prev.stackCount ||
            info.curDurability     != prev.curDurability ||
            info.maxDurability     != prev.maxDurability ||
            info.entry             != prev.entry ||
            info.flags             != prev.flags ||
            info.randomPropertyId  != prev.randomPropertyId ||
            info.suffixFactor      != prev.suffixFactor ||
            info.permanentEnchantId != prev.permanentEnchantId ||
            info.temporaryEnchantId != prev.temporaryEnchantId ||
            info.socketEnchantIds  != prev.socketEnchantIds;
        if (itemChanged) newItemCreated = true;
        owner_.queryItemInfo(info.entry, block.guid);
    }
    // Extract container slot GUIDs for bags
    if (block.objectType == ObjectType::CONTAINER) {
        owner_.extractContainerFields(block.guid, block.fields);
    }
}

// Update item stack count / durability / enchants for existing items during VALUES.
void EntityController::updateItemOnValuesUpdate(const UpdateBlock& block,
                                                  const std::shared_ptr<Entity>& entity) {
    bool inventoryChanged = false;
    // Tracked apart from inventoryChanged so the durability events fire on a
    // durability change and not on every stack count that moves.
    bool durabilityChanged = false;
    const uint16_t itemStackField   = fieldIndex(UF::ITEM_FIELD_STACK_COUNT);
    const uint16_t itemDurField     = fieldIndex(UF::ITEM_FIELD_DURABILITY);
    const uint16_t itemMaxDurField  = fieldIndex(UF::ITEM_FIELD_MAXDURABILITY);
    const uint16_t containerNumSlotsField = fieldIndex(UF::CONTAINER_FIELD_NUM_SLOTS);
    const uint16_t containerSlot1Field = fieldIndex(UF::CONTAINER_FIELD_SLOT_1);
    // ITEM_FIELD_ENCHANTMENT starts 8 fields after ITEM_FIELD_STACK_COUNT (fixed offset
    // across all expansions: +DURATION, +5×SPELL_CHARGES, +FLAGS = +8).
    // Slot 0 = permanent (field +0), slot 1 = temp (+3), slots 2-4 = sockets (+6,+9,+12).
    const uint16_t itemEnchBase      = (itemStackField != 0xFFFF) ? (itemStackField + 8u)  : 0xFFFF;
    const uint16_t itemPermEnchField = itemEnchBase;
    const uint16_t itemTempEnchField = (itemEnchBase != 0xFFFF) ? (itemEnchBase + 3u)  : 0xFFFF;
    const uint16_t itemTempChargesField = (itemEnchBase != 0xFFFF) ? (itemEnchBase + 5u) : 0xFFFF;
    const uint16_t itemSock1EnchField= (itemEnchBase != 0xFFFF) ? (itemEnchBase + 6u)  : 0xFFFF;
    const uint16_t itemSock2EnchField= (itemEnchBase != 0xFFFF) ? (itemEnchBase + 9u)  : 0xFFFF;
    const uint16_t itemSock3EnchField= (itemEnchBase != 0xFFFF) ? (itemEnchBase + 12u) : 0xFFFF;
    // ITEM_FIELD_FLAGS (STACK+7) carries the soulbound bit that a BoE item gains on equip;
    // RANDOM_PROPERTIES_ID sits before DURABILITY (DUR-2 pre-WotLK, DUR-1 on WotLK).
    const uint16_t itemFlagsField    = (itemStackField != 0xFFFF) ? (itemStackField + 7u) : 0xFFFF;
    const uint16_t itemRandPropField = (itemDurField != 0xFFFF)
        ? static_cast<uint16_t>(itemDurField - (isPreWotlk() ? 2u : 1u)) : 0xFFFF;
    const uint16_t itemSeedField = (itemRandPropField != 0xFFFF && itemRandPropField > 0)
        ? static_cast<uint16_t>(itemRandPropField - 1u) : 0xFFFF;

    auto it = owner_.onlineItemsRef().find(block.guid);
    bool isItemInInventory = (it != owner_.onlineItemsRef().end());

    for (const auto& [key, val] : block.fields) {
        if (key == itemStackField && isItemInInventory) {
            if (it->second.stackCount != val) {
                it->second.stackCount = val;
                inventoryChanged = true;
            }
        } else if (key == itemDurField && isItemInInventory) {
            if (it->second.curDurability != val) {
                const uint32_t prevDur = it->second.curDurability;
                it->second.curDurability = val;
                inventoryChanged = true;
                durabilityChanged = true;
                LOG_DEBUG("Item durability update: guid=0x", std::hex, block.guid,
                          std::dec, " dur ", prevDur, "->", val, "/", it->second.maxDurability);
                // Warn once when durability drops below 20% for an equipped item.
                const uint32_t maxDur = it->second.maxDurability;
                if (maxDur > 0 && val < maxDur / 5u && prevDur >= maxDur / 5u) {
                    // Check if this item is in an equip slot (not bag inventory).
                    bool isEquipped = false;
                    for (uint64_t slotGuid : owner_.equipSlotGuidsRef()) {
                        if (slotGuid == block.guid) { isEquipped = true; break; }
                    }
                    if (isEquipped) {
                        std::string itemName;
                        const auto* info = owner_.getItemInfo(it->second.entry);
                        if (info) itemName = info->name;
                        char buf[128];
                        if (!itemName.empty())
                            std::snprintf(buf, sizeof(buf), "%s is about to break!", itemName.c_str());
                        else
                            std::snprintf(buf, sizeof(buf), "An equipped item is about to break!");
                        owner_.addUIError(buf);
                        owner_.addSystemChatMessage(buf);
                    }
                }
            }
        } else if (key == itemMaxDurField && isItemInInventory) {
            if (it->second.maxDurability != val) {
                it->second.maxDurability = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemPermEnchField != 0xFFFF && key == itemPermEnchField) {
            if (it->second.permanentEnchantId != val) {
                it->second.permanentEnchantId = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemTempEnchField != 0xFFFF && key == itemTempEnchField) {
            if (it->second.temporaryEnchantId != val) {
                it->second.temporaryEnchantId = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemTempChargesField != 0xFFFF && key == itemTempChargesField) {
            if (it->second.temporaryEnchantCharges != val) {
                it->second.temporaryEnchantCharges = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemSock1EnchField != 0xFFFF && key == itemSock1EnchField) {
            if (it->second.socketEnchantIds[0] != val) {
                it->second.socketEnchantIds[0] = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemSock2EnchField != 0xFFFF && key == itemSock2EnchField) {
            if (it->second.socketEnchantIds[1] != val) {
                it->second.socketEnchantIds[1] = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemSock3EnchField != 0xFFFF && key == itemSock3EnchField) {
            if (it->second.socketEnchantIds[2] != val) {
                it->second.socketEnchantIds[2] = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemFlagsField != 0xFFFF && key == itemFlagsField) {
            if (it->second.flags != val) {
                it->second.flags = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemRandPropField != 0xFFFF && key == itemRandPropField) {
            if (it->second.randomPropertyId != static_cast<int32_t>(val)) {
                it->second.randomPropertyId = static_cast<int32_t>(val);
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemSeedField != 0xFFFF && key == itemSeedField) {
            if (it->second.suffixFactor != val) {
                it->second.suffixFactor = val;
                inventoryChanged = true;
            }
        }
    }
    // Update container slot GUIDs on bag content changes
    if (entity && entity->getType() == ObjectType::CONTAINER) {
        for (const auto& [key, _] : block.fields) {
            if ((containerNumSlotsField != 0xFFFF && key == containerNumSlotsField) ||
                (containerSlot1Field != 0xFFFF && key >= containerSlot1Field && key < containerSlot1Field + 72)) {
                inventoryChanged = true;
                break;
            }
        }
        owner_.extractContainerFields(block.guid, block.fields);
    }
    if (inventoryChanged) {
        owner_.rebuildOnlineInventory();
        // One per bag: the interface redraws only the bag whose id matches
        // the event's argument.
        for (int bag = 0; bag <= 4; ++bag) {
            pendingEvents_.emit("BAG_UPDATE", {std::to_string(bag)});
        }
        LOG_WARNING("BAG_UPDATE fired for bags 0-4 (inventory fields changed)");
        pendingEvents_.emit("UNIT_INVENTORY_CHANGED", {"player"});
        // An item on the action bar shows how many are left, and nothing in
        // FrameXML recomputes that from a bag change: ActionButton_UpdateCount
        // runs only from ActionButton_Update, which BAG_UPDATE does not reach.
        // So a stack of bandages went down and the bar kept the number it had
        // when the button was last drawn - usually the count at login.
        //
        // Slot zero means every button, which is what the interface reads it
        // as. Only sent when something on the bar is an item, so a bag change
        // does not rebuild a hundred and twenty buttons for nothing.
        for (const auto& action : owner_.getActionBar()) {
            if (action.type == ActionBarSlot::ITEM && action.id != 0) {
                pendingEvents_.emit("ACTIONBAR_SLOT_CHANGED", {"0"});
                break;
            }
        }
    }
    if (durabilityChanged) {
        // The armour indicator is DurabilityFrame, which listens for
        // UPDATE_INVENTORY_ALERTS; the merchant's repair buttons listen for
        // UPDATE_INVENTORY_DURABILITY. Neither was fired anywhere but at world
        // entry, so the indicator showed the durability the player logged in
        // with -- a repair changed nothing on screen, and neither did damage.
        pendingEvents_.emit("UPDATE_INVENTORY_ALERTS", {});
        pendingEvents_.emit("UPDATE_INVENTORY_DURABILITY", {});
    }
}

// ============================================================
// Object-type handler struct definitions
// ============================================================

struct EntityController::UnitTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit UnitTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override { ctl_.onCreateUnit(block, entity); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdateUnit(block, entity); }
};

struct EntityController::PlayerTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit PlayerTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override { ctl_.onCreatePlayer(block, entity); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdatePlayer(block, entity); }
};

struct EntityController::GameObjectTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit GameObjectTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override { ctl_.onCreateGameObject(block, entity); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdateGameObject(block, entity); }
};

struct EntityController::ItemTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit ItemTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& /*entity*/, bool& newItemCreated) override { ctl_.onCreateItem(block, newItemCreated); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdateItem(block, entity); }
};

struct EntityController::CorpseTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit CorpseTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& /*entity*/, bool&) override { ctl_.onCreateCorpse(block); }
};

struct EntityController::DynamicObjectTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit DynamicObjectTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& /*entity*/, bool&) override {
        ctl_.onCreateDynamicObject(block);
    }
};

// ============================================================
// Handler registry infrastructure
// ============================================================

void EntityController::initTypeHandlers() {
    typeHandlers_[static_cast<uint8_t>(ObjectType::UNIT)] = std::make_unique<UnitTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::PLAYER)] = std::make_unique<PlayerTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::GAMEOBJECT)] = std::make_unique<GameObjectTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::ITEM)] = std::make_unique<ItemTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::CONTAINER)] = std::make_unique<ItemTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::CORPSE)] = std::make_unique<CorpseTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::DYNAMICOBJECT)] = std::make_unique<DynamicObjectTypeHandler>(*this);
}

EntityController::IObjectTypeHandler* EntityController::getTypeHandler(ObjectType type) const {
    auto it = typeHandlers_.find(static_cast<uint8_t>(type));
    return it != typeHandlers_.end() ? it->second.get() : nullptr;
}

// ============================================================
// Deferred event bus flush
// ============================================================

void EntityController::flushPendingEvents() {
    for (const auto& [name, args] : pendingEvents_.events) {
        owner_.fireAddonEvent(name, args);
    }
    pendingEvents_.clear();
}

// ============================================================
// Type-specific CREATE handlers
// ============================================================

// A unit with UNIT_FIELD_PETNUMBER set carries a server-assigned pet name
// (a freshly tamed hunter pet's family name like "Cat" with timestamp 0, a
// renamed hunter pet, or a warlock's demon) which only CMSG_PET_NAME_QUERY
// returns; the creature template names only the wild creature ("Springpaw Lynx").
// Query on initial non-zero pet number and again whenever the server stamps a
// new non-zero UNIT_FIELD_PET_NAME_TIMESTAMP.
void EntityController::queryPetNameIfNamed(const UpdateBlock& block, Unit& unit) {
    const uint16_t stampField = fieldIndex(UF::UNIT_FIELD_PET_NAME_TIMESTAMP);
    const uint16_t numberField = fieldIndex(UF::UNIT_FIELD_PETNUMBER);
    if (stampField == 0xFFFF || numberField == 0xFFFF) return;
    if (block.fields.find(stampField) == block.fields.end() &&
        block.fields.find(numberField) == block.fields.end()) {
        return;
    }
    const uint32_t number = unit.getField(numberField);
    const uint32_t stamp = unit.getField(stampField);
    if (number == 0) {
        if (stamp != 0 && stamp != unit.queriedPetNameTimestamp) {
            LOG_WARNING("Unit 0x", std::hex, block.guid, std::dec,
                        " has a pet name timestamp but no pet number; name not queried");
        }
        return;
    }
    if (!unit.needsPetNameQuery(number, stamp)) return;
    unit.queriedPetNumber = number;
    unit.queriedPetNameTimestamp = stamp;
    owner_.getSpellHandler()->requestPetName(block.guid, number);
}

void EntityController::onCreateUnit(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    // Name query for creatures
    auto it = block.fields.find(fieldIndex(UF::OBJECT_FIELD_ENTRY));
    if (it != block.fields.end() && it->second != 0) {
        auto unit = std::static_pointer_cast<Unit>(entity);
        unit->setEntry(it->second);
        std::string cached = getCachedCreatureName(it->second);
        if (!cached.empty()) {
            unit->setName(cached);
        }
        queryCreatureInfo(it->second, block.guid);
    }

    // Unit fields
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    bool unitInitiallyDead = applyUnitFieldsOnCreate(block, unit, ufi);
    queryPetNameIfNamed(block, *unit);
    // A newly spawned/summoned unit fades in over kUnitSpawnFadeInSeconds (2.0 s).
    // Standard servers send UPDATETYPE_CREATE_OBJECT2 for new spawns; CMaNGOS TBC
    // also sends UPDATETYPE_CREATE_OBJECT with UNIT_FIELD_SUMMONEDBY set for pets.
    uint64_t summoner = 0;
    if (const uint16_t lo = fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_LO); lo != 0xFFFF) {
        summoner = static_cast<uint64_t>(unit->getField(lo)) |
                   (static_cast<uint64_t>(unit->getField(fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_HI))) << 32);
    }
    unit->setNewlySpawned(block.updateType == UpdateType::CREATE_OBJECT2 || summoner != 0);
    // A creature's auras are its UNIT_FIELD_AURA* fields before WotLK, as a
    // player's are; only players were read, so no creature target ever showed
    // a buff or debuff (Lady Vashj's Magic Barrier, pair 8: UnitBuff nil).
    syncPreWotlkAurasFromFields(entity);
    // The pet comes into sight after SMSG_PET_SPELLS named it: native 2.4.3
    // follows a summon with UNIT_PET "player" again then, and only now does
    // PetActionBar_OnEvent find UnitIsVisible("pet") and show the bar.
    if (block.guid != 0 && block.guid == owner_.petGuidRef()) pendingEvents_.emit("UNIT_PET", {"player"});
    // A group member's pet likewise: UNIT_PET "party1", which shows the
    // party pet frame.
    if (const uint16_t lo = fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_LO); lo != 0xFFFF) {
        const uint64_t summoner = static_cast<uint64_t>(unit->getField(lo)) |
                                  (static_cast<uint64_t>(unit->getField(fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_HI))) << 32);
        if (summoner != 0 && summoner != owner_.getPlayerGuid())
            for (const auto& token : unitEventTokens(owner_, summoner))
                if (token.rfind("party", 0) == 0 || token.rfind("raid", 0) == 0)
                    pendingEvents_.emit("UNIT_PET", {token});
    }

    // Hostility
    unit->setHostile(owner_.isUnitHostileToPlayer(*unit));

    // Spawn dispatch
    if (unit->getDisplayId() == 0) {
        LOG_WARNING("[Spawn] UNIT guid=0x", std::hex, block.guid, std::dec,
                  " has displayId=0 - no spawn (entry=", unit->getEntry(),
                  " at ", unit->getX(), ",", unit->getY(), ",", unit->getZ(), ")");
    }
    if (unit->getDisplayId() != 0) {
        dispatchEntitySpawn(block.guid, block.objectType, entity, unit, unitInitiallyDead);
        const uint32_t moveFlags = unitCreateMoveFlags(block);
        if (block.hasMovement && moveFlags != 0 && owner_.unitMoveFlagsCallbackRef() &&
            block.guid != owner_.getPlayerGuid()) {
            owner_.unitMoveFlagsCallbackRef()(block.guid, moveFlags, ~0u);
        }
    }
    if (unit->isMirrorImage()) {
        requestMirrorImageData(block.guid);
    }
}

void EntityController::onCreatePlayer(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    static const bool kVerboseUpdateObject = core::envFlagEnabled("WOWEE_LOG_UPDATE_OBJECT_VERBOSE", false);

    // For the local player, capture the full initial field state
    if (block.guid == owner_.getPlayerGuid()) {
        owner_.lastPlayerFieldsRef() = entity->getFields();
        owner_.maybeDetectVisibleItemLayout();
    }

    // Name query + visible items
    queryPlayerName(block.guid);
    if (block.guid != owner_.getPlayerGuid()) {
        owner_.updateOtherPlayerVisibleItems(block.guid, entity->getFields());
        announceGroupQuestLog(block);
    }

    // Unit fields (PLAYER is a unit)
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    bool unitInitiallyDead = applyUnitFieldsOnCreate(block, unit, ufi);
    mirrorGroupMemberState(*entity);

    // Self-player post-unit-field handling
    if (block.guid == owner_.getPlayerGuid()) {
        // Not GameHandler's legacy onTaxiFlight_: setting it here arms a
        // reconnect recovery that has no position to recover to.
        if ((unit->getUnitFlags() & UNIT_FLAG_TAXI_FLIGHT) != 0 && owner_.taxiLandingCooldownRef() <= 0.0f) {
            owner_.taxiStartGraceRef() = std::max(owner_.taxiStartGraceRef(), 2.0f);
            owner_.sanitizeMovementForTaxi();
            if (owner_.getMovementHandler()) owner_.getMovementHandler()->applyTaxiMountForCurrentNode();
        }
    }
    if (block.guid == owner_.getPlayerGuid()) {
        constexpr uint32_t PLAYER_FLAGS_GHOST = 0x00000010;
        const auto pfIt = block.fields.find(fieldIndex(UF::PLAYER_FLAGS));
        const bool isGhostOnCreate = (pfIt != block.fields.end() && (pfIt->second & PLAYER_FLAGS_GHOST) != 0);
        const bool deadFlag = (unit->getDynamicFlags() & UNIT_DYNFLAG_DEAD) != 0;
        playerFeigningDeath_ = deadFlag && isFeigningDeath(*entity, *unit);
        if (unitInitiallyDead && !playerFeigningDeath_) {
            owner_.playerDeadRef() = true;
            LOG_INFO("Player logged in dead (initial corpse state)");
            owner_.latchReleaseTimer("initial corpse state");
        } else if (isGhostOnCreate) {
            owner_.releasedSpiritRef() = true;
            owner_.playerDeadRef() = true;
            owner_.clearReleaseTimer();
            LOG_INFO("Player logged in as ghost (PLAYER_FLAGS)");
            // Query corpse position so minimap marker is accurate on reconnect
            if (owner_.getSocket()) {
                network::Packet cq(wireOpcode(Opcode::MSG_CORPSE_QUERY));
                owner_.getSocket()->send(cq);
            }
        } else if (owner_.playerDeadRef() || owner_.releasedSpiritRef()) {
            // The server revived the character while its object was out of
            // the client's view (e.g. died, then teleported to another map and
            // healed): no health 0 -> N values update arrives, the object is
            // created alive on the new map.
            owner_.playerDeadRef() = false;
            owner_.releasedSpiritRef() = false;
            owner_.clearReleaseTimer();
            owner_.repopPendingRef() = false;
            owner_.resurrectPendingRef() = false;
            owner_.selfResAvailableRef() = false;
            owner_.selfResSpellIdRef() = 0;
            owner_.corpseMapIdRef() = 0;
            owner_.corpsePositionValidRef() = false;
            owner_.corpseGuidRef() = 0;
            owner_.corpseReclaimAvailableMsRef() = 0;
            LOG_INFO("Player resurrected (object created alive)");
            pendingEvents_.emit("PLAYER_ALIVE", {});
        }
    }
    // Pre-WotLK aura sync on initial object create
    syncPreWotlkAurasFromFields(entity);

    // Hostility
    if (block.guid == owner_.getPlayerGuid()) {
        // Local player may spawn already flagged FFA PvP (e.g. entering Arena),
        // so refresh any units created before self in the same update packet.
        owner_.refreshUnitHostility();
    } else {
        unit->setHostile(owner_.isUnitHostileToPlayer(*unit));
    }

    // Spawn dispatch
    if (unit->getDisplayId() != 0) {
        dispatchEntitySpawn(block.guid, block.objectType, entity, unit, unitInitiallyDead);
        const uint32_t moveFlags = unitCreateMoveFlags(block);
        if (block.hasMovement && moveFlags != 0 && owner_.unitMoveFlagsCallbackRef() &&
            block.guid != owner_.getPlayerGuid()) {
            owner_.unitMoveFlagsCallbackRef()(block.guid, moveFlags, ~0u);
        }
    }

    // Player stat fields (self only)
    if (block.guid == owner_.getPlayerGuid()) {
        // Auto-detect coinage index using the previous snapshot vs this full snapshot.
        maybeDetectCoinageIndex(owner_.lastPlayerFieldsRef(), block.fields);

        owner_.lastPlayerFieldsRef() = block.fields;
        owner_.detectInventorySlotBases(block.fields);

        if (kVerboseUpdateObject) {
            uint16_t maxField = 0;
            for (const auto& [key, _val] : block.fields) {
                if (key > maxField) maxField = key;
            }
            LOG_INFO("Player update with ", block.fields.size(),
                     " fields (max index=", maxField, ")");
        }

        PlayerFieldIndices pfi = PlayerFieldIndices::resolve();
        bool slotsChanged = applyPlayerStatFields(block.fields, pfi, true);
        if (slotsChanged) owner_.rebuildOnlineInventory();
        owner_.maybeDetectVisibleItemLayout();
        owner_.extractSkillFields(owner_.lastPlayerFieldsRef());
        owner_.extractExploredZoneFields(owner_.lastPlayerFieldsRef());
        owner_.applyQuestStateFromFields(owner_.lastPlayerFieldsRef());
    }
}

namespace {

bool readGameObjectQuaternionField(const Entity& entity, UF baseField, glm::quat& outRotation) {
    const uint16_t base = fieldIndex(baseField);
    if (base == 0xFFFF) return false;
    const float qx = std::bit_cast<float>(entity.getField(base));
    const float qy = std::bit_cast<float>(entity.getField(static_cast<uint16_t>(base + 1)));
    const float qz = std::bit_cast<float>(entity.getField(static_cast<uint16_t>(base + 2)));
    const float qw = std::bit_cast<float>(entity.getField(static_cast<uint16_t>(base + 3)));
    const float lenSq = qx * qx + qy * qy + qz * qz + qw * qw;
    if (!std::isfinite(lenSq) || lenSq <= 1e-6f) return false;
    outRotation = glm::normalize(glm::quat(qw, qx, qy, qz));
    return true;
}

bool blockHasGameObjectRotationFields(const UpdateBlock& block) {
    auto hasAnyOfFour = [&](UF baseField) {
        const uint16_t base = fieldIndex(baseField);
        if (base == 0xFFFF) return false;
        for (uint16_t offset = 0; offset < 4; ++offset) {
            if (block.fields.find(static_cast<uint16_t>(base + offset)) != block.fields.end()) {
                return true;
            }
        }
        return false;
    };
    const uint16_t facingIdx = fieldIndex(UF::GAMEOBJECT_FACING);
    const bool hasFacing = facingIdx != 0xFFFF && block.fields.find(facingIdx) != block.fields.end();
    return block.hasPackedRotation ||
           hasFacing ||
           hasAnyOfFour(UF::GAMEOBJECT_ROTATION) ||
           hasAnyOfFour(UF::GAMEOBJECT_PARENTROTATION);
}

glm::quat resolveGameObjectRotation(const UpdateBlock& block, const GameObject& go) {
    glm::quat rot;
    if (readGameObjectQuaternionField(go, UF::GAMEOBJECT_ROTATION, rot)) return rot;
    if (readGameObjectQuaternionField(go, UF::GAMEOBJECT_PARENTROTATION, rot)) return rot;
    if (block.hasPackedRotation) return unpackGameObjectRotation(block.packedRotation);
    return gameObjectRotationFromCanonicalYaw(go.getOrientation());
}

} // namespace

void EntityController::onCreateGameObject(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    auto go = std::static_pointer_cast<GameObject>(entity);
    auto itDisp = block.fields.find(fieldIndex(UF::GAMEOBJECT_DISPLAYID));
    if (itDisp != block.fields.end()) {
        go->setDisplayId(itDisp->second);
    }
    const uint16_t facingIdx = fieldIndex(UF::GAMEOBJECT_FACING);
    if (!block.hasMovement && facingIdx != 0xFFFF) {
        auto itFacing = block.fields.find(facingIdx);
        if (itFacing != block.fields.end()) {
            const float serverFacing = bitsToFloat(itFacing->second);
            if (std::isfinite(serverFacing)) {
                go->setOrientation(core::coords::serverToCanonicalYaw(serverFacing));
            }
        }
    }
    const glm::quat goRotation = resolveGameObjectRotation(block, *go);
    go->setRotation(goRotation);
    auto itEntry = block.fields.find(fieldIndex(UF::OBJECT_FIELD_ENTRY));
    if (itEntry != block.fields.end() && itEntry->second != 0) {
        go->setEntry(itEntry->second);
        auto cacheIt = gameObjectInfoCache_.find(itEntry->second);
        if (cacheIt != gameObjectInfoCache_.end()) {
            go->setName(cacheIt->second.name);
            queryGameObjectQuestStatus(block.guid, cacheIt->second.type);
        }
        queryGameObjectInfo(itEntry->second, block.guid);
    }
    // What it is doing, which the create block carries as surely as an update
    // does: a door standing open when the player walks into the room says so
    // here and nowhere else. Only the update path read it, so every object came
    // into view in its closed pose and stayed there until something changed it.
    const uint16_t ufBytes1 = gameObjectStateField();
    if (ufBytes1 != 0xFFFF) {
        auto itBytes = block.fields.find(ufBytes1);
        const uint8_t initialState = static_cast<uint8_t>(
            itBytes == block.fields.end() ? 0 : itBytes->second & 0xFF);
        go->setServerState(initialState);
        if (owner_.gameObjectStateCallbackRef()) {
            owner_.gameObjectStateCallbackRef()(block.guid, initialState);
        }
    }
    const uint16_t ufAnimProg = fieldIndex(UF::GAMEOBJECT_ANIMPROGRESS);
    if (ufAnimProg != 0xFFFF) {
        auto itProg = block.fields.find(ufAnimProg);
        if (itProg != block.fields.end()) {
            const uint8_t prog = static_cast<uint8_t>(std::min(itProg->second, 255u));
            // Standard CMaNGOS spawns default to 100 (or 0); only forward explicit
            // non-default progress on create so normal state poses are preserved.
            if (prog != 100u && prog != 0u && owner_.gameObjectAnimProgressCallbackRef()) {
                owner_.gameObjectAnimProgressCallbackRef()(block.guid, prog);
            }
        }
    }
    if (owner_.gameObjectArtKitCallbackRef()) {
        uint32_t artKit = 0;
        const uint16_t ufArtKit = fieldIndex(UF::GAMEOBJECT_ARTKIT);
        if (ufArtKit != 0xFFFF) {
            if (auto itArt = block.fields.find(ufArtKit); itArt != block.fields.end()) {
                artKit = itArt->second;
            }
        } else if (ufBytes1 != 0xFFFF) {
            if (auto itB = block.fields.find(ufBytes1); itB != block.fields.end()) {
                artKit = (itB->second >> 16) & 0xFFu;
            }
        }
        if (artKit != 0) {
            owner_.gameObjectArtKitCallbackRef()(block.guid, artKit);
        }
    }

    // Mark newly spawned dynamic GameObjects (CREATE_OBJECT2 or player-created
    // objects such as fishing bobbers) so EntitySpawner fades them in.
    const uint64_t goCreatedBy = static_cast<uint64_t>(go->getField(6)) |
                                 (static_cast<uint64_t>(go->getField(7)) << 32);
    go->setNewlySpawned(block.updateType == UpdateType::CREATE_OBJECT2 || goCreatedBy != 0);

    // Detect transport GameObjects via UPDATEFLAG_TRANSPORT (0x0002)
    LOG_DEBUG("GameObject CREATE: guid=0x", std::hex, block.guid, std::dec,
             " entry=", go->getEntry(), " displayId=", go->getDisplayId(),
             " updateFlags=0x", std::hex, block.updateFlags, std::dec,
             " pos=(", go->getX(), ", ", go->getY(), ", ", go->getZ(), ")");
    if (block.updateFlags & 0x0002) {
        transportGuids_.insert(block.guid);
        LOG_INFO("Detected transport GameObject: 0x", std::hex, block.guid, std::dec,
                 " entry=", go->getEntry(),
                 " displayId=", go->getDisplayId(),
                 " pos=(", go->getX(), ", ", go->getY(), ", ", go->getZ(), ")");
        // Note: TransportSpawnCallback will be invoked from Application after WMO instance is created
    }
    if (go->getDisplayId() != 0 && owner_.gameObjectSpawnCallbackRef()) {
        float goScale = 1.0f;
        {
            uint16_t scaleIdx = fieldIndex(UF::OBJECT_FIELD_SCALE_X);
            if (scaleIdx != 0xFFFF) {
                uint32_t raw = entity->getField(scaleIdx);
                if (raw != 0) {
                    goScale = bitsToFloat(raw);
                    if (goScale <= 0.01f || goScale > 100.0f) goScale = 1.0f;
                }
            }
        }
        owner_.gameObjectSpawnCallbackRef()(block.guid, go->getEntry(), go->getDisplayId(),
            go->getX(), go->getY(), go->getZ(), go->getOrientation(), goScale, goRotation);
    }
    // Fire transport move callback for transports (position update on re-creation).
    // NOTE: do NOT mark the guid as server-updated here. A CREATE only carries the
    // spawn position, not evidence that the server is authoritatively streaming this
    // transport's motion. Marking it here forces preferServerData=true at spawn
    // resolution, which puts client-animated ships/zeppelins into strict mode and
    // skips the entry->DBC path remap - WotLK ship GO entries don't match
    // TransportAnimation.dbc 1:1, so they were left stationary. Only genuine
    // movement updates (onValuesUpdateGameObject / MOVEMENT blocks) set that flag.
    if (transportGuids_.count(block.guid) && owner_.transportMoveCallbackRef()) {
        owner_.transportMoveCallbackRef()(block.guid,
            go->getX(), go->getY(), go->getZ(), go->getOrientation());
    }
}

void EntityController::onCreateItem(const UpdateBlock& block, bool& newItemCreated) {
    trackItemOnCreate(block, newItemCreated);
}

// A DynamicObject is a spell's persistent area: Flamestrike's burning ground,
// Blizzard, Consecration. Its create block names the spell and the spot; the
// ground effect lasts until the object is destroyed or leaves range.
void EntityController::onCreateDynamicObject(const UpdateBlock& block) {
    const uint16_t spellIndex = fieldIndex(UF::DYNAMICOBJECT_SPELLID);
    if (spellIndex == 0xFFFF) return;  // expansion profile does not declare the fields
    auto field = [&](UF name) -> uint32_t {
        const auto it = block.fields.find(fieldIndex(name));
        return it != block.fields.end() ? it->second : 0;
    };
    auto floatField = [&](UF name) { return std::bit_cast<float>(field(name)); };
    // DYNAMIC_OBJECT_FARSIGHT_FOCUS (type 2 in low byte of DYNAMICOBJECT_BYTES)
    // is a camera anchor (Far Sight, Mind Vision), not an area visual.
    constexpr uint32_t kDynamicObjectFarsightFocus = 2u;
    if (fieldIndex(UF::DYNAMICOBJECT_BYTES) != 0xFFFF &&
        (field(UF::DYNAMICOBJECT_BYTES) & 0xFFu) == kDynamicObjectFarsightFocus) {
        return;
    }
    const uint32_t spellId = field(UF::DYNAMICOBJECT_SPELLID);
    if (spellId == 0) {
        LOG_WARNING("DynamicObject 0x", std::hex, block.guid, std::dec, " created without a spell");
        return;
    }
    const float wireRadius = fieldIndex(UF::DYNAMICOBJECT_RADIUS) != 0xFFFF
        ? floatField(UF::DYNAMICOBJECT_RADIUS) : -1.0f;
    const glm::vec3 server(floatField(UF::DYNAMICOBJECT_POS_X), floatField(UF::DYNAMICOBJECT_POS_Y),
                           floatField(UF::DYNAMICOBJECT_POS_Z));
    LOG_INFO("DynamicObject 0x", std::hex, block.guid, std::dec, " spell=", spellId, " radius=", wireRadius,
             " at server (", server.x, ",", server.y, ",", server.z, ")");
    const glm::vec3 position = core::coords::serverToCanonical(server);
    if (auto* spells = owner_.getSpellHandler())
        spells->showPersistentArea(block.guid, spellId, position, wireRadius);
}

void EntityController::onCreateCorpse(const UpdateBlock& block) {
    // Detect player's own corpse object so we have the position even when
    // SMSG_DEATH_RELEASE_LOC hasn't been received (e.g. login as ghost).
    //
    // Not gated on hasMovement, and that gate was a bug of its own: a corpse
    // is a stationary object and its create block need not carry a movement
    // block at all. What reclaiming needs from here is the *guid* -
    // CMSG_RECLAIM_CORPSE names it, and canReclaimCorpse refuses while it is
    // zero - and the position can come from MSG_CORPSE_QUERY, which the
    // login-as-ghost path already sends. Gating the guid on the position
    // meant a ghost who walked back to a corpse that arrived without one
    // could never take it, however close they stood.
    {
        // CORPSE_FIELD_OWNER is at index 6 (uint64, low word at 6, high at 7)
        uint16_t ownerLowIdx = 6;
        auto ownerLowIt = block.fields.find(ownerLowIdx);
        uint32_t ownerLow = (ownerLowIt != block.fields.end()) ? ownerLowIt->second : 0;
        auto ownerHighIt = block.fields.find(ownerLowIdx + 1);
        uint32_t ownerHigh = (ownerHighIt != block.fields.end()) ? ownerHighIt->second : 0;
        uint64_t ownerGuid = (static_cast<uint64_t>(ownerHigh) << 32) | ownerLow;
        const auto fields = CorpseFields::resolve();
        const auto value = [&](uint16_t index) {
            const auto it = block.fields.find(index);
            return it == block.fields.end() ? 0u : it->second;
        };
        const bool bones = (value(fields.flags) & corpseFlagBones) != 0;
        const bool ownCorpse = ownerGuid == owner_.getPlayerGuid();
        if (ownCorpse && !bones) {
            owner_.corpseGuidRef() = block.guid;
            // The position only where the block actually carried one; a
            // stationary create may not, and overwriting a good answer from
            // MSG_CORPSE_QUERY with three zeroes would put the corpse at the
            // map origin and refuse the reclaim on distance instead.
            if (block.hasMovement) {
                owner_.corpseXRef()     = block.x;
                owner_.corpseYRef()     = block.y;
                owner_.corpseZRef()     = block.z;
                owner_.corpseMapIdRef() = owner_.currentMapIdRef();
                owner_.corpsePositionValidRef() = true;
            }
        }
        // Appearance and equipment belong to the corpse snapshot, including
        // other players' corpses and bones recreated under the same GUID.
        const uint32_t bytes1 = value(fields.bytes1);
        const uint32_t bytes2 = value(fields.bytes2);
        const uint8_t race = (bytes1 >> 8) & 0xff;
        const uint8_t gender = (bytes1 >> 16) & 0xff;
        const uint32_t appearance = (bytes1 >> 24) | ((bytes2 & 0x00ffffffu) << 8);
        if (race != 0 && owner_.playerSpawnCallbackRef()) {
            glm::vec3 canonical = core::coords::serverToCanonical(
                glm::vec3(block.x, block.y, block.z));
            float orientation = core::coords::serverToCanonicalYaw(block.orientation);
            owner_.playerSpawnCallbackRef()(
                block.guid, 0, race, gender, appearance, bytes2 >> 24,
                canonical.x, canonical.y, canonical.z, orientation);

            if (!bones && owner_.playerEquipmentCallbackRef()) {
                std::array<uint32_t, 19> displayInfoIds{};
                std::array<uint8_t, 19> inventoryTypes{};
                for (size_t i = 0; i < 19; ++i) {
                    const auto item = value(fields.item + i);
                    displayInfoIds[i] = item & 0x00ffffffu;
                    inventoryTypes[i] = item >> 24;
                }
                owner_.playerEquipmentCallbackRef()(block.guid, displayInfoIds, inventoryTypes);
            }
            if (!bones && owner_.npcDeathCallbackRef()) {
                owner_.npcDeathCallbackRef()(block.guid, true);
            }
            LOG_INFO("Corpse object detected: guid=0x", std::hex, block.guid, std::dec,
                     " bones=", bones, " race=", unsigned(race), " gender=", unsigned(gender));
        }
    }
}

// ============================================================
// Type-specific VALUES UPDATE handlers
// ============================================================

void EntityController::handleDisplayIdChange(const UpdateBlock& block,
                                              const std::shared_ptr<Entity>& entity,
                                              const std::shared_ptr<Unit>& unit,
                                              const UnitFieldUpdateResult& result) {
    if (!result.displayIdChanged || unit->getDisplayId() == 0 ||
        unit->getDisplayId() == result.oldDisplayId)
        return;

    bool isDeadNow = isUnitCorpseState(
        unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags());
    dispatchEntitySpawn(block.guid, entity->getType(), entity, unit,
                        isDeadNow && !result.npcDeathNotified);
    // Every token the unit answers to, the player's own included: native
    // 2.4.3 fires UNIT_MODEL_CHANGED player as a druid takes Cat Form, and
    // PlayerFrame redraws its portrait as the cat. The portrait listens for
    // UNIT_PORTRAIT_UPDATE as well, sent with it as on create.
    if (owner_.addonEventCallbackRef()) {
        for (const auto& token : unitEventTokens(owner_, block.guid)) {
            pendingEvents_.emit("UNIT_MODEL_CHANGED", {token});
            pendingEvents_.emit("UNIT_PORTRAIT_UPDATE", {token});
        }
    }
}

void EntityController::requestMirrorImageData(uint64_t guid) {
    if (guid == 0 || !owner_.getSocket()) return;
    auto pkt = GetMirrorImageDataPacket::build(guid);
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("Sent CMSG_GET_MIRRORIMAGE_DATA for guid=0x", std::hex, guid, std::dec);
}

void EntityController::onValuesUpdateUnit(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    UnitFieldUpdateResult result = applyUnitFieldsOnUpdate(block, entity, unit, ufi);
    syncPreWotlkAurasFromFields(entity, &block);
    if (result.mirrorImageLost) {
        owner_.mirrorImageDataRef().erase(block.guid);
    }
    handleDisplayIdChange(block, entity, unit, result);
    if (result.mirrorImageGained || (unit->isMirrorImage() && result.displayIdChanged)) {
        requestMirrorImageData(block.guid);
    }
    queryPetNameIfNamed(block, *unit);

    // Lootability changes only interaction state. The server owns corpse
    // decay and removes the entity through its destroy/out-of-range packets.

}

// A group member in view changes health and death state through its own
// fields: CMaNGOS sends SMSG_PARTY_MEMBER_STATS only to members who cannot see
// the player (Group::UpdatePlayerOutOfRange) and drops the accumulated flags
// either way. Kept in the roster too, so the party frame does not fall back to
// the last party packet - full health from before the fight - when the
// member walks out of view dead. Status bits as CMaNGOS GetGroupMemberStatus:
// GHOST (0x08) from PLAYER_FLAGS_GHOST, else DEAD (0x04) at zero health.
void EntityController::mirrorGroupMemberState(const Entity& entity) {
    if (entity.getGuid() == owner_.getPlayerGuid() || !owner_.getSocialHandler()) return;
    auto& party = owner_.getSocialHandler()->mutablePartyData();
    for (auto& member : party.members) {
        if (member.guid != entity.getGuid()) continue;
        const auto& unit = static_cast<const Unit&>(entity);
        member.curHealth = unit.getHealth();
        if (unit.getMaxHealth() != 0) member.maxHealth = unit.getMaxHealth();
        const uint8_t pt = unit.getPowerType();
        if (pt < 7) {
            member.powerType = pt;
            member.curPower = static_cast<uint16_t>(std::min<uint32_t>(unit.getPowerByType(pt), 0xFFFFu));
            const uint32_t maxP = unit.getMaxPowerByType(pt);
            if (maxP != 0 || pt == 1 || pt == 3) {
                member.maxPower = static_cast<uint16_t>(std::min<uint32_t>(maxP, 0xFFFFu));
            }
        }
        if (unit.getLevel() != 0) member.level = static_cast<uint16_t>(unit.getLevel());
        const uint32_t playerFlags = entity.getField(fieldIndex(UF::PLAYER_FLAGS));
        const uint32_t unitFlags = entity.getField(fieldIndex(UF::UNIT_FIELD_FLAGS));
        const bool ghost = (playerFlags & 0x10u) != 0;
        const bool pvp = (unitFlags & 0x00001000u) != 0;
        const bool pvpFfa = (playerFlags & 0x80u) != 0;
        const bool afk = (playerFlags & 0x02u) != 0;
        const bool dnd = (playerFlags & 0x04u) != 0;
        member.isOnline = 1;
        member.onlineStatus = static_cast<uint16_t>(
            (member.onlineStatus & ~(0x02u | 0x04u | 0x08u | 0x10u | 0x40u | 0x80u)) | 0x01u);
        if (pvp) member.onlineStatus |= 0x02u;
        if (ghost) member.onlineStatus |= 0x08u;
        else if (unit.getHealth() == 0) member.onlineStatus |= 0x04u;
        if (pvpFfa) member.onlineStatus |= 0x10u;
        if (afk) member.onlineStatus |= 0x40u;
        if (dnd) member.onlineStatus |= 0x80u;
        if (const uint16_t summon = fieldIndex(UF::UNIT_FIELD_SUMMON); summon != 0xFFFF) {
            member.petGuid = static_cast<uint64_t>(entity.getField(summon)) |
                             (static_cast<uint64_t>(entity.getField(summon + 1)) << 32);
        }
        return;
    }
}

/// A group member's quest log changed: the quest id of each PLAYER_QUEST_LOG
/// slot is a GROUP_ONLY field, sent for members in sight. The quest log counts
/// members on each quest ("[1]" before the title, IsUnitOnQuest) and redraws on
/// UNIT_QUEST_LOG_CHANGED for a party unit.
void EntityController::announceGroupQuestLog(const UpdateBlock& block) {
    if (block.guid == owner_.getPlayerGuid() || !owner_.getQuestHandler()) return;
    const uint16_t start = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    if (start == 0xFFFF) return;
    const uint8_t stride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;
    const uint16_t end = static_cast<uint16_t>(start + owner_.getQuestHandler()->maxQuestLogSlots() * stride);
    bool questIds = false;
    for (const auto& [key, val] : block.fields) {
        (void)val;
        if (key >= start && key < end && (key - start) % stride == 0) { questIds = true; break; }
    }
    if (!questIds) return;
    for (const auto& unitId : unitEventTokens(owner_, block.guid)) {
        if (unitId.rfind("party", 0) == 0) pendingEvents_.emit("UNIT_QUEST_LOG_CHANGED", {unitId});
    }
}

void EntityController::onValuesUpdatePlayer(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    // Other player visible items
    if (block.guid != owner_.getPlayerGuid()) {
        owner_.updateOtherPlayerVisibleItems(block.guid, entity->getFields());
        announceGroupQuestLog(block);
        if (const uint16_t summon = fieldIndex(UF::UNIT_FIELD_SUMMON);
            summon != 0xFFFF &&
            (block.fields.find(summon) != block.fields.end() ||
             block.fields.find(summon + 1) != block.fields.end())) {
            for (const auto& token : unitEventTokens(owner_, block.guid)) {
                if (token.rfind("party", 0) == 0 || token.rfind("raid", 0) == 0) {
                    pendingEvents_.emit("UNIT_PET", {token});
                }
            }
        }
    }

    // Unit field update (player IS a unit)
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    UnitFieldUpdateResult result = applyUnitFieldsOnUpdate(block, entity, unit, ufi);
    mirrorGroupMemberState(*entity);
    if (block.guid == owner_.getPlayerGuid()) {
        if (const auto ft = block.fields.find(ufi.faction); ft != block.fields.end())
            owner_.notePlayerFactionTemplate(ft->second);
    }

    const auto duelTeam = fieldIndex(UF::PLAYER_DUEL_TEAM);
    const auto duelArbiter = fieldIndex(UF::PLAYER_DUEL_ARBITER);
    const auto playerFlagsIdx = fieldIndex(UF::PLAYER_FLAGS);
    const bool duelChanged = duelTeam != 0xFFFF && duelArbiter != 0xFFFF &&
        (block.fields.find(duelTeam) != block.fields.end() || block.fields.find(duelArbiter) != block.fields.end() ||
         block.fields.find(duelArbiter + 1) != block.fields.end());
    const bool playerFlagsChanged =
        playerFlagsIdx != 0xFFFF && block.fields.find(playerFlagsIdx) != block.fields.end();
    if (duelChanged || playerFlagsChanged) {
        owner_.refreshUnitHostility();
        pendingEvents_.emit("UNIT_FACTION", {"target"});
        pendingEvents_.emit("UNIT_FACTION", {"player"});
    }

    // Pre-WotLK aura sync from UNIT_FIELD_AURAS when those fields are updated
    syncPreWotlkAurasFromFields(entity, &block);

    // Display ID changed - re-spawn/model-change
    handleDisplayIdChange(block, entity, unit, result);

    // Self-player stat/inventory/quest field updates
    if (block.guid == owner_.getPlayerGuid()) {
        const bool needCoinageDetectSnapshot =
            (owner_.pendingMoneyDeltaRef() != 0 && owner_.pendingMoneyDeltaTimerRef() > 0.0f);
        FlatFieldMap oldFieldsSnapshot;
        if (needCoinageDetectSnapshot) {
            oldFieldsSnapshot = owner_.lastPlayerFieldsRef();
        }
        if (block.hasMovement && block.runSpeed > 0.1f && block.runSpeed < 100.0f) {
            // Speed is independent of mount ownership: slows and ordinary movement
            // snapshots may report base-speed values while UNIT_FIELD_MOUNTDISPLAYID
            // still authoritatively says the player is mounted.
            if (auto* movement = owner_.getMovementHandler()) {
                movement->applyServerMovementSpeeds(
                    block.walkSpeed, block.runSpeed, block.runBackSpeed,
                    block.swimSpeed, block.swimBackSpeed, block.flightSpeed,
                    block.flightBackSpeed, block.turnRate, block.pitchRate);
            }
        }
        // Merge block fields into the persistent snapshot. Both are sorted, so
        // a simple insert_or_assign per key keeps the invariant intact.
        for (const auto& [key, val] : block.fields) {
            owner_.lastPlayerFieldsRef().insert_or_assign(key, val);
        }
        if (const uint16_t ufUnitEnd = fieldIndex(UF::UNIT_END); ufUnitEnd != 0xFFFF) {
            if (auto guildIt = block.fields.find(static_cast<uint16_t>(ufUnitEnd + 3));
                guildIt != block.fields.end()) {
                if (auto* social = owner_.getSocialHandler()) {
                    social->onPlayerGuildIdUpdated(guildIt->second);
                }
            }
        }
        if (needCoinageDetectSnapshot) {
            maybeDetectCoinageIndex(oldFieldsSnapshot, owner_.lastPlayerFieldsRef());
        }
        owner_.maybeDetectVisibleItemLayout();
        owner_.detectInventorySlotBases(block.fields);

        PlayerFieldIndices pfi = PlayerFieldIndices::resolve();
        bool slotsChanged = applyPlayerStatFields(block.fields, pfi, false);
        if (slotsChanged) {
            owner_.rebuildOnlineInventory();
            pendingEvents_.emit("PLAYER_EQUIPMENT_CHANGED", {});
        }
        owner_.extractSkillFields(owner_.lastPlayerFieldsRef());
        owner_.extractExploredZoneFields(owner_.lastPlayerFieldsRef());
        owner_.applyQuestStateFromFields(owner_.lastPlayerFieldsRef());
    }
}

void EntityController::onValuesUpdateItem(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    updateItemOnValuesUpdate(block, entity);
}

void EntityController::onValuesUpdateGameObject(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    auto go = std::static_pointer_cast<GameObject>(entity);
    const bool rotationUpdated = blockHasGameObjectRotationFields(block);
    if (rotationUpdated) {
        const uint16_t facingIdx = fieldIndex(UF::GAMEOBJECT_FACING);
        if (!block.hasMovement && facingIdx != 0xFFFF) {
            auto itFacing = block.fields.find(facingIdx);
            if (itFacing != block.fields.end()) {
                const float serverFacing = bitsToFloat(itFacing->second);
                if (std::isfinite(serverFacing)) {
                    go->setOrientation(core::coords::serverToCanonicalYaw(serverFacing));
                }
            }
        }
        go->setRotation(resolveGameObjectRotation(block, *go));
    } else if (block.hasMovement && !go->hasRotation()) {
        go->setRotation(gameObjectRotationFromCanonicalYaw(go->getOrientation()));
    }

    if (block.hasMovement || rotationUpdated) {
        if (block.hasMovement && transportGuids_.count(block.guid) && owner_.transportMoveCallbackRef()) {
            serverUpdatedTransportGuids_.insert(block.guid);
            owner_.transportMoveCallbackRef()(block.guid, entity->getX(), entity->getY(),
                                   entity->getZ(), entity->getOrientation());
        } else if (transportGuids_.count(block.guid) == 0 && owner_.gameObjectMoveCallbackRef()) {
            owner_.gameObjectMoveCallbackRef()(block.guid, entity->getX(), entity->getY(),
                                    entity->getZ(), entity->getOrientation(), go->effectiveRotation());
        }
    }

    // TBC publishes a standalone state word; Wrath packs state in byte zero.
    bool stateUpdated = false;
    const uint16_t ufGoBytes1 = gameObjectStateField();
    if (ufGoBytes1 != 0xFFFF) {
        auto itB = block.fields.find(ufGoBytes1);
        if (itB != block.fields.end()) {
            stateUpdated = true;
            uint8_t goState = static_cast<uint8_t>(itB->second & 0xFF);
            if (shouldApplyGameObjectState(go->getServerState(), goState)) {
                go->setServerState(goState);
                if (owner_.gameObjectStateCallbackRef())
                    owner_.gameObjectStateCallbackRef()(block.guid, goState);
            }
        }
    }
    const uint16_t ufGoAnimProg = fieldIndex(UF::GAMEOBJECT_ANIMPROGRESS);
    if (ufGoAnimProg != 0xFFFF) {
        auto itProg = block.fields.find(ufGoAnimProg);
        if (itProg != block.fields.end() && !stateUpdated &&
            owner_.gameObjectAnimProgressCallbackRef()) {
            const uint8_t prog = static_cast<uint8_t>(std::min(itProg->second, 255u));
            owner_.gameObjectAnimProgressCallbackRef()(block.guid, prog);
        }
    }
    if (owner_.gameObjectArtKitCallbackRef()) {
        const uint16_t ufArtKit = fieldIndex(UF::GAMEOBJECT_ARTKIT);
        if (ufArtKit != 0xFFFF) {
            if (auto itArt = block.fields.find(ufArtKit); itArt != block.fields.end()) {
                owner_.gameObjectArtKitCallbackRef()(block.guid, itArt->second);
            }
        } else if (ufGoBytes1 != 0xFFFF) {
            if (auto itB = block.fields.find(ufGoBytes1); itB != block.fields.end()) {
                owner_.gameObjectArtKitCallbackRef()(block.guid, (itB->second >> 16) & 0xFFu);
            }
        }
    }

    applyTransportRouteClock(block);
}

void EntityController::trackActiveCritter(const UpdateBlock& block) {
    // A non-combat companion is announced only by this field on the player: it
    // gets no aura, so there is nothing in the buff bar to cancel and nothing
    // else to notice it by. Remembering which spell called it is what lets
    // casting that spell again put it away rather than summon a second one.
    if (block.guid != owner_.getPlayerGuid()) return;
    const uint16_t critterIdx = fieldIndex(UF::UNIT_FIELD_CRITTER);
    if (critterIdx == 0xFFFF) return;   // pre-WotLK: no such field, no dismiss opcode

    auto loIt = block.fields.find(critterIdx);
    auto hiIt = block.fields.find(static_cast<uint16_t>(critterIdx + 1));
    if (loIt == block.fields.end() && hiIt == block.fields.end()) return;

    const uint32_t lo = (loIt != block.fields.end()) ? loIt->second
                                                     : static_cast<uint32_t>(owner_.getActiveCritterGuid());
    const uint32_t hi = (hiIt != block.fields.end())
                            ? hiIt->second
                            : static_cast<uint32_t>(owner_.getActiveCritterGuid() >> 32);
    const uint64_t critterGuid = (static_cast<uint64_t>(hi) << 32) | lo;
    if (critterGuid == owner_.getActiveCritterGuid()) return;

    if (critterGuid == 0) {
        LOG_INFO("Companion dismissed: was guid=0x", std::hex,
                 owner_.getActiveCritterGuid(), std::dec);
        owner_.setActiveCritter(0, 0);
        return;
    }
    // Attribute it to the spell just cast from the ground, the same way the
    // mount aura is identified - a blind guess at "some spell" would make the
    // toggle fire on the wrong button.
    uint32_t summonedBy = 0;
    if (owner_.getSpellHandler()) summonedBy = owner_.getSpellHandler()->getLastGroundCastSpellId();
    owner_.setActiveCritter(critterGuid, summonedBy);
    LOG_INFO("Companion summoned: guid=0x", std::hex, critterGuid, std::dec,
             " by spell=", summonedBy);
}

void EntityController::applyTransportRouteClock(const UpdateBlock& block) {
    // A moving transport publishes where it is on its route: LEVEL is the route's
    // period in milliseconds, and the high int16 of DYNAMIC is how far through
    // that period it currently is, as a fraction of 65535.
    //
    // Without this the client animated on a clock it invented from distance over
    // speed, which is why a ferry could lap its shore several times while the
    // server's schedule caught up, and why a rider's world position - which the
    // client composes from its own idea of where the hull is - could disagree
    // with the server's.
    //
    // Both fields are WotLK-only. Nothing earlier published a transport's phase,
    // so on those expansions fieldIndex returns 0xFFFF and this does nothing.
    auto* tm = owner_.getTransportManager();
    if (!tm || !tm->getTransport(block.guid)) return;

    const uint16_t ufLevel = fieldIndex(UF::GAMEOBJECT_LEVEL);
    const uint16_t ufDynamic = fieldIndex(UF::GAMEOBJECT_DYNAMIC);
    if (ufLevel == 0xFFFF || ufDynamic == 0xFFFF) return;

    auto itPeriod = block.fields.find(ufLevel);
    auto itDynamic = block.fields.find(ufDynamic);
    if (itPeriod == block.fields.end() || itDynamic == block.fields.end()) return;

    const uint32_t periodMs = itPeriod->second;
    // Signed on the wire: -1 means "this object has no path progress to report",
    // which every non-transport GameObject sends.
    const int16_t rawProgress = static_cast<int16_t>((itDynamic->second >> 16) & 0xFFFF);
    if (periodMs == 0 || rawProgress < 0) return;

    const float phase = static_cast<float>(rawProgress) / 65535.0f;
    tm->applyServerRouteClock(block.guid, phase, periodMs);
}

// ============================================================
// Update type handlers
// ============================================================

void EntityController::resyncPlayerIfFarFromServer(const glm::vec3& serverCanonicalPos) {
    // The client owns its own position and the server echoes it back, so these
    // agree to within a step and this does nothing almost always. What it
    // catches is the case where they stop agreeing at all.
    //
    // Only the orientation was ever taken from these blocks. The position went
    // onto the player's entity and never into movementInfo, which is what the
    // client moves by and sends - so once the two diverged there was no way
    // back: the client kept walking from where it thought it was, the server
    // kept answering about where it thought the player was, and a relog put
    // the player wherever the server had them. Creatures arrive around the
    // server's position, which is why none of them are where the player is
    // standing.
    //
    // Far enough that ordinary lag cannot reach it: fifty yards is seven
    // seconds of running. Snapping on a smaller gap would fight the client's
    // own movement and rubber-band.
    constexpr float kResyncDistance = 50.0f;
    if (owner_.isOnTransport()) return;
    if (auto* movement = owner_.getMovementHandler()) {
        if (movement->isOnTaxiFlight()) return;
    }
    auto& mi = owner_.movementInfoRef();
    const glm::vec3 clientPos(mi.x, mi.y, mi.z);
    const float gap = glm::length(serverCanonicalPos - clientPos);
    if (gap <= kResyncDistance) return;

    LOG_WARNING("Player position desync: the server places the player ", gap,
                " yards away, at canonical ", serverCanonicalPos.x, ", ",
                serverCanonicalPos.y, ", ", serverCanonicalPos.z,
                " rather than ", clientPos.x, ", ", clientPos.y, ", ",
                clientPos.z, " - taking the server's");
    mi.x = serverCanonicalPos.x;
    mi.y = serverCanonicalPos.y;
    mi.z = serverCanonicalPos.z;
    if (owner_.playerPositionCorrectionCallbackRef()) {
        owner_.playerPositionCorrectionCallbackRef()(
            serverCanonicalPos.x, serverCanonicalPos.y, serverCanonicalPos.z);
    }
}

void EntityController::handleCreateObject(const UpdateBlock& block, bool& newItemCreated) {
    trackActiveCritter(block);
    pendingEvents_.clear();

    // 3a: Create entity from block type
    std::shared_ptr<Entity> entity = createEntityFromBlock(block);

    // Set position from movement block (server → canonical)
    if (block.hasMovement) {
        glm::vec3 pos = core::coords::serverToCanonical(glm::vec3(block.x, block.y, block.z));
        float oCanonical = core::coords::serverToCanonicalYaw(block.orientation);
        entity->setPosition(pos.x, pos.y, pos.z, oCanonical);
        restoreMovementSpline(block, *entity, entityManager);
        if ((entity->getType() == ObjectType::PLAYER || entity->getType() == ObjectType::UNIT) &&
            block.runSpeed > 0.0f) {
            entity->groundWalkSpeed = block.walkSpeed;
            entity->groundRunSpeed = block.runSpeed;
            entity->groundBackSpeed = block.runBackSpeed;
            entity->swimSpeed = block.swimSpeed;
            entity->swimBackSpeed = block.swimBackSpeed;
            entity->flightSpeed = block.flightSpeed;
            entity->flightBackSpeed = block.flightBackSpeed;
            entity->turnRate = block.turnRate;
        }
        LOG_DEBUG("  Position: (", pos.x, ", ", pos.y, ", ", pos.z, ")");
        if (block.guid == owner_.getPlayerGuid() && block.runSpeed > 0.1f && block.runSpeed < 100.0f) {
            if (auto* movement = owner_.getMovementHandler()) {
                movement->applyServerMovementSpeeds(
                    block.walkSpeed, block.runSpeed, block.runBackSpeed,
                    block.swimSpeed, block.swimBackSpeed, block.flightSpeed,
                    block.flightBackSpeed, block.turnRate, block.pitchRate);
            }
        }
        // 3b: Track player-on-transport state
        if (block.guid == owner_.getPlayerGuid()) {
            applyPlayerTransportState(block, entity, pos, oCanonical, false);
        }
        // 3i: Track transport-relative children so they follow parent transport motion.
        updateNonPlayerTransportAttachment(block, entity, block.objectType);
    }

    // Set fields
    for (const auto& field : block.fields) {
        entity->setField(field.first, field.second);
    }

    // Add to manager
    entityManager.addEntity(block.guid, entity);

    // Dispatch to type-specific handler
    auto* handler = getTypeHandler(block.objectType);
    if (handler) handler->onCreate(block, entity, newItemCreated);

    // Either duellist can arrive first on reconnect. Creating the local player
    // completes the pair and must refresh opponents that already exist.
    if (block.guid == owner_.getPlayerGuid()) {
        const auto ft = block.fields.find(fieldIndex(UF::UNIT_FIELD_FACTIONTEMPLATE));
        if (ft != block.fields.end()) owner_.notePlayerFactionTemplate(ft->second);
    }
    if (block.objectType == ObjectType::PLAYER) owner_.refreshUnitHostility();

    flushPendingEvents();
}

void EntityController::handleValuesUpdate(const UpdateBlock& block) {
    trackActiveCritter(block);
    auto entity = entityManager.getEntity(block.guid);
    if (!entity) {
        // Item/container entities may be absent from entityManager (e.g. server
        // only sent a partial update) but we still track them in onlineItems_.
        // Process field updates so durability/stack changes from repair aren't lost.
        if (owner_.onlineItemsRef().count(block.guid)) {
            pendingEvents_.clear();
            updateItemOnValuesUpdate(block, entity);
            flushPendingEvents();
            LOG_DEBUG("Updated orphan item fields: 0x", std::hex, block.guid, std::dec);
        }
        return;
    }
    pendingEvents_.clear();

    // Position update (common)
    if (block.hasMovement) {
        glm::vec3 pos = core::coords::serverToCanonical(glm::vec3(block.x, block.y, block.z));
        float oCanonical = core::coords::serverToCanonicalYaw(block.orientation);
        entity->setPosition(pos.x, pos.y, pos.z, oCanonical);
        restoreMovementSpline(block, *entity, entityManager);
        if ((entity->getType() == ObjectType::PLAYER || entity->getType() == ObjectType::UNIT) &&
            block.runSpeed > 0.0f) {
            entity->groundWalkSpeed = block.walkSpeed;
            entity->groundRunSpeed = block.runSpeed;
            entity->groundBackSpeed = block.runBackSpeed;
            entity->swimSpeed = block.swimSpeed;
            entity->swimBackSpeed = block.swimBackSpeed;
            entity->flightSpeed = block.flightSpeed;
            entity->flightBackSpeed = block.flightBackSpeed;
            entity->turnRate = block.turnRate;
        }
        updateNonPlayerTransportAttachment(block, entity, entity->getType());
    }

    // Set fields (common)
    for (const auto& field : block.fields) {
        entity->setField(field.first, field.second);
    }

    // Dispatch to type-specific handler
    auto* handler = getTypeHandler(entity->getType());
    if (handler) handler->onValuesUpdate(block, entity);

    flushPendingEvents();
    LOG_DEBUG("Updated entity fields: 0x", std::hex, block.guid, std::dec);
}

void EntityController::handleMovementUpdate(const UpdateBlock& block) {
            // Diagnostic: Log if we receive MOVEMENT blocks for transports
            if (transportGuids_.count(block.guid)) {
                LOG_INFO("MOVEMENT update for transport 0x", std::hex, block.guid, std::dec,
                         " pos=(", block.x, ", ", block.y, ", ", block.z, ")");
            }

            // Update entity position (server → canonical)
            auto entity = entityManager.getEntity(block.guid);
            if (entity) {
                glm::vec3 pos = core::coords::serverToCanonical(glm::vec3(block.x, block.y, block.z));
                float oCanonical = core::coords::serverToCanonicalYaw(block.orientation);
                entity->setPosition(pos.x, pos.y, pos.z, oCanonical);
                restoreMovementSpline(block, *entity, entityManager);
                if ((entity->getType() == ObjectType::PLAYER || entity->getType() == ObjectType::UNIT) &&
                    block.runSpeed > 0.0f) {
                    entity->groundWalkSpeed = block.walkSpeed;
                    entity->groundRunSpeed = block.runSpeed;
                    entity->groundBackSpeed = block.runBackSpeed;
                    entity->swimSpeed = block.swimSpeed;
                    entity->swimBackSpeed = block.swimBackSpeed;
                    entity->flightSpeed = block.flightSpeed;
                    entity->flightBackSpeed = block.flightBackSpeed;
                    entity->turnRate = block.turnRate;
                }
                LOG_DEBUG("Updated entity position: 0x", std::hex, block.guid, std::dec);

                updateNonPlayerTransportAttachment(block, entity, entity->getType());

                // 3b: Track player-on-transport state from MOVEMENT updates
                if (block.guid == owner_.getPlayerGuid()) {
                    owner_.movementInfoRef().orientation = oCanonical;
                    resyncPlayerIfFarFromServer(pos);
                    applyPlayerTransportState(block, entity, pos, oCanonical, true);
                }

                // Fire transport move callback if this is a known transport
                if (transportGuids_.count(block.guid) && owner_.transportMoveCallbackRef()) {
                    serverUpdatedTransportGuids_.insert(block.guid);
                    owner_.transportMoveCallbackRef()(block.guid, pos.x, pos.y, pos.z, oCanonical);
                }
                // Fire move callback for non-transport gameobjects.
                if (entity->getType() == ObjectType::GAMEOBJECT &&
                    transportGuids_.count(block.guid) == 0 &&
                    owner_.gameObjectMoveCallbackRef()) {
                    auto go = std::static_pointer_cast<GameObject>(entity);
                    if (block.hasPackedRotation) {
                        go->setRotation(unpackGameObjectRotation(block.packedRotation));
                    } else if (!go->hasRotation()) {
                        go->setRotation(gameObjectRotationFromCanonicalYaw(go->getOrientation()));
                    }
                    owner_.gameObjectMoveCallbackRef()(block.guid, entity->getX(), entity->getY(),
                                            entity->getZ(), entity->getOrientation(), go->effectiveRotation());
                }
                // Fire move callback for non-player units (creatures).
                // SMSG_MONSTER_MOVE handles smooth interpolated movement, but many
                // servers (especially vanilla/Turtle WoW) communicate NPC positions
                // via MOVEMENT blocks instead. Use duration=0 for an instant snap.
                if (block.guid != owner_.getPlayerGuid() &&
                    entity->getType() == ObjectType::UNIT &&
                    transportGuids_.count(block.guid) == 0 &&
                    owner_.creatureMoveCallbackRef()) {
                    owner_.creatureMoveCallbackRef()(block.guid, pos.x, pos.y, pos.z, 0);
                }
            } else {
                LOG_WARNING("MOVEMENT update for unknown entity: 0x", std::hex, block.guid, std::dec);
            }
}

void EntityController::finalizeUpdateObjectBatch(bool newItemCreated) {
    owner_.tabCycleStaleRef() = true;
    // Entity count logging disabled

    // Deferred rebuild: if new item objects were created in this packet, rebuild
    // owner_.inventoryRef() so that slot GUIDs updated earlier in the same packet can resolve.
    if (newItemCreated) {
        owner_.rebuildOnlineInventory();
    }

    // Late owner_.inventoryRef() base detection once items are known
    if (owner_.getPlayerGuid() != 0 && owner_.invSlotBaseRef() < 0 && !owner_.lastPlayerFieldsRef().empty() && !owner_.onlineItemsRef().empty()) {
        owner_.detectInventorySlotBases(owner_.lastPlayerFieldsRef());
        if (owner_.invSlotBaseRef() >= 0) {
            if (owner_.applyInventoryFields(owner_.lastPlayerFieldsRef())) {
                owner_.rebuildOnlineInventory();
            }
        }
    }
}

void EntityController::handleCompressedUpdateObject(network::Packet& packet) {
    LOG_DEBUG("Handling SMSG_COMPRESSED_UPDATE_OBJECT, packet size: ", packet.getSize());

    // First 4 bytes = decompressed size
    if (packet.getSize() < 4) {
        LOG_WARNING("SMSG_COMPRESSED_UPDATE_OBJECT too small");
        return;
    }

    uint32_t decompressedSize = packet.readUInt32();
    LOG_DEBUG("  Decompressed size: ", decompressedSize);

    // Capital cities and large raids can produce very large update packets.
    // The real WoW client handles up to ~10MB; 5MB covers all practical cases.
    if (decompressedSize == 0 || decompressedSize > 5 * 1024 * 1024) {
        LOG_WARNING("Invalid decompressed size: ", decompressedSize);
        return;
    }

    // Remaining data is zlib compressed
    size_t compressedSize = packet.getRemainingSize();
    const uint8_t* compressedData = packet.getData().data() + packet.getReadPos();

    // Decompress
    std::vector<uint8_t> decompressed(decompressedSize);
    uLongf destLen = decompressedSize;
    int ret = uncompress(decompressed.data(), &destLen, compressedData, compressedSize);

    if (ret != Z_OK) {
        LOG_WARNING("Failed to decompress UPDATE_OBJECT: zlib error ", ret);
        return;
    }

    // Create packet from decompressed data and parse it
    network::Packet decompressedPacket(wireOpcode(Opcode::SMSG_UPDATE_OBJECT), decompressed);
    decompressedPacket.setReceivedAt(packet.getReceivedAt());
    handleUpdateObject(decompressedPacket);
}
void EntityController::handleDestroyObject(network::Packet& packet) {
    LOG_DEBUG("Handling SMSG_DESTROY_OBJECT");

    DestroyObjectData data;
    if (!DestroyObjectParser::parse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_DESTROY_OBJECT");
        return;
    }

    // Remove entity
    if (entityManager.hasEntity(data.guid)) {
        if (transportGuids_.count(data.guid) > 0) {
            const bool playerAboardNow = (owner_.playerTransportGuidRef() == data.guid);
            const bool stickyAboard = (owner_.playerTransportStickyGuidRef() == data.guid && owner_.playerTransportStickyTimerRef() > 0.0f);
            const bool movementSaysAboard = (owner_.movementInfoRef().transportGuid == data.guid);
            // CMaNGOS judges visibility using the transport's static DB spawn
            // coordinate, which can be far from where a client-animated transport
            // currently is - keep all transports alive unconditionally on pre-WotLK.
            // AzerothCore (WotLK) sends legitimate destroy/recreate cycles, so only
            // preserve if the player is actually aboard.
            if (isPreWotlk() || playerAboardNow || stickyAboard || movementSaysAboard) {
                serverUpdatedTransportGuids_.erase(data.guid);
                LOG_INFO("Preserving transport on destroy: 0x", std::hex, data.guid, std::dec,
                         " now=", playerAboardNow,
                         " sticky=", stickyAboard,
                         " movement=", movementSaysAboard);
                return;
            }
        }
        owner_.releaseTotem(data.guid);
        // Mirror out-of-range handling: invoke render-layer despawn callbacks before entity removal.
        uint64_t destroyedPetSummoner = 0;
        auto entity = entityManager.getEntity(data.guid);
        if (entity) {
            if (entity->getType() == ObjectType::UNIT) {
                if (const uint16_t lo = fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_LO); lo != 0xFFFF) {
                    destroyedPetSummoner = static_cast<uint64_t>(entity->getField(lo)) |
                                           (static_cast<uint64_t>(entity->getField(fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_HI))) << 32);
                }
                owner_.mirrorImageDataRef().erase(data.guid);
                if (owner_.creatureDespawnCallbackRef()) {
                    owner_.creatureDespawnCallbackRef()(data.guid);
                }
            } else if (entity->getType() == ObjectType::PLAYER) {
                mirrorGroupMemberState(*entity);
                // Player entities also need renderer cleanup on DESTROY_OBJECT, not just out-of-range.
                if (owner_.playerDespawnCallbackRef()) owner_.playerDespawnCallbackRef()(data.guid);
                owner_.otherPlayerVisibleItemEntriesRef().erase(data.guid);
                owner_.otherPlayerVisibleEnchantsRef().erase(data.guid);
                owner_.otherPlayerVisibleDirtyRef().erase(data.guid);
                owner_.otherPlayerMoveTimeMsRef().erase(data.guid);
                owner_.inspectedPlayerItemEntriesRef().erase(data.guid);
                owner_.pendingAutoInspectRef().erase(data.guid);
                pendingNameQueries.erase(data.guid);
                if (owner_.getSocialHandler()) owner_.getSocialHandler()->requestPartyMemberStats(data.guid);
            } else if (entity->getType() == ObjectType::GAMEOBJECT && owner_.gameObjectDespawnCallbackRef()) {
                owner_.gameObjectDespawnCallbackRef()(data.guid);
            } else if (entity->getType() == ObjectType::CORPSE && owner_.playerDespawnCallbackRef()) {
                owner_.playerDespawnCallbackRef()(data.guid);
            } else if (entity->getType() == ObjectType::DYNAMICOBJECT && owner_.getSpellHandler()) {
                owner_.getSpellHandler()->hidePersistentArea(data.guid);
            }
        }
        if (transportGuids_.count(data.guid) > 0) {
            transportGuids_.erase(data.guid);
            serverUpdatedTransportGuids_.erase(data.guid);
            if (owner_.playerTransportGuidRef() == data.guid) {
                owner_.clearPlayerTransport();
            }
        }
        owner_.clearTransportAttachment(data.guid);
        entityManager.removeEntity(data.guid);
        lastFieldUnitAuras_.erase(data.guid);
        if (destroyedPetSummoner != 0 && destroyedPetSummoner != owner_.getPlayerGuid()) {
            for (const auto& token : unitEventTokens(owner_, destroyedPetSummoner)) {
                if (token.rfind("party", 0) == 0 || token.rfind("raid", 0) == 0) {
                    owner_.fireAddonEvent("UNIT_PET", {token});
                }
            }
        }
        LOG_INFO("Destroyed entity: 0x", std::hex, data.guid, std::dec,
                 " (", (data.isDeath ? "death" : "despawn"), ")");
    } else {
        LOG_DEBUG("Destroy object for unknown entity: 0x", std::hex, data.guid, std::dec);
    }

    // Clean up auto-attack and target if destroyed entity was our target
    if (owner_.getCombatHandler() && data.guid == owner_.getCombatHandler()->getAutoAttackTargetGuid()) {
        owner_.stopAutoAttack();
    }
    if (data.guid == owner_.getTargetGuid() && !owner_.isGroupMember(data.guid)) {
        owner_.clearTarget();
    }
    if (owner_.getCombatHandler()) owner_.getCombatHandler()->removeHostileAttacker(data.guid);

    // Remove online item/container tracking
    owner_.containerContentsRef().erase(data.guid);
    if (owner_.onlineItemsRef().erase(data.guid)) {
        owner_.rebuildOnlineInventory();
    }

    // Clean up quest giver status
    // QuestHandler's map, which is the one every reader forwards to.
    // GameHandler's same-named member is dead, so erasing there left a
    // despawned quest giver's mark behind on whatever took its place.
    if (auto* qh = owner_.getQuestHandler()) qh->npcQuestStatusRef().erase(data.guid);

    // Remove combat text entries referencing the destroyed entity so floating
    // damage numbers don't linger after the source/target despawns.
    if (owner_.getCombatHandler()) owner_.getCombatHandler()->removeCombatTextForGuid(data.guid);

    // Clean up unit cast state and cached auras for the destroyed unit
    if (owner_.getSpellHandler()) {
        owner_.getSpellHandler()->removeUnitCastState(data.guid);
        if (data.guid != owner_.getPlayerGuid() && !owner_.isGroupMember(data.guid)) {
            owner_.getSpellHandler()->removeUnitAuraCache(data.guid);
            if (data.guid == owner_.getFocusGuid()) owner_.fireAddonEvent("UNIT_AURA", {"focus"});
        }
    }
    // Clean up cached auras
    if (owner_.getSpellHandler()) owner_.getSpellHandler()->removeUnitAuraCache(data.guid);

    owner_.tabCycleStaleRef() = true;
}

// Name Queries
// ============================================================

void EntityController::queryPlayerName(uint64_t guid) {
    // If already cached, apply the name to the entity (handles entity recreation after
    // moving out/in range - the entity object is new but the cached name is valid).
    auto cacheIt = playerNameCache.find(guid);
    if (cacheIt != playerNameCache.end()) {
        auto entity = entityManager.getEntity(guid);
        if (entity && entity->getType() == ObjectType::PLAYER) {
            auto player = std::static_pointer_cast<Player>(entity);
            if (player->getName().empty()) {
                player->setName(cacheIt->second);
            }
        }
        return;
    }
    if (pendingNameQueries.count(guid)) return;
    if (!owner_.isInWorld()) {
        LOG_INFO("queryPlayerName: skipped guid=0x", std::hex, guid, std::dec,
                 " owner_.getState()=", worldStateName(owner_.getState()), " owner_.getSocket()=", (owner_.getSocket() ? "yes" : "no"));
        return;
    }

    LOG_INFO("queryPlayerName: sending CMSG_NAME_QUERY for guid=0x", std::hex, guid, std::dec);
    pendingNameQueries.insert(guid);
    auto packet = NameQueryPacket::build(guid);
    owner_.getSocket()->send(packet);
}

void EntityController::queryCreatureInfo(uint32_t entry, uint64_t guid) {
    if (creatureInfoCache.count(entry) || pendingCreatureQueries.count(entry)) return;
    if (!owner_.isInWorld()) return;

    pendingCreatureQueries.insert(entry);
    auto packet = CreatureQueryPacket::build(entry, guid);
    owner_.getSocket()->send(packet);
}

// A quest giver object's status chooses its cursor (Quest, QuestTurnIn or the
// gear), as a quest giver NPC's does. Original 2.4.3 (pair 0): Wanted Poster
// 186426 with an available quest shows Quest; Skull Pile 185913 without one
// shows the gear.
void EntityController::queryGameObjectQuestStatus(uint64_t guid, uint32_t type) {
    constexpr uint32_t kGameObjectTypeQuestGiver = 2;
    if (type != kGameObjectTypeQuestGiver || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_QUESTGIVER_STATUS_QUERY));
    packet.writeUInt64(guid);
    owner_.getSocket()->send(packet);
}

void EntityController::queryGameObjectInfo(uint32_t entry, uint64_t guid) {
    if (gameObjectInfoCache_.count(entry) || pendingGameObjectQueries_.count(entry)) return;
    if (!owner_.isInWorld()) return;

    pendingGameObjectQueries_.insert(entry);
    auto packet = GameObjectQueryPacket::build(entry, guid);
    owner_.getSocket()->send(packet);
}

std::string EntityController::getCachedPlayerName(uint64_t guid) const {
    return std::string(lookupName(guid));
}

std::string EntityController::getCachedCreatureName(uint32_t entry) const {
    auto it = creatureInfoCache.find(entry);
    return (it != creatureInfoCache.end()) ? it->second.name : "";
}
void EntityController::handleNameQueryResponse(network::Packet& packet) {
    NameQueryResponseData data;
    if (!owner_.getPacketParsers() || !owner_.getPacketParsers()->parseNameQueryResponse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_NAME_QUERY_RESPONSE (size=", packet.getSize(), ")");
        return;
    }

    pendingNameQueries.erase(data.guid);

    LOG_INFO("Name query response: guid=0x", std::hex, data.guid, std::dec,
             " found=", static_cast<int>(data.found), " name='", data.name, "'",
             " race=", static_cast<int>(data.race), " class=", static_cast<int>(data.classId));

    if (data.isValid()) {
        playerNameCache[data.guid] = data.name;
        // Cache class/race from name query for UnitClass/UnitRace fallback,
        // and the gender an NPC's $g switch chooses by.
        if (data.classId != 0 || data.race != 0) {
            playerClassRaceCache_[data.guid] = {.classId = data.classId, .raceId = data.race,
                                                .gender = data.gender};
        }
        if (owner_.getSocialHandler()) {
            owner_.getSocialHandler()->onPlayerNameResolved(data.guid, data.name, data.race, data.classId);
        }
        for (const auto& row : owner_.tbcLfg().results) {
            if (row.guid == data.guid || std::any_of(row.members.begin(), row.members.end(),
                    [&data](const auto& member) { return member.guid == data.guid; })) {
                owner_.fireAddonEvent("UPDATE_LFG_LIST", {});
                break;
            }
        }
        // Chat lines held back for this name can go out now, with it on them.
        // After the cache above, which a held NPC line reads for its $-tokens.
        if (owner_.getChatHandler()) owner_.getChatHandler()->flushChatAwaitingName(data.guid);
        // Update entity name
        auto entity = entityManager.getEntity(data.guid);
        if (entity && entity->getType() == ObjectType::PLAYER) {
            auto player = std::static_pointer_cast<Player>(entity);
            player->setName(data.name);
        }

        // Backfill chat history entries that arrived before we knew the name.
        if (owner_.getChatHandler()) {
            for (auto& msg : owner_.getChatHandler()->getChatHistory()) {
                if (msg.senderGuid == data.guid && msg.senderName.empty()) {
                    msg.senderName = data.name;
                }
            }
        }

        // Backfill whisper reply target if the name arrived after the whisper.
        if (owner_.lastWhisperSenderGuidRef() == data.guid && owner_.lastWhisperSenderRef().empty()) {
            owner_.lastWhisperSenderRef() = data.name;
        }

        // Backfill mail inbox sender names
        bool updatedInboxSender = false;
        for (auto& mail : owner_.mailInboxRef()) {
            if (mail.messageType == 0 && mail.senderGuid == data.guid) {
                mail.senderName = data.name;
                updatedInboxSender = true;
            }
        }
        if (updatedInboxSender && owner_.isMailboxOpen()) {
            owner_.fireAddonEvent("MAIL_INBOX_UPDATE", {});
        }
        for (const auto& sender : owner_.getPendingMailSenders()) {
            const uint64_t senderGuid = sender.senderGuid != 0
                ? sender.senderGuid
                : static_cast<uint64_t>(sender.senderId);
            if (sender.messageType == 0 && senderGuid == data.guid) {
                owner_.fireAddonEvent("UPDATE_PENDING_MAIL", {});
                break;
            }
        }

        // Backfill friend list: if this GUID came from a friend list packet,
        // register the name in owner_.friendsCacheRef() now that we know it.
        if (owner_.friendGuidsRef().count(data.guid)) {
            owner_.friendsCacheRef()[data.name] = data.guid;
        }

        // Backfill ignore list: SMSG_IGNORE_LIST only contains GUIDs, so
        // ignoreCache (name→guid for UI) is populated here once names resolve.
        if (owner_.ignoreListGuidsRef().count(data.guid)) {
            owner_.ignoreCacheRef()[data.name] = data.guid;
        }

        // And the contact rows themselves, which SMSG_CONTACT_LIST delivers as
        // guids. Without this a friend or ignored player whose name was not
        // already known stayed a nameless row (pair 11: offline friends drew
        // as " - Offline"). Each list redraws on its own event.
        bool friendNamed = false, ignoreNamed = false;
        for (auto& contact : owner_.contactsRef()) {
            if (contact.guid != data.guid || contact.name == data.name) continue;
            contact.name = data.name;
            friendNamed |= contact.isFriend();
            ignoreNamed |= contact.isIgnored();
        }
        if (owner_.getChatHandler()) owner_.getChatHandler()->onPlayerName(data.guid, data.name);
        if (friendNamed) owner_.fireAddonEvent("FRIENDLIST_UPDATE", {});
        if (ignoreNamed) owner_.fireAddonEvent("IGNORELIST_UPDATE", {});

        // Fire UNIT_NAME_UPDATE so nameplate/unit frame addons know the name is available
        if (owner_.addonEventCallbackRef()) {
            for (const auto& unitId : unitEventTokens(owner_, data.guid))
                owner_.fireAddonEvent("UNIT_NAME_UPDATE", {unitId});
        }
    }
}

/// Whether a quest in the log is waiting on this name.
///
/// The log and the tracker draw an objective as "<name> slain: 3/8", and the
/// name is whatever the creature or game object query answers. Both are drawn
/// long before the answer arrives, and neither looks again on its own - so an
/// objective built while the query was out kept the bare word "Creature" until
/// something else happened to that quest. This is what tells them to look.
static bool questObjectiveNames(const std::vector<GameHandler::QuestLogEntry>& log,
                                uint32_t entry, bool isGameObject) {
    for (const auto& quest : log) {
        for (const auto& obj : quest.killObjectives) {
            if (obj.npcOrGoId == 0 || obj.required == 0) continue;
            if ((obj.npcOrGoId < 0) != isGameObject) continue;
            if (static_cast<uint32_t>(std::abs(obj.npcOrGoId)) == entry) return true;
        }
    }
    return false;
}

void EntityController::handleCreatureQueryResponse(network::Packet& packet) {
    CreatureQueryResponseData data;
    if (!owner_.getPacketParsers()->parseCreatureQueryResponse(packet, data)) return;

    pendingCreatureQueries.erase(data.entry);

    if (data.isValid()) {
        creatureInfoCache[data.entry] = data;
        // Update all unit entities with this entry
        for (auto& [guid, entity] : entityManager.getEntities()) {
            if (entity->getType() == ObjectType::UNIT) {
                auto unit = std::static_pointer_cast<Unit>(entity);
                if (unit->getEntry() == data.entry) {
                    if (!unit->hasPetName()) unit->setName(data.name);
                    // The rank came with this response, and UnitClassification
                    // reads it from the cache just filled. A unit targeted
                    // before its query came back answered "normal" until now -
                    // so an elite or a rare drew a plain border and kept it,
                    // because the frame only rechecks when told to.
                    //
                    // Only for a unit the interface has a token for: the frame
                    // compares the argument against its own unit and ignores
                    // anything else, and most of a zone is neither targeted nor
                    // focused.
                    const std::string unitId = owner_.guidToUnitId(guid);
                    if (!unitId.empty() && owner_.addonEventCallbackRef()) {
                        owner_.addonEventCallbackRef()("UNIT_CLASSIFICATION_CHANGED", {unitId});
                    }
                }
            }
        }
        // A companion may have been waiting on exactly this. A companion's
        // creature id is a template entry and the model frame needs a display
        // id, so GetCompanionInfo answers zero until the query comes back -
        // and the tab only re-reads when told. Without this the model appeared
        // on the next login and not before.
        //
        // With the kind, because the event carries it and the tab re-reads the
        // list it names: a mount's answer announced as a critter's left the
        // mount tab holding the zero it started with.
        const std::string kind = owner_.companionKindForCreature(data.entry);
        if (!kind.empty() && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("COMPANION_UPDATE", {kind});
        }
        // An objective that had no name for what it is about now has one.
        if (owner_.addonEventCallbackRef() &&
            questObjectiveNames(owner_.getQuestLog(), data.entry, false)) {
            owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        }
        // A stabled pet's family icon, diet, and 3D model display ID come from
        // this creature template response; refresh PetStableFrame when it lands.
        if (owner_.isStableWindowOpen() && owner_.addonEventCallbackRef()) {
            for (const auto& pet : owner_.getStabledPets()) {
                if (pet.entry == data.entry) {
                    owner_.addonEventCallbackRef()("PET_STABLE_UPDATE", {});
                    break;
                }
            }
        }
        for (const auto& sender : owner_.getPendingMailSenders()) {
            if (sender.messageType == 3 && sender.senderId == data.entry) {
                owner_.fireAddonEvent("UPDATE_PENDING_MAIL", {});
                break;
            }
        }
        if (owner_.isMailboxOpen()) {
            for (const auto& mail : owner_.getMailInbox()) {
                if (mail.messageType == 3 && mail.senderEntry == data.entry) {
                    owner_.fireAddonEvent("MAIL_INBOX_UPDATE", {});
                    break;
                }
            }
        }
    }
}

// ============================================================
// GameObject Query
// ============================================================

void EntityController::handleGameObjectQueryResponse(network::Packet& packet) {
    GameObjectQueryResponseData data;
    bool ok = owner_.getPacketParsers() ? owner_.getPacketParsers()->parseGameObjectQueryResponse(packet, data)
                             : GameObjectQueryResponseParser::parse(packet, data);
    if (!ok) return;

    pendingGameObjectQueries_.erase(data.entry);

    if (data.isValid()) {
        gameObjectInfoCache_[data.entry] = data;
        // Update all gameobject entities with this entry
        for (auto& [guid, entity] : entityManager.getEntities()) {
            if (entity->getType() == ObjectType::GAMEOBJECT) {
                auto go = std::static_pointer_cast<GameObject>(entity);
                if (go->getEntry() == data.entry) {
                    go->setName(data.name);
                    queryGameObjectQuestStatus(guid, data.type);
                }
            }
        }

        // The model was spawned from the display id before this response arrived,
        // so anything keyed off the game object's type has to be revisited now.
        if (owner_.gameObjectInfoCallbackRef()) owner_.gameObjectInfoCallbackRef()(data.entry);

        // ...including a sign somebody clicked while this was in flight. The
        // click was kept rather than dropped, so it is answered now.
        if (!pendingPageTextGuids_.empty()) {
            std::vector<uint64_t> ready;
            for (uint64_t waiting : pendingPageTextGuids_) {
                auto entity = entityManager.getEntity(waiting);
                if (!entity || entity->getType() != ObjectType::GAMEOBJECT) {
                    ready.push_back(waiting);   // gone; drop it
                    continue;
                }
                if (std::static_pointer_cast<GameObject>(entity)->getEntry() == data.entry) {
                    ready.push_back(waiting);
                }
            }
            for (uint64_t guid : ready) {
                pendingPageTextGuids_.erase(guid);
                if (entityManager.getEntity(guid)) showGameObjectPageText(guid);
            }
        }
        for (const auto& sender : owner_.getPendingMailSenders()) {
            if (sender.messageType == 4 && sender.senderId == data.entry) {
                owner_.fireAddonEvent("UPDATE_PENDING_MAIL", {});
                break;
            }
        }
        if (owner_.isMailboxOpen()) {
            for (const auto& mail : owner_.getMailInbox()) {
                if (mail.messageType == 4 && mail.senderEntry == data.entry) {
                    owner_.fireAddonEvent("MAIL_INBOX_UPDATE", {});
                    break;
                }
            }
        }

        // And the same for an objective that names this one - a chest to open
        // rather than a creature to kill.
        if (owner_.addonEventCallbackRef() &&
            questObjectiveNames(owner_.getQuestLog(), data.entry, true)) {
            owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        }

        // MO_TRANSPORT (type 15): assign TaxiPathNode path if available.
        //
        // This is the only route a zeppelin or a continent ship ever gets -
        // none of them has a TransportAnimation.dbc entry - so every way it
        // can fail leaves a transport standing at its dock, and every one of
        // them used to be silent or at debug level. Said once per entry.
        const uint32_t mapId = owner_.getCurrentMapId();
        if (data.type == 15 && owner_.getTransportManager()) {
            static std::set<uint32_t> saidRoute;
            const bool sayThis = saidRoute.insert(data.entry).second;
            const uint32_t taxiPathId = data.hasData ? data.data[0] : 0u;
            if (taxiPathId == 0) {
                if (sayThis) {
                    LOG_WARNING("MO_TRANSPORT entry=", data.entry,
                                " carries no taxiPathId (hasData=", data.hasData ? 1 : 0,
                                ") - it has no route to fly and will stay docked");
                }
            } else if (!owner_.getTransportManager()->hasTaxiPathForMap(taxiPathId, mapId)) {
                if (sayThis) {
                    LOG_WARNING("MO_TRANSPORT entry=", data.entry, " taxiPathId=", taxiPathId,
                                " has no TaxiPathNode segment on map ", mapId,
                                " (the path exists on some map: ",
                                owner_.getTransportManager()->hasTaxiPath(taxiPathId) ? 1 : 0, ")");
                }
            } else if (owner_.getTransportManager()->assignTaxiPathToTransport(
                           data.entry, taxiPathId, mapId, data.data[1], data.data[2])) {
                if (sayThis) {
                    LOG_WARNING("MO_TRANSPORT entry=", data.entry, " assigned TaxiPathNode path ",
                                taxiPathId, " on map ", mapId);
                }
            } else if (sayThis) {
                LOG_WARNING("MO_TRANSPORT entry=", data.entry, " has TaxiPathNode path ",
                            taxiPathId, " on map ", mapId,
                            " but no transport registered under that entry took it");
            }
        }
    }
}

void EntityController::handleGameObjectPageText(network::Packet& packet) {
    if (!packet.hasRemaining(8)) return;
    showGameObjectPageText(packet.readUInt64());
}

void EntityController::showGameObjectPageText(uint64_t guid) {
    auto entity = entityManager.getEntity(guid);
    if (!entity || entity->getType() != ObjectType::GAMEOBJECT) return;

    auto go = std::static_pointer_cast<GameObject>(entity);
    uint32_t entry = go->getEntry();
    if (entry == 0) return;

    auto cacheIt = gameObjectInfoCache_.find(entry);
    if (cacheIt == gameObjectInfoCache_.end()) {
        pendingPageTextGuids_.insert(guid);
        queryGameObjectInfo(entry, guid);
        LOG_WARNING("Read object 0x", std::hex, guid, std::dec, " entry=", entry,
                    ": no metadata yet, asked for it and will read when it lands");
        return;
    }

    const GameObjectQueryResponseData& info = cacheIt->second;
    uint32_t pageId = 0;
    // AzerothCore layout:
    // type 9 (TEXT): data[0]=pageID
    // type 10 (GOOBER): data[7]=pageId
    // The backing sits two words behind the page in both layouts, which is the
    // whole of what tells a stone tablet from a parchment letter on screen.
    uint32_t pageMaterial = 0;
    if (info.type == 9)       { pageId = info.data[0]; pageMaterial = info.data[2]; }
    else if (info.type == 10) { pageId = info.data[7]; pageMaterial = info.data[9]; }

    // At warning, because this is the whole of why a sign says nothing: the
    // type decides where the page id is, and an object that is not a 9 or a 10
    // has none to find. The default log carries warnings only, so an INFO line
    // here answers nobody.
    LOG_WARNING("Read object '", info.name, "' entry=", entry, " type=", info.type,
                " pageId=", pageId, " hasData=", info.hasData);

    if (pageId != 0 && owner_.getSocket() && owner_.getState() == WorldState::IN_WORLD) {
        owner_.clearBook();
        // Readable books open locally for this reader; server state stays READY.
        // Goobers retain their server-controlled interaction animation.
        if (info.type == 9) owner_.setReadingGameObject(guid);
        owner_.setBookTitle(info.name);
        owner_.setBookMaterial(pageMaterial);
        auto req = PageTextQueryPacket::build(pageId, guid);
        owner_.getSocket()->send(req);
        return;
    }

    if (!info.name.empty()) {
        owner_.addSystemChatMessage(info.name);
    }
}

void EntityController::handlePageTextQueryResponse(network::Packet& packet) {
    PageTextQueryResponseData data;
    if (!PageTextQueryResponseParser::parse(packet, data)) {
        // The other two ways a read ends with an empty page, and the two that
        // nothing else can report: the request went out, the server answered,
        // and the answer was dropped here. Silence at this point is
        // indistinguishable from a server that never replied.
        LOG_WARNING("handlePageTextQueryResponse: could not parse the reply - "
                    "the page it carries is lost and the reader stays empty");
        return;
    }

    if (!data.isValid()) {
        LOG_WARNING("handlePageTextQueryResponse: reply carries page id 0, "
                    "which is the server saying it has no such page");
        return;
    }

    // Kept as sent: ItemTextGetText fills in its $-tokens, as native does.

    // Append page if not already collected
    bool alreadyHave = false;
    for (const auto& bp : owner_.bookPagesRef()) {
        if (bp.pageId == data.pageId) { alreadyHave = true; break; }
    }
    if (!alreadyHave) {
        owner_.bookPagesRef().push_back({.pageId = data.pageId, .text = data.text});
    }

    // Follow the chain: if there's a next page we haven't fetched yet, request it
    if (data.nextPageId != 0) {
        bool nextHave = false;
        for (const auto& bp : owner_.bookPagesRef()) {
            if (bp.pageId == data.nextPageId) { nextHave = true; break; }
        }
        if (!nextHave && owner_.getSocket() && owner_.getState() == WorldState::IN_WORLD) {
            auto req = PageTextQueryPacket::build(data.nextPageId, owner_.getPlayerGuid());
            owner_.getSocket()->send(req);
        }
    }
    // Tell the interface, which is otherwise never told about a book at all.
    // The mail path fires these two from InventoryHandler and FrameXML's
    // ItemTextFrame is wired to them; a book arrives on a different opcode and
    // fired nothing, so with the Book element handed over there was nothing to
    // read. BEGIN on the first page - the frame clears itself and picks its
    // material on that - and READY on every page, since each one that lands is
    // another the reader can turn to.
    if (owner_.addonEventCallbackRef()) {
        if (owner_.bookPagesRef().size() == 1) {
            owner_.addonEventCallbackRef()("ITEM_TEXT_BEGIN", {});
        }
        owner_.addonEventCallbackRef()("ITEM_TEXT_READY", {});
    }
    LOG_DEBUG("handlePageTextQueryResponse: pageId=", data.pageId,
              " nextPage=", data.nextPageId,
              " totalPages=", owner_.bookPagesRef().size());
}


} // namespace game
} // namespace wowee
