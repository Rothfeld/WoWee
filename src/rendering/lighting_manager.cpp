#include "core/local_time.hpp"
#include "game/game_utils.hpp"
#include "rendering/legacy_light_direction.hpp"
#include "rendering/sun_direction.hpp"
#include "rendering/lighting_manager.hpp"
#include "rendering/light_coords.hpp"
#include "rendering/light_band_block.hpp"
#include "rendering/light_volume_order.hpp"
#include <glm/gtc/constants.hpp>
#include <cassert>
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "core/logger.hpp"
#include <algorithm>
#include <cmath>
#include <ctime>

namespace wowee {
namespace rendering {


// WoW's Light.dbc stores time-of-day as half-minutes (0..2879).
// 24 hours × 60 minutes × 2 = 2880 half-minute ticks per day cycle.
constexpr uint16_t kHalfMinutesPerDay = 2880;
// Map whose default row (Light 1) lights maps that have no light of their own.
constexpr uint32_t kGlobalDefaultLightMap = 0;

LightingManager::LightingManager() {
    // Set fallback lighting (Elwynn Forest-ish outdoor daytime)
    fallbackParams_.ambientColor = glm::vec3(0.5f, 0.5f, 0.6f);
    fallbackParams_.diffuseColor = glm::vec3(1.0f, 0.95f, 0.85f);
    fallbackParams_.directionalDir = glm::normalize(glm::vec3(0.3f, -0.7f, 0.6f));
    fallbackParams_.fogColor = glm::vec3(0.6f, 0.7f, 0.85f);
    fallbackParams_.fogStart = 300.0f;
    fallbackParams_.fogEnd = 1500.0f;
    fallbackParams_.skyTopColor = glm::vec3(0.4f, 0.6f, 0.9f);
    fallbackParams_.skyMiddleColor = glm::vec3(0.6f, 0.75f, 0.95f);

    currentParams_ = fallbackParams_;
}

LightingManager::~LightingManager() {
}

bool LightingManager::initialize(pipeline::AssetManager* assetManager) {
    if (!assetManager) {
        LOG_ERROR("LightingManager::initialize: null AssetManager");
        return false;
    }


    // Load DBCs (non-fatal if missing, will use fallback lighting)
    loadLightDbc(assetManager);
    loadLightParamsDbc(assetManager);
    loadLightSkyboxDbc(assetManager);
    loadLightBandDbcs(assetManager);

    if (const char* overrideHours = std::getenv("WOWEE_TIME_OF_DAY_HOURS")) {
        char* end = nullptr;
        const float h = std::strtof(overrideHours, &end);
        if (end != overrideHours && std::isfinite(h)) {
            float wrapped = std::fmod(h, 24.0f);
            if (wrapped < 0.0f) wrapped += 24.0f;
            setTimeOfDay(wrapped / 24.0f);
            LOG_INFO("LightingManager: WOWEE_TIME_OF_DAY_HOURS override = ", wrapped, "h");
        }
    }

    initialized_ = true;
    LOG_INFO("LightingManager initialized: ", lightVolumesByMap_.size(), " maps with lighting");
    return true;
}

bool LightingManager::loadLightDbc(pipeline::AssetManager* assetManager) {
    auto dbcData = assetManager->readFile("DBFilesClient\\Light.dbc");
    if (dbcData.empty()) {
        LOG_WARNING("Light.dbc not found, using fallback lighting");
        return false;
    }

    auto dbc = std::make_unique<pipeline::DBCFile>();
    if (!dbc->load(dbcData)) {
        LOG_ERROR("Failed to load Light.dbc");
        return false;
    }

    uint32_t recordCount = dbc->getRecordCount();
    LOG_INFO("Loading Light.dbc: ", recordCount, " light volumes");

    // Parse light volumes
    // Light.dbc structure (WotLK 3.3.5a):
    // 0: uint32 ID
    // 1: uint32 MapID
    // 2-4: float X, Z, Y (note: z and y swapped!)
    // 5: float FalloffStart (inner radius)
    // 6: float FalloffEnd (outer radius)
    // 7: uint32 LightParamsID (clear weather)
    // 8: uint32 LightParamsID (underwater)
    // 9: uint32 LightParamsID (overcast/rain)
    // 10: uint32 LightParamsID (underwater during overcast/rain)
    // ... more params for death, phases, etc.

    const auto* activeLayout = pipeline::getActiveDBCLayout();
    const auto* lL = activeLayout ? activeLayout->getLayout("Light") : nullptr;

    for (uint32_t i = 0; i < recordCount; ++i) {
        LightVolume volume;
        volume.lightId = dbc->getUInt32(i, lL ? (*lL)["ID"] : 0);
        volume.mapId = dbc->getUInt32(i, lL ? (*lL)["MapID"] : 1);

        // Into world space: thirty-sixths of a yard on the tile grid's axes,
        // which are mirrored and swapped against the world's. Checked against
        // six zones whose world coordinates are known - Tirisfal, Undercity,
        // Stormwind, Ironforge, Westfall and Booty Bay - each of which lands
        // inside a volume only under this mapping.
        const float dbcX = dbc->getFloat(i, lL ? (*lL)["X"] : 2);
        const float dbcZ = dbc->getFloat(i, lL ? (*lL)["Z"] : 3);
        const float dbcY = dbc->getFloat(i, lL ? (*lL)["Y"] : 4);
        volume.position = lightPositionToWorld(dbcX, dbcY, dbcZ);

        volume.innerRadius =
            dbc->getFloat(i, lL ? (*lL)["InnerRadius"] : 5) / LIGHT_COORD_UNITS_PER_YARD;
        volume.outerRadius =
            dbc->getFloat(i, lL ? (*lL)["OuterRadius"] : 6) / LIGHT_COORD_UNITS_PER_YARD;

        // LightParams IDs for different conditions
        volume.lightParamsId = dbc->getUInt32(i, lL ? (*lL)["LightParamsID"] : 7);
        if (dbc->getFieldCount() > 9) {
            volume.lightParamsIdRain = dbc->getUInt32(i, lL ? (*lL)["LightParamsIDRain"] : 9);
        }
        if (dbc->getFieldCount() > 8) {
            volume.lightParamsIdUnderwater = dbc->getUInt32(i, lL ? (*lL)["LightParamsIDUnderwater"] : 8);
        }
        if (dbc->getFieldCount() > 10) {
            volume.lightParamsIdUnderwaterRain = dbc->getUInt32(i, 10);
        }

        if (dbc->getFieldCount() > 11) {
            volume.lightParamsIdDeath = dbc->getUInt32(i, 11);
        }
        // The map's default row sits at the origin. It is not a volume anything
        // is inside of; it fills what the volumes leave.
        if (isMapDefaultLight(dbcX, dbcY, dbcZ)) {
            volume.isMapDefault = true;
            [[maybe_unused]] const bool fresh = defaultVolumeByMap_.emplace(volume.mapId, volume).second;
            assert(fresh && "Light.dbc has two default rows for one map");
            continue;
        }
        // Add to map-specific list
        lightVolumesByMap_[volume.mapId].push_back(volume);
    }

    LOG_INFO("Loaded ", lightVolumesByMap_.size(), " maps with lighting volumes");
    return true;
}

bool LightingManager::loadLightParamsDbc(pipeline::AssetManager* assetManager) {
    auto dbcData = assetManager->readFile("DBFilesClient\\LightParams.dbc");
    if (dbcData.empty()) {
        LOG_WARNING("LightParams.dbc not found");
        return false;
    }

    auto dbc = std::make_unique<pipeline::DBCFile>();
    if (!dbc->load(dbcData)) {
        LOG_ERROR("Failed to load LightParams.dbc");
        return false;
    }

    uint32_t recordCount = dbc->getRecordCount();
    LOG_INFO("Loaded LightParams.dbc: ", recordCount, " profiles");

    // Create profile entries (will be populated by band loading)
    const auto* lpL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("LightParams") : nullptr;
    for (uint32_t i = 0; i < recordCount; ++i) {
        uint32_t paramId = dbc->getUInt32(i, lpL ? (*lpL)["LightParamsID"] : 0);
        LightParamsProfile profile;
        profile.lightParamsId = paramId;
        if (dbc->getFieldCount() >= 9)
            profile.glow = dbc->getFloat(i, 4);
        if (dbc->getFieldCount() >= 9)
            profile.riverAlpha = {dbc->getFloat(i, 5), dbc->getFloat(i, 6)};
        // Original TBC rows end with five floats: glow, river shallow/deep,
        // ocean shallow/deep. Field 3 is the cloud-type integer, not glow.
        if (dbc->getFieldCount() >= 9)
            profile.oceanAlpha = {dbc->getFloat(i, 7), dbc->getFloat(i, 8)};
        if (dbc->getFieldCount() > 2) {
            profile.lightSkyboxId = dbc->getUInt32(i, 2);
        }
        lightParamsProfiles_[paramId] = profile;
    }

    return true;
}

bool LightingManager::loadLightSkyboxDbc(pipeline::AssetManager* assetManager) {
    auto dbcData = assetManager->readFile("DBFilesClient\\LightSkybox.dbc");
    if (dbcData.empty()) {
        LOG_WARNING("LightSkybox.dbc not found");
        return false;
    }

    pipeline::DBCFile dbc;
    if (!dbc.load(dbcData) || dbc.getFieldCount() < 2) {
        LOG_ERROR("Failed to load LightSkybox.dbc");
        return false;
    }

    lightSkyboxPaths_.clear();
    lightSkyboxFlags_.clear();
    for (uint32_t i = 0; i < dbc.getRecordCount(); ++i) {
        const uint32_t id = dbc.getUInt32(i, 0);
        std::string path = dbc.getString(i, 1);
        const uint32_t flags = dbc.getFieldCount() > 2 ? dbc.getUInt32(i, 2) : 0u;
        if (id != 0 && !path.empty()) {
            lightSkyboxPaths_[id] = std::move(path);
            lightSkyboxFlags_[id] = flags;
        }
    }
    LOG_INFO("Loaded LightSkybox.dbc: ", lightSkyboxPaths_.size(), " model paths");
    return !lightSkyboxPaths_.empty();
}

bool LightingManager::loadLightBandDbcs(pipeline::AssetManager* assetManager) {
    // Load LightIntBand.dbc for RGB color curves (18 channels per LightParams)
    auto intBandData = assetManager->readFile("DBFilesClient\\LightIntBand.dbc");
    if (!intBandData.empty()) {
        auto dbc = std::make_unique<pipeline::DBCFile>();
        if (dbc->load(intBandData)) {
            LOG_INFO("Loaded LightIntBand.dbc: ", dbc->getRecordCount(), " color bands");

            // Parse int bands
            // Structure: ID, Entry (block index), NumValues, Time[16], Color[16]
            // Block index = LightParamsID * 18 + channel
            const auto* libL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("LightIntBand") : nullptr;
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                const uint32_t blockIndex =
                    dbc->getUInt32(i, libL ? (*libL)["BlockIndex"] : 0);
                const LightBandSlot slot =
                    lightBandSlot(blockIndex, LIGHT_INT_CHANNELS);
                if (!slot.valid) continue;

                auto it = lightParamsProfiles_.find(slot.lightParamsId);
                if (it == lightParamsProfiles_.end()) continue;

                const uint32_t channelIndex = slot.channel;
                if (channelIndex >= LightParamsProfile::COLOR_CHANNEL_COUNT) continue;

                ColorBand& band = it->second.colorBands[channelIndex];
                band.numKeyframes = sanitizeBandKeyframeCount(
                    dbc->getUInt32(i, libL ? (*libL)["NumKeyframes"] : 1));

                // Read time keys (field 3-18) - stored as uint16 half-minutes
                uint32_t timeKeyBase = libL ? (*libL)["TimeKey0"] : 2;
                for (uint8_t k = 0; k < band.numKeyframes && k < 16; ++k) {
                    uint32_t timeValue = dbc->getUInt32(i, timeKeyBase + k);
                    band.times[k] = static_cast<uint16_t>(timeValue % kHalfMinutesPerDay);  // Clamp to valid range
                }

                // Read color values (field 19-34) - stored as BGRA packed uint32
                uint32_t valueBase = libL ? (*libL)["Value0"] : 18;
                for (uint8_t k = 0; k < band.numKeyframes && k < 16; ++k) {
                    uint32_t colorBGRA = dbc->getUInt32(i, valueBase + k);
                    band.colors[k] = dbcColorToVec3(colorBGRA);
                }
                sortBandKeys(band, band.colors);
            }
        }
    }

