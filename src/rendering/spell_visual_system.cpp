#include "rendering/spell_visual_system.hpp"
#include "rendering/animation/hit_reaction.hpp"
#include "rendering/corpse_aura_policy.hpp"
#include "rendering/aura_marker_visibility.hpp"
#include "rendering/unit_fade.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/renderer.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/animation/freeze_anim_policy.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/chain_effect.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/placement_transform.hpp"
#include "rendering/projected_texture.hpp"
#include "rendering/terrain_manager.hpp"
#include "rendering/wmo_renderer.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/m2_loader.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/audio_engine.hpp"
#include "audio/sound_entries.hpp"
#include "audio/spell_sound_manager.hpp"
#include "core/application.hpp"
#include "core/entity_spawner.hpp"
#include "core/helm_visual.hpp"
#include "game/game_handler.hpp"
#include "core/logger.hpp"
#include <algorithm>
#include <cmath>
#include <cassert>
#include <cstdlib>
#include <limits>
#include <cstring>
#include <random>
#include <glm/gtc/constants.hpp>

namespace wowee {
namespace rendering {

namespace {
// SpellVisualKit CharProc 9's CharParamZero, by index. The same names stand in
// this order in the 2.4.3 executable's string data, and the DBC agrees: kits
// with this procedure name the model of their index as their BaseEffect too -
// 0 Blizzard kit 9350 Blizzard_Impact_Base, 1 Rain of Fire 9352
// RainOfFire_Impact_Base, 2 Revelations 9261 CallLightning_Impact, 4 Death &
// Decay 9359 DeathAndDecay_Area_Base, 5 Volley 9356 ArcaneShot_Area, 6 Starfall
// 9364 StarShards_Impact_Base, 7 Rain of Chaos 9383 Fel_RainOfFire_Impact_Base,
// 8 Debris 9110 HellfireRaid_Dust_Impact_Base (Cave In 9373 drops these rocks
// in the original). No TBC kit uses 3.
constexpr const char* kAreaImpactModels[] = {
    "Spells\\Blizzard_Impact_Base.m2",
    "Spells\\RainOfFire_Impact_Base.m2",
    "Spells\\CallLightning_Impact.m2",
    "Spells\\FlamestrikeSmall_Impact_Base.m2",
    "Spells\\DeathAndDecay_Area_Base.m2",
    "Spells\\ArcaneShot_Area.m2",
    "Spells\\StarShards_Impact_Base.m2",
    "Spells\\Fel_RainOfFire_Impact_Base.m2",
    "Spells\\HellfireRaid_Dust_Impact_Base.m2",
};

// The size of a unit attachment's frame: the unit's model scale (object x
// display x model scale) times the authored scale of the attachment's bone.
float attachmentScale(const glm::mat4& attachment) {
    return std::cbrt(std::abs(glm::determinant(glm::mat3(attachment))));
}
}  // namespace

// SpellVisualEffectName.Scale: the size an effect row is drawn at. One model
// has several rows at different sizes - Shock_Missile is 1, 4 and 8 (Void
// Reaver's Arcane Orb, 34172 visual 8159, uses the 8), icebarrier_state 0.5,
// 1, 2 and 4.
float SpellVisualSystem::effectScale(uint32_t effectNameId) const {
    const auto found = effectScales_.find(effectNameId);
    return found != effectScales_.end() ? found->second : 1.0f;
}

void SpellVisualSystem::initialize(M2Renderer* m2Renderer, Renderer* renderer) {
    m2Renderer_ = m2Renderer;
    renderer_ = renderer;
}

void SpellVisualSystem::shutdown() {
    reset();
    m2Renderer_ = nullptr;
    renderer_ = nullptr;
    cachedAssetManager_ = nullptr;
}

// Load SpellVisual DBC chain: SpellVisualEffectName → SpellVisualKit → SpellVisual
// to build cast/impact M2 path lookup maps.
void SpellVisualSystem::loadSpellVisualDbc() {
    if (spellVisualDbcLoaded_) return;

    if (!cachedAssetManager_) {
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    }
    // Not an attempt. "Set early to prevent re-entry on failure" was the
    // intent, but there is no failure yet - only assets that have not
    // arrived. Latching here left spell visuals off for the session
    // whenever this was reached first.
    if (!cachedAssetManager_) return;
    spellVisualDbcLoaded_ = true;  // a real attempt follows; do not repeat it

    auto* layout = pipeline::getActiveDBCLayout();
    const pipeline::DBCFieldMap* svLayout  = layout ? layout->getLayout("SpellVisual")           : nullptr;
    const pipeline::DBCFieldMap* kitLayout = layout ? layout->getLayout("SpellVisualKit")        : nullptr;
    const pipeline::DBCFieldMap* fxLayout  = layout ? layout->getLayout("SpellVisualEffectName") : nullptr;

    uint32_t svCastKitField   = svLayout  ? (*svLayout)["CastKit"]       : 2;
    uint32_t svPrecastKitField = svLayout  ? (*svLayout)["PrecastKit"]    : 1;
    uint32_t svImpactKitField = svLayout  ? (*svLayout)["ImpactKit"]     : 3;
    uint32_t svHasMissileField = svLayout ? svLayout->tryField("HasMissile") : 0xFFFFFFFFu;
    uint32_t svMissileField   = svLayout  ? (*svLayout)["MissileModel"]  : 8;
    // Declared for TBC only: columns after ChannelKit were mapped from the
    // 2.4.3 data (MissileModel 7, InstantAreaKit 22 holds summon/portal kits).
    const uint32_t svInstantAreaKitField = svLayout ? svLayout->field("InstantAreaKit") : 0xFFFFFFFFu;
    const uint32_t svPersistentAreaKitField = svLayout ? svLayout->field("PersistentAreaKit") : 0xFFFFFFFFu;
    // TBC columns 13/14 (Burn 43217's visual 9727: kit 8255 on the caster,
    // 213 on each unit hit). Absent from other layouts.
    const uint32_t svCasterImpactKitField = svLayout ? svLayout->field("CasterImpactKit") : 0xFFFFFFFFu;
    const uint32_t svTargetImpactKitField = svLayout ? svLayout->field("TargetImpactKit") : 0xFFFFFFFFu;
    const uint32_t svImpactAreaKitField = svLayout ? svLayout->field("ImpactAreaKit") : 0xFFFFFFFFu;
    const uint32_t svMissileAttachmentField = svLayout ? svLayout->field("MissileAttachment") : 0xFFFFFFFFu;
    const uint32_t svMissileDestinationField =
        svLayout ? svLayout->field("MissileDestinationAttachment") : 0xFFFFFFFFu;
    uint32_t svMissilePathTypeField = svLayout ? svLayout->field("MissilePathType") : 0xFFFFFFFFu;
    uint32_t svMissileSoundField = svLayout ? svLayout->tryField("MissileSound") : 0xFFFFFFFFu;
    uint32_t svAnimEventSoundField = svLayout ? svLayout->tryField("AnimEventSoundID") : 0xFFFFFFFFu;
    uint32_t svMissileMotionField = svLayout ? svLayout->field("MissileMotion") : 0xFFFFFFFFu;
    uint32_t fxFilePathField  = fxLayout  ? (*fxLayout)["FilePath"]       : 2;
    const uint32_t fxScaleField = fxLayout ? fxLayout->field("Scale") : 0xFFFFFFFFu;
    if (fxScaleField == 0xFFFFFFFFu)
        LOG_WARNING("SpellVisual: SpellVisualEffectName layout lacks Scale; every effect drawn at 1");

    // Kit effect fields to probe, in priority order.
    // SpecialEffect0 > BaseEffect > LeftHand > RightHand > Chest > Head > Breath > LeftWeapon > RightWeapon
    struct KitField { const char* name; uint32_t fallback; };
    static constexpr KitField kitFieldDefs[] = {
        {.name = "SpecialEffect0",    .fallback = 11}, {.name = "BaseEffect",        .fallback = 5},
        {.name = "LeftHandEffect",    .fallback = 6},  {.name = "RightHandEffect",   .fallback = 7},
        {.name = "ChestEffect",       .fallback = 4},  {.name = "HeadEffect",        .fallback = 3},
        {.name = "BreathEffect",      .fallback = 8},  {.name = "SpecialEffect1",    .fallback = 12},
        {.name = "SpecialEffect2",    .fallback = 13}, {.name = "WorldEffect",       .fallback = 14},
        {.name = "LeftWeaponEffect",  .fallback = 9},  {.name = "RightWeaponEffect", .fallback = 10},
    };
    constexpr size_t numKitFields = sizeof(kitFieldDefs) / sizeof(kitFieldDefs[0]);
    uint32_t kitFields[numKitFields];
    for (size_t k = 0; k < numKitFields; ++k) {
        uint32_t f = kitLayout ? kitLayout->tryField(kitFieldDefs[k].name) : 0xFFFFFFFFu;
        kitFields[k] = (f != 0xFFFFFFFFu) ? f : kitFieldDefs[k].fallback;
    }
    uint32_t kitShakeField = kitLayout ? kitLayout->tryField("ShakeID") : 0xFFFFFFFFu;
    if (kitShakeField == 0xFFFFFFFFu) kitShakeField = 16;
    uint32_t kitFlagsField = kitLayout ? kitLayout->tryField("Flags") : 0xFFFFFFFFu;
    if (kitFlagsField == 0xFFFFFFFFu) kitFlagsField = 37;

    // Load SpellVisualEffectName.dbc - ID → M2 path
    auto fxDbc = cachedAssetManager_->loadDBC("SpellVisualEffectName.dbc");
    if (!fxDbc || !fxDbc->isLoaded() || fxDbc->getFieldCount() <= fxFilePathField) {
        LOG_DEBUG("SpellVisual: SpellVisualEffectName.dbc unavailable (fc=",
                  fxDbc ? fxDbc->getFieldCount() : 0, ")");
        return;
    }
    auto& effectPaths = effectPaths_;  // effectNameId → path
    for (uint32_t i = 0; i < fxDbc->getRecordCount(); ++i) {
        uint32_t id   = fxDbc->getUInt32(i, 0);
        std::string p = fxDbc->getString(i, fxFilePathField);
        if (id && !p.empty()) {
            // The DBC stores the extension the art was authored with; what
            // shipped is .m2.
            p = pipeline::modelPathToM2(p);
            effectPaths[id] = p;
            if (fxScaleField < fxDbc->getFieldCount()) {
                const float scale = fxDbc->getFloat(i, fxScaleField);
                assert(std::isfinite(scale) && scale > 0.0f);
                effectScales_[id] = scale;
            }
        }
    }

    // Load SpellVisualKit.dbc - every effect slot, with the attachment the
    // slot names.
    auto kitDbc = cachedAssetManager_->loadDBC("SpellVisualKit.dbc");
    // CharProc0-3 and their parameters (CharParamZero0-3..CharParamThree0-3).
    uint32_t procFields[4], procParamFields[4], procParamOneFields[4],
        procParamTwoFields[4], procParamThreeFields[4];
    for (int k = 0; k < 4; ++k) {
        procFields[k] = kitLayout ? kitLayout->field("CharProc" + std::to_string(k)) : 0xFFFFFFFFu;
        procParamFields[k] = kitLayout ? kitLayout->field("CharParamZero" + std::to_string(k)) : 0xFFFFFFFFu;
        procParamOneFields[k] = kitLayout ? kitLayout->field("CharParamOne" + std::to_string(k)) : 0xFFFFFFFFu;
        procParamTwoFields[k] = kitLayout ? kitLayout->tryField("CharParamTwo" + std::to_string(k)) : 0xFFFFFFFFu;
        procParamThreeFields[k] = kitLayout ? kitLayout->tryField("CharParamThree" + std::to_string(k)) : 0xFFFFFFFFu;
    }
    std::unordered_map<uint32_t, uint32_t> itemDisplayIds;
    bool itemDbcLoaded = false;
    auto resolveItemDisplayId = [&](uint32_t itemId) -> uint32_t {
        if (!itemDbcLoaded) {
            itemDbcLoaded = true;
            if (auto itemDbc = cachedAssetManager_->loadDBC("Item.dbc");
                itemDbc && itemDbc->isLoaded() && itemDbc->getFieldCount() >= 2) {
                for (uint32_t r = 0; r < itemDbc->getRecordCount(); ++r) {
                    const uint32_t id = itemDbc->getUInt32(r, 0);
                    const uint32_t disp = itemDbc->getUInt32(r, 1);
                    if (id && disp) itemDisplayIds[id] = disp;
                }
            }
        }
        const auto found = itemDisplayIds.find(itemId);
        return found != itemDisplayIds.end() ? found->second : 0u;
    };
    if (kitDbc && kitDbc->isLoaded()) {
        uint32_t fc = kitDbc->getFieldCount();
        for (uint32_t i = 0; i < kitDbc->getRecordCount(); ++i) {
            uint32_t kitId = kitDbc->getUInt32(i, 0);
            if (!kitId) continue;
            kitAnimations_[kitId] = kitDbc->getUInt32(i, 2);
            if (fc > 15) {
                if (const uint32_t soundId = kitDbc->getUInt32(i, 15); soundId != 0)
                    kitSounds_[kitId] = soundId;
            }
            if (fc > kitShakeField) {
                if (const uint32_t shakeId = kitDbc->getUInt32(i, kitShakeField); shakeId != 0)
                    kitShakes_[kitId] = shakeId;
            }
            if (fc > kitFlagsField) {
                if (const uint32_t flags = kitDbc->getUInt32(i, kitFlagsField); flags != 0)
                    kitFlags_[kitId] = flags;
            }
            // Attachment semantics come from the kit slot, not the filename.
            // HeadEffect uses the model's overhead anchor, not its animated
            // anatomical head. Mounted detection eyes and Dazed stars share
            // this slot and remain above the rider in the original client.
            // ChestEffect attaches to M2 attachment 34 (Chest); 5 is
            // ShoulderRight, which quillboar and most creatures lack, so
            // Sinister Strike's chest impact fell back to the unit's feet.
            // WorldEffect (314 TBC kits, e.g. kit 66 Entangling Roots'
            // EntanglingRoots_State) stands at the unit's position.
            // LeftHand/RightHand kit effects attach to the spell hand points
            // 21/22 (SpellLeftHand/SpellRightHand). Models with both sets put
            // 21 at the left hand (2) and 22 at the right (1); dragonwhelp.m2
            // has only 21/22, on the wings, so 2/1 found nothing and a
            // Chromatic Whelp's Lightning Bolt cast effect fell to the floor.
            // SpecialEffect0-2 attach to M2 Special1-3 (23-25): drake.m2 carries
            // 23 at its head, where native starts Ebonroc's Flame Breath (kit
            // 5851 SpecialEffect0, NefarianFlameBreath.m2); the unit position
            // put it at his feet.
            // BaseEffect attaches to M2 attachment 19 (Base). Its bone carries
            // an authored scale that the original applies to the effect:
            // GnomeMale 0.5, HumanMale 1, Infernal 1.8, Dragon 5.5. Ice
            // Block's cube (BaseEffect icebarrier_state) measured about 4 yd
            // times that scale times the unit's own scale on each of them.
            static constexpr uint32_t attachments[] = {
                23, 19, 21, 22, 34, kAttachHeadId, kAttachBreath, 24, 25, 0,
                kAttachLeftWeapon, kAttachRightWeapon,
            };
            for (size_t k = 0; k < numKitFields; ++k) {
                if (kitFields[k] >= fc) continue;
                const uint32_t effectId = kitDbc->getUInt32(i, kitFields[k]);
                if (const auto path = effectPaths.find(effectId); path != effectPaths.end())
                    kitEffects_[kitId].push_back({path->second, attachments[k], effectScale(effectId)});
            }
            for (int k = 0; k < 4; ++k) {
                if (procFields[k] >= fc || procParamFields[k] >= fc) continue;
                const uint32_t procedure = kitDbc->getUInt32(i, procFields[k]);
                const float param = kitDbc->getFloat(i, procParamFields[k]);
                if ((procedure == kCharProcChain || procedure == kCharProcCastChain) && param != 0.0f) {
                    assert(std::isfinite(param) && param > 0.0f && param < 65536.0f);
                    const float paramOne = procParamOneFields[k] < fc
                                               ? kitDbc->getFloat(i, procParamOneFields[k])
                                               : 0.0f;
                    const bool first = kitChainEffects_.emplace(
                        kitId, KitChainEffect{static_cast<uint32_t>(param), paramOne}).second;
                    assert(first && "one beam per kit");
                    (void)first;
                } else if (procedure == kCharProcColor) {
                    // 0xRRGGBB as a float: Ghost 0x8CB9FD, Frostbolt 0x3C3CFF.
                    assert(std::isfinite(param) && param >= 0.0f && param < 16777216.0f);
                    const auto rgb = static_cast<uint32_t>(param);
                    kitCharacterProcedures_[kitId].color = glm::vec3(
                        ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f);
                } else if (procedure == kCharProcLight) {
                    // Shadow Image Visual kit 7441: 0x000000 for 1e11 s; Chain
                    // Lightning impact kit 282: 0x6C6CFF for 0.5 s. Kits 7003 and
                    // 6957 give 0 s, which lights nothing.
                    assert(std::isfinite(param) && param >= 0.0f && param < 16777216.0f);
                    assert(procParamOneFields[k] < fc);
                    const float seconds = kitDbc->getFloat(i, procParamOneFields[k]);
                    assert(std::isfinite(seconds) && seconds >= 0.0f);
                    const auto rgb = static_cast<uint32_t>(param);
                    if (seconds > 0.0f)
                        kitLights_[kitId] = {.color = glm::vec3(((rgb >> 16) & 0xFF) / 255.0f,
                                                                ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f),
                                             .seconds = seconds};
                } else if (procedure == kCharProcFishingLine) {
                    kitFishingLineColor_[kitId] = parseFishingLineColor(param);
                } else if (procedure == kCharProcOpacity) {
                    assert(std::isfinite(param) && param >= 0.0f && param <= 1.0f);
                    kitCharacterProcedures_[kitId].opacity = param;
                } else if (charProcFreezesAnimation(procedure)) {
                    kitCharacterProcedures_[kitId].freezeAnimation = true;
                } else if (procedure == kCharProcAreaImpacts) {
                    if (procParamOneFields[k] >= fc) {
                        static bool said = false;
                        if (!said) LOG_WARNING("SpellVisual: SpellVisualKit layout lacks CharParamOne", k,
                                               "; area impacts (Blizzard shards, Cave In rocks) are not drawn");
                        said = true;
                        continue;
                    }
                    const float perSecond = kitDbc->getFloat(i, procParamOneFields[k]);
                    assert(param >= 0.0f && param < std::size(kAreaImpactModels) && param == std::floor(param));
                    assert(std::isfinite(perSecond) && perSecond > 0.0f);
                    kitAreaImpacts_[kitId] = {.path = kAreaImpactModels[static_cast<size_t>(param)],
                                              .perSecond = perSecond};
                } else if (procedure == kCharProcWeaponTrail) {
                    if (procParamOneFields[k] >= fc || procParamTwoFields[k] >= fc || procParamThreeFields[k] >= fc) {
                        static bool said = false;
                        if (!said) LOG_WARNING("SpellVisual: SpellVisualKit layout lacks CharParamOne/Two/Three", k,
                                               "; weapon swing trails (CharProc 8) are not drawn");
                        said = true;
                        continue;
                    }
                    const float p1 = kitDbc->getFloat(i, procParamOneFields[k]);
                    const float p2 = kitDbc->getFloat(i, procParamTwoFields[k]);
                    const float p3 = kitDbc->getFloat(i, procParamThreeFields[k]);
                    if (const auto spec = parseWeaponTrailCharProc(param, p1, p2, p3)) {
                        kitWeaponTrails_[kitId] = *spec;
                    }
                } else if (procedure == kCharProcOpacityFade) {
                    if (procParamOneFields[k] < fc && procParamTwoFields[k] < fc) {
                        const float p1 = kitDbc->getFloat(i, procParamOneFields[k]);
                        const float p2 = kitDbc->getFloat(i, procParamTwoFields[k]);
                        if (const auto spec = parseKitOpacityFadeCharProc(param, p1, p2)) {
                            kitOpacityFades_[kitId] = *spec;
                        }
                    }
                } else if (procedure == kCharProcEquipOverride) {
                    if (procParamOneFields[k] < fc) {
                        const float p1 = kitDbc->getFloat(i, procParamOneFields[k]);
                        if (const auto spec = parseKitEquipOverrideCharProc(param, p1);
                            spec && spec->slot == 0) {
                            if (const uint32_t dispId = resolveItemDisplayId(spec->itemId); dispId != 0) {
                                kitCharacterProcedures_[kitId].headItemDisplayId = dispId;
                            }
                        }
                    }
                }
            }
        }
    }

    auto missilePath = [&](uint32_t effId) -> std::string {
        if (!effId) return {};
        auto fxIt = effectPaths.find(effId);
        return (fxIt != effectPaths.end()) ? fxIt->second : std::string{};
    };

    // Load SpellVisual.dbc - visualId → cast/impact M2 paths via kit chain
    auto svDbc = cachedAssetManager_->loadDBC("SpellVisual.dbc");
    if (!svDbc || !svDbc->isLoaded()) {
        LOG_DEBUG("SpellVisual: SpellVisual.dbc unavailable");
        return;
    }
    uint32_t svFc = svDbc->getFieldCount();
    assert(svLayout && "SpellVisual layout required for channel kits");
    // TBC 2.4.3 SpellVisual.dbc (25 columns) stores HasMissile at col 6, MissilePathType
    // at col 8, MissileSound at col 10, AnimEventSoundID at col 11, and MissileMotion at
    // col 20; preserve fallback when runtime dbc_layouts.json has not been re-synced yet.
    if (svHasMissileField == 0xFFFFFFFFu && svFc == 25) svHasMissileField = 6;
    if (svMissilePathTypeField == 0xFFFFFFFFu && svFc == 25) svMissilePathTypeField = 8;
    if (svMissileSoundField == 0xFFFFFFFFu && svFc == 25) svMissileSoundField = 10;
    if (svAnimEventSoundField == 0xFFFFFFFFu && svFc == 25) svAnimEventSoundField = 11;
    if (svMissileMotionField == 0xFFFFFFFFu && svFc == 25) svMissileMotionField = 20;
    uint32_t loadedMissile = 0;
    for (uint32_t i = 0; i < svDbc->getRecordCount(); ++i) {
        uint32_t vid = svDbc->getUInt32(i, 0);
        if (!vid) continue;
        const uint32_t channelField = (*svLayout)["ChannelKit"];
        if (channelField < svFc) channelKits_[vid] = svDbc->getUInt32(i, channelField);
        assert(svPrecastKitField < svFc);
        precastKits_[vid] = svDbc->getUInt32(i, svPrecastKitField);
        if (svCastKitField < svFc) castKits_[vid] = svDbc->getUInt32(i, svCastKitField);
        if (svImpactKitField < svFc) impactKits_[vid] = svDbc->getUInt32(i, svImpactKitField);
        if (svInstantAreaKitField < svFc) instantAreaKits_[vid] = svDbc->getUInt32(i, svInstantAreaKitField);
        if (svImpactAreaKitField < svFc) impactAreaKits_[vid] = svDbc->getUInt32(i, svImpactAreaKitField);
        if (svCasterImpactKitField < svFc) casterImpactKits_[vid] = svDbc->getUInt32(i, svCasterImpactKitField);
        if (svTargetImpactKitField < svFc) targetImpactKits_[vid] = svDbc->getUInt32(i, svTargetImpactKitField);
        if (svPersistentAreaKitField < svFc)
            persistentAreaKits_[vid] = svDbc->getUInt32(i, svPersistentAreaKitField);
        const uint32_t stateField = (*svLayout)["StateKit"];
        assert(stateField < svFc);
        stateKits_[vid] = svDbc->getUInt32(i, stateField);

        if (svMissileSoundField < svFc) {
            const uint32_t ms = svDbc->getUInt32(i, svMissileSoundField);
            if (ms != 0 && ms != 0xFFFFFFFFu) missileSounds_[vid] = ms;
        }
        if (svAnimEventSoundField < svFc) {
            const uint32_t aes = svDbc->getUInt32(i, svAnimEventSoundField);
            if (aes != 0 && aes != 0xFFFFFFFFu) animEventSounds_[vid] = aes;
        }

        if (svMissileAttachmentField < svFc)
            launchAttachments_[vid] = static_cast<int32_t>(svDbc->getUInt32(i, svMissileAttachmentField));
        if (svMissileDestinationField < svFc)
            destAttachments_[vid] = static_cast<int32_t>(svDbc->getUInt32(i, svMissileDestinationField));

        // The missile flies from caster to target. It used to stand in for a
        // missing cast or impact kit instead, parked at one end, which is why a
        // Fireball - which has both kits - never showed its fireball at all.
        // Gate on SpellVisual.HasMissile (TBC col 6) when present so visuals with
        // HasMissile == 0 and a stale MissileModel (e.g. Volley SV 10384) do not
        // register a bogus projectile.
        const bool hasMissile = (svHasMissileField >= svFc) ||
                                (svDbc->getUInt32(i, svHasMissileField) != 0u);
        if (hasMissile && svMissileField < svFc) {
            std::string path = missilePath(svDbc->getUInt32(i, svMissileField));
            if (!path.empty()) {
                spellVisualMissilePath_[vid] = path;
                spellVisualMissileScale_[vid] = effectScale(svDbc->getUInt32(i, svMissileField));
                if (svMissilePathTypeField < svFc) {
                    const uint32_t pt = svDbc->getUInt32(i, svMissilePathTypeField);
                    if (pt != 0) spellVisualMissilePathType_[vid] = pt;
                }
                if (svMissileMotionField < svFc) {
                    const uint32_t mid = svDbc->getUInt32(i, svMissileMotionField);
                    if (mid != 0) spellVisualMissileMotion_[vid] = mid;
                }
                ++loadedMissile;
            }
            if (!path.empty() && svMissileAttachmentField < svFc && svMissileDestinationField < svFc) {
                missileAttachments_[vid] = {
                    .launch = static_cast<int32_t>(svDbc->getUInt32(i, svMissileAttachmentField)),
                    .destination = svDbc->getUInt32(i, svMissileDestinationField)};
            }
        }
    }
    LOG_INFO("SpellVisual: loaded ", kitEffects_.size(), " kits with effects, missile=", loadedMissile,
             " (of ", svDbc->getRecordCount(), " visual records)");
    if (auto smmDbc = cachedAssetManager_->loadDBC("SpellMissileMotion.dbc"); smmDbc && smmDbc->isLoaded()) {
        missileMotionTable_.loadFromDbc(*smmDbc);
    }
    loadChainEffects();
    loadCameraShakes();
}

void SpellVisualSystem::loadCameraShakes() {
    if (cachedAssetManager_) {
        cameraShakeTable_.load(*cachedAssetManager_);
    }
    LOG_INFO("SpellVisual: loaded ", cameraShakeTable_.spellEffectShakeCount(), " effect shakes, ",
             cameraShakeTable_.shakeCount(), " camera shakes, ", kitShakes_.size(), " kits shake");
}

void SpellVisualSystem::playKitShake(uint32_t kitId, const glm::vec3& worldPosition) {
    if (!renderer_) return;
    auto* camCtrl = renderer_->getCameraController();
    if (!camCtrl) return;
    const auto ksIt = kitShakes_.find(kitId);
    if (ksIt == kitShakes_.end() || ksIt->second == 0) return;

    const CameraShakeTable* table = renderer_->getCameraShakeTable();
    if (!table || !table->isLoaded()) {
        table = &cameraShakeTable_;
    }
    if (!table->isLoaded()) return;

    float atten = 1.0f;
    if (const auto* cam = renderer_->getCamera()) {
        const float dist = glm::length(cam->getPosition() - worldPosition);
        atten = cameraShakeDistanceAttenuation(dist);
    }
    if (atten <= 0.0f) return;

    const auto ids = table->findSpellEffectShakes(ksIt->second);
    for (const uint32_t csId : ids) {
        if (!csId) continue;
        if (const auto* entry = table->findShake(csId)) {
            camCtrl->triggerDbcShake(*entry, atten);
        }
    }
}

void SpellVisualSystem::loadChainEffects() {
    auto dbc = cachedAssetManager_->loadDBC("SpellChainEffects.dbc");
    if (!dbc || !dbc->isLoaded()) {
        LOG_WARNING("SpellVisual: SpellChainEffects.dbc unavailable; channel beams are not drawn");
        return;
    }
    if (dbc->getRecordSize() != 173) {
        LOG_WARNING("SpellVisual: SpellChainEffects.dbc records are ", dbc->getRecordSize(),
                    " bytes, not the TBC 2.4.3 173; channel beams are not drawn");
        return;
    }
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        const uint8_t* record = dbc->getRecord(i);
        ChainEffect effect;
        effect.avgSegLen = dbc->getFloat(i, 1);
        effect.width = dbc->getFloat(i, 2);
        effect.noiseScale = dbc->getFloat(i, 3);
        effect.texCoordScale = dbc->getFloat(i, 4);
        effect.segDurationMs = dbc->getUInt32(i, 5);
        effect.segDelayMs = dbc->getUInt32(i, 6);
        effect.flags = dbc->getUInt32(i, 8);
        effect.jointSmoothness = dbc->getFloat(i, 16);
        assert(effect.jointSmoothness >= 0.0f && effect.jointSmoothness <= 1.0f);
        effect.minDurBetweenJoints = dbc->getFloat(i, 17);
        effect.maxDurBetweenJoints = dbc->getFloat(i, 18);
        effect.pulseSpeed = dbc->getFloat(i, 36);
        effect.pulseOnLength = dbc->getFloat(i, 37);
        effect.pulseFadeLength = dbc->getFloat(i, 38);
        effect.joints = {.count = dbc->getUInt32(i, 9), .perMinor = dbc->getUInt32(i, 11),
                         .minorPerMajor = dbc->getUInt32(i, 12), .radius = dbc->getFloat(i, 10),
                         .minorScale = dbc->getFloat(i, 13), .majorScale = dbc->getFloat(i, 14)};
        effect.jointMoveSpeed = dbc->getFloat(i, 15);
        effect.flickerOn = {dbc->getFloat(i, 32), dbc->getFloat(i, 33)};
        effect.flickerOff = {dbc->getFloat(i, 34), dbc->getFloat(i, 35)};
        effect.arcHeight = dbc->getFloat(i, 26);
        effect.minArcAngle = dbc->getFloat(i, 27);
        effect.maxArcAngle = dbc->getFloat(i, 28);
        effect.minArcSpin = dbc->getFloat(i, 29);
        effect.maxArcSpin = dbc->getFloat(i, 30);
        effect.texture = dbc->getString(i, 7);
        effect.waveHeight = dbc->getFloat(i, 19);
        effect.waveFreq = dbc->getFloat(i, 20);
        effect.waveSpeed = dbc->getFloat(i, 21);
        effect.minWaveAngle = dbc->getFloat(i, 22);
        effect.maxWaveAngle = dbc->getFloat(i, 23);
        effect.minWaveSpin = dbc->getFloat(i, 24);
        effect.maxWaveSpin = dbc->getFloat(i, 25);
        effect.alpha = record[156] / 255.0f;
        effect.color = glm::vec3(record[157], record[158], record[159]) / 255.0f;
        effect.blendMode = record[160];
        // After BlendMode: Combo (string offset) at +161, RenderLayer +165,
        // TextureLength (float) +169. TextureLength (2.0 on 317 of 320 rows)
        // is not read: native draws one texture copy over the beam
        // (chainTexCoord).
        uint32_t combo = 0;
        std::memcpy(&combo, record + 161, sizeof(combo));
        if (combo) effect.strands = chainComboStrands(dbc->getStringViewByOffset(combo), dbc->getUInt32(i, 0));
        chainEffects_[dbc->getUInt32(i, 0)] = std::move(effect);
    }
    // Combo entries naming a row the file does not have (215 names 89) draw nothing.
    for (auto& [id, effect] : chainEffects_) {
        std::erase_if(effect.strands, [&, id = id](uint32_t strand) {
            const bool missing = !chainEffects_.count(strand);
            if (missing) LOG_DEBUG("SpellVisual: chain effect ", id, " combo names missing row ", strand);
            return missing;
        });
    }
    LOG_INFO("SpellVisual: loaded ", chainEffects_.size(), " chain effects, ", kitChainEffects_.size(),
             " kits draw one");
}

void SpellVisualSystem::playSpellVisualPrecast(uint32_t visualId, const glm::vec3& worldPosition,
                                                uint32_t castTimeMs, uint32_t attachInstanceId,
                                                uint32_t spellId) {
    LOG_INFO("SpellVisual: playSpellVisualPrecast visualId=", visualId,
             " pos=(", worldPosition.x, ",", worldPosition.y, ",", worldPosition.z,
             ") castTimeMs=", castTimeMs, " spellId=", spellId);
    if (visualId == 0) return;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) { LOG_WARNING("SpellVisual: no AssetManager"); return; }
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();

