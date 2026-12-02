#include "rendering/animation/stand_pose.hpp"
#include "rendering/animation/creature_locomotion.hpp"
#include "rendering/animation/spell_cast_anim_policy.hpp"
#include "rendering/aura_marker_visibility.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "core/entity_spawner.hpp"
#include "core/weapon_attachment.hpp"
#include "core/helm_visual.hpp"
#include "core/geoset_rules.hpp"
#include "core/character_paths.hpp"
#include "pipeline/char_sections.hpp"
#include "pipeline/guild_tabard.hpp"

// M2 attachment 11 is the helm. 0 is the shield mount, which is where head gear
// was going: it attached, reported success, and hung off the forearm.
#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "rendering/renderer.hpp"
#include "rendering/placement_transform.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/corpse_aura_policy.hpp"
#include "rendering/unit_fade.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/terrain_manager.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/spell_visual_system.hpp"
#include "game/game_utils.hpp"
#include "game/corpse_fields.hpp"
#include "audio/npc_voice_manager.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_group_path.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/item_textures.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "game/game_handler.hpp"
#include "game/update_field_helpers.hpp"
#include "game/inventory.hpp"
#include "game/game_services.hpp"
#include "game/transport_manager.hpp"

#include <cassert>
#include <cmath>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace wowee {
namespace core {

namespace {
// The bare geoset ids, the group arithmetic and the appearance key all live in
// core/geoset_rules.hpp. This file used to carry its own copy of the constants,
// and the copy went stale: it named 2002 as "the" bare feet and never learned
// about 2001, which is how an HD model that spells its feet the other way lost
// them here while keeping them in the portrait.

// The head of a character's bare geoset set: the body, the one scalp it wears,
// and its facial hair.
//
// Two places build a player's geosets - one for a player seen across the world,
// one for the equipped composition - and they had already drifted: only one of
// them knew about the second bare-feet id, and only one of them treated a zero
// facial variant as "none" rather than as geoset x00.
std::unordered_set<uint16_t> bareGeosetsFor(uint16_t scalp,
                                            const EntitySpawner::FacialHairGeosets* facial,
                                            uint8_t raceId) {
    // No row for this character: the first variant of each facial group, which
    // on most models is the absence of the feature.
    const uint16_t f100 = facial ? facial->geoset100 : 1;
    const uint16_t f200 = facial ? facial->geoset200 : 1;
    const uint16_t f300 = facial ? facial->geoset300 : 1;
    return bareCharacterGeosets(scalp, f100, f200, f300, raceId);
}

uint16_t selectHairScalpGeoset(const std::unordered_map<uint32_t, uint16_t>& hairGeosets,
                               uint8_t raceId,
                               uint8_t genderId,
                               uint8_t hairStyleId) {
    const uint32_t key = appearanceKey(raceId, genderId, hairStyleId);
    auto it = hairGeosets.find(key);
    if (it != hairGeosets.end() && it->second > 0) {
        return it->second;
    }
    return 1;
}
} // namespace

bool EntitySpawner::loadCharacterMorphModel(uint32_t displayId, uint8_t raceId, uint8_t sexId,
                                            uint32_t& outModelId, std::string& outModelPath) {
    outModelId = 0;
    outModelPath.clear();
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return false;
    auto* charRenderer = renderer_->getCharacterRenderer();

    outModelPath = getModelPathForDisplayId(displayId);
    if (outModelPath.empty()) {
        outModelPath = game::getPlayerModelPath(
            static_cast<game::Race>(raceId),
            sexId == 1 ? game::Gender::FEMALE : game::Gender::MALE);
    }
    if (outModelPath.empty()) return false;

    const std::string stdPath = game::getPlayerModelPath(
        static_cast<game::Race>(raceId),
        sexId == 1 ? game::Gender::FEMALE : game::Gender::MALE);
    const uint32_t cacheKey = (!stdPath.empty() && outModelPath == stdPath)
        ? ((static_cast<uint32_t>(raceId) << 8) | static_cast<uint32_t>(sexId & 0xFF))
        : (0x80000000u | displayId);

    uint32_t modelId = 0;
    if (auto itCache = playerModelCache_.find(cacheKey); itCache != playerModelCache_.end()) {
        modelId = itCache->second;
        if (!charRenderer->getModelData(modelId)) {
            playerTextureSlotsByModelId_.erase(modelId);
            playerModelCache_.erase(itCache);
            modelId = 0;
        }
    }
    if (modelId == 0) {
        auto m2Data = assetManager_->readFile(outModelPath);
        if (m2Data.empty()) return false;
        pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
        if (model.vertices.empty()) return false;
        std::string skinPath = pipeline::skinPathForM2(outModelPath);
        auto skinData = assetManager_->readFile(skinPath);
        if (!skinData.empty() && model.version >= 264) {
            pipeline::M2Loader::loadSkin(skinData, model);
        }
        if (!model.isValid()) return false;
        pipeline::loadExternalAnimations(
            *assetManager_, outModelPath, m2Data, model,
            {rendering::anim::STAND, rendering::anim::WALK, rendering::anim::RUN,
             rendering::anim::STEALTH_STAND, rendering::anim::STEALTH_WALK,
             rendering::anim::STEALTH_RUN});
        modelId = nextPlayerModelId_++;
        if (!charRenderer->loadModel(model, modelId)) return false;
        playerModelCache_[cacheKey] = modelId;
    }

    auto [slotIt, inserted] = playerTextureSlotsByModelId_.try_emplace(modelId);
    if (inserted) {
        PlayerTextureSlots slots;
        if (const auto* md = charRenderer->getModelData(modelId)) {
            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                uint32_t t = md->textures[ti].type;
                if (t == 1 && slots.skin < 0) slots.skin = static_cast<int>(ti);
                else if (t == 6 && slots.hair < 0) slots.hair = static_cast<int>(ti);
                else if (t == 8 && slots.skinExtra < 0) slots.skinExtra = static_cast<int>(ti);
            }
        }
        slotIt->second = slots;
    }
    outModelId = modelId;
    return modelId != 0;
}

void EntitySpawner::buildPlayerBaseAppearance(uint32_t instanceId, uint32_t modelId,
                                              uint8_t raceId, uint8_t genderId,
                                              uint32_t appearanceBytes, uint8_t facialFeatures,
                                              OnlinePlayerAppearanceState& outState,
                                              uint8_t textureRaceId, uint8_t textureGenderId,
                                              bool useDefaultModelGeosets) {
    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer) return;

    const uint8_t texRace = (textureRaceId != 0) ? textureRaceId : raceId;
    const uint8_t texGender = (textureRaceId != 0 && textureGenderId <= 1) ? textureGenderId : genderId;
    const std::string defaultSkin = defaultBodySkinPath(texRace, texGender);
    const std::string pelvisPath = defaultPelvisPath(texRace, texGender);
    const AppearanceBytes look = unpackAppearanceBytes(appearanceBytes);
    const uint8_t hairStyleId = look.hairStyleId;

    std::string bodySkinPath = defaultSkin;
    std::string skinExtraPath, hairTexturePath;
    std::vector<pipeline::SkinLayer> faceLayers;
    std::vector<pipeline::SkinLayer> underwearPaths;

    if (auto charSectionsDbc = assetManager_->loadDBC("CharSections.dbc");
        charSectionsDbc && charSectionsDbc->isLoaded()) {
        const auto* csL = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
        const auto csF = pipeline::detectCharSectionsFields(charSectionsDbc.get(), csL);

        pipeline::CharacterAppearance who;
        who.raceId = texRace;
        who.sexId = texGender;
        who.skinId = look.skinId;
        who.faceId = look.faceId;
        who.hairStyleId = look.hairStyleId;
        who.hairColorId = look.hairColorId;
        who.facialHairId = facialFeatures;

        const auto sections = pipeline::resolveCharacterSections(
            charSectionsDbc.get(), csF, who,
            [](const std::string& path, void* ctx) {
                return static_cast<pipeline::AssetManager*>(ctx)->fileExists(path);
            },
            assetManager_);

        if (!sections.bodySkin.empty()) bodySkinPath = sections.bodySkin;
        skinExtraPath = sections.skinExtra;
        pipeline::appendFaceOverlayLayers(faceLayers, sections);
        hairTexturePath = sections.hair;
        underwearPaths = sections.underwear;

        if (!sections.exactFace) {
            LOG_WARNING("buildPlayerBaseAppearance: no DBC face match for face=",
                        static_cast<int>(look.faceId), " skin=", static_cast<int>(look.skinId),
                        " race=", static_cast<int>(raceId),
                        " sex=", static_cast<int>(genderId),
                        sections.haveFace ? " - using the nearest face instead"
                                          : " - this player will render with no face");
        }
    }

    rendering::VkTexture* compositeTex = nullptr;
    {
        std::vector<pipeline::SkinLayer> layers{{bodySkinPath, pipeline::SkinRegion::FullAtlas}};
        for (const auto& fl : faceLayers) layers.push_back(fl);
        for (const auto& up : underwearPaths) layers.push_back(up);
        if (layers.size() > 1) {
            compositeTex = charRenderer->compositeTextures(layers);
        } else {
            compositeTex = charRenderer->loadTexture(bodySkinPath);
        }
    }

    rendering::VkTexture* hairTex = nullptr;
    if (!hairTexturePath.empty()) {
        hairTex = charRenderer->loadTexture(hairTexturePath);
    }
    rendering::VkTexture* skinExtraTex = nullptr;
    if (!skinExtraPath.empty()) {
        skinExtraTex = charRenderer->loadTexture(skinExtraPath);
    } else if (texRace == raceId) {
        pipeline::CharacterSectionTextures resolved;
        resolved.bodySkin = bodySkinPath;
        resolved.skinExtra = skinExtraPath;
        resolved.underwear = underwearPaths;
        const std::string extraPath = pipeline::resolveSkinExtraTexture(resolved);
        if (!extraPath.empty()) skinExtraTex = charRenderer->loadTexture(extraPath);
        else skinExtraTex = charRenderer->loadTexture(pelvisPath);
    } else {
        // Cross-race bare morphs (e.g. Human -> 59 TaurenMale) whose source race
        // has no CharSections Texture2 leave Type 8 (SkinExtra) untextured white
        // on Native TBC 2.4.3 rather than projecting Human pelvis underwear onto
        // the Tauren mane and tail.
        skinExtraTex = charRenderer->loadTexture("");
    }

    const PlayerTextureSlots& slots = playerTextureSlotsByModelId_[modelId];
    if (slots.skin >= 0 && compositeTex) {
        charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(slots.skin), compositeTex);
    }
    if (slots.hair >= 0 && hairTex) {
        charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(slots.hair), hairTex);
    }
    if (slots.skinExtra >= 0 && skinExtraTex) {
        charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(slots.skinExtra), skinExtraTex);
    }

    const uint8_t geosetHairStyle = useDefaultModelGeosets ? 0u : hairStyleId;
    const uint8_t geosetFacial = useDefaultModelGeosets ? 0u : facialFeatures;
    const uint16_t selectedHairScalp = selectHairScalpGeoset(hairGeosetMap_, raceId, genderId, geosetHairStyle);
    auto itFacial = facialHairGeosetMap_.find(appearanceKey(raceId, genderId, geosetFacial));
    std::unordered_set<uint16_t> activeGeosets = bareGeosetsFor(
        selectedHairScalp,
        itFacial != facialHairGeosetMap_.end() ? &itFacial->second : nullptr, raceId);
    activeGeosets.insert(kGeosetNoCape);
    charRenderer->setActiveGeosets(instanceId, activeGeosets);

    outState = OnlinePlayerAppearanceState{};
    outState.instanceId = instanceId;
    outState.modelId = modelId;
    outState.raceId = raceId;
    outState.genderId = genderId;
    outState.appearanceBytes = appearanceBytes;
    outState.facialFeatures = facialFeatures;
    outState.bodySkinPath = bodySkinPath;
    for (const auto& fl : faceLayers) outState.underwearPaths.push_back(fl);
    for (const auto& up : underwearPaths) outState.underwearPaths.push_back(up);
}

