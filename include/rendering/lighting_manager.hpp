#pragma once

#include <algorithm>
#include <chrono>
#include <vector>
#include <map>
#include <memory>
#include <string>
#include <glm/glm.hpp>
#include "rendering/skybox_time_sync.hpp"

namespace wowee {
namespace pipeline { class DBCFile; class AssetManager; }

namespace rendering {

/**
 * Time-of-day lighting parameters sampled from DBC curves
 */
struct LightingParams {
    float glow = 0.0f;
    glm::vec2 riverAlpha{0.5f, 1.0f};
    glm::vec2 oceanAlpha{0.75f, 1.0f};
    glm::vec3 riverShallowColor{0.0f};
    glm::vec3 riverDeepColor{0.0f};
    glm::vec3 oceanShallowColor{0.0f};
    glm::vec3 oceanDeepColor{0.0f};
    glm::vec3 ambientColor{0.4f, 0.4f, 0.5f};      // Fill lighting
    glm::vec3 diffuseColor{1.0f, 0.95f, 0.8f};     // Directional sun color
    glm::vec3 specularColor{1.0f};
    glm::vec3 directionalDir{0.0f, -1.0f, 0.5f};   // Sun direction (normalized)

    glm::vec3 fogColor{0.5f, 0.6f, 0.7f};          // Fog color
    float fogStart = 100.0f;                        // Fog start distance
    float fogEnd = 1000.0f;                         // Fog end distance
    float fogDensity = 0.001f;                      // Fog density

    glm::vec3 skyTopColor{0.5f, 0.7f, 1.0f};       // Sky zenith color (90 deg)
    glm::vec3 skyMiddleColor{0.7f, 0.85f, 1.0f};   // Sky middle color (30 deg)
    glm::vec3 skyBand1Color{0.9f, 0.95f, 1.0f};    // Sky band 1 (15 deg)
    glm::vec3 skyBand2Color{1.0f, 0.98f, 0.9f};    // Sky band 2 (5 deg)
    glm::vec3 skySmogColor{0.85f, 0.88f, 0.92f};   // Sky smog horizon fringe (2.5 deg, IntBand 6)
    glm::vec3 cloudColor{0.9f, 0.95f, 1.0f};       // DBC cloud sun/tint color (IntBand 10)
    glm::vec3 cloudEmissiveColor{0.2f, 0.3f, 0.45f}; // DBC cloud ambient/emissive color (IntBand 11)
    glm::vec3 cloudLayer2Color{0.0f, 0.0f, 0.0f};  // DBC secondary/underside cloud color (IntBand 12)
    float cloudLayer2Weight = 0.0f;                 // 1 when IntBand 12 is authored non-black

    float celestialGlowThrough = 1.0f;              // Sun/moon glow-through switch (FloatBand 2)
    float cloudDensity = 0.3f;                      // Sky smog / cloud weight (FloatBand 3)
    float skyDomeWeight = 1.0f;                     // Procedural sky dome visibility behind skybox M2s (FloatBand 5)
    float horizonGlow = 0.3f;                       // Horizon glow intensity
};


/**
 * Light set keyframe for time-of-day interpolation
 */
struct LightKeyframe {
    uint32_t time;  // Time in minutes since midnight (0-1439)

    // Colors stored as RGB int tuples (0-255) in DBC
    glm::vec3 ambientColor;
    glm::vec3 diffuseColor;
    glm::vec3 fogColor;
    glm::vec3 skyTopColor;
    glm::vec3 skyMiddleColor;
    glm::vec3 skyBand1Color;
    glm::vec3 skyBand2Color;

    float fogStart;
    float fogEnd;
    float fogDensity;
    float cloudDensity;
    float horizonGlow;
};

/**
 * Light volume from Light.dbc (spatial lighting)
 */
struct LightVolume {
    uint32_t lightId = 0;
    uint32_t mapId = 0;
    glm::vec3 position{0.0f};  // World position (note: DBC stores as x,z,y!)
    float innerRadius = 0.0f;   // Full weight radius
    float outerRadius = 0.0f;   // Fade-out radius