    // An absent stage has no effect; do not substitute a different stage.
    const auto kit = precastKits_.find(visualId);
    if (kit == precastKits_.end() || !kit->second) return;
    // A precast lasts the server cast time plus pushbacks and ends on
    // SMSG_SPELL_GO / SMSG_SPELL_FAILURE / cancel; a small grace window
    // prevents premature expiry from network jitter before SMSG_SPELL_GO.
    const float duration = precastDurationSeconds(castTimeMs);
    if (attachInstanceId != 0) cancelPrecastVisuals(attachInstanceId);
    if (attachInstanceId != 0) activePrecastSpellIds_[attachInstanceId] = spellId;
    if (const uint32_t snd = playKitSound(kit->second, worldPosition, attachInstanceId, /*stoppable=*/attachInstanceId != 0);
        snd != 0 && attachInstanceId != 0) {
        activePrecastSounds_[attachInstanceId] = snd;
    }
    startAnimEventLoop(attachInstanceId, visualId, worldPosition, /*fromChannel=*/false, spellId);
    if (!m2Renderer_) return;
    playKitShake(kit->second, worldPosition);
    spawnKitEffects(kit->second, worldPosition, attachInstanceId, duration, KitStage::Precast, spellId);
    startKitWeaponTrail(kit->second, attachInstanceId);
}

void SpellVisualSystem::delayPrecastVisuals(uint32_t attachInstanceId, uint32_t delayMs) {
    if (!attachInstanceId || delayMs == 0) return;
    const float delaySec = static_cast<float>(delayMs) / 1000.0f;
    for (auto& visual : activeSpellVisuals_) {
        if (visual.isPrecast && visual.attachInstanceId == attachInstanceId) {
            visual.duration = std::max(visual.duration + delaySec,
                                       visual.elapsed + delaySec + kPrecastGraceSec);
        }
    }
}

void SpellVisualSystem::extendPrecastVisualsToRemaining(uint32_t attachInstanceId, uint32_t remainingMs) {
    if (!attachInstanceId || remainingMs == 0) return;
    const float remainSec = static_cast<float>(remainingMs) / 1000.0f;
    for (auto& visual : activeSpellVisuals_) {
        if (visual.isPrecast && visual.attachInstanceId == attachInstanceId) {
            visual.duration = std::max(visual.duration, visual.elapsed + remainSec + kPrecastGraceSec);
        }
    }
}

uint32_t SpellVisualSystem::playSoundEntry(uint32_t soundId, const glm::vec3& worldPosition,
                                           uint32_t attachInstanceId, bool stoppable) {
    if (soundId == 0) return 0;
    if (!cachedAssetManager_ && core::Application::hasInstance())
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_ || !audio::AudioEngine::instance().isInitialized()) return 0;

    float sfxScale = 1.0f;
    bool listenerAtChar = true;
    if (auto* ac = renderer_ ? renderer_->getAudioCoordinator()
                             : (core::Application::hasInstance()
                                    ? core::Application::getInstance().getAudioCoordinator()
                                    : nullptr)) {
        sfxScale = ac->getSfxVolumeScale();
        listenerAtChar = ac->isListenerAtCharacter();
    }
    if (sfxScale <= 0.0f) return 0;

    bool isLocalPlayer = renderer_ && attachInstanceId != 0 &&
                         attachInstanceId == renderer_->getCharacterInstanceId();
    if (!isLocalPlayer && attachInstanceId != 0 && core::Application::hasInstance()) {
        auto& app = core::Application::getInstance();
        if (auto* gh = app.getGameHandler(); gh && gh->getPlayerGuid() != 0) {
            if (auto* spawner = app.getEntitySpawner()) {
                const uint32_t drawnSelf = spawner->drawnInstanceIdForGuid(gh->getPlayerGuid());
                isLocalPlayer = (drawnSelf != 0 && attachInstanceId == drawnSelf);
            }
        }
    }
    auto& table = audio::SoundEntryTable::instance();
    const auto* rec = table.findById(cachedAssetManager_, soundId);
    const bool isLooping = rec && ((rec->flags & 0x200u) != 0u);
    if (isLocalPlayer) {
        // TBC 2.4.3 (build 8606): non-looping local-player spell kits play 2D
        // scaled by 0.65f when Sound_ListenerAtCharacter=1, whereas looping
        // precast/channel/state kits (Flags & 0x200) play 3D at the character.
        if (listenerAtChar && !isLooping) {
            const float gain = sfxScale * 0.65f;
            if (stoppable) return table.play2DStoppable(cachedAssetManager_, soundId, gain);
            return table.play2D(cachedAssetManager_, soundId, gain) ? 1u : 0u;
        }
        const glm::vec3 charSoundPos = worldPosition + glm::vec3(0.0f, 0.0f, 2.0f);
        if (stoppable) return table.play3DStoppable(cachedAssetManager_, soundId, charSoundPos, sfxScale);
        return table.play3D(cachedAssetManager_, soundId, charSoundPos, sfxScale) ? 1u : 0u;
    }
    if (stoppable) return table.play3DStoppable(cachedAssetManager_, soundId, worldPosition, sfxScale);
    return table.play3D(cachedAssetManager_, soundId, worldPosition, sfxScale) ? 1u : 0u;
}

uint32_t SpellVisualSystem::playKitSound(uint32_t kitId, const glm::vec3& worldPosition,
                                         uint32_t attachInstanceId, bool stoppable) {
    const auto sndIt = kitSounds_.find(kitId);
    if (sndIt == kitSounds_.end() || sndIt->second == 0) return 0;
    const auto fxIt = kitEffects_.find(kitId);
    const bool hasVisualEffects = fxIt != kitEffects_.end() && !fxIt->second.empty();
    if (!audio::spellVisualKitAttachesSoundToUnit(hasVisualEffects)) {
        const glm::vec3 detachedPos =
            attachInstanceId != 0
                ? worldPosition + glm::vec3(0.0f, 0.0f, audio::SoundEntryTable::kListenerCharacterZOffset)
                : worldPosition;
        return playSoundEntry(sndIt->second, detachedPos, /*attachInstanceId=*/0, stoppable);
    }
    return playSoundEntry(sndIt->second, worldPosition, attachInstanceId, stoppable);
}

void SpellVisualSystem::stopPrecastSound(uint32_t attachInstanceId) {
    if (auto it = activePrecastSounds_.find(attachInstanceId); it != activePrecastSounds_.end()) {
        audio::AudioEngine::instance().stopSound(it->second);
        activePrecastSounds_.erase(it);
    }
    activePrecastSpellIds_.erase(attachInstanceId);
    stopAnimEventLoop(attachInstanceId, /*fromChannel=*/false);
}

void SpellVisualSystem::stopChannelSound(uint32_t attachInstanceId) {
    if (auto it = activeChannelSounds_.find(attachInstanceId); it != activeChannelSounds_.end()) {
        audio::AudioEngine::instance().stopSound(it->second);
        activeChannelSounds_.erase(it);
    }
    stopAnimEventLoop(attachInstanceId, /*fromChannel=*/true);
}

void SpellVisualSystem::stopAuraSound(uint32_t attachInstanceId, uint32_t visualId) {
    auto unitIt = activeAuraSounds_.find(attachInstanceId);
    if (unitIt == activeAuraSounds_.end()) return;
    if (auto sndIt = unitIt->second.find(visualId); sndIt != unitIt->second.end()) {
        audio::AudioEngine::instance().stopSound(sndIt->second);
        unitIt->second.erase(sndIt);
    }
    if (unitIt->second.empty()) activeAuraSounds_.erase(unitIt);
}

void SpellVisualSystem::stopAllAuraSounds(uint32_t attachInstanceId) {
    auto unitIt = activeAuraSounds_.find(attachInstanceId);
    if (unitIt == activeAuraSounds_.end()) return;
    for (const auto& [vis, snd] : unitIt->second) {
        audio::AudioEngine::instance().stopSound(snd);
    }
    activeAuraSounds_.erase(unitIt);
}

void SpellVisualSystem::startAnimEventLoop(uint32_t attachInstanceId, uint32_t visualId,
                                           const glm::vec3& worldPosition, bool fromChannel,
                                           uint32_t precastSpellId) {
    if (!attachInstanceId || !visualId) return;
    if (animEventSounds_.find(visualId) == animEventSounds_.end()) return;
    float period = 1.33f;
    if (auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr) {
        uint32_t curAnim = 0;
        float curTime = 0.0f, curDur = 0.0f;
        characters->getAnimationState(attachInstanceId, curAnim, curTime, curDur);
        if (curDur >= 250.0f && curDur <= 6000.0f) period = curDur / 1000.0f;
    }
    activeAnimEventLoops_[attachInstanceId] = {
        .visualId = visualId,
        .position = worldPosition,
        .periodSec = period,
        .timerSec = period * 0.5f,
        .fromChannel = fromChannel,
        .precastSpellId = precastSpellId,
    };
}

void SpellVisualSystem::stopAnimEventLoop(uint32_t attachInstanceId, bool fromChannel) {
    if (auto it = activeAnimEventLoops_.find(attachInstanceId);
        it != activeAnimEventLoops_.end() && it->second.fromChannel == fromChannel) {
        activeAnimEventLoops_.erase(it);
    }
}

// Every effect a kit names, each at the attachment its SpellVisualKit slot
// names: LeftHand 21, RightHand 22, Chest 34, Head 18 (overhead), Breath 17,
// Base 19, Special 23-25 (17, 21-22, and 23-25 oriented by their bone); World
// at the unit's position.
float SpellVisualSystem::spawnKitEffects(uint32_t kitId, const glm::vec3& worldPosition,
                                         uint32_t attachInstanceId, float duration, KitStage stage,
                                         uint32_t precastSpellId, bool deathPersistent) {
    if (!m2Renderer_) return 0.0f;
    const auto effects = kitEffects_.find(kitId);
    if (effects == kitEffects_.end()) return 0.0f;
    if (stage == KitStage::Cast && attachInstanceId != 0 && kitId != 0) {
        for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end(); ) {
            if (castKitReplacesActiveCast(it->attachInstanceId, it->kitId, it->isCast,
                                          attachInstanceId, kitId)) {
                retireEffect(*it);
                it = activeSpellVisuals_.erase(it);
            } else {
                ++it;
            }
        }
    }
    float longest = 0.0f;
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    uint32_t castAnim = kNoAnimation;
    const pipeline::M2Model::SpellReleaseEvent* releaseEv = nullptr;
    if (stage == KitStage::Cast && attachInstanceId != 0 && characters) {
        if (const auto animIt = kitAnimations_.find(kitId); animIt != kitAnimations_.end()) {
            castAnim = animIt->second;
        }
        if (castAnim != kNoAnimation) {
            const auto* casterModel = characters->getInstanceModelData(attachInstanceId);
            releaseEv = findSequenceSpellReleaseEvent(casterModel, castAnim);
        }
    }
    for (const auto& effect : effects->second) {
        const uint32_t modelId = loadSpellModel(effect.path);
        if (modelId == 0) continue;
        uint32_t attachment = attachInstanceId ? effect.attachment : 0;
        glm::mat4 attachMat(1.0f);
        // A LeftHand/RightHand effect on a model without SpellLeftHand/
        // SpellRightHand (21/22) is not shown: build 8606 draws Bloodlust's
        // hand glow (2825, BloodLust_State_Hand) on HumanMale but nothing on
        // Zombie, HUMSMerchant, HumanMaleNoble, Turtle, CryptFiend,
        // WarpStalker or Dryder, which lack 21/22 - not at their hands 1/2,
        // not at their feet (_experiments/20261118T114913Z.hand_effect_attachments).
        // BreathEffect (17) likewise: Soul Scream 41545's FlameBreath_Blue on
        // the Essence of Anger (WellofSoulsPain.m2, no 17) is not drawn by
        // build 8606; at the unit's feet it was a blue fire on the ground
        // (_experiments/20261118T124000Z.astromancer_glow scream-pairs.jpg).
        // Also skip when attachInstanceId == 0 (unit not yet spawned in renderer),
        // so hand/breath slots are never dumped unattached at the unit's feet.
        if (slotSkippedWhenAbsent(effect.attachment) &&
            (!attachInstanceId || !characters ||
             !characters->getAttachmentTransform(attachInstanceId, effect.attachment, attachMat))) {
            LOG_DEBUG("SpellVisual: kit=", kitId, " attachment ", effect.attachment, " absent on instance ",
                      attachInstanceId, "; not shown: ", effect.path);
            continue;
        }
        if (attachment != 0 &&
            (!characters || !characters->getAttachmentTransform(attachInstanceId, attachment, attachMat))) {
            if (attachment == kAttachHeadId && characters &&
                characters->getAttachmentTransform(attachInstanceId, kAttachHeadTopId, attachMat)) {
                attachment = kAttachHeadTopId;
            } else {
                LOG_WARNING("SpellVisual: kit=", kitId, " attachment ", attachment,
                            " unavailable on instance ", attachInstanceId, "; placed at unit position, model=",
                            effect.path);
                attachment = 0;
            }
        }
        if (stage == KitStage::Cast && attachInstanceId != 0) {
            const bool alreadyInState = std::any_of(
                activeSpellVisuals_.begin(), activeSpellVisuals_.end(),
                [&](const SpellVisualInstance& sv) {
                    return activeStateSuppressesDuplicateCast(
                        sv.attachInstanceId, sv.attachmentId, sv.modelId,
                        sv.auraVisualId != 0, sv.decaying,
                        attachInstanceId, attachment, modelId);
                });
            if (alreadyInState) {
                LOG_DEBUG("SpellVisual: kit=", kitId, " model=", effect.path,
                          " already active via StateKit on instance ", attachInstanceId, "; skipping duplicate CastKit");
                continue;
            }
        }
        const bool breath = slotFollowsBone(attachment);
        const float startDelaySec =
            (stage == KitStage::Cast && releaseEv && releaseEv->timeMs > 0 &&
             castSlotWaitsForSpellReleaseEvent(attachment, castAnim, kNoAnimation))
                ? (static_cast<float>(releaseEv->timeMs) / 1000.0f)
                : 0.0f;
        if (startDelaySec > 0.0f) {
            longest = std::max(longest, startDelaySec + (duration > 0.0f ? duration : 1.0f));
            activeSpellVisuals_.push_back({.instanceId = 0, .elapsed = 0.0f, .duration = duration,
                .isPrecast = false, .attachmentId = attachment, .attachInstanceId = attachInstanceId,
                .orientWithAttachment = breath, .effectScale = effect.scale, .isCast = true,
                .kitId = kitId, .deathPersistent = deathPersistent, .modelId = modelId,
                .startDelay = startDelaySec});
            LOG_INFO("SpellVisual: kit=", kitId, " slot attachment=", effect.attachment, " used=", attachment,
                     " deferred ", startDelaySec, "s to release event, model=", effect.path);
            continue;
        }
        const glm::vec3 spawn = attachment ? glm::vec3(attachMat[3]) : worldPosition;
        const uint32_t instanceId = breath
            ? m2Renderer_->createInstanceWithMatrix(modelId, glm::scale(attachMat, glm::vec3(effect.scale)), spawn,
                                                    /*allowPositionDedup=*/false)
            : m2Renderer_->createInstance(modelId, spawn, glm::vec3(0.0f), effect.scale,
                                          /*allowPositionDedup=*/false);
        if (instanceId == 0) {
            LOG_WARNING("SpellVisual: instance failed for kit=", kitId, " model=", effect.path);
            continue;
        }
        m2Renderer_->setInstanceIsSpellVisual(instanceId);
        if (const auto proc = kitCharacterProcedures_.find(kitId);
            proc != kitCharacterProcedures_.end() && proc->second.color &&
            kitCharProcTintsAttachedEffects(*proc->second.color)) {
            m2Renderer_->setInstanceTint(instanceId, *proc->second.color);
        }
        if (stage == KitStage::Precast) {
            m2Renderer_->startInstanceStateEffect(instanceId);
            if (attachInstanceId && characters) {
                m2Renderer_->setInstanceFade(
                    instanceId,
                    attachedSpellVisualFade(/*sustainedUnitVisual=*/true,
                                            characters->isInstanceRoomHidden(attachInstanceId),
                                            characters->getInstanceEffectiveOpacity(attachInstanceId)));
            }
        } else {
            m2Renderer_->startInstanceOneShotEffect(instanceId);
            if (attachInstanceId && characters) {
                m2Renderer_->setInstanceFade(
                    instanceId,
                    attachedSpellVisualFade(/*sustainedUnitVisual=*/false,
                                            characters->isInstanceRoomHidden(attachInstanceId),
                                            1.0f));
            }
        }
        // Without a stage length (cast time, aura, channel) the effect lives
        // one play of the sequence it shows. Authored lengths run from 0.33 s
        // to 31 s across TBC kit models (Moonfire_Impact_Base and
        // Flamestrike_Impact_Base 12 s); no cap or floor is in the data.
        float lifetime = duration;
        if (lifetime <= 0.0f) {
            const float animDurMs = m2Renderer_->getInstanceAnimDuration(instanceId);
            if (animDurMs <= 0.0f) {
                // Static props (BookSmall01, BreadSlice) have a zero-length
                // Stand; nothing says how long they stay.
                LOG_WARNING("SpellVisual: kit=", kitId, " model ", effect.path,
                            " has no animation length; not shown");
            }
            lifetime = animDurMs / 1000.0f;
        }
        const bool decayOnExpire =
            (stage != KitStage::Precast && duration <= 0.0f && m2Renderer_->hasAnimation(instanceId, 159));
        longest = std::max(longest, lifetime);
        activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = lifetime,
            .isPrecast = stage == KitStage::Precast, .attachmentId = attachment, .attachInstanceId = attachInstanceId,
            .orientWithAttachment = breath, .effectScale = effect.scale, .isCast = stage == KitStage::Cast,
            .precastSpellId = stage == KitStage::Precast ? precastSpellId : 0u,
            .decayOnExpire = decayOnExpire, .kitId = kitId, .deathPersistent = deathPersistent,
            .modelId = modelId});
        if (!breath && attachInstanceId)
            placeOnUnit(activeSpellVisuals_.back(), characters, spawn, attachment ? attachmentScale(attachMat) : 1.0f);
        LOG_INFO("SpellVisual: kit=", kitId, " slot attachment=", effect.attachment, " used=", attachment,
                 " instanceId=", instanceId, " duration=", lifetime, "s model=", effect.path);
    }
    return longest;
}

