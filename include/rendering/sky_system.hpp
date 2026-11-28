#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <glm/glm.hpp>
#include <vulkan/vulkan.h>
#include "rendering/night_sky_math.hpp"

namespace wowee {
namespace rendering {

class Camera;
class VkContext;
class Skybox;
class Celestial;
class StarField;
class Clouds;
class LensFlare;
class LightingManager;

/**
 * Sky rendering parameters (extracted from LightingManager)
 */
struct SkyParams {
    // Sun/moon positioning
    glm::vec3 directionalDir{0.0f, -1.0f, 0.3f};
    glm::vec3 sunColor{1.0f, 1.0f, 0.9f};

    // Sky colors (for skybox tinting/blending)
    glm::vec3 skyTopColor{0.5f, 0.7f, 1.0f};
    glm::vec3 skyMiddleColor{0.7f, 0.85f, 1.0f};
    glm::vec3 skyBand1Color{0.9f, 0.95f, 1.0f};
    glm::vec3 skyBand2Color{1.0f, 0.98f, 0.9f};
    glm::vec3 skySmogColor{0.85f, 0.88f, 0.92f};
    glm::vec3 fogColor{0.5f, 0.6f, 0.7f};
    glm::vec3 cloudColor{0.9f, 0.95f, 1.0f};
    glm::vec3 cloudEmissiveColor{0.2f, 0.3f, 0.45f};
    glm::vec3 cloudLayer2Color{0.0f, 0.0f, 0.0f};
    float cloudLayer2Weight = 0.0f;

    // Atmospheric effects
    float celestialGlowThrough = 1.0f; // 0-1 (LightFloatBand 2)
    float cloudDensity = 0.0f;         // 0-1 (LightFloatBand 3: sky smog / cloud weight)
    float skyDomeWeight = 1.0f;        // 0-1 (LightFloatBand 5: CSkyScene dome visibility behind skybox M2s)
    float fogDensity = 0.0f;        // 0-1
    float fogStart = 100.0f;        // Distance fog start (yards)
    float fogEnd = 1000.0f;         // Distance fog end (yards)
    float horizonGlow = 0.3f;       // 0-1
    float weatherIntensity = 0.0f;  // 0-1 (rain/snow intensity, attenuates lens flare)
    // How much of the line from the eye to the sun is blocked, 0 clear to 1
    // solid. The lens flare had no such input: it asked only whether the sun
    // was in front of the camera and on screen, so a hillside, a building or a
    // ceiling between the two changed nothing and the flare hung over the
    // terrain that was covering it.
    float sunOcclusion = 0.0f;
    bool submergedInWater = false;  // Camera eye submerged in water (fogs sky dome by underwater fog)

    // Time
    float timeOfDay = 12.0f;    // 0-24 hours
    float gameTime = -1.0f;     // Server game time, hours since midnight (-1 = use fallback)