    // LightParams IDs for different conditions
    uint32_t lightParamsId = 0;        // Normal/clear weather
    uint32_t lightParamsIdRain = 0;    // Rainy weather
    uint32_t lightParamsIdUnderwater = 0;
    uint32_t lightParamsIdUnderwaterRain = 0;
    uint32_t lightParamsIdDeath = 0;
    // More variants exist for phases, death, etc.

    /// The map's default row: position 0,0,0 and radius 0 (Light 1 on map 0,
    /// Light 191 on map 1). It lights everywhere no positioned light covers.
    bool isMapDefault = false;
};

/**
 * Color band with time-of-day keyframes
 */
struct ColorBand {
    uint8_t numKeyframes = 0;
    uint16_t times[16];        // Time keyframes (half-minutes since midnight)
    glm::vec3 colors[16];      // Color values (RGB 0-1)
};

/**
 * Float band with time-of-day keyframes
 */
struct FloatBand {
    uint8_t numKeyframes = 0;
    uint16_t times[16];        // Time keyframes (half-minutes since midnight)
    float values[16];          // Float values
};

/**
 * LightParams profile with 18 color bands + 6 float bands
 */
struct LightParamsProfile {
    float glow = 0.0f;
    glm::vec2 riverAlpha{0.5f, 1.0f};
    glm::vec2 oceanAlpha{0.75f, 1.0f};
    uint32_t lightParamsId = 0;
    uint32_t lightSkyboxId = 0;

    // 18 color channels (IntBand)
    //
    // Read off the file rather than from the order they are usually listed in.
    // The sky gradient anchors the rest: for Stormwind at noon, channels 2 to 5
    // are (0,31,73), (58,162,207), (153,220,245), (175,218,224) - a deep blue
    // overhead paling to the horizon, which can only be the sky and fixes every
    // index around it.
    //
    // Channel 0 is not the ambient. Across zones it is the warm, bright one -
    // (199,168,134) over Dun Morogh's snow, (255,224,169) in Teldrassil,
    // (255,136,0) in Stormwind - while channel 1 is the dark cool one that
    // carries the zone's cast: (31,82,125) in Dun Morogh, violet (125,72,130)
    // in Teldrassil and Winterspring. A scene ambient multiplies every surface,
    // so reading channel 0 into it put Stormwind's orange over the whole city
    // and left it looking like Durotar, whose channel 0 is (255,204,148).
    //
    // Channel 7 is the fog. Channel 6 is the sky's smog layer and is a neutral
    // grey - (180,180,180) at Stormwind noon - which is the pale grey the fog
    // blend further down was written to work around.
    enum ColorChannel {
        DIFFUSE_COLOR = 0,
        AMBIENT_COLOR = 1,
        SKY_TOP_COLOR = 2,
        SKY_MIDDLE_COLOR = 3,
        SKY_BAND1_COLOR = 4,
        SKY_BAND2_COLOR = 5,
        SKY_SMOG_COLOR = 6,
        FOG_COLOR = 7,
        SUN_COLOR = 9,
        CLOUD_SUN_COLOR = 10,
        CLOUD_EMISSIVE_COLOR = 11,
        CLOUD_LAYER2_COLOR = 12,
        OCEAN_SHALLOW_COLOR = 14,
        OCEAN_DEEP_COLOR = 15,
        RIVER_SHALLOW_COLOR = 16,
        RIVER_DEEP_COLOR = 17,
        // ... more channels exist (clouds, ocean, river)
        COLOR_CHANNEL_COUNT = 18
    };

    ColorBand colorBands[COLOR_CHANNEL_COUNT];