    // Load LightFloatBand.dbc for fog/intensity curves (6 channels per LightParams)
    auto floatBandData = assetManager->readFile("DBFilesClient\\LightFloatBand.dbc");
    if (!floatBandData.empty()) {
        auto dbc = std::make_unique<pipeline::DBCFile>();
        if (dbc->load(floatBandData)) {
            LOG_INFO("Loaded LightFloatBand.dbc: ", dbc->getRecordCount(), " float bands");

            // Parse float bands
            // Structure: ID, Entry (block index), NumValues, Time[16], Value[16]
            // Block index = LightParamsID * 6 + channel
            const auto* lfbL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("LightFloatBand") : nullptr;
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                const uint32_t blockIndex =
                    dbc->getUInt32(i, lfbL ? (*lfbL)["BlockIndex"] : 0);
                const LightBandSlot slot =
                    lightBandSlot(blockIndex, LIGHT_FLOAT_CHANNELS);
                if (!slot.valid) continue;

                auto it = lightParamsProfiles_.find(slot.lightParamsId);
                if (it == lightParamsProfiles_.end()) continue;

                const uint32_t channelIndex = slot.channel;
                if (channelIndex >= LightParamsProfile::FLOAT_CHANNEL_COUNT) continue;

                FloatBand& band = it->second.floatBands[channelIndex];
                band.numKeyframes = sanitizeBandKeyframeCount(
                    dbc->getUInt32(i, lfbL ? (*lfbL)["NumKeyframes"] : 1));

                // Read time keys (field 3-18)
                uint32_t timeKeyBase = lfbL ? (*lfbL)["TimeKey0"] : 2;
                for (uint8_t k = 0; k < band.numKeyframes && k < 16; ++k) {
                    uint32_t timeValue = dbc->getUInt32(i, timeKeyBase + k);
                    band.times[k] = static_cast<uint16_t>(timeValue % kHalfMinutesPerDay);  // Clamp to valid range
                }

                // Read float values (field 19-34)
                uint32_t valueBase = lfbL ? (*lfbL)["Value0"] : 18;
                for (uint8_t k = 0; k < band.numKeyframes && k < 16; ++k) {
                    band.values[k] = dbc->getFloat(i, valueBase + k);
                }
                sortBandKeys(band, band.values);
            }
        }
    }