void EntitySpawner::spawnOnlinePlayer(uint64_t guid,
                                    uint8_t raceId,
                                    uint8_t genderId,
                                    uint32_t appearanceBytes,
                                    uint8_t facialFeatures,
                                    float x, float y, float z, float orientation) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_ || !assetManager_->isInitialized()) return;
    if (playerInstances_.count(guid)) return;

    // Skip local player - already spawned as the main character
    if (gameHandler_) {
        uint64_t localGuid = gameHandler_->getPlayerGuid();
        uint64_t activeGuid = gameHandler_->getActiveCharacterGuid();
        if ((localGuid != 0 && guid == localGuid) ||
            (activeGuid != 0 && guid == activeGuid) ||
            (spawnedPlayerGuid_ != 0 && guid == spawnedPlayerGuid_)) {
            return;
        }
    }
    auto* charRenderer = renderer_->getCharacterRenderer();

    const auto entity = gameHandler_ ? gameHandler_->getEntityManager().getEntity(guid) : nullptr;
    if (gameHandler_ && !entity) {
        LOG_DEBUG("spawnOnlinePlayer: skipping removed entity guid=0x", std::hex, guid, std::dec);
        return;
    }
    const bool bones = entity && entity->getType() == game::ObjectType::CORPSE &&
        (entity->getField(game::CorpseFields::resolve().flags) & game::corpseFlagBones) != 0;
    if (bones) {
        const auto playerPath = game::getPlayerModelPath(static_cast<game::Race>(raceId),
            genderId == 1 ? game::Gender::FEMALE : game::Gender::MALE);
        const auto start = playerPath.find_last_of("/\\");
        const auto end = playerPath.find_last_of('.');
        assert(start != std::string::npos && end != std::string::npos && end > start);
        const std::string path = "World/Generic/PassiveDoodads/DeathSkeletons/" +
            playerPath.substr(start + 1, end - start - 1) + "DeathSkeleton.m2";
        const auto data = assetManager_->readFile(path);
        auto model = pipeline::M2Loader::load(data);
        if (!model.isValid()) { LOG_ERROR("Invalid corpse skeleton model: ", path); return; }
        const uint32_t modelId = nextPlayerModelId_++;
        if (!charRenderer->loadModel(model, modelId)) { LOG_ERROR("Cannot load corpse skeleton: ", path); return; }
        const auto position = coords::canonicalToRender(glm::vec3(x, y, z));
        const auto instance = charRenderer->createInstance(modelId, position,
            glm::vec3(0, 0, orientation + glm::radians(90.0f)), 1.0f);
        if (!instance) { LOG_ERROR("Cannot create corpse skeleton: ", path); return; }
        charRenderer->setInstanceDoodadLighting(instance, true);
        playerInstances_[guid] = instance;
        LOG_INFO("Corpse bones spawned guid=", guid, " model=", path);
        return;
    }

    // Base geometry model: cache by (race, gender)
    uint32_t cacheKey = (static_cast<uint32_t>(raceId) << 8) | static_cast<uint32_t>(genderId & 0xFF);
    uint32_t modelId = 0;
    auto itCache = playerModelCache_.find(cacheKey);
    if (itCache != playerModelCache_.end()) {
        modelId = itCache->second;
        if (!charRenderer->getModelData(modelId)) {
            LOG_WARNING("spawnOnlinePlayer: cached player model missing after world reload, reloading modelId=",
                        modelId, " race=", static_cast<int>(raceId),
                        " gender=", static_cast<int>(genderId));
            playerTextureSlotsByModelId_.erase(modelId);
            playerModelCache_.erase(itCache);
            modelId = 0;
        }
    }
    if (modelId == 0) {
        game::Race race = static_cast<game::Race>(raceId);
        game::Gender gender = (genderId == 1) ? game::Gender::FEMALE : game::Gender::MALE;
        std::string m2Path = game::getPlayerModelPath(race, gender);
        if (m2Path.empty()) {
            LOG_WARNING("spawnOnlinePlayer: unknown race/gender for guid 0x", std::hex, guid, std::dec,
                        " race=", static_cast<int>(raceId), " gender=", static_cast<int>(genderId));
            return;
        }

        auto m2Data = assetManager_->readFile(m2Path);
        if (m2Data.empty()) {
            LOG_WARNING("spawnOnlinePlayer: failed to read M2: ", m2Path);
            return;
        }

        pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
        if (model.vertices.empty()) {
            LOG_WARNING("spawnOnlinePlayer: failed to parse M2: ", m2Path);
            return;
        }

        // Skin file (only for WotLK M2s - vanilla has embedded skin)
        std::string skinPath = pipeline::skinPathForM2(m2Path);
        auto skinData = assetManager_->readFile(skinPath);
        if (!skinData.empty() && model.version >= 264) {
            pipeline::M2Loader::loadSkin(skinData, model);
        }

        // After skin loading, full model must be valid (vertices + indices)
        if (!model.isValid()) {
            LOG_WARNING("spawnOnlinePlayer: failed to load skin for M2: ", m2Path);
            return;
        }

        // Load standing, locomotion, and stealth sequences needed by remote players.
        pipeline::loadExternalAnimations(
            *assetManager_, m2Path, m2Data, model,
            {rendering::anim::STAND, rendering::anim::WALK, rendering::anim::RUN,
             rendering::anim::STEALTH_STAND, rendering::anim::STEALTH_WALK,
             rendering::anim::STEALTH_RUN});

        modelId = nextPlayerModelId_++;
        if (!charRenderer->loadModel(model, modelId)) {
            LOG_WARNING("spawnOnlinePlayer: failed to load model to GPU: ", m2Path);
            return;
        }

        playerModelCache_[cacheKey] = modelId;
    }

    // Determine texture slots once per model
    {
        auto [slotIt, inserted] = playerTextureSlotsByModelId_.try_emplace(modelId);
        if (inserted) {
            PlayerTextureSlots slots;
            if (const auto* md = charRenderer->getModelData(modelId)) {
                for (size_t ti = 0; ti < md->textures.size(); ti++) {
                    uint32_t t = md->textures[ti].type;
                    if (t == 1 && slots.skin < 0) slots.skin = static_cast<int>(ti);
                    else if (t == 6 && slots.hair < 0) slots.hair = static_cast<int>(ti);
                    else if (t == 8 && slots.skinExtra < 0) slots.skinExtra = static_cast<int>(ti);
                }
            }
            slotIt->second = slots;
        }
    }

    // Create instance at server position
    glm::vec3 renderPos = core::coords::canonicalToRender(glm::vec3(x, y, z));
    float renderYaw = orientation + glm::radians(90.0f);
    uint32_t instanceId = charRenderer->createInstance(modelId, renderPos, glm::vec3(0.0f, 0.0f, renderYaw), 1.0f);
    if (instanceId == 0) return;

    OnlinePlayerAppearanceState st;
    buildPlayerBaseAppearance(instanceId, modelId, raceId, genderId, appearanceBytes, facialFeatures, st);

    playerInstances_[guid] = instanceId;
    // Apply active SpellVisualKit procedures (e.g. Stealth 1784 CharProc 14 = 0.30,
    // GM Invisibility 37800 CharProc 14 = 0.50, Ghost 0x8CB9FD / 0.50) immediately
    // on creation so newly spawned or >320 yd remote players never flash opaque on
    // their first frame and newly attached equipment inherits kitOpacity/kitColor.
    if (entity) {
        syncUnitAuraVisuals(*entity, instanceId);
    }
    if (deadCreatureGuids_.count(guid)) {
        charRenderer->playAnimation(instanceId, rendering::anim::DEAD, true);
    } else {
        charRenderer->playAnimation(instanceId, remoteIdleAnimation(guid), true);
    }
    // Remote players entering visibility fade in over kUnitSpawnFadeInSeconds
    // (2.0 s cubic u^3) on Native TBC 2.4.3, matching creatures.
    charRenderer->startFadeIn(instanceId, rendering::kUnitSpawnFadeInSeconds, 1.0f);

    // The mount field may have arrived before this render instance, or the
    // player may be re-created without another values update. Reconcile from
    // retained entity state so already-mounted players are never left on foot.
    if (gameHandler_) {
        auto entity = gameHandler_->getEntityManager().getEntity(guid);
        auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
        if (unit && unit->getMountDisplayId() != 0) {
            setRemotePlayerMountDisplayId(guid, unit->getMountDisplayId());
        }
    }

    onlinePlayerAppearance_[guid] = std::move(st);
}

void EntitySpawner::setOnlinePlayerEquipment(uint64_t guid,
                                          const std::array<uint32_t, 19>& displayInfoIds,
                                          const std::array<uint8_t, 19>& inventoryTypes) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_ || !assetManager_->isInitialized()) return;

    // Skip local player - equipment handled by GameScreen::updateCharacterGeosets/Textures
    // via consumeOnlineEquipmentDirty(), which fires on the same server update.
    if (gameHandler_) {
        uint64_t localGuid = gameHandler_->getPlayerGuid();
        if (localGuid != 0 && guid == localGuid) return;
    }

    // If the player isn't spawned yet, store equipment until spawn.
    auto appIt = onlinePlayerAppearance_.find(guid);
    if (!playerInstances_.count(guid) || appIt == onlinePlayerAppearance_.end()) {
        pendingOnlinePlayerEquipment_[guid] = {displayInfoIds, inventoryTypes};
        return;
    }

    applyPlayerEquipmentToInstance(guid, appIt->second, displayInfoIds, inventoryTypes);
}