    // 6 float channels (FloatBand)
    enum FloatChannel {
        FOG_END = 0,
        FOG_START_SCALAR = 1,  // Multiplier for fog start
        // Channel 2 is not a density. Measured over every band in the file,
        // 98% of its 2509 samples are exactly 1.0 - it is the switch for how
        // much the sun and moon show through cloud, and reading it as cloud
        // density left almost every zone under solid overcast at all hours,
        // which is what hid the skybox.
        CELESTIAL_GLOW_THROUGH = 2,
        // Channel 3 is the curve that actually varies: 0 to 5, mean 0.50.
        CLOUD_DENSITY = 3,
        FOG_DENSITY = 3,
        SKY_DOME_WEIGHT = 5,
        // ... more channels
        FLOAT_CHANNEL_COUNT = 6
    };

    FloatBand floatBands[FLOAT_CHANNEL_COUNT];
};

/**
 * WoW DBC-driven lighting manager
 *
 * Implements WotLK's time-of-day lighting system:
 * - Loads Light.dbc, LightParams.dbc, LightIntBand.dbc, LightFloatBand.dbc
 * - Samples lighting curves based on time-of-day
 * - Interpolates between keyframes
 * - Provides lighting parameters for rendering
 */
/// Liquid medium the camera eye is currently submerged in.
/// Water/ocean uses each Light.dbc volume's LightParamsIDUnderwater, whereas
/// Slime (LightParams 6) and Magma (LightParams 7) use the global built-in
/// LightParams rows authored in LightParams.dbc / LightIntBand.dbc.
enum class SubmergedLiquid : uint8_t {
    None = 0,
    Water = 1,
    Magma = 2,
    Slime = 3,
};

/// Classify a LiquidType.dbc / WMO MLIQ / ADT MH2O liquidType ID into its
/// submersion medium (water/ocean, magma, or slime).
inline constexpr SubmergedLiquid classifySubmergedLiquid(uint16_t liquidType) {
    if (liquidType == 0) return SubmergedLiquid::Water;
    if (liquidType == 21) return SubmergedLiquid::Slime;  // Naxxramas - Slime
    if (liquidType == 41 || liquidType == 61) return SubmergedLiquid::Water;
    switch ((liquidType - 1u) % 4u) {
        case 2u: return SubmergedLiquid::Magma;
        case 3u: return SubmergedLiquid::Slime;
        default: return SubmergedLiquid::Water;
    }
}

/// Global LightParams.dbc IDs for submersion in Slime and Magma.
inline constexpr uint32_t kLightParamsSlime = 6;
inline constexpr uint32_t kLightParamsMagma = 7;

/// Outland (Expansion01, mapId == 530) terrain magma draws green fel magma
/// (XTextures/lavagreen, matching terrain_manager.cpp's mapName == "Expansion01")
/// and uses LP 6 (Slime, neon green #00ff00, fogEnd = 50 yd) when submerged.
/// Azeroth/Kalimdor/Blackrock submerged magma keeps LP 7 (orange #c83400).
inline constexpr uint32_t kMapIdOutland = 530;

[[nodiscard]] inline constexpr uint32_t submergedLiquidLightParamsId(
    SubmergedLiquid submerged, uint32_t mapId) noexcept {
    if (submerged == SubmergedLiquid::Slime) return kLightParamsSlime;
    if (submerged == SubmergedLiquid::Magma) {
        return (mapId == kMapIdOutland) ? kLightParamsSlime : kLightParamsMagma;
    }
    return 0;
}

/// Submerged slime (LP 6) and magma (LP 7) author IntBand[2..6] (sky dome
/// bands) as black (0,0,0) while IntBand[7] carries the dense liquid fog color
/// (#00ff00 / #c83400). Fill black sky dome bands with fogColor so the sky dome
/// above a culled underside surface matches Native TBC's solid fog ceiling.
inline void fillSubmergedLiquidSkyBands(LightingParams& params, uint32_t lightParamsId) noexcept {
    if (lightParamsId != kLightParamsSlime && lightParamsId != kLightParamsMagma) return;
    const float skyEnergy =
        glm::dot(params.skyTopColor, params.skyTopColor) +
        glm::dot(params.skyMiddleColor, params.skyMiddleColor) +
        glm::dot(params.skyBand1Color, params.skyBand1Color) +
        glm::dot(params.skyBand2Color, params.skyBand2Color);
    if (skyEnergy <= 1e-6f && glm::dot(params.fogColor, params.fogColor) > 1e-6f) {
        params.skyTopColor = params.fogColor;
        params.skyMiddleColor = params.fogColor;
        params.skyBand1Color = params.fogColor;
        params.skyBand2Color = params.fogColor;
        params.skySmogColor = params.fogColor;
    }
}

/// Weight in [0, 1] indicating whether LightIntBand[12] (CLOUD_LAYER2_COLOR)
/// authors a genuine neutral overcast cloud deck (e.g. Hinterlands LP 51 /
/// Jintha'Alor LP 72: (38,41,37)..(155,155,155)) rather than near-black or
/// strongly tinted clear-sky horizon/dust accents (e.g. Winterspring LP 262
/// (16,0,18), Mulgore LP 210 (21,12,18), Silithus LP 253 (70,26,9)).
[[nodiscard]] inline float computeCloudLayer2OvercastWeight(const glm::vec3& layer2Color) noexcept {
    const float luma = 0.2126f * layer2Color.r + 0.7152f * layer2Color.g + 0.0722f * layer2Color.b;
    if (luma < 0.14f) return 0.0f;
    const float maxC = std::max({layer2Color.r, layer2Color.g, layer2Color.b});
    const float minC = std::min({layer2Color.r, layer2Color.g, layer2Color.b});
    if ((maxC - minC) > 0.15f) return 0.0f;
    return 1.0f;
}

class LightingManager {
public:
    LightingManager();
    ~LightingManager();

