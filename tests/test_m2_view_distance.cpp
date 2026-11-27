#include <catch_amalgamated.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "rendering/m2_transparent_sort.hpp"
#include "rendering/m2_view_distance.hpp"

using wowee::rendering::M2TransparentBatchKey;
using wowee::rendering::m2InstanceMaxDistSq;
using wowee::rendering::m2TransparentBatchBefore;
using wowee::rendering::tbcDoodadDistanceAlpha;
using wowee::rendering::tbcDoodadFadeBand;
using wowee::rendering::tbcDoodadOpaqueMaxDistance;
using wowee::rendering::tbcSmallCullForEnvironmentDetail;
using wowee::rendering::tbcSmallCullForWorldDetail;
using wowee::rendering::tbcWorldDetailForSmallCull;

namespace {
float distanceOf(float distSq) { return std::sqrt(distSq); }
}

TEST_CASE("an ordinary doodad draws to the scene distance", "[m2][viewdist]") {
    const float base = 1000.0f * 1000.0f;
    REQUIRE(distanceOf(m2InstanceMaxDistSq(base, 1.0f, false, 2400.0f))
            == Catch::Approx(1000.0f));
}

TEST_CASE("a large model's widening factor stops at the view distance", "[m2][viewdist]") {
    // The factor is the reason distant trees stood on nothing: it multiplies a
    // squared distance, so a cathedral-sized doodad asked for several times the
    // scene's range while the terrain under it stopped at the slider.
    const float base = 1000.0f * 1000.0f;
    const float factor = 16.0f;  // 4x the distance, unclamped
    REQUIRE(distanceOf(m2InstanceMaxDistSq(base, factor, false, 4000.0f))
            == Catch::Approx(4000.0f));
    REQUIRE(distanceOf(m2InstanceMaxDistSq(base, factor, false, 1200.0f))
            == Catch::Approx(1200.0f));
}

TEST_CASE("a server object draws to the view distance", "[m2][viewdist]") {
    // Game objects, unit emitters and spell visuals: what the server keeps in
    // range is drawn, however short the ambient doodad distance has become.
    const float base = 100.0f * 100.0f;
    REQUIRE(distanceOf(m2InstanceMaxDistSq(base, 1.0f, true, 2400.0f)) == Catch::Approx(2400.0f));
    REQUIRE(distanceOf(m2InstanceMaxDistSq(base, 1.0f, true, 400.0f)) == Catch::Approx(400.0f));
    // Ground cover's radius is not theirs.
    REQUIRE(distanceOf(m2InstanceMaxDistSq(base, 1.0f, true, 400.0f, true, 70.0f)) == Catch::Approx(400.0f));
}

TEST_CASE("scenery keeps the ambient distance", "[m2][viewdist]") {
    const float base = 100.0f * 100.0f;
    REQUIRE(distanceOf(m2InstanceMaxDistSq(base, 1.0f, false, 2400.0f))
            == Catch::Approx(100.0f));
}

TEST_CASE("raising the view distance never shortens an instance's range", "[m2][viewdist]") {
    const float base = 1000.0f * 1000.0f;
    float previous = 0.0f;
    for (float viewDistance = 400.0f; viewDistance <= 2400.0f; viewDistance += 100.0f) {
        const float d = m2InstanceMaxDistSq(base, 3.0f, true, viewDistance);
        REQUIRE(d >= previous);
        previous = d;
    }
}

TEST_CASE("Environment detail can thin the clutter but not push it past the ground",
          "[m2][viewdist]") {
    // Environment Detail scales how far doodads are drawn. It only ever takes
    // away: raising it grows the base distance, and the ceiling - the terrain's
    // own view distance - still holds, because a doodad past that is the tree
    // standing on nothing this clamp was added for.
    const float viewDistance = 1200.0f;

    // The base the scale produces, as M2Renderer computes it.
    auto baseFor = [](float detail) {
        const float scale = (1200.0f / 1200.0f) * detail;
        const float dist = scale * 1000.0f;   // the low-density constant
        return dist * dist;
    };

    // Turned down, doodads stop closer than the world does.
    const float thin = m2InstanceMaxDistSq(baseFor(0.5f), 1.0f, false, viewDistance);
    CHECK(distanceOf(thin) == Catch::Approx(500.0f));

    // Turned up, the ceiling is what answers, not the setting.
    const float wide = m2InstanceMaxDistSq(baseFor(1.5f), 4.0f, false, viewDistance);
    CHECK(distanceOf(wide) == Catch::Approx(viewDistance));
}