    LOG_INFO("Loaded bands for ", lightParamsProfiles_.size(), " LightParams profiles");
    return true;
}

void LightingManager::update(const glm::vec3& playerPos, uint32_t mapId, uint32_t zoneId,
                              float gameTime,
                              bool isRaining, bool isUnderwater, bool isGhost) {
    updateWithStormWeight(playerPos, mapId, zoneId, gameTime,
                          isRaining ? 1.0f : 0.0f,
                          isUnderwater ? SubmergedLiquid::Water : SubmergedLiquid::None,
                          isGhost);
}

void LightingManager::updateWithStormWeight(const glm::vec3& playerPos, uint32_t mapId, uint32_t zoneId,
                                            float gameTime, float stormWeight,
                                            SubmergedLiquid submerged, bool isGhost) {
    if (!initialized_) return;
    const float clampedStorm = glm::clamp(stormWeight, 0.0f, 1.0f);

    // Update time
    if (!manualTime_) {
        if (gameTime >= 0.0f) {
            // Server-sent game time, in hours since midnight. It was being
            // divided by 86400 as though it were seconds, against a field that
            // held a raw packed bitfield - so the sky's clock was a number with
            // no relation to the hour, and it looked plausible because any
            // value lands somewhere in the day.
            timeOfDay_ = std::fmod(gameTime / 24.0f, 1.0f);  // 0.0-1.0
        } else {
            // Fallback: use real time for day/night cycle
            std::time_t now = std::time(nullptr);
            const std::tm localTime = core::localTime(now);
            float secondsSinceMidnight = localTime.tm_hour * 3600.0f +
                                          localTime.tm_min * 60.0f +
                                          localTime.tm_sec;
            timeOfDay_ = secondsSinceMidnight / 86400.0f;  // 0.0-1.0
        }
    }
    // else: manualTime_ is set, use timeOfDay_ as-is

    // The sky is sampled at the world clock everywhere. Duskwood's dark
    // sky is its own Light row (Light 15, params 14: noon sky top 0,23,33),
    // not a pinned hour.
    visualTimeOfDayHours_ = timeOfDay_ * 24.0f;

    // Convert visual time to half-minutes (WoW DBC format: 0-2879).
    const float visualDayFraction = visualTimeOfDayHours_ / 24.0f;
    uint16_t timeHalfMinutes = static_cast<uint16_t>(visualDayFraction * static_cast<float>(kHalfMinutesPerDay)) % kHalfMinutesPerDay;

    // Update player position and map
    currentPlayerPos_ = playerPos;

    // Find light volumes for blending; retain unlayered spatial candidates so
    // inner volumes with lightSkyboxId == 0 (e.g. Netherstorm Eco-Domes LP 552
    // and Manaforges LP 520 inside Light 502, Netherweb Ridge LP 565 inside
    // Light 742, Blade's Edge groves LP 554 inside Light 455) inherit the
    // enclosing volume's skybox instead of blanking it out.
    std::vector<WeightedVolume> skyCandidates;
    activeVolumes_ = findLightVolumes(playerPos, mapId, defaultVolumeWeight_, &skyCandidates);
    const auto defaultIt = defaultVolumeByMap_.find(mapId);
    const LightVolume* defaultVolume =
        defaultIt != defaultVolumeByMap_.end() ? &defaultIt->second : nullptr;
    // Where the map has no default row and no positioned row reaches the
    // player, 2.4.3 lights with Light 1, the default row of map 0. Hyjal
    // (534) has no Light row at all: native shows it at night at 21:47 with
    // Light 1's night sky (sky top (21,28,52) against params 12's
    // (24,30,54)) and river colour, where WoWee showed its built-in day.
    // The other maps without rows are WMO interiors and the two Outland
    // arenas. Evidence: _experiments/20261118T214906Z.hyjal_sky/.
    if (!defaultVolume && activeVolumes_.empty()) {
        const auto globalIt = defaultVolumeByMap_.find(kGlobalDefaultLightMap);
        if (globalIt != defaultVolumeByMap_.end()) {
            defaultVolume = &globalIt->second;
            defaultVolumeWeight_ = 1.0f;
            if (mapId != loggedNoLightMapId_) {
                loggedNoLightMapId_ = mapId;
                LOG_INFO("Light.dbc has no light for map ", mapId,
                         " at the player and no default row; using Light ",
                         defaultVolume->lightId, " (map ", kGlobalDefaultLightMap, " default)");
            }
        }
    }

    // Smoothing by real time. This assumed sixty frames a second, so on a
    // display running at a hundred and twenty every blend below ran twice as
    // fast, and at thirty half as fast.
    const auto now = std::chrono::steady_clock::now();
    float deltaTime = 0.016f;
    if (lastUpdate_.time_since_epoch().count() != 0) {
        deltaTime = std::clamp(std::chrono::duration<float>(now - lastUpdate_).count(),
                               0.0f, 0.25f);
    }
    lastUpdate_ = now;
    const float blendFactor = 1.0f - std::exp(-deltaTime * 5.0f);

    // Which sky models are overhead, and how much of each.
    //
    // One model was chosen and held until the player left its zone's
    // falloff, then swapped for the next in a single frame - while the sky
    // colours had been blending across that same falloff all along. So at a
    // border the old zone's sky sat over colours already most of the way to
    // the new one: Hellfire's nebula stops at a line of longitude, and past it
    // the sky behind was already Terokkar's pale blue, a hard edge down the
    // middle of the screen. Then it popped.
    //
    // Each skybox-bearing volume layers over wider skybox-bearing volumes by
    // its spatial falloff, while inner volumes with lightSkyboxId == 0 remain
    // transparent to skybox selection so enclosing zone skyboxes stay visible.
    std::vector<SkyParamsIdShare> skyDomeParamShares;
    {
        auto skyboxIdForParams = [&](uint32_t paramsId) -> uint32_t {
            const auto profileIt = lightParamsProfiles_.find(paramsId);
            if (profileIt == lightParamsProfiles_.end() ||
                profileIt->second.lightSkyboxId == 0) {
                return 0;
            }
            const auto skyIt = lightSkyboxPaths_.find(profileIt->second.lightSkyboxId);
            if (skyIt == lightSkyboxPaths_.end() || skyIt->second.empty()) {
                return 0;
            }
            return profileIt->second.lightSkyboxId;
        };

        std::vector<SkyVolumeCandidate> skyVolumes;
        skyVolumes.reserve(skyCandidates.size());
        for (const auto& wv : skyCandidates) {
            const uint32_t clearId = selectLightParamsId(wv.volume, false, submerged, isGhost);
            const uint32_t stormId = selectLightParamsId(wv.volume, true, submerged, isGhost);
            skyVolumes.push_back({
                .falloff = wv.weight,
                .clearSkyboxId = skyboxIdForParams(clearId),
                .stormSkyboxId = skyboxIdForParams(stormId),
                .clearParamsId = clearId,
                .stormParamsId = stormId,
            });
        }
        const uint32_t defClearParams = defaultVolume
            ? selectLightParamsId(defaultVolume, false, submerged, isGhost)
            : 0;
        const uint32_t defStormParams = defaultVolume
            ? selectLightParamsId(defaultVolume, true, submerged, isGhost)
            : 0;
        const uint32_t defClearSky = skyboxIdForParams(defClearParams);
        const uint32_t defStormSky = skyboxIdForParams(defStormParams);

        const auto skyShares = layerLightSkyboxWeights(
            skyVolumes, clampedStorm, defClearSky, defStormSky,
            defaultVolume != nullptr,
            defClearParams, defStormParams, &skyDomeParamShares);

        struct SkyTargetEntry {
            std::string path;
            float weight = 0.0f;
            uint32_t flags = 0;
        };
        std::vector<SkyTargetEntry> target;
        for (const auto& share : skyShares) {
            const auto skyIt = lightSkyboxPaths_.find(share.skyboxId);
            if (skyIt == lightSkyboxPaths_.end() || skyIt->second.empty()) continue;
            const auto flagIt = lightSkyboxFlags_.find(share.skyboxId);
            const uint32_t flags = (flagIt != lightSkyboxFlags_.end()) ? flagIt->second : 0u;
            auto t = std::find_if(target.begin(), target.end(),
                                  [&](const SkyTargetEntry& e) { return e.path == skyIt->second; });
            if (t == target.end()) {
                target.push_back({.path = skyIt->second, .weight = share.weight, .flags = flags});
            } else {
                t->weight += share.weight;
                t->flags |= flags;
            }
        }
        auto targetFor = [&](const std::string& path) {
            for (const auto& e : target) if (e.path == path) return e.weight;
            return 0.0f;
        };
        for (auto& layer : skyboxLayers_) {
            layer.weight += (targetFor(layer.path) - layer.weight) * blendFactor;
        }
        for (const auto& entry : target) {
            auto existing = std::find_if(skyboxLayers_.begin(), skyboxLayers_.end(),
                                         [&](const SkyboxLayer& l) { return l.path == entry.path; });
            if (existing == skyboxLayers_.end()) {
                skyboxLayers_.push_back({.path = entry.path,
                                         .weight = entry.weight * blendFactor,
                                         .flags = entry.flags});
            } else {
                existing->flags = entry.flags;
            }
        }
        // Gone once faded out and not wanted - never while it is still wanted,
        // so a model is not dropped and reloaded on its way in.
        std::erase_if(skyboxLayers_, [&](const SkyboxLayer& l) {
            return l.weight < 0.005f && targetFor(l.path) <= 0.0f;
        });
        std::sort(skyboxLayers_.begin(), skyboxLayers_.end(),
                  [](const SkyboxLayer& a, const SkyboxLayer& b) { return a.weight > b.weight; });
    }

    // Sample and blend lighting
    LightingParams newParams;

    // Interiors are lit by their WMO (MOHD ambient, MOCV, wmo.frag's
    // interior path) and fogged by its MFOG; the scene parameters here stay
    // Light.dbc's. There used to be a fixed grey indoor set behind a flag no
    // caller ever set.
    if (!activeVolumes_.empty() || defaultVolume) {
        // Outdoor with DBC lighting - blend multiple volumes
        // Default member initializers are fallback lighting, not a zero blend.
        newParams.ambientColor = glm::vec3(0.0f);
        newParams.diffuseColor = glm::vec3(0.0f);
        newParams.specularColor = glm::vec3(0.0f);
        newParams.fogColor = glm::vec3(0.0f);
        newParams.skyTopColor = glm::vec3(0.0f);
        newParams.skyMiddleColor = glm::vec3(0.0f);
        newParams.skyBand1Color = glm::vec3(0.0f);
        newParams.skyBand2Color = glm::vec3(0.0f);
        newParams.skySmogColor = glm::vec3(0.0f);
        newParams.cloudColor = glm::vec3(0.0f);
        newParams.cloudEmissiveColor = glm::vec3(0.0f);
        newParams.cloudLayer2Color = glm::vec3(0.0f);
        newParams.cloudLayer2Weight = 0.0f;
        newParams.fogStart = newParams.fogEnd = newParams.fogDensity = 0.0f;
        newParams.celestialGlowThrough = 0.0f;
        newParams.cloudDensity = newParams.horizonGlow = 0.0f;
        newParams.skyDomeWeight = 0.0f;
        newParams.riverAlpha = glm::vec2(0.0f);
        newParams.oceanAlpha = glm::vec2(0.0f);
        newParams.riverShallowColor = glm::vec3(0.0f);
        newParams.riverDeepColor = glm::vec3(0.0f);
        newParams.oceanShallowColor = glm::vec3(0.0f);
        newParams.oceanDeepColor = glm::vec3(0.0f);
        newParams.glow = 0.0f;
        glm::vec3 blendedDir(0.0f);  // Accumulate weighted directions

        // Every row with a share (layerLightWeights); the shares and the
        // default row's sum to one.
        std::vector<WeightedVolume> blend = activeVolumes_;
        if (defaultVolume && defaultVolumeWeight_ > 0.0f)
            blend.push_back({.volume = defaultVolume, .weight = defaultVolumeWeight_});
        auto accumulateSample = [&](uint32_t paramsId, float share) {
            if (share <= 0.0f) return;
            auto it = lightParamsProfiles_.find(paramsId);
            if (it == lightParamsProfiles_.end()) return;
            LightingParams params = sampleLightParams(&it->second, timeHalfMinutes);
            newParams.riverAlpha += params.riverAlpha * share;
            newParams.oceanAlpha += params.oceanAlpha * share;
            newParams.riverShallowColor += params.riverShallowColor * share;
            newParams.riverDeepColor += params.riverDeepColor * share;
            newParams.oceanShallowColor += params.oceanShallowColor * share;
            newParams.oceanDeepColor += params.oceanDeepColor * share;
            newParams.glow += params.glow * share;
            newParams.ambientColor += params.ambientColor * share;
            newParams.diffuseColor += params.diffuseColor * share;
            newParams.specularColor += params.specularColor * share;
            newParams.fogColor += params.fogColor * share;
            newParams.skyTopColor += params.skyTopColor * share;
            newParams.skyMiddleColor += params.skyMiddleColor * share;
            newParams.skyBand1Color += params.skyBand1Color * share;
            newParams.skyBand2Color += params.skyBand2Color * share;
            newParams.skySmogColor += params.skySmogColor * share;
            newParams.cloudColor += params.cloudColor * share;
            newParams.cloudEmissiveColor += params.cloudEmissiveColor * share;
            newParams.cloudLayer2Color += params.cloudLayer2Color * share;
            newParams.cloudLayer2Weight += params.cloudLayer2Weight * share;
            newParams.fogStart += params.fogStart * share;
            newParams.fogEnd += params.fogEnd * share;
            newParams.fogDensity += params.fogDensity * share;
            newParams.celestialGlowThrough += params.celestialGlowThrough * share;
            newParams.cloudDensity += params.cloudDensity * share;
            newParams.skyDomeWeight += params.skyDomeWeight * share;
            newParams.horizonGlow += params.horizonGlow * share;
            blendedDir += params.directionalDir * share;
        };
        for (const auto& wv : blend) {
            const uint32_t clearId = selectLightParamsId(wv.volume, false, submerged, isGhost);
            const uint32_t stormId = selectLightParamsId(wv.volume, true, submerged, isGhost);
            if (clearId == stormId || clampedStorm <= 0.001f) {
                accumulateSample(clearId, wv.weight);
            } else if (clampedStorm >= 0.999f) {
                accumulateSample(stormId, wv.weight);
            } else {
                accumulateSample(clearId, wv.weight * (1.0f - clampedStorm));
                accumulateSample(stormId, wv.weight * clampedStorm);
            }
        }

        // Normalize blended direction
        float blendedDirLenSq = glm::dot(blendedDir, blendedDir);
        if (blendedDirLenSq > 1e-6f) {
            newParams.directionalDir = blendedDir * glm::inversesqrt(blendedDirLenSq);
        } else {
            // Fallback if all directions cancelled out
            newParams.directionalDir = glm::vec3(0.3f, -0.7f, 0.6f);
        }

        // When an enclosing volume supplies a LightSkybox M2 while an inner
        // volume has lightSkyboxId == 0 (e.g. Stormspire LP 552 or Manaforge
        // LP 520 inside Netherstorm LP 508, Netherweb Ridge LP 565 inside
        // Bone Wastes LP 500), TBC 2.4.3 keeps the sky dome gradient paired
        // with the skybox-bearing LightParams so cloned daytime blue/olive/gold
        // sky bands on ground-only sub-volumes never bleed through cloud gaps.
        if (!skyDomeParamShares.empty()) {
            float skyCov = 0.0f;
            float skyDomeW = 0.0f;
            glm::vec3 skyTop(0.0f), skyMid(0.0f), skyB1(0.0f), skyB2(0.0f), skySmog(0.0f);
            for (const auto& sp : skyDomeParamShares) {
                const auto it = lightParamsProfiles_.find(sp.paramsId);
                if (it == lightParamsProfiles_.end()) continue;
                const LightingParams p = sampleLightParams(&it->second, timeHalfMinutes);
                skyTop  += p.skyTopColor * sp.weight;
                skyMid  += p.skyMiddleColor * sp.weight;
                skyB1   += p.skyBand1Color * sp.weight;
                skyB2   += p.skyBand2Color * sp.weight;
                skySmog += p.skySmogColor * sp.weight;
                skyDomeW += p.skyDomeWeight * sp.weight;
                skyCov  += sp.weight;
            }
            skyCov = glm::clamp(skyCov, 0.0f, 1.0f);
            if (skyCov >= 0.999f) {
                newParams.skyTopColor = skyTop;
                newParams.skyMiddleColor = skyMid;
                newParams.skyBand1Color = skyB1;
                newParams.skyBand2Color = skyB2;
                newParams.skySmogColor = skySmog;
                newParams.skyDomeWeight = skyDomeW;
            } else if (skyCov > 0.0f) {
                // Across a zone border into a non-skybox zone (e.g. Hellfire ->
                // Terokkar), fill the uncovered (1 - skyCov) fraction from the
                // non-skybox volumes so neither side is double-counted.
                float nonSkyTotal = 0.0f;
                float nsDomeW = 0.0f;
                glm::vec3 nsTop(0.0f), nsMid(0.0f), nsB1(0.0f), nsB2(0.0f), nsSmog(0.0f);
                auto accumNonSky = [&](uint32_t paramsId, float share) {
                    if (share <= 0.0f) return;
                    const auto it = lightParamsProfiles_.find(paramsId);
                    if (it == lightParamsProfiles_.end() || it->second.lightSkyboxId != 0) return;
                    const LightingParams p = sampleLightParams(&it->second, timeHalfMinutes);
                    nsTop  += p.skyTopColor * share;
                    nsMid  += p.skyMiddleColor * share;
                    nsB1   += p.skyBand1Color * share;
                    nsB2   += p.skyBand2Color * share;
                    nsSmog += p.skySmogColor * share;
                    nsDomeW += p.skyDomeWeight * share;
                    nonSkyTotal += share;
                };
                for (const auto& wv : blend) {
                    const uint32_t clearId = selectLightParamsId(wv.volume, false, submerged, isGhost);
                    const uint32_t stormId = selectLightParamsId(wv.volume, true, submerged, isGhost);
                    if (clearId == stormId || clampedStorm <= 0.001f) {
                        accumNonSky(clearId, wv.weight);
                    } else if (clampedStorm >= 0.999f) {
                        accumNonSky(stormId, wv.weight);
                    } else {
                        accumNonSky(clearId, wv.weight * (1.0f - clampedStorm));
                        accumNonSky(stormId, wv.weight * clampedStorm);
                    }
                }
                const float rem = 1.0f - skyCov;
                if (nonSkyTotal > 1e-5f) {
                    const float inv = rem / nonSkyTotal;
                    newParams.skyTopColor = skyTop + nsTop * inv;
                    newParams.skyMiddleColor = skyMid + nsMid * inv;
                    newParams.skyBand1Color = skyB1 + nsB1 * inv;
                    newParams.skyBand2Color = skyB2 + nsB2 * inv;
                    newParams.skySmogColor = skySmog + nsSmog * inv;
                    newParams.skyDomeWeight = skyDomeW + nsDomeW * inv;
                } else {
                    newParams.skyTopColor = skyTop + newParams.skyTopColor * rem;
                    newParams.skyMiddleColor = skyMid + newParams.skyMiddleColor * rem;
                    newParams.skyBand1Color = skyB1 + newParams.skyBand1Color * rem;
                    newParams.skyBand2Color = skyB2 + newParams.skyBand2Color * rem;
                    newParams.skySmogColor = skySmog + newParams.skySmogColor * rem;
                    newParams.skyDomeWeight = skyDomeW + newParams.skyDomeWeight * rem;
                }
            }
        }
    } else {
        // Light.dbc has no default row for map 0 either, which the 2.4.3
        // file always has: it failed to load. Said once per map, because
        // the colours below are WoWee's own and not authored.
        if (mapId != loggedNoLightMapId_) {
            loggedNoLightMapId_ = mapId;
            LOG_WARNING("Light.dbc has no light for map ", mapId,
                        " and no map ", kGlobalDefaultLightMap, " default row; using built-in lighting");
        }
        newParams = fallbackParams_;

        // Animate sun direction
        newParams.directionalDir = sunLightDirectionForDayFraction(timeOfDay_);

        // Time-of-day color adjustments
        if (timeOfDay_ < 0.25f || timeOfDay_ > 0.75f) {
            // Night: darker, bluer
            float nightness = (timeOfDay_ < 0.25f) ? (0.25f - timeOfDay_) * 4.0f
                                                    : (timeOfDay_ - 0.75f) * 4.0f;
            newParams.ambientColor *= (0.3f + 0.7f * (1.0f - nightness));
            newParams.diffuseColor *= (0.2f + 0.8f * (1.0f - nightness));
            newParams.ambientColor.b += nightness * 0.1f;
        }
    }

    // Fog toward the colour of the sky it is seen against.
    //
    // The fog colour comes from LightParams alone, so it has no relation to
    // what is behind it. In a zone whose sky is dark - Hellfire's purple, the
    // Plaguelands, anywhere at night - terrain faded to a pale grey that the
    // sky never reaches, and the horizon read as a bright band laid over a
    // dark background rather than distance.
    //
    // The horizon colour is skyMiddleColor: that is the band the far terrain
    // actually sits in front of, and mixing toward it makes distant ground
    // approach what is behind it from any angle. The DBC's own colour is kept
    // as the other end, because it carries the zone's authored tint and a fog
    // that is purely sky has no colour of its own at all.
    //
    // The amount is a setting rather than a constant, because how much haze a
    // zone should have is taste and the right value is not the same at noon in
    // Elwynn as at night in Hellfire. Zero is the old behaviour exactly.
    resolveEffectiveOutdoorFog(newParams.fogColor, newParams.skyMiddleColor,
                               newParams.fogStart, newParams.fogEnd,
                               viewDistance_, fogSkyBlend_, fogStrength_,
                               submerged, game::isActiveExpansion("tbc"));

    // Preserve authored light intensities. Clamping belongs after lighting is
    // multiplied by surface albedo; normalizing ambient + diffuse darkens it.

    // What the sky is being told, whenever it changes.
    //
    // Three separate boundary faults have been fixed behind a report of the
    // sky changing brightness as the player walks, and it is still reported.
    // Guessing at a fourth is worth less than one line saying which input
    // moved: the visual hour, the zone, the sky model, the volumes being
    // blended, or none of them - which would put it past this file entirely.
    //
    // Only on a change, so standing still is silent and a walk prints one line
    // per event rather than one per frame. INFO, so it costs nothing until
    // somebody asks for it with WOWEE_LOG_LEVEL=info.
    {
        const float skyLuma = 0.2126f * newParams.skyTopColor.r +
                              0.7152f * newParams.skyTopColor.g +
                              0.0722f * newParams.skyTopColor.b;
        const std::string topSkybox = skyboxLayers_.empty() ? std::string() : skyboxLayers_.front().path;
        uint32_t firstVolume = 0, secondVolume = 0;
        if (!activeVolumes_.empty()) firstVolume = activeVolumes_[0].volume->lightId;
        if (activeVolumes_.size() > 1) secondVolume = activeVolumes_[1].volume->lightId;
        const bool changed =
            zoneId != diagZoneId_ || topSkybox != diagSkyboxPath_ ||
            firstVolume != diagFirstVolume_ || secondVolume != diagSecondVolume_ ||
            std::abs(visualTimeOfDayHours_ - diagVisualHours_) > 0.02f ||
            std::abs(skyLuma - diagSkyLuma_) > 0.01f;
        // Rate-limited as well as change-gated, because a change is not rare:
        // walking through the falloff between two volumes moves the target
        // luminance every frame, and a formatted write per frame is what this
        // whole investigation turned out to be about. Half a second is fast
        // enough to see what is oscillating and slow enough to cost nothing.
        ++diagCallsSinceLog_;
        if (changed && diagCallsSinceLog_ >= 30) {
            diagCallsSinceLog_ = 0;
            LOG_INFO("sky: zone=", zoneId, " hour=", visualTimeOfDayHours_,
                     " skyLuma=", skyLuma, " volumes=", firstVolume, "/", secondVolume,
                     " inRange=", activeVolumes_.size(),
                     " skybox=", topSkybox.empty() ? "-" : topSkybox);
            diagZoneId_ = zoneId;
            diagSkyboxPath_ = topSkybox;
            diagFirstVolume_ = firstVolume;
            diagSecondVolume_ = secondVolume;
            diagVisualHours_ = visualTimeOfDayHours_;
            diagSkyLuma_ = skyLuma;
        }
    }

    // Smooth temporal blending to avoid snapping (5.0 = blend rate); see
    // blendFactor above.

    currentParams_.riverAlpha = glm::mix(currentParams_.riverAlpha, newParams.riverAlpha, blendFactor);
    currentParams_.oceanAlpha = glm::mix(currentParams_.oceanAlpha, newParams.oceanAlpha, blendFactor);
    currentParams_.riverShallowColor = glm::mix(currentParams_.riverShallowColor, newParams.riverShallowColor, blendFactor);
    currentParams_.riverDeepColor = glm::mix(currentParams_.riverDeepColor, newParams.riverDeepColor, blendFactor);
    currentParams_.oceanShallowColor = glm::mix(currentParams_.oceanShallowColor, newParams.oceanShallowColor, blendFactor);
    currentParams_.oceanDeepColor = glm::mix(currentParams_.oceanDeepColor, newParams.oceanDeepColor, blendFactor);
    currentParams_.glow = glm::mix(currentParams_.glow, newParams.glow, blendFactor);
    currentParams_.ambientColor = glm::mix(currentParams_.ambientColor, newParams.ambientColor, blendFactor);
    currentParams_.diffuseColor = glm::mix(currentParams_.diffuseColor, newParams.diffuseColor, blendFactor);
    currentParams_.specularColor = glm::mix(currentParams_.specularColor, newParams.specularColor, blendFactor);
    currentParams_.fogColor = glm::mix(currentParams_.fogColor, newParams.fogColor, blendFactor);
    currentParams_.skyTopColor = glm::mix(currentParams_.skyTopColor, newParams.skyTopColor, blendFactor);
    currentParams_.skyMiddleColor = glm::mix(currentParams_.skyMiddleColor, newParams.skyMiddleColor, blendFactor);
    currentParams_.skyBand1Color = glm::mix(currentParams_.skyBand1Color, newParams.skyBand1Color, blendFactor);
    currentParams_.skyBand2Color = glm::mix(currentParams_.skyBand2Color, newParams.skyBand2Color, blendFactor);
    currentParams_.skySmogColor = glm::mix(currentParams_.skySmogColor, newParams.skySmogColor, blendFactor);
    currentParams_.cloudColor = glm::mix(currentParams_.cloudColor, newParams.cloudColor, blendFactor);
    currentParams_.cloudEmissiveColor = glm::mix(currentParams_.cloudEmissiveColor, newParams.cloudEmissiveColor, blendFactor);
    currentParams_.cloudLayer2Color = glm::mix(currentParams_.cloudLayer2Color, newParams.cloudLayer2Color, blendFactor);
    currentParams_.cloudLayer2Weight = glm::mix(currentParams_.cloudLayer2Weight, newParams.cloudLayer2Weight, blendFactor);
    currentParams_.fogStart = glm::mix(currentParams_.fogStart, newParams.fogStart, blendFactor);
    currentParams_.fogEnd = glm::mix(currentParams_.fogEnd, newParams.fogEnd, blendFactor);
    currentParams_.fogDensity = glm::mix(currentParams_.fogDensity, newParams.fogDensity, blendFactor);
    currentParams_.celestialGlowThrough = glm::mix(currentParams_.celestialGlowThrough, newParams.celestialGlowThrough, blendFactor);
    currentParams_.cloudDensity = glm::mix(currentParams_.cloudDensity, newParams.cloudDensity, blendFactor);
    currentParams_.skyDomeWeight = glm::mix(currentParams_.skyDomeWeight, newParams.skyDomeWeight, blendFactor);
    currentParams_.horizonGlow = glm::mix(currentParams_.horizonGlow, newParams.horizonGlow, blendFactor);
    currentParams_.directionalDir = glm::normalize(glm::mix(currentParams_.directionalDir, newParams.directionalDir, blendFactor));
}