    /**
     * Initialize lighting system and load DBCs
     */
    bool initialize(pipeline::AssetManager* assetManager);

    /**
     * Update lighting for current time and player position
     * @param playerPos Player world position
     * @param mapId Current map ID
     * @param gameTime Optional game time in seconds (use -1 for real time)
     * @param isRaining Whether precipitation (rain, snow, sand) selects the storm params
     * @param isUnderwater Whether player is underwater
     *
     * Note: WoW uses server-sent game time, not local PC time.
     * Pass gameTime from SMSG_LOGIN_SETTIMESPEED or similar.
     */
    void update(const glm::vec3& playerPos, uint32_t mapId, uint32_t zoneId,
                float gameTime = -1.0f,
                bool isRaining = false, bool isUnderwater = false, bool isGhost = false);

    /// Continuous storm-weight variant (`stormWeight` in [0, 1] blends each
    /// volume's clear LightParams toward its storm LightParamsRain, matching
    /// TBC 2.4.3 weather grade transitions).
    void updateWithStormWeight(const glm::vec3& playerPos, uint32_t mapId, uint32_t zoneId,
                               float gameTime, float stormWeight,
                               SubmergedLiquid submerged = SubmergedLiquid::None,
                               bool isGhost = false);

    /**
     * Get current lighting parameters
     */
    [[nodiscard]] const LightingParams& getLightingParams() const { return currentParams_; }
    [[nodiscard]] glm::vec3 getSurfaceLightDirection() const;

    /**
     * Set whether player is indoors (disables outdoor lighting)
     */
    /// How far the distance fog is pulled toward the sky's horizon colour.
    /// 0 keeps LightParams' own fog colour, 1 is the sky itself. See
    /// LightingManager::update.
    void setFogSkyBlend(float blend) { fogSkyBlend_ = blend; }
    [[nodiscard]] float getFogSkyBlend() const { return fogSkyBlend_; }
    /// How much distance fog, as a multiplier on the zone's own fog distances.
    /// 1 is the DBC unchanged, above 1 is thicker, 0 is none; the default
    /// 0.4 thins the authored fog, which reads too heavy here. See
    /// LightingManager::update.
    void setFogStrength(float strength) { fogStrength_ = strength; }
    [[nodiscard]] float getFogStrength() const { return fogStrength_; }
    /// Scene view distance (`farclip`), in yards. Outdoor DBC fog whose
    /// `fogEnd` exceeds `viewDistance` clamps `fogEnd = viewDistance` and
    /// scales `fogStart` proportionally, matching TBC 2.4.3 `farclip` fog.
    void setViewDistance(float yards) { viewDistance_ = std::max(yards, 0.0f); }
    [[nodiscard]] float getViewDistance() const { return viewDistance_; }