// One SpellVisualEffectName model at one attachment of a unit, oriented by
// the attachment and following it for the model's own animation length.
void SpellVisualSystem::playEffectAtAttachment(uint32_t effectNameId, uint32_t attachInstanceId,
                                               uint32_t attachment) {
    assert(effectNameId != 0 && attachInstanceId != 0 && attachment != 0);
    if (!m2Renderer_) return;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto path = effectPaths_.find(effectNameId);
    if (path == effectPaths_.end()) {
        LOG_ERROR("SpellVisualEffectName ", effectNameId, " not in SpellVisualEffectName.dbc");
        return;
    }
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    glm::mat4 attachMat(1.0f);
    if (!characters || !characters->getAttachmentTransform(attachInstanceId, attachment, attachMat)) {
        LOG_WARNING("SpellVisual: attachment ", attachment, " missing on instance ", attachInstanceId,
                    "; effect ", effectNameId, " not shown: ", path->second);
        return;
    }
    const uint32_t modelId = loadSpellModel(path->second);
    if (modelId == 0) return;
    const float scale = effectScale(effectNameId);
    const uint32_t instanceId = m2Renderer_->createInstanceWithMatrix(
        modelId, glm::scale(attachMat, glm::vec3(scale)), glm::vec3(attachMat[3]),
        /*allowPositionDedup=*/false);
    if (instanceId == 0) {
        LOG_WARNING("SpellVisual: instance failed for effect ", effectNameId, " model=", path->second);
        return;
    }
    m2Renderer_->setInstanceIsSpellVisual(instanceId);
    m2Renderer_->restartInstanceAnimation(instanceId);
    // One play of the model's sequence, as for kit effects.
    const float animDurMs = m2Renderer_->getInstanceAnimDuration(instanceId);
    if (animDurMs <= 0.0f)
        LOG_WARNING("SpellVisual: effect ", effectNameId, " model ", path->second, " has no animation length");
    const float lifetime = animDurMs / 1000.0f;
    activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = lifetime,
        .isPrecast = false, .attachmentId = attachment, .attachInstanceId = attachInstanceId,
        .orientWithAttachment = true, .effectScale = scale});
    LOG_DEBUG("SpellVisual: effect=", effectNameId, " attachment=", attachment, " instance=",
              attachInstanceId, " duration=", lifetime, "s model=", path->second);
}

void SpellVisualSystem::playResistImmuneEffect(const glm::vec3& impactPosition,
                                               const glm::vec3& incomingDirection) {
    if (!m2Renderer_) return;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();

    // SpellVisualEffectName.dbc row 3207: 'HARDCODED Resist Spell' -> spells\resist_immune_effect.mdx
    static constexpr uint32_t kEffectResistImmune = 3207;
    const auto path = effectPaths_.find(kEffectResistImmune);
    if (path == effectPaths_.end()) {
        LOG_DEBUG("SpellVisual: HARDCODED Resist Spell (3207) absent from SpellVisualEffectName.dbc");
        return;
    }
    const uint32_t modelId = loadSpellModel(path->second);
    if (modelId == 0) return;

    // resist_immune_effect.m2 authors its curved shockwave dome at X=[-1.45, -0.84],
    // so aligning +X along incomingDirection (caster -> victim) places the dome in
    // front of the victim facing the incoming missile (verified at 30 Hz on build 8606).
    glm::vec3 rotation(0.0f);
    const float len = glm::length(incomingDirection);
    if (len > 1e-4f) {
        const glm::vec3 dir = incomingDirection / len;
        rotation.z = std::atan2(dir.y, dir.x);
        rotation.y = -std::asin(std::clamp(dir.z, -1.0f, 1.0f));
    }
    const float scale = effectScale(kEffectResistImmune);
    const uint32_t instanceId = m2Renderer_->createInstanceWithMatrix(
        modelId, placementModelMatrix(impactPosition, rotation, scale), impactPosition,
        /*allowPositionDedup=*/false);
    if (instanceId == 0) {
        LOG_WARNING("SpellVisual: instance failed for resist/immune effect model=", path->second);
        return;
    }
    m2Renderer_->setInstanceIsSpellVisual(instanceId);
    m2Renderer_->restartInstanceAnimation(instanceId);
    const float animDurMs = m2Renderer_->getInstanceAnimDuration(instanceId);
    const float lifetime = animDurMs > 0.0f ? (animDurMs / 1000.0f) : 0.5f;
    activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = lifetime,
        .isPrecast = false, .attachmentId = 0, .attachInstanceId = 0, .effectScale = scale});
    LOG_DEBUG("SpellVisual: resist/immune effect instance=", instanceId, " duration=", lifetime, "s");
}

// The cast, impact and missile models load the same way: a model ID per path,
// a negative cache for paths that failed, and the skin beside a WotLK model.
uint32_t SpellVisualSystem::loadSpellModel(const std::string& modelPath) {
    // Get or assign a model ID for this path
    auto midIt = spellVisualModelIds_.find(modelPath);
    uint32_t modelId = 0;
    if (midIt != spellVisualModelIds_.end()) {
        modelId = midIt->second;
    } else {
        if (nextSpellVisualModelId_ >= 999800) {
            LOG_WARNING("SpellVisual: model ID pool exhausted");
            return 0;
        }
        modelId = nextSpellVisualModelId_++;
        spellVisualModelIds_[modelPath] = modelId;
    }

    // Skip models that have previously failed to load (avoid repeated I/O)
    if (spellVisualFailedModels_.count(modelId)) {
        LOG_WARNING("SpellVisual: model in failed-cache, skipping: ", modelPath);
        return 0;
    }

    // Load the M2 model if not already loaded
    if (!m2Renderer_->hasModel(modelId)) {
        auto m2Data = cachedAssetManager_->readFile(modelPath);
        if (m2Data.empty()) {
            LOG_WARNING("SpellVisual: could not read model: ", modelPath);
            spellVisualFailedModels_.insert(modelId);
            return 0;
        }
        LOG_INFO("SpellVisual: M2 data read OK, size=", m2Data.size(), " bytes");
        pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
        if (model.name.empty()) model.name = modelPath;
        LOG_INFO("SpellVisual: M2 parsed: verts=", model.vertices.size(),
                 " bones=", model.bones.size(), " particles=", model.particleEmitters.size(),
                 " ribbons=", model.ribbonEmitters.size());
        // Load skin file for WotLK-format M2s before testing renderable content
        if (model.version >= 264) {
            std::string skinPath = pipeline::skinPathForM2(modelPath);
            auto skinData = cachedAssetManager_->readFile(skinPath);
            if (!skinData.empty()) pipeline::M2Loader::loadSkin(skinData, model);
        }
        if (!model.hasRenderableContent()) {
            LOG_WARNING("SpellVisual: empty model: ", modelPath);
            spellVisualFailedModels_.insert(modelId);
            return 0;
        }
        if (!m2Renderer_->loadModel(model, modelId)) {
            LOG_WARNING("SpellVisual: failed to load model to GPU: ", modelPath);
            spellVisualFailedModels_.insert(modelId);
            return 0;
        }
        m2Renderer_->markModelAsSpellEffect(modelId);
        LOG_INFO("SpellVisual: loaded model id=", modelId, " path=", modelPath);
    }
    return modelId;
}

void SpellVisualSystem::playSpellVisual(uint32_t visualId, const glm::vec3& worldPosition,
                                         bool useImpactKit, uint32_t attachInstanceId,
                                         bool deathPersistent) {
    LOG_INFO("SpellVisual: playSpellVisual visualId=", visualId, " impact=", useImpactKit,
             " pos=(", worldPosition.x, ",", worldPosition.y, ",", worldPosition.z, ")");
    if (visualId == 0) return;

    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;

    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();

    // Cast and impact stages are independent, including deliberately empty kits.
    if (useImpactKit) {
        if (attachInstanceId != 0)
            recentUnitImpacts_[attachInstanceId][visualId] = beamClock_;
        // A spell landing on a unit plays its ImpactKit and its TargetImpactKit
        // there. Burn 43217 (Zul'jin's Column of Fire) has only the latter:
        // kit 213, Fire ImpactDD Low Chest on each player it burns.
        // An impact kit's animation plays on the unit it lands on, as a kit
        // sent by SMSG_PLAY_SPELL_IMPACT does: General Drakkisath's Knockdown
        // (16790) and Backhand (6253) impact kit 348 throws the target down
        // with Knockdown (121).
        for (const auto* kits : {&impactKits_, &targetImpactKits_}) {
            const auto kit = kits->find(visualId);
            if (kit != kits->end() && kit->second)
                playSpellVisualKit(kit->second, worldPosition, attachInstanceId, deathPersistent);
        }
        return;
    }
    if (attachInstanceId != 0) stopPrecastSound(attachInstanceId);
    const auto preIt = precastKits_.find(visualId);
    if (preIt == precastKits_.end() || preIt->second == 0) {
        playAnimEventSound(visualId, worldPosition, attachInstanceId);
    }
    const auto kit = castKits_.find(visualId);
    if (kit == castKits_.end() || !kit->second) return;
    playKitSound(kit->second, worldPosition, attachInstanceId, /*stoppable=*/false);
    if (!m2Renderer_) return;
    playKitShake(kit->second, worldPosition);
    startKitOpacityFade(kit->second, attachInstanceId);
    spawnKitEffects(kit->second, worldPosition, attachInstanceId, -1.0f, KitStage::Cast, 0u, deathPersistent);
    if (const auto chanRem = activeChannelRemainingForVisual(attachInstanceId, visualId)) {
        startKitWeaponTrail(kit->second, attachInstanceId, /*fromChannel=*/true, *chanRem);
    } else {
        startKitWeaponTrail(kit->second, attachInstanceId);
    }
}

uint32_t SpellVisualSystem::kitAnimation(const std::unordered_map<uint32_t, uint32_t>& kits,
                                         uint32_t visualId) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto kit = kits.find(visualId);
    if (kit == kits.end() || !kit->second) return kNoAnimation;
    const auto animation = kitAnimations_.find(kit->second);
    return animation == kitAnimations_.end() ? kNoAnimation : animation->second;
}

uint32_t SpellVisualSystem::precastAnimation(uint32_t visualId) { return kitAnimation(precastKits_, visualId); }
uint32_t SpellVisualSystem::castAnimation(uint32_t visualId) { return kitAnimation(castKits_, visualId); }
uint32_t SpellVisualSystem::channelAnimation(uint32_t visualId) { return kitAnimation(channelKits_, visualId); }

bool SpellVisualSystem::hasPrecastSound(uint32_t visualId) {
    if (visualId == 0) return false;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    if (animEventSounds_.count(visualId) != 0) return true;
    const auto it = precastKits_.find(visualId);
    return it != precastKits_.end() && it->second != 0 && kitSounds_.count(it->second) != 0;
}

bool SpellVisualSystem::hasCastSound(uint32_t visualId) {
    if (visualId == 0) return false;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    if (animEventSounds_.count(visualId) != 0) return true;
    auto check = [&](const std::unordered_map<uint32_t, uint32_t>& kits) {
        const auto it = kits.find(visualId);
        return it != kits.end() && it->second != 0 && kitSounds_.count(it->second) != 0;
    };
    return check(castKits_) || check(casterImpactKits_) || check(instantAreaKits_) || check(channelKits_);
}

bool SpellVisualSystem::hasImpactSound(uint32_t visualId) {
    if (visualId == 0) return false;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    auto check = [&](const std::unordered_map<uint32_t, uint32_t>& kits) {
        const auto it = kits.find(visualId);
        return it != kits.end() && it->second != 0 && kitSounds_.count(it->second) != 0;
    };
    return check(impactKits_) || check(targetImpactKits_) || check(impactAreaKits_);
}

uint32_t SpellVisualSystem::missileSoundId(uint32_t visualId) {
    if (visualId == 0) return 0;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto it = missileSounds_.find(visualId);
    return it != missileSounds_.end() ? it->second : 0u;
}

uint32_t SpellVisualSystem::animEventSoundId(uint32_t visualId) {
    if (visualId == 0) return 0;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto it = animEventSounds_.find(visualId);
    return it != animEventSounds_.end() ? it->second : 0u;
}

uint32_t SpellVisualSystem::playMissileSound(uint32_t visualId, const glm::vec3& worldPosition) {
    const uint32_t sndId = missileSoundId(visualId);
    if (sndId == 0) return 0;
    if (!cachedAssetManager_ && core::Application::hasInstance())
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_ || !audio::AudioEngine::instance().isInitialized()) return 0;

    float sfxScale = 1.0f;
    if (auto* ac = renderer_ ? renderer_->getAudioCoordinator()
                             : (core::Application::hasInstance()
                                    ? core::Application::getInstance().getAudioCoordinator()
                                    : nullptr)) {
        sfxScale = ac->getSfxVolumeScale();
    }
    if (sfxScale <= 0.0f) return 0;
    return audio::SoundEntryTable::instance().play3DStoppable(
        cachedAssetManager_, sndId, worldPosition, sfxScale);
}

bool SpellVisualSystem::playAnimEventSound(uint32_t visualId, const glm::vec3& worldPosition,
                                           uint32_t attachInstanceId) {
    const uint32_t sndId = animEventSoundId(visualId);
    if (sndId == 0) return false;
    return playSoundEntry(sndId, worldPosition, attachInstanceId, /*stoppable=*/false) != 0;
}

bool SpellVisualSystem::hasTargetImpactKit(uint32_t visualId) {
    if (visualId == 0) return false;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    auto check = [&](const std::unordered_map<uint32_t, uint32_t>& kits) {
        const auto it = kits.find(visualId);
        return it != kits.end() && it->second != 0;
    };
    return check(impactKits_) || check(targetImpactKits_);
}

std::optional<float> SpellVisualSystem::activeChannelRemainingForVisual(
    uint32_t attachInstanceId, uint32_t visualId) const {
    if (!attachInstanceId || !visualId) return std::nullopt;
    const auto it = activeChannelTiming_.find(attachInstanceId);
    if (it != activeChannelTiming_.end() && it->second.visualId == visualId) {
        return it->second.remaining;
    }
    return std::nullopt;
}

void SpellVisualSystem::startChannelVisual(uint32_t visualId, const glm::vec3& position,
                                          uint32_t durationMs, uint32_t attachInstanceId) {
    if (!attachInstanceId) return;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const float remaining = channelDurationSeconds(durationMs);
    const auto kit = channelKits_.find(visualId);
    if (kit == channelKits_.end() || !kit->second) {
        stopChannelVisualImmediate(attachInstanceId);
        activeChannelTiming_[attachInstanceId] = {visualId, remaining};
        for (auto& trail : activeWeaponTrails_) {
            if (trail.ownerInstanceId == attachInstanceId) {
                trail.fromChannel = true;
                trail.spec.durationSec =
                    resolveChannelWeaponTrailDuration(trail.spec.durationSec, remaining);
            }
        }
        return;
    }
    if (const auto existing = unitChannelVisuals_.find(attachInstanceId);
        existing != unitChannelVisuals_.end() && existing->second.visualId == visualId) {
        const bool expectsEffects = m2Renderer_ && kitEffects_.find(kit->second) != kitEffects_.end();
        bool refreshedAnyEffect = false;
        for (auto& sv : activeSpellVisuals_) {
            if (sv.isChannel && sv.attachInstanceId == attachInstanceId && !sv.decaying) {
                sv.duration = sv.elapsed + remaining;
                refreshedAnyEffect = true;
            }
        }
        if (!expectsEffects || refreshedAnyEffect) {
            existing->second.remaining = remaining;
            activeChannelTiming_[attachInstanceId] = {visualId, remaining};
            for (auto& trail : activeWeaponTrails_) {
                if (trail.ownerInstanceId == attachInstanceId && trail.fromChannel) {
                    trail.spec.durationSec = trail.elapsed + remaining;
                }
            }
            if (activeChannelSounds_.find(attachInstanceId) == activeChannelSounds_.end()) {
                if (const uint32_t snd = playKitSound(kit->second, position, attachInstanceId, /*stoppable=*/true);
                    snd != 0) {
                    activeChannelSounds_[attachInstanceId] = snd;
                }
            }
            if (activeAnimEventLoops_.find(attachInstanceId) == activeAnimEventLoops_.end()) {
                startAnimEventLoop(attachInstanceId, visualId, position, /*fromChannel=*/true);
            }
            suppressAuraVisual(attachInstanceId, visualId);
            applyCharacterProcedures(attachInstanceId);
            return;
        }
    }
    stopChannelVisualImmediate(attachInstanceId);
    unitChannelVisuals_[attachInstanceId] = {visualId, remaining};
    activeChannelTiming_[attachInstanceId] = {visualId, remaining};
    suppressAuraVisual(attachInstanceId, visualId);
    startKitLight(kit->second, attachInstanceId);
    startKitWeaponTrail(kit->second, attachInstanceId, /*fromChannel=*/true, remaining);
    applyCharacterProcedures(attachInstanceId);
    if (const uint32_t snd = playKitSound(kit->second, position, attachInstanceId, /*stoppable=*/true);
        snd != 0) {
        activeChannelSounds_[attachInstanceId] = snd;
    }
    startAnimEventLoop(attachInstanceId, visualId, position, /*fromChannel=*/true);
    playKitShake(kit->second, position);
    if (!m2Renderer_) return;
    const auto effects = kitEffects_.find(kit->second);
    if (effects == kitEffects_.end()) return;
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    for (const auto& effect : effects->second) {
        const uint32_t model = loadSpellModel(effect.path);
        if (!model) continue;
        uint32_t attachment = effect.attachment;
        glm::mat4 transform(1.0f);
        if (slotSkippedWhenAbsent(attachment) &&
            (!characters || !characters->getAttachmentTransform(attachInstanceId, attachment, transform))) {
            LOG_DEBUG("Channel visual: kit=", kit->second, " attachment ", attachment,
                      " absent on instance ", attachInstanceId, "; not shown: ", effect.path);
            continue;
        }
        if (attachment != 0 &&
            (!characters || !characters->getAttachmentTransform(attachInstanceId, attachment, transform))) {
            if (attachment == kAttachHeadId && characters &&
                characters->getAttachmentTransform(attachInstanceId, kAttachHeadTopId, transform)) {
                attachment = kAttachHeadTopId;
            } else {
                LOG_WARNING("Channel visual: kit=", kit->second, " attachment ", attachment,
                            " unavailable on instance ", attachInstanceId,
                            "; placed at unit position, model=", effect.path);
                attachment = 0;
            }
        }
        const glm::vec3 spawn = attachment ? glm::vec3(transform[3]) : position;
        const bool breath = slotFollowsBone(attachment);
        const uint32_t instance = breath
            ? m2Renderer_->createInstanceWithMatrix(model, glm::scale(transform, glm::vec3(effect.scale)), spawn,
                                                    /*allowPositionDedup=*/false)
            : m2Renderer_->createInstance(model, spawn, glm::vec3(0), effect.scale,
                                          /*allowPositionDedup=*/false);
        if (!instance) { LOG_ERROR("Channel effect instance failed: ", effect.path); continue; }
        m2Renderer_->setInstanceIsSpellVisual(instance);
        if (const auto proc = kitCharacterProcedures_.find(kit->second);
            proc != kitCharacterProcedures_.end() && proc->second.color &&
            kitCharProcTintsAttachedEffects(*proc->second.color)) {
            m2Renderer_->setInstanceTint(instance, *proc->second.color);
        }
        // A channel effect plays Stand once, then loops Hold, as a state
        // effect does (27 of 65 TBC ChannelKit models author both). Dark
        // Channeling 21157 on Magister Kalendris (Shadow_Snare_High_base:
        // Stand 3 s with the black streaks of #0 on; Hold 4 s with #0 off and
        // the dark rings of #1 fading out and back in) shows a green glow
        // with faint rings in the original; looping Stand drew a burst of
        // black spikes round him.
        m2Renderer_->startInstanceStateEffect(instance);
        if (attachInstanceId && characters) {
            m2Renderer_->setInstanceFade(
                instance,
                attachedSpellVisualFade(/*sustainedUnitVisual=*/true,
                                        characters->isInstanceRoomHidden(attachInstanceId),
                                        characters->getInstanceEffectiveOpacity(attachInstanceId)));
        }
        activeSpellVisuals_.push_back({.instanceId = instance, .elapsed = 0.0f,
            .duration = remaining, .isPrecast = false, .attachmentId = attachment,
            .attachInstanceId = attachInstanceId, .isChannel = true, .orientWithAttachment = breath,
            .effectScale = effect.scale});
        if (!breath)
            placeOnUnit(activeSpellVisuals_.back(), characters, spawn,
                        attachment ? attachmentScale(transform) : 1.0f);
        LOG_INFO("Channel visual: kit=", kit->second, " attachment=", attachment,
                 " instanceId=", instance, " model=", effect.path);
    }
}