    // Skybox selection (future: from LightSkybox.dbc)
    uint32_t skyboxModelId = 0;
    bool skyboxHasStars = false;  // Does loaded skybox include baked stars?
    bool useOriginalSkybox = false; // Original camera-centered client M2 is active
};

/// Distance-fog transmittance in [0, 1] for the sky dome when viewed from
/// underwater (`submergedInWater`). Tight underwater fogs such as Stormwind
/// Canals (LightParams 24, fogEnd = 27.78 yd) obscure the sky dome completely
/// behind underwater fogColor (0.0) so fogged buildings/lampposts above the
/// surface do not silhouette against a bright noon sky cutout, whereas wider
/// river/lake underwater fogs (e.g. Deadwind Pass LP 20, fogEnd = 83.33 yd)
/// transmit a soft misty sky gradient through the translucent water ceiling.
inline float underwaterSkyFogFactor(float elevSin, float fogStart, float fogEnd) {
    const float clampedElev = std::clamp(elevSin, 0.0f, 1.0f);
    const float effectiveDepth = 45.0f + (28.0f - 45.0f) * clampedElev;
    const float span = std::max(fogEnd - fogStart, 1e-3f);
    return std::clamp((fogEnd - effectiveDepth) / span, 0.0f, 1.0f);
}

/// Daytime sun disc visibility in [0, 1].
/// Unlike night stars/moon (which hide under permanent DBC overcast decks via
/// overcastCloudCover), daytime sun visibility follows LightFloatBand[2]
/// (CELESTIAL_GLOW_THROUGH) attenuated by active precipitation weatherIntensity
/// (and underwater sky fog transmittance when submerged).
inline float daytimeCelestialVisibility(float weatherIntensity,
                                        float celestialGlowThrough,
                                        bool submergedInWater = false,
                                        float sunElevSin = 1.0f,
                                        float fogStart = 0.0f,
                                        float fogEnd = 1000.0f) {
    const float weatherAtten =
        1.0f - skySmoothstep(0.15f, 0.70f, std::clamp(weatherIntensity, 0.0f, 1.0f));
    float vis = weatherAtten * std::clamp(celestialGlowThrough, 0.0f, 1.0f);
    if (submergedInWater) {
        vis *= underwaterSkyFogFactor(sunElevSin, fogStart, fogEnd);
    }
    return vis;
}

/// Effective procedural cloud density in [0, 1] for Azeroth/Eversong skies.
///
/// Native TBC 2.4.3 CSkyScene renders only the untextured vertex-band sky dome
/// and Stars.m2 on clear night skies (no procedural FBM cloud dome), while
/// preserving daytime and dusk DBC clouds (until SkyTop actually darkens into
/// night, e.g. 21:00..22:00 in Orgrimmar/Durotar/Elwynn) and storm overcast
/// clouds at any hour.
inline float effectiveSkyCloudDensity(bool useOriginalSkybox,
                                      float dbcCloudDensity,
                                      float timeOfDayHours,
                                      float weatherIntensity,
                                      const glm::vec3& skyTopColor = glm::vec3(0.0f),
                                      float cloudLayer2Weight = 0.0f) {
    if (useOriginalSkybox) return 0.0f;
    const float clampedDensity = std::clamp(dbcCloudDensity, 0.0f, 1.0f);
    const float darkSky = 1.0f - skySmoothstep(0.14f, 0.30f, skyColorLuminance(skyTopColor));
    // Clear-night Azeroth zones author LightFloatBand[3] <= 0.50 with no
    // secondary cloud layer (IntBand[12] == black) and show only stars at night.
    // Overcast zones — either high density (Karazhan 386 / Deadwind Pass 19 at
    // 0.70, Plaguelands 0.68, Blasted Lands 0.85, Storm 0.95) or an authored
    // IntBand[12] night cloud deck (Hinterlands 51 / Jintha'Alor 72 at 0.50,
    // Duskwood 57 at 0.60) — keep their cloud deck at all hours.
    const float overcastPersistence = std::max(
        skySmoothstep(0.55f, 0.65f, clampedDensity),
        std::clamp(cloudLayer2Weight, 0.0f, 1.0f) * skySmoothstep(0.30f, 0.48f, clampedDensity));
    const float clearNightSuppression =
        starFieldTimeVisibility(timeOfDayHours) * darkSky * (1.0f - overcastPersistence);
    const float daylightFactor = 1.0f - clearNightSuppression;
    const float clearSkyDensity = clampedDensity * daylightFactor;
    const float weatherBoost = (weatherIntensity > 0.05f) ? (weatherIntensity * 0.4f) : 0.0f;
    return std::min(1.0f, clearSkyDensity + weatherBoost);
}

/// Whether the procedural FBM cloud dome (`Clouds::render`) should draw over
/// the gradient skybox.
///
/// In TBC 2.4.3 (`isTbcExpansion`), clear/default Azeroth zones (`LP 12`
/// Elwynn `FloatBand[3] = 0.50`, `LP 192` Kalimdor `0.50`, `LP 13` Elwynn Rain
/// `0.00`, `IntBand[12] = black` -> `overcastCloudCover == 0`) render only the
/// 6-ring vertex sky dome (`LightIntBand[2..7]`) with zero procedural cumulus
/// clouds, whereas authored overcast cloud-deck profiles (`LP 19` Deadwind Pass
/// / `LP 386` Karazhan `FloatBand[3] = 0.70`, `LP 57` Duskwood `0.60`,
/// Plaguelands `0.68`, Hinterlands `LP 51` `IntBand[12]` non-black ->
/// `overcastCloudCover(dbcCloudDensity, cloudLayer2Weight) > 0`) blanket the
/// sky in their authored `IntBand[10]/[11]/[12]` overcast deck.
inline bool shouldRenderProceduralCloudDome(bool isTbcExpansion,
                                            bool useOriginalSkybox,
                                            bool submergedInWater,
                                            float effectiveCloudDensity,
                                            float dbcCloudDensity = 0.0f,
                                            float cloudLayer2Weight = 0.0f) noexcept {
    if (useOriginalSkybox || submergedInWater) return false;
    if (isTbcExpansion) {
        return overcastCloudCover(std::clamp(dbcCloudDensity, 0.0f, 1.0f), cloudLayer2Weight) > 0.01f &&
               effectiveCloudDensity > 0.01f;
    }
    return effectiveCloudDensity > 0.01f;
}

/// Remove any cached `path -> modelId` entries whose model ID was reaped from
/// `skyboxModelRenderer_` (via `M2Renderer::drainReapedModelIds()`).
inline size_t evictReapedSkyModels(
    std::unordered_map<std::string, uint32_t>& loadedSkyModels,
    const std::vector<uint32_t>& reapedModelIds) {
    if (reapedModelIds.empty() || loadedSkyModels.empty()) {
        return 0;
    }
    return std::erase_if(loadedSkyModels, [&](const auto& kv) {
        return std::find(reapedModelIds.begin(), reapedModelIds.end(), kv.second) !=
               reapedModelIds.end();
    });
}

/// Return a cached skybox `modelId` for `path` only if `hasModelFn(modelId)`
/// confirms the model is still resident in `skyboxModelRenderer_`; otherwise
/// erase the stale cache entry and return `0` so the caller reloads cleanly.
template <typename HasModelPred>
[[nodiscard]] inline uint32_t resolveCachedSkyModelId(
    std::unordered_map<std::string, uint32_t>& loadedSkyModels,
    const std::string& path,
    HasModelPred&& hasModelFn) {
    auto it = loadedSkyModels.find(path);
    if (it == loadedSkyModels.end()) {
        return 0;
    }
    if (std::forward<HasModelPred>(hasModelFn)(it->second)) {
        return it->second;
    }
    loadedSkyModels.erase(it);
    return 0;
}

/**
 * Unified sky rendering system
 *
 * Coordinates skybox (authoritative), celestial bodies (sun + 2 moons),
 * and fallback procedural stars. Driven by lighting system data.
 *
 * Architecture:
 * - Skybox is PRIMARY (includes baked stars from M2 models)
 * - Celestial renders sun + White Lady + Blue Child
 * - StarField is DEBUG/FALLBACK only (disabled when skybox has stars)
 */
class SkySystem {
public:
    SkySystem();
    ~SkySystem();