TEST_CASE("Ground cover stops at its own radius, not the doodads'", "[m2][viewdist]") {
    // Grass is drawn between 70 and 140 yards in the original client while
    // doodads run to the horizon, and Ground Clutter Radius names those yards
    // outright - so it is a ceiling on ground detail alone.
    const float base = 1000.0f * 1000.0f;
    const float viewDistance = 2400.0f;

    const float grass = m2InstanceMaxDistSq(base, 1.0f, false, viewDistance,
                                            /*isGroundDetail=*/true, 70.0f);
    CHECK(distanceOf(grass) == Catch::Approx(70.0f));

    // Everything else is untouched by it.
    const float tree = m2InstanceMaxDistSq(base, 1.0f, false, viewDistance,
                                           /*isGroundDetail=*/false, 70.0f);
    CHECK(distanceOf(tree) == Catch::Approx(1000.0f));
}

TEST_CASE("The clutter radius cannot reach past the world either", "[m2][viewdist]") {
    // A radius wider than the view distance is still held by the ceiling: the
    // ground cover has no more ground to sit on than anything else does.
    const float base = 1000.0f * 1000.0f;
    const float grass = m2InstanceMaxDistSq(base, 1.0f, false, /*viewDistance=*/400.0f,
                                            /*isGroundDetail=*/true, 500.0f);
    CHECK(distanceOf(grass) == Catch::Approx(400.0f));
}

TEST_CASE("No clutter radius set leaves ground detail as it was", "[m2][viewdist]") {
    // Zero means "no cap of its own", which is what a client that has never
    // been told the setting should do.
    const float base = 1000.0f * 1000.0f;
    const float grass = m2InstanceMaxDistSq(base, 1.0f, false, 2400.0f,
                                            /*isGroundDetail=*/true, 0.0f);
    CHECK(distanceOf(grass) == Catch::Approx(1000.0f));
}

TEST_CASE("TBC SmallCull maps WorldDetail and Environment Detail onto 0.07 / 0.04 / 0.01",
          "[m2][viewdist][smallcull]") {
    CHECK(tbcSmallCullForWorldDetail(0) == Catch::Approx(0.07f));
    CHECK(tbcSmallCullForWorldDetail(1) == Catch::Approx(0.04f));
    CHECK(tbcSmallCullForWorldDetail(2) == Catch::Approx(0.01f));

    CHECK(tbcWorldDetailForSmallCull(0.07f) == 0);
    CHECK(tbcWorldDetailForSmallCull(0.04f) == 1);
    CHECK(tbcWorldDetailForSmallCull(0.01f) == 2);

    CHECK(tbcSmallCullForEnvironmentDetail(0.5f) == Catch::Approx(0.07f));
    CHECK(tbcSmallCullForEnvironmentDetail(1.0f) == Catch::Approx(0.04f));
    CHECK(tbcSmallCullForEnvironmentDetail(1.5f) == Catch::Approx(0.01f));
}

TEST_CASE("Placed ADT MDDF and WMO MODD doodads share TBC 0.40 yd radius floor and 0.04 baseline threshold",
          "[m2][viewdist][smallcull]") {
    // Empirically verified on WOWEE_PAIR=15 (Shadowmoon Valley swath_skull.m2 pile,
    // uid 969441..969450, vrad=0.168628 * scale 1.5557..1.9951 = 0.2623..0.3364 yd)
    // and cross-checked on Northshire Abbey outdoor MDDF props across SetWorldDetail(0..2)
    // and SetCVar("smallCull", 0.07..0.0001):
    // - Small props with scaled vertexRadius <= 0.40 yd (swath_skull.m2, stein.m2 0.209,
    //   jar01.m2 0.3915, BattleGladeSkull01..04 0.24..0.38) clamp to 0.40 yd -> 25.0 yd
    //   opaque + 5.0 yd objectFade band = [25.0 yd, 30.0 yd] across all WorldDetail levels.
    // - Larger props scale by 62.5 * vertexRadius: sack01.m2 (0.562) -> 35.125 yd,
    //   barrel01.m2 (0.616) -> 38.5 yd, stormwindgypsywagon01.m2 (7.13) -> 445.625 yd.
    for (float sc : {0.07f, 0.04f, 0.01f, 0.0001f}) {
        // Shadowmoon swath_skull.m2 across all 10 pile scales (1.5557..1.9951):
        CHECK(tbcDoodadOpaqueMaxDistance(0.168628f * 1.5557f, sc) == Catch::Approx(25.0f));
        CHECK(tbcDoodadOpaqueMaxDistance(0.168628f * 1.9951f, sc) == Catch::Approx(25.0f));

        // Northshire stein.m2 (0.209) and jar01.m2 (0.392):
        CHECK(tbcDoodadOpaqueMaxDistance(0.209f, sc) == Catch::Approx(25.0f));
        CHECK(tbcDoodadOpaqueMaxDistance(0.392f, sc) == Catch::Approx(25.0f));

        // Larger outdoor MDDF props:
        CHECK(tbcDoodadOpaqueMaxDistance(0.562f, sc) == Catch::Approx(35.125f));
        CHECK(tbcDoodadOpaqueMaxDistance(0.616f, sc) == Catch::Approx(38.5f));
        CHECK(tbcDoodadOpaqueMaxDistance(7.13f, sc) == Catch::Approx(445.625f));
    }

    CHECK(tbcDoodadOpaqueMaxDistance(7.13f, 0.01f, /*distCull=*/500.0f) == Catch::Approx(445.625f));
    CHECK(tbcDoodadOpaqueMaxDistance(12.0f, 0.04f, /*distCull=*/500.0f) == Catch::Approx(500.0f));
}