bool SpellVisualSystem::syncAuraVisuals(uint32_t attachInstanceId,
                                        const std::vector<uint32_t>& visualIds,
                                        bool observerConcealed,
                                        bool unitDead) {
    if (!attachInstanceId) return false;
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    glm::vec3 position(0.0f);
    if (m2Renderer_ && (!characters || !characters->getInstancePosition(attachInstanceId, position))) return false;
    const bool initialSync = syncedAuraInstances_.insert(attachInstanceId).second;
    auto found = unitAuraVisuals_.find(attachInstanceId);
    const bool unchanged =
        (found != unitAuraVisuals_.end() && found->second.ids == visualIds &&
         found->second.observerConcealed == observerConcealed) ||
        (found == unitAuraVisuals_.end() && visualIds.empty());
    if (unchanged && !unitDead) return false;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();

    if (unitDead) {
        stopAllAuraSounds(attachInstanceId);
    } else if (auto sndMapIt = activeAuraSounds_.find(attachInstanceId); sndMapIt != activeAuraSounds_.end()) {
        for (auto it = sndMapIt->second.begin(); it != sndMapIt->second.end(); ) {
            const bool removed = std::find(visualIds.begin(), visualIds.end(), it->first) == visualIds.end() ||
                                 isAuraVisualSuppressed(attachInstanceId, it->first);
            if (removed) {
                audio::AudioEngine::instance().stopSound(it->second);
                it = sndMapIt->second.erase(it);
            } else {
                ++it;
            }
        }
        if (sndMapIt->second.empty()) activeAuraSounds_.erase(sndMapIt);
    }

    const bool playDecay = shouldPlayAuraDecayOnRemoval(unitDead);
    if (m2Renderer_) {
        for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end();) {
            const bool droppedAura = it->attachInstanceId == attachInstanceId && it->auraVisualId &&
                (std::find(visualIds.begin(), visualIds.end(), it->auraVisualId) == visualIds.end() ||
                 (it->concealmentDetectionMarker && !observerConcealed));
            if (droppedAura && (!it->decaying || !playDecay)) {
                const float decay = playDecay ? m2Renderer_->finishInstanceStateEffect(it->instanceId) : 0.0f;
                if (decay > 0) {
                    it->decaying = true;
                    it->elapsed = 0;
                    it->duration = decay;
                    ++it;
                } else if (!playDecay) {
                    m2Renderer_->removeInstance(it->instanceId);
                    it = activeSpellVisuals_.erase(it);
                } else {
                    m2Renderer_->retireInstance(it->instanceId);
                    it = activeSpellVisuals_.erase(it);
                }
            } else ++it;
        }
    }
    if (unchanged) return false;
    if (auto supIt = suppressedAuraVisuals_.find(attachInstanceId); supIt != suppressedAuraVisuals_.end()) {
        std::erase_if(supIt->second, [&](uint32_t vis) {
            return std::find(visualIds.begin(), visualIds.end(), vis) == visualIds.end();
        });
        if (supIt->second.empty()) suppressedAuraVisuals_.erase(supIt);
    }

    const auto previous = found == unitAuraVisuals_.end() ? std::vector<uint32_t>{} : found->second.ids;
    for (auto& trail : activeWeaponTrails_) {
        if (trail.ownerInstanceId == attachInstanceId && trail.sourceAuraVisualId != 0 &&
            std::find(visualIds.begin(), visualIds.end(), trail.sourceAuraVisualId) == visualIds.end()) {
            stopWeaponTrailEmission(trail);
        }
    }
    // A newly applied aura's state kit starts its CharProc 13 light; the light
    // then runs its own time, removal of the aura does not end it.
    if (!unitDead) {
        for (uint32_t visual : visualIds) {
            if (std::find(previous.begin(), previous.end(), visual) != previous.end()) continue;
            if (isAuraVisualSuppressed(attachInstanceId, visual)) continue;
            if (const auto kit = stateKits_.find(visual); kit != stateKits_.end() && kit->second) {
                startKitLight(kit->second, attachInstanceId);
                if (!initialSync) {
                    playKitShake(kit->second, position);
                }
                if (const auto chanRem = activeChannelRemainingForVisual(attachInstanceId, visual)) {
                    startKitWeaponTrail(kit->second, attachInstanceId, /*fromChannel=*/true, *chanRem, visual);
                } else {
                    startKitWeaponTrail(kit->second, attachInstanceId, /*fromChannel=*/false, 0.0f, visual);
                }
                if (const uint32_t snd = playKitSound(kit->second, position, attachInstanceId, /*stoppable=*/true);
                    snd != 0) {
                    stopAuraSound(attachInstanceId, visual);
                    activeAuraSounds_[attachInstanceId][visual] = snd;
                }
            }
        }
    }
    const bool revealMarkers = observerConcealed &&
        (found == unitAuraVisuals_.end() || !found->second.observerConcealed);
    if (m2Renderer_ && characters) {
        for (uint32_t visual : visualIds) {
            if (isAuraVisualSuppressed(attachInstanceId, visual)) continue;
            const bool existing = std::find(previous.begin(), previous.end(), visual) != previous.end();
            if (existing && !revealMarkers) continue;
            const auto kit = stateKits_.find(visual);
            if (kit == stateKits_.end() || !kit->second) continue;
            const auto effects = kitEffects_.find(kit->second);
            if (effects == kitEffects_.end()) continue;
            for (const auto& effect : effects->second) {
                const bool marker = isConcealmentDetectionMarker(effect.path);
                if ((marker && !observerConcealed) || (existing && !marker)) continue;
                // A hand or breath slot on a model without it is not shown (as spawnKitEffects).
                glm::mat4 handMat(1.0f);
                if (slotSkippedWhenAbsent(effect.attachment) &&
                    !characters->getAttachmentTransform(attachInstanceId, effect.attachment, handMat)) {
                    LOG_DEBUG("Aura visual: hand attachment ", effect.attachment, " absent on instance ",
                              attachInstanceId, "; not shown: ", effect.path);
                    continue;
                }
                const uint32_t model = loadSpellModel(effect.path);
                if (!model) { LOG_ERROR("Aura model unavailable: ", effect.path); continue; }
                // As spawnKitEffects: a model without the slot's attachment (40 of
                // 769 TBC creature models lack Base 19, e.g. HumSCitizenMid) has
                // the effect at its position, at the unit's own size.
                uint32_t attachment = effect.attachment;
                glm::mat4 attachMat(1.0f);
                if (attachment && !characters->getAttachmentTransform(attachInstanceId, attachment, attachMat)) {
                    LOG_WARNING("Aura visual: attachment ", attachment, " unavailable on instance ", attachInstanceId,
                                "; placed at unit position, model=", effect.path);
                    attachment = 0;
                }
                for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end();) {
                    if (stateKitReplacesActiveCast(it->attachInstanceId, it->attachmentId, it->modelId,
                                                   it->isCast, it->decaying,
                                                   attachInstanceId, attachment, model)) {
                        retireEffect(*it);
                        it = activeSpellVisuals_.erase(it);
                    } else {
                        ++it;
                    }
                }
                const uint32_t instance = m2Renderer_->createInstance(model, position, glm::vec3(0), 1.0f,
                                                                      /*allowPositionDedup=*/false);
                if (!instance) { LOG_ERROR("Aura instance failed: ", effect.path); continue; }
                m2Renderer_->setInstanceIsSpellVisual(instance);
                m2Renderer_->startInstanceStateEffect(instance);
                activeSpellVisuals_.push_back({instance, 0.0f, std::numeric_limits<float>::infinity(),
                    false, attachment, attachInstanceId, false, visual, marker});
                activeSpellVisuals_.back().effectScale = effect.scale;
                activeSpellVisuals_.back().modelId = model;
                activeSpellVisuals_.back().orientWithAttachment = slotFollowsBone(attachment);
                if (activeSpellVisuals_.back().orientWithAttachment)
                    m2Renderer_->setInstanceTransform(instance, glm::scale(attachMat, glm::vec3(effect.scale)));
                else
                    placeOnUnit(activeSpellVisuals_.back(), characters, attachment ? glm::vec3(attachMat[3]) : position,
                                attachment ? attachmentScale(attachMat) : 1.0f);
                LOG_INFO("Aura visual: owner=", attachInstanceId, " visual=", visual,
                         " kit=", kit->second, " attachment=", effect.attachment, " model=", effect.path);
            }
        }
    }
    std::vector<uint32_t> applied;
    if (found != unitAuraVisuals_.end()) {
        for (uint32_t visual : found->second.applied)
            if (std::find(visualIds.begin(), visualIds.end(), visual) != visualIds.end())
                applied.push_back(visual);
    }
    for (uint32_t visual : visualIds)
        if (std::find(applied.begin(), applied.end(), visual) == applied.end())
            applied.push_back(visual);
    if (visualIds.empty()) unitAuraVisuals_.erase(attachInstanceId);
    else unitAuraVisuals_[attachInstanceId] = {visualIds, observerConcealed, std::move(applied)};
    applyCharacterProcedures(attachInstanceId, initialSync);
    return true;
}

bool SpellVisualSystem::isAuraVisualSuppressed(uint32_t attachInstanceId, uint32_t visualId) const {
    if (!attachInstanceId || !visualId) return false;
    const auto it = suppressedAuraVisuals_.find(attachInstanceId);
    return it != suppressedAuraVisuals_.end() && it->second.count(visualId) != 0;
}

void SpellVisualSystem::suppressAuraVisual(uint32_t attachInstanceId, uint32_t visualId) {
    if (!attachInstanceId || !visualId) return;
    const auto unit = unitAuraVisuals_.find(attachInstanceId);
    if (unit == unitAuraVisuals_.end()) return;
    bool hasMatchingAura = false;
    for (const uint32_t auraVis : unit->second.ids) {
        if (channelVisualSuppressesAuraVisual(visualId, auraVis)) {
            hasMatchingAura = true;
            break;
        }
    }
    if (!hasMatchingAura) return;
    suppressedAuraVisuals_[attachInstanceId].insert(visualId);
    stopAuraSound(attachInstanceId, visualId);
    if (!m2Renderer_) return;
    for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end();) {
        if (it->attachInstanceId == attachInstanceId && !it->decaying &&
            channelVisualSuppressesAuraVisual(visualId, it->auraVisualId)) {
            const float decay = m2Renderer_->finishInstanceStateEffect(it->instanceId);
            if (decay > 0.0f) {
                it->decaying = true;
                it->elapsed = 0.0f;
                it->duration = decay;
                ++it;
            } else {
                m2Renderer_->retireInstance(it->instanceId);
                it = activeSpellVisuals_.erase(it);
            }
        } else {
            ++it;
        }
    }
}

uint32_t SpellVisualSystem::auraStateAnimation(uint32_t attachInstanceId) const {
    const auto unit = unitAuraVisuals_.find(attachInstanceId);
    if (unit == unitAuraVisuals_.end()) return kNoAnimation;
    std::vector<uint32_t> candidates;
    candidates.reserve(unit->second.applied.size());
    for (auto visual = unit->second.applied.rbegin(); visual != unit->second.applied.rend(); ++visual) {
        if (isAuraVisualSuppressed(attachInstanceId, *visual)) continue;
        const auto kit = stateKits_.find(*visual);
        if (kit == stateKits_.end() || !kit->second) continue;
        const auto animation = kitAnimations_.find(kit->second);
        if (animation != kitAnimations_.end() && animation->second != kNoAnimation)
            candidates.push_back(animation->second);
    }
    return selectAuraStateAnimation(candidates, kNoAnimation, anim::STAND, anim::STUN);
}

void SpellVisualSystem::applyCharacterProcedures(uint32_t attachInstanceId, bool immediateOpacity) {
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!characters || !characters->hasInstance(attachInstanceId)) return;
    glm::vec3 color(1.0f);
    float opacity = 1.0f;
    bool colored = false, faded = false, frozen = false;
    uint32_t headDisplayId = 0;
    auto applyKit = [&](uint32_t kitId) {
        if (!kitId) return;
        const auto procedures = kitCharacterProcedures_.find(kitId);
        if (procedures == kitCharacterProcedures_.end()) return;
        if (!colored && procedures->second.color) { color = *procedures->second.color; colored = true; }
        if (!faded && procedures->second.opacity) { opacity = *procedures->second.opacity; faded = true; }
        if (procedures->second.freezeAnimation) frozen = true;
        if (!headDisplayId && procedures->second.headItemDisplayId != 0)
            headDisplayId = procedures->second.headItemDisplayId;
    };
    if (const auto chan = unitChannelVisuals_.find(attachInstanceId); chan != unitChannelVisuals_.end()) {
        if (const auto kit = channelKits_.find(chan->second.visualId); kit != channelKits_.end())
            applyKit(kit->second);
    }
    if (const auto auras = unitAuraVisuals_.find(attachInstanceId);
        auras != unitAuraVisuals_.end() && !(colored && faded && frozen && headDisplayId != 0)) {
        for (auto visual = auras->second.applied.rbegin();
             visual != auras->second.applied.rend() && !(colored && faded && frozen && headDisplayId != 0); ++visual) {
            if (isAuraVisualSuppressed(attachInstanceId, *visual)) continue;
            const auto kit = stateKits_.find(*visual);
            if (kit != stateKits_.end()) applyKit(kit->second);
        }
    }
    LOG_DEBUG("Kit appearance: owner=", attachInstanceId,
              " channel=", unitChannelVisuals_.count(attachInstanceId),
              " color=(", color.r, ",", color.g, ",", color.b, ") opacity=", opacity,
              " immediate=", immediateOpacity, " frozen=", frozen, " headDisplay=", headDisplayId);
    characters->setInstanceKitAppearance(attachInstanceId, color, opacity, frozen, immediateOpacity);

    const uint32_t stateAnim = auraStateAnimation(attachInstanceId);
    const uint32_t overrideStunAnim =
        auraStateSuppressesOneShotKitAnim(stateAnim, kNoAnimation, anim::STAND, anim::STUN)
            ? stateAnim : 0u;
    characters->setInstanceAuraStateAnimation(attachInstanceId, overrideStunAnim);

    if (m2Renderer_) {
        const glm::vec3 fxTint = (colored && kitCharProcTintsAttachedEffects(color))
            ? color : glm::vec3(1.0f);
        const bool roomHidden = characters->isInstanceRoomHidden(attachInstanceId);
        const float ownerOpacity = characters->getInstanceEffectiveOpacity(attachInstanceId);
        for (const auto& sv : activeSpellVisuals_) {
            if (sv.attachInstanceId != attachInstanceId || !sv.instanceId) continue;
            if (!sv.decaying && (sv.auraVisualId != 0 || sv.isChannel)) {
                m2Renderer_->setInstanceTint(sv.instanceId, fxTint);
            }
            const bool sustained = (sv.auraVisualId != 0 || sv.isPrecast || sv.isChannel);
            m2Renderer_->setInstanceFade(
                sv.instanceId, attachedSpellVisualFade(sustained, roomHidden, ownerOpacity));
        }
    }

    const uint32_t prevHead = activeKitHeadOverride_.count(attachInstanceId)
                                  ? activeKitHeadOverride_[attachInstanceId] : 0u;
    if (headDisplayId != prevHead) {
        if (headDisplayId == 0) {
            characters->clearInstanceKitHeadOverride(attachInstanceId);
            activeKitHeadOverride_.erase(attachInstanceId);
        } else if (cachedAssetManager_) {
            uint8_t raceId = 0;
            uint8_t genderId = 0;
            if (const auto* md = characters->getInstanceModelData(attachInstanceId)) {
                if (const auto rg = raceGenderFromCharacterModelName(md->name)) {
                    raceId = rg->raceId;
                    genderId = rg->genderId;
                }
            }
            const core::HelmVisual helm =
                core::resolveHelmVisual(*cachedAssetManager_, headDisplayId, raceId, genderId);
            pipeline::M2Model helmModel;
            auto tryLoadHelm = [&](const std::string& path) -> bool {
                if (path.empty()) return false;
                auto bytes = cachedAssetManager_->readFile(path);
                if (bytes.empty()) return false;
                helmModel = pipeline::M2Loader::load(bytes);
                if (!helmModel.isValid()) return false;
                if (helmModel.version >= 264) {
                    const std::string skinPath = path.substr(0, path.size() - 3) + "00.skin";
                    auto skinBytes = cachedAssetManager_->readFile(skinPath);
                    if (!skinBytes.empty()) pipeline::M2Loader::loadSkin(skinBytes, helmModel);
                }
                return true;
            };
            if (helm.valid() && (tryLoadHelm(helm.racialModelPath) || tryLoadHelm(helm.baseModelPath))) {
                if (characters->setInstanceKitHeadOverride(
                        attachInstanceId, helmModel, nextKitHeadOverrideModelId_++, helm.texturePath)) {
                    activeKitHeadOverride_[attachInstanceId] = headDisplayId;
                }
            }
        }
    }
}

void SpellVisualSystem::stopChannelVisualImmediate(uint32_t attachInstanceId) {
    for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end();) {
        if (it->isChannel && it->attachInstanceId == attachInstanceId) {
            retireEffect(*it);
            it = activeSpellVisuals_.erase(it);
            continue;
        }
        ++it;
    }
    stopChannelSound(attachInstanceId);
    stopChannelWeaponTrails(attachInstanceId);
    activeChannelTiming_.erase(attachInstanceId);
    fieldChannels_.erase(attachInstanceId);
    heldChannelKits_.erase(attachInstanceId);
    if (const auto chan = unitChannelVisuals_.find(attachInstanceId);
        chan != unitChannelVisuals_.end()) {
        const uint32_t stoppedVisualId = chan->second.visualId;
        unitChannelVisuals_.erase(chan);
        suppressAuraVisual(attachInstanceId, stoppedVisualId);
        applyCharacterProcedures(attachInstanceId);
    }
}

void SpellVisualSystem::updateChannelVisual(uint32_t attachInstanceId, uint32_t remainingMs) {
    if (!remainingMs) {
        stopChannelSound(attachInstanceId);
        stopChannelWeaponTrails(attachInstanceId);
        activeChannelTiming_.erase(attachInstanceId);
        auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (!characters || !characters->hasInstance(attachInstanceId)) {
            stopChannelVisualImmediate(attachInstanceId);
            return;
        }
        // Defer retiring channel M2 instances until the next SpellVisualSystem::update
        // tick so back-to-back MSG_CHANNEL_UPDATE(0) + MSG_CHANNEL_START for the same
        // visual (e.g. Ashtongue Channeler 40401 re-ticking every ~100 ms) seamlessly
        // continues the existing effect instead of stacking draining particle copies.
        for (auto& sv : activeSpellVisuals_) {
            if (sv.isChannel && sv.attachInstanceId == attachInstanceId) {
                sv.duration = sv.elapsed;
            }
        }
        fieldChannels_.erase(attachInstanceId);
        heldChannelKits_.erase(attachInstanceId);
        if (const auto chan = unitChannelVisuals_.find(attachInstanceId);
            chan != unitChannelVisuals_.end()) {
            chan->second.remaining = 0.0f;
        }
        return;
    }
    const float remainingSec = remainingMs / 1000.0f;
    for (auto& sv : activeSpellVisuals_) {
        if (sv.isChannel && sv.attachInstanceId == attachInstanceId) {
            sv.duration = sv.elapsed + remainingSec;
        }
    }
    for (auto& trail : activeWeaponTrails_) {
        if (trail.ownerInstanceId == attachInstanceId && trail.fromChannel) {
            trail.spec.durationSec = trail.elapsed + remainingSec;
        }
    }
    if (const auto chan = unitChannelVisuals_.find(attachInstanceId);
        chan != unitChannelVisuals_.end()) {
        chan->second.remaining = remainingSec;
    }
    if (const auto timing = activeChannelTiming_.find(attachInstanceId);
        timing != activeChannelTiming_.end()) {
        timing->second.remaining = remainingSec;
    }
}

SpellVisualSystem::BeamState SpellVisualSystem::newBeamState(uint32_t chainId) {
    static thread_local std::mt19937 random{std::random_device{}()};
    auto between = [&](float a, float b) {
        return std::uniform_real_distribution<float>(std::min(a, b), std::max(a, b))(random);
    };
    BeamState state;
    state.age = beamClock_;
    std::vector<uint32_t> rows{chainId};
    const auto& strands = chainEffects_.at(chainId).strands;
    rows.insert(rows.end(), strands.begin(), strands.end());
    for (uint32_t row : rows) {
        const ChainEffect& effect = chainEffects_.at(row);
        state.strands.push_back({.chainId = row,
            .waveAngle = between(effect.minWaveAngle, effect.maxWaveAngle),
            .waveSpin = between(effect.minWaveSpin, effect.maxWaveSpin),
            .arcAngle = between(effect.minArcAngle, effect.maxArcAngle),
            .arcSpin = between(effect.minArcSpin, effect.maxArcSpin)});
    }
    return state;
}

// A beam ends at its unit's resolved origin (EventBone or M2 attachment, chest 34
// by default) while the unit is drawn, falling back to chest 34 when the model
// lacks that point; otherwise at the position recorded when it started.
glm::vec3 SpellVisualSystem::beamEnd(const ChainEnd& end) {
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    glm::mat4 point(1.0f);
    if (end.instanceId && characters) {
        if (end.origin.source == SpellLaunchOrigin::Source::EventBone &&
            characters->getBonePointTransform(end.instanceId, end.origin.bone, end.origin.localOffset, point)) {
            return glm::vec3(point[3]);
        }
        const uint32_t att = (end.origin.source == SpellLaunchOrigin::Source::Attachment)
                                 ? end.origin.attachmentId
                                 : end.attachment;
        const auto candidates = beamAttachmentFallbacks(att);
        for (size_t i = 0; i < candidates.count; ++i) {
            if (characters->getAttachmentTransform(end.instanceId, candidates.ids[i], point)) {
                return glm::vec3(point[3]);
            }
        }
    }
    return end.position;
}

void SpellVisualSystem::appendBeamStrip(std::vector<M2Renderer::ChainStrip>& strips, const glm::vec3& start,
                                        const glm::vec3& end, float t, BeamState& state) {
    static thread_local std::mt19937 random{std::random_device{}()};
    assert(!state.strands.empty());
    const glm::vec3 axis = end - start;
    const float length = glm::length(axis);
    if (length < 1e-3f) return;
    const glm::vec3 dir = axis / length;
    // The wave's and arc's planes: world up made perpendicular to the beam,
    // turned about the beam by their angle (and its spin over time).
    glm::vec3 up = glm::vec3(0, 0, 1) - dir * dir.z;
    if (glm::length(up) < 1e-4f) up = glm::vec3(1, 0, 0) - dir * dir.x;
    up = glm::normalize(up);
    const glm::vec3 side = glm::cross(dir, up);
    auto turned = [&](float angle) { return glm::normalize(up * std::cos(angle) + side * std::sin(angle)); };
    // The row, then each row its Combo names, every one drawn whole from its
    // own record between the same ends: native Sunshatter 45215 (chain 215)
    // shows 209's blue bolt, 211's broad white-purple wave and 217's thin
    // purple bolts beside its green one; Tear of Azzinoth Summon Channel 39857
    // (237) three green SoulBeam waves: 237 and 239 twice (WaveSpeed 15, 5, 5).
    for (StrandState& strand : state.strands) {
        const ChainEffect& effect = chainEffects_.at(strand.chainId);
        if (!chainBlendSupported(effect.blendMode)) {
            static std::unordered_set<uint32_t> said;
            if (said.insert(strand.chainId).second)
                LOG_WARNING("SpellVisual: chain effect ", strand.chainId, " blend mode ", int(effect.blendMode),
                            " is not drawn (only 2, 3, 4 and 6 are implemented)");
            continue;
        }
        const int segments = chainSegmentCount(length, effect.avgSegLen);
        auto drawNoise = [&](std::vector<glm::vec2>& out) {
            // Uniform in the disc across the beam; the ends stay on their units.
            std::uniform_real_distribution<float> unit(0.0f, 1.0f);
            out.assign(segments + 1, glm::vec2(0.0f));
            for (int i = 1; i < segments; ++i) {
                const float r = std::sqrt(unit(random)), a = glm::two_pi<float>() * unit(random);
                out[i] = glm::vec2(std::cos(a), std::sin(a)) * r;
            }
        };
        // Pulse (chainPulse): rows with Flags 0x20 light a window sweeping
        // along the beam.
        const bool pulsing = chainUsesPulse(effect.flags, effect.pulseSpeed);
        // Flicker: only rows with Flags 0x10 flicker on/off; rows without 0x10
        // (e.g. Fel Lightning 297 Flags 0x46, Forked Lightning 95 Flags 0x46,
        // Parhelion Plaza 377 Flags 0x48) carry leftover flicker fields but
        // stay lit continuously.
        if (!pulsing && chainUsesFlicker(effect.flags, effect.flickerOn.y, effect.flickerOff.y)) {
            auto between = [&](glm::vec2 range) {
                return std::uniform_real_distribution<float>(std::min(range.x, range.y), std::max(range.x, range.y))(random);
            };
            if (strand.flickerUntil == 0.0f) {
                strand.flickerOn = std::uniform_real_distribution<float>(0.0f, 1.0f)(random) < 0.5f;
                strand.flickerUntil = beamClock_ + between(strand.flickerOn ? effect.flickerOn : effect.flickerOff) *
                                      std::uniform_real_distribution<float>(0.0f, 1.0f)(random);
            }
            while (beamClock_ >= strand.flickerUntil) {
                strand.flickerOn = !strand.flickerOn;
                strand.flickerUntil += std::max(between(strand.flickerOn ? effect.flickerOn : effect.flickerOff), 0.01f);
            }
            if (!strand.flickerOn) continue;
        }
        auto nextJointInterval = [&]() {
            const float lo = std::max(0.0f, effect.minDurBetweenJoints);
            const float hi = std::max(lo, effect.maxDurBetweenJoints);
            return hi > lo ? std::uniform_real_distribution<float>(lo, hi)(random) : lo;
        };
        const bool hasJointInterval = effect.minDurBetweenJoints > 0.0f || effect.maxDurBetweenJoints > 0.0f;
        const bool redraw = hasJointInterval && beamClock_ >= strand.nextJoints;
        const bool animateNoise = hasJointInterval || chainNoiseRedrawsPerFrame(effect.flags);
        // Noise (chainNoiseStep): a new beam starts at a full random draw;
        // rows with Flags 0x4 (or a joint-jump interval) ease each vertex
        // toward fresh random offsets by JointSmoothness. Rows without Flags 0x4
        // and without a jump interval (e.g. Mother Shahraz's black beam strands
        // 173/176/177/179, Flags 0x8, NoiseScale 0.045) hold their full jagged
        // initial noise offsets instead of collapsing toward zero.
        if (strand.noise.empty()) {
            drawNoise(strand.noise);
            if (animateNoise) {
                drawNoise(strand.noiseTarget);
            } else {
                strand.noiseTarget = strand.noise;
            }
            strand.nextJoints = beamClock_ + nextJointInterval();
        } else {
            if (strand.noise.size() != static_cast<size_t>(segments + 1)) {
                strand.noise = chainResample(strand.noise, segments + 1);
                strand.noiseTarget = chainResample(strand.noiseTarget, segments + 1);
            }
            if (animateNoise) {
                if (!hasJointInterval || redraw) {
                    drawNoise(strand.noiseTarget);
                    strand.nextJoints = beamClock_ + nextJointInterval();
                }
                for (size_t i = 0; i < strand.noise.size(); ++i)
                    strand.noise[i] = chainNoiseStep(strand.noise[i], strand.noiseTarget[i], effect.jointSmoothness);
            }
        }
        // Joints: JointCount points evenly between the ends, each straying
        // up to chainJointRadius yards; the beam runs straight from joint to
        // joint. Each walks toward a random spot in its disc at JointMoveSpeed
        // yards a second and picks the next one on arrival, at most every
        // [Min,Max]DurationBetweenJointJumps; without a speed it jumps there.
        const ChainJoints& jointSpec = effect.joints;
        auto jointTarget = [&](uint32_t i) {
            std::uniform_real_distribution<float> unit(0.0f, 1.0f);
            const float r = std::sqrt(unit(random)) * chainJointRadius(jointSpec, i);
            const float a = glm::two_pi<float>() * unit(random);
            return glm::vec2(std::cos(a), std::sin(a)) * r;
        };
        if (strand.joints.size() != jointSpec.count) {
            strand.joints.clear();
            strand.jointTargets.clear();
            for (uint32_t i = 1; i <= jointSpec.count; ++i) {
                strand.joints.push_back(jointTarget(i));
                strand.jointTargets.push_back(jointTarget(i));
            }
            strand.jointsMoved = beamClock_;
        }
        if (jointSpec.count && beamClock_ > strand.jointsMoved) {
            const float dt = beamClock_ - strand.jointsMoved;
            for (uint32_t i = 1; i <= jointSpec.count; ++i) {
                glm::vec2& at = strand.joints[i - 1];
                glm::vec2& target = strand.jointTargets[i - 1];
                const float speed = effect.jointMoveSpeed;
                if (speed > 0.0f) {
                    const glm::vec2 step = target - at;
                    const float left = glm::length(step);
                    if (left <= speed * dt) {
                        at = target;
                        if (redraw) target = jointTarget(i);
                    } else {
                        at += step / left * speed * dt;
                    }
                } else if (redraw) {
                    at = target;
                    target = jointTarget(i);
                }
            }
            strand.jointsMoved = beamClock_;
        }
        const glm::vec3 across = turned(strand.waveAngle + strand.waveSpin * t);
        // ArcHeight yards at the middle, half a sine from end to end: native
        // Sunshatter (1.1) bows about a yard above the line at 24 yd.
        const glm::vec3 bow = turned(strand.arcAngle + strand.arcSpin * t) * effect.arcHeight;
        const float noise = chainNoiseRadius(effect.noiseScale, length);
        M2Renderer::ChainStrip strip;
        strip.texturePath = effect.texture;
        strip.blendMode = effect.blendMode;
        strip.color = effect.color;
        strip.alpha = effect.alpha;
        // Width is half the strip: Green Beam (0.25) measured 6.5 px across
        // in the original against 3.1 px drawn 0.25 wide (close0 capture).
        strip.halfWidth = effect.width;
        for (int i = 0; i <= segments; ++i) {
            const float s = length * static_cast<float>(i) / static_cast<float>(segments);
            const float wave = chainWaveOffset(s, length, effect.waveHeight, effect.waveFreq, effect.waveSpeed, t);
            const glm::vec2 o = strand.noise[i] * noise +
                                chainJointOffsetAt(strand.joints, s / length);
            strip.spine.push_back(start + dir * s + across * wave + bow * std::sin(glm::pi<float>() * s / length) +
                                  up * o.x + side * o.y);
            strip.u.push_back(chainTexCoord(s, length, effect.texCoordScale, t));
            if (pulsing)
                strip.fade.push_back(chainPulse(s, length, effect.pulseSpeed, effect.pulseOnLength,
                                                effect.pulseFadeLength, t));
        }
        strips.push_back(std::move(strip));
    }
}