    /**
     * Initialize sky system components.
     * @param ctx            Vulkan context (required for Vulkan renderers)
     * @param perFrameLayout Descriptor set layout for set 0 (camera UBO)
     */
    bool initialize(VkContext* ctx = nullptr, VkDescriptorSetLayout perFrameLayout = VK_NULL_HANDLE);
    void shutdown();

    /**
     * Update sky system (time, moon phases, etc.)
     */
    void update(float deltaTime);

    /**
     * Render complete sky.
     * @param cmd         Active Vulkan command buffer
     * @param perFrameSet Per-frame descriptor set (set 0, camera UBO)
     * @param camera      Camera for legacy sub-renderers (lens flare, etc.)
     * @param params      Sky parameters from lighting system
     */
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                const Camera& camera, const SkyParams& params);

    /**
     * Enable/disable procedural stars (DEBUG/FALLBACK)
     * Default: OFF (stars come from skybox)
     */
    void setProceduralStarsEnabled(bool enabled) { proceduralStarsEnabled_ = enabled; }
    [[nodiscard]] bool isProceduralStarsEnabled() const { return proceduralStarsEnabled_; }

    /// True when SkySystem::render will emit procedural point stars this frame,
    /// so skybox M2 rendering suppresses its baked star layer only when the
    /// procedural field actually replaces it (keeping Outland daytime stars).
    [[nodiscard]] bool willRenderProceduralStars(const SkyParams& params) const;

    /**
     * Enable/disable debug sky mode (forces procedural stars even with skybox)
     */
    void setDebugSkyMode(bool enabled) { debugSkyMode_ = enabled; }
    [[nodiscard]] bool isDebugSkyMode() const { return debugSkyMode_; }

    /**
     * Get sun position in world space (for lens flare, shadows, etc.)
     */
    [[nodiscard]] glm::vec3 getSunPosition(const SkyParams& params) const;

    /**
     * Enable/disable moon phase cycling
     */
    void setMoonPhaseCycling(bool enabled);

    void setBlueChildPhase(float phase);

    [[nodiscard]] float getBlueChildPhase() const;

    // Component accessors (for direct control if needed)
    [[nodiscard]] Skybox*    getSkybox()    const { return skybox_.get(); }
    [[nodiscard]] Celestial* getCelestial() const { return celestial_.get(); }
    [[nodiscard]] StarField* getStarField() const { return starField_.get(); }
    [[nodiscard]] Clouds*    getClouds()    const { return clouds_.get(); }
    [[nodiscard]] LensFlare* getLensFlare() const { return lensFlare_.get(); }

private:
    std::unique_ptr<Skybox>    skybox_;      // Authoritative sky
    std::unique_ptr<Celestial> celestial_;   // Sun + 2 moons
    std::unique_ptr<StarField> starField_;   // Fallback procedural stars
    std::unique_ptr<Clouds>    clouds_;      // Cloud layer
    std::unique_ptr<LensFlare> lensFlare_;   // Sun lens flare

    bool proceduralStarsEnabled_ = false;
    bool debugSkyMode_ = false;
    bool initialized_ = false;
};

} // namespace rendering
} // namespace wowee