void EntitySpawner::applyPlayerEquipmentToInstance(uint64_t guid,
                                                   const OnlinePlayerAppearanceState& st,
                                                   const std::array<uint32_t, 19>& displayInfoIds,
                                                   const std::array<uint8_t, 19>& inventoryTypes) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_ || !assetManager_->isInitialized()) return;

    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer) return;
    if (st.instanceId == 0 || st.modelId == 0) return;

    if (st.bodySkinPath.empty()) {
        LOG_DEBUG("setOnlinePlayerEquipment: bodySkinPath empty for guid=0x", std::hex, guid, std::dec,
                    " instanceId=", st.instanceId, " - skipping equipment");
        return;
    }

    int nonZeroDisplay = 0;
    for (uint32_t d : displayInfoIds) if (d != 0) nonZeroDisplay++;
    LOG_DEBUG("setOnlinePlayerEquipment: guid=0x", std::hex, guid, std::dec,
                " instanceId=", st.instanceId, " nonZeroDisplayIds=", nonZeroDisplay,
                " head=", displayInfoIds[0], " chest=", displayInfoIds[4],
                " legs=", displayInfoIds[6], " mainhand=", displayInfoIds[15]);

    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc) return;
    const auto* idiL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;

    auto getGeosetGroup = [&](uint32_t displayInfoId, uint32_t fieldIdx) -> uint32_t {
        if (displayInfoId == 0) return 0;
        int32_t recIdx = displayInfoDbc->findRecordById(displayInfoId);
        if (recIdx < 0) return 0;
        return displayInfoDbc->getUInt32(static_cast<uint32_t>(recIdx), fieldIdx);
    };

    auto findDisplayIdByInvType = [&](std::initializer_list<uint8_t> types) -> uint32_t {
        for (int s = 0; s < 19; s++) {
            uint8_t inv = inventoryTypes[s];
            if (inv == 0 || displayInfoIds[s] == 0) continue;
            for (uint8_t t : types) {
                if (inv == t) return displayInfoIds[s];
            }
        }
        return 0;
    };

    auto hasInvType = [&](std::initializer_list<uint8_t> types) -> bool {
        for (int s = 0; s < 19; s++) {
            uint8_t inv = inventoryTypes[s];
            if (inv == 0) continue;
            for (uint8_t t : types) {
                if (inv == t) return true;
            }
        }
        return false;
    };

    // --- Geosets ---
    // Mirror the same group-range logic as CharacterPreview::applyEquipment to
    // keep other-player rendering consistent with the local character preview.
    // Group 4 (4xx) = forearms/gloves, 5 (5xx) = shins/boots, 8 (8xx) = wrists/sleeves,
    // 13 (13xx) = legs/trousers.  Missing defaults caused the shin-mesh gap (status.md).
    uint8_t hairStyleId = static_cast<uint8_t>((st.appearanceBytes >> 16) & 0xFF);
    const uint16_t selectedHairScalp = selectHairScalpGeoset(hairGeosetMap_, st.raceId, st.genderId, hairStyleId);
    auto itFacial = facialHairGeosetMap_.find(
        appearanceKey(st.raceId, st.genderId, st.facialFeatures));
    // The same bare set as everywhere else. This built its own and had drifted:
    // it named ears 701 where the other three name 702, which is the variant
    // that has ears on it - so a player composed through this path lost them.
    std::unordered_set<uint16_t> geosets = bareGeosetsFor(
        selectedHairScalp,
        itFacial != facialHairGeosetMap_.end() ? &itFacial->second : nullptr, st.raceId);

    const uint32_t geosetGroup1Field = idiL ? (*idiL)["GeosetGroup1"] : 7;
    const uint32_t geosetGroup3Field = idiL ? (*idiL)["GeosetGroup3"] : 9;

    std::unordered_set<uint16_t> modelGeosets;
    if (const auto* modelData = charRenderer->getModelData(st.modelId)) {
        for (const auto& batch : modelData->batches) {
            modelGeosets.insert(batch.submeshId);
        }
    }

    const uint32_t geosetGroup2Field = geosetGroup1Field + 1;
    PlayerEquipmentGeosetInput equipInput;
    {
        uint32_t did = findDisplayIdByInvType({5, 20});
        if (did == 0) did = findDisplayIdByInvType({4});
        equipInput.chestGG1 = getGeosetGroup(did, geosetGroup1Field);
        equipInput.chestGG2 = getGeosetGroup(did, geosetGroup2Field);
        equipInput.chestGG3 = getGeosetGroup(did, geosetGroup3Field);
    }
    equipInput.wristsGG1 = getGeosetGroup(findDisplayIdByInvType({9}), geosetGroup1Field);
    {
        const uint32_t did = findDisplayIdByInvType({7});
        equipInput.legsGG1 = getGeosetGroup(did, geosetGroup1Field);
        equipInput.legsGG2 = getGeosetGroup(did, geosetGroup2Field);
        equipInput.legsGG3 = getGeosetGroup(did, geosetGroup3Field);
    }
    equipInput.bootsGG1  = getGeosetGroup(findDisplayIdByInvType({8}), geosetGroup1Field);
    equipInput.glovesGG1 = getGeosetGroup(findDisplayIdByInvType({10}), geosetGroup1Field);
    equipInput.beltGG1   = getGeosetGroup(findDisplayIdByInvType({6}), geosetGroup1Field);
    equipInput.hasCape   = hasInvType({16});
    equipInput.capeGG1   = getGeosetGroup(findDisplayIdByInvType({16}), geosetGroup1Field);
    equipInput.hasTabard = hasInvType({19});
    equipInput.tabardGG1 = getGeosetGroup(findDisplayIdByInvType({19}), geosetGroup1Field);

    applyPlayerEquipmentGeosets(geosets, modelGeosets, equipInput);

    // What the helm covers - hair, beard channels, ears - per race and gender
    // from HelmetGeosetVisData. HEAD slot is index 0 of the equipment array.
    core::hideGeosetGroups(geosets, core::helmHiddenGeosetGroups(
        *assetManager_, displayInfoIds[0], st.raceId, st.genderId));

    charRenderer->setActiveGeosets(st.instanceId, geosets);

    // --- Helmet model attachment ---
    // HEAD slot is index 0 in the 19-element equipment array.
    // Helmet M2s are race/gender-specific (e.g. Helm_Plate_B_01_HuM.m2 for Human Male).
    if (displayInfoIds[0] != 0) {
        // Only the helm point - detaching 0 as well would drop the shield.
        charRenderer->detachWeapon(st.instanceId, kAttachHelm);

        const core::HelmVisual helm = core::resolveHelmVisual(
            *assetManager_, displayInfoIds[0], st.raceId, st.genderId);
        if (helm.valid()) {
            pipeline::M2Model helmModel;
            std::string helmPath;
            if (!helm.racialModelPath.empty()) {
                helmPath = helm.racialModelPath;
                if (!loadWeaponM2(helmPath, helmModel)) helmModel = {};
            }
            if (!helmModel.isValid()) {
                helmPath = helm.baseModelPath;
                loadWeaponM2(helmPath, helmModel);
            }

            if (helmModel.isValid()) {
                const uint32_t helmModelId = nextWeaponModelId_++;
                // Attachment point 0 (head bone), fallback to 11 (explicit head).
                const bool attached = charRenderer->attachWeapon(
                    st.instanceId, kAttachHelm, helmModel, helmModelId, helm.texturePath);
                if (attached) {
                    LOG_DEBUG("Attached player helmet: ", helmPath, " tex: ", helm.texturePath);
                }
            }
        }
    } else {
        // No helmet equipped - detach any existing helmet model
        charRenderer->detachWeapon(st.instanceId, kAttachHelm);
    }

    // --- Shoulder model attachment ---
    // SHOULDERS slot is index 2 in the 19-element equipment array.
    // Shoulders have TWO M2 models (left + right) attached at points 6 and 5.
    // ItemDisplayInfo.dbc: LeftModel → left shoulder (6), RightModel → right shoulder (5).
    charRenderer->detachWeapon(st.instanceId, core::kAttachRightShoulder);
    charRenderer->detachWeapon(st.instanceId, core::kAttachLeftShoulder);
    if (displayInfoIds[2] != 0) {
        const core::ShoulderVisual shoulders = core::resolveShoulderVisual(
            *assetManager_, displayInfoIds[2], st.raceId, st.genderId);
        const auto attachSide = [&](const core::HelmVisual& side, uint32_t attachPoint, const char* label) {
            if (!side.valid()) return;
            pipeline::M2Model model;
            std::string path;
            if (!side.racialModelPath.empty()) {
                path = side.racialModelPath;
                if (!loadWeaponM2(path, model)) model = {};
            }
            if (!model.isValid()) {
                path = side.baseModelPath;
                loadWeaponM2(path, model);
            }
            if (!model.isValid()) return;
            const uint32_t modelId = nextWeaponModelId_++;
            if (charRenderer->attachWeapon(st.instanceId, attachPoint, model, modelId, side.texturePath)) {
                LOG_DEBUG("Attached ", label, " shoulder: ", path, " tex: ", side.texturePath);
            }
        };
        attachSide(shoulders.left, core::kAttachLeftShoulder, "left");
        attachSide(shoulders.right, core::kAttachRightShoulder, "right");
    }

    // --- Cape texture (group 15 / texture type 2) ---
    // The geoset above enables the cape mesh, but without a texture it renders blank.
    if (hasInvType({16})) {
        // Back/cloak is WoW equipment slot 14 (BACK) in the 19-element array.
        uint32_t capeDid = displayInfoIds[14];
        if (capeDid != 0) {
            int32_t capeRecIdx = displayInfoDbc->findRecordById(capeDid);
            if (capeRecIdx >= 0) {
                const uint32_t leftTexField = idiL ? (*idiL)["LeftModelTexture"] : 3u;
                // RightModelTexture is the field right after LeftModelTexture.
                // Some cloaks (e.g. Jaina's Radiance) carry their texture only in
                // the right field; the character-preview screen checks both, so
                // match it here - otherwise the world model shows the cape mesh
                // untextured even though the paperdoll preview looks correct.
                const uint32_t rightTexField = leftTexField + 1;
                std::string leftName = displayInfoDbc->getString(
                    static_cast<uint32_t>(capeRecIdx), leftTexField);
                std::string rightName = displayInfoDbc->getString(
                    static_cast<uint32_t>(capeRecIdx), rightTexField);

                std::vector<std::string> capeNames;
                auto addCapeName = [&](const std::string& n) {
                    if (!n.empty() &&
                        std::find(capeNames.begin(), capeNames.end(), n) == capeNames.end())
                        capeNames.push_back(n);
                };
                if (st.genderId == 1) { addCapeName(rightName); addCapeName(leftName); }
                else                  { addCapeName(leftName);  addCapeName(rightName); }

                if (!capeNames.empty()) {
                    // Where a cape's art might be, in the order to try it -
                    // pipeline/item_textures.hpp. Written out here, in the NPC
                    // path and in the portrait, identically, which is the only
                    // reason the three agreed.
                    std::vector<std::string> capeCandidates;
                    for (const auto& capeName : capeNames) {
                        for (auto& c : pipeline::capeTextureCandidates(capeName, st.genderId == 1)) {
                            if (std::find(capeCandidates.begin(), capeCandidates.end(), c) ==
                                capeCandidates.end()) {
                                capeCandidates.push_back(std::move(c));
                            }
                        }
                    }

                    const rendering::VkTexture* whiteTex = charRenderer->loadTexture("");
                    rendering::VkTexture* capeTexture = nullptr;
                    for (const auto& candidate : capeCandidates) {
                        rendering::VkTexture* tex = charRenderer->loadTexture(candidate);
                        if (tex && tex != whiteTex) {
                            capeTexture = tex;
                            break;
                        }
                    }

                    if (capeTexture) {
                        // Bind only type-2 (Object Skin) slots; group 15 also carries
                        // non-cape batches such as TaurenMale's tail (type 8) and
                        // ScourgeMale's exposed spine (type 1).
                        if (const auto* md = charRenderer->getModelData(st.modelId)) {
                            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                                if (md->textures[ti].type == 2) {
                                    charRenderer->setTextureSlotOverride(
                                        st.instanceId, static_cast<uint16_t>(ti), capeTexture);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // --- Textures (skin atlas compositing) ---

    uint32_t texRegionFields[8];
    pipeline::getItemDisplayInfoTextureFields(*displayInfoDbc, idiL, texRegionFields);

    std::vector<std::pair<int, std::string>> regionLayers;
    const bool isFemale = (st.genderId == 1);

    pipeline::GuildTabardEmblem remoteGuildTabard;
    if (gameHandler_) {
        if (guid == gameHandler_->getPlayerGuid()) {
            const auto& qd = gameHandler_->getGuildQueryData();
            if (qd.guildId != 0) {
                remoteGuildTabard.emblemStyle = qd.emblemStyle;
                remoteGuildTabard.emblemColor = qd.emblemColor;
                remoteGuildTabard.borderStyle = qd.borderStyle;
                remoteGuildTabard.borderColor = qd.borderColor;
                remoteGuildTabard.backgroundColor = qd.backgroundColor;
            }
        } else {
            const uint32_t guildId = gameHandler_->getEntityGuildId(guid);
            if (guildId != 0) {
                // Ensure the guild query is dispatched if not cached yet.
                (void)gameHandler_->lookupGuildName(guildId);
                if (const auto* qd = gameHandler_->getGuildQueryData(guildId)) {
                    remoteGuildTabard.emblemStyle = qd->emblemStyle;
                    remoteGuildTabard.emblemColor = qd->emblemColor;
                    remoteGuildTabard.borderStyle = qd->borderStyle;
                    remoteGuildTabard.borderColor = qd->borderColor;
                    remoteGuildTabard.backgroundColor = qd->backgroundColor;
                }
            }
        }
    }

    const bool legsHasSkirt = equipInput.legsGG3 > 0;
    const std::array<int, 19> slotOrder = legsHasSkirt
        ? std::array<int, 19>{0, 1, 2, 3, 7, 6, 4, 8, 9, 5, 10, 11, 12, 13, 14, 15, 16, 17, 18}
        : std::array<int, 19>{0, 1, 2, 3, 6, 7, 4, 8, 9, 5, 10, 11, 12, 13, 14, 15, 16, 17, 18};
    for (int s : slotOrder) {
        uint32_t did = displayInfoIds[s];
        if (did == 0) continue;
        int32_t recIdx = displayInfoDbc->findRecordById(did);
        if (recIdx < 0) continue;

        bool appendedCustomTabard = false;
        for (int region = 0; region < 8; region++) {
            if (!pipeline::itemPaintsRegion(inventoryTypes[s], region)) continue;
            std::string texName = displayInfoDbc->getString(
                static_cast<uint32_t>(recIdx), texRegionFields[region]);
            if (texName.empty()) continue;

            if (s == 18 && remoteGuildTabard.isValid() &&
                pipeline::isGuildTabardTextureName(texName)) {
                if (!appendedCustomTabard) {
                    pipeline::appendGuildTabardRegionLayers(regionLayers, remoteGuildTabard);
                    appendedCustomTabard = true;
                }
                continue;
            }

            std::string fullPath = pipeline::resolveItemRegionTexture(
                *assetManager_, region, texName, isFemale);
            if (fullPath.empty()) continue;

            regionLayers.emplace_back(region, fullPath);
        }
    }

    const auto slotsIt = playerTextureSlotsByModelId_.find(st.modelId);
    if (slotsIt == playerTextureSlotsByModelId_.end()) return;
    const PlayerTextureSlots& slots = slotsIt->second;
    if (slots.skin < 0) return;

    rendering::VkTexture* newTex = charRenderer->compositeWithRegions(st.bodySkinPath, st.underwearPaths, regionLayers);
    if (newTex) {
        charRenderer->setTextureSlotOverride(st.instanceId, static_cast<uint16_t>(slots.skin), newTex);
    }

    applyPlayerWeaponsToInstance(guid, st.instanceId, displayInfoIds, inventoryTypes);
}

void EntitySpawner::applyPlayerWeaponsToInstance(uint64_t guid,
                                                 uint32_t instanceId,
                                                 const std::array<uint32_t, 19>& displayInfoIds,
                                                 const std::array<uint8_t, 19>& inventoryTypes) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_ || !assetManager_->isInitialized()) return;
    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer || instanceId == 0) return;
    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc) return;

    // --- Weapon model attachment ---
    // Item SheatheType comes with the item query of each visible entry;
    // corpses carry display ids only and keep their weapons in hand.
    const bool isLocalPlayer = gameHandler_ && guid != 0 && guid == gameHandler_->getPlayerGuid();
    const auto* visibleEntries = (!isLocalPlayer && gameHandler_)
        ? gameHandler_->getOtherPlayerVisibleEquipment(guid) : nullptr;
    for (const uint32_t point : {kAttachShield, kAttachRightHand, kAttachLeftHand})
        charRenderer->detachWeapon(instanceId, point);
    for (const auto equipSlot : {game::EquipSlot::MAIN_HAND, game::EquipSlot::OFF_HAND,
                                 game::EquipSlot::RANGED}) {
        const int slotIndex = static_cast<int>(equipSlot);
        const uint32_t weapDisplayId = displayInfoIds[slotIndex];
        if (weapDisplayId == 0) continue;
        if (!isLocalPlayer && !visibleEntries && equipSlot == game::EquipSlot::RANGED) continue;

        int32_t recIdx = displayInfoDbc->findRecordById(weapDisplayId);
        if (recIdx < 0) continue;

        const auto art = pipeline::readItemDisplayArt(*displayInfoDbc,
                                                      static_cast<uint32_t>(recIdx));
        if (art.modelFile.empty()) continue;
        const std::string& modelFile = art.modelFile;
        const std::string& textureName = art.textureName;

        int8_t heldState = -1;
        uint32_t sheath = UINT32_MAX;
        if (isLocalPlayer) {
            const auto& eqSlot = gameHandler_->getInventory().getEquipSlot(equipSlot);
            const auto* info = eqSlot.empty() ? nullptr : gameHandler_->getItemInfo(eqSlot.item.itemId);
            if (!info) {
                LOG_DEBUG("setOnlinePlayerEquipment: local item not yet queried; weapon waits for loadEquippedWeapons");
                continue;
            }
            heldState = static_cast<int8_t>(heldSheathState(equipSlot));
            sheath = sheathAttachment(static_cast<uint8_t>(info->sheath), equipSlot);
            if (sheath != UINT32_MAX && !charRenderer->hasAttachmentPoint(instanceId, sheath)) {
                sheath = UINT32_MAX;
            }
        } else if (visibleEntries) {
            const auto* info = gameHandler_->getItemInfo((*visibleEntries)[slotIndex]);
            if (!info) {
                LOG_DEBUG("setOnlinePlayerEquipment: item ", (*visibleEntries)[slotIndex],
                          " not yet queried; weapon waits for the re-emit");
                continue;
            }
            heldState = static_cast<int8_t>(heldSheathState(equipSlot));
            sheath = sheathAttachment(static_cast<uint8_t>(info->sheath), equipSlot);
            if (sheath != UINT32_MAX && !charRenderer->hasAttachmentPoint(instanceId, sheath)) {
                LOG_WARNING("setOnlinePlayerEquipment: player model has no sheath attachment ", sheath);
                sheath = UINT32_MAX;
            }
        }

        // Try Weapon directory first, then Shield
        std::string m2Path = "Item\\ObjectComponents\\Weapon\\" + modelFile;
        pipeline::M2Model weaponModel;
        if (!loadWeaponM2(m2Path, weaponModel)) {
            m2Path = "Item\\ObjectComponents\\Shield\\" + modelFile;
            if (!loadWeaponM2(m2Path, weaponModel)) continue;
        }

        // Build texture path
        std::string texturePath;
        if (!textureName.empty()) {
            texturePath = "Item\\ObjectComponents\\Weapon\\" + textureName + ".blp";
            if (!assetManager_->fileExists(texturePath)) {
                texturePath = "Item\\ObjectComponents\\Shield\\" + textureName + ".blp";
                if (!assetManager_->fileExists(texturePath)) texturePath.clear();
            }
        }

        uint32_t weaponModelId = nextWeaponModelId_++;
        const uint32_t held = heldAttachment(equipSlot, inventoryTypes[slotIndex]);
        if (charRenderer->attachWeapon(instanceId, held, weaponModel, weaponModelId, texturePath,
                                       glm::mat4(1.0f), heldState, sheath)) {
            std::pair<uint32_t, uint32_t> enchantPair{0u, 0u};
            if (isLocalPlayer) {
                const uint64_t itemGuid = gameHandler_->getEquipSlotGuid(slotIndex);
                if (itemGuid != 0) enchantPair = gameHandler_->getItemEnchantIds(itemGuid);
            } else if (const auto* enchants = gameHandler_->getOtherPlayerVisibleEnchants(guid)) {
                enchantPair = (*enchants)[slotIndex];
            }
            const auto [permanent, temporary] = enchantPair;
            attachItemVisual(instanceId, held, heldState,
                             equippedItemVisual(weapDisplayId, permanent, temporary));
        }
    }
    if (const auto entity = gameHandler_ ? gameHandler_->getEntityManager().getEntity(guid) : nullptr) {
        const auto* unit = dynamic_cast<const game::Unit*>(entity.get());
        charRenderer->setLatchWeaponsDrawnByAnimation(instanceId, false);
        charRenderer->setSheathState(instanceId,
            game::effectiveUnitSheathState(
                static_cast<uint8_t>(entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2)) & 0xFFu),
                unit ? unit->getUnitFlags() : 0u));
    }
}

uint32_t EntitySpawner::remoteIdleAnimation(uint64_t guid) const {
    auto entity = gameHandler_->getEntityManager().getEntity(guid);
    if (!entity) return rendering::anim::STAND;
    const auto state = static_cast<uint8_t>(entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_1)));
    if (state != 0) return rendering::standPose(state).idle;
    const auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
    if (deadCreatureGuids_.contains(guid) ||
        (unit && game::isUnitDeadPose(unit->getHealth(), unit->getMaxHealth(),
                                      unit->getDynamicFlags(), state, unit->getNpcEmoteState()))) {
        return rendering::anim::DEAD;
    }
    const uint32_t castHold = remoteCastHold(guid);
    const uint32_t aura = remoteAuraStateAnimation(guid);
    if (const auto overlay = rendering::remoteOverlayIdle(
            castHold, aura, rendering::SpellVisualSystem::kNoAnimation))
        return *overlay;
    if (remoteIdlesInHover(guid)) return rendering::anim::FLY_IDLE;
    // A unit meleeing a living target holds its ready stance between swings;
    // the original never rolls Stand fidgets then (Ice Claw Bear,
    // combat_observations) and drops back to Stand once the target dies or
    // despawns even without a subsequent SMSG_ATTACKSTOP.
    if (unit && unit->getMeleeVictimGuid() != 0) {
        const uint64_t victimGuid = unit->getMeleeVictimGuid();
        const auto victimEnt = gameHandler_->getEntityManager().getEntity(victimGuid);
        const auto* victimUnit = (victimEnt && victimEnt->isUnit())
            ? static_cast<const game::Unit*>(victimEnt.get())
            : nullptr;
        const bool liveVictim = game::isLiveMeleeVictim(
            victimUnit != nullptr,
            deadCreatureGuids_.contains(victimGuid),
            victimUnit ? victimUnit->getHealth() : 0u,
            victimUnit ? victimUnit->getMaxHealth() : 0u,
            victimUnit ? victimUnit->getDynamicFlags() : 0u);
        if (game::unitHoldsMeleeReadyStance(
                unit->getUnitFlags(), unit->getHealth(), victimGuid, liveVictim)) {
            return meleeReadyAnimation(*unit);
        }
    }
    if (auto it = creatureActiveEmotes_.find(guid); it != creatureActiveEmotes_.end()) return it->second;
    if (unit) {
        if (const uint32_t emoteAnim = rendering::AnimationController::getEmoteAnimByEmotesId(unit->getNpcEmoteState());
            emoteAnim != 0) {
            return emoteAnim;
        }
        if (unit->hasCreepVisibility() && unit->getHealth() > 0) {
            auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
            const uint32_t instance = resolveRemoteUnitVisualInstanceId(
                drawnInstanceIdForGuid(guid),
                getCreatureInstanceId(guid),
                getPlayerInstanceId(guid));
            if (cr && instance != 0 && cr->hasAnimation(instance, rendering::anim::STEALTH_STAND)) {
                return rendering::anim::STEALTH_STAND;
            }
        }
    }
    return rendering::anim::STAND;
}