std::vector<LightingManager::WeightedVolume> LightingManager::findLightVolumes(
        const glm::vec3& playerPos, uint32_t mapId,
        float& defaultWeight,
        std::vector<WeightedVolume>* rawCandidates) const {
    if (rawCandidates) rawCandidates->clear();
    const bool mapHasDefault = defaultVolumeByMap_.count(mapId) != 0;
    defaultWeight = mapHasDefault ? 1.0f : 0.0f;
    auto it = lightVolumesByMap_.find(mapId);
    if (it == lightVolumesByMap_.end()) {
        return {};
    }

    const std::vector<LightVolume>& volumes = it->second;
    if (volumes.empty()) {
        return {};
    }

    // Collect all volumes with weight > 0
    std::vector<WeightedVolume> weighted;
    weighted.reserve(volumes.size());

    for (const auto& volume : volumes) {
        glm::vec3 toPlayer = playerPos - volume.position;
        float distSq = glm::dot(toPlayer, toPlayer);

        const float weight =
            lightVolumeFalloff(std::sqrt(distSq), volume.innerRadius, volume.outerRadius);

        if (weight > 0.0f) {
            weighted.push_back({.volume = &volume, .weight = weight});
        }
    }

    if (weighted.empty()) {
        return {};
    }

    // Each row is laid over the wider ones under it (layerLightWeights), so
    // they are taken most specific first: smallest outer radius, then id.
    std::sort(weighted.begin(), weighted.end(), [](const WeightedVolume& a, const WeightedVolume& b) {
        if (a.volume->outerRadius != b.volume->outerRadius)
            return a.volume->outerRadius < b.volume->outerRadius;
        return a.volume->lightId < b.volume->lightId;
    });
    if (rawCandidates) *rawCandidates = weighted;
    std::vector<float> shares;
    shares.reserve(weighted.size());
    for (const auto& wv : weighted) shares.push_back(wv.weight);
    defaultWeight = layerLightWeights(shares, mapHasDefault);
    for (size_t i = 0; i < weighted.size(); ++i) weighted[i].weight = shares[i];
    std::erase_if(weighted, [](const WeightedVolume& wv) { return wv.weight <= 0.0f; });

    // Largest share first, for the skybox and the diagnostics below - see
    // light_volume_order.hpp for why weight alone is not an order here and
    // what the flicker looked like.
    std::stable_sort(weighted.begin(), weighted.end(), [](const WeightedVolume& a, const WeightedVolume& b) {
        return lightVolumeOrderedBefore(a.weight, a.volume->outerRadius, a.volume->lightId,
                                        b.weight, b.volume->outerRadius, b.volume->lightId);
    });

    // Which volumes this map turned out to have around the player, once.
    //
    // This was three lines inside the loop above, meant to fire on one frame
    // and guarded by a counter that only decremented when the third volume was
    // pushed. Almost nowhere has three: Hellfire Peninsula has one. So the
    // counter never reached zero and the line was written every frame, for the
    // whole session - 534 of one log's 3384 lines, still going four minutes in.
    //
    // It reads as movement-triggered, which is what makes it worth explaining
    // rather than just deleting. The logger collapses a message identical to
    // the one before it, so standing still folds into "previous message
    // repeated" and walking changes distSq every frame and folds into nothing.
    // Whatever a per-frame formatted write costs, it was being paid only while
    // the player moved, and only with WOWEE_LOG_LEVEL=info.
    if (mapId != diagLoggedMapId_) {
        diagLoggedMapId_ = mapId;
        std::string named;
        for (size_t i = 0; i < weighted.size() && i < 3; ++i) {
            const LightVolume& v = *weighted[i].volume;
            named += " [" + std::to_string(v.lightId) + " inner=" +
                     std::to_string(static_cast<int>(v.innerRadius)) + " outer=" +
                     std::to_string(static_cast<int>(v.outerRadius)) + "]";
        }
        LOG_INFO("Light volumes on map ", mapId, ": ", weighted.size(),
                 " in range,", named.empty() ? " none" : named);
    }

    return weighted;
}