// Build 8606, Scholomance Dark Summoner channelling Sunshatter 45215 at the
// player, killed with `.die`: MSG_CHANNEL_UPDATE 0 and SMSG_SPELL_FAILURE
// arrive 0.30 s before the object update clearing UNIT_CHANNEL_SPELL; native's
// beam is gone 0.06-0.13 s after the first, WoWee's went with the fields
// (_experiments/20261119T1300Z.channel_end, bmdie9_sheet.jpg).
void SpellVisualSystem::endChannel(uint64_t casterGuid) { endedChannels_.insert(casterGuid); }

bool SpellVisualSystem::hasFishingLine(uint32_t visualId) {
    if (!visualId) return false;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto kit = channelKits_.find(visualId);
    return kit != channelKits_.end() && kitFishingLineColor_.contains(kit->second);
}

void SpellVisualSystem::startChannel(uint64_t casterGuid) { endedChannels_.erase(casterGuid); }

void SpellVisualSystem::syncChannels(const std::vector<UnitChannel>& fieldChannels) {
    if (!m2Renderer_) return;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    if (!spellVisualDbcLoaded_) return;

    std::vector<FieldChannelEntry> rawEntries;
    rawEntries.reserve(fieldChannels.size());
    for (size_t i = 0; i < fieldChannels.size(); ++i) {
        rawEntries.push_back({.casterGuid = fieldChannels[i].casterGuid,
                              .casterInstanceId = fieldChannels[i].casterInstanceId,
                              .visualId = fieldChannels[i].visualId,
                              .sourceIndex = i});
    }
    std::unordered_map<uint32_t, uint32_t> activeVisualByInstance;
    activeVisualByInstance.reserve(unitChannelVisuals_.size());
    for (const auto& [inst, active] : unitChannelVisuals_) {
        activeVisualByInstance.emplace(inst, active.visualId);
    }
    std::unordered_set<uint32_t> instancesWithChannelEffects;
    for (const auto& v : activeSpellVisuals_) {
        if (v.isChannel && v.attachInstanceId != 0) {
            instancesWithChannelEffects.insert(v.attachInstanceId);
        }
    }

    const FieldChannelSyncPlan plan = reconcileFieldChannels(
        rawEntries, activeVisualByInstance, instancesWithChannelEffects,
        fieldChannels_, heldChannelKits_, endedChannels_);

    for (const uint32_t inst : plan.instancesToStop) {
        stopChannelVisualImmediate(inst);
    }
    for (const size_t idx : plan.channelsToStart) {
        const auto& channel = fieldChannels[idx];
        startChannelVisual(channel.visualId, channel.casterPosition,
                           std::numeric_limits<uint32_t>::max(), channel.casterInstanceId);
        fieldChannels_[channel.casterInstanceId] = channel.visualId;
        heldChannelKits_.insert(channel.casterInstanceId);
    }

    std::vector<UnitChannel> channels;
    channels.reserve(plan.liveChannelIndices.size());
    for (const size_t idx : plan.liveChannelIndices) {
        channels.push_back(fieldChannels[idx]);
    }

    std::vector<M2Renderer::ChainStrip> strips;
    std::unordered_set<uint64_t> live;
    for (const auto& channel : channels) {
        if (!channel.hasTarget) continue;
        // CharProc 10 (Fishing Line): SpellVisual 759 -> ChannelKit 830 carries
        // CharParamZero = 0xCFCFCF and draws a thin sagging silver-gray line from
        // the caster's fishing pole tip to the fishing bobber.
        if (const auto kit = channelKits_.find(channel.visualId); kit != channelKits_.end()) {
            if (const auto flIt = kitFishingLineColor_.find(kit->second);
                flIt != kitFishingLineColor_.end()) {
                const float lineAlpha = std::clamp(channel.lineAlpha, 0.0f, 1.0f);
                if (lineAlpha > 1e-3f && glm::length(channel.end - channel.start) > 1e-3f) {
                    M2Renderer::ChainStrip line;
                    line.texturePath.clear();
                    line.blendMode = 2;  // Alpha
                    line.color = flIt->second;
                    line.alpha = 0.78f * lineAlpha;
                    line.halfWidth = 0.011f;
                    line.taperEnds = false;
                    line.spine = buildFishingLineSpine(channel.start, channel.end, 16);
                    line.u.resize(line.spine.size());
                    for (size_t i = 0; i < line.spine.size(); ++i) {
                        line.u[i] = static_cast<float>(i) / static_cast<float>(line.spine.size() - 1);
                    }
                    strips.push_back(std::move(line));
                }
                continue;
            }
        }
        // The ChannelKit's beam, else the StateKit's when CharParamOne != 0:
        // Shared Bonds 41363 (visual 8244, no ChannelKit, StateKit 7030 ->
        // chain 2 HealBeam, CharParamOne 1.0) draws a beam natively (build
        // 8606, pair 15), whereas Illidan Cage Trap Caged 40704/40707..40713
        // (visual 9227, no ChannelKit, StateKit 7847 -> chain 162,
        // CharParamOne 0.0) draws only its BaseEffect orbs natively.
        auto kitChain = [&](const std::unordered_map<uint32_t, uint32_t>& kits, bool stateFallback)
            -> std::pair<uint32_t, uint32_t> {
            const auto kit = kits.find(channel.visualId);
            if (kit == kits.end() || !kit->second) return {0, 0};
            const auto chain = kitChainEffects_.find(kit->second);
            if (chain == kitChainEffects_.end()) return {0, 0};
            if (stateFallback && !stateKitDrawsChannelBeam(chain->second.paramOne)) return {0, 0};
            return {kit->second, chain->second.chainId};
        };
        auto [kitId, chain] = kitChain(channelKits_, false);
        if (!chain) std::tie(kitId, chain) = kitChain(stateKits_, true);
        if (!chain) continue;
        live.insert(channel.casterGuid);
        auto [state, created] = beams_.try_emplace(channel.casterGuid);
        if (created) {
            state->second = newBeamState(chain);
            LOG_INFO("Channel beam: caster=0x", std::hex, channel.casterGuid, std::dec, " visual=", channel.visualId,
                     " kit=", kitId, " chain=", chain, " texture=", chainEffects_.at(chain).texture);
        }
        appendBeamStrip(strips, channel.start, channel.end, beamClock_ - state->second.age,
                        state->second);
        // A jumping channel runs on from its target to each further one.
        auto& hops = hopBeams_[channel.casterGuid];
        while (hops.size() < channel.hops.size()) hops.push_back(newBeamState(chain));
        hops.resize(channel.hops.size());
        glm::vec3 from = channel.end;
        for (size_t i = 0; i < channel.hops.size(); ++i) {
            appendBeamStrip(strips, from, channel.hops[i], beamClock_ - hops[i].age, hops[i]);
            from = channel.hops[i];
        }
    }
    // Cast kit beams, from startAt for their SegDuration (or fallback lifetime).
    std::erase_if(castBeams_, [&](const CastBeam& beam) {
        return beamClock_ >= beam.startAt + beam.lifetime;
    });
    for (auto& beam : castBeams_) {
        if (beamClock_ < beam.startAt) continue;
        appendBeamStrip(strips, beamEnd(beam.start), beamEnd(beam.end), beamClock_ - beam.startAt, beam.state);
    }
    std::erase_if(beams_, [&](const auto& entry) { return !live.count(entry.first); });
    std::erase_if(hopBeams_, [&](const auto& entry) { return !live.count(entry.first); });
    // Targets stay until the caster channels something else or they are
    // replaced: SMSG_SPELL_GO can arrive before the channel fields.
    for (const auto& channel : channels) {
        const auto targets = channelTargets_.find(channel.casterGuid);
        if (targets != channelTargets_.end() && targets->second.spellId != channel.spellId)
            channelTargets_.erase(targets);
    }
    m2Renderer_->setChainStrips(std::move(strips));
}

void SpellVisualSystem::setChannelTargets(uint64_t casterGuid, uint32_t spellId, std::vector<uint64_t> targets) {
    channelTargets_[casterGuid] = {spellId, std::move(targets)};
}

std::vector<uint64_t> SpellVisualSystem::channelTargets(uint64_t casterGuid, uint32_t spellId) const {
    const auto found = channelTargets_.find(casterGuid);
    if (found == channelTargets_.end() || found->second.spellId != spellId) return {};
    return found->second.targets;
}

void SpellVisualSystem::playCastKit(uint32_t visualId, const glm::vec3& casterPosition,
                                    uint32_t casterInstanceId, const std::vector<ChainEnd>& ends,
                                    bool chained, float spellSeconds) {
    if (visualId == 0) return;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    if (casterInstanceId != 0) stopPrecastSound(casterInstanceId);
    const auto preIt = precastKits_.find(visualId);
    if (preIt == precastKits_.end() || preIt->second == 0) {
        playAnimEventSound(visualId, casterPosition, casterInstanceId);
    }
    const auto kit = castKits_.find(visualId);
    if (kit == castKits_.end() || !kit->second) return;
    playKitSound(kit->second, casterPosition, casterInstanceId, /*stoppable=*/false);
    if (!m2Renderer_) return;
    playKitShake(kit->second, casterPosition);
    const float models = spawnKitEffects(kit->second, casterPosition, casterInstanceId, -1.0f, KitStage::Cast);
    if (const auto chanRem = activeChannelRemainingForVisual(casterInstanceId, visualId)) {
        startKitWeaponTrail(kit->second, casterInstanceId, /*fromChannel=*/true, *chanRem);
    } else {
        startKitWeaponTrail(kit->second, casterInstanceId);
    }
    const auto chainId = kitChainEffects_.find(kit->second);
    if (chainId == kitChainEffects_.end() || ends.empty()) return;
    const uint32_t chainEffectId = chainId->second.chainId;
    const bool hasModels = kitEffects_.count(kit->second) != 0;
    const float fallback = hasModels ? models : spellSeconds;
    const auto chainIt = chainEffects_.find(chainEffectId);
    if (chainIt == chainEffects_.end()) return;
    const auto firstTiming = castBeamTiming(chainIt->second.segDurationMs, chainIt->second.segDelayMs,
                                            fallback, 0, chained);
    if (firstTiming.duration <= 0.0f) {
        static std::unordered_set<uint32_t> said;
        if (said.insert(kit->second).second)
            LOG_WARNING("SpellVisual: cast kit ", kit->second, " draws chain ", chainEffectId,
                        " but neither SegDuration, an effect model, nor a spell duration times it; beam not drawn");
        return;
    }
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    const auto* casterModel = (casterInstanceId && characters)
                                  ? characters->getInstanceModelData(casterInstanceId)
                                  : nullptr;
    const SpellLaunchOrigin startOrigin = castBeamStartOrigin(visualId, casterModel);
    const uint32_t startAttachment = (startOrigin.source == SpellLaunchOrigin::Source::Attachment)
                                         ? startOrigin.attachmentId
                                         : kAttachChestId;
    ChainEnd from{casterInstanceId, casterPosition, startAttachment, startOrigin};
    for (size_t hop = 0; hop < ends.size(); ++hop) {
        const auto& end = ends[hop];
        const auto timing = castBeamTiming(chainIt->second.segDurationMs, chainIt->second.segDelayMs,
                                           fallback, hop, chained);
        castBeams_.push_back({.chainId = chainEffectId, .start = from, .end = end,
                              .startAt = beamClock_ + timing.delay, .lifetime = timing.duration,
                              .state = newBeamState(chainEffectId)});
        if (chained) from = end;
    }
    LOG_INFO("SpellVisual: cast kit ", kit->second, " beam chain ", chainEffectId, " to ", ends.size(),
             " end(s) for ", firstTiming.duration, " s (delay ", firstTiming.delay, " s)",
             chained ? ", hopping" : "");
}

void SpellVisualSystem::playCasterImpactKit(uint32_t visualId, const glm::vec3& casterPosition,
                                            uint32_t casterInstanceId) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto kit = casterImpactKits_.find(visualId);
    if (kit == casterImpactKits_.end() || !kit->second) return;
    LOG_INFO("SpellVisual: caster impact kit ", kit->second, " of visual ", visualId);
    playSpellVisualKit(kit->second, casterPosition, casterInstanceId);
}

void SpellVisualSystem::playInstantAreaKit(uint32_t visualId, const glm::vec3& destination) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto kit = instantAreaKits_.find(visualId);
    if (kit == instantAreaKits_.end() || !kit->second) return;
    LOG_INFO("SpellVisual: instant area kit ", kit->second, " of visual ", visualId, " at (",
             destination.x, ",", destination.y, ",", destination.z, ")");
    playKitSound(kit->second, destination, /*attachInstanceId=*/0, /*stoppable=*/false);
    playKitShake(kit->second, destination);
    spawnKitEffects(kit->second, destination, /*attachInstanceId=*/0, /*duration=*/-1.0f,
                    KitStage::Other);
}

void SpellVisualSystem::playImpactAreaKit(uint32_t visualId, const glm::vec3& destination) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto kit = impactAreaKits_.find(visualId);
    if (kit == impactAreaKits_.end() || !kit->second) return;
    LOG_INFO("SpellVisual: impact area kit ", kit->second, " of visual ", visualId, " at (",
             destination.x, ",", destination.y, ",", destination.z, ")");
    playKitSound(kit->second, destination, /*attachInstanceId=*/0, /*stoppable=*/false);
    playKitShake(kit->second, destination);
    spawnKitEffects(kit->second, destination, /*attachInstanceId=*/0, /*duration=*/-1.0f,
                    KitStage::Other);
}

void SpellVisualSystem::playSpellVisualKit(uint32_t kitId, const glm::vec3& worldPosition,
                                            uint32_t attachInstanceId, bool deathPersistent) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    auto animation = kitAnimations_.find(kitId);
    if (animation == kitAnimations_.end()) {
        LOG_WARNING("Unknown SpellVisualKit: ", kitId);
        return;
    }
    auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    const uint32_t activeAuraAnim = attachInstanceId ? auraStateAnimation(attachInstanceId) : kNoAnimation;
    // A corpse keeps its death pose (CharacterRenderer::isInstanceDead), and an
    // active non-Stand, non-Stun aura StateKit animation (such as 42696 Drunken
    // Master Whirlwind 126) is not interrupted by periodic self-proc one-shots.
    if (cr && attachInstanceId && animation->second != 0xffffffffu &&
        !auraStateSuppressesOneShotKitAnim(activeAuraAnim, kNoAnimation, anim::STAND, anim::STUN) &&
        !cr->isInstanceDead(attachInstanceId) && cr->hasAnimation(attachInstanceId, animation->second)) {
        uint32_t current = 0; float time = 0, duration = 0;
        cr->getAnimationState(attachInstanceId, current, time, duration);
        if (current == anim::SITTING || current == anim::SIT_GROUND_DOWN) {
            if (!isWoundAnimation(animation->second) ||
                attachInstanceId == renderer_->getCharacterInstanceId() ||
                !woundAnimationFilter_ || woundAnimationFilter_(attachInstanceId, animation->second)) {
                cr->setUpperBodyAnimation(attachInstanceId, 0);
                cr->setUpperBodyAnimation(attachInstanceId, animation->second, false);
            }
        } else if (attachInstanceId == renderer_->getCharacterInstanceId()) {
            if (isWoundAnimation(animation->second)) {
                renderer_->getAnimationController()->triggerHitReaction(animation->second);
            } else {
                renderer_->getAnimationController()->playKitAnimation(animation->second);
            }
        } else if (!isWoundAnimation(animation->second) ||
                   !woundAnimationFilter_ || woundAnimationFilter_(attachInstanceId, animation->second)) {
            const uint32_t returnAnim = cr->getOneShotResumeAnimation(attachInstanceId);
            cr->playAnimation(attachInstanceId, animation->second, false, returnAnim);
        }
    }
    LOG_DEBUG("SpellVisualKit: id=", kitId, " animation=", animation->second);
    startKitLight(kitId, attachInstanceId);
    startKitOpacityFade(kitId, attachInstanceId);
    startKitWeaponTrail(kitId, attachInstanceId);
    playKitSound(kitId, worldPosition, attachInstanceId, /*stoppable=*/false);
    playKitShake(kitId, worldPosition);
    spawnKitEffects(kitId, worldPosition, attachInstanceId, -1.0f, KitStage::Other, 0u, deathPersistent);
}

void SpellVisualSystem::startKitLight(uint32_t kitId, uint32_t attachInstanceId) {
    if (!attachInstanceId) return;
    const auto light = kitLights_.find(kitId);
    if (light == kitLights_.end()) return;
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!characters) return;
    characters->startInstanceKitLight(attachInstanceId, light->second.color, light->second.seconds);
    LOG_DEBUG("Kit light: owner=", attachInstanceId, " kit=", kitId, " color=(", light->second.color.r, ",",
              light->second.color.g, ",", light->second.color.b, ") seconds=", light->second.seconds);
}

void SpellVisualSystem::startKitOpacityFade(uint32_t kitId, uint32_t attachInstanceId) {
    if (!attachInstanceId) return;
    const auto fadeIt = kitOpacityFades_.find(kitId);
    if (fadeIt == kitOpacityFades_.end()) return;
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!characters) return;
    characters->startInstanceKitOpacityFade(attachInstanceId, fadeIt->second.startAlpha,
                                            fadeIt->second.endAlpha, fadeIt->second.durationSec);
    LOG_DEBUG("Kit opacity fade: owner=", attachInstanceId, " kit=", kitId,
              " alpha=", fadeIt->second.startAlpha, "->", fadeIt->second.endAlpha,
              " duration=", fadeIt->second.durationSec, "s");
}

void SpellVisualSystem::startKitWeaponTrail(uint32_t kitId, uint32_t attachInstanceId,
                                            bool fromChannel, float channelRemainingSec,
                                            uint32_t sourceAuraVisualId) {
    if (!attachInstanceId) return;
    const auto trailIt = kitWeaponTrails_.find(kitId);
    if (trailIt == kitWeaponTrails_.end()) return;
    const auto& spec = trailIt->second;

    ActiveUnitWeaponTrail entry;
    entry.ownerInstanceId = attachInstanceId;
    entry.spec = spec;
    if (fromChannel) {
        entry.spec.durationSec = resolveChannelWeaponTrailDuration(spec.durationSec, channelRemainingSec);
    }
    entry.elapsed = 0.0f;
    entry.headAlpha = entry.spec.alpha;
    entry.fromChannel = fromChannel;
    entry.sourceAuraVisualId = sourceAuraVisualId;

    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (characters) {
        if (!characters->isPlayerWeaponTrailUnit(attachInstanceId)) {
            std::erase_if(activeWeaponTrails_, [&](const ActiveUnitWeaponTrail& t) {
                return t.ownerInstanceId == attachInstanceId;
            });
            return;
        }
        const auto spans = characters->getDrawnMeleeWeaponSpans(attachInstanceId);
        for (const auto& span : spans) {
            WeaponTrailChannel ch;
            ch.weaponInstanceId = span.weaponInstanceId;
            // Do not pre-seed ch.edges with the pre-cast Stand/Ready weapon pose:
            // let updateWeaponTrails record the first edge once the cast animation
            // is live so Stand -> Whirlwind does not bridge a cross-body chord.
            entry.channels.push_back(std::move(ch));
        }
    }

    auto existing = std::find_if(activeWeaponTrails_.begin(), activeWeaponTrails_.end(),
                                 [&](const ActiveUnitWeaponTrail& t) { return t.ownerInstanceId == attachInstanceId; });
    if (existing != activeWeaponTrails_.end()) {
        for (auto& ch : entry.channels) {
            for (auto& oldCh : existing->channels) {
                if (oldCh.weaponInstanceId == ch.weaponInstanceId) {
                    ch.edges = std::move(oldCh.edges);
                    ch.sampleAccum = oldCh.sampleAccum;
                    break;
                }
            }
        }
        *existing = std::move(entry);
    } else {
        activeWeaponTrails_.push_back(std::move(entry));
    }
    LOG_DEBUG("Weapon trail: owner=", attachInstanceId, " kit=", kitId,
              " color=(", entry.spec.color.r, ",", entry.spec.color.g, ",", entry.spec.color.b,
              ") alpha=", entry.spec.alpha, " fadeOutRate=", entry.spec.fadeOutRate,
              " duration=", entry.spec.durationSec, "s",
              fromChannel ? " (channel)" : "");
}

void SpellVisualSystem::stopChannelWeaponTrails(uint32_t attachInstanceId) {
    if (!attachInstanceId) return;
    for (auto& trail : activeWeaponTrails_) {
        if (trail.ownerInstanceId == attachInstanceId && trail.fromChannel) {
            stopWeaponTrailEmission(trail);
        }
    }
}

void SpellVisualSystem::updateWeaponTrails(float deltaTime) {
    if (!m2Renderer_) return;
    if (activeWeaponTrails_.empty()) {
        m2Renderer_->setWeaponTrailStrips({});
        return;
    }

    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    std::vector<M2Renderer::WeaponTrailStrip> strips;

    for (auto it = activeWeaponTrails_.begin(); it != activeWeaponTrails_.end();) {
        it->elapsed += deltaTime;
        it->headAlpha = stepWeaponTrailHeadAlpha(it->headAlpha, it->elapsed, it->spec.durationSec, deltaTime);
        const bool emitting = it->elapsed < it->spec.durationSec && it->headAlpha > 0.0f;

        std::vector<CharacterRenderer::DrawnWeaponSpanSample> samples;
        if (emitting && characters) {
            samples = characters->getDrawnMeleeWeaponSpansSubstepped(
                it->ownerInstanceId, deltaTime, kWeaponTrailSampleIntervalSec);
            for (const auto& sample : samples) {
                for (const auto& span : sample.spans) {
                    const bool known = std::any_of(it->channels.begin(), it->channels.end(),
                                                   [&](const WeaponTrailChannel& ch) {
                                                       return ch.weaponInstanceId == span.weaponInstanceId;
                                                   });
                    if (!known) {
                        WeaponTrailChannel ch;
                        ch.weaponInstanceId = span.weaponInstanceId;
                        it->channels.push_back(std::move(ch));
                    }
                }
            }
        }

        for (auto chIt = it->channels.begin(); chIt != it->channels.end();) {
            if (emitting && !samples.empty()) {
                for (const auto& sample : samples) {
                    if (sample.sequenceChanged) {
                        // Break the strip across an instantaneous animation
                        // sequence snap (e.g. Whirlwind -> Run/Attack2H) so the
                        // ribbon never bridges a giant cross-body triangle.
                        chIt->edges.clear();
                        chIt->sampleAccum = 0.0f;
                    }
                    std::optional<std::pair<glm::vec3, glm::vec3>> bladeWorld;
                    for (const auto& span : sample.spans) {
                        if (span.weaponInstanceId == chIt->weaponInstanceId) {
                            bladeWorld = std::make_pair(span.baseWorld, span.tipWorld);
                            break;
                        }
                    }
                    stepWeaponTrailChannel(*chIt, it->spec, sample.stepDt, /*emitting=*/true,
                                           bladeWorld, it->headAlpha);
                }
            } else {
                stepWeaponTrailChannel(*chIt, it->spec, deltaTime, emitting, std::nullopt, it->headAlpha);
            }

            if (!emitting && isWeaponTrailChannelDead(*chIt)) {
                chIt = it->channels.erase(chIt);
                continue;
            }
            if (chIt->edges.size() >= 2) {
                M2Renderer::WeaponTrailStrip strip;
                strip.color = weaponTrailRenderColor(it->spec);
                strip.edges.reserve(chIt->edges.size());
                for (const auto& e : chIt->edges) {
                    strip.edges.push_back({e.base, e.tip, e.alpha});
                }
                strips.push_back(std::move(strip));
            }
            ++chIt;
        }

        if (!emitting && it->channels.empty()) {
            it = activeWeaponTrails_.erase(it);
        } else {
            ++it;
        }
    }

    m2Renderer_->setWeaponTrailStrips(std::move(strips));
}