bool EntitySpawner::remoteIdlesInHover(uint64_t guid) const {
    if (hoverAirborne_.contains(guid)) return true;
    const auto flags = remoteMovementFlags_.find(guid);
    if (flags == remoteMovementFlags_.end() ||
        (flags->second & static_cast<uint32_t>(game::MovementFlags::LEVITATING)) == 0) return false;
    // Players carry their own flags in every MSG_MOVE; only creatures were observed.
    const auto entity = gameHandler_->getEntityManager().getEntity(guid);
    return entity && entity->getType() == game::ObjectType::UNIT;
}

uint32_t EntitySpawner::remoteAuraStateAnimation(uint64_t guid) const {
    const auto* visuals = renderer_ ? renderer_->getSpellVisualSystem() : nullptr;
    if (!visuals) return rendering::SpellVisualSystem::kNoAnimation;
    const uint32_t instance = resolveRemoteUnitVisualInstanceId(
        drawnInstanceIdForGuid(guid),
        getCreatureInstanceId(guid),
        getPlayerInstanceId(guid));
    return instance ? visuals->auraStateAnimation(instance) : rendering::SpellVisualSystem::kNoAnimation;
}

uint32_t EntitySpawner::remoteAuraLocomotion(uint64_t guid) const {
    const uint32_t aura = remoteAuraStateAnimation(guid);
    return aura == rendering::SpellVisualSystem::kNoAnimation || aura == rendering::anim::STAND ? 0 : aura;
}

void EntitySpawner::setRemoteCastHold(uint64_t guid, uint32_t animationId) {
    if (animationId == 0) remoteCastHolds_.erase(guid);
    else remoteCastHolds_[guid] = animationId;
}

bool EntitySpawner::remoteGaitWalks(uint64_t guid, uint32_t locomotionInstanceId) const {
    assert(gameHandler_ && renderer_ && renderer_->getCharacterRenderer());
    const auto entity = gameHandler_->getEntityManager().getEntity(guid);
    // Player clients send their own gait in every MSG_MOVE's WALK_MODE bit.
    if (!entity || entity->getType() != game::ObjectType::UNIT)
        return creatureWalkingState_.count(guid) > 0;
    auto* characters = renderer_->getCharacterRenderer();
    // Native TBC 2.4.3 compares creature spline ground speed against 2.0x the
    // unit's authoritative groundWalkSpeed (from UPDATEFLAG_LIVING /
    // SMSG_SPLINE_SET_WALK_SPEED, with M2 Walk.movingSpeed / 2.5 fallback when
    // unset) scaled by OBJECT_FIELD_SCALE_X, not CreatureDisplayInfo scale.
    float serverScale = 1.0f;
    const uint16_t scaleIdx = game::fieldIndex(game::UF::OBJECT_FIELD_SCALE_X);
    if (scaleIdx != 0xFFFF) {
        const auto field = entity->getFields().find(scaleIdx);
        if (field != entity->getFields().end()) {
            const float raw = std::bit_cast<float>(field->second);
            if (raw > 0.0f) serverScale = raw;
        }
    }
    const std::optional<float> stride = rendering::splineWalkStride(
        characters->locomotionMoveSpeed(locomotionInstanceId, rendering::anim::WALK),
        characters->hasAnimation(locomotionInstanceId, rendering::anim::WALK),
        entity->groundWalkSpeed,
        serverScale);
    // A model without a Walk sequence has nothing to walk with.
    if (!stride) return false;
    return rendering::splineGroundGaitWalks(entity->getLocomotionSpeed(), *stride);
}

bool EntitySpawner::isCreatureEffectivelySwimming(uint64_t guid, const glm::vec3& renderPos) const {
    if (creatureSwimmingState_.count(guid) == 0) return false;
    if (!renderer_ || !renderer_->getWaterRenderer()) return true;
    const auto* terrain = renderer_->getTerrainManager();
    const auto* wmo = renderer_->getWMORenderer();
    const bool terrainPending = terrain && terrain->isGroundPendingAt(renderPos.x, renderPos.y);
    const bool worldLoaded = !terrainPending &&
                             ((terrain && terrain->getLoadedTileCount() > 0) ||
                              (wmo && wmo->getInstanceCount() > 0));
    const auto surface = worldLoaded
        ? renderer_->getWaterRenderer()->getNearestWaterHeightAt(
              renderPos.x, renderPos.y, renderPos.z, 100.0f)
        : std::nullopt;
    std::optional<float> floorZ;
    if (worldLoaded && surface) {
        const float probeZ = renderPos.z + 1.5f;
        if (terrain) {
            if (auto th = terrain->getHeightAt(renderPos.x, renderPos.y); th && *th <= probeZ) {
                floorZ = *th;
            }
        }
        if (wmo) {
            if (auto wh = wmo->getFloorHeight(renderPos.x, renderPos.y, probeZ, nullptr, renderPos.z);
                wh && *wh <= probeZ && (!floorZ || *wh > *floorZ)) {
                floorZ = *wh;
            }
        }
        if (const auto* m2 = renderer_->getM2Renderer()) {
            if (auto mh = m2->getFloorHeight(renderPos.x, renderPos.y, probeZ);
                mh && *mh <= probeZ && (!floorZ || *mh > *floorZ)) {
                floorZ = *mh;
            }
        }
    }
    return rendering::effectiveCreatureSwimming(true, worldLoaded, renderPos.z, surface, floorZ);
}

uint32_t EntitySpawner::remoteResumeAnimation(uint64_t guid) const {
    // The per-frame sync replays locomotion only when the moving state
    // changes, so a one-shot that ends mid-move must resume it itself.
    if (const auto moving = creatureWasMoving_.find(guid); moving != creatureWasMoving_.end() && moving->second) {
        if (const uint32_t aura = remoteAuraLocomotion(guid)) return aura;
        const uint32_t instanceId = resolveRemoteUnitVisualInstanceId(
            drawnInstanceIdForGuid(guid),
            getCreatureInstanceId(guid),
            getPlayerInstanceId(guid));
        const auto entity = gameHandler_->getEntityManager().getEntity(guid);
        const auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
        const bool stealthed = unit && unit->hasCreepVisibility();
        const bool swimming = entity
            ? isCreatureEffectivelySwimming(
                  guid, core::coords::canonicalToRender(
                            glm::vec3(entity->getLatestX(), entity->getLatestY(), entity->getLatestZ())))
            : (creatureSwimmingState_.count(guid) > 0);
        return rendering::creatureMovingAnimation(creatureFlyingState_.count(guid) > 0,
                                                  swimming,
                                                  remoteGaitWalks(guid, instanceId),
                                                  stealthed);
    }
    return remoteIdleAnimation(guid);
}

rendering::WeaponLoadout EntitySpawner::meleeWeaponLoadout(const game::Unit& unit) const {
    rendering::WeaponLoadout loadout{};
    uint32_t itemClass = 0, subClass = 0, inventoryType = 0;
    if (unit.getType() == game::ObjectType::PLAYER) {
        const auto* equipment = gameHandler_->getOtherPlayerVisibleEquipment(unit.getGuid());
        if (equipment && (*equipment)[15] != 0) {
            if (const auto* item = gameHandler_->getItemInfo((*equipment)[15])) {
                itemClass = item->itemClass;
                subClass = item->subClass;
                inventoryType = item->inventoryType;
            }
        }
        if (equipment && (*equipment)[16] != 0) {
            if (const auto* oh = gameHandler_->getItemInfo((*equipment)[16])) {
                rendering::applyOffHandWeaponSubclass(
                    loadout, oh->itemClass, oh->subClass, oh->inventoryType);
            }
        }
    } else {
        const uint16_t slots = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_SLOT_ID);
        const uint16_t info = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_INFO);
        assert(slots != 0xFFFF);
        if (unit.getField(slots) != 0) {
            if (info != 0xFFFF) {
                // Pre-Wrath (CMaNGOS Creature::SetVirtualItem): first word byte 0
                // class, byte 1 subclass; second word byte 0 inventory type.
                itemClass = unit.getField(info) & 0xFF;
                subClass = (unit.getField(info) >> 8) & 0xFF;
                inventoryType = unit.getField(info + 1) & 0xFF;
            } else if (auto itemDbc = assetManager_->loadDBC("Item.dbc")) {
                const int32_t record = itemDbc->findRecordById(unit.getField(slots));
                if (record >= 0) {
                    itemClass = itemDbc->getUInt32(record, 1);
                    subClass = itemDbc->getUInt32(record, 2);
                    inventoryType = itemDbc->getUInt32(record, 6);
                }
            }
        }
    }
    rendering::applyMainHandWeaponSubclass(
        loadout, itemClass, subClass, static_cast<uint8_t>(inventoryType));
    return loadout;
}

EntitySpawner::MeleeWeaponAnimations EntitySpawner::meleeWeaponAnimations(const game::Unit& unit) const {
    const auto loadout = meleeWeaponLoadout(unit);
    // Shared ItemSubClass.dbc rule with local CombatFSM: 2HL covers Polearm (6),
    // Staff (10), Spear (17), and Fishing Pole (20); 2H covers 2H Axe/Mace/Sword
    // and 2H Exotic; Fist (13) uses Unarmed; Dagger (15) uses Pierce; 1H and
    // Miscellaneous (14) use Ready1H / Attack1H.
    return {rendering::meleeReadyAnimation(loadout),
            rendering::meleeNormalAttackAnimation(loadout)};
}

std::optional<EntitySpawner::RangedWeaponAnimations>
EntitySpawner::rangedWeaponAnimations(const game::Unit& unit) const {
    uint32_t itemClass = 0, subClass = 0;
    if (unit.getType() == game::ObjectType::PLAYER) {
        const auto* equipment = gameHandler_->getOtherPlayerVisibleEquipment(unit.getGuid());
        if (!equipment || (*equipment)[17] == 0) return std::nullopt;
        const auto* item = gameHandler_->getItemInfo((*equipment)[17]);
        if (!item) return std::nullopt;
        itemClass = item->itemClass;
        subClass = item->subClass;
    } else {
        const uint16_t slots = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_SLOT_ID);
        const uint16_t info = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_INFO);
        assert(slots != 0xFFFF);
        constexpr uint16_t kRangedSlot = 2;
        if (unit.getField(slots + kRangedSlot) == 0) return std::nullopt;
        if (info != 0xFFFF) {
            // Pre-Wrath: first word byte 0 class, byte 1 subclass (Creature::SetVirtualItem).
            itemClass = unit.getField(info + kRangedSlot * 2) & 0xFF;
            subClass = (unit.getField(info + kRangedSlot * 2) >> 8) & 0xFF;
        } else if (auto itemDbc = assetManager_->loadDBC("Item.dbc")) {
            const int32_t record = itemDbc->findRecordById(unit.getField(slots + kRangedSlot));
            if (record < 0) return std::nullopt;
            itemClass = itemDbc->getUInt32(record, 1);
            subClass = itemDbc->getUInt32(record, 2);
        }
    }
    if (itemClass != game::ITEM_CLASS_WEAPON) return std::nullopt;
    namespace A = rendering::anim;
    // Build 8606, Spectral Sentry (Monster - Crossbow, subclass 18) casting
    // Shoot (29575, 500 ms, no SpellVisual): the crossbow comes level to the
    // shoulder at SMSG_SPELL_START and stays there through the cast (HoldRifle
    // 110; ReadyRifle 48 holds it at the waist), kicks up at SMSG_SPELL_GO and
    // is lowered a second later (AttackRifle 49, 1000 ms)
    // (_experiments/20261118T091949Z.creature_swing_anim, fix110). Guns share
    // the rifle pair; bows take their own (HoldBow 109, AttackBow 46) - neither
    // observed yet.
    switch (subClass) {
        case game::WEAPON_SUBCLASS_CROSSBOW:
        case game::WEAPON_SUBCLASS_GUN: return RangedWeaponAnimations{A::HOLD_RIFLE, A::ATTACK_RIFLE};
        case game::WEAPON_SUBCLASS_BOW: return RangedWeaponAnimations{A::HOLD_BOW, A::ATTACK_BOW};
        default: return std::nullopt;
    }
}

void EntitySpawner::setCreatureRangedDrawn(uint64_t guid, bool drawn) {
    if (drawn == (creatureRangedDrawn_.count(guid) > 0)) return;
    if (drawn) creatureRangedDrawn_.insert(guid);
    else creatureRangedDrawn_.erase(guid);
    const uint32_t instanceId = getCreatureInstanceId(guid);
    const auto entity = gameHandler_->getEntityManager().getEntity(guid);
    if (instanceId == 0 || !entity) return;
    const auto* unit = dynamic_cast<const game::Unit*>(entity.get());
    renderer_->getCharacterRenderer()->setSheathState(instanceId,
        drawn ? 2
              : game::effectiveUnitSheathState(
                    static_cast<uint8_t>(entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2)) & 0xFFu),
                    unit ? unit->getUnitFlags() : 0u));
}