TEST_CASE("WMO interior MODD and outdoor skull piles fade across [25.0 yd, 30.0 yd] with objectFade",
          "[m2][viewdist][smallcull][wmo]") {
    // Both Molten Core WMO MODD skulls (BattleGladeSkull01..04, 0.24..0.38 yd) and
    // Shadowmoon outdoor MDDF skulls (swath_skull.m2, 0.2623..0.3364 yd) hit the 0.40-yd
    // radius floor -> 25.0 yd opaque + 5.0 yd objectFade band = [25.0 yd, 30.0 yd] unified!
    for (bool wmoDoodad : {false, true}) {
        for (float sc : {0.07f, 0.04f, 0.01f}) {
            CHECK(tbcDoodadOpaqueMaxDistance(0.2623f, sc, 0.0f, wmoDoodad) == Catch::Approx(25.0f));
            CHECK(tbcDoodadOpaqueMaxDistance(0.3364f, sc, 0.0f, wmoDoodad) == Catch::Approx(25.0f));
        }
    }
    CHECK(tbcDoodadOpaqueMaxDistance(3.00f, 0.04f, 500.0f, /*wmoDoodad=*/true) == Catch::Approx(187.5f));
    CHECK(tbcDoodadOpaqueMaxDistance(38.89f, 0.04f, 500.0f, /*wmoDoodad=*/true) == Catch::Approx(500.0f));

    const float opaqueDist = 25.0f;
    const float fadeBand = tbcDoodadFadeBand(opaqueDist, /*objectFadeEnabled=*/true);
    REQUIRE(fadeBand == Catch::Approx(5.0f));
    CHECK(tbcDoodadFadeBand(opaqueDist, /*objectFadeEnabled=*/false) == Catch::Approx(0.0f));

    CHECK(tbcDoodadDistanceAlpha(23.97f * 23.97f, opaqueDist, fadeBand) == Catch::Approx(1.0f));
    CHECK(tbcDoodadDistanceAlpha(25.0f * 25.0f, opaqueDist, fadeBand) == Catch::Approx(1.0f));
    CHECK(tbcDoodadDistanceAlpha(27.5f * 27.5f, opaqueDist, fadeBand) == Catch::Approx(0.50f));
    CHECK(tbcDoodadDistanceAlpha(27.75f * 27.75f, opaqueDist, fadeBand) == Catch::Approx(0.45f));
    CHECK(tbcDoodadDistanceAlpha(30.0f * 30.0f, opaqueDist, fadeBand) == Catch::Approx(0.0f));

    // m2InstanceMaxDistSq honors doodadMaxDistance for placed scenery without
    // affecting server objects or ground clutter, and still clamps to viewDistance.
    const float base = 300.0f * 300.0f;
    CHECK(distanceOf(m2InstanceMaxDistSq(base, 1.0f, false, 1900.0f, false, 70.0f, 30.0f))
          == Catch::Approx(30.0f));
    CHECK(distanceOf(m2InstanceMaxDistSq(base, 1.0f, false, 1900.0f, false, 70.0f, 470.625f))
          == Catch::Approx(470.625f));
    CHECK(distanceOf(m2InstanceMaxDistSq(base, 1.0f, false, 400.0f, false, 70.0f, 470.625f))
          == Catch::Approx(400.0f));
    CHECK(distanceOf(m2InstanceMaxDistSq(base, 1.0f, false, 177.0f, false, 70.0f, 470.625f))
          == Catch::Approx(177.0f));
    CHECK(distanceOf(m2InstanceMaxDistSq(base, 1.0f, true, 1900.0f, false, 70.0f, 30.0f))
          == Catch::Approx(1900.0f));
    CHECK(distanceOf(m2InstanceMaxDistSq(base, 1.0f, false, 1900.0f, true, 70.0f, 30.0f))
          == Catch::Approx(70.0f));
}

