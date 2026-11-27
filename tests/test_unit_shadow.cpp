#include <catch_amalgamated.hpp>
#include "rendering/unit_fade.hpp"
#include "rendering/unit_shadow.hpp"

#include <cmath>
#include <vector>

using wowee::rendering::kUnitShadowFadeSlopePerBoxHeight;
using wowee::rendering::kUnitShadowFadeStartPerBoxHeight;
using wowee::rendering::kUnitShadowMaxDarkening;
using wowee::rendering::kUnitShadowMinTexel;
using wowee::rendering::kUnitShadowReachPerBoxHeight;
using wowee::rendering::unitShadowHeightFadeOffset;
using wowee::rendering::unitShadowModulateSample;

namespace {

float centreDarknessFraction(float heightAboveFloor, float boxHeight, float opacity = 1.0f) {
    const float sample = unitShadowModulateSample(kUnitShadowMinTexel, heightAboveFloor, boxHeight, opacity, 1.0f);
    return (1.0f - sample) / kUnitShadowMaxDarkening;
}

} // namespace

TEST_CASE("Standing and low-jump heights preserve 100% ShadowBlob strength up to 0.60 * boxHeight",
          "[unit_shadow]") {
    constexpr float kBelfMaleBoxH = 2.279f;
    constexpr float kHumanMaleBoxH = 2.013f;

    for (const float h : {0.0f, 0.20f, 0.60f, 1.00f, 1.20f, 1.36f}) {
        CHECK(unitShadowHeightFadeOffset(h, kBelfMaleBoxH) == Catch::Approx(0.0f));
        CHECK(centreDarknessFraction(h, kBelfMaleBoxH) == Catch::Approx(1.0f));
    }
    // Uphill side of a sloped surface (floor slightly above unit origin) stays at full strength.
    CHECK(unitShadowHeightFadeOffset(-0.35f, kHumanMaleBoxH) == Catch::Approx(0.0f));
    CHECK(centreDarknessFraction(-0.35f, kHumanMaleBoxH) == Catch::Approx(1.0f));
}

TEST_CASE("Blood Elf Male and Human Male jump arcs fade smoothly instead of snapping in one frame",
          "[unit_shadow]") {
    // Blood Elf Male (displayId 15476, CreatureModelData GeoBox dz = 2.279 yd), jump apex = 1.640 yd.
    constexpr float kBelfBoxH = 2.279f;
    CHECK(centreDarknessFraction(1.36f, kBelfBoxH) == Catch::Approx(1.0f).margin(0.01f));
    CHECK(centreDarknessFraction(1.425f, kBelfBoxH) == Catch::Approx(0.727f).margin(0.02f));
    CHECK(centreDarknessFraction(1.475f, kBelfBoxH) == Catch::Approx(0.495f).margin(0.02f));
    CHECK(centreDarknessFraction(1.525f, kBelfBoxH) == Catch::Approx(0.259f).margin(0.02f));
    CHECK(centreDarknessFraction(1.585f, kBelfBoxH) == Catch::Approx(0.0f).margin(1e-5f));
    CHECK(centreDarknessFraction(1.640f, kBelfBoxH) == Catch::Approx(0.0f).margin(1e-5f));

    // Human Male (displayId 49, CreatureModelData GeoBox dz = 2.013 yd), measured 50% at h = 1.30 yd, 0% at h >= 1.396 yd.
    constexpr float kHumanBoxH = 2.013f;
    CHECK(centreDarknessFraction(1.20f, kHumanBoxH) == Catch::Approx(1.0f).margin(0.01f));
    CHECK(centreDarknessFraction(1.25f, kHumanBoxH) == Catch::Approx(0.775f).margin(0.03f));
    CHECK(centreDarknessFraction(1.30f, kHumanBoxH) == Catch::Approx(0.509f).margin(0.02f));
    CHECK(centreDarknessFraction(1.35f, kHumanBoxH) == Catch::Approx(0.242f).margin(0.03f));
    CHECK(centreDarknessFraction(1.40f, kHumanBoxH) == Catch::Approx(0.0f).margin(1e-5f));

    // Sample a 60 Hz parabolic jump (v0 = 7.9555 yd/s, g = 19.2911 yd/s^2) and verify strictly
    // gradual frame-to-frame delta rather than a 1.0 -> 0.0 single-frame step cutoff.
    constexpr float v0 = 7.9555f;
    constexpr float g = 19.2911f;
    constexpr float dt = 1.0f / 60.0f;
    float prev = 1.0f;
    int intermediateFrames = 0;
    for (int i = 0; i <= 50; ++i) {
        const float t = static_cast<float>(i) * dt;
        const float h = std::max(0.0f, v0 * t - 0.5f * g * t * t);
        const float cur = centreDarknessFraction(h, kHumanBoxH);
        CHECK(std::abs(cur - prev) < 0.35f);
        if (cur > 0.01f && cur < 0.99f) ++intermediateFrames;
        prev = cur;
    }
    CHECK(intermediateFrames >= 6);
}