uint32_t EntitySpawner::offHandAttackAnimation(const game::Unit& unit) const {
    namespace A = rendering::anim;
    uint32_t itemClass = 0, subClass = 0;
    if (unit.getType() == game::ObjectType::PLAYER) {
        const auto* equipment = gameHandler_->getOtherPlayerVisibleEquipment(unit.getGuid());
        if (equipment && (*equipment)[16] != 0) {
            if (const auto* item = gameHandler_->getItemInfo((*equipment)[16])) {
                itemClass = item->itemClass;
                subClass = item->subClass;
            }
        }
    } else {
        const uint16_t slots = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_SLOT_ID);
        const uint16_t info = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_INFO);
        assert(slots != 0xFFFF);
        constexpr uint16_t kOffHandSlot = 1;
        if (unit.getField(slots + kOffHandSlot) != 0) {
            if (info != 0xFFFF) {
                itemClass = unit.getField(info + kOffHandSlot * 2) & 0xFF;
                subClass = (unit.getField(info + kOffHandSlot * 2) >> 8) & 0xFF;
            } else if (auto itemDbc = assetManager_->loadDBC("Item.dbc")) {
                const int32_t record = itemDbc->findRecordById(unit.getField(slots + kOffHandSlot));
                if (record >= 0) {
                    itemClass = itemDbc->getUInt32(record, 1);
                    subClass = itemDbc->getUInt32(record, 2);
                }
            }
        }
    }
    // Build 8606, unarmed dual-wielding Brutallus: off-hand swings play
    // AttackOff (87), main-hand swings AttackUnarmed (16); weapon off hands
    // follow the local player's choice (combat_fsm) and were not observed.
    if (itemClass != game::ITEM_CLASS_WEAPON) return A::ATTACK_UNARMED_OFF;
    if (subClass == game::WEAPON_SUBCLASS_DAGGER) return A::ATTACK_OFF_PIERCE;
    return A::ATTACK_OFF;
}

uint32_t EntitySpawner::meleeReadyAnimation(const game::Unit& unit) const {
    return meleeWeaponAnimations(unit).ready;
}

uint32_t EntitySpawner::combatBloodSpurt(uint32_t displayId, bool large, bool back) {
    if (!bloodTables_) {
        // violenceLevel is a 0..2 CVar selecting a UnitBloodLevels column.
        // Build 8606 with no violenceLevel in Config.wtf shows red blood on a
        // BloodID 1 bear, whose levels are {0, 2 (green), 1 (red)}: level 2.
        constexpr uint32_t kViolenceLevel = 2;
        auto* layouts = pipeline::getActiveDBCLayout();
        assert(layouts);
        const auto* modelL = layouts->getLayout("CreatureModelData");
        const auto* levelsL = layouts->getLayout("UnitBloodLevels");
        const auto* bloodL = layouts->getLayout("UnitBlood");
        if (!modelL || !levelsL || !bloodL || !modelL->fields.count("BloodID")) {
            // Only the TBC layout describes these tables (build 8606 columns).
            LOG_ERROR("Combat blood disabled: dbc_layouts.json lacks CreatureModelData.BloodID/"
                      "UnitBloodLevels/UnitBlood for this expansion");
            bloodTables_.emplace();
            return 0;
        }
        auto models = assetManager_->loadDBC("CreatureModelData.dbc");
        auto levels = assetManager_->loadDBC("UnitBloodLevels.dbc");
        auto blood = assetManager_->loadDBC("UnitBlood.dbc");
        assert(models && models->isLoaded() && levels && levels->isLoaded() && blood && blood->isLoaded());
        BloodTables tables;
        const uint32_t bloodField = (*modelL)["BloodID"];
        assert(bloodField < models->getFieldCount());
        for (uint32_t i = 0; i < models->getRecordCount(); ++i)
            tables.modelBlood[models->getUInt32(i, (*modelL)["ID"])] = models->getUInt32(i, bloodField);
        const uint32_t levelField = (*levelsL)["Violencelevel"] + kViolenceLevel;
        assert(levelField < levels->getFieldCount());
        for (uint32_t i = 0; i < levels->getRecordCount(); ++i)
            tables.levelBlood[levels->getUInt32(i, (*levelsL)["ID"])] = levels->getUInt32(i, levelField);
        const uint32_t front = (*bloodL)["CombatBloodSpurtFront"], rear = (*bloodL)["CombatBloodSpurtBack"];
        assert(front + 1 < blood->getFieldCount() && rear + 1 < blood->getFieldCount());
        for (uint32_t i = 0; i < blood->getRecordCount(); ++i)
            tables.spurts[blood->getUInt32(i, (*bloodL)["ID"])] = {
                blood->getUInt32(i, front), blood->getUInt32(i, front + 1),
                blood->getUInt32(i, rear), blood->getUInt32(i, rear + 1)};
        LOG_INFO("Combat blood: ", tables.modelBlood.size(), " models, ", tables.levelBlood.size(),
                 " blood levels, ", tables.spurts.size(), " UnitBlood rows, violence level ", kViolenceLevel);
        bloodTables_ = std::move(tables);
    }
    if (bloodTables_->modelBlood.empty()) return 0;
    const uint32_t modelId = creatureModelDataIdForDisplay(displayId);
    if (modelId == 0) {
        LOG_WARNING("Combat blood: display ", displayId, " has no CreatureDisplayInfo model");
        return 0;
    }
    const auto model = bloodTables_->modelBlood.find(modelId);
    assert(model != bloodTables_->modelBlood.end());
    // BloodID -1 (and 0) name no UnitBloodLevels row: the model does not bleed.
    const auto level = bloodTables_->levelBlood.find(model->second);
    if (level == bloodTables_->levelBlood.end() || level->second == 0) return 0;
    const auto spurt = bloodTables_->spurts.find(level->second);
    assert(spurt != bloodTables_->spurts.end());
    return spurt->second[(back ? 2 : 0) + (large ? 1 : 0)];
}

std::optional<glm::vec3> EntitySpawner::helperModelAttachment(uint32_t displayId, uint32_t attachmentId) {
    auto [entry, created] = helperAttachments_.try_emplace(displayId);
    if (created) {
        std::string path = getModelPathForDisplayId(displayId);
        if (!path.empty() && assetManager_) {
            const auto data = assetManager_->readFile(path);
            if (data.empty()) {
                LOG_ERROR("Helper model unreadable: ", path);
            } else {
                const pipeline::M2Model model = pipeline::M2Loader::load(data);
                for (const auto& attachment : model.attachments)
                    entry->second.emplace(attachment.id, attachment.position);
                LOG_INFO("Helper model ", path, " display ", displayId, ": ", model.attachments.size(), " attachments");
            }
        }
    }
    const auto found = entry->second.find(attachmentId);
    if (found == entry->second.end()) return std::nullopt;
    return found->second;
}

std::optional<uint32_t> EntitySpawner::creatureModelFlags(uint32_t displayId) const {
    const auto flags = modelIdToFlags_.find(creatureModelDataIdForDisplay(displayId));
    if (flags == modelIdToFlags_.end()) return std::nullopt;
    return flags->second;
}

uint32_t EntitySpawner::creatureModelDataIdForDisplay(uint32_t displayId) const {
    const auto display = displayDataMap_.find(displayId);
    return display != displayDataMap_.end() ? display->second.modelId : 0;
}

void EntitySpawner::syncLocalFootprintModels() {
    auto* cr = renderer_->getCharacterRenderer();
    auto entity = gameHandler_->getEntityManager().getEntity(gameHandler_->getPlayerGuid());
    const auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
    if (!cr || !unit) return;
    if (const uint32_t instance = renderer_->getCharacterInstanceId())
        cr->setInstanceCreatureModel(instance, unit->getDisplayId(), creatureModelDataIdForDisplay(unit->getDisplayId()));
    if (mountInstanceId_ != 0) {
        const uint32_t mountDisplay = unit->getField(game::fieldIndex(game::UF::UNIT_FIELD_MOUNTDISPLAYID));
        cr->setInstanceCreatureModel(mountInstanceId_, mountDisplay, creatureModelDataIdForDisplay(mountDisplay));
    }
}

// Spell state kits of every aura in the unit's aura fields, on the unit's
// model. Same rule for the local player, other players and creatures.
void EntitySpawner::syncUnitAuraVisuals(const game::Entity& entity, uint32_t instanceId) {
    auto* visuals = renderer_->getSpellVisualSystem();
    if (!visuals) return;
    std::vector<uint32_t> auraVisuals;
    std::vector<uint32_t> transformAuraVisuals;
    gameHandler_->loadSpellNameCache();
    const auto& spells = gameHandler_->spellNameCacheRef();
    bool observerConcealed = false;
    for (const auto& aura : gameHandler_->getPlayerAuras()) {
        const auto spell = spells.find(aura.spellId);
        if (spell != spells.end() && rendering::auraConcealsObserver(spell->second.effectAuraIds)) {
            observerConcealed = true;
            break;
        }
    }
    bool unitDead = deadCreatureGuids_.count(entity.getGuid()) != 0;
    if (!unitDead) {
        if (const auto* unit = dynamic_cast<const game::Unit*>(&entity)) {
            unitDead = rendering::isCorpseAuraSuppressed(
                false, unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags(),
                game::UNIT_DYNFLAG_DEAD, game::UNIT_DYNFLAG_LOOTABLE);
        }
    }
    auto addAura = [&](uint32_t spellId) {
        const auto spell = spells.find(spellId);
        if (spell != spells.end() && spell->second.spellVisualId) {
            if (unitDead && !rendering::auraVisualPersistsOnCorpse(spell->second.attrEx3))
                return;
            auraVisuals.push_back(spell->second.spellVisualId);
            if (rendering::auraIsTransformOrShapeshift(spell->second.effectAuraIds))
                transformAuraVisuals.push_back(spell->second.spellVisualId);
        }
    };
    if (game::isPreWotlk()) {
        const auto first = game::fieldIndex(game::UF::UNIT_FIELD_AURAS);
        const int slots = game::isActiveExpansion("tbc") ? 56 : 48;
        for (int slot = 0; slot < slots; ++slot) addAura(entity.getField(first + slot));
    } else if (const auto* auras = gameHandler_->getUnitAuras(entity.getGuid())) {
        for (const auto& aura : *auras) addAura(aura.spellId);
    }
    {
        std::vector<uint32_t> uniqueOrdered;
        uniqueOrdered.reserve(auraVisuals.size());
        for (uint32_t vis : auraVisuals) {
            if (std::find(uniqueOrdered.begin(), uniqueOrdered.end(), vis) == uniqueOrdered.end()) {
                uniqueOrdered.push_back(vis);
            }
        }
        auraVisuals = std::move(uniqueOrdered);
    }
    std::sort(transformAuraVisuals.begin(), transformAuraVisuals.end());
    transformAuraVisuals.erase(std::unique(transformAuraVisuals.begin(), transformAuraVisuals.end()),
                               transformAuraVisuals.end());
    (void)visuals->syncAuraVisuals(instanceId, auraVisuals, observerConcealed, unitDead);

    const uint64_t guid = entity.getGuid();
    const auto prevIt = unitTransformAuraVisuals_.find(guid);
    if (prevIt != unitTransformAuraVisuals_.end()) {
        const auto added = rendering::addedTransformAuraVisuals(prevIt->second, transformAuraVisuals);
        const auto ended = rendering::removedTransformAuraVisuals(prevIt->second, transformAuraVisuals);
        if (!added.empty() || !ended.empty()) {
            glm::vec3 pos(0.0f);
            auto* cr = renderer_->getCharacterRenderer();
            if (cr && cr->getInstancePosition(instanceId, pos)) {
                for (uint32_t visualId : added) {
                    if (visuals->hasRecentImpactVisual(instanceId, visualId)) continue;
                    LOG_INFO("Transform aura applied without SpellGo: guid=0x", std::hex, guid, std::dec,
                             " playing ImpactKit visual=", visualId, " instance=", instanceId);
                    visuals->playSpellVisual(visualId, pos, /*useImpactKit=*/true, instanceId);
                }
                for (uint32_t visualId : ended) {
                    LOG_INFO("Transform aura ended: guid=0x", std::hex, guid, std::dec,
                             " replaying ImpactKit visual=", visualId, " instance=", instanceId);
                    visuals->playSpellVisual(visualId, pos, /*useImpactKit=*/true, instanceId);
                }
            }
        }
        prevIt->second = std::move(transformAuraVisuals);
    } else {
        unitTransformAuraVisuals_.emplace(guid, std::move(transformAuraVisuals));
    }
}

