#pragma once

#include "core/unit_size.hpp"
#include "core/player_illusion.hpp"

#include "game/character.hpp"
#include "core/creature_scale.hpp"
#include "game/game_services.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/char_sections.hpp"
#include "rendering/animation/ground_direction.hpp"
#include "rendering/animation/turn_shuffle.hpp"
#include "rendering/animation/weapon_type.hpp"
#include "rendering/gameobject_artkit.hpp"
#include "rendering/unit_shadow.hpp"
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <chrono>
#include <optional>
#include <future>
#include <mutex>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace wowee {

// Forward declarations
namespace rendering { class Renderer; }
namespace pipeline { class AssetManager; struct M2Model; struct WMOModel; }
namespace audio { enum class VoiceType; }
namespace game { class GameHandler; class Unit; class Entity; struct MirrorImageData; }

namespace core {

/// Resolve the CharacterRenderer instance ID that owns a remote unit's visible
/// mesh, SpellVisualSystem aura StateKits, and stealth/gait animation queries.
/// Morphed players (`UNIT_FIELD_DISPLAYID != UNIT_FIELD_NATIVEDISPLAYID`) attach
/// aura StateKits (e.g. Whirlwind StateKit 370 -> LoopSpellArt 126) and play
/// combat/spell animations on `drawnInstanceId` (`playerMorphs_[guid].instanceId`)
/// while keeping their hidden base racial mesh in `playerInstanceId`.
[[nodiscard]] constexpr uint32_t resolveRemoteUnitVisualInstanceId(
    uint32_t drawnInstanceId,
    uint32_t creatureInstanceId,
    uint32_t playerInstanceId) noexcept {
    if (drawnInstanceId != 0) return drawnInstanceId;
    if (creatureInstanceId != 0) return creatureInstanceId;
    return playerInstanceId;
}

class Application;

class EntitySpawner {
public:
    EntitySpawner(rendering::Renderer* renderer,
                  pipeline::AssetManager* assetManager,
                  game::GameHandler* gameHandler,
                  game::GameServices* gameServices);
    ~EntitySpawner();

    EntitySpawner(const EntitySpawner&) = delete;
    EntitySpawner& operator=(const EntitySpawner&) = delete;

    // Lifecycle
    void initialize();   // Build DBC lookups
    void update();       // Process all spawn/despawn queues (called from Application::update)
    void shutdown();     // Clear all instances and queues