TEST_CASE("Height fade scales proportionally with CreatureModelData GeoBox height and object scale",
          "[unit_shadow]") {
    // Riding Nether Ray (displayId 21152, dz = 4.914 yd) at scale 1.0 vs scale 0.5 (dz = 2.457 yd).
    constexpr float kRayFull = 4.914f;
    constexpr float kRayHalf = 4.914f * 0.5f;

    CHECK(centreDarknessFraction(2.75f, kRayFull) == Catch::Approx(1.0f));
    CHECK(centreDarknessFraction(3.00f, kRayFull) == Catch::Approx(0.888f).margin(0.02f));
    CHECK(centreDarknessFraction(3.25f, kRayFull) == Catch::Approx(0.341f).margin(0.03f));
    CHECK(centreDarknessFraction(3.50f, kRayFull) == Catch::Approx(0.0f).margin(1e-5f));

    // Exact scale invariance: h and boxHeight scaled by 0.5 produce identical attenuation.
    for (const float hFull : {1.50f, 2.95f, 3.10f, 3.25f, 3.45f}) {
        CHECK(centreDarknessFraction(hFull * 0.5f, kRayHalf) ==
              Catch::Approx(centreDarknessFraction(hFull, kRayFull)).margin(1e-6f));
    }

    // Complete fade-out height (0.60 + (95/255)/4 = 0.69314) lies strictly inside the CPU surface gather reach (0.7071).
    const float zeroDarknessPerBoxH =
        kUnitShadowFadeStartPerBoxHeight + kUnitShadowMaxDarkening / kUnitShadowFadeSlopePerBoxHeight;
    CHECK(zeroDarknessPerBoxH < kUnitShadowReachPerBoxHeight);
}

TEST_CASE("Clamped additive D3DTOP_ADD clips outer Gaussian skirt earlier than shadow centre",
          "[unit_shadow]") {
    constexpr float kBoxH = 2.011f; // Shark 12195 (2.366 * 0.85)
    const float hMidFade = 0.65f * kBoxH; // fadeOffset = 0.20

    // Centre texel (160/255 = 0.6275): 0.6275 + 0.20 = 0.8275 (< 1.0, still darkens ground).
    const float centreMod = unitShadowModulateSample(160.0f / 255.0f, hMidFade, kBoxH);
    CHECK(centreMod == Catch::Approx(160.0f / 255.0f + 0.20f).margin(1e-4f));
    CHECK(centreMod < 1.0f);

    // Outer skirt texel (220/255 = 0.8627): clamp(0.8627 + 0.20, 0, 1) == 1.0 (clipped away, shrinking visible radius).
    const float skirtMod = unitShadowModulateSample(220.0f / 255.0f, hMidFade, kBoxH);
    CHECK(skirtMod == Catch::Approx(1.0f));
}

TEST_CASE("Unit opacity and distance fog attenuate ground blob shadow linearly toward white",
          "[unit_shadow]") {
    constexpr float kBoxH = 2.279f;

    // Newly entering creature/player shadow scales 1:1 with unit drawn opacity (no premature full-strength oval).
    CHECK(unitShadowModulateSample(kUnitShadowMinTexel, 0.0f, kBoxH, 0.0f, 1.0f) == Catch::Approx(1.0f));
    for (const float op : {0.001953125f, 0.015625f, 0.125f, 0.5f, 1.0f}) {
        CHECK(centreDarknessFraction(0.0f, kBoxH, op) == Catch::Approx(op).margin(1e-5f));
    }
    const float opFadeInMid = wowee::rendering::fadeInOpacity(1.0f, 1.0f, 2.0f);
    CHECK(centreDarknessFraction(0.0f, kBoxH, opFadeInMid) == Catch::Approx(opFadeInMid).margin(1e-5f));

    // Stealthed / partially faded unit (opacity = 0.35) jumping mid-fade combines both factors cleanly.
    const float groundOnly = centreDarknessFraction(1.475f, kBoxH, 1.0f);
    const float stealthJump = centreDarknessFraction(1.475f, kBoxH, 0.35f);
    CHECK(stealthJump == Catch::Approx(0.35f * groundOnly).margin(1e-5f));

    // Full fog (fogVisibility = 0) yields 1.0 identity white.
    CHECK(unitShadowModulateSample(kUnitShadowMinTexel, 0.0f, kBoxH, 1.0f, 0.0f) == Catch::Approx(1.0f));
}