// Flamestrike 2120: visual 10383, PersistentAreaKit 9357 BaseEffect
// Flamestrike_Impact_Base, the burning ground the original keeps under the
// area for the DynamicObject's life (8 s). The model loops its own sequence;
// it is removed with the object, not on a timer.
void SpellVisualSystem::playPersistentArea(uint64_t key, uint32_t visualId, const glm::vec3& worldPosition,
                                           float radius) {
    if (visualId == 0) return;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    stopPersistentArea(key);
    const auto kit = persistentAreaKits_.find(visualId);
    if (kit == persistentAreaKits_.end() || kit->second == 0) return;
    const bool kitHasAreaImpacts = kitAreaImpacts_.contains(kit->second);

    // Non-CharProc-9 missile-delivered persistent areas (e.g. Hunter Flare 1543/28822,
    // Smoke Flare 30262-30265/32812/42657, Fel Cannon Blast 36242, Rain of Bones 37091)
    // receive their DynamicObject on SMSG_SPELL_GO while the ground missile is still
    // flying to worldPosition. Defer spawning PersistentAreaKit until that missile lands.
    if (!kitHasAreaImpacts) {
        for (auto it = spellMissiles_.rbegin(); it != spellMissiles_.rend(); ++it) {
            if (!it->isPrimary || it->landed) continue;
            const bool isGroundDest = (it->targetInstanceId == 0 && !it->targetResolver);
            if (persistentAreaMatchesGroundMissile(visualId, worldPosition, kitHasAreaImpacts,
                                                   it->visualId, it->end, isGroundDest)) {
                pendingPersistentAreas_.push_back({
                    .key = key,
                    .visualId = visualId,
                    .worldPosition = worldPosition,
                    .radius = radius,
                    .missileGroupId = it->missileGroupId,
                });
                LOG_INFO("SpellVisual: deferring persistent area 0x", std::hex, key, std::dec,
                         " visual=", visualId, " until missile group=", it->missileGroupId, " lands");
                return;
            }
        }
    }

    spawnPersistentAreaNow(key, visualId, worldPosition, radius);
}

void SpellVisualSystem::spawnPersistentAreaNow(uint64_t key, uint32_t visualId, const glm::vec3& worldPosition,
                                               float radius) {
    const auto kit = persistentAreaKits_.find(visualId);
    if (kit == persistentAreaKits_.end() || kit->second == 0) return;
    const bool kitHasAreaImpacts = kitAreaImpacts_.contains(kit->second);

    // Deduplicate co-located DynamicObjects spawned in the same tick by multi-effect
    // CharProc 9 SPELL_EFFECT_PERSISTENT_AREA_AURA spells (e.g. 28547 Chill, 21097 Manastorm,
    // 29951 Blizzard, 16914 Hurricane): share the existing primary area visual until
    // all participating DynamicObjects expire. Non-CharProc-9 multi-DynamicObject spells
    // (1543/28822 Flare) instantiate each DynamicObject's M2 independently, matching Native 2.4.3.
    bool soundAlreadyActiveNearby = false;
    for (auto& [primaryKey, meta] : persistentAreaMeta_) {
        if (persistentAreaSharesInstance(meta.visualId, meta.center, meta.radius, meta.createdClock,
                                         visualId, worldPosition, radius, beamClock_, kitHasAreaImpacts)) {
            meta.sharedKeys.insert(key);
            persistentAreaOwner_[key] = primaryKey;
            return;
        }
        if (meta.visualId == visualId && std::abs(beamClock_ - meta.createdClock) <= 0.5f &&
            glm::dot(worldPosition - meta.center, worldPosition - meta.center) <= (0.25f * 0.25f) &&
            activeAreaSounds_.contains(primaryKey)) {
            soundAlreadyActiveNearby = true;
        }
    }
    persistentAreaMeta_[key] = {
        .visualId = visualId,
        .center = worldPosition,
        .radius = radius,
        .createdClock = beamClock_,
        .sharedKeys = {key},
    };
    persistentAreaOwner_[key] = key;
    if (!soundAlreadyActiveNearby) {
        if (const uint32_t snd = playKitSound(kit->second, worldPosition, /*attachInstanceId=*/0, /*stoppable=*/true);
            snd != 0) {
            activeAreaSounds_[key] = snd;
        }
    }
    // Cave In 36240 (kit 9373): Smash_Impact_Chest glows at the centre, a
    // 1 s loop, while HellfireRaid_Dust_Impact_Base rock falls land around it
    // (original 2.4.3, pair 8). Volley (kit 9356), Blizzard (kit 9350), and
    // Rain of Fire (kit 9352) name the impact model itself as BaseEffect and
    // do not spawn an extra looping center copy.
    std::string_view droppedImpactPath;
    if (const auto impacts = kitAreaImpacts_.find(kit->second); impacts != kitAreaImpacts_.end()) {
        if (radius > 0.0f) {
            activeAreaImpacts_[key] = {.impacts = impacts->second, .center = worldPosition, .radius = radius};
            droppedImpactPath = impacts->second.path;
        } else {
            LOG_WARNING("SpellVisual: persistent area 0x", std::hex, key, std::dec, " kit ", kit->second,
                        " drops area impacts but its spell names no area radius; none drawn");
        }
    }
    const auto effects = kitEffects_.find(kit->second);
    if (effects == kitEffects_.end()) {
        LOG_WARNING("SpellVisual: persistent area kit ", kit->second, " of visual ", visualId, " has no models");
        return;
    }
    auto& instances = persistentAreas_[key];
    for (const auto& effect : effects->second) {
        if (!droppedImpactPath.empty() &&
            persistentAreaSkipsDuplicateBaseEffect(effect.path, droppedImpactPath)) {
            continue;
        }
        if (!m2Renderer_) {
            instances.push_back(1u);
            continue;
        }
        const uint32_t modelId = loadSpellModel(effect.path);
        if (modelId == 0) continue;
        const uint32_t instanceId = m2Renderer_->createInstance(modelId, worldPosition, glm::vec3(0.0f), effect.scale,
                                                                /*allowPositionDedup=*/false);
        if (instanceId == 0) {
            LOG_WARNING("SpellVisual: persistent area instance failed, model=", effect.path);
            continue;
        }
        m2Renderer_->setInstanceIsSpellVisual(instanceId);
        // PersistentAreaKit models author Stand (0), Hold (158) and optional
        // Decay (159) state sequences (LightningStorm_Cloud_State, FlameCircleEffect).
        m2Renderer_->startInstanceStateEffect(instanceId);
        instances.push_back(instanceId);
        LOG_INFO("SpellVisual: persistent area 0x", std::hex, key, std::dec, " visual=", visualId,
                 " kit=", kit->second, " model=", effect.path);
    }
}

void SpellVisualSystem::activatePendingPersistentAreas(uint64_t missileGroupId) {
    if (missileGroupId == 0 || pendingPersistentAreas_.empty()) return;
    std::vector<PendingPersistentArea> ready;
    for (auto it = pendingPersistentAreas_.begin(); it != pendingPersistentAreas_.end();) {
        if (it->missileGroupId == missileGroupId) {
            ready.push_back(*it);
            it = pendingPersistentAreas_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& area : ready) {
        spawnPersistentAreaNow(area.key, area.visualId, area.worldPosition, area.radius);
    }
}

void SpellVisualSystem::deferPrematurePersistentAreas(uint64_t missileGroupId, uint32_t visualId,
                                                      const glm::vec3& missileEnd) {
    if (missileGroupId == 0 || visualId == 0 || persistentAreaMeta_.empty()) return;
    const auto kit = persistentAreaKits_.find(visualId);
    if (kit == persistentAreaKits_.end() || kit->second == 0) return;
    const bool kitHasAreaImpacts = kitAreaImpacts_.contains(kit->second);
    if (kitHasAreaImpacts) return;

    std::vector<uint64_t> toDefer;
    for (const auto& [primaryKey, meta] : persistentAreaMeta_) {
        if (std::abs(beamClock_ - meta.createdClock) > kPersistentAreaSameTickGraceSec) continue;
        if (persistentAreaMatchesGroundMissile(meta.visualId, meta.center, kitHasAreaImpacts,
                                               visualId, missileEnd, /*missileIsGroundDest=*/true)) {
            toDefer.push_back(primaryKey);
        }
    }
    for (uint64_t primaryKey : toDefer) {
        const auto metaIt = persistentAreaMeta_.find(primaryKey);
        if (metaIt == persistentAreaMeta_.end()) continue;
        const PersistentAreaBinding saved = metaIt->second;
        persistentAreaMeta_.erase(metaIt);
        activeAreaImpacts_.erase(primaryKey);
        if (auto sndIt = activeAreaSounds_.find(primaryKey); sndIt != activeAreaSounds_.end()) {
            audio::AudioEngine::instance().stopSound(sndIt->second);
            activeAreaSounds_.erase(sndIt);
        }
        if (auto areaIt = persistentAreas_.find(primaryKey); areaIt != persistentAreas_.end()) {
            if (m2Renderer_) {
                for (uint32_t instId : areaIt->second) m2Renderer_->removeInstance(instId);
            }
            persistentAreas_.erase(areaIt);
        }
        for (uint64_t k : saved.sharedKeys) {
            persistentAreaOwner_.erase(k);
            pendingPersistentAreas_.push_back({
                .key = k,
                .visualId = saved.visualId,
                .worldPosition = saved.center,
                .radius = saved.radius,
                .missileGroupId = missileGroupId,
            });
        }
    }
}

size_t SpellVisualSystem::activePersistentAreaInstanceCount() const {
    size_t total = 0;
    for (const auto& [key, instances] : persistentAreas_) {
        total += instances.size();
    }
    return total;
}

size_t SpellVisualSystem::fadingPersistentAreaCount() const {
    size_t total = 0;
    for (const auto& sv : activeSpellVisuals_) {
        if (sv.fadeOutOnExpire) ++total;
    }
    return total;
}

void SpellVisualSystem::stopPersistentArea(uint64_t key) {
    const size_t canceledPending = std::erase_if(pendingPersistentAreas_,
                                                 [key](const PendingPersistentArea& p) { return p.key == key; });
    if (canceledPending > 0 && !persistentAreaOwner_.contains(key) && !persistentAreas_.contains(key)) {
        return;
    }
    uint64_t primaryKey = key;
    if (const auto ownerIt = persistentAreaOwner_.find(key); ownerIt != persistentAreaOwner_.end()) {
        primaryKey = ownerIt->second;
        persistentAreaOwner_.erase(ownerIt);
        if (const auto metaIt = persistentAreaMeta_.find(primaryKey); metaIt != persistentAreaMeta_.end()) {
            metaIt->second.sharedKeys.erase(key);
            if (!metaIt->second.sharedKeys.empty()) {
                return;
            }
            persistentAreaMeta_.erase(metaIt);
        }
    }
    // Impacts already falling finish their fall.
    activeAreaImpacts_.erase(primaryKey);
    if (auto sndIt = activeAreaSounds_.find(primaryKey); sndIt != activeAreaSounds_.end()) {
        audio::AudioEngine::instance().stopSound(sndIt->second);
        activeAreaSounds_.erase(sndIt);
    }
    const auto it = persistentAreas_.find(primaryKey);
    if (it == persistentAreas_.end()) return;
    for (uint32_t instanceId : it->second) {
        const float decay = m2Renderer_ ? m2Renderer_->finishInstanceStateEffect(instanceId) : 0.0f;
        if (decay > 0.0f) {
            activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = decay,
                .isPrecast = false, .attachmentId = 0, .attachInstanceId = 0, .decaying = true});
        } else {
            activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f,
                .duration = kPersistentAreaFadeOutSec, .isPrecast = false,
                .attachmentId = 0, .attachInstanceId = 0, .decaying = true, .fadeOutOnExpire = true});
        }
    }
    persistentAreas_.erase(it);
}

// A beam leaves the caster where a missile of the same SpellVisual would:
// MissileAttachment -1 (Fel Energy Cosmetic 44574, Fel Crystal Cosmetic 44374,
// Mind Flay, Drain Life, Chain Lightning 421, Holy Wrath 32445) uses the caster
// M2's $CSL/$CSR/$CST release event on the channel/cast animation, falling back
// to Chest (34) when the model lacks that animation's release event (e.g.
// TitanFemale / Maiden of Virtue). Non-(-1) MissileAttachment maps via
// missileAttachmentToM2Id.
SpellLaunchOrigin SpellVisualSystem::beamStartOrigin(uint32_t visualId, const pipeline::M2Model* casterModel) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto it = launchAttachments_.find(visualId);
    const int32_t missileAttachment = it != launchAttachments_.end() ? it->second : 1;
    const uint32_t chanAnim = channelAnimation(visualId);
    return resolveBeamStartOrigin(casterModel, chanAnim, missileAttachment);
}

SpellLaunchOrigin SpellVisualSystem::castBeamStartOrigin(uint32_t visualId, const pipeline::M2Model* casterModel) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto it = launchAttachments_.find(visualId);
    const int32_t missileAttachment = it != launchAttachments_.end() ? it->second : 1;
    const uint32_t castAnim = castAnimation(visualId);
    return resolveBeamStartOrigin(casterModel, castAnim, missileAttachment);
}

uint32_t SpellVisualSystem::beamDestinationAttachment(uint32_t visualId) {
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    const auto it = destAttachments_.find(visualId);
    const int32_t destAttachment = it != destAttachments_.end() ? it->second : 1;
    return beamDestinationAttachmentToM2Id(destAttachment);
}

bool SpellVisualSystem::hasSpellMissile(uint32_t visualId) {
    if (visualId == 0) return false;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!spellVisualDbcLoaded_) loadSpellVisualDbc();
    return spellVisualMissilePath_.count(visualId) != 0;
}

std::optional<SpellVisualSystem::MissileAttachments> SpellVisualSystem::missileAttachments(uint32_t visualId) {
    if (!hasSpellMissile(visualId)) return std::nullopt;
    const auto it = missileAttachments_.find(visualId);
    if (it == missileAttachments_.end()) return std::nullopt;
    return it->second;
}

bool SpellVisualSystem::playSpellMissile(uint32_t visualId, const glm::vec3& start,
                                         const glm::vec3& end, float speed, float launchDelay,
                                         bool impactAtEnd, bool areaImpactAtEnd,
                                         bool resistEffectAtEnd, std::function<void()> onArrive,
                                         uint32_t casterInstanceId, SpellLaunchOrigin launchOrigin,
                                         uint32_t targetInstanceId, uint32_t destinationAttachment,
                                         MissileTargetResolver targetResolver) {
    if (!hasSpellMissile(visualId)) return false;
    if (!cachedAssetManager_) return false;
    if (!std::isfinite(speed) || speed <= 0.0f) return false;
    assert(std::isfinite(launchDelay) && launchDelay >= 0.0f);

    const std::string& modelPath = spellVisualMissilePath_.at(visualId);
    const uint32_t modelId = m2Renderer_ ? loadSpellModel(modelPath) : 1u;
    if (modelId == 0) return false;

    glm::vec3 resolvedEnd = end;
    uint32_t targetAttachInstanceId = 0;
    if (targetResolver) {
        if (const auto sample = targetResolver()) {
            resolvedEnd = sample->position;
            targetAttachInstanceId = sample->attachInstanceId;
        }
    }

    // Speed is yards a second and fixes the landing, as the server's hit delay
    // does. The original keeps that landing however late the missile leaves the
    // hand: Fireball 133 at 16.5 and 32 yards, Frostbolt 116 at 16.4, Shadow Bolt
    // 686 at 31.8 all reached the target within 0.03 s of SPELL_GO + distance /
    // speed, after leaving 0.17-0.31 s late. Long flights are not cut short:
    // Hyjal's Infernal 32148 (speed 20) from a relay 116 yd up falls for about
    // 6 s in the original.
    const glm::vec3 delta = resolvedEnd - start;
    const float distance = glm::length(delta);
    const float duration = distance / speed;
    const glm::vec3 initDir = (distance > 1e-4f) ? (delta / distance) : glm::vec3(1.0f, 0.0f, 0.0f);
    const float flightSpeed = missileFlightSpeed(distance, speed, launchDelay);

    const auto ptIt = spellVisualMissilePathType_.find(visualId);
    const uint32_t pathType = (ptIt != spellVisualMissilePathType_.end()) ? ptIt->second : 0u;
    const auto attIt = missileAttachments_.find(visualId);
    const uint32_t dbcDestAttach = (attIt != missileAttachments_.end()) ? attIt->second.destination : 0u;
    const auto motIt = spellVisualMissileMotion_.find(visualId);
    const uint32_t motionId = (motIt != spellVisualMissileMotion_.end()) ? motIt->second : 0u;
    const int count = static_cast<int>(std::max(1u, missileMotionTable_.missileCount(motionId)));
    static thread_local std::mt19937 motionRng{std::random_device{}()};
    std::uniform_real_distribution<float> unitDist(0.0f, 1.0f);
    const float baseScale = spellVisualMissileScale_.at(visualId);
    const uint64_t missileGroupId = ++nextMissileGroupId_;

    for (int idx = 0; idx < count; ++idx) {
        const bool isPrimary = (idx == 0);
        const uint32_t snd = (isPrimary && launchDelay <= 0.0f)
            ? playMissileSound(visualId, start) : 0u;
        spellMissiles_.push_back({.instanceId = 0, .modelId = modelId, .visualId = visualId, .start = start,
                                  .end = resolvedEnd, .pos = start, .dir = initDir, .elapsed = 0.0f,
                                  .launchAt = launchDelay, .duration = duration, .nominalSpeed = speed,
                                  .flightSpeed = flightSpeed,
                                  .distanceTraveled = 0.0f, .targetAttachInstanceId = targetAttachInstanceId,
                                  .impactAtEnd = isPrimary && impactAtEnd, .scale = baseScale,
                                  .areaImpactAtEnd = isPrimary && areaImpactAtEnd,
                                  .resistEffectAtEnd = isPrimary && resistEffectAtEnd,
                                  .onArrive = isPrimary ? std::move(onArrive) : std::function<void()>{},
                                  .casterInstanceId = casterInstanceId,
                                  .launchOrigin = launchOrigin, .targetInstanceId = targetInstanceId,
                                  .destinationAttachment = destinationAttachment,
                                  .targetResolver = targetResolver,
                                  .motionId = motionId, .pathType = pathType,
                                  .dbcDestinationAttachment = dbcDestAttach,
                                  .missileIndex = idx, .missileCount = count,
                                  .rand1 = unitDist(motionRng), .rand2 = unitDist(motionRng),
                                  .rand3 = unitDist(motionRng), .startDistance = distance,
                                  .soundHandle = snd, .isPrimary = isPrimary,
                                  .missileGroupId = missileGroupId});
    }
    if (targetInstanceId == 0 && !targetResolver) {
        deferPrematurePersistentAreas(missileGroupId, visualId, resolvedEnd);
    }
    LOG_INFO("SpellVisual: missile visualId=", visualId, " model=", modelPath,
             " distance=", distance, " speed=", speed, " lands=", duration, "s leaves=", launchDelay,
             "s motion=", motionId, " pathType=", pathType, " destAtt=", dbcDestAttach, " count=", count);
    return true;
}

bool SpellVisualSystem::evaluateMissileMotion(const SpellMissile& missile, float progress,
                                              float flightTime, float totalDistance,
                                              MissileMotionOutput& out) const {
    if (missile.motionId != 0 && missileMotionTable_.hasMotion(missile.motionId)) {
        const MissileMotionInput in{
            .progress = progress,
            .time = flightTime,
            .startDistance = missile.startDistance,
            .totalDistance = totalDistance,
            .missileIndex = missile.missileIndex,
            .missileCount = missile.missileCount,
            .rand1 = missile.rand1,
            .rand2 = missile.rand2,
            .rand3 = missile.rand3,
        };
        return missileMotionTable_.evaluate(missile.motionId, in, out);
    }
    const bool isGroundDest = (missile.targetInstanceId == 0 && !missile.targetResolver);
    if (missileUsesDefaultParabolicArc(missile.pathType, missile.dbcDestinationAttachment, isGroundDest)) {
        const float arcDist = (missile.pathType == 2u)
            ? missile.startDistance
            : glm::length(glm::vec2(missile.end.x - missile.start.x, missile.end.y - missile.start.y));
        out = defaultParabolicMotion(arcDist, progress);
        return true;
    }
    return false;
}

// The missile models point down +X. Turn it to face along its path, with the
// nose pitched up or down to follow a target above or below the caster.
void SpellVisualSystem::placeSpellMissileAt(const SpellMissile& missile, const glm::vec3& pos,
                                            const glm::vec3& rotation, float animProgress,
                                            float scaleMult) {
    if (!m2Renderer_) return;
    const float effectiveScale = missile.scale * std::max(0.01f, scaleMult);
    m2Renderer_->setInstanceTransform(missile.instanceId, placementModelMatrix(pos, rotation, effectiveScale));
    // The model's sequence plays once over the flight, whatever its length.
    // Arcane_Missile_Lvl3.m2 (Darkmaster Gandling's Arcane Missiles 15791,
    // speed 20) spreads its three missiles to a third of its 1 s Stand and
    // brings them together at its end. Build 8606, Ras casting 15791: at
    // 7.3 yd (0.36 s) three trails part and meet at the target's chest; at
    // 16 yd (0.81 s) they part wider and meet at the target too. Played at
    // the clock, the first landed at full spread, 2.5 yd apart, and a melee
    // range one barely parted.
    m2Renderer_->setInstanceAnimationProgress(missile.instanceId, animProgress);
}

void SpellVisualSystem::placeSpellMissile(const SpellMissile& missile, float t) {
    const float totalDist = glm::length(missile.end - missile.start);
    const float flightTime = std::max(0.0f, missile.elapsed - missile.launchAt);
    MissileMotionOutput out;
    if (evaluateMissileMotion(missile, t, flightTime, totalDist, out)) {
        const glm::vec3 pos = applyMissileMotion(missile.start, missile.end, t, out);
        glm::vec3 tangent = missile.end - missile.start;
        if (missile.hasPrevWorldPos && glm::length(pos - missile.prevWorldPos) > 1e-4f) {
            tangent = pos - missile.prevWorldPos;
        } else {
            const float dtProbe = 0.01f;
            const float tNext = std::min(1.0f, t + dtProbe);
            MissileMotionOutput outNext;
            if (evaluateMissileMotion(missile, tNext, flightTime + 0.01f, totalDist, outNext)) {
                const glm::vec3 posNext = applyMissileMotion(missile.start, missile.end, tNext, outNext);
                if (glm::length(posNext - pos) > 1e-4f) tangent = posNext - pos;
            }
        }
        glm::vec3 rot = missileDirectionToEuler(tangent);
        constexpr float kDegToRad = glm::pi<float>() / 180.0f;
        rot.y += out.modelPitch * kDegToRad;
        rot.z += out.modelYaw * kDegToRad;
        rot.x += out.modelRoll * kDegToRad;
        placeSpellMissileAt(missile, pos, rot, t, out.scale);
        return;
    }
    const glm::vec3 pos = glm::mix(missile.start, missile.end, t);
    placeSpellMissileAt(missile, pos, missileDirectionToEuler(missile.end - missile.start), t);
}