TEST_CASE("Faded overlapping skull piles sort back-to-front with opaque skull base before eye/spore glows",
          "[m2][viewdist][transparent_sort]") {
    // swath_skull.m2 has 3 batches per skull:
    //   batch[0]: prio = 1, M2_BLEND_ADD_ALPHA (spore glow)
    //   batch[1]: prio = 0, M2_BLEND_ALPHA_KEY (fadedOpaqueBase = true, solid skull mesh)
    //   batch[2]: prio = 0, M2_BLEND_ADD_ALPHA (fadedOpaqueBase = false, eye-socket glow)
    // When viewing from behind the skull, batch[2]'s eye-socket sortCenter can be slightly
    // further from camera (e.g. -27.25) than batch[1]'s cranium sortCenter (-27.05).
    // Grouping faded instances by instanceOriginViewZ and sorting fadedOpaqueBase first
    // guarantees each skull's depth prepass + EQUAL alpha pass runs before its eye glow,
    // nearer skulls composite after farther skulls, and prio=1 spore glows composite last.
    struct Entry {
        std::string label;
        M2TransparentBatchKey key;
    };
    std::vector<Entry> draws = {
        {"near_spore_p1", {1, -26.10f, false, -26.05f}},
        {"near_eyes_p0",  {0, -26.10f, false, -26.28f}},
        {"near_skull_p0", {0, -26.10f, true,  -26.08f}},
        {"far_eyes_p0",   {0, -27.15f, false, -27.32f}},
        {"far_spore_p1",  {1, -27.15f, false, -27.10f}},
        {"far_skull_p0",  {0, -27.15f, true,  -27.12f}},
    };

    std::stable_sort(draws.begin(), draws.end(),
                     [](const Entry& a, const Entry& b) {
                         return m2TransparentBatchBefore(a.key, b.key);
                     });

    REQUIRE(draws[0].label == "far_skull_p0");
    REQUIRE(draws[1].label == "far_eyes_p0");
    REQUIRE(draws[2].label == "near_skull_p0");
    REQUIRE(draws[3].label == "near_eyes_p0");
    REQUIRE(draws[4].label == "far_spore_p1");
    REQUIRE(draws[5].label == "near_spore_p1");

    // Exhaustively verify strict weak ordering (irreflexive, asymmetric, transitive)
    // across mixed faded and unfaded keys so std::stable_sort never sees a cycle.
    const std::array<M2TransparentBatchKey, 8> sampleKeys = {{
        {-1, -20.0f, false, 0.0f},
        { 0, -27.15f, true,  -27.12f},
        { 0, -27.15f, false, -27.32f},
        { 0, -26.80f, false, 0.0f},
        { 0, -26.10f, true,  -26.08f},
        { 0, -26.10f, false, -26.28f},
        { 1, -27.15f, false, -27.10f},
        { 1, -26.10f, false, -26.05f},
    }};
    for (size_t i = 0; i < sampleKeys.size(); ++i) {
        REQUIRE_FALSE(m2TransparentBatchBefore(sampleKeys[i], sampleKeys[i]));
        for (size_t j = 0; j < sampleKeys.size(); ++j) {
            if (m2TransparentBatchBefore(sampleKeys[i], sampleKeys[j])) {
                REQUIRE_FALSE(m2TransparentBatchBefore(sampleKeys[j], sampleKeys[i]));
                for (size_t k = 0; k < sampleKeys.size(); ++k) {
                    if (m2TransparentBatchBefore(sampleKeys[j], sampleKeys[k])) {
                        REQUIRE(m2TransparentBatchBefore(sampleKeys[i], sampleKeys[k]));
                    }
                }
            }
        }
    }
}