void EntitySpawner::updateRemoteUnitState(uint64_t guid, uint32_t instanceId, bool moving, bool mounted) {
    auto entity = gameHandler_->getEntityManager().getEntity(guid);
    if (!entity) return;
    if (auto unit = std::dynamic_pointer_cast<game::Unit>(entity)) {
        auto* cr = renderer_->getCharacterRenderer();
        cr->setInstanceCreatureModel(instanceId, unit->getDisplayId(), creatureModelDataIdForDisplay(unit->getDisplayId()));
        if (const auto* mount = getRemotePlayerMount(guid))
            cr->setInstanceCreatureModel(mount->instanceId, mount->displayId, creatureModelDataIdForDisplay(mount->displayId));
    }
    const uint32_t drawn = drawnInstanceIdForGuid(guid);
    syncUnitAuraVisuals(*entity, drawn ? drawn : instanceId);
    const auto state = static_cast<uint8_t>(entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_1)));
    renderer_->getCharacterRenderer()->setStandState(instanceId, state);
    const auto [it, initial] = remoteStandStates_.try_emplace(guid, state);
    const uint8_t previous = it->second;
    const auto unit = std::static_pointer_cast<game::Unit>(entity);
    const bool corpseState = deadCreatureGuids_.contains(guid) ||
        game::isUnitCorpseState(unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags());
    const bool deadPose = corpseState ||
        state == game::UNIT_STAND_STATE_DEAD ||
        unit->getNpcEmoteState() == game::EMOTE_STATE_DEAD;
    {
        // ATTACKSTART/STOP and UNIT_FLAG_STUNNED change the idle; a standing
        // unit switches now, a swing in flight resumes the new idle when it
        // ends. Entering STUN immediately overrides swings/wounds/emotes
        // (except Knockdown 121, which chains into STUN on completion), and a
        // unit entering view already stunned immediately plays STUN.
        // Never override a dead/corpse/feign-death unit (e.g. Permanent Feign
        // Death 29266 sets UNIT_DYNFLAG_DEAD and UNIT_FLAG_STUNNED with health > 0).
        const uint32_t idle = remoteIdleAnimation(guid);
        const uint32_t auraStateAnim = remoteAuraStateAnimation(guid);
        const bool stunned = (unit->getUnitFlags() & game::UNIT_FLAG_STUNNED) != 0 && unit->getHealth() > 0;
        const auto [idleIt, firstIdle] = remoteIdleAnims_.try_emplace(guid, idle);
        const uint32_t previousIdle = idleIt->second;
        idleIt->second = idle;
        if (previous == state && !moving && !mounted && !deadPose) {
            auto* cr = renderer_->getCharacterRenderer();
            const uint32_t visualInst = drawn != 0 ? drawn : instanceId;
            uint32_t current = 0; float time = 0.0f, duration = 0.0f;
            const bool haveAnim = cr->getAnimationState(instanceId, current, time, duration);
            uint32_t drawnCurrent = current; float drawnTime = 0.0f, drawnDuration = 0.0f;
            const bool haveDrawnAnim = (visualInst == instanceId)
                ? haveAnim
                : cr->getAnimationState(visualInst, drawnCurrent, drawnTime, drawnDuration);
            const auto playIdlePose = [&](uint32_t animId) {
                const bool holdAuraOneShot =
                    auraStateAnim != rendering::SpellVisualSystem::kNoAnimation &&
                    animId == auraStateAnim &&
                    cr->isAnimationNonLooping(visualInst, animId);
                if (holdAuraOneShot) {
                    cr->playAnimation(instanceId, animId, /*loop=*/false, 0, /*holdFinalPose=*/true);
                } else {
                    cr->playAnimation(instanceId, animId, true);
                }
                if (visualInst != instanceId) {
                    if (auto morphIt = playerMorphs_.find(guid); morphIt != playerMorphs_.end() &&
                        morphIt->second.instanceId == visualInst) {
                        morphIt->second.animation = animId;
                    }
                    if (!holdAuraOneShot && animId != rendering::anim::DEAD && cr->isPlayingOneShot(visualInst)) {
                        cr->setOneShotReturn(visualInst, animId);
                    } else if (holdAuraOneShot) {
                        cr->playAnimation(visualInst, animId, /*loop=*/false, 0, /*holdFinalPose=*/true);
                    } else {
                        cr->playAnimation(visualInst, animId, true);
                    }
                }
            };
            if (idle == rendering::anim::STUN) {
                if (!haveAnim || (current != rendering::anim::STUN && current != rendering::anim::KNOCKDOWN)) {
                    cr->playAnimation(instanceId, rendering::anim::STUN, true);
                    LOG_DEBUG("Remote stun enter: guid=", guid, " prev=", previousIdle, " current=", current);
                } else if (haveAnim && current == rendering::anim::KNOCKDOWN) {
                    cr->setOneShotReturn(instanceId, rendering::anim::STUN);
                }
                if (visualInst != instanceId) {
                    if (!haveDrawnAnim ||
                        (drawnCurrent != rendering::anim::STUN && drawnCurrent != rendering::anim::KNOCKDOWN)) {
                        if (auto morphIt = playerMorphs_.find(guid); morphIt != playerMorphs_.end() &&
                            morphIt->second.instanceId == visualInst) {
                            morphIt->second.animation = rendering::anim::STUN;
                        }
                        cr->playAnimation(visualInst, rendering::anim::STUN, true);
                    } else if (haveDrawnAnim && drawnCurrent == rendering::anim::KNOCKDOWN) {
                        cr->setOneShotReturn(visualInst, rendering::anim::STUN);
                    }
                }
            } else if (!firstIdle && previousIdle != idle) {
                const bool stunnedAuraOverride =
                    stunned && auraStateAnim != rendering::SpellVisualSystem::kNoAnimation && idle == auraStateAnim;
                if (stunnedAuraOverride || (haveAnim && current == previousIdle)) {
                    playIdlePose(idle);
                } else {
                    cr->retargetOneShotReturn(instanceId, previousIdle, idle);
                    if (visualInst != instanceId) {
                        if (haveDrawnAnim && drawnCurrent == previousIdle && !cr->isPlayingOneShot(visualInst)) {
                            if (auto morphIt = playerMorphs_.find(guid); morphIt != playerMorphs_.end() &&
                                morphIt->second.instanceId == visualInst) {
                                morphIt->second.animation = idle;
                            }
                            cr->playAnimation(visualInst, idle, true);
                        } else {
                            cr->retargetOneShotReturn(visualInst, previousIdle, idle);
                        }
                    }
                }
                LOG_DEBUG("Remote idle: guid=", guid, " ", previousIdle, " -> ", idle, " current=", current);
            }
        }
    }
    // A newly visible standing unit keeps its spawn/emote animation. Nonzero
    // stand states must override that spawn pose immediately. When leaving a
    // stand state while already moving (e.g. Tortured Skeleton aggro), record
    // state=0 immediately because locomotion already stood the unit up; when
    // entering a non-dead stand state mid-spline, defer committing state until
    // movement ends so the transition is not lost. UNIT_STAND_STATE_DEAD (7)
    // is never blocked by residual spline movement.
    if (state == 0) {
        it->second = 0;
        if (initial || previous == 0 || moving || mounted || corpseState) return;
    } else {
        if (corpseState) {
            it->second = state;
            return;
        }
        if ((moving && !deadPose) || mounted) return;
        it->second = state;
        if (!initial && previous == state) return;
    }
    auto* cr = renderer_->getCharacterRenderer();
    const auto pose = rendering::standPose(state);
    const uint32_t transition = initial ? 0 : (state == 0 ? rendering::standPose(previous).leave : pose.enter);
    if (transition == rendering::anim::DEATH) {
        uint32_t current = 0; float time = 0.0f, duration = 0.0f;
        if (cr->getAnimationState(instanceId, current, time, duration) &&
            rendering::anim::isCorpsePose(current)) {
            return;
        }
    }
    const uint32_t idle = remoteIdleAnimation(guid);
    cr->playAnimation(instanceId, transition != 0 ? transition : idle, transition == 0, idle);
    LOG_DEBUG("Remote stand pose: guid=", guid, " state=", unsigned(state), " animation=", transition != 0 ? transition : idle);
}

void EntitySpawner::despawnPlayer(uint64_t guid) {
    // Cancel any queued spawn or deferred equipment work before checking
    // playerInstances_: if a player or corpse goes out of range during world
    // loading before processPlayerSpawnQueue() runs, leaving the entry queued
    // causes spawnOnlinePlayer() to run after the entity is gone (turning a
    // bones corpse into a stale naked player model under the same GUID).
    if (pendingPlayerSpawnGuids_.erase(guid) > 0) {
        pendingPlayerSpawns_.erase(
            std::remove_if(pendingPlayerSpawns_.begin(), pendingPlayerSpawns_.end(),
                           [guid](const PendingPlayerSpawn& s) { return s.guid == guid; }),
            pendingPlayerSpawns_.end());
    }
    pendingOnlinePlayerEquipment_.erase(guid);
    deferredEquipmentQueue_.erase(
        std::remove_if(deferredEquipmentQueue_.begin(), deferredEquipmentQueue_.end(),
                       [guid](const auto& entry) { return entry.first == guid; }),
        deferredEquipmentQueue_.end());
    deadCreatureGuids_.erase(guid);
    remoteCastHolds_.erase(guid);
    remoteWasAuraLocomotion_.erase(guid);
    remoteWasStealthed_.erase(guid);
    remoteStandStates_.erase(guid);
    unitTransformAuraVisuals_.erase(guid);
    remoteIdleAnims_.erase(guid);
    creatureActiveEmotes_.erase(guid);
    pendingRemotePlayerMounts_.erase(guid);
    if (!renderer_ || !renderer_->getCharacterRenderer()) return;
    removeRemotePlayerMount(guid);
    auto it = playerInstances_.find(guid);
    if (it == playerInstances_.end()) return;
    auto* charRenderer = renderer_->getCharacterRenderer();
    // Player composites get a fresh model id per spawn (unlike displayId-keyed
    // creature models, which stay cached), so free the model with the instance.
    const uint32_t compositeModelId = charRenderer->getInstanceModelId(it->second);
    charRenderer->removeInstance(it->second);
    if (compositeModelId != 0) charRenderer->unloadModelIfUnused(compositeModelId);
    playerInstances_.erase(it);
    onlinePlayerAppearance_.erase(guid);
    creatureRenderPosCache_.erase(guid);
    creatureSwimmingState_.erase(guid);
    creatureWalkingState_.erase(guid);
    creatureFlyingState_.erase(guid);
    clearRemoteMotionState(guid);
}

// ---------------------------------------------------------------------------
// Which hull a transport is drawn with
//
// Entry and displayId are different numbering spaces and this table used to mix
// them, which is how an elevator became a zeppelin. Every ship and zeppelin
// entry here shares one of five displayIds -- 3015, 3031, 7087, 7446, 7546 --
// and the numbers that were being compared against displayId were entries:
// 164871, 175080 and 176495 are the three vanilla zeppelins, and no displayId
// reaches six figures, so those three could never match.
//
// What did match was worse. 807 and 808 are the displayIds of Gnomeregan lifts
// (the "Vator" and the "Plunger"), 2454 belongs to the Searing Gorge scaffold
// cars and 1587 to a GameObject named, plainly, "Elevator" -- so every one of
// them was being drawn as an airship. Elevators are transports too, which is
// why the caller's guard lets them in.
//
// Values verified against gameobject_template.
std::string EntitySpawner::transportModelPath(uint32_t entry, uint32_t displayId) {
    struct TransportModel { uint32_t entry; uint32_t displayId; const char* path; };
    static constexpr const char* kShip     = "World\\wmo\\transports\\transport_ship\\transportship.wmo";
    static constexpr const char* kZeppelin = "World\\wmo\\transports\\transport_zeppelin\\transport_zeppelin.wmo";
    static constexpr const char* kHordeZep = "World\\wmo\\transports\\transport_horde_zeppelin\\Transport_Horde_Zeppelin.wmo";
    static constexpr const char* kIceship  = "World\\wmo\\transports\\icebreaker\\Transport_Icebreaker_ship.wmo";
    // NOLINTBEGIN(modernize-use-designated-initializers) - a table whose
    // columns are its field names, with the struct in view directly above.
    static constexpr TransportModel kTransportModels[] = {
        // Ships (display 3015)
        {  20808, 3015, kShip },      // The Maiden's Fancy
        { 176231, 3015, kShip },      // The Lady Mehley
        { 176310, 3015, kShip },      // The Bravery
        // Zeppelins (display 3031)
        { 164871, 3031, kZeppelin },  // The Thundercaller
        { 175080, 3031, kZeppelin },  // The Iron Eagle
        { 176495, 3031, kZeppelin },  // The Purple Princess
        { 186371, 3031, kZeppelin },
        { 190549, 3031, kZeppelin },  // The Zephyr
        // Horde zeppelins (display 7546)
        { 181689, 7546, kHordeZep },  // Cloudkisser
        { 186238, 7546, kHordeZep },  // The Mighty Wind
        { 201834, 7546, kHordeZep },
        // Icebreakers (display 7446)
        { 181688, 7446, kIceship },   // Northspear
        { 190536, 7446, kIceship },   // Stormwind's Pride
    };
    // NOLINTEND(modernize-use-designated-initializers)

    for (const TransportModel& t : kTransportModels) {
        if (entry == t.entry || displayId == t.displayId) return t.path;
    }
    // The Deeprun Tram car, which is an M2 rather than a WMO and is keyed on a
    // displayId that is genuinely a displayId: entries 176080-176086 all carry
    // 3831.
    if (displayId == 3831) {
        return "World\\Generic\\Gnome\\Passive Doodads\\Subway\\SubwayCar.m2";
    }
    return "";
}