    /**
     * Get current time of day (0.0-1.0)
     */
    [[nodiscard]] float getTimeOfDay() const { return timeOfDay_; }

    /** Time used by the visible sky, including persistent zone ambience. */
    [[nodiscard]] float getVisualTimeOfDayHours() const { return visualTimeOfDayHours_; }

    /// One of the original client's sky models, and how much of it is up.
    struct SkyboxLayer {
        std::string path;
        float weight = 0.0f;   ///< 0..1: the share of the lights here that name it
        uint32_t flags = 0;    ///< LightSkybox.dbc col 2 flags (0x1 = sync Sequence 0 to time of day)
    };
    /// Every sky model the lights around the player name, heaviest first, at
    /// the weights those lights have - the same falloff the sky colours blend
    /// by, smoothed the same way. A zone's sky fades out across its edge as
    /// the next one's fades in, rather than one swapping for the other.
    [[nodiscard]] const std::vector<SkyboxLayer>& getSkyboxLayers() const { return skyboxLayers_; }

    /**
     * Manually set time of day for testing
     */
    void setTimeOfDay(float tod) { timeOfDay_ = tod; manualTime_ = true; }

    /**
     * Use real time for day/night cycle
     */
    void useRealTime(bool use) { manualTime_ = !use; }

private:
    /**
     * Load Light.dbc
     */
    bool loadLightDbc(pipeline::AssetManager* assetManager);

    /**
     * Load LightParams.dbc for zone→light mapping
     */
    bool loadLightParamsDbc(pipeline::AssetManager* assetManager);

    bool loadLightSkyboxDbc(pipeline::AssetManager* assetManager);

    /**
     * Load LightIntBand.dbc and LightFloatBand.dbc for time curves
     */
    bool loadLightBandDbcs(pipeline::AssetManager* assetManager);

    /**
     * Weighted light volume for blending
     */
    struct WeightedVolume {
        const LightVolume* volume = nullptr;
        float weight = 0.0f;
    };

    /**
     * Find light volumes for blending (up to 4 with weight > 0).
     * When `rawCandidates` is non-null, receives every volume with positive
     * spatial falloff ordered most-specific first (smallest outerRadius, then
     * lightId) before `layerLightWeights` zeroes covered outer color shares.
     */
    [[nodiscard]] std::vector<WeightedVolume> findLightVolumes(
        const glm::vec3& playerPos, uint32_t mapId,
        float& defaultWeight,
        std::vector<WeightedVolume>* rawCandidates = nullptr) const;

    /**
     * Get LightParams ID based on conditions
     */
    uint32_t selectLightParamsId(const LightVolume* volume, bool isRaining,
                                 SubmergedLiquid submerged, bool isGhost) const;

    /**
     * Sample lighting from LightParams profile
     */
    LightingParams sampleLightParams(const LightParamsProfile* profile, uint16_t timeHalfMinutes) const;

    /**
     * Sample color from band
     */
    [[nodiscard]] glm::vec3 sampleColorBand(const ColorBand& band, uint16_t timeHalfMinutes) const;

    /**
     * Sample float from band
     */
    [[nodiscard]] float sampleFloatBand(const FloatBand& band, uint16_t timeHalfMinutes) const;

    /**
     * Convert DBC BGR color to RGB vec3
     */
    [[nodiscard]] glm::vec3 dbcColorToVec3(uint32_t dbcColor) const;


    // Light volumes by map
    std::map<uint32_t, std::vector<LightVolume>> lightVolumesByMap_;

    // LightParams profiles by ID
    std::map<uint32_t, LightParamsProfile> lightParamsProfiles_;
    std::map<uint32_t, std::string> lightSkyboxPaths_;
    std::map<uint32_t, uint32_t> lightSkyboxFlags_;