void SpellVisualSystem::playPhysicalProjectile(const std::string& modelPath,
                                                const std::string& texturePath,
                                                const glm::vec3& start,
                                                const glm::vec3& end,
                                                float duration,
                                                bool spin,
                                                MissileTargetResolver targetResolver,
                                                float speed,
                                                bool stickOnHit,
                                                uint32_t visualId) {
    if (!renderer_ || modelPath.empty()) return;
    auto* characterRenderer = renderer_->getCharacterRenderer();
    if (!characterRenderer) return;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;

    const std::string cacheKey = modelPath + "|" + texturePath;
    uint32_t modelId = 0;
    auto cached = projectileModelIds_.find(cacheKey);
    if (cached != projectileModelIds_.end()) {
        modelId = cached->second;
    } else {
        if (nextProjectileModelId_ >= 999000) return;
        modelId = nextProjectileModelId_++;
        projectileModelIds_[cacheKey] = modelId;
    }

    if (!characterRenderer->getModelData(modelId)) {
        auto bytes = cachedAssetManager_->readFile(modelPath);
        if (bytes.empty()) return;
        pipeline::M2Model model = pipeline::M2Loader::load(bytes);
        if (model.name.empty()) model.name = modelPath;
        if (model.version >= 264) {
            const std::string skinPath = pipeline::skinPathForM2(modelPath);
            auto skin = cachedAssetManager_->readFile(skinPath);
            if (!skin.empty()) pipeline::M2Loader::loadSkin(skin, model);
        }
        if (model.vertices.empty() || !characterRenderer->loadModel(model, modelId)) return;
        if (!texturePath.empty()) {
            if (auto* texture = characterRenderer->loadTexture(texturePath)) {
                bool appliedReplaceable = false;
                for (uint32_t slot = 0; slot < model.textures.size(); ++slot) {
                    if (isReplaceableProjectileTextureType(model.textures[slot].type)) {
                        characterRenderer->setModelTexture(modelId, slot, texture);
                        appliedReplaceable = true;
                    }
                }
                if (!appliedReplaceable && !model.textures.empty() && model.textures[0].filename.empty()) {
                    characterRenderer->setModelTexture(modelId, 0, texture);
                }
            }
        }
    }

    glm::vec3 resolvedEnd = end;
    uint32_t targetInstanceId = 0;
    if (targetResolver) {
        if (const auto sample = targetResolver()) {
            resolvedEnd = sample->position;
            targetInstanceId = sample->attachInstanceId;
        }
    }
    const glm::vec3 delta = resolvedEnd - start;
    const float dist = glm::length(delta);
    const glm::vec3 initDir = (dist > 1e-4f) ? (delta / dist) : glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 rotation = missileDirectionToEuler(initDir);

    const uint32_t instanceId = characterRenderer->createInstance(modelId, start, rotation, 1.0f);
    if (instanceId == 0) return;
    if (characterRenderer->hasAnimation(instanceId, anim::IN_FLIGHT)) {
        characterRenderer->playAnimation(instanceId, anim::IN_FLIGHT, /*loop=*/true);
    }
    const uint32_t snd = visualId != 0 ? playMissileSound(visualId, start) : 0u;
    physicalProjectiles_.push_back({.instanceId = instanceId, .start = start, .end = resolvedEnd,
                                    .pos = start, .dir = initDir, .rotation = rotation, .elapsed = 0.0f,
                                    .duration = std::max(duration, 0.05f),
                                    .speed = (std::isfinite(speed) && speed > 0.0f) ? speed : 0.0f,
                                    .distanceTraveled = 0.0f, .spin = spin, .stickOnHit = stickOnHit,
                                    .targetInstanceId = targetInstanceId,
                                    .targetResolver = std::move(targetResolver),
                                    .soundHandle = snd});
}

// An effect on a unit faces the way the unit faces: its model's +X turns with
// the unit's yaw. Placed by position alone, every effect faced world +X, so an
// asymmetric one (Scarlet Myrmidon's enrage, a breath cone) pointed sideways
// for most headings.
// An attached effect is as large as its attachment: the unit's model scale
// times the attachment bone's authored scale (attachmentScale). Measured in
// the original 2.4.3 with Ice Block on one creature morphed and scaled, cube
// width / (unit scale x Base bone scale): Infernal at display scale 0.5, 1, 4
// and `.modify scale 2` 3.9-4.1 yd, human 3.8, gnome 4.4, dragon 4.0,
// Vaelastrasz (display 13992, 1.5) 4.1. His Corruption glow (chest bone 4.5,
// base bone 5.5) is therefore several times a human's. Effects at the unit's
// position (WorldEffect) keep 1: Entangling Roots measured equal on a gnome
// and a human but much larger on a dragon; that rule is not established.
void SpellVisualSystem::placeOnUnit(const SpellVisualInstance& visual, CharacterRenderer* characters,
                                    const glm::vec3& position, float scale) {
    assert(std::isfinite(scale) && scale > 0.0f);
    float yaw = 0.0f;
    if (!characters || !visual.attachInstanceId ||
        !characters->getInstanceYaw(visual.attachInstanceId, yaw)) {
        m2Renderer_->setInstanceTransform(visual.instanceId,
            glm::scale(glm::translate(glm::mat4(1.0f), position), glm::vec3(visual.effectScale)));
        return;
    }
    const glm::mat4 transform = glm::scale(
        glm::rotate(glm::translate(glm::mat4(1.0f), position), yaw, glm::vec3(0.0f, 0.0f, 1.0f)),
        glm::vec3(scale * visual.effectScale));
    m2Renderer_->setInstanceTransform(visual.instanceId, transform);
}

// Each impact is one play of the model at a uniformly random point of the
// area's disc, placed on the terrain or WMO floor at its own (x, y) so shards
// and bolts follow slopes rather than clipping into uphill ground or bursting
// in midair on the downhill side (build 8606, pair 8, Shimmering Flats rim).
void SpellVisualSystem::dropAreaImpacts(float deltaTime) {
    if (activeAreaImpacts_.empty() || !m2Renderer_) return;
    static thread_local std::mt19937 random{std::random_device{}()};
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    auto* terrain = renderer_ ? renderer_->getTerrainManager() : nullptr;
    auto* wmo = renderer_ ? renderer_->getWMORenderer() : nullptr;
    for (auto& [key, area] : activeAreaImpacts_) {
        area.due += deltaTime * areaImpactEffectiveRate(area.impacts.perSecond);
        const float reach = area.radius * 2.0f;
        while (area.due >= 1.0f) {
            area.due -= 1.0f;
            const uint32_t modelId = loadSpellModel(area.impacts.path);
            if (modelId == 0) continue;
            const float distance = areaImpactSampleDistance(area.radius, unit(random));
            const float angle = glm::two_pi<float>() * unit(random);
            glm::vec3 at = area.center + glm::vec3(distance * std::cos(angle), distance * std::sin(angle), 0.0f);
            const auto terH = terrain ? terrain->getHeightAt(at.x, at.y) : std::nullopt;
            const auto wmoH = wmo
                ? wmo->getFloorHeight(at.x, at.y, area.center.z + reach, nullptr, area.center.z)
                : std::nullopt;
            if (const auto floorZ = projected_texture::nearestSurfaceZ(area.center.z, reach, terH, wmoH)) {
                at.z = *floorZ;
            }
            const uint32_t instanceId = m2Renderer_->createInstance(modelId, at, glm::vec3(0.0f), 1.0f,
                                                                    /*allowPositionDedup=*/false);
            if (instanceId == 0) {
                LOG_WARNING("SpellVisual: area impact instance failed, model=", area.impacts.path);
                continue;
            }
            m2Renderer_->setInstanceIsSpellVisual(instanceId);
            // Wow.exe 0x6ee4c0 (registered at 0x6f047e for CharProc 9 area impacts):
            // only 1 in every 4 area-impact shards ((++counter & 3) == 0) plays its
            // embedded $SND impact sound (Blizzard SE:22, Rain of Fire SE:3181).
            if ((++areaImpactSoundCounter_ & 3u) != 0u) {
                m2Renderer_->setInstanceSuppressAudioEvents(instanceId, true);
            }
            m2Renderer_->restartInstanceAnimation(instanceId);
            const float lifetime = m2Renderer_->getInstanceAnimDuration(instanceId) / 1000.0f;
            assert(lifetime > 0.0f);
            activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = lifetime,
                .isPrecast = false, .attachmentId = 0, .attachInstanceId = 0});
        }
    }
}

