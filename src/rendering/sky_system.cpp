#include "rendering/sky_system.hpp"
#include "game/game_utils.hpp"
#include "rendering/night_sky_math.hpp"
#include "rendering/sun_direction.hpp"
#include "rendering/skybox.hpp"
#include "rendering/celestial.hpp"
#include "rendering/starfield.hpp"
#include "rendering/clouds.hpp"
#include "rendering/lens_flare.hpp"
#include "rendering/camera.hpp"
#include "rendering/vk_context.hpp"
#include "core/logger.hpp"

namespace wowee {
namespace rendering {

SkySystem::SkySystem() = default;

SkySystem::~SkySystem() {
    shutdown();
}

bool SkySystem::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout) {
    if (initialized_) {
        LOG_WARNING("SkySystem already initialized");
        return true;
    }

    LOG_INFO("Initializing sky system");

    // Skybox (Vulkan)
    skybox_ = std::make_unique<Skybox>();
    if (!skybox_->initialize(ctx, perFrameLayout)) {
        LOG_ERROR("Failed to initialize skybox");
        return false;
    }

    // Celestial bodies - sun + 2 moons (Vulkan)
    celestial_ = std::make_unique<Celestial>();
    if (!celestial_->initialize(ctx, perFrameLayout)) {
        LOG_ERROR("Failed to initialize celestial bodies");
        return false;
    }

    // Procedural stars - fallback / debug (Vulkan)
    starField_ = std::make_unique<StarField>();
    if (!starField_->initialize(ctx, perFrameLayout)) {
        LOG_ERROR("Failed to initialize star field");
        return false;
    }
    starField_->setEnabled(false); // Off by default; skybox is authoritative

    // Clouds (Vulkan)
    clouds_ = std::make_unique<Clouds>();
    if (!clouds_->initialize(ctx, perFrameLayout)) {
        LOG_ERROR("Failed to initialize clouds");
        return false;
    }

    // Lens flare (Vulkan)
    lensFlare_ = std::make_unique<LensFlare>();
    if (!lensFlare_->initialize(ctx, perFrameLayout)) {
        LOG_ERROR("Failed to initialize lens flare");
        return false;
    }

    initialized_ = true;
    LOG_INFO("Sky system initialized successfully");
    return true;
}

void SkySystem::shutdown() {
    if (!initialized_) {
        return;
    }

    LOG_INFO("Shutting down sky system");

    if (lensFlare_)  lensFlare_->shutdown();
    if (clouds_)     clouds_->shutdown();
    if (starField_)  starField_->shutdown();
    if (celestial_)  celestial_->shutdown();
    if (skybox_)     skybox_->shutdown();

    lensFlare_.reset();
    clouds_.reset();
    starField_.reset();
    celestial_.reset();
    skybox_.reset();

    initialized_ = false;
}

void SkySystem::update(float deltaTime) {
    if (!initialized_) {
        return;
    }

    if (skybox_)    skybox_->update(deltaTime);
    if (celestial_) celestial_->update(deltaTime);
    if (starField_) starField_->update(deltaTime);
    if (clouds_)    clouds_->update(deltaTime);
}

void SkySystem::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                        const Camera& camera, const SkyParams& params) {
    if (!initialized_) {
        return;
    }

    // --- Skybox (authoritative sky gradient, DBC-driven colors) ---
    if (skybox_) {
        skybox_->render(cmd, perFrameSet, params);
    }

    // Original client sky M2s supply their own celestial bodies, clouds, and
    // nebula layers. The caller draws that model over the gradient underlay.

    // --- Procedural stars ---
    // Not only a fallback any more: with sharp stars on, the sky model keeps
    // its clouds and planets while M2Renderer drops its star layer, and these
    // are drawn in that layer's place. So the original-skybox path continues
    // here rather than returning, and skyboxHasStars stops meaning "do not".
    bool renderProceduralStars = false;
    if (debugSkyMode_) {
        renderProceduralStars = true;
    } else if (proceduralStarsEnabled_) {
        renderProceduralStars = true;
    } else if (!params.useOriginalSkybox) {
        renderProceduralStars = !params.skyboxHasStars;
    }

    if (params.useOriginalSkybox && !renderProceduralStars) {
        if (starField_) starField_->setEnabled(false);
        return;
    }

    const float effectiveCloudDensity = effectiveSkyCloudDensity(
        params.useOriginalSkybox, params.cloudDensity,
        params.timeOfDay, params.weatherIntensity, params.skyTopColor,
        params.cloudLayer2Weight);
    const float effectiveOvercast = std::max(
        params.weatherIntensity,
        overcastCloudCover(effectiveCloudDensity, params.cloudLayer2Weight));

    if (starField_) {
        starField_->setEnabled(renderProceduralStars);
        if (renderProceduralStars) {
            starField_->render(cmd, perFrameSet, params.timeOfDay,
                               effectiveOvercast, params.celestialGlowThrough,
                               params.skyTopColor);
        }
    }

    // Original skybox M2s supply their own celestial bodies, clouds, and
    // nebulae; only sharp procedural stars may replace the dropped star layer.
    if (params.useOriginalSkybox) {
        return;
    }

    // --- Clouds (TBC renders authored overcast cloud decks; non-TBC uses procedural cumulus/cirrus) ---
    // In TBC daytime, clear-sky zones with FloatBand[3] <= 0.55 never draw an opaque
    // procedural overcast blanket; IntBand[12]-only decks (e.g. Hinterlands LP 51)
    // apply at night/dusk via starFieldTimeVisibility while permanent overcast zones
    // (FloatBand[3] > 0.55: Karazhan/Deadwind 0.70, Duskwood 0.60, Plaguelands 0.68)
    // remain active at all hours.
    const float cloudDomeLayer2Weight =
        params.cloudLayer2Weight * starFieldTimeVisibility(params.timeOfDay);
    if (clouds_ && shouldRenderProceduralCloudDome(
                       game::isActiveExpansion("tbc"), params.useOriginalSkybox,
                       params.submergedInWater, effectiveCloudDensity,
                       params.cloudDensity, cloudDomeLayer2Weight)) {
        clouds_->setDensity(effectiveCloudDensity);
        clouds_->render(cmd, perFrameSet, params);
    }

    const glm::vec3 sunDir = sunDirectionFromLightDir(params.directionalDir);
    const float celestialVisibility = daytimeCelestialVisibility(
        params.weatherIntensity, params.celestialGlowThrough,
        params.submergedInWater, sunDir.z, params.fogStart, params.fogEnd);

    // --- Celestial bodies (sun + White Lady + Blue Child) ---
    // Rendered after clouds so daytime sun / SunGlare glows through overcast
    // decks when LightFloatBand[2] (CELESTIAL_GLOW_THROUGH) > 0, while night
    // moon visibility remains gated on effectiveOvercast via moonNightVisibility.
    if (celestial_) {
        const float nightFactor = params.submergedInWater
            ? 0.0f
            : moonNightVisibility(params.timeOfDay, params.skyTopColor,
                                  effectiveOvercast, params.celestialGlowThrough);
        celestial_->render(cmd, perFrameSet, params.timeOfDay,
                           &params.directionalDir, &params.sunColor, params.gameTime,
                           nightFactor, celestialVisibility);
    }

    // --- Lens flare (attenuated by atmosphere) ---
    if (lensFlare_ && !params.submergedInWater) {
        glm::vec3 sunPos = getSunPosition(params);
        lensFlare_->render(cmd, camera, sunPos, params.timeOfDay,
                           params.fogDensity, params.cloudDensity,
                           params.weatherIntensity, params.sunOcclusion);
    }
}