uint32_t LightingManager::selectLightParamsId(const LightVolume* volume, bool isRaining,
                                              SubmergedLiquid submerged, bool isGhost) const {
    if (!volume) return 0;
    if (isGhost) return volume->lightParamsIdDeath;

    if (submerged == SubmergedLiquid::Slime && lightParamsProfiles_.contains(kLightParamsSlime)) {
        return kLightParamsSlime;
    }
    if (submerged == SubmergedLiquid::Magma && lightParamsProfiles_.contains(kLightParamsMagma)) {
        return kLightParamsMagma;
    }

    const bool isUnderwater = submerged != SubmergedLiquid::None;
    // Select appropriate LightParams based on conditions
    if (isUnderwater && isRaining && volume->lightParamsIdUnderwaterRain != 0) {
        return volume->lightParamsIdUnderwaterRain;
    }
    if (isUnderwater && volume->lightParamsIdUnderwater != 0) {
        return volume->lightParamsIdUnderwater;
    }
    if (isRaining && volume->lightParamsIdRain != 0) {
        return volume->lightParamsIdRain;
    }
    return volume->lightParamsId;
}

glm::vec3 LightingManager::getSurfaceLightDirection() const {
    return game::isActiveExpansion("tbc")
        ? legacySurfaceLightDirection(visualTimeOfDayHours_)
        : currentParams_.directionalDir;
}