    // Queue-based spawn API (called from GameHandler callbacks)
    void queueCreatureSpawn(uint64_t guid, uint32_t displayId,
                            float x, float y, float z, float orientation, float scale = 1.0f);
    void queuePlayerSpawn(uint64_t guid, uint8_t raceId, uint8_t genderId,
                          uint32_t appearanceBytes, uint8_t facialFeatures,
                          float x, float y, float z, float orientation);
    void queueGameObjectSpawn(uint64_t guid, uint32_t entry, uint32_t displayId,
                              float x, float y, float z, float orientation, float scale = 1.0f,
                              const glm::quat& rotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
    void queuePlayerEquipment(uint64_t guid,
                              const std::array<uint32_t, 19>& displayInfoIds,
                              const std::array<uint8_t, 19>& inventoryTypes);

    // Immediate despawn
    void despawnCreature(uint64_t guid);
    /// The server removed this unit (destroy or out of range). A corpse fades
    /// out over rendering::kUnitFadeSeconds; anything else goes at once.
    void despawnCreatureFromServer(uint64_t guid);
    void despawnPlayer(uint64_t guid);
    void despawnGameObject(uint64_t guid);
    /// The server removed this object (destroy or out of range): a model
    /// fades out over rendering::kGameObjectFadeSeconds; transports, WMOs and
    /// objects not yet drawn go at once.
    void despawnGameObjectFromServer(uint64_t guid);
    /// SMSG_GAMEOBJECT_DESPAWN_ANIM (0x215): plays AnimationData::DESPAWN (157)
    /// to completion when the M2 authors it (deferring fade-out across an
    /// immediate OUT_OF_RANGE), otherwise begins fade-out immediately.
    void playGameObjectDespawnAnim(uint64_t guid);
    /// Current fade opacity (0..1) of a live or fading-in GameObject (1.0 if fully visible).
    [[nodiscard]] float getGameObjectFade(uint64_t guid) const;

    // Re-evaluate the animation policy for spawned game objects of this entry.
    // Called when a GAMEOBJECT_QUERY_RESPONSE finally supplies the type that the
    // policy depends on; harmless if nothing of that entry is waiting.
    void onGameObjectInfoReceived(uint32_t entry);

private:
    /// GAMEOBJECT_TYPE_DUNGEON_DIFFICULTY (31) is drawn only while its data1
    /// difficulty is the player's dungeon difficulty. False while the type is
    /// unknown; onGameObjectInfoReceived settles it.
    [[nodiscard]] bool gameObjectHiddenByDifficulty(uint32_t entry) const;
    /// Remove the DUNGEON_DIFFICULTY objects of the other difficulty and queue
    /// those of the current one again.
    void applyDungeonDifficulty();
    /// What applyDungeonDifficulty last applied; UINT32_MAX before the first.
    uint32_t appliedDungeonDifficulty_ = 0xFFFFFFFFu;
    // Freeze or animate a spawned game object based on its type, deferring the
    // decision when the type has not been queried yet.
    void applyGameObjectAnimationPolicy(uint64_t guid, uint32_t entry, uint32_t instanceId);
    void clearRemoteMotionState(uint64_t guid);

public:

    // Clear all queues and instances (logout, reconnect)
    void clearAllQueues();
    void despawnAllCreatures();
    void despawnAllPlayers();
    void despawnAllGameObjects();

    // Full reset - despawns entities, waits for async loads, clears all state.
    // Used by logoutToLogin() and loadOnlineWorldTerrain() for clean slate.
    void resetAllState();

    // Rebuild lookup tables (for reloadExpansionData after expansion change)
    void rebuildLookups();

    // Check if any spawn/async work is still pending
    bool hasWorkPending() const;

    // Status queries
    bool isCreatureSpawned(uint64_t guid) const { return creatureInstances_.count(guid) > 0; }
    bool isCreaturePending(uint64_t guid) const { return pendingCreatureSpawnGuids_.count(guid) > 0; }
    bool isPlayerSpawned(uint64_t guid) const { return playerInstances_.count(guid) > 0; }
    bool isPlayerPending(uint64_t guid) const { return pendingPlayerSpawnGuids_.count(guid) > 0; }
    bool isGameObjectSpawned(uint64_t guid) const { return gameObjectInstances_.count(guid) > 0; }

    /// What the server says a game object is doing: open, closed, destroyed.
    ///
    /// A door is a pose. The state arrives twice - once in the create block for
    /// an object that is already open when it comes into view, and again
    /// whenever it changes - and the first of those used to arrive before the
    /// model existed and was dropped, so every door in the world was drawn in
    /// its closed pose however the server had it.
    void applyGameObjectState(uint64_t guid, uint8_t goState);
    void applyGameObjectAnimProgress(uint64_t guid, uint8_t animProgress);
    void applyGameObjectArtKit(uint64_t guid, uint32_t artKitId);
    void playGameObjectStateSound(uint64_t guid, uint8_t goState);
    void playGameObjectCustomSound(uint64_t guid, uint32_t customIndex);
    /// gameObjectActiveShowsDestroy's pose for a state-driven object without
    /// Open/Opened: Destroy held for ACTIVE, Stand otherwise. False (nothing
    /// done) when the rule does not apply to this type and model.
    bool applyGameObjectDestroyPose(uint32_t instanceId, uint32_t goType, uint8_t goState,
                                    bool skipToEnd);

    /// Creatures the server has announced that are not spawned yet.
    size_t pendingCreatureSpawnCount() const { return pendingCreatureSpawns_.size(); }

    // Quick instance ID lookups (returns 0 if not found)
    uint32_t getCreatureInstanceId(uint64_t guid) const {
        auto it = creatureInstances_.find(guid); return (it != creatureInstances_.end()) ? it->second : 0;
    }
    uint32_t getPlayerInstanceId(uint64_t guid) const {
        auto it = playerInstances_.find(guid); return (it != playerInstances_.end()) ? it->second : 0;
    }

    // Render bounds/position queries (used by click targeting, etc.)
    bool getRenderBoundsForGuid(uint64_t guid, glm::vec3& outCenter, float& outRadius) const;
    /// Ground selection circle radius, build 8606 rule (core/unit_size.hpp):
    /// the CreatureModelData GeoBox of the unit's display, joined with its
    /// mount's when mounted, at the unit's object scale. False when the unit
    /// or its model size is not known.
    bool getSelectionRadiusForGuid(uint64_t guid, float& outRadius) const;
    /// The box and scale that radius is measured from: the display's
    /// CreatureModelData GeoBox (joined with the mount's when mounted) and
    /// the unit's object scale. False when the unit or its size is unknown.
    bool getUnitGeoBoxForGuid(uint64_t guid, ModelGeoBox& outBox, float& outScale) const;
    /// Ground blob shadows of every drawn unit this frame
    /// (rendering/unit_shadow.hpp).
    std::vector<rendering::UnitShadowBlob> collectUnitShadows() const;
    float getPlayerSwimmingDepth() const;
    float getUnitSwimmingDepth(uint64_t guid, uint32_t instanceId) const;
    uint32_t characterInstanceIdForGuid(uint64_t guid) const;
    /// The instance at the unit's own position: its mount's when riding (the
    /// rider sits raised in the saddle), else its character instance.
    uint32_t groundInstanceIdForGuid(uint64_t guid) const;
    /// The instance drawn for the unit: a morphed player's creature model,
    /// else its character instance. Mouse picking tests this and mountInstanceIdForGuid.
    uint32_t drawnInstanceIdForGuid(uint64_t guid) const;
    /// The mount instance carried by a mounted local player, remote player, or
    /// mounted creature (0 when unmounted).
    uint32_t mountInstanceIdForGuid(uint64_t guid) const;
    bool getRenderFootZForGuid(uint64_t guid, float& outFootZ) const;
    bool getRenderPositionForGuid(uint64_t guid, glm::vec3& outPos) const;

    // Display data lookups
    bool areCreatureLookupsBuilt() const { return creatureLookupsBuilt_; }
    bool areGameObjectLookupsBuilt() const { return gameObjectLookupsBuilt_; }
    std::string getModelPathForDisplayId(uint32_t displayId) const;
    /// Custom 2D portrait icon path from CreatureDisplayInfo.dbc col 9
    /// (`PortraitTextureName`), or empty when the display renders a 3D head.
    std::string getPortraitTexturePath(uint32_t displayId) const;
    /// The skin textures a creature display wears, by M2 texture type - 11,
    /// 12 and 13 are skin1, skin2 and skin3 in CreatureDisplayInfo.dbc.
    ///
    /// A creature's M2 does not name these: the model declares the slots and
    /// the display row fills them, which is how one model serves a dozen
    /// recolours. Anything loading a creature model outside the spawner needs
    /// them too, or it draws an untextured shape - which is what the target
    /// frame's portrait did until this was shared.
    ///
    /// Paths are resolved against the model's own directory, and only ones the
    /// install actually has are returned.
    std::vector<std::pair<uint32_t, std::string>>
    getCreatureSkinPaths(uint32_t displayId, const std::string& modelPath) const;

    /// A humanoid creature's appearance, if this display is one.
    ///
    /// Most NPCs worth looking at are: a guard, a questgiver, an innkeeper.
    /// CreatureDisplayInfoExtra gives them a race, a sex and the same skin,
    /// face, hair and facial-hair choices a player character has - so the way
    /// to draw one is the way a character is drawn, not the way a creature is.
    /// A creature's skin fields are empty for these, which is why loading one
    /// as a creature gives an untextured shape.
    ///
    /// The appearance bytes are packed as a character's are: skin, face, hair
    /// style and hair colour, one byte each from the bottom up.
    /// The pre-composited skin for a humanoid display, or empty.
    ///
    /// This is the whole appearance already baked - skin, face, hair and the
    /// armour the NPC wears - which is how the game draws them and how this
    /// client can, without compositing anything.
    std::string getHumanoidBakePath(uint32_t displayId) const;

    bool getHumanoidAppearance(uint32_t displayId, uint8_t& race, uint8_t& sex,
                               uint32_t& appearanceBytes, uint8_t& facialHair) const;

    /// Resolve a morphed player's displayId against CreatureDisplayInfoExtra.dbc
    /// (col 19, CanEquip). Returns true when displayId has a humanoid extra row;
    /// out.isEquipablePlayerIllusion is true when the player wears their live
    /// equipment on the target race/sex model (e.g. Old Hillsbrad Human Illusion).
    bool resolvePlayerIllusion(uint32_t displayId, uint32_t playerAppearanceBytes,
                               uint8_t playerFacialHair, PlayerHumanoidMorph& out,
                               uint8_t playerRace = 0, uint8_t playerSex = 0) const;
    bool isEquipableHumanoidDisplay(uint32_t displayId) const;

    /// What that humanoid is wearing, as (ItemDisplayInfo id, inventory type)
    /// pairs - the shape applyEquipment reads. CreatureDisplayInfoExtra holds
    /// eleven slots in its own order, and this is that order translated into
    /// the inventory types the rest of the client speaks.
    std::vector<std::pair<uint32_t, uint8_t>>
    getHumanoidEquipment(uint32_t displayId) const;
    std::string getGameObjectModelPathForDisplayId(uint32_t displayId) const;

    /// The hull a transport is drawn with, or "" to use the display lookup.
    ///
    /// A preloaded transport can be spawned before its displayId is known, so
    /// the vehicle has to be recognisable from its GameObject entry too.
    ///
    /// One function because there were two copies of this table, in
    /// entity_spawner_player.cpp and entity_spawner_processing.cpp, and the
    /// queued path in the second is the one most spawns actually take -
    /// so fixing the first left the bug on screen.
    static std::string transportModelPath(uint32_t entry, uint32_t displayId);
    audio::VoiceType detectVoiceTypeFromDisplayId(uint32_t displayId) const;

    // Attempts one deferred attachment and owns retry bookkeeping. Returns true
    // only when this call consumed the caller's per-frame attachment budget.
    bool retryCreatureVirtualWeapons(uint64_t guid, uint32_t instanceId,
                                     uint8_t maxAttempts);

    /// Apply cloned character appearance (SMSG_MIRRORIMAGE_DATA) to a spawned creature.
    void applyCreatureMirrorImage(uint64_t guid, const game::MirrorImageData& data);

    // Mount
    void setMountDisplayId(uint32_t displayId) { pendingMountDisplayId_ = displayId; }
    uint32_t getMountInstanceId() const { return mountInstanceId_; }
    uint32_t getMountModelId() const { return mountModelId_; }
    uint32_t getMountDisplayId() const { return mountDisplayId_; }

    struct RemotePlayerMount {
        uint32_t displayId = 0;
        uint32_t modelId = 0;
        uint32_t instanceId = 0;
        float riderHeight = 0.0f;
        float seatHeight = 0.0f;   // MountMain height at rider scale 1
        float riderScale = 1.0f;   // drawn rider scale the mount follows
    };
    void setRemotePlayerMountDisplayId(uint64_t guid, uint32_t displayId);
    /// Rescale a unit's mount and seat to its drawn rider - the morph's
    /// creature for a morphed player (rider_pose.hpp remoteMountScale).
    void refreshRemoteMountScale(uint64_t guid);
    const RemotePlayerMount* getRemotePlayerMount(uint64_t guid) const {
        auto it = remotePlayerMounts_.find(guid);
        return it != remotePlayerMounts_.end() ? &it->second : nullptr;
    }

    // Local player GUID exclusion (EntitySpawner skips spawning the local player)
    void setLocalPlayerGuid(uint64_t guid) { spawnedPlayerGuid_ = guid; }

    // Weapon model IDs (shared counter for creature weapons + equipment helm/weapon models)
    uint32_t allocateWeaponModelId() { return nextWeaponModelId_++; }

    /// The ItemVisuals.dbc id drawn on an equipped item: the display's own
    /// (ItemDisplayInfo.ItemVisual), else the permanent enchant's, else the
    /// temporary enchant's; 0 for none.
    uint32_t equippedItemVisual(uint32_t displayId, uint32_t permanentEnchant,
                                uint32_t temporaryEnchant);
    /// Hang an item visual's effect models on the weapon held at attachmentId
    /// in heldSheathState, replacing the ones already there. Each ItemVisuals
    /// slot goes to the attachment of the same id on the weapon model.
    void attachItemVisual(uint32_t instanceId, uint32_t attachmentId, int8_t heldSheathState,
                          uint32_t itemVisualId);

    // Maximum weapon attachment operations per tick (used by Application update loop)
    static constexpr int MAX_WEAPON_ATTACHES_PER_TICK = 2;

    // Dead creature tracking (spawn in corpse/death pose)
    bool isCreatureDead(uint64_t guid) const { return deadCreatureGuids_.contains(guid); }
    void markCreatureDead(uint64_t guid) { deadCreatureGuids_.insert(guid); }
    void unmarkCreatureDead(uint64_t guid) { deadCreatureGuids_.erase(guid); dyingCreatureGuids_.erase(guid); }
    void clearDeadCreatureGuids() { deadCreatureGuids_.clear(); dyingCreatureGuids_.clear(); }
    /// Removes a creature's render instance so a new display can be queued in
    /// its place, keeping what the unit is doing: its emote state and, for a
    /// corpse, its death pose (Death if it was still falling, else Dead).
    void removeCreatureForNewDisplay(uint64_t guid);

    // Mount state management
    void clearMountState();

    // Transport registration API (used by setupUICallbacks transport spawn callback)
    void queueTransportRegistration(uint64_t guid, uint32_t entry, uint32_t displayId,
                                     float x, float y, float z, float orientation);
    void setTransportPendingMove(uint64_t guid, float x, float y, float z, float orientation);
    bool hasTransportRegistrationPending(uint64_t guid) const;
    void updateTransportRegistration(uint64_t guid, uint32_t displayId,
                                      float x, float y, float z, float orientation);

    // Test transport setup flag
    bool isTestTransportSetup() const { return testTransportSetup_; }
    void setTestTransportSetup(bool v) { testTransportSetup_ = v; }

    // Creature animation state accessors (for movement sync in Application::update)
    std::unordered_map<uint64_t, uint32_t>& getCreatureInstances() { return creatureInstances_; }
    const std::unordered_map<uint64_t, uint32_t>& getCreatureInstances() const { return creatureInstances_; }
    std::unordered_map<uint64_t, uint32_t>& getCreatureModelIds() { return creatureModelIds_; }
    const std::unordered_map<uint64_t, uint32_t>& getCreatureDisplayIds() const { return creatureDisplayIds_; }
    std::unordered_map<uint64_t, glm::vec3>& getCreatureRenderPosCache() { return creatureRenderPosCache_; }
    void updateRemoteUnitState(uint64_t guid, uint32_t instanceId, bool moving, bool mounted);
    void syncUnitAuraVisuals(const game::Entity& entity, uint32_t instanceId);
    /// Give the local character and its mount the CreatureModelData rows of
    /// their displays, which choose their footprints.
    void syncLocalFootprintModels();
    /// CreatureDisplayInfo.ModelID for a display, 0 when the display is unknown.
    [[nodiscard]] uint32_t creatureModelDataIdForDisplay(uint32_t displayId) const;
    /// Model-space position of an attachment on a helper model that is not
    /// render instance (InvisibleStalker and the like), at its
    /// bind pose. The original still places spell effects on those models:
    /// Netherstorm Trigger (display 11686, InvisibleStalker.mdx) channels
    /// Green Beam from above its feet. nullopt for other models or when the
    /// model has no such attachment.
    std::optional<glm::vec3> helperModelAttachment(uint32_t displayId, uint32_t attachmentId);
    /// Effective render scale of a creature (server OBJECT_FIELD_SCALE_X times
    /// CreatureDisplayInfo.Scale times CreatureModelData.ModelScale, or hunter
    /// pet family scale). Used for undrawn helper-model attachment placement too.
    float creatureRenderScale(const game::Unit& unit, uint32_t displayId, float serverScale) const;
    uint32_t remoteIdleAnimation(uint64_t guid) const;
    /// A creature idles in Hover (193) while its movement flags carry
    /// LEVITATING (CMaNGOS: InhabitType air, Creature.cpp SetLevitate) or
    /// while hoverAirborne_ holds it. Native 2.4.3 hovers a levitating Frost
    /// Wyrm (17907) standing on flat ground and stands the same creature
    /// re-created without the flag, so the flag decides, not the height
    /// (_experiments/20261118T220958Z.wyrm_fly).
    bool remoteIdlesInHover(uint64_t guid) const;
    /// Precast/channel kit animation a remote unit holds while casting; it is
    /// the unit's idle until cleared (0), so a movement update that stops the
    /// unit resumes the cast pose instead of Stand.
    void setRemoteCastHold(uint64_t guid, uint32_t animationId);
    [[nodiscard]] uint32_t remoteCastHold(uint64_t guid) const {
        const auto hold = remoteCastHolds_.find(guid);
        return hold == remoteCastHolds_.end() ? 0 : hold->second;
    }
    /// What a remote unit's one-shot (swing, hit reaction) resumes: its
    /// locomotion while it is on a move, else remoteIdleAnimation.
    uint32_t remoteResumeAnimation(uint64_t guid) const;
    /// The animation an aura holds on a moving remote unit in place of its
    /// walk/run/swim/fly, 0 for none: the aura StateKit animation unless it is
    /// Stand (0). Native 2.4.3 spins a running unit under Whirlwind (13736,
    /// 126) and holds SpellCastOmni (54) under Consuming Shadows (17715), but
    /// walks/runs one under Shadowguard (18137, Stand); see
    /// _experiments/20261117T2335Z.aura_state_locomotion.
    [[nodiscard]] uint32_t remoteAuraLocomotion(uint64_t guid) const;
    /// Walk (true) or Run for a moving remote unit. Creatures move by server
    /// splines and take the gait from the spline speed against the Walk stride
    /// of `locomotionInstanceId` (the mount when riding), as build 8606 does
    /// (rendering::splineGroundGaitWalks). Players keep their WALK_MODE flag.
    [[nodiscard]] bool remoteGaitWalks(uint64_t guid, uint32_t locomotionInstanceId) const;
    /// Ready stance a meleeing unit idles in, from its main-hand item.
    uint32_t meleeReadyAnimation(const game::Unit& unit) const;
    /// Main-hand / off-hand weapon loadout of a remote player or creature.
    rendering::WeaponLoadout meleeWeaponLoadout(const game::Unit& unit) const;
    /// Ready stance and swing of a unit's main-hand weapon class.
    struct MeleeWeaponAnimations { uint32_t ready; uint32_t attack; };
    MeleeWeaponAnimations meleeWeaponAnimations(const game::Unit& unit) const;
    /// Swing of a unit's off hand (HITINFO_LEFTSWING), from its off-hand
    /// virtual item: AttackUnarmedOff without a weapon (AnimationData falls it
    /// back to AttackOff), AttackOffPierce for a dagger, else AttackOff.
    uint32_t offHandAttackAnimation(const game::Unit& unit) const;
    /// Aim hold and shot of a creature's ranged weapon (UNIT_VIRTUAL_ITEM
    /// slot 2) for a spell that needs one; nullopt when the creature carries
    /// no bow, gun or crossbow.
    struct RangedWeaponAnimations { uint32_t aim; uint32_t shot; };
    std::optional<RangedWeaponAnimations> rangedWeaponAnimations(const game::Unit& unit) const;
    /// A creature that shot holds its ranged weapon (sheath state 2) until
    /// its next melee swing, whatever its UNIT_FIELD_BYTES_2 sheath says.
    void setCreatureRangedDrawn(uint64_t guid, bool drawn);
    /// SpellVisualEffectName ID of the combat blood spurt a melee hit raises on
    /// a unit of this display: CreatureModelData.BloodID -> UnitBloodLevels
    /// (by violence level) -> UnitBlood CombatBloodSpurtFront/Back[small, large].
    /// 0 when the data gives the model no blood.
    uint32_t combatBloodSpurt(uint32_t displayId, bool large, bool back);
    /// CreatureModelData.Flags of this display's model; nullopt when the
    /// display or its model is unknown or the layout does not name Flags.
    std::optional<uint32_t> creatureModelFlags(uint32_t displayId) const;
    std::unordered_map<uint64_t, bool>& getCreatureWasMoving() { return creatureWasMoving_; }
    std::unordered_map<uint64_t, bool>& getCreatureWasSwimming() { return creatureWasSwimming_; }
    std::unordered_map<uint64_t, bool>& getCreatureWasFlying() { return creatureWasFlying_; }
    std::unordered_map<uint64_t, uint32_t>& getRemoteMovementFlags() { return remoteMovementFlags_; }
    std::unordered_map<uint64_t, bool>& getRemoteWasAirborne() { return remoteWasAirborne_; }
    // Lower-body direction held through a jump or fall (rendering::airborneLegDirection).
    std::unordered_map<uint64_t, std::optional<rendering::GroundDirection>>& getRemoteAirborneLegs() {
        return remoteAirborneLegs_;
    }
    // Smoothed lower-body yaw offset relative to facing (rendering::stepLegYawOffset).
    std::unordered_map<uint64_t, float>& getRemoteLegYawOffsets() { return remoteLegYawOffsets_; }
    // Smoothed upper-body SpineLow counter-rotation (rendering::strafeTorsoYawTarget).
    std::unordered_map<uint64_t, float>& getRemoteTorsoYawOffsets() { return remoteTorsoYawOffsets_; }
    // Another player's facing seen by the previous frame and its turn shuffle.
    struct RemoteTurn {
        std::optional<float> lastFacing;
        rendering::TurnShuffle shuffle;
    };
    std::unordered_map<uint64_t, RemoteTurn>& getRemoteTurns() { return remoteTurns_; }
    std::unordered_map<uint64_t, bool>& getRemoteWasMovingBackward() { return remoteWasMovingBackward_; }
    std::unordered_map<uint64_t, bool>& getRemoteWasStealthed() { return remoteWasStealthed_; }
    std::unordered_map<uint64_t, bool>& getCreatureWasWalking() { return creatureWasWalking_; }
    /// remoteAuraLocomotion each unit's locomotion was last chosen with.
    std::unordered_map<uint64_t, uint32_t>& getRemoteWasAuraLocomotion() { return remoteWasAuraLocomotion_; }
    std::unordered_map<uint64_t, bool>& getCreatureSwimmingState() { return creatureSwimmingState_; }
    /// True when the creature carries server MOVEFLAG_SWIMMING and is actually
    /// in loaded water at `renderPos` (or while world water data is not yet loaded).
    bool isCreatureEffectivelySwimming(uint64_t guid, const glm::vec3& renderPos) const;
    std::unordered_map<uint64_t, bool>& getCreatureWalkingState() { return creatureWalkingState_; }
    std::unordered_map<uint64_t, bool>& getCreatureFlyingState() { return creatureFlyingState_; }
    std::unordered_map<uint64_t, uint32_t>& getCreatureActiveEmotes() { return creatureActiveEmotes_; }
    /// A hovering unit whose last emote was LiftOff idles in Hover until it
    /// lands. Native (_experiments/20261118T085229Z.sapphiron_liftoff): LiftOff
    /// with the hover flag set goes on to Hover; without it, back to Stand;
    /// the flag arriving seconds after LiftOff still lifts it (f_run4). The
    /// flag alone changes nothing. A spell animation returns to Hover; an
    /// emote (Talk, Land) or clearing the flag returns to Stand.
    void setHoverAirborne(uint64_t guid, bool airborne) {
        if (airborne) hoverAirborne_.insert(guid);
        else          hoverAirborne_.erase(guid);
    }
    void setLastEmoteLiftOff(uint64_t guid, bool liftOff) {
        if (liftOff) liftOffEmoted_.insert(guid);
        else         liftOffEmoted_.erase(guid);
    }
    bool lastEmoteLiftOff(uint64_t guid) const { return liftOffEmoted_.contains(guid); }
    std::unordered_map<uint32_t, bool>& getModelIdIsWolfLike() { return modelIdIsWolfLike_; }

    // Player instance accessors (for movement sync in Application::update)
    std::unordered_map<uint64_t, uint32_t>& getPlayerInstances() { return playerInstances_; }
    const std::unordered_map<uint64_t, uint32_t>& getPlayerInstances() const { return playerInstances_; }

    // GameObject instance accessors
    auto& getGameObjectInstances() { return gameObjectInstances_; }
    const auto& getGameObjectInstances() const { return gameObjectInstances_; }

    // Display data accessors (needed by Application for gryphon/wyvern display IDs)
    const auto& getDisplayDataMap() const { return displayDataMap_; }

    /// Everything needed to draw a creature somewhere other than the world:
    /// the model it uses and the skins that go on it.
    ///
    /// Both halves already live here - CreatureDisplayInfo.dbc gives the model
    /// id and the skin names, CreatureModelData.dbc turns the model id into a
    /// path - and they were reachable only from inside the spawner. A preview
    /// frame wants the same answer and reading the two files again would put a
    /// second copy of the layout somewhere else, which is how a display id ends
    /// up meaning two different creatures.
    struct CreatureModel {
        std::string m2Path;
        std::string skin1, skin2, skin3;
        uint32_t    modelId = 0;
        /// A model with no skin draws as a white shape, which is worse than an
        /// empty frame - so a caller with nowhere to get textures should treat
        /// this as nothing to draw.
        [[nodiscard]] bool valid() const { return !m2Path.empty() && !skin1.empty(); }
    };
    uint32_t getGryphonDisplayId() const { return gryphonDisplayId_; }
    uint32_t getWyvernDisplayId() const { return wyvernDisplayId_; }

    // Character section lookups (needed for player character skin compositing)
    /// The key for charSectionsCache_, in one place.
    ///
    /// It was written out twice - once where the cache is filled and once where
    /// it is read - and the two had to agree bit for bit or every lookup missed
    /// silently. Two copies of a packing rule is the same hazard as two copies
    /// of any other rule, and cheaper to remove than to remember.
    static constexpr uint64_t charSectionKey(uint8_t race, uint8_t sex, uint8_t section,
                                             uint8_t variation, uint8_t color, int texIndex) {
        return (static_cast<uint64_t>(race) << 26) |
               (static_cast<uint64_t>(sex & 0xF) << 22) |
               (static_cast<uint64_t>(section & 0xF) << 18) |
               (static_cast<uint64_t>(variation & 0xFF) << 10) |
               (static_cast<uint64_t>(color & 0xFF) << 2) |
               static_cast<uint64_t>(texIndex);
    }

    std::string lookupCharSection(uint8_t race, uint8_t sex, uint8_t section,
                                  uint8_t variation, uint8_t color, int texIndex = 0) const;
    const std::unordered_map<uint32_t, uint16_t>& getHairGeosetMap() const { return hairGeosetMap_; }

    struct FacialHairGeosets { uint16_t geoset100 = 0; uint16_t geoset300 = 0; uint16_t geoset200 = 0; };
    const std::unordered_map<uint32_t, FacialHairGeosets>& getFacialHairGeosetMap() const { return facialHairGeosetMap_; }

    // Creature M2 sync loader (used by spawnPlayerCharacter in Application)

private:
    // Dependencies (non-owning)
    rendering::Renderer* renderer_;
    pipeline::AssetManager* assetManager_;
    game::GameHandler* gameHandler_;
    game::GameServices* gameServices_;

    // --- Creature display data (from DBC files) ---
    struct CreatureDisplayData {
        uint32_t modelId = 0;
        std::string skin1, skin2, skin3;  // Texture names from CreatureDisplayInfo.dbc
        std::string portraitTextureName;  // Col 9: custom 2D portrait icon name (if non-empty)
        uint32_t extraDisplayId = 0;      // Link to CreatureDisplayInfoExtra.dbc
        /// CreatureDisplayInfo.CreatureModelScale, which is how one model is
        /// reused at different sizes: the boar model is 0.6 for a piglet and
        /// 1.5 for a giant, over ten displays. Nothing read it, so every
        /// creature sharing a model drew at that model's own size.
        float displayScale = 1.0f;
        /// CreatureDisplayInfo.CreatureModelAlpha / 255.
        float modelAlpha = 1.0f;
    };

    /// CreatureModelData.ModelScale for a model id, the second half of the
    /// same product. Kept beside the display data rather than in it because it
    /// belongs to the model and several displays share one.
    /// CreatureModelData.ModelScale for the model a display names.
    ///
    /// Keyed by the display, not by a model id: the renderer's model handles
    /// are a counter of its own and share no numbering with the DBC, so
    /// asking this with one silently answered 1.0 for every creature there
    /// has ever been. 306 displays want 1.25 and two want 2.0.
    float creatureModelScale(uint32_t displayId) const;

    /// CreatureDisplayInfo.CreatureModelScale for a display id, or 1.0 where
    /// the display is unknown - an unknown display is already drawn at the
    /// model's own size, and guessing smaller would hide it.
    float creatureDisplayScale(uint32_t displayId) const;
    /// CreatureDisplayInfo.CreatureModelAlpha as 0-1, or 1.0 for an unknown display.
    float creatureDisplayAlpha(uint32_t displayId) const;
    std::unordered_map<uint32_t, CreatureFamilyScale> creatureFamilyScales_;

    /// Apply the textures a creature display names: its own skin variations,
    /// and for a humanoid the composited body, face, hair and equipment. Once
    /// per display, since the model is shared by every creature using it.
    /// Start a creature in the pose the server already has it in - dead,
    /// mid-emote, or newly arrived, and fade it in.
    void playCreatureSpawnPose(uint64_t guid, uint32_t instanceId);

    /// Choose one mesh per clothing group for a character-style NPC, leaving
    /// every other batch of the model untouched. An NPC has no inventory to
    /// build a geoset set from, so its equipment comes from
    /// CreatureDisplayInfoExtra.
    void normalizeHumanoidClothingGeosets(uint32_t instanceId, uint32_t modelId,
                                          uint32_t displayId);

    /// Per-instance colouring of a humanoid NPC: hair, skin, and the
    /// head-detail sheet. Per instance rather than per model, so two NPCs
    /// sharing a model still get their own hair colour.
    void applyHumanoidInstanceOverrides(uint32_t instanceId, uint32_t modelId,
                                        uint32_t displayId);

    void applyCreatureDisplayTextures(uint32_t displayId, uint32_t modelId,
                                      const CreatureDisplayData& dispData);

    void applyCharacterAppearanceToCreatureInstance(uint32_t instanceId, uint32_t modelId,
                                                    uint8_t raceId, uint8_t sexId,
                                                    uint32_t appearanceBytes, uint8_t facialHair,
                                                    uint32_t guildId,
                                                    const std::array<uint32_t, 19>& displayInfoIds,
                                                    const std::array<uint8_t, 19>& inventoryTypes);
    void applyCreatureMirrorImageOnInstance(uint32_t instanceId, uint32_t modelId,
                                            const game::MirrorImageData& data);

    struct HumanoidDisplayExtra {
        uint8_t raceId = 0;
        uint8_t sexId = 0;
        uint8_t skinId = 0;
        uint8_t faceId = 0;
        uint8_t hairStyleId = 0;
        uint8_t hairColorId = 0;
        uint8_t facialHairId = 0;
        bool canEquip = false;
        std::string bakeName;  // Pre-baked texture path if available
        // Equipment display IDs (from columns 8-18)
        // 0=helm, 1=shoulder, 2=shirt, 3=chest, 4=belt, 5=legs, 6=feet, 7=wrist, 8=hands, 9=tabard, 10=cape
        uint32_t equipDisplayId[11] = {0};
    };
    std::unordered_map<uint16_t, PlayerIllusionRaceLimits> raceAppearanceLimits_; // (race<<8)|sex
    std::unordered_map<uint32_t, CreatureDisplayData> displayDataMap_;  // displayId → display data
    struct BloodTables {
        std::unordered_map<uint32_t, uint32_t> modelBlood;  // CreatureModelData ID -> BloodID
        std::unordered_map<uint32_t, uint32_t> levelBlood;  // UnitBloodLevels ID -> UnitBlood ID at the violence level
        std::unordered_map<uint32_t, std::array<uint32_t, 4>> spurts;  // UnitBlood ID -> front small/large, back small/large
    };
    std::optional<BloodTables> bloodTables_;
    std::unordered_map<uint32_t, HumanoidDisplayExtra> humanoidExtraMap_;  // extraDisplayId → humanoid data
    std::unordered_map<uint32_t, std::pair<uint8_t, uint8_t>> bareRacialDisplayMap_; // displayId → {raceId, sexId} for ExtraDisplayInfoID==0 Character\* displays
    std::unordered_map<uint32_t, std::string> modelIdToPath_;   // modelId → M2 path (from CreatureModelData.dbc)
    std::unordered_map<uint32_t, float> modelIdToScale_;        // modelId → CreatureModelData.ModelScale
    std::unordered_map<uint32_t, float> modelIdToCollisionHeight_;
    std::unordered_map<uint32_t, uint32_t> modelIdToFlags_;    // modelId → CreatureModelData.Flags
    /// CreatureModelData GeoBox and MountHeight per model id, where the
    /// expansion's layout names them (TBC).
    struct ModelSize {
        ModelGeoBox geoBox;
        float mountHeight = 0.0f;
    };
    std::unordered_map<uint32_t, ModelSize> modelIdToSize_;
    // CharHairGeosets.dbc: key = (raceId<<16)|(sexId<<8)|variationId → geosetId (skinSectionId)
    std::unordered_map<uint32_t, uint16_t> hairGeosetMap_;
    // CharFacialHairStyles.dbc: key = (raceId<<16)|(sexId<<8)|variationId → {geoset100, geoset300, geoset200}
    std::unordered_map<uint32_t, FacialHairGeosets> facialHairGeosetMap_;
    bool creatureLookupsBuilt_ = false;
    bool tryAttachCreatureVirtualWeapons(uint64_t guid, uint32_t instanceId);

    // CharSections.dbc lookup cache
    std::unordered_map<uint64_t, std::string> charSectionsCache_;
    bool charSectionsCacheBuilt_ = false;
    void buildCharSectionsCache();

    // Creature display lookup building
    void buildCreatureDisplayLookups();

    // Weapon M2 loading helper
    bool loadWeaponM2(const std::string& m2Path, pipeline::M2Model& outModel);

    // GameObject display lookups
    struct GameObjectDisplaySounds {
        uint32_t openSoundId = 0;
        uint32_t closeSoundId = 0;
        uint32_t destroySoundId = 0;
        std::array<uint32_t, 4> customSoundIds{};
    };
    std::unordered_map<uint32_t, std::string> gameObjectDisplayIdToPath_;
    std::unordered_map<uint32_t, GameObjectDisplaySounds> gameObjectDisplaySounds_;
    bool gameObjectLookupsBuilt_ = false;
    void buildGameObjectDisplayLookups();

    // --- Creature instances and tracking ---
    // Drop the pending-spawn marker for guid unless a queue entry still references it.
    void erasePendingGuidIfUnqueued(uint64_t guid);

    std::unordered_map<uint64_t, uint32_t> creatureInstances_;  // guid → render instanceId
    std::unordered_map<uint64_t, uint32_t> creatureModelIds_;   // guid → loaded modelId
    std::unordered_map<uint64_t, uint32_t> creatureDisplayIds_; // guid → active displayId
    // Latest server-requested display, including creatures whose async model load
    // has not completed yet. This prevents an older queued display from winning.
    std::unordered_map<uint64_t, uint32_t> requestedCreatureDisplayIds_;
    std::unordered_map<uint64_t, glm::vec3> creatureRenderPosCache_; // guid → last synced render position
    std::unordered_map<uint64_t, uint8_t> remoteStandStates_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> unitTransformAuraVisuals_;
    std::unordered_map<uint64_t, uint32_t> remoteIdleAnims_;  // idle each unit was last given
    std::unordered_map<uint64_t, bool> creatureWasMoving_;
    std::unordered_map<uint64_t, bool> creatureWasSwimming_;
    std::unordered_map<uint64_t, bool> creatureWasFlying_;
    std::unordered_map<uint64_t, uint32_t> remoteMovementFlags_;
    std::unordered_map<uint64_t, bool> remoteWasMovingBackward_;
    std::unordered_map<uint64_t, bool> remoteWasStealthed_;
    std::unordered_map<uint64_t, bool> remoteWasAirborne_;
    std::unordered_map<uint64_t, std::optional<rendering::GroundDirection>> remoteAirborneLegs_;
    std::unordered_map<uint64_t, float> remoteLegYawOffsets_;
    std::unordered_map<uint64_t, float> remoteTorsoYawOffsets_;
    std::unordered_map<uint64_t, RemoteTurn> remoteTurns_;
    std::unordered_map<uint64_t, bool> creatureWasWalking_;
    std::unordered_map<uint64_t, bool> creatureSwimmingState_;
    std::unordered_map<uint64_t, bool> creatureWalkingState_;
    std::unordered_map<uint64_t, bool> creatureFlyingState_;
    // Server waypoint scripts hold work/chop emotes for many seconds. Locomotion
    // temporarily overrides them, then the idle transition restores this loop.
    std::unordered_map<uint64_t, uint32_t> creatureActiveEmotes_;
    std::unordered_map<uint64_t, uint32_t> remoteCastHolds_;
    // Units holding Hover (193) as their idle: LiftOff (192) met the hover
    // movement flag. See setHoverAirborne.
    std::unordered_set<uint64_t> hoverAirborne_;
    // Units whose last one-shot emote was LiftOff.
    std::unordered_set<uint64_t> liftOffEmoted_;
    std::unordered_map<uint64_t, uint32_t> remoteWasAuraLocomotion_;
    /// Aura StateKit animation of a remote unit, SpellVisualSystem::kNoAnimation for none.
    uint32_t remoteAuraStateAnimation(uint64_t guid) const;
    std::unordered_map<uint64_t, float> creatureAppliedOpacity_;
    uint32_t stealthSyncFrameCounter_ = 0;  // throttles syncCreatureVisualState()
    std::unordered_map<uint64_t, std::array<uint32_t, 10>> creatureWeaponStates_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> creatureWeaponAttachments_;
    std::unordered_set<uint64_t> creatureRangedDrawn_;
    std::unordered_set<uint64_t> creatureWeaponsAttached_;
    std::unordered_map<uint64_t, uint8_t> creatureWeaponAttachAttempts_;
    std::unordered_map<uint32_t, bool> modelIdIsWolfLike_;

    struct OnlinePlayerAppearanceState {
        uint32_t instanceId = 0;
        uint32_t modelId = 0;
        uint8_t raceId = 0;
        uint8_t genderId = 0;
        uint32_t appearanceBytes = 0;
        uint8_t facialFeatures = 0;
        std::string bodySkinPath;
        std::vector<pipeline::SkinLayer> underwearPaths;  // face + underwear, with regions
    };

    void syncCreatureVisualState();
    /// Players whose UNIT_FIELD_DISPLAYID differs from their native display
    /// (Little Red Riding Hood, polymorph, `.modify morph`, Human Illusion):
    /// drawn as that creature display (or equipable player illusion) over the
    /// hidden character model.
    void syncPlayerMorphs();
    void applyCreatureInstanceAppearance(uint32_t instanceId, uint32_t modelId, uint32_t displayId);
    bool loadCharacterMorphModel(uint32_t displayId, uint8_t raceId, uint8_t sexId,
                                 uint32_t& outModelId, std::string& outModelPath);
    void buildPlayerBaseAppearance(uint32_t instanceId, uint32_t modelId,
                                   uint8_t raceId, uint8_t genderId,
                                   uint32_t appearanceBytes, uint8_t facialFeatures,
                                   OnlinePlayerAppearanceState& outState,
                                   uint8_t textureRaceId = 0, uint8_t textureGenderId = 0xFF,
                                   bool useDefaultModelGeosets = false);
    void applyPlayerEquipmentToInstance(uint64_t guid, const OnlinePlayerAppearanceState& st,
                                        const std::array<uint32_t, 19>& displayInfoIds,
                                        const std::array<uint8_t, 19>& inventoryTypes);
    void applyPlayerWeaponsToInstance(uint64_t guid, uint32_t instanceId,
                                      const std::array<uint32_t, 19>& displayInfoIds,
                                      const std::array<uint8_t, 19>& inventoryTypes);
    struct PlayerMorph {
        uint32_t displayId = 0;
        uint32_t instanceId = 0;
        uint32_t playerInstanceId = 0;
        uint32_t animation = 0xFFFFFFFFu;
        bool isEquipableIllusion = false;
        bool retainsPlayerWeapons = false;
        OnlinePlayerAppearanceState illusionAppearance;
        uint64_t illusionEquipHash = 0;
        uint8_t sheathState = 0xFFu;
    };
    std::unordered_map<uint64_t, PlayerMorph> playerMorphs_;

    // --- Creature async loads ---
    struct PreparedCreatureModel {
        uint64_t guid;
        uint32_t displayId;
        uint32_t modelId;
        float x, y, z, orientation;
        float scale = 1.0f;
        std::shared_ptr<pipeline::M2Model> model;
        std::unordered_map<std::string, pipeline::BLPImage> predecodedTextures;
        bool valid = false;
        bool permanent_failure = false;
    };
    struct AsyncCreatureLoad {
        std::future<PreparedCreatureModel> future;
    };
    std::vector<AsyncCreatureLoad> asyncCreatureLoads_;
    std::unordered_set<uint32_t> asyncCreatureDisplayLoads_;
    void processAsyncCreatureResults(bool unlimited = false);
    static constexpr int MAX_ASYNC_CREATURE_LOADS = 4;
    std::unordered_set<uint64_t> deadCreatureGuids_;
    // Corpses whose model was replaced while Death was still playing; the new
    // model plays Death from its start (removeCreatureForNewDisplay).
    std::unordered_set<uint64_t> dyingCreatureGuids_;
    // Creatures respawned for a display change (removeCreatureForNewDisplay):
    // their new model does not play Birth or fade in from zero.
    std::unordered_set<uint64_t> displayChangedCreatureGuids_;
    // Old CharacterRenderer instance hidden via setInstanceReplaced while a
    // display-changed creature's replacement instance is queued/loading;
    // transferred and removed in spawnOnlineCreature (or removed on despawn).
    std::unordered_map<uint64_t, uint32_t> replacedCreatureInstances_;
    void removeReplacedCreatureInstance(uint64_t guid);
    void despawnCreatureInternal(uint64_t guid, bool holdInstanceForDisplaySwap);

    // --- NPC equipment attachment models (helm, shoulders) ---
    // Equipment is shared across NPCs, so a crowd wearing the same gear would
    // otherwise re-read, re-parse and re-upload the same M2 once per spawn. Cache
    // it by resolved path. A modelId of 0 negative-caches a path that has no model,
    // so a missing file is not retried against the disk on every spawn.
    struct CachedAttachmentModel {
        uint32_t modelId = 0;                      // 0 = no usable model
        std::shared_ptr<pipeline::M2Model> model;  // shared_ptr: M2Model is incomplete here
    };
    // Parsed geometry, keyed by path. A null value negative-caches a missing file so
    // it is not probed against the disk on every spawn.
    std::unordered_map<std::string, std::shared_ptr<pipeline::M2Model>> attachmentModelData_;
    // Renderer model id, keyed by "path|texture". attachWeapon() binds the texture to
    // the model id, so two recolours of one mesh must not share an id or the last
    // NPC spawned would retexture every other NPC wearing that mesh.
    std::unordered_map<std::string, uint32_t> attachmentModelIds_;
    /// Resolve the first candidate path with a usable model, reading and parsing it
    /// at most once. Returns modelId == 0 when no candidate yields a valid model.
    CachedAttachmentModel getOrLoadAttachmentModel(
        const std::vector<std::string>& candidatePaths, const std::string& texturePath);

    std::unordered_map<uint32_t, uint32_t> displayIdModelCache_;
    std::unordered_set<uint32_t> displayIdTexturesApplied_;
    std::unordered_map<uint32_t, std::unordered_map<std::string, pipeline::BLPImage>> displayIdPredecodedTextures_;
    mutable std::unordered_set<uint32_t> warnedMissingDisplayDataIds_;
    mutable std::unordered_set<uint32_t> warnedMissingModelPathIds_;
    /// Says which model the first few humanoid displays resolved to, so an
    /// asset overlay that re-points them can be told apart from one that never
    /// reached the client. Five is enough to see and few enough to ignore.
    mutable int humanoidDisplayCanaryCount_ = 0;
    /// Says what the first few NPCs resolved for their head-detail texture.
    int npcHeadDetailCanaryCount_ = 0;
    uint32_t nextCreatureModelId_ = 5000;
    uint32_t gryphonDisplayId_ = 0;
    uint32_t wyvernDisplayId_ = 0;

    // --- Creature spawn queue ---
    struct PendingCreatureSpawn {
        uint64_t guid;
        uint32_t displayId;
        float x, y, z, orientation;
        float scale = 1.0f;
    };
    std::deque<PendingCreatureSpawn> pendingCreatureSpawns_;
    static constexpr int MAX_SPAWNS_PER_FRAME = 3;
    static constexpr auto CREATURE_SPAWN_RETRY_WINDOW = std::chrono::seconds(5);
    std::unordered_set<uint64_t> pendingCreatureSpawnGuids_;
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point>
        creatureSpawnRetryDeadlines_;
    /// How many retry windows a creature has already used up.
    ///
    /// Running out used to abandon the spawn for good, and nothing ever asked
    /// again: the server does not re-send an object that is already in range,
    /// so the creature stayed missing until something made it re-send - which
    /// is what walking out of the zone and back does, and why they "appear
    /// when I zone again". A window that expires now buys another one, up to
    /// this many, so a spawn that keeps failing is delayed rather than lost.
    std::unordered_map<uint64_t, int> creatureSpawnRetryWindowsUsed_;
    static constexpr int MAX_CREATURE_SPAWN_RETRY_WINDOWS = 6;
    std::unordered_set<uint32_t> nonRenderableCreatureDisplayIds_;
    std::unordered_set<uint64_t> creaturePermanentFailureGuids_;
    void processCreatureSpawnQueue(bool unlimited = false);

    // --- NPC composite loads ---
    struct DeferredNpcComposite {
        uint32_t modelId;
        uint32_t displayId;
        std::string basePath;
        std::vector<pipeline::SkinLayer> overlayPaths;  // face + underwear, with regions
        std::vector<std::pair<int, std::string>> regionLayers;
        std::vector<uint32_t> skinTextureSlots;
        bool hasComposite = false;
        bool hasSimpleSkin = false;
        std::string bakedSkinPath;
        bool hasBakedSkin = false;
        std::vector<uint32_t> hairTextureSlots;
        std::string hairTexturePath;
        bool useBakedForHair = false;
    };
    struct PreparedNpcComposite {
        DeferredNpcComposite info;
        std::unordered_map<std::string, pipeline::BLPImage> predecodedTextures;
    };
    struct AsyncNpcCompositeLoad {
        std::future<PreparedNpcComposite> future;
    };
    std::vector<AsyncNpcCompositeLoad> asyncNpcCompositeLoads_;
    void processAsyncNpcCompositeResults(bool unlimited = false);

    // --- Player instances ---
    std::unordered_map<uint64_t, uint32_t> playerInstances_;  // guid → render instanceId
    std::unordered_map<uint64_t, OnlinePlayerAppearanceState> onlinePlayerAppearance_;
    std::unordered_map<uint64_t, std::pair<std::array<uint32_t, 19>, std::array<uint8_t, 19>>> pendingOnlinePlayerEquipment_;
    std::deque<std::pair<uint64_t, std::pair<std::array<uint32_t, 19>, std::array<uint8_t, 19>>>> deferredEquipmentQueue_;
    void processDeferredEquipmentQueue();
    struct PreparedEquipmentUpdate {
        uint64_t guid;
        std::array<uint32_t, 19> displayInfoIds;
        std::array<uint8_t, 19> inventoryTypes;
        std::unordered_map<std::string, pipeline::BLPImage> predecodedTextures;
    };
    struct AsyncEquipmentLoad {
        std::future<PreparedEquipmentUpdate> future;
    };
    std::vector<AsyncEquipmentLoad> asyncEquipmentLoads_;
    void processAsyncEquipmentResults();
    std::vector<std::string> resolveEquipmentTexturePaths(uint64_t guid,
        const std::array<uint32_t, 19>& displayInfoIds,
        const std::array<uint8_t, 19>& inventoryTypes) const;
    std::unordered_map<uint32_t, uint32_t> playerModelCache_;
    /// Which runtime texture slot of a player model takes which art. Type 8 is
    /// Skin Extra - the head detail sheet, not the underwear, though on the
    /// models the game shipped the underwear art is what ends up in it.
    struct PlayerTextureSlots { int skin = -1; int hair = -1; int skinExtra = -1; };
    std::unordered_map<uint32_t, PlayerTextureSlots> playerTextureSlotsByModelId_;
    uint32_t nextPlayerModelId_ = 60000;

    // --- Player spawn queue ---
    struct PendingPlayerSpawn {
        uint64_t guid;
        uint8_t raceId;
        uint8_t genderId;
        uint32_t appearanceBytes;
        uint8_t facialFeatures;
        float x, y, z, orientation;
    };
    std::deque<PendingPlayerSpawn> pendingPlayerSpawns_;
    std::unordered_set<uint64_t> pendingPlayerSpawnGuids_;
    void processPlayerSpawnQueue();

    // --- GameObject instances ---
    struct GameObjectInstanceInfo {
        uint32_t modelId = 0;
        uint32_t instanceId = 0;
        uint32_t displayId = 0;
        bool isWmo = false;
        float scale = 1.0f;
        glm::mat4 modelMatrix{1.0f};
        glm::vec3 renderPos{0.0f};
        uint32_t artKitId = 0;
        std::vector<uint32_t> artKitInstanceIds;
    };
    // Game objects spawned before their type was known, keyed by entry. Each is
    // frozen on the conservative assumption that it is state-driven until the
    // query response says otherwise.
    std::unordered_map<uint32_t, std::vector<uint32_t>> gameObjectPendingAnimPolicy_;

    std::unordered_map<uint32_t, uint32_t> gameObjectDisplayIdModelCache_;
    std::unordered_set<uint32_t> gameObjectDisplayIdFailedCache_;
    std::unordered_map<uint32_t, uint32_t> gameObjectDisplayIdWmoCache_;
    std::unordered_map<uint64_t, GameObjectInstanceInfo> gameObjectInstances_;
    rendering::GameObjectArtKitTable gameObjectArtKitTable_;
    bool gameObjectArtKitLoaded_ = false;
    std::unordered_map<uint64_t, uint32_t> gameObjectPendingArtKit_;
    std::unordered_map<std::string, uint32_t> gameObjectArtKitModelCache_;
    std::unordered_set<std::string> gameObjectArtKitFailedCache_;
    // Helper-model attachments by display id (empty: not a helper model).
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, glm::vec3>> helperAttachments_;
    /// States that arrived before their model did, applied when it spawns.
    std::unordered_map<uint64_t, uint8_t> gameObjectPendingState_;
    /// Non-default GAMEOBJECT_ANIMPROGRESS (0..255) that arrived before spawn.
    std::unordered_map<uint64_t, uint8_t> gameObjectPendingAnimProgress_;
    /// Last GOState applied per spawned game object, for rules that need its type later.
    std::unordered_map<uint64_t, uint8_t> gameObjectAppliedState_;
    /// Removed objects' M2 instances still fading out (or finishing a Despawn
    /// 157 animation before fading out), with their start time and starting alpha.
    struct FadingGameObject {
        uint32_t instanceId = 0;
        std::chrono::steady_clock::time_point start;
        float startAlpha = 1.0f;
        bool waitForAnimationEnd = false;
    };
    std::vector<FadingGameObject> fadingGameObjects_;
    /// GameObjects currently playing AnimationData::DESPAWN (157) from
    /// SMSG_GAMEOBJECT_DESPAWN_ANIM (0x215).
    std::unordered_set<uint64_t> gameObjectDespawningGuids_;
    /// Newly spawned dynamic M2 game objects fading in (0 -> 1 over kGameObjectFadeInSeconds).
    struct FadingInGameObject {
        uint64_t guid = 0;
        uint32_t instanceId = 0;
        std::chrono::steady_clock::time_point start;
        float currentAlpha = 0.0f;
    };
    std::vector<FadingInGameObject> fadingInGameObjects_;
    void processFadingGameObjects();
    void removeFadingGameObjects();
    struct PendingTransportMove {
        float x = 0.0f, y = 0.0f, z = 0.0f, orientation = 0.0f;
    };
    struct PendingTransportRegistration {
        uint64_t guid = 0;
        uint32_t entry = 0;
        uint32_t displayId = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f, orientation = 0.0f;
        int retryFrames = 0;  // waiting for the GO's render instance to spawn
    };
    std::unordered_map<uint64_t, PendingTransportMove> pendingTransportMoves_;
    std::deque<PendingTransportRegistration> pendingTransportRegistrations_;
    uint32_t nextGameObjectModelId_ = 20000;
    uint32_t nextGameObjectWmoModelId_ = 40000;
    bool testTransportSetup_ = false;

    // --- GameObject spawn queue ---
    struct PendingGameObjectSpawn {
        uint64_t guid;
        uint32_t entry;
        uint32_t displayId;
        float x, y, z, orientation;
        float scale = 1.0f;
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    };
    std::deque<PendingGameObjectSpawn> pendingGameObjectSpawns_;
    /// Every game object the server has in view, by guid, as it was queued:
    /// a DUNGEON_DIFFICULTY object removed for the other difficulty is spawned
    /// again from this when the player's difficulty comes back to its own.
    std::unordered_map<uint64_t, PendingGameObjectSpawn> serverGameObjectSpawns_;
    void processGameObjectSpawnQueue();

    // --- Async WMO loading for game objects ---
    struct PreparedGameObjectWMO {
        uint64_t guid;
        uint32_t entry;
        uint32_t displayId;
        float x, y, z, orientation;
        float scale = 1.0f;
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        std::shared_ptr<pipeline::WMOModel> wmoModel;
        std::unordered_map<std::string, pipeline::BLPImage> predecodedTextures;
        bool valid = false;
        bool isWmo = false;
        std::string modelPath;
    };
    struct AsyncGameObjectLoad {
        std::future<PreparedGameObjectWMO> future;
    };

    // A parsed WMO whose GPU upload is being spread across frames. Uploading a
    // transport in one go cost ~40ms - its textures are large, and that upload
    // has to happen on the main thread even though a worker decoded them. The
    // result is held here because it owns the model and the decoded pixels.
    struct PendingWmoUpload {
        PreparedGameObjectWMO result;
        uint32_t modelId = 0;
    };
    std::vector<PendingWmoUpload> pendingWmoUploads_;
    void processPendingWmoUploads();
    void finishWmoSpawn(const PreparedGameObjectWMO& result, uint32_t modelId);
    std::vector<AsyncGameObjectLoad> asyncGameObjectLoads_;
    void processAsyncGameObjectResults();
    struct PendingTransportDoodadBatch {
        uint64_t guid = 0;
        uint32_t modelId = 0;
        uint32_t instanceId = 0;
        size_t nextIndex = 0;
        size_t doodadBudget = 0;
        size_t spawnedDoodads = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f, orientation = 0.0f;
    };
    std::vector<PendingTransportDoodadBatch> pendingTransportDoodadBatches_;
    static constexpr size_t MAX_TRANSPORT_DOODADS_PER_FRAME = 4;
    void processPendingTransportRegistrations();
    void processPendingTransportDoodads();

    // --- Mount ---
    uint32_t mountInstanceId_ = 0;
    uint32_t mountModelId_ = 0;
    uint32_t mountDisplayId_ = 0;
    uint32_t pendingMountDisplayId_ = 0;
    void processPendingMount();
    std::unordered_map<uint64_t, RemotePlayerMount> remotePlayerMounts_;
    std::unordered_map<uint64_t, uint32_t> pendingRemotePlayerMounts_;
    void processPendingRemotePlayerMounts();
    bool loadRemoteMountModel(uint32_t displayId, uint32_t& modelId,
                              std::string& modelPath, float& riderHeight);
    void removeRemotePlayerMount(uint64_t guid);

    // --- Local player GUID exclusion ---
    uint64_t spawnedPlayerGuid_ = 0;

    // --- Weapon model ID counter ---
    // Weapon model ids share CharacterRenderer's models map with NPC
    // composites, which are keyed by creature displayId (1..~35000). Starting
    // at 1000 collided with loaded NPC models once enough weapon reloads
    // advanced the counter - attachWeapon then instanced an NPC mesh as the
    // weapon. Reserve a range no displayId can reach.
    uint32_t nextWeaponModelId_ = 0x40000000u;

    // --- Spawn internal methods ---
    void spawnOnlineCreature(uint64_t guid, uint32_t displayId,
                             float x, float y, float z, float orientation, float scale = 1.0f);
    void spawnOnlinePlayer(uint64_t guid, uint8_t raceId, uint8_t genderId,
                           uint32_t appearanceBytes, uint8_t facialFeatures,
                           float x, float y, float z, float orientation);
    void setOnlinePlayerEquipment(uint64_t guid,
                                  const std::array<uint32_t, 19>& displayInfoIds,
                                  const std::array<uint8_t, 19>& inventoryTypes);
    void spawnOnlineGameObject(uint64_t guid, uint32_t entry, uint32_t displayId,
                               float x, float y, float z, float orientation, float scale = 1.0f,
                               const glm::quat& rotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
    // OBJECT_FIELD_SCALE_X last applied per creature (raw float bits).
    std::unordered_map<uint64_t, uint32_t> creatureServerScaleBits_;
};

} // namespace core
} // namespace wowee