bool SkySystem::willRenderProceduralStars(const SkyParams& params) const {
    if (!initialized_ || !starField_) return false;
    bool renderProceduralStars = false;
    if (debugSkyMode_) {
        renderProceduralStars = true;
    } else if (proceduralStarsEnabled_) {
        renderProceduralStars = true;
    } else if (!params.useOriginalSkybox) {
        renderProceduralStars = !params.skyboxHasStars;
    }
    if (!renderProceduralStars) return false;

    const float effectiveCloudDensity = effectiveSkyCloudDensity(
        params.useOriginalSkybox, params.cloudDensity,
        params.timeOfDay, params.weatherIntensity, params.skyTopColor,
        params.cloudLayer2Weight);
    const float effectiveOvercast = std::max(
        params.weatherIntensity,
        overcastCloudCover(effectiveCloudDensity, params.cloudLayer2Weight));
    return starFieldEffectiveIntensity(
        params.timeOfDay, effectiveOvercast,
        params.celestialGlowThrough, params.skyTopColor) > 0.01f;
}

glm::vec3 SkySystem::getSunPosition(const SkyParams& params) const {
    // Below the horizon it stays below - see sun_direction.hpp for what the
    // mirror that used to be here cost.
    return sunDirectionFromLightDir(params.directionalDir) * 800.0f;
}

void SkySystem::setMoonPhaseCycling(bool enabled) {
    if (celestial_) celestial_->setMoonPhaseCycling(enabled);
}
void SkySystem::setBlueChildPhase(float phase) {
    if (celestial_) celestial_->setBlueChildPhase(phase);
}
float SkySystem::getBlueChildPhase() const {
    return celestial_ ? celestial_->getBlueChildPhase() : 0.25f;
}

} // namespace rendering
} // namespace wowee