LightingParams LightingManager::sampleLightParams(const LightParamsProfile* profile, uint16_t timeHalfMinutes) const {
    if (!profile) return fallbackParams_;

    LightingParams params;

    params.riverAlpha = profile->riverAlpha;
    params.oceanAlpha = profile->oceanAlpha;
    params.glow = profile->glow;

    // Sample color bands
    params.ambientColor = sampleColorBand(profile->colorBands[LightParamsProfile::AMBIENT_COLOR], timeHalfMinutes);
    params.diffuseColor = sampleColorBand(profile->colorBands[LightParamsProfile::DIFFUSE_COLOR], timeHalfMinutes);
    params.specularColor = sampleColorBand(profile->colorBands[LightParamsProfile::SUN_COLOR], timeHalfMinutes);
    params.riverDeepColor = sampleColorBand(profile->colorBands[LightParamsProfile::RIVER_DEEP_COLOR], timeHalfMinutes);
    params.riverShallowColor = sampleColorBand(profile->colorBands[LightParamsProfile::RIVER_SHALLOW_COLOR], timeHalfMinutes);
    params.oceanShallowColor = sampleColorBand(profile->colorBands[LightParamsProfile::OCEAN_SHALLOW_COLOR], timeHalfMinutes);
    params.oceanDeepColor = sampleColorBand(profile->colorBands[LightParamsProfile::OCEAN_DEEP_COLOR], timeHalfMinutes);
    params.fogColor = sampleColorBand(profile->colorBands[LightParamsProfile::FOG_COLOR], timeHalfMinutes);
    params.skyTopColor = sampleColorBand(profile->colorBands[LightParamsProfile::SKY_TOP_COLOR], timeHalfMinutes);
    params.skyMiddleColor = sampleColorBand(profile->colorBands[LightParamsProfile::SKY_MIDDLE_COLOR], timeHalfMinutes);
    params.skyBand1Color = sampleColorBand(profile->colorBands[LightParamsProfile::SKY_BAND1_COLOR], timeHalfMinutes);
    params.skyBand2Color = sampleColorBand(profile->colorBands[LightParamsProfile::SKY_BAND2_COLOR], timeHalfMinutes);
    const auto& smogBand = profile->colorBands[LightParamsProfile::SKY_SMOG_COLOR];
    params.skySmogColor = (smogBand.numKeyframes > 0)
        ? sampleColorBand(smogBand, timeHalfMinutes)
        : glm::mix(params.fogColor, params.skyBand2Color, 0.5f);
    const auto& cloudBand = profile->colorBands[LightParamsProfile::CLOUD_SUN_COLOR];
    params.cloudColor = (cloudBand.numKeyframes > 0)
        ? sampleColorBand(cloudBand, timeHalfMinutes)
        : params.skyBand1Color;
    const auto& cloudEmissiveBand = profile->colorBands[LightParamsProfile::CLOUD_EMISSIVE_COLOR];
    params.cloudEmissiveColor = (cloudEmissiveBand.numKeyframes > 0)
        ? sampleColorBand(cloudEmissiveBand, timeHalfMinutes)
        : params.skyMiddleColor;
    const auto& cloudLayer2Band = profile->colorBands[LightParamsProfile::CLOUD_LAYER2_COLOR];
    if (cloudLayer2Band.numKeyframes > 0) {
        const glm::vec3 layer2 = sampleColorBand(cloudLayer2Band, timeHalfMinutes);
        if (glm::dot(layer2, layer2) > 1e-5f) {
            params.cloudLayer2Color = layer2;
            params.cloudLayer2Weight = computeCloudLayer2OvercastWeight(layer2);
        }
    }

    // Sample float bands. The fog distance is stored in the same
    // thirty-sixths of a yard as the light positions, and was being used raw:
    // Tirisfal's 12000 became 12000 yards, so the fog ended six times further
    // out than the far clip and nothing was ever hazed. It is 333 yards.
    params.fogEnd = sampleFloatBand(profile->floatBands[LightParamsProfile::FOG_END],
                                    timeHalfMinutes) / LIGHT_COORD_UNITS_PER_YARD;
    // The start is a fraction of the end rather than a distance, so it needs
    // no conversion of its own.
    const float fogStartScalar = sampleFloatBand(
        profile->floatBands[LightParamsProfile::FOG_START_SCALAR], timeHalfMinutes);
    params.fogStart = params.fogEnd * fogStartScalar;
    params.celestialGlowThrough = sampleFloatBand(
        profile->floatBands[LightParamsProfile::CELESTIAL_GLOW_THROUGH], timeHalfMinutes);
    params.fogDensity = sampleFloatBand(profile->floatBands[LightParamsProfile::FOG_DENSITY], timeHalfMinutes);
    params.cloudDensity = sampleFloatBand(profile->floatBands[LightParamsProfile::CLOUD_DENSITY], timeHalfMinutes);
    params.skyDomeWeight = sampleFloatBand(profile->floatBands[LightParamsProfile::SKY_DOME_WEIGHT], timeHalfMinutes);

    // Debug logging for fog params (first few samples only)
    static int debugCount = 0;
    if (debugCount < 3) {
        LOG_INFO("Fog params: start=", params.fogStart, " end=", params.fogEnd,
                 " color=(", params.fogColor.r, ",", params.fogColor.g, ",", params.fogColor.b, ")");
        debugCount++;
    }

    // Compute sun direction from time
    params.directionalDir = sunLightDirectionForDayFraction(
        timeHalfMinutes / static_cast<float>(kHalfMinutesPerDay));

    return params;
}