    // Current state
    LightingParams currentParams_;
    std::vector<WeightedVolume> activeVolumes_;
    /// Weight of the map's default Light row at the player (see
    /// layerLightWeights); 0 where positioned lights cover the point.
    float defaultVolumeWeight_ = 0.0f;
    std::map<uint32_t, LightVolume> defaultVolumeByMap_;
    uint32_t loggedNoLightMapId_ = 0xFFFFFFFFu;
    glm::vec3 currentPlayerPos_{0.0f};
    float timeOfDay_ = 0.5f;  // Start at noon
    float visualTimeOfDayHours_ = 12.0f;
    std::vector<SkyboxLayer> skyboxLayers_;
    /// When update last ran, for smoothing by real time rather than by frame.
    std::chrono::steady_clock::time_point lastUpdate_{};
    float fogSkyBlend_ = 0.0f;
    float fogStrength_ = 1.0f;
    float viewDistance_ = 1900.0f;

    // Last values the sky diagnostic reported, so it prints on a change
    // rather than every frame. See LightingManager::update.
    /// The map the volume list was last named for, so it is named once per map
    /// rather than once per frame. findLightVolumes is const.
    mutable uint32_t diagLoggedMapId_ = 0xFFFFFFFFu;
    uint32_t diagZoneId_ = 0xFFFFFFFFu;
    uint32_t diagCallsSinceLog_ = 0;
    uint32_t diagFirstVolume_ = 0xFFFFFFFFu;
    uint32_t diagSecondVolume_ = 0xFFFFFFFFu;
    float diagVisualHours_ = -1.0f;
    float diagSkyLuma_ = -1.0f;
    std::string diagSkyboxPath_ = "\x01";
    bool manualTime_ = false;
    bool initialized_ = false;