void EntitySpawner::spawnOnlineGameObject(uint64_t guid, uint32_t entry, uint32_t displayId, float x, float y, float z, float orientation, float scale, const glm::quat& rotation) {
    if (!renderer_ || !assetManager_) return;

    if (!gameObjectLookupsBuilt_) {
        buildGameObjectDisplayLookups();
    }
    if (!gameObjectLookupsBuilt_) return;

    if (gameObjectHiddenByDifficulty(entry)) {
        despawnGameObject(guid);
        LOG_DEBUG("GO spawn skipped, other dungeon difficulty: guid=0x", std::hex, guid, std::dec,
                  " entry=", entry);
        return;
    }

    LOG_DEBUG("GO spawn attempt: guid=0x", std::hex, guid, std::dec,
             " displayId=", displayId, " entry=", entry,
             " pos=(", x, ", ", y, ", ", z, ")");

    auto goIt = gameObjectInstances_.find(guid);
    if (goIt != gameObjectInstances_.end()) {
        // A tracked instance ID is only meaningful while the renderer still holds
        // it. Renderer-wide clears (map change, device reset) drop instances
        // without going through despawnGameObject(), which used to leave this map
        // pointing at a dead handle - every later server CREATE for that GUID then
        // took the position-update path below and the object stayed invisible for
        // the rest of the session. Treat a dead handle as "not spawned".
        bool instanceAlive = false;
        if (renderer_) {
            if (goIt->second.isWmo) {
                auto* wr = renderer_->getWMORenderer();
                instanceAlive = wr && wr->hasInstance(goIt->second.instanceId);
            } else {
                auto* mr = renderer_->getM2Renderer();
                instanceAlive = mr && mr->hasInstance(goIt->second.instanceId);
            }
        }
        if (!instanceAlive) {
            LOG_WARNING("GO render instance vanished - respawning: guid=0x", std::hex, guid, std::dec,
                        " displayId=", displayId, " instanceId=", goIt->second.instanceId);
            gameObjectInstances_.erase(goIt);
            goIt = gameObjectInstances_.end();
        }
    }
    if (goIt != gameObjectInstances_.end()) {
        if (gameHandler_ && gameHandler_->isTransportGuid(guid)) {
            if (auto* transportManager = gameHandler_->getTransportManager()) {
                if (transportManager->getTransport(guid)) {
                    transportManager->rebindTransportInstance(
                        guid, goIt->second.instanceId, !goIt->second.isWmo, displayId);
                    transportManager->updateServerTransport(
                        guid, glm::vec3(x, y, z), orientation);
                } else {
                    gameHandler_->notifyTransportSpawned(guid, entry, displayId, x, y, z, orientation);
                }
            } else {
                gameHandler_->notifyTransportSpawned(guid, entry, displayId, x, y, z, orientation);
            }
            return;
        }

        // Already have a render instance - update its position/rotation (e.g. transport re-creation)
        auto& info = goIt->second;
        info.scale = scale;
        glm::vec3 renderPos = core::coords::canonicalToRender(glm::vec3(x, y, z));
        LOG_DEBUG("GameObject position update: displayId=", displayId, " guid=0x", std::hex, guid, std::dec,
                 " pos=(", x, ", ", y, ", ", z, ")");
        if (renderer_) {
            if (info.isWmo) {
                if (auto* wr = renderer_->getWMORenderer()) {
                    const glm::quat wmoRot = rotation * glm::angleAxis(-glm::half_pi<float>(), glm::vec3(0.0f, 0.0f, 1.0f));
                    const glm::mat4 transform = rendering::placementModelMatrix(renderPos, wmoRot, scale);
                    wr->setInstanceTransform(info.instanceId, transform);
                }
            } else {
                if (auto* mr = renderer_->getM2Renderer()) {
                    const glm::mat4 transform = rendering::placementModelMatrix(renderPos, rotation, scale);
                    mr->setInstanceTransform(info.instanceId, transform);
                }
            }
        }
        return;
    }

    std::string modelPath;

    if (gameHandler_ && gameHandler_->isTransportGuid(guid)) {
        modelPath = transportModelPath(entry, displayId);
        if (!modelPath.empty()) {
            LOG_INFO("Transport entry/display ", entry, "/", displayId, " → ", modelPath);
        }
    }

    // Fallback to normal displayId lookup if not a transport or no override matched
    if (modelPath.empty()) {
        modelPath = getGameObjectModelPathForDisplayId(displayId);
    }

    if (modelPath.empty()) {
        LOG_WARNING("No model path for gameobject displayId ", displayId, " (guid 0x", std::hex, guid, std::dec, ")");
        return;
    }

    if (gameHandler_) {
        if (const auto* info = gameHandler_->getCachedGameObjectInfo(entry)) {
            uint32_t goFlags = 0u;
            if (const auto ent = gameHandler_->getEntityManager().getEntity(guid)) {
                const uint16_t flagsIdx = game::fieldIndex(game::UF::GAMEOBJECT_FLAGS);
                if (flagsIdx != 0xFFFFu) goFlags = ent->getField(flagsIdx);
            }
            if (game::isHiddenDesignerMarkerGameObject(info->type, goFlags, modelPath)) {
                despawnGameObject(guid);
                LOG_DEBUG("GO designer marker hidden: guid=0x", std::hex, guid, std::dec,
                          " entry=", entry, " type=", info->type, " model=", modelPath);
                return;
            }
        }
    }

    // Log spawns to help debug duplicate objects (e.g., cathedral issue)
    LOG_DEBUG("GameObject spawn: displayId=", displayId, " guid=0x", std::hex, guid, std::dec,
             " model=", modelPath, " pos=(", x, ", ", y, ", ", z, ")");

    std::string lowerPath = modelPath;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    bool isWmo = lowerPath.size() >= 4 && lowerPath.substr(lowerPath.size() - 4) == ".wmo";

    glm::vec3 renderPos = core::coords::canonicalToRender(glm::vec3(x, y, z));
    // Full 3D server/render quaternion: for Z-only objects with server yaw s,
    // rotation = angleAxis(s, +Z) matches renderYawM2go = canonical + 90 deg = s,
    // while WMOs carry a -90 deg local Z offset (matching renderYawWmo = canonical).
    const glm::quat wmoRotation = rotation * glm::angleAxis(-glm::half_pi<float>(), glm::vec3(0.0f, 0.0f, 1.0f));

    bool loadedAsWmo = false;
    if (isWmo) {
        auto* wmoRenderer = renderer_->getWMORenderer();
        if (!wmoRenderer) return;

        uint32_t modelId = 0;
        auto itCache = gameObjectDisplayIdWmoCache_.find(displayId);
        if (itCache != gameObjectDisplayIdWmoCache_.end()) {
            modelId = itCache->second;
            // Only use cached entry if the model is still resident in the renderer_
            if (wmoRenderer->isModelLoaded(modelId)) {
                loadedAsWmo = true;
            } else {
                gameObjectDisplayIdWmoCache_.erase(itCache);
                modelId = 0;
            }
        }
        if (!loadedAsWmo && modelId == 0) {
            auto wmoData = assetManager_->readFile(modelPath);
            if (!wmoData.empty()) {
                pipeline::WMOModel wmoModel = pipeline::WMOLoader::load(wmoData);
                wmoModel.sourcePath = modelPath;
                LOG_DEBUG("Gameobject WMO root loaded: ", modelPath, " nGroups=", wmoModel.nGroups);
                int loadedGroups = 0;
                if (wmoModel.nGroups > 0) {
                    for (uint32_t gi = 0; gi < wmoModel.nGroups; gi++) {
                        bool loaded = false;
                        for (const std::string& groupPath :
                             pipeline::wmoGroupCandidates(modelPath, gi)) {
                            std::vector<uint8_t> groupData =
                                assetManager_->readFile(groupPath);
                            if (groupData.empty()) continue;
                            pipeline::WMOLoader::loadGroup(groupData, wmoModel, gi);
                            loadedGroups++;
                            loaded = true;
                            break;
                        }
                        if (!loaded) {
                            LOG_WARNING("  Failed to load WMO group ", gi, " for: ", modelPath);
                        }
                    }
                }

                if (loadedGroups > 0 || wmoModel.nGroups == 0) {
                    modelId = nextGameObjectWmoModelId_++;
                    if (wmoRenderer->loadModel(wmoModel, modelId)) {
                        gameObjectDisplayIdWmoCache_[displayId] = modelId;
                        loadedAsWmo = true;
                    } else {
                        LOG_WARNING("Failed to load gameobject WMO model: ", modelPath);
                    }
                } else {
                    LOG_WARNING("No WMO groups loaded for gameobject: ", modelPath,
                                " - falling back to M2");
                }
            } else {
                LOG_WARNING("Failed to read gameobject WMO: ", modelPath, " - falling back to M2");
            }
        }

        if (loadedAsWmo) {
            const glm::mat4 wmoModelMatrix = rendering::placementModelMatrix(renderPos, wmoRotation, scale);
            uint32_t instanceId = wmoRenderer->createInstanceWithMatrix(modelId, wmoModelMatrix);
            if (instanceId == 0) {
                LOG_WARNING("Failed to create gameobject WMO instance for guid 0x", std::hex, guid, std::dec);
                return;
            }

            gameObjectInstances_[guid] = {.modelId = modelId, .instanceId = instanceId, .displayId = displayId, .isWmo = true, .scale = scale};
            LOG_DEBUG("Spawned gameobject WMO: guid=0x", std::hex, guid, std::dec,
                     " displayId=", displayId, " at (", x, ", ", y, ", ", z, ")");

            // Spawn transport WMO doodads (chairs, furniture, etc.) as child M2 instances.
            // Match the async path: transport status comes from the server's
            // GAMEOBJECT_TYPE_TRANSPORT / MO_TRANSPORT classification, not the path name.
            const bool isTransport = gameHandler_ && gameHandler_->isTransportGuid(guid);

            auto* m2Renderer = renderer_->getM2Renderer();
            if (m2Renderer && isTransport) {
                const auto* doodadTemplates = wmoRenderer->getDoodadTemplates(modelId);
                if (doodadTemplates && !doodadTemplates->empty()) {
                    constexpr size_t kMaxTransportDoodads = 192;
                    const size_t doodadBudget = std::min(doodadTemplates->size(), kMaxTransportDoodads);
                    LOG_DEBUG("Queueing ", doodadBudget, "/", doodadTemplates->size(),
                             " transport doodads for WMO instance ", instanceId);
                    pendingTransportDoodadBatches_.push_back(PendingTransportDoodadBatch{
                        guid,
                        modelId,
                        instanceId,
                        0,
                        doodadBudget,
                        0,
                        x, y, z,
                        orientation
                    });
                } else {
                LOG_DEBUG("Transport WMO has no doodads or templates not available");
            }
            }

            // Transport GameObjects are not always named "transport" in their WMO path
            // (e.g. elevators/lifts). If the server marks it as a transport, always
            // notify so TransportManager can animate/carry passengers.
            bool isTG = gameHandler_ && gameHandler_->isTransportGuid(guid);
            LOG_DEBUG("WMO GO spawned: guid=0x", std::hex, guid, std::dec,
                       " entry=", entry, " displayId=", displayId,
                       " isTransport=", isTG,
                       " pos=(", x, ", ", y, ", ", z, ")");
            if (isTG) {
                gameHandler_->notifyTransportSpawned(guid, entry, displayId, x, y, z, orientation);
            }

            return;
        }

        // WMO failed - fall through to try as M2
        // Convert .wmo path to .m2 for fallback
        modelPath = modelPath.substr(0, modelPath.size() - 4) + ".m2";
    }

    {
        auto* m2Renderer = renderer_->getM2Renderer();
        if (!m2Renderer) return;

        // Skip displayIds that permanently failed to load (e.g. empty/unsupported M2s).
        // Without this guard the same empty model is re-parsed every frame, causing
        // sustained log spam and wasted CPU.
        if (gameObjectDisplayIdFailedCache_.count(displayId)) return;

        uint32_t modelId = 0;
        auto itCache = gameObjectDisplayIdModelCache_.find(displayId);
        if (itCache != gameObjectDisplayIdModelCache_.end()) {
            modelId = itCache->second;
            if (!m2Renderer->hasModel(modelId)) {
                LOG_WARNING("GO M2 cache hit but model gone: displayId=", displayId,
                            " modelId=", modelId, " path=", modelPath,
                            " - reloading");
                gameObjectDisplayIdModelCache_.erase(itCache);
                itCache = gameObjectDisplayIdModelCache_.end();
            }
        }
        if (itCache == gameObjectDisplayIdModelCache_.end()) {
            modelId = nextGameObjectModelId_++;

            auto m2Data = assetManager_->readFile(modelPath);
            if (m2Data.empty()) {
                LOG_WARNING("Failed to read gameobject M2: ", modelPath);
                gameObjectDisplayIdFailedCache_.insert(displayId);
                return;
            }

            pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
            // Collision classification needs the asset path. Embedded M2 names
            // are often generic and caused herb/grass gameobjects to be treated
            // as solid props.
            model.name = modelPath;

            std::string skinPath = pipeline::skinPathForM2(modelPath);
            auto skinData = assetManager_->readFile(skinPath);
            if (!skinData.empty() && model.version >= 264) {
                pipeline::M2Loader::loadSkin(skinData, model);
            } else if (skinData.empty() && model.version >= 264) {
                LOG_WARNING("GO skin file MISSING for WotLK M2 (no indices/batches): ", skinPath);
            }
            // Emitters alone are a whole model: Blaze 181832 (display 4452,
            // StratholmeFireSmokeEmberM.m2) is three emitters and no
            // vertices, and is Magtheridon's fire on the floor.
            if (!model.hasRenderableContent()) {
                LOG_WARNING("Gameobject M2 has nothing to draw: ", modelPath);
                gameObjectDisplayIdFailedCache_.insert(displayId);
                return;
            }

            LOG_DEBUG("GO model: ", modelPath, " v=", model.version,
                     " verts=", model.vertices.size(),
                     " idx=", model.indices.size(),
                     " batches=", model.batches.size(),
                     " bones=", model.bones.size(),
                     " skin=", (skinData.empty() ? "MISSING" : "ok"));

            if (!m2Renderer->loadModel(model, modelId)) {
                LOG_WARNING("Failed to load gameobject model: ", modelPath);
                gameObjectDisplayIdFailedCache_.insert(displayId);
                return;
            }

            // Keep game object models resident across the away-and-back cycle.
            // Leaving town drops every instance of them, and the 60s reaper then
            // evicted the model - the log showed PostBoxHuman.m2 (the mailbox)
            // going through exactly that reap/reload churn on every return trip.
            m2Renderer->setModelPinned(modelId, true);
            m2Renderer->markModelAsGameObject(modelId);
            gameObjectDisplayIdModelCache_[displayId] = modelId;
        }

        // Every server game object gets its own instance. Position dedup would
        // hand a second object of the same display at the same spot the first
        // one's instance, with the first one's scale: Impaling Spine 39837
        // summons Naj'entus Spine 185584 (size 6) and its trap 185601 (size 1,
        // same display 7362) on the impaled player; when the trap arrived
        // first only a size-1 spine at the feet was drawn, and despawning
        // either object removed both.
        const glm::mat4 m2ModelMatrix = rendering::placementModelMatrix(renderPos, rotation, scale);
        uint32_t instanceId = m2Renderer->createInstanceWithMatrix(modelId, m2ModelMatrix,
            renderPos, /*allowPositionDedup=*/false);
        if (instanceId == 0) {
            LOG_WARNING("Failed to create gameobject instance for guid 0x", std::hex, guid, std::dec);
            return;
        }

        // Server game objects are gameplay props, not scenery: exempt them from the
        // adaptive doodad render distance, which drops to ~200 units in a city and
        // was hiding mailboxes/chests well inside the range the server still
        // considers them visible.
        m2Renderer->setInstanceIsGameObject(instanceId, true);

        // Deeprun Tram cars: riding never used real mesh collision to begin with (Z is
        // fully code-locked to the transport's simulated position while boarded, not
        // derived from a floor query), so the solid SubwayCar.m2 body was only ever in
        // the way - reported live as getting physically stuck walking back across a car
        // after crossing it once. Skip collision so the model is purely visual/decorative
        // for movement purposes, matching how the boarding logic already treats it (a
        // proximity/footprint check, not a physical block).
        if (displayId == 3831u) {
            m2Renderer->setSkipCollision(instanceId, true);
        }

        // Transports are driven by the transport system rather than a looping idle.
        bool isTransportGO = gameHandler_ && gameHandler_->isTransportGuid(guid);
        if (!isTransportGO) {
            applyGameObjectAnimationPolicy(guid, entry, instanceId);
        }

        gameObjectInstances_[guid] = {.modelId = modelId, .instanceId = instanceId, .displayId = displayId, .isWmo = false, .scale = scale, .modelMatrix = m2ModelMatrix, .renderPos = renderPos};

        // Newly spawned dynamic M2 GameObjects (e.g. fishing bobber CREATE_OBJECT2)
        // fade in over kGameObjectFadeInSeconds (1.5 s) matching TBC 2.4.3.
        if (!isTransportGO && gameHandler_) {
            if (auto ent = gameHandler_->getEntityManager().getEntity(guid);
                ent && ent->getType() == game::ObjectType::GAMEOBJECT) {
                const auto& go = static_cast<const game::GameObject&>(*ent);
                if (rendering::gameObjectSpawnFadeDuration(go.isNewlySpawned()) > 0.0f) {
                    m2Renderer->setInstanceFade(instanceId, 0.0f);
                    fadingInGameObjects_.push_back({guid, instanceId, std::chrono::steady_clock::now(), 0.0f});
                }
            }
        }

        // ...and the pose the server described before this model existed.
        if (auto pending = gameObjectPendingState_.find(guid);
            pending != gameObjectPendingState_.end()) {
            applyGameObjectState(guid, pending->second);
        }
        if (auto pendingProg = gameObjectPendingAnimProgress_.find(guid);
            pendingProg != gameObjectPendingAnimProgress_.end()) {
            const uint8_t prog = pendingProg->second;
            gameObjectPendingAnimProgress_.erase(pendingProg);
            applyGameObjectAnimProgress(guid, prog);
        }
        if (auto pendingArt = gameObjectPendingArtKit_.find(guid);
            pendingArt != gameObjectPendingArtKit_.end()) {
            const uint32_t artKit = pendingArt->second;
            gameObjectPendingArtKit_.erase(pendingArt);
            applyGameObjectArtKit(guid, artKit);
        }

        // Notify transport system for M2 transports (e.g. Deeprun Tram cars)
        if (gameHandler_ && gameHandler_->isTransportGuid(guid)) {
            LOG_DEBUG("M2 transport spawned: guid=0x", std::hex, guid, std::dec,
                       " entry=", entry, " displayId=", displayId,
                       " instanceId=", instanceId);
            gameHandler_->notifyTransportSpawned(guid, entry, displayId, x, y, z, orientation);
        }
    }

    LOG_DEBUG("Spawned gameobject: guid=0x", std::hex, guid, std::dec,
             " displayId=", displayId, " at (", x, ", ", y, ", ", z, ")");
}