glm::vec3 LightingManager::sampleColorBand(const ColorBand& band, uint16_t timeHalfMinutes) const {
    if (band.numKeyframes == 0) {
        return glm::vec3(0.5f);  // Fallback gray
    }

    if (band.numKeyframes == 1) {
        return band.colors[0];  // Single keyframe
    }

    // Safer initialization: default to wrapping last→first
    uint8_t idx1 = band.numKeyframes - 1;
    uint8_t idx2 = 0;

    // Find surrounding keyframes
    for (uint8_t i = 0; i < band.numKeyframes; ++i) {
        if (timeHalfMinutes < band.times[i]) {
            idx2 = i;
            idx1 = (i > 0) ? (i - 1) : (band.numKeyframes - 1);  // Wrap to last
            break;
        }
    }

    // Calculate interpolation factor
    uint16_t t1 = band.times[idx1];
    uint16_t t2 = band.times[idx2];

    // Handle midnight wrap
    uint16_t timeSpan = (t2 > t1) ? (t2 - t1) : (kHalfMinutesPerDay - t1 + t2);
    uint16_t elapsed = (timeHalfMinutes >= t1) ? (timeHalfMinutes - t1) : (kHalfMinutesPerDay - t1 + timeHalfMinutes);

    float t = (timeSpan > 0) ? (static_cast<float>(elapsed) / static_cast<float>(timeSpan)) : 0.0f;
    t = glm::clamp(t, 0.0f, 1.0f);

    // Linear interpolation
    return glm::mix(band.colors[idx1], band.colors[idx2], t);
}