    // Fallback lighting
    LightingParams fallbackParams_;
};

/// TBC 2.4.3 M2 hover/target highlight additive lighting term, matching
/// assets/shaders/character.frag.glsl. Independent of CharProc 13 kitLight
/// so dark-lit units (e.g. Stolen Soul Visual 32395, kitLight = 0) still
/// lighten by hoverHighlight * ambientColor on mouseover/target.
inline glm::vec3 tbcUnitHoverAdd(float hoverHighlight, const glm::vec3& ambientColor) {
    return hoverHighlight * ambientColor;
}

/// TBC 2.4.3 M2 Mod (blendMode 5) / Mod2x (blendMode 6) source color before
/// framebuffer modulation, matching assets/shaders/character.frag.glsl.
///
/// Lit Mod/Mod2x batches (rf_flags 0x10 -> unlit == false, e.g. FelBeast.m2
/// Batch[4] Mod2x carapace pass) attenuate rawTexRgb by clamped vertex diffuse
/// lighting before mixing toward the blend neutral (1.0 for Mod, 0.5 for Mod2x),
/// whereas unlit batches (rf_flags 0x11) preserve unlit tinted texture RGB.
inline glm::vec3 tbcModBlendSourceColor(const glm::vec3& rawTexRgb,
                                        const glm::vec3& batchTint,
                                        const glm::vec3& litFactor,
                                        const glm::vec3& hoverAdd,
                                        const glm::vec3& kitColor,
                                        bool unlit,
                                        bool mod2x,
                                        float fogFactor,
                                        float opacity) {
    const glm::vec3 shaded = unlit
        ? (rawTexRgb * batchTint * kitColor)
        : (rawTexRgb * glm::clamp(batchTint * litFactor * kitColor + hoverAdd,
                                  glm::vec3(0.0f), glm::vec3(1.0f)));
    const glm::vec3 neutral(mod2x ? 0.5f : 1.0f);
    const float weight = std::clamp(fogFactor * opacity, 0.0f, 1.0f);
    return glm::mix(neutral, shaded, weight);
}

/// TBC 2.4.3 terrain.bls primary vertex light factor, matching terrain.frag.glsl:
/// clamps (ambient + shadow * max(N.L, 0) * diffuse) to [0, 1] when legacy TBC
/// lighting (lightDir.w != 0) is active.
inline glm::vec3 tbcTerrainLightFactor(const glm::vec3& ambient,
                                       const glm::vec3& diffuse,
                                       float ndl,
                                       float shadow,
                                       bool legacyClamp) {
    const glm::vec3 factor = ambient + shadow * std::max(ndl, 0.0f) * diffuse;
    return legacyClamp ? glm::clamp(factor, glm::vec3(0.0f), glm::vec3(1.0f)) : factor;
}

/// Clamp outdoor DBC `fogEnd` to the active `viewDistance` (`farclip`) while
/// preserving the authored `fogStart / fogEnd` scalar (`LightFloatBand` ch 1).
/// Matches TBC 2.4.3 whenever `farclip < dbcFogEnd` (e.g. Netherstorm LP 508
/// `dbcFogEnd = 666.67 yd` at default `farclip = 477 yd` -> `fogEnd = 477 yd`,
/// `fogStart = 238.5 yd`).
inline void clampOutdoorFogToViewDistance(float& fogStart, float& fogEnd, float viewDistance) {
    if (viewDistance > 0.0f && fogEnd > viewDistance) {
        const float scalar = (fogEnd > 1e-4f) ? (fogStart / fogEnd) : 0.0f;
        fogEnd = viewDistance;
        fogStart = fogEnd * scalar;
    }
}

/// Resolve effective scene fog color and [fogStart, fogEnd] range after DBC
/// LightParams sampling.
///
/// In TBC 2.4.3 (`isTbcExpansion == true`), `CSkyScene` and world/M2 shaders
/// use the authored DBC `LightIntBand[7]` (`FOG_COLOR`) and `LightFloatBand[0..1]`
/// (`FOG_END`, `FOG_START_SCALAR`) directly, clamped to `viewDistance` (`farclip`)
/// when not submerged; custom non-TBC `fogSkyBlend` and `fogStrength` sliders
/// must not shift DBC `fogColor` toward `skyMiddleColor` or inflate `fogEnd`
/// past `farclip` / storm `fogEnd` (which broke `farclip = 177` horizon fog in
/// Elwynn LP 12 and defeated `fogDepth > outdoorFogParams.y` culling of 430-480 yd
/// floating rocks in Stormspire LP 552/209).
///
/// In non-TBC mode (`isTbcExpansion == false`), `fogStrength` scales distances
/// before `clampOutdoorFogToViewDistance` so `fogStrength < 1` still respects
/// the active `viewDistance` ceiling unless fog is explicitly disabled (`<= 0.001`).
inline void resolveEffectiveOutdoorFog(glm::vec3& fogColor,
                                       const glm::vec3& skyMiddleColor,
                                       float& fogStart,
                                       float& fogEnd,
                                       float viewDistance,
                                       float fogSkyBlend,
                                       float fogStrength,
                                       SubmergedLiquid submerged,
                                       bool isTbcExpansion) {
    if (isTbcExpansion) {
        if (submerged == SubmergedLiquid::None) {
            clampOutdoorFogToViewDistance(fogStart, fogEnd, viewDistance);
        }
        return;
    }

    if (submerged == SubmergedLiquid::None) {
        fogColor = glm::mix(fogColor, skyMiddleColor, glm::clamp(fogSkyBlend, 0.0f, 1.0f));
    }

    const float strength = glm::clamp(fogStrength, 0.0f, 2.0f);
    if (strength <= 0.001f) {
        fogStart = 1.0e6f;
        fogEnd = 1.0e6f + 1.0f;
        return;
    }
    if (std::abs(strength - 1.0f) > 0.001f) {
        const float scale = 1.0f / strength;
        fogStart *= scale;
        fogEnd *= scale;
    }
    if (submerged == SubmergedLiquid::None) {
        clampOutdoorFogToViewDistance(fogStart, fogEnd, viewDistance);
    }
}

} // namespace rendering
} // namespace wowee
