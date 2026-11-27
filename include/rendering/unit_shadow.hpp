#pragma once

#include <algorithm>
#include <glm/glm.hpp>

namespace wowee::rendering {

/// The ground blob shadow TBC 2.4.3 draws under every unit:
/// `Textures\ShadowBlob.blp` (32x32, grey 160/255 in the middle fading to
/// 255/255 white at the rim) multiplied onto the ground under the unit's
/// position (`DST_COLOR * ZERO`).
///
/// Footprint: the unit's `CreatureModelData` GeoBox seen from above, at the
/// unit's scale (`mountedGeoBox` when mounted), centred on the unit's ground
/// position and rotated with its facing.
///
/// Height attenuation (`_experiments/20261127T223740Z.jump_blob_shadow_fade`):
/// As a unit rises `h = max(0, unitZ - floorZ)` above the receiving surface,
/// Native TBC 2.4.3 applies clamped additive brightening (`D3DTOP_ADD`) to the
/// `ShadowBlob.blp` texel before multiplying onto the ground:
///   `heightShade = clamp(texRgb + fadeOffset(h), 0.0, 1.0)`
///   `fadeOffset(h) = clamp((h / boxHeight - 0.60) * 4.0, 0.0, 1.0)`
/// Because `ShadowBlob.blp` has minimum texel value `160/255` (`1 - 160/255 =
/// 95/255 = 0.37255`), adding `fadeOffset` simultaneously lightens the shadow
/// centre and clips the outer Gaussian skirt to `1.0` (shrinking the apparent
/// footprint):
///   - `h <= 0.60 * boxHeight`: `fadeOffset = 0` (100% full blob strength)
///   - `h = 0.6466 * boxHeight`: `fadeOffset = 0.1863` (50% centre darkness)
///   - `h >= 0.6931 * boxHeight`: `fadeOffset >= 95/255` (`heightShade == 1.0`,
///     0% shadow)
///
/// Unit opacity & fog attenuation:
/// Distance fog visibility and unit drawn opacity (`opacity` from spawn/enter-
/// view fade-in, corpse fade-out, stealth, and spell-kit alpha) linearly
/// interpolate the height-attenuated sample toward `1.0` (identity white):
///   `shade = mix(vec3(1.0), heightShade, fogVisibility * opacity)`
inline constexpr float kUnitShadowMinTexel = 160.0f / 255.0f;
inline constexpr float kUnitShadowMaxDarkening = 1.0f - kUnitShadowMinTexel;
inline constexpr float kUnitShadowFadeStartPerBoxHeight = 0.60f;
inline constexpr float kUnitShadowFadeSlopePerBoxHeight = 4.0f;
inline constexpr float kUnitShadowReachPerBoxHeight = 0.70710678f;

/// Clamped additive brightening offset `c(h)` in `[0, 1]` added to `ShadowBlob.blp`
/// texels before `DST_COLOR * ZERO` modulation onto the receiving floor.
[[nodiscard]] inline constexpr float unitShadowHeightFadeOffset(float heightAboveFloor,
                                                                float boxHeight) noexcept {
    if (boxHeight <= 0.0f) return 1.0f;
    const float h = heightAboveFloor > 0.0f ? heightAboveFloor : 0.0f;
    const float raw = (h / boxHeight - kUnitShadowFadeStartPerBoxHeight) *
                      kUnitShadowFadeSlopePerBoxHeight;
    return std::clamp(raw, 0.0f, 1.0f);
}

/// Evaluates the exact multiplicative ground factor (`1.0` = no darkening,
/// `160/255` = full centre darkening) matching `unit_shadow.frag.glsl`.
[[nodiscard]] inline constexpr float unitShadowModulateSample(float blobTexel,
                                                              float heightAboveFloor,
                                                              float boxHeight,
                                                              float opacity = 1.0f,
                                                              float fogVisibility = 1.0f) noexcept {
    const float clampedTex = std::clamp(blobTexel, 0.0f, 1.0f);
    const float fadeOffset = unitShadowHeightFadeOffset(heightAboveFloor, boxHeight);
    const float heightShade = std::clamp(clampedTex + fadeOffset, 0.0f, 1.0f);
    const float vis = std::clamp(fogVisibility, 0.0f, 1.0f) * std::clamp(opacity, 0.0f, 1.0f);
    return 1.0f + (heightShade - 1.0f) * vis;
}

struct UnitShadowBlob {
    glm::vec3 position{0.0f};     // the unit's position (render space)
    glm::vec2 axisX{1.0f, 0.0f};  // the unit's facing, unit length
    glm::vec2 halfExtent{0.0f};   // half the GeoBox width (x) and depth (y), scaled
    float boxHeight = 0.0f;       // scaled GeoBox height (z) driving height fade
    float reach = 0.0f;           // vertical surface gather half-span around position.z
    float opacity = 1.0f;         // unit effective drawn opacity in [0, 1]
};

} // namespace wowee::rendering