float LightingManager::sampleFloatBand(const FloatBand& band, uint16_t timeHalfMinutes) const {
    if (band.numKeyframes == 0) {
        return 1.0f;  // Fallback
    }

    if (band.numKeyframes == 1) {
        return band.values[0];
    }

    // Safer initialization: default to wrapping last→first
    uint8_t idx1 = band.numKeyframes - 1;
    uint8_t idx2 = 0;

    // Find surrounding keyframes
    for (uint8_t i = 0; i < band.numKeyframes; ++i) {
        if (timeHalfMinutes < band.times[i]) {
            idx2 = i;
            idx1 = (i > 0) ? (i - 1) : (band.numKeyframes - 1);
            break;
        }
    }

    uint16_t t1 = band.times[idx1];
    uint16_t t2 = band.times[idx2];

    uint16_t timeSpan = (t2 > t1) ? (t2 - t1) : (kHalfMinutesPerDay - t1 + t2);
    uint16_t elapsed = (timeHalfMinutes >= t1) ? (timeHalfMinutes - t1) : (kHalfMinutesPerDay - t1 + timeHalfMinutes);

    float t = (timeSpan > 0) ? (static_cast<float>(elapsed) / static_cast<float>(timeSpan)) : 0.0f;
    t = glm::clamp(t, 0.0f, 1.0f);

    return glm::mix(band.values[idx1], band.values[idx2], t);
}

glm::vec3 LightingManager::dbcColorToVec3(uint32_t dbcColor) const {
    // Red is the high byte: the packed value is 0x00RRGGBB. Reading it the
    // other way round swaps red and blue, which turns Teldrassil's violet
    // canopies magenta and leaves every zone's light fighting its own sky.
    //
    // Checked against the file rather than the layout's name for it. Over the
    // 844 LightParams rows that carry a first channel, taking red from the
    // high byte makes 66% of them warm at noon and 64% blue at midnight;
    // taking it from the low byte gives 35% and 41%, which is worse than
    // chance in both directions - the mark of a colour read backwards.
    const uint8_t r = (dbcColor >> 16) & 0xFF;
    const uint8_t g = (dbcColor >> 8) & 0xFF;
    const uint8_t b = dbcColor & 0xFF;

    return glm::vec3(r / 255.0f, g / 255.0f, b / 255.0f);
}

} // namespace rendering
} // namespace wowee