void SpellVisualSystem::update(float deltaTime) {
    beamClock_ += deltaTime;
    dropAreaImpacts(deltaTime);
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    for (auto it = activeAnimEventLoops_.begin(); it != activeAnimEventLoops_.end(); ) {
        glm::vec3 pos = it->second.position;
        if (characters) {
            if (!characters->getInstancePosition(it->first, pos)) {
                it = activeAnimEventLoops_.erase(it);
                continue;
            }
            it->second.position = pos;
        }
        it->second.timerSec -= deltaTime;
        int guard = 0;
        while (it->second.timerSec <= 0.0f && guard < 4) {
            playAnimEventSound(it->second.visualId, it->second.position, it->first);
            it->second.timerSec += std::max(0.25f, it->second.periodSec);
            ++guard;
        }
        ++it;
    }
    if (characters) {
        for (auto it = activeAuraSounds_.begin(); it != activeAuraSounds_.end(); ) {
            glm::vec3 position;
            if (!characters->getInstancePosition(it->first, position)) {
                for (const auto& [vis, snd] : it->second)
                    audio::AudioEngine::instance().stopSound(snd);
                it = activeAuraSounds_.erase(it);
            } else {
                ++it;
            }
        }
        std::erase_if(unitAuraVisuals_, [&](const auto& entry) {
            glm::vec3 position;
            return !characters->getInstancePosition(entry.first, position);
        });
        std::erase_if(suppressedAuraVisuals_, [&](const auto& entry) {
            glm::vec3 position;
            return !characters->getInstancePosition(entry.first, position);
        });
        std::erase_if(syncedAuraInstances_, [&](uint32_t instanceId) {
            glm::vec3 position;
            return !characters->getInstancePosition(instanceId, position);
        });
        for (auto it = recentUnitImpacts_.begin(); it != recentUnitImpacts_.end(); ) {
            glm::vec3 position;
            if (!characters->getInstancePosition(it->first, position)) {
                it = recentUnitImpacts_.erase(it);
                continue;
            }
            std::erase_if(it->second, [&](const auto& stamp) {
                return (beamClock_ - stamp.second) > kRecentImpactDedupSeconds;
            });
            if (it->second.empty()) it = recentUnitImpacts_.erase(it);
            else ++it;
        }
        for (auto it = unitChannelVisuals_.begin(); it != unitChannelVisuals_.end();) {
            glm::vec3 position;
            if (!characters->getInstancePosition(it->first, position)) {
                stopChannelSound(it->first);
                it = unitChannelVisuals_.erase(it);
                continue;
            }
            if (std::isfinite(it->second.remaining)) {
                it->second.remaining -= deltaTime;
                if (it->second.remaining <= 0.0f) {
                    const uint32_t owner = it->first;
                    const uint32_t stoppedVisualId = it->second.visualId;
                    stopChannelSound(owner);
                    it = unitChannelVisuals_.erase(it);
                    suppressAuraVisual(owner, stoppedVisualId);
                    applyCharacterProcedures(owner);
                    continue;
                }
            }
            ++it;
        }
        for (auto it = activeChannelTiming_.begin(); it != activeChannelTiming_.end();) {
            glm::vec3 position;
            if (!characters->getInstancePosition(it->first, position)) {
                it = activeChannelTiming_.erase(it);
                continue;
            }
            if (std::isfinite(it->second.remaining)) {
                it->second.remaining -= deltaTime;
                if (it->second.remaining <= 0.0f) {
                    it = activeChannelTiming_.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
    if (activeSpellVisuals_.empty() && physicalProjectiles_.empty() && spellMissiles_.empty()) {
        updateWeaponTrails(deltaTime);
        return;
    }

    // Collected first: the impact spawns into activeSpellVisuals_, and a
    // missile's arrival is the moment its impact/resist kit belongs to.
    struct ImpactArrival { uint32_t visualId; glm::vec3 pos; uint32_t attachInstanceId; };
    std::vector<ImpactArrival> arrivals;
    std::vector<std::pair<uint32_t, glm::vec3>> areaArrivals;
    std::vector<uint64_t> landedMissileGroups;
    std::vector<std::pair<glm::vec3, glm::vec3>> resistArrivals;
    std::vector<std::function<void()>> arriveCallbacks;
    for (auto it = spellMissiles_.begin(); it != spellMissiles_.end(); ) {
        it->elapsed += deltaTime;
        // Refresh live target position for unit-targeted homing missiles; if the
        // target despawned mid-flight, preserve the last resolved position.
        if (it->targetResolver) {
            if (const auto sample = it->targetResolver()) {
                it->end = sample->position;
                it->targetAttachInstanceId = sample->attachInstanceId;
            } else {
                it->targetAttachInstanceId = 0;
            }
        }
        // A missile is drawn from the hand at its release even when its landing
        // time has already passed; it then crosses in the next frame. Native
        // Frostbolt Volley 8398 from Ras Frostwhisper (release 0.37 s, speed 28):
        // at 6.8 yd (landing 0.24 s) the bolt shows near the target with its
        // trail back to the hand in one frame, at 7.8 yd it crosses in about
        // 0.1 s, at 15.7 yd it flies from the release to SPELL_GO + distance /
        // speed. Dropped before launch, a close target saw nothing at all.
        // It lands the frame after it was drawn at the end, and its trail
        // lives out where it lies.
        if (it->landed) {
            if (it->soundHandle != 0) {
                audio::AudioEngine::instance().stopSound(it->soundHandle);
                it->soundHandle = 0;
            }
            if (it->impactAtEnd) arrivals.push_back({it->visualId, it->end, it->targetAttachInstanceId});
            if (it->areaImpactAtEnd) areaArrivals.emplace_back(it->visualId, it->end);
            if (it->isPrimary && it->missileGroupId != 0) landedMissileGroups.push_back(it->missileGroupId);
            if (it->resistEffectAtEnd) resistArrivals.emplace_back(it->end, it->dir);
            if (it->onArrive) arriveCallbacks.push_back(std::move(it->onArrive));
            if (m2Renderer_ && it->instanceId) m2Renderer_->retireMissileInstance(it->instanceId);
            it = spellMissiles_.erase(it);
            continue;
        }
        if (it->elapsed < it->launchAt) {
            ++it;
            continue;
        }
        if (!it->instanceId) {
            // Sample live animated launch/target coordinates at the release moment
            // (t = launchAt), not the stale Precast/Stand pose from SMSG_SPELL_GO.
            if (characters) {
                auto sampleAttachment = [&](uint32_t inst, uint32_t primaryAtt, glm::mat4& outMat) -> bool {
                    const auto candidates = beamAttachmentFallbacks(primaryAtt);
                    for (size_t i = 0; i < candidates.count; ++i) {
                        if (characters->getAttachmentTransform(inst, candidates.ids[i], outMat)) {
                            return true;
                        }
                    }
                    return false;
                };
                if (it->casterInstanceId != 0) {
                    glm::mat4 mat(1.0f);
                    if (it->launchOrigin.source == SpellLaunchOrigin::Source::EventBone &&
                        characters->getBonePointTransform(it->casterInstanceId, it->launchOrigin.bone,
                                                          it->launchOrigin.localOffset, mat)) {
                        it->start = glm::vec3(mat[3]);
                    } else if (it->launchOrigin.source == SpellLaunchOrigin::Source::RangedWeaponShot &&
                               characters->getRangedShotLaunchTransform(
                                   it->casterInstanceId, it->launchOrigin.shootAnimationId,
                                   it->launchOrigin.attachmentId, it->launchOrigin.preferWeaponMuzzle, mat)) {
                        it->start = glm::vec3(mat[3]);
                    } else if (it->launchOrigin.source == SpellLaunchOrigin::Source::Attachment &&
                               sampleAttachment(it->casterInstanceId, it->launchOrigin.attachmentId, mat)) {
                        it->start = glm::vec3(mat[3]);
                    }
                }
                if (!it->targetResolver && it->targetInstanceId != 0) {
                    glm::mat4 mat(1.0f);
                    if (sampleAttachment(it->targetInstanceId, it->destinationAttachment, mat)) {
                        it->end = glm::vec3(mat[3]);
                    }
                }
            }
            if (it->isPrimary && it->soundHandle == 0) {
                it->soundHandle = playMissileSound(it->visualId, it->start);
            }
            if (m2Renderer_) {
                it->instanceId = m2Renderer_->createInstance(it->modelId, it->start, glm::vec3(0.0f), it->scale,
                                                             /*allowPositionDedup=*/false);
                if (!it->instanceId) {
                    LOG_WARNING("SpellVisual: failed to create missile instance for visualId=", it->visualId);
                    if (it->soundHandle != 0) {
                        audio::AudioEngine::instance().stopSound(it->soundHandle);
                        it->soundHandle = 0;
                    }
                    if (it->impactAtEnd) arrivals.push_back({it->visualId, it->end, it->targetAttachInstanceId});
                    if (it->areaImpactAtEnd) areaArrivals.emplace_back(it->visualId, it->end);
                    if (it->isPrimary && it->missileGroupId != 0) landedMissileGroups.push_back(it->missileGroupId);
                    if (it->resistEffectAtEnd) resistArrivals.emplace_back(it->end, it->dir);
                    if (it->onArrive) arriveCallbacks.push_back(std::move(it->onArrive));
                    it = spellMissiles_.erase(it);
                    continue;
                }
                m2Renderer_->setInstanceIsSpellVisual(it->instanceId);
                const float animDurMs = m2Renderer_->getInstanceAnimDuration(it->instanceId);
                it->animDurationSec = (animDurMs > 0.0f) ? (animDurMs / 1000.0f) : 0.0f;
            } else {
                it->instanceId = 1u;
                it->animDurationSec = 0.0f;
            }
            it->pos = it->start;
            it->startDistance = glm::length(it->end - it->start);
            const glm::vec3 toEnd = it->end - it->start;
            if (const float len = glm::length(toEnd); len > 1e-4f) it->dir = toEnd / len;
            placeSpellMissile(*it, 0.0f);
            it->prevWorldPos = it->start;
            it->hasPrevWorldPos = true;
            ++it;
            continue;
        }
        if (isStationaryFlashMissile(it->nominalSpeed, it->duration, it->animDurationSec)) {
            const float flightTime = std::max(0.0f, it->elapsed - it->launchAt);
            const float flashProgress = std::clamp(flightTime / it->animDurationSec, 0.0f, 1.0f);
            const glm::vec3 toTarget = it->end - it->start;
            const glm::vec3 dir = (glm::length(toTarget) > 1e-4f) ? glm::normalize(toTarget) : it->dir;
            it->dir = dir;
            it->progress = flashProgress;
            placeSpellMissileAt(*it, it->start, missileDirectionToEuler(dir), flashProgress);
            it->landed = (flightTime >= it->animDurationSec);
            ++it;
            continue;
        }
        if (it->targetResolver) {
            const float totalDist = glm::length(it->end - it->start);
            const float flightTime = std::max(0.0f, it->elapsed - it->launchAt);
            MissileMotionOutput out;
            const bool hasMotion = evaluateMissileMotion(*it, it->progress, flightTime, totalDist, out);
            const float stepSpeed = (it->elapsed >= missileMaxFlightDuration(it->duration))
                ? 0.0f : (it->flightSpeed * (hasMotion ? out.speedScalar : 1.0f));
            const HomingStepResult step = stepHomingMissile(
                it->pos, it->end, it->dir, stepSpeed, deltaTime, it->distanceTraveled);
            it->pos = step.position;
            it->dir = step.direction;
            it->progress = step.animProgress;
            if (hasMotion && evaluateMissileMotion(*it, step.animProgress, flightTime, totalDist, out)) {
                const glm::vec3 offset =
                    applyMissileMotion(it->start, it->end, step.animProgress, out) -
                    glm::mix(it->start, it->end, step.animProgress);
                const glm::vec3 worldPos = step.position + offset;
                const glm::vec3 tangent = (it->hasPrevWorldPos && glm::length(worldPos - it->prevWorldPos) > 1e-4f)
                    ? (worldPos - it->prevWorldPos) : step.direction;
                glm::vec3 rot = missileDirectionToEuler(tangent);
                constexpr float kDegToRad = glm::pi<float>() / 180.0f;
                rot.y += out.modelPitch * kDegToRad;
                rot.z += out.modelYaw * kDegToRad;
                rot.x += out.modelRoll * kDegToRad;
                placeSpellMissileAt(*it, worldPos, rot, step.animProgress, out.scale);
                it->prevWorldPos = worldPos;
                it->hasPrevWorldPos = true;
            } else {
                placeSpellMissileAt(*it, step.position, step.rotation, step.animProgress);
            }
            it->landed = step.arrived;
        } else {
            const float dist = glm::length(it->end - it->start);
            const float flight = (it->flightSpeed > 0.0f) ? (dist / it->flightSpeed) : 0.0f;
            const float flightTime = std::max(0.0f, it->elapsed - it->launchAt);
            MissileMotionOutput out;
            const bool hasMotion = evaluateMissileMotion(*it, it->progress, flightTime, dist, out);
            const float dProgress = (flight > 0.0f)
                ? (deltaTime / flight) * (hasMotion ? out.speedScalar : 1.0f) : 1.0f;
            it->progress = std::min(1.0f, it->progress + dProgress);
            placeSpellMissile(*it, it->progress);
            if (hasMotion && evaluateMissileMotion(*it, it->progress, flightTime, dist, out)) {
                it->prevWorldPos = applyMissileMotion(it->start, it->end, it->progress, out);
                it->hasPrevWorldPos = true;
            }
            it->landed = it->progress >= 1.0f;
        }
        ++it;
    }
    for (const auto& arrival : arrivals)
        playSpellVisual(arrival.visualId, arrival.pos, /*useImpactKit=*/true, arrival.attachInstanceId);
    for (const auto& [visualId, pos] : areaArrivals)
        playImpactAreaKit(visualId, pos);
    for (uint64_t groupId : landedMissileGroups)
        activatePendingPersistentAreas(groupId);
    for (const auto& [pos, dir] : resistArrivals)
        playResistImmuneEffect(pos, dir);
    for (auto& cb : arriveCallbacks)
        cb();

    // Get character bone tracking context (once per frame)
    CharacterRenderer* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;

    if (m2Renderer_) {
        std::erase_if(drainingCasterEffects_,
                      [&](const DrainingEffect& effect) { return !m2Renderer_->hasInstance(effect.instanceId); });
    }
    for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end(); ) {
        if (it->instanceId == 0) {
            glm::vec3 ownerPos(0.0f);
            if (!m2Renderer_ || !charRenderer || !it->attachInstanceId ||
                !charRenderer->getInstancePosition(it->attachInstanceId, ownerPos)) {
                it = activeSpellVisuals_.erase(it);
                continue;
            }
            it->elapsed += deltaTime;
            if (it->elapsed < it->startDelay) {
                ++it;
                continue;
            }
            glm::mat4 attachMat(1.0f);
            if (slotSkippedWhenAbsent(it->attachmentId) &&
                !charRenderer->getAttachmentTransform(it->attachInstanceId, it->attachmentId, attachMat)) {
                it = activeSpellVisuals_.erase(it);
                continue;
            }
            if (it->attachmentId != 0 &&
                !charRenderer->getAttachmentTransform(it->attachInstanceId, it->attachmentId, attachMat)) {
                it->attachmentId = 0;
            }
            const glm::vec3 spawn = it->attachmentId ? glm::vec3(attachMat[3]) : ownerPos;
            const uint32_t instanceId = it->orientWithAttachment
                ? m2Renderer_->createInstanceWithMatrix(it->modelId, glm::scale(attachMat, glm::vec3(it->effectScale)),
                                                        spawn, /*allowPositionDedup=*/false)
                : m2Renderer_->createInstance(it->modelId, spawn, glm::vec3(0.0f), it->effectScale,
                                              /*allowPositionDedup=*/false);
            if (instanceId == 0) {
                it = activeSpellVisuals_.erase(it);
                continue;
            }
            m2Renderer_->setInstanceIsSpellVisual(instanceId);
            if (const auto proc = kitCharacterProcedures_.find(it->kitId);
                proc != kitCharacterProcedures_.end() && proc->second.color &&
                kitCharProcTintsAttachedEffects(*proc->second.color)) {
                m2Renderer_->setInstanceTint(instanceId, *proc->second.color);
            }
            m2Renderer_->startInstanceOneShotEffect(instanceId);
            m2Renderer_->setInstanceFade(
                instanceId,
                attachedSpellVisualFade(/*sustainedUnitVisual=*/false,
                                        charRenderer->isInstanceRoomHidden(it->attachInstanceId),
                                        1.0f));
            float lifetime = it->duration;
            if (lifetime <= 0.0f) {
                lifetime = m2Renderer_->getInstanceAnimDuration(instanceId) / 1000.0f;
                it->decayOnExpire = m2Renderer_->hasAnimation(instanceId, 159);
            }
            it->instanceId = instanceId;
            it->elapsed = std::max(0.0f, it->elapsed - it->startDelay);
            it->startDelay = 0.0f;
            it->duration = lifetime;
            if (!it->orientWithAttachment) {
                placeOnUnit(*it, charRenderer, spawn, it->attachmentId ? attachmentScale(attachMat) : 1.0f);
            }
            ++it;
            continue;
        }
        // Sustained unit visuals inherit their owner's effective opacity;
        // effects on a unit hidden in an unseen WMO room are hidden with it.
        if (it->attachInstanceId && charRenderer) {
            const bool sustained = (it->auraVisualId != 0 || it->isPrecast || it->isChannel);
            m2Renderer_->setInstanceFade(
                it->instanceId,
                attachedSpellVisualFade(sustained,
                                        charRenderer->isInstanceRoomHidden(it->attachInstanceId),
                                        charRenderer->getInstanceEffectiveOpacity(it->attachInstanceId)));
        }
        if (it->auraVisualId) {
            glm::vec3 position;
            if (!charRenderer || !charRenderer->getInstancePosition(it->attachInstanceId, position)) {
                stopAllAuraSounds(it->attachInstanceId);
                unitAuraVisuals_.erase(it->attachInstanceId);
                suppressedAuraVisuals_.erase(it->attachInstanceId);
                syncedAuraInstances_.erase(it->attachInstanceId);
                m2Renderer_->removeInstance(it->instanceId);
                it = activeSpellVisuals_.erase(it);
                continue;
            }
            if (!it->attachmentId) placeOnUnit(*it, charRenderer, position, 1.0f);
        } else if ((it->isPrecast || it->isChannel) && it->attachInstanceId != 0) {
            glm::vec3 position;
            if (!charRenderer || !charRenderer->getInstancePosition(it->attachInstanceId, position)) {
                if (it->isPrecast) stopPrecastSound(it->attachInstanceId);
                if (it->isChannel) stopChannelSound(it->attachInstanceId);
                m2Renderer_->removeInstance(it->instanceId);
                it = activeSpellVisuals_.erase(it);
                continue;
            }
        }
        it->elapsed += deltaTime;
        if (it->elapsed >= it->duration) {
            if (!it->decaying && it->decayOnExpire) {
                const float decay = m2Renderer_ ? m2Renderer_->finishInstanceStateEffect(it->instanceId) : 0.0f;
                if (decay > 0.0f) {
                    it->decaying = true;
                    it->elapsed = 0.0f;
                    it->duration = decay;
                    ++it;
                    continue;
                }
            }
            if (it->fadeOutOnExpire) {
                if (m2Renderer_) m2Renderer_->removeInstance(it->instanceId);
            } else {
                retireEffect(*it);
            }
            it = activeSpellVisuals_.erase(it);
        } else {
            if (it->fadeOutOnExpire && m2Renderer_) {
                m2Renderer_->setInstanceFade(
                    it->instanceId, persistentAreaFadeOpacity(it->elapsed, it->duration));
            }
            // Update position for bone-tracked effects - follow the CASTER's
            // hands/chest/head, not the local player's.
            if (it->attachmentId != 0 && it->attachInstanceId != 0 && charRenderer) {
                glm::mat4 attachMat;
                if (charRenderer->getAttachmentTransform(it->attachInstanceId, it->attachmentId, attachMat)) {
                    glm::vec3 bonePos = glm::vec3(attachMat[3]);
                    if (it->orientWithAttachment)
                        m2Renderer_->setInstanceTransform(it->instanceId,
                                                          glm::scale(attachMat, glm::vec3(it->effectScale)));
                    else placeOnUnit(*it, charRenderer, bonePos, attachmentScale(attachMat));
                    static const bool traceAttachments = std::getenv("WOWEE_TRACE_AURA_ATTACHMENT") != nullptr;
                    if (traceAttachments && it->auraVisualId &&
                        std::floor(it->elapsed) != std::floor(it->elapsed - deltaTime)) {
                        glm::vec3 ownerPosition;
                        glm::mat4 above;
                        glm::mat4 head;
                        const auto* camera = renderer_->getCamera();
                        if (camera && charRenderer->getInstancePosition(it->attachInstanceId, ownerPosition) &&
                            charRenderer->getAttachmentTransform(it->attachInstanceId, 18, above) &&
                            charRenderer->getAttachmentTransform(it->attachInstanceId, 11, head)) {
                            const auto viewProjection = camera->getProjectionMatrix() * camera->getViewMatrix();
                            const auto headClip = viewProjection * head[3];
                            const auto aboveClip = viewProjection * above[3];
                            LOG_INFO("Aura attachment trace: owner=", it->attachInstanceId,
                                " visual=", it->auraVisualId, " attachment=", it->attachmentId,
                                " elapsed=", it->elapsed,
                                " ownerXYZ=", ownerPosition.x, ",", ownerPosition.y, ",", ownerPosition.z,
                                " anchorXYZ=", bonePos.x, ",", bonePos.y, ",", bonePos.z,
                                " headXYZ=", head[3].x, ",", head[3].y, ",", head[3].z,
                                " aboveXYZ=", above[3].x, ",", above[3].y, ",", above[3].z,
                                " headClip=", headClip.x, ",", headClip.y, ",", headClip.z, ",", headClip.w,
                                " aboveClip=", aboveClip.x, ",", aboveClip.y, ",", aboveClip.z, ",", aboveClip.w,
                                " anchorScale=", glm::length(glm::vec3(attachMat[0])), ",",
                                    glm::length(glm::vec3(attachMat[1])), ",", glm::length(glm::vec3(attachMat[2])));
                        }
                    }
                }
            }
            ++it;
        }
    }


    if (charRenderer) {
        for (auto it = physicalProjectiles_.begin(); it != physicalProjectiles_.end(); ) {
            if (it->stuck) {
                it->stuckElapsed += deltaTime;
                glm::mat4 chestMat(1.0f);
                const bool haveTarget = it->targetInstanceId != 0 &&
                    charRenderer->getAttachmentTransform(it->targetInstanceId, it->targetAttachmentId, chestMat);
                if (!haveTarget || it->stuckElapsed >= kStuckArrowLifetimeSec) {
                    charRenderer->removeInstance(it->instanceId);
                    it = physicalProjectiles_.erase(it);
                    continue;
                }
                glm::vec3 worldPos(0.0f), worldRot(0.0f);
                evaluateStuckArrowWorldPose(chestMat, it->stuckLocal, worldPos, worldRot);
                charRenderer->setInstancePosition(it->instanceId, worldPos);
                charRenderer->setInstanceRotation(it->instanceId, worldRot);
                charRenderer->setInstanceOpacity(it->instanceId, stuckArrowOpacity(it->stuckElapsed));
                ++it;
                continue;
            }
            it->elapsed += deltaTime;
            bool arrived = false;
            if (it->targetResolver && it->speed > 0.0f) {
                if (const auto sample = it->targetResolver()) {
                    it->end = sample->position;
                    if (sample->attachInstanceId != 0) it->targetInstanceId = sample->attachInstanceId;
                }
                const float stepSpeed = (it->elapsed >= missileMaxFlightDuration(it->duration)) ? 0.0f : it->speed;
                const HomingStepResult step = stepHomingMissile(
                    it->pos, it->end, it->dir, stepSpeed, deltaTime, it->distanceTraveled);
                it->pos = step.position;
                it->dir = step.direction;
                it->rotation = step.rotation;
                charRenderer->setInstancePosition(it->instanceId, it->pos);
                glm::vec3 rotation = it->rotation;
                if (it->spin) rotation.x += step.animProgress * glm::two_pi<float>() * 2.0f;
                charRenderer->setInstanceRotation(it->instanceId, rotation);
                arrived = step.arrived;
            } else {
                const float t = std::min(it->elapsed / it->duration, 1.0f);
                charRenderer->setInstancePosition(
                    it->instanceId, glm::mix(it->start, it->end, t));
                if (it->spin) {
                    glm::vec3 rotation = it->rotation;
                    rotation.x += t * glm::two_pi<float>() * 2.0f;
                    charRenderer->setInstanceRotation(it->instanceId, rotation);
                }
                arrived = t >= 1.0f;
            }
            if (arrived) {
                if (it->soundHandle != 0) {
                    audio::AudioEngine::instance().stopSound(it->soundHandle);
                    it->soundHandle = 0;
                }
                bool embedded = false;
                if (it->stickOnHit && it->targetInstanceId != 0) {
                    uint32_t attachId = kAttachChestBloodFrontId;
                    glm::mat4 chestMat(1.0f);
                    if (!charRenderer->getAttachmentTransform(it->targetInstanceId, attachId, chestMat)) {
                        attachId = kAttachChestId;
                        if (!charRenderer->getAttachmentTransform(it->targetInstanceId, attachId, chestMat)) {
                            attachId = 0;
                        }
                    }
                    if (attachId != 0) {
                        size_t stuckOnTarget = 0;
                        auto oldest = physicalProjectiles_.end();
                        for (auto s = physicalProjectiles_.begin(); s != physicalProjectiles_.end(); ++s) {
                            if (s->stuck && s->targetInstanceId == it->targetInstanceId) {
                                ++stuckOnTarget;
                                if (oldest == physicalProjectiles_.end() || s->stuckElapsed > oldest->stuckElapsed)
                                    oldest = s;
                            }
                        }
                        if (stuckOnTarget >= kMaxStuckArrowsPerTarget && oldest != physicalProjectiles_.end()) {
                            charRenderer->removeInstance(oldest->instanceId);
                            const size_t idx = static_cast<size_t>(it - physicalProjectiles_.begin());
                            const size_t oldIdx = static_cast<size_t>(oldest - physicalProjectiles_.begin());
                            physicalProjectiles_.erase(oldest);
                            it = physicalProjectiles_.begin() + static_cast<ptrdiff_t>(oldIdx < idx ? idx - 1 : idx);
                        }
                        it->stuck = true;
                        it->stuckElapsed = 0.0f;
                        it->targetAttachmentId = attachId;
                        it->stuckLocal = computeStuckArrowLocalPose(
                            chestMat, it->dir, static_cast<uint32_t>(stuckOnTarget));
                        glm::vec3 worldPos(0.0f), worldRot(0.0f);
                        evaluateStuckArrowWorldPose(chestMat, it->stuckLocal, worldPos, worldRot);
                        charRenderer->setInstancePosition(it->instanceId, worldPos);
                        charRenderer->setInstanceRotation(it->instanceId, worldRot);
                        charRenderer->setInstanceOpacity(it->instanceId, 1.0f);
                        if (charRenderer->hasAnimation(it->instanceId, anim::IMPACT)) {
                            charRenderer->playAnimation(
                                it->instanceId, anim::IMPACT, /*loop=*/false,
                                /*oneShotReturnAnim=*/0, /*holdFinalPose=*/true);
                        }
                        embedded = true;
                    }
                }
                if (embedded) {
                    ++it;
                } else {
                    charRenderer->removeInstance(it->instanceId);
                    it = physicalProjectiles_.erase(it);
                }
            } else {
                ++it;
            }
        }
    }
    updateWeaponTrails(deltaTime);
}

// Death is not an interrupt: build 8606, Scholomance Dark Summoner killed
// (`.die`) 0.4 s into the CastKit of Summon Frail Skeleton 16531
// (SummonPet_Cast_Impact_Base, its rising sparks 0.3 s lives) while
// channelling Evocation 12051 (CycloneWater_State, smoke 3 s lives): cone,
// smoke and sparks all gone between two 15 Hz frames as the Death animation
// starts. An Evocation interrupted by moving leaves its smoke 0.8 s, and so
// does the interrupt arriving with the death (SMSG_SPELL_FAILURE first), so
// the death removes the rest. Sunshatter 45215's channel beam goes with them.
// Evidence: _experiments/20261119T1300Z.channel_end (evdie7_fine.jpg,
// bmdie7_sheet.jpg, go8_sheet.jpg for the same CastKit playing out alive).
void SpellVisualSystem::removeCasterStages(uint32_t attachInstanceId) {
    if (!attachInstanceId) return;
    stopPrecastSound(attachInstanceId);
    stopChannelSound(attachInstanceId);
    stopAllAuraSounds(attachInstanceId);
    activeAnimEventLoops_.erase(attachInstanceId);
    if (!m2Renderer_) {
        fieldChannels_.erase(attachInstanceId);
        heldChannelKits_.erase(attachInstanceId);
        unitChannelVisuals_.erase(attachInstanceId);
        activeChannelTiming_.erase(attachInstanceId);
        return;
    }
    for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end();) {
        if (it->attachInstanceId == attachInstanceId &&
            shouldRemoveAttachedSpellVisualOnDeath(it->auraVisualId != 0, it->decaying, it->deathPersistent)) {
            LOG_DEBUG("SpellVisual: unit died, effect instance ", it->instanceId, " removed");
            if (it->instanceId) m2Renderer_->removeInstance(it->instanceId);
            it = activeSpellVisuals_.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(castBeams_, [&](const CastBeam& beam) { return beam.start.instanceId == attachInstanceId; });
    std::erase_if(drainingCasterEffects_, [&](const DrainingEffect& effect) {
        if (effect.attachInstanceId != attachInstanceId) return false;
        m2Renderer_->removeInstance(effect.instanceId);
        return true;
    });
    fieldChannels_.erase(attachInstanceId);
    heldChannelKits_.erase(attachInstanceId);
    activeChannelTiming_.erase(attachInstanceId);
    if (unitChannelVisuals_.erase(attachInstanceId))
        applyCharacterProcedures(attachInstanceId);
    const size_t erasedTrails = std::erase_if(activeWeaponTrails_, [&](const ActiveUnitWeaponTrail& trail) {
        return trail.ownerInstanceId == attachInstanceId;
    });
    if (erasedTrails > 0 && activeWeaponTrails_.empty()) {
        m2Renderer_->setWeaponTrailStrips({});
    }
}

void SpellVisualSystem::clearUnitKitLight(uint32_t attachInstanceId) {
    if (!attachInstanceId) return;
    if (auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr) {
        characters->clearInstanceKitLight(attachInstanceId);
    }
}

void SpellVisualSystem::reapplyAuraKitLights(uint32_t attachInstanceId) {
    if (!attachInstanceId) return;
    clearUnitKitLight(attachInstanceId);
    const auto auras = unitAuraVisuals_.find(attachInstanceId);
    if (auras == unitAuraVisuals_.end()) return;
    for (uint32_t visual : auras->second.applied) {
        if (isAuraVisualSuppressed(attachInstanceId, visual)) continue;
        if (const auto kit = stateKits_.find(visual); kit != stateKits_.end() && kit->second) {
            startKitLight(kit->second, attachInstanceId);
        }
    }
}

void SpellVisualSystem::retireEffect(const SpellVisualInstance& effect) {
    if (!effect.instanceId) return;
    m2Renderer_->retireInstance(effect.instanceId);
    if (effect.attachInstanceId &&
        shouldRemoveAttachedSpellVisualOnDeath(effect.auraVisualId != 0, effect.decaying, effect.deathPersistent) &&
        m2Renderer_->hasInstance(effect.instanceId))
        drainingCasterEffects_.push_back({effect.attachInstanceId, effect.instanceId});
}

// As any kit's end: mesh and ribbons go, emitters stop, particles out live
// out. Build 8606, Scholomance Dark Summoner killed (`.die`) 7 s into Summon
// Frail Skeleton 16531 (precast kit 137: Summon_PreCast_Hand glows,
// SummonPet_Impact_Base circle): hand glows gone the next frame, circle and
// sparks fade within 0.3 s; WoWee played the 10 s precast out
// (_experiments/20261119T1300Z.channel_end, die1_kill.jpg).
void SpellVisualSystem::cancelPrecastVisuals(uint32_t attachInstanceId, uint32_t spellId) {
    if (!attachInstanceId) return;
    bool retiredAny = false;
    bool anyPrecastRemaining = false;
    if (m2Renderer_) {
        for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end(); ) {
            if (it->isPrecast && it->attachInstanceId == attachInstanceId) {
                if (precastMatchesCancellation(it->precastSpellId, spellId)) {
                    retireEffect(*it);
                    it = activeSpellVisuals_.erase(it);
                    retiredAny = true;
                    continue;
                }
                anyPrecastRemaining = true;
            }
            ++it;
        }
    }
    bool soundMatches = (spellId == 0);
    if (!soundMatches) {
        if (const auto spIt = activePrecastSpellIds_.find(attachInstanceId); spIt != activePrecastSpellIds_.end()) {
            soundMatches = precastMatchesCancellation(spIt->second, spellId);
        }
    }
    if (spellId == 0 || (retiredAny && !anyPrecastRemaining) || (soundMatches && !anyPrecastRemaining)) {
        stopPrecastSound(attachInstanceId);
    }
}

bool SpellVisualSystem::hasRecentImpactVisual(uint32_t attachInstanceId, uint32_t visualId) const {
    if (!attachInstanceId || !visualId) return false;
    const auto unitIt = recentUnitImpacts_.find(attachInstanceId);
    if (unitIt == recentUnitImpacts_.end()) return false;
    const auto visIt = unitIt->second.find(visualId);
    if (visIt == unitIt->second.end()) return false;
    return (beamClock_ - visIt->second) <= kRecentImpactDedupSeconds;
}

void SpellVisualSystem::transferUnitVisuals(uint32_t fromInstanceId, uint32_t toInstanceId) {
    if (!fromInstanceId || !toInstanceId || fromInstanceId == toInstanceId) return;
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    glm::vec3 newPos(0.0f);
    const bool havePos = characters && characters->getInstancePosition(toInstanceId, newPos);
    for (auto& visual : activeSpellVisuals_) {
        if (visual.attachInstanceId != fromInstanceId) continue;
        visual.attachInstanceId = toInstanceId;
        if (!characters || !m2Renderer_ || !visual.instanceId) continue;
        if (visual.attachmentId != 0) {
            glm::mat4 attachMat(1.0f);
            if (characters->getAttachmentTransform(toInstanceId, visual.attachmentId, attachMat)) {
                if (visual.orientWithAttachment)
                    m2Renderer_->setInstanceTransform(visual.instanceId,
                                                      glm::scale(attachMat, glm::vec3(visual.effectScale)));
                else
                    placeOnUnit(visual, characters, glm::vec3(attachMat[3]), attachmentScale(attachMat));
            } else if (!slotSkippedWhenAbsent(visual.attachmentId) && havePos) {
                visual.attachmentId = 0;
                placeOnUnit(visual, characters, newPos, 1.0f);
            }
        } else if (havePos) {
            placeOnUnit(visual, characters, newPos, 1.0f);
        }
    }
    for (auto& proj : physicalProjectiles_) {
        if (proj.targetInstanceId == fromInstanceId) {
            proj.targetInstanceId = toInstanceId;
        }
    }
    if (auto node = unitAuraVisuals_.extract(fromInstanceId)) {
        node.key() = toInstanceId;
        unitAuraVisuals_.erase(toInstanceId);
        unitAuraVisuals_.insert(std::move(node));
    }
    if (auto node = suppressedAuraVisuals_.extract(fromInstanceId)) {
        node.key() = toInstanceId;
        suppressedAuraVisuals_.erase(toInstanceId);
        suppressedAuraVisuals_.insert(std::move(node));
    }
    if (auto node = unitChannelVisuals_.extract(fromInstanceId)) {
        node.key() = toInstanceId;
        unitChannelVisuals_.erase(toInstanceId);
        unitChannelVisuals_.insert(std::move(node));
    }
    if (auto node = activeChannelTiming_.extract(fromInstanceId)) {
        node.key() = toInstanceId;
        activeChannelTiming_.erase(toInstanceId);
        activeChannelTiming_.insert(std::move(node));
    }
    if (auto node = activePrecastSounds_.extract(fromInstanceId)) {
        stopPrecastSound(toInstanceId);
        node.key() = toInstanceId;
        activePrecastSounds_.insert(std::move(node));
    }
    if (auto node = activePrecastSpellIds_.extract(fromInstanceId)) {
        node.key() = toInstanceId;
        activePrecastSpellIds_.erase(toInstanceId);
        activePrecastSpellIds_.insert(std::move(node));
    }
    if (auto node = activeChannelSounds_.extract(fromInstanceId)) {
        stopChannelSound(toInstanceId);
        node.key() = toInstanceId;
        activeChannelSounds_.insert(std::move(node));
    }
    if (auto node = activeAuraSounds_.extract(fromInstanceId)) {
        stopAllAuraSounds(toInstanceId);
        node.key() = toInstanceId;
        activeAuraSounds_.insert(std::move(node));
    }
    if (auto node = activeAnimEventLoops_.extract(fromInstanceId)) {
        node.key() = toInstanceId;
        activeAnimEventLoops_.erase(toInstanceId);
        activeAnimEventLoops_.insert(std::move(node));
    }
    if (auto node = fieldChannels_.extract(fromInstanceId)) {
        node.key() = toInstanceId;
        fieldChannels_.erase(toInstanceId);
        fieldChannels_.insert(std::move(node));
    }
    if (heldChannelKits_.erase(fromInstanceId)) heldChannelKits_.insert(toInstanceId);
    if (auto node = recentUnitImpacts_.extract(fromInstanceId)) {
        auto& dst = recentUnitImpacts_[toInstanceId];
        for (const auto& [vis, stamp] : node.mapped()) {
            auto [it, inserted] = dst.emplace(vis, stamp);
            if (!inserted) it->second = std::max(it->second, stamp);
        }
    }
    for (auto& draining : drainingCasterEffects_)
        if (draining.attachInstanceId == fromInstanceId) draining.attachInstanceId = toInstanceId;
    for (auto& beam : castBeams_) {
        if (beam.start.instanceId == fromInstanceId) beam.start.instanceId = toInstanceId;
        if (beam.end.instanceId == fromInstanceId) beam.end.instanceId = toInstanceId;
    }
    activeKitHeadOverride_.erase(fromInstanceId);
    activeKitHeadOverride_.erase(toInstanceId);
    syncedAuraInstances_.erase(fromInstanceId);
    syncedAuraInstances_.insert(toInstanceId);
    if (characters && characters->hasInstance(fromInstanceId)) {
        characters->setInstanceAuraStateAnimation(fromInstanceId, 0u);
    }
    if (characters) {
        characters->transferInstanceKitLight(fromInstanceId, toInstanceId);
    }
    applyCharacterProcedures(toInstanceId, /*immediateOpacity=*/true);
}

void SpellVisualSystem::reset() {
    activeKitHeadOverride_.clear();
    for (const auto& [inst, snd] : activePrecastSounds_) audio::AudioEngine::instance().stopSound(snd);
    for (const auto& [inst, snd] : activeChannelSounds_) audio::AudioEngine::instance().stopSound(snd);
    for (const auto& [inst, visMap] : activeAuraSounds_) {
        for (const auto& [vis, snd] : visMap) audio::AudioEngine::instance().stopSound(snd);
    }
    for (const auto& [key, snd] : activeAreaSounds_) audio::AudioEngine::instance().stopSound(snd);
    activePrecastSounds_.clear();
    activePrecastSpellIds_.clear();
    activeChannelSounds_.clear();
    activeAuraSounds_.clear();
    activeAreaSounds_.clear();
    activeAnimEventLoops_.clear();
    unitAuraVisuals_.clear();
    suppressedAuraVisuals_.clear();
    syncedAuraInstances_.clear();
    unitChannelVisuals_.clear();
    activeChannelTiming_.clear();
    recentUnitImpacts_.clear();
    beams_.clear();
    hopBeams_.clear();
    channelTargets_.clear();
    castBeams_.clear();
    fieldChannels_.clear();
    heldChannelKits_.clear();
    endedChannels_.clear();
    drainingCasterEffects_.clear();
    activeWeaponTrails_.clear();
    if (m2Renderer_) {
        m2Renderer_->setChainStrips({});
        m2Renderer_->setWeaponTrailStrips({});
    }
    // Clear lingering spell visual instances from the previous map/combat session.
    // Without this, old effects could remain visible after teleport or map change.
    for (auto& sv : activeSpellVisuals_) {
        if (m2Renderer_ && sv.instanceId) m2Renderer_->removeInstance(sv.instanceId);
    }
    activeSpellVisuals_.clear();
    for (const auto& missile : spellMissiles_) {
        if (missile.soundHandle != 0) audio::AudioEngine::instance().stopSound(missile.soundHandle);
        if (m2Renderer_ && missile.instanceId) m2Renderer_->removeInstance(missile.instanceId);
    }
    spellMissiles_.clear();
    for (const auto& projectile : physicalProjectiles_) {
        if (projectile.soundHandle != 0) audio::AudioEngine::instance().stopSound(projectile.soundHandle);
        if (renderer_ && renderer_->getCharacterRenderer())
            renderer_->getCharacterRenderer()->removeInstance(projectile.instanceId);
    }
    physicalProjectiles_.clear();
    for (const auto& [key, instances] : persistentAreas_) {
        if (m2Renderer_)
            for (uint32_t instanceId : instances) m2Renderer_->removeInstance(instanceId);
    }
    persistentAreas_.clear();
    activeAreaImpacts_.clear();
    persistentAreaMeta_.clear();
    persistentAreaOwner_.clear();
    pendingPersistentAreas_.clear();
    // Reset the negative cache so models that failed during asset loading can retry.
    spellVisualFailedModels_.clear();
}

} // namespace rendering
} // namespace wowee