void EntitySpawner::applyCharacterAppearanceToCreatureInstance(
        uint32_t instanceId, uint32_t modelId,
        uint8_t raceId, uint8_t sexId,
        uint32_t appearanceBytes, uint8_t facialHair,
        uint32_t guildId,
        const std::array<uint32_t, 19>& displayInfoIds,
        const std::array<uint8_t, 19>& inventoryTypes) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return;
    auto* charRenderer = renderer_->getCharacterRenderer();
    const auto* modelData = charRenderer->getModelData(modelId);
    if (!modelData) return;

    charRenderer->setInstanceCreatureMaterialRules(instanceId, false);

    const uint8_t skinId      = static_cast<uint8_t>(appearanceBytes & 0xFFu);
    const uint8_t faceId      = static_cast<uint8_t>((appearanceBytes >> 8) & 0xFFu);
    const uint8_t hairStyleId = static_cast<uint8_t>((appearanceBytes >> 16) & 0xFFu);
    const uint8_t hairColorId = static_cast<uint8_t>((appearanceBytes >> 24) & 0xFFu);

    std::string bodySkinPath;
    std::string skinExtraPath;
    std::string hairTexturePath;
    std::vector<pipeline::SkinLayer> baseLayers;
    std::vector<pipeline::SkinLayer> underwearPaths;

    if (auto csDbc = assetManager_->loadDBC("CharSections.dbc"); csDbc && csDbc->isLoaded()) {
        const auto* csL = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
        const auto csF = pipeline::detectCharSectionsFields(csDbc.get(), csL);
        pipeline::CharacterAppearance who;
        who.raceId = raceId;
        who.sexId = sexId;
        who.skinId = skinId;
        who.faceId = faceId;
        who.hairStyleId = hairStyleId;
        who.hairColorId = hairColorId;
        who.facialHairId = facialHair;

        const auto sections = pipeline::resolveCharacterSections(
            csDbc.get(), csF, who,
            [](const std::string& path, void* ctx) {
                return static_cast<pipeline::AssetManager*>(ctx)->fileExists(path);
            },
            assetManager_);
        bodySkinPath = sections.bodySkin;
        skinExtraPath = sections.skinExtra;
        hairTexturePath = sections.hair;
        underwearPaths = sections.underwear;
        pipeline::appendFaceOverlayLayers(baseLayers, sections);
        for (const auto& uw : underwearPaths) baseLayers.push_back(uw);
    }

    // --- Geosets ---
    const uint16_t selectedHairScalp = selectHairScalpGeoset(hairGeosetMap_, raceId, sexId, hairStyleId);
    auto itFacial = facialHairGeosetMap_.find(appearanceKey(raceId, sexId, facialHair));
    std::unordered_set<uint16_t> geosets = bareGeosetsFor(
        selectedHairScalp,
        itFacial != facialHairGeosetMap_.end() ? &itFacial->second : nullptr,
        raceId);

    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    const auto* idiL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;

    auto findDisplayIdByInvType = [&](std::initializer_list<uint8_t> types) -> uint32_t {
        for (size_t s = 0; s < 19; ++s) {
            if (displayInfoIds[s] == 0) continue;
            for (uint8_t t : types) {
                if (inventoryTypes[s] == t) return displayInfoIds[s];
            }
        }
        return 0;
    };
    auto hasInvType = [&](std::initializer_list<uint8_t> types) -> bool {
        return findDisplayIdByInvType(types) != 0;
    };

    std::vector<std::pair<int, std::string>> regionLayers;
    if (displayInfoDbc && displayInfoDbc->isLoaded()) {
        auto getGeosetGroup = [&](uint32_t did, uint32_t fieldIdx) -> uint32_t {
            if (did == 0) return 0;
            const int32_t recIdx = displayInfoDbc->findRecordById(did);
            if (recIdx < 0) return 0;
            return displayInfoDbc->getUInt32(static_cast<uint32_t>(recIdx), fieldIdx);
        };

        std::unordered_set<uint16_t> modelGeosets;
        for (const auto& batch : modelData->batches) {
            modelGeosets.insert(batch.submeshId);
        }

        const uint32_t gg1 = idiL ? (*idiL)["GeosetGroup1"] : 7u;
        const uint32_t gg2 = gg1 + 1u;
        const uint32_t gg3 = idiL ? (*idiL)["GeosetGroup3"] : 9u;

        PlayerEquipmentGeosetInput equipInput;
        {
            uint32_t did = findDisplayIdByInvType({5, 20});
            if (did == 0) did = findDisplayIdByInvType({4});
            equipInput.chestGG1 = getGeosetGroup(did, gg1);
            equipInput.chestGG2 = getGeosetGroup(did, gg2);
            equipInput.chestGG3 = getGeosetGroup(did, gg3);
        }
        equipInput.wristsGG1 = getGeosetGroup(findDisplayIdByInvType({9}), gg1);
        {
            const uint32_t did = findDisplayIdByInvType({7});
            equipInput.legsGG1 = getGeosetGroup(did, gg1);
            equipInput.legsGG2 = getGeosetGroup(did, gg2);
            equipInput.legsGG3 = getGeosetGroup(did, gg3);
        }
        equipInput.bootsGG1  = getGeosetGroup(findDisplayIdByInvType({8}), gg1);
        equipInput.glovesGG1 = getGeosetGroup(findDisplayIdByInvType({10}), gg1);
        equipInput.beltGG1   = getGeosetGroup(findDisplayIdByInvType({6}), gg1);
        equipInput.hasCape   = hasInvType({16});
        equipInput.capeGG1   = getGeosetGroup(findDisplayIdByInvType({16}), gg1);
        equipInput.hasTabard = hasInvType({19});
        equipInput.tabardGG1 = getGeosetGroup(findDisplayIdByInvType({19}), gg1);

        applyPlayerEquipmentGeosets(geosets, modelGeosets, equipInput);
        core::hideGeosetGroups(geosets, core::helmHiddenGeosetGroups(
            *assetManager_, displayInfoIds[0], raceId, sexId));

        // --- Cape texture (type 2) ---
        if (equipInput.hasCape && displayInfoIds[14] != 0) {
            const int32_t capeRecIdx = displayInfoDbc->findRecordById(displayInfoIds[14]);
            if (capeRecIdx >= 0) {
                const uint32_t leftTexField = idiL ? (*idiL)["LeftModelTexture"] : 3u;
                const uint32_t rightTexField = leftTexField + 1u;
                const std::string leftName = displayInfoDbc->getString(static_cast<uint32_t>(capeRecIdx), leftTexField);
                const std::string rightName = displayInfoDbc->getString(static_cast<uint32_t>(capeRecIdx), rightTexField);
                std::vector<std::string> capeNames;
                auto addCapeName = [&](const std::string& n) {
                    if (!n.empty() && std::find(capeNames.begin(), capeNames.end(), n) == capeNames.end())
                        capeNames.push_back(n);
                };
                if (sexId == 1) { addCapeName(rightName); addCapeName(leftName); }
                else            { addCapeName(leftName);  addCapeName(rightName); }
                const rendering::VkTexture* whiteTex = charRenderer->loadTexture("");
                rendering::VkTexture* capeTexture = nullptr;
                for (const auto& capeName : capeNames) {
                    for (const auto& candidate : pipeline::capeTextureCandidates(capeName, sexId == 1)) {
                        rendering::VkTexture* tex = charRenderer->loadTexture(candidate);
                        if (tex && tex != whiteTex) { capeTexture = tex; break; }
                    }
                    if (capeTexture) break;
                }
                if (capeTexture) {
                    for (size_t ti = 0; ti < modelData->textures.size(); ++ti) {
                        if (modelData->textures[ti].type == 2) {
                            charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(ti), capeTexture);
                        }
                    }
                }
            }
        }

        // --- Equipment region layers ---
        uint32_t texRegionFields[8];
        pipeline::getItemDisplayInfoTextureFields(*displayInfoDbc, idiL, texRegionFields);
        const bool isFemale = (sexId == 1);
        pipeline::GuildTabardEmblem guildTabard;
        if (guildId != 0 && gameHandler_) {
            (void)gameHandler_->lookupGuildName(guildId);
            if (const auto* qd = gameHandler_->getGuildQueryData(guildId)) {
                guildTabard.emblemStyle = qd->emblemStyle;
                guildTabard.emblemColor = qd->emblemColor;
                guildTabard.borderStyle = qd->borderStyle;
                guildTabard.borderColor = qd->borderColor;
                guildTabard.backgroundColor = qd->backgroundColor;
            }
        }
        const bool legsHasSkirt = equipInput.legsGG3 > 0;
        const std::array<int, 19> slotOrder = legsHasSkirt
            ? std::array<int, 19>{0, 1, 2, 3, 7, 6, 4, 8, 9, 5, 10, 11, 12, 13, 14, 15, 16, 17, 18}
            : std::array<int, 19>{0, 1, 2, 3, 6, 7, 4, 8, 9, 5, 10, 11, 12, 13, 14, 15, 16, 17, 18};
        for (int s : slotOrder) {
            const uint32_t did = displayInfoIds[s];
            if (did == 0) continue;
            const int32_t recIdx = displayInfoDbc->findRecordById(did);
            if (recIdx < 0) continue;
            bool appendedCustomTabard = false;
            for (int region = 0; region < 8; ++region) {
                if (!pipeline::itemPaintsRegion(inventoryTypes[s], region)) continue;
                const std::string texName = displayInfoDbc->getString(
                    static_cast<uint32_t>(recIdx), texRegionFields[region]);
                if (texName.empty()) continue;
                if (s == 18 && guildTabard.isValid() && pipeline::isGuildTabardTextureName(texName)) {
                    if (!appendedCustomTabard) {
                        pipeline::appendGuildTabardRegionLayers(regionLayers, guildTabard);
                        appendedCustomTabard = true;
                    }
                    continue;
                }
                const std::string fullPath = pipeline::resolveItemRegionTexture(
                    *assetManager_, region, texName, isFemale);
                if (!fullPath.empty()) regionLayers.emplace_back(region, fullPath);
            }
        }
    } else {
        geosets.insert(kGeosetNoCape);
    }

    charRenderer->setActiveGeosets(instanceId, geosets);

    // --- Skin / Hair / SkinExtra texture overrides ---
    const rendering::VkTexture* whiteTex = charRenderer->loadTexture("");
    rendering::VkTexture* skinTex = nullptr;
    if (!bodySkinPath.empty()) {
        if (!regionLayers.empty()) {
            skinTex = charRenderer->compositeWithRegions(bodySkinPath, baseLayers, regionLayers);
        } else if (!baseLayers.empty()) {
            std::vector<pipeline::SkinLayer> layers{{bodySkinPath, pipeline::SkinRegion::FullAtlas}};
            for (const auto& bl : baseLayers) layers.push_back(bl);
            skinTex = charRenderer->compositeTextures(layers);
        } else {
            skinTex = charRenderer->loadTexture(bodySkinPath);
        }
    }
    rendering::VkTexture* hairTex = (!hairTexturePath.empty())
        ? charRenderer->loadTexture(hairTexturePath) : nullptr;
    rendering::VkTexture* skinExtraTex = nullptr;
    {
        pipeline::CharacterSectionTextures resolved;
        resolved.bodySkin = bodySkinPath;
        resolved.skinExtra = skinExtraPath;
        resolved.underwear = underwearPaths;
        const std::string extraPath = pipeline::resolveSkinExtraTexture(resolved);
        if (!extraPath.empty()) skinExtraTex = charRenderer->loadTexture(extraPath);
    }

    for (size_t ti = 0; ti < modelData->textures.size(); ++ti) {
        const uint32_t tt = modelData->textures[ti].type;
        if (tt == 1 && skinTex && skinTex != whiteTex) {
            charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(ti), skinTex);
        } else if (tt == 6 && hairTex && hairTex != whiteTex) {
            charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(ti), hairTex);
        } else if (tt == 8 && skinExtraTex && skinExtraTex != whiteTex) {
            charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(ti), skinExtraTex);
        }
    }

    // --- Helmet & Shoulder M2 attachments (leave weapon slots untouched) ---
    charRenderer->detachWeapon(instanceId, kAttachHelm);
    if (displayInfoIds[0] != 0) {
        const core::HelmVisual helm = core::resolveHelmVisual(*assetManager_, displayInfoIds[0], raceId, sexId);
        if (helm.valid()) {
            pipeline::M2Model helmModel;
            std::string helmPath;
            if (!helm.racialModelPath.empty()) {
                helmPath = helm.racialModelPath;
                if (!loadWeaponM2(helmPath, helmModel)) helmModel = {};
            }
            if (!helmModel.isValid()) {
                helmPath = helm.baseModelPath;
                loadWeaponM2(helmPath, helmModel);
            }
            if (helmModel.isValid()) {
                charRenderer->attachWeapon(instanceId, kAttachHelm, helmModel, nextWeaponModelId_++, helm.texturePath);
            }
        }
    }

    charRenderer->detachWeapon(instanceId, core::kAttachRightShoulder);
    charRenderer->detachWeapon(instanceId, core::kAttachLeftShoulder);
    if (displayInfoIds[2] != 0) {
        const core::ShoulderVisual shoulders = core::resolveShoulderVisual(*assetManager_, displayInfoIds[2], raceId, sexId);
        const auto attachSide = [&](const core::HelmVisual& side, uint32_t attachPoint) {
            if (!side.valid()) return;
            pipeline::M2Model model;
            std::string path;
            if (!side.racialModelPath.empty()) {
                path = side.racialModelPath;
                if (!loadWeaponM2(path, model)) model = {};
            }
            if (!model.isValid()) {
                path = side.baseModelPath;
                loadWeaponM2(path, model);
            }
            if (model.isValid()) {
                charRenderer->attachWeapon(instanceId, attachPoint, model, nextWeaponModelId_++, side.texturePath);
            }
        };
        attachSide(shoulders.left, core::kAttachLeftShoulder);
        attachSide(shoulders.right, core::kAttachRightShoulder);
    }
}

void EntitySpawner::applyCreatureMirrorImageOnInstance(uint32_t instanceId, uint32_t modelId,
                                                       const game::MirrorImageData& data) {
    if (!data.hasPlayerAppearance() ||
        !game::hasPlayerModel(static_cast<game::Race>(data.raceId))) {
        return;
    }
    std::array<uint32_t, 19> displayInfoIds{};
    std::array<uint8_t, 19> inventoryTypes{};
    game::mirrorImageEquipmentToPlayerSlots(data.equipDisplayIds, displayInfoIds, inventoryTypes);
    applyCharacterAppearanceToCreatureInstance(
        instanceId, modelId,
        data.raceId, data.gender,
        data.packedAppearanceBytes(), data.facialHair,
        data.guildId,
        displayInfoIds, inventoryTypes);
}

void EntitySpawner::applyCreatureMirrorImage(uint64_t guid, const game::MirrorImageData& data) {
    auto instIt = creatureInstances_.find(guid);
    auto modelIt = creatureModelIds_.find(guid);
    if (instIt == creatureInstances_.end() || modelIt == creatureModelIds_.end()) {
        // Creature not spawned yet; spawnOnlineCreature will apply cached data on spawn.
        return;
    }
    applyCreatureMirrorImageOnInstance(instIt->second, modelIt->second, data);
}

} // namespace core
} // namespace wowee
