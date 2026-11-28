#pragma once

/// Filling the sky's parameters from what the lighting manager resolved.
///
/// The renderer records a frame two ways - secondary command buffers on worker
/// threads, or inline on one - and each path built this by hand. Fifteen
/// assignments, written twice, forty lines apart.
///
/// Nothing about a field missing from one copy fails. The sky simply looks
/// different depending on whether parallel recording is on, which is a setting
/// most people never touch and nobody would think to bisect against. The last
/// three fields were added to both copies by hand, and the fourth would have
/// been too.

#include "rendering/lighting_manager.hpp"
#include "rendering/sky_system.hpp"

namespace wowee::rendering {

/// The sky parameters for this frame.
///
/// `lighting` is null when there is no lighting manager, in which case the
/// colours keep the defaults SkyParams declares rather than being zeroed.
/// `gameTime` is the server's hour, or -1 when it has not sent one.
inline SkyParams skyParamsFromLighting(float timeOfDay, float gameTime,
                                       float weatherIntensity,
                                       const LightingParams* lighting,
                                       bool useOriginalSkybox) {
    SkyParams params;
    params.timeOfDay = timeOfDay;
    params.gameTime = gameTime;
    if (lighting) {
        params.directionalDir = lighting->directionalDir;
        // LightIntBand[9] (SUN_COLOR) is stored in LightingParams::specularColor
        // and tints both the sun and moon discs in Native TBC 2.4.3.
        params.sunColor = lighting->specularColor;
        params.skyTopColor = lighting->skyTopColor;
        params.skyMiddleColor = lighting->skyMiddleColor;
        params.skyBand1Color = lighting->skyBand1Color;
        params.skyBand2Color = lighting->skyBand2Color;
        params.skySmogColor = lighting->skySmogColor;
        params.fogColor = lighting->fogColor;
        params.cloudColor = lighting->cloudColor;
        params.cloudEmissiveColor = lighting->cloudEmissiveColor;
        params.cloudLayer2Color = lighting->cloudLayer2Color;
        params.cloudLayer2Weight = lighting->cloudLayer2Weight;
        params.celestialGlowThrough = lighting->celestialGlowThrough;
        params.cloudDensity = lighting->cloudDensity;
        params.skyDomeWeight = lighting->skyDomeWeight;
        params.fogDensity = lighting->fogDensity;
        params.fogStart = lighting->fogStart;
        params.fogEnd = lighting->fogEnd;
        params.horizonGlow = lighting->horizonGlow;
    }
    params.weatherIntensity = weatherIntensity;
    params.skyboxModelId = 0;
    params.skyboxHasStars = useOriginalSkybox;
    params.useOriginalSkybox = useOriginalSkybox;
    return params;
}

}  // namespace wowee::rendering
