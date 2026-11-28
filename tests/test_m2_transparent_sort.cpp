#include <catch_amalgamated.hpp>

#include "rendering/m2_transparent_sort.hpp"
#include "tbc_data_test_util.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using wowee::rendering::M2TransparentBatchKey;
using wowee::rendering::m2CharacterFlushBeforeBatch;
using wowee::rendering::m2ComputeSkyShellRadius;
using wowee::rendering::m2TransparentBatchBefore;
using wowee::rendering::m2TransparentBatchSortDepth;

namespace {

struct TaggedBatch {
    std::string label;
    M2TransparentBatchKey key;
};

template <typename T>
T readLe(const std::vector<uint8_t>& bytes, size_t offset) {
    REQUIRE(offset + sizeof(T) <= bytes.size());
    T out{};
    std::memcpy(&out, bytes.data() + offset, sizeof(T));
    return out;
}

struct ParsedSkyBatch {
    uint32_t batchIndex = 0;
    int8_t priorityPlane = 0;
    uint16_t blendMode = 0;
    std::array<float, 3> sortCenter{0.0f, 0.0f, 0.0f};
    float skyShellRadius = 0.0f;
    std::string textureName;
};

std::vector<ParsedSkyBatch> parseTbcSkyBatches(const std::vector<uint8_t>& bytes) {
    REQUIRE(bytes.size() >= 0xD0u);
    REQUIRE(std::memcmp(bytes.data(), "MD20", 4) == 0);
    const uint32_t version = readLe<uint32_t>(bytes, 4);
    REQUIRE(version < 264u);

    size_t c = 0x2Cu;
    auto r32 = [&]() -> uint32_t {
        const uint32_t v = readLe<uint32_t>(bytes, c);
        c += 4;
        return v;
    };

    (void)r32(); // nPlayable
    (void)r32(); // ofsPlayable
    (void)r32(); // nBones
    (void)r32(); // ofsBones
    (void)r32(); // nKeyBone
    (void)r32(); // ofsKeyBone
    const uint32_t nVerts = r32();
    const uint32_t ofsVerts = r32();
    const uint32_t nViews = r32();
    const uint32_t ofsViews = r32();
    (void)r32(); // nColors
    (void)r32(); // ofsColors
    const uint32_t nTex = r32();
    const uint32_t ofsTex = r32();
    (void)r32(); // nTrans
    (void)r32(); // ofsTrans
    c += 8;      // texture flipbooks
    (void)r32(); // nUVAnim
    (void)r32(); // ofsUVAnim
    (void)r32(); // nTexReplace
    (void)r32(); // ofsTexReplace
    const uint32_t nRenderFlags = r32();
    const uint32_t ofsRenderFlags = r32();
    (void)r32(); // nBoneLookup
    (void)r32(); // ofsBoneLookup
    const uint32_t nTexLookup = r32();
    const uint32_t ofsTexLookup = r32();

    REQUIRE(nViews >= 1u);
    std::vector<std::string> textures(nTex);
    for (uint32_t i = 0; i < nTex; ++i) {
        const uint32_t nameLen = readLe<uint32_t>(bytes, ofsTex + i * 16u + 8u);
        const uint32_t nameOfs = readLe<uint32_t>(bytes, ofsTex + i * 16u + 12u);
        if (nameLen > 0 && nameOfs + nameLen <= bytes.size()) {
            const char* raw = reinterpret_cast<const char*>(bytes.data() + nameOfs);
            size_t len = 0;
            while (len < nameLen && raw[len] != '\0') ++len;
            textures[i].assign(raw, len);
        }
    }

    std::vector<uint16_t> texLookup(nTexLookup);
    for (uint32_t i = 0; i < nTexLookup; ++i) {
        texLookup[i] = readLe<uint16_t>(bytes, ofsTexLookup + i * 2u);
    }
    std::vector<uint16_t> blendModes(nRenderFlags);
    for (uint32_t i = 0; i < nRenderFlags; ++i) {
        blendModes[i] = readLe<uint16_t>(bytes, ofsRenderFlags + i * 4u + 2u);
    }

    const uint32_t nIndices = readLe<uint32_t>(bytes, ofsViews + 0u);
    const uint32_t ofsIndices = readLe<uint32_t>(bytes, ofsViews + 4u);
    const uint32_t nTriangles = readLe<uint32_t>(bytes, ofsViews + 8u);
    const uint32_t ofsTriangles = readLe<uint32_t>(bytes, ofsViews + 12u);
    const uint32_t nSubmeshes = readLe<uint32_t>(bytes, ofsViews + 24u);
    const uint32_t ofsSubmeshes = readLe<uint32_t>(bytes, ofsViews + 28u);
    const uint32_t nBatches = readLe<uint32_t>(bytes, ofsViews + 32u);
    const uint32_t ofsBatches = readLe<uint32_t>(bytes, ofsViews + 36u);

    std::vector<uint16_t> vertLookup(nIndices);
    for (uint32_t i = 0; i < nIndices; ++i) {
        vertLookup[i] = readLe<uint16_t>(bytes, ofsIndices + i * 2u);
    }
    std::vector<uint16_t> resolvedIndices(nTriangles);
    for (uint32_t i = 0; i < nTriangles; ++i) {
        const uint16_t localIdx = readLe<uint16_t>(bytes, ofsTriangles + i * 2u);
        resolvedIndices[i] = localIdx < vertLookup.size() ? vertLookup[localIdx] : 0u;
    }

    const size_t subStride = version >= 260u ? 48u : 32u;
    std::vector<ParsedSkyBatch> out;
    out.reserve(nBatches);
    for (uint32_t b = 0; b < nBatches; ++b) {
        const size_t bOfs = ofsBatches + b * 24u;
        ParsedSkyBatch entry;
        entry.batchIndex = b;
        entry.priorityPlane = readLe<int8_t>(bytes, bOfs + 1u);
        const uint16_t subIdx = readLe<uint16_t>(bytes, bOfs + 4u);
        const uint16_t matIdx = readLe<uint16_t>(bytes, bOfs + 10u);
        const uint16_t texCombo = readLe<uint16_t>(bytes, bOfs + 16u);
        REQUIRE(subIdx < nSubmeshes);
        if (matIdx < blendModes.size()) {
            entry.blendMode = blendModes[matIdx];
        }
        if (texCombo < texLookup.size() && texLookup[texCombo] < textures.size()) {
            entry.textureName = textures[texLookup[texCombo]];
        }

        const size_t sOfs = ofsSubmeshes + subIdx * subStride;
        const uint16_t indexStart = readLe<uint16_t>(bytes, sOfs + 8u);
        const uint16_t indexCount = readLe<uint16_t>(bytes, sOfs + 10u);
        const size_t scOfs = sOfs + (version >= 260u ? 32u : 20u);
        entry.sortCenter = {
            readLe<float>(bytes, scOfs + 0u),
            readLe<float>(bytes, scOfs + 4u),
            readLe<float>(bytes, scOfs + 8u),
        };
        entry.skyShellRadius = m2ComputeSkyShellRadius(
            resolvedIndices.data(),
            static_cast<uint32_t>(resolvedIndices.size()),
            indexStart,
            indexCount,
            nVerts,
            [&](uint16_t vi, float& vx, float& vy, float& vz) {
                const size_t vOfs = ofsVerts + static_cast<size_t>(vi) * 48u;
                vx = readLe<float>(bytes, vOfs + 0u);
                vy = readLe<float>(bytes, vOfs + 4u);
                vz = readLe<float>(bytes, vOfs + 8u);
            });
        out.push_back(std::move(entry));
    }
    return out;
}

float planarViewZForPitchYaw(const std::array<float, 3>& p, float pitchRad, float yawRad) {
    const float fx = std::cos(pitchRad) * std::cos(yawRad);
    const float fy = std::cos(pitchRad) * std::sin(yawRad);
    const float fz = std::sin(pitchRad);
    return -(p[0] * fx + p[1] * fy + p[2] * fz);
}

} // namespace

TEST_CASE("M2 transparent batch sort orders by priorityPlane before viewDepth", "[m2][transparent_sort]") {
    std::vector<TaggedBatch> batches = {
        {"beam_prio3_far",   {3, -50.0f}},
        {"pool_prio0_near",  {0, -18.0f}},
        {"under_prio_neg",   {-1, -1.0f}},
        {"beam_prio2_mid",   {2, -30.0f}},
        {"pool_prio0_far",   {0, -22.0f}},
    };

    std::stable_sort(batches.begin(), batches.end(),
                     [](const TaggedBatch& a, const TaggedBatch& b) {
                         return m2TransparentBatchBefore(a.key, b.key);
                     });

    REQUIRE(batches[0].label == "under_prio_neg");
    REQUIRE(batches[1].label == "pool_prio0_far");
    REQUIRE(batches[2].label == "pool_prio0_near");
    REQUIRE(batches[3].label == "beam_prio2_mid");
    REQUIRE(batches[4].label == "beam_prio3_far");
}

TEST_CASE("Sunwell pool sorts before Sunwell_BeamFX batches when looking down", "[m2][transparent_sort]") {
    // SPELLS\SUNWELL_GROUNDFX.m2 sits at z=28.26 with submesh sortCenter z=-0.28 -> world z=27.92.
    // spells\Sunwell_BeamFX.m2 sits at z=27.69 (scale 2) with submesh sortCenters z=+0.43..+136.93
    // -> world z=28.55..301.55, plus priorityPlane 2 & 3 on its vertical beam billboards.
    // Looking down at -20 deg from (1680, 628, 33): view.z = -dot(P - cam, forward).
    const float pitch = -20.0f * 3.14159265f / 180.0f;
    const float fx = std::cos(pitch);
    const float fz = std::sin(pitch);
    auto viewZ = [&](float x, float z) {
        return m2TransparentBatchSortDepth(
            /*skyMode=*/false,
            -((x - 1680.0f) * fx + (z - 33.0f) * fz),
            /*skyShellRadius=*/95.23f,
            /*instanceScale=*/2.0f);
    };

    std::vector<TaggedBatch> batches = {
        {"beam_ground_glow", {0, viewZ(1698.94f, 28.55f)}},
        {"beam_tower",       {0, viewZ(1698.94f, 301.55f)}},
        {"beam_up_p2",       {2, viewZ(1698.94f, 45.99f)}},
        {"beam_up_p3",       {3, viewZ(1698.94f, 199.51f)}},
        {"groundfx_alpha",   {0, viewZ(1698.90f, 27.92f)}},
    };

    std::stable_sort(batches.begin(), batches.end(),
                     [](const TaggedBatch& a, const TaggedBatch& b) {
                         return m2TransparentBatchBefore(a.key, b.key);
                     });

    // Alpha-blended Sunwell pool must draw first so additive Sunwell_BeamFX layers
    // saturate over it instead of the pool alpha-blending yellow over the white glow.
    REQUIRE(batches[0].label == "groundfx_alpha");
    REQUIRE(batches[3].label == "beam_up_p2");
    REQUIRE(batches[4].label == "beam_up_p3");
}

TEST_CASE("Blended characters interleave on priority plane 0 and flush before positive planes", "[m2][transparent_sort]") {
    float flushDepth = 0.0f;
    REQUIRE_FALSE(m2CharacterFlushBeforeBatch({-1, -5.0f}, flushDepth));

    REQUIRE(m2CharacterFlushBeforeBatch({0, -14.5f}, flushDepth));
    REQUIRE(flushDepth == Catch::Approx(-14.5f));

    REQUIRE(m2CharacterFlushBeforeBatch({2, -40.0f}, flushDepth));
    REQUIRE(std::isinf(flushDepth));
    REQUIRE(flushDepth > 0.0f);
}

TEST_CASE("Skybox concentric shells sort outer-to-inner across upward pitch angles", "[m2][transparent_sort][skybox]") {
    // Synthetic concentric dome + inner upper-hemisphere cloud ring:
    // Outer dome wraps symmetrically around (0,0,0) at r = 138 yd -> sortCenter = (0,0,0).
    // Inner cloud ring sits overhead at r = 82 yd -> sortCenter = (0,0,35).
    const std::array<std::array<float, 3>, 4> verts = {{
        { 138.0f,   0.0f,   0.0f},
        {-138.0f,   0.0f,   0.0f},
        {   0.0f,  74.0f,  35.4f},
        {   0.0f, -74.0f,  35.4f},
    }};
    const std::array<uint16_t, 6> indices = {0, 1, 0, 2, 3, 2};
    const float outerR = m2ComputeSkyShellRadius(
        indices.data(), 6, 0, 3, 4,
        [&](uint16_t vi, float& x, float& y, float& z) {
            x = verts[vi][0]; y = verts[vi][1]; z = verts[vi][2];
        });
    const float innerR = m2ComputeSkyShellRadius(
        indices.data(), 6, 3, 3, 4,
        [&](uint16_t vi, float& x, float& y, float& z) {
            x = verts[vi][0]; y = verts[vi][1]; z = verts[vi][2];
        });
    CHECK(outerR == Catch::Approx(138.0f).margin(0.01f));
    CHECK(innerR == Catch::Approx(82.03f).margin(0.05f));

    for (float pitchDeg : {-30.0f, 0.0f, 15.0f, 45.0f, 75.0f, 89.0f}) {
        const float pitchRad = pitchDeg * 3.14159265f / 180.0f;
        const float outerPlanarZ = planarViewZForPitchYaw({0.0f, 0.0f, 0.0f}, pitchRad, 0.0f);
        const float innerPlanarZ = planarViewZForPitchYaw({0.0f, 0.0f, 35.0f}, pitchRad, 0.0f);
        if (pitchDeg > 0.0f) {
            // Confirm planar Z alone inverted the shells when looking up:
            CHECK(innerPlanarZ < outerPlanarZ);
        }
        const M2TransparentBatchKey outerKey{
            0, m2TransparentBatchSortDepth(true, outerPlanarZ, outerR, 1.0f)};
        const M2TransparentBatchKey innerKey{
            0, m2TransparentBatchSortDepth(true, innerPlanarZ, innerR, 1.0f)};
        CHECK(m2TransparentBatchBefore(outerKey, innerKey));
    }
}

TEST_CASE("Shipped TBC ShadowMoonSkyBox and Outland/CoT skyboxes sort outer domes behind clouds at all pitches",
          "[m2][transparent_sort][skybox][tbc]") {
    SECTION("ShadowMoonSkyBox.m2 Batch 2 outer dome draws before all 8 cloud layers and all meteors") {
        const auto bytes = wowee::test::readTbcData("environments/stars/shadowmoonskybox.m2");
        const auto batches = parseTbcSkyBatches(bytes);
        REQUIRE(batches.size() == 125u);

        // Batch 2 is the full-sphere [16, 47, 0] sky cap (r ~ 137.7 yd, sortCenter ~ (-2.9, -2.2, 0)).
        REQUIRE(batches[2].blendMode == 2u);
        CHECK(batches[2].skyShellRadius > 136.0f);

        for (float pitchDeg : {0.0f, 12.0f, 28.0f, 48.0f, 68.0f, 85.0f}) {
            const float pitchRad = pitchDeg * 3.14159265f / 180.0f;
            struct DrawOrderEntry {
                uint32_t batchIndex;
                M2TransparentBatchKey key;
            };
            std::vector<DrawOrderEntry> order;
            order.reserve(batches.size());
            for (const auto& b : batches) {
                if (b.blendMode < 2u) continue;
                const float planarZ = planarViewZForPitchYaw(b.sortCenter, pitchRad, -0.12942f);
                order.push_back({
                    b.batchIndex,
                    {b.priorityPlane, m2TransparentBatchSortDepth(true, planarZ, b.skyShellRadius, 1.0f)}});
            }
            std::stable_sort(order.begin(), order.end(),
                             [](const DrawOrderEntry& a, const DrawOrderEntry& b) {
                                 return m2TransparentBatchBefore(a.key, b.key);
                             });

            auto rankOf = [&](uint32_t batchIdx) -> size_t {
                for (size_t i = 0; i < order.size(); ++i) {
                    if (order[i].batchIndex == batchIdx) return i;
                }
                FAIL("Missing batch index " << batchIdx);
                return 0;
            };

            const size_t domeRank = rankOf(2);
            // Every SHADOWMOONSKY_CLOUDS_A (3, 16) and SHADOWMOONSKY_CLOUDS_B (29, 30, 31, 44, 45, 46)
            // batch must draw strictly AFTER Batch 2's outer backdrop dome!
            for (uint32_t cloudBatch : {3u, 16u, 29u, 30u, 31u, 44u, 45u, 46u}) {
                CHECK(domeRank < rankOf(cloudBatch));
            }
            // All alpha-blended meteor bodies (blendMode == 2, batch != 2) also sit inside r ~ 121..132 yd
            // and must draw after Batch 2 rather than being painted over by it.
            for (const auto& b : batches) {
                if (b.batchIndex == 2u || b.blendMode != 2u) continue;
                CHECK(domeRank < rankOf(b.batchIndex));
            }
        }
    }

    SECTION("CavernsOfTimeSky.m2 sorts StarBrightener -> Planets -> AsteroidBelts") {
        const auto bytes = wowee::test::readTbcData("environments/stars/cavernsoftimesky.m2");
        const auto batches = parseTbcSkyBatches(bytes);
        REQUIRE(batches.size() == 16u);
        // Batch 15: STARBRIGHTENER.BLP (r ~ 161.1), Batches 0..4: Planets (r ~ 71.9..77.8),
        // Batches 6, 8, 7: AsteroidBelts (r ~ 17.2, 13.7, 12.4).
        CHECK(batches[15].skyShellRadius > 160.0f);
        for (uint32_t planet : {0u, 1u, 2u, 3u, 4u}) {
            CHECK(batches[15].skyShellRadius > batches[planet].skyShellRadius);
            for (uint32_t belt : {6u, 7u, 8u}) {
                CHECK(batches[planet].skyShellRadius > batches[belt].skyShellRadius);
            }
        }
    }

    SECTION("HellfireSkyBox.m2 and NetherstormSkyBox.m2 sort star brighteners & galaxies behind foreground clouds") {
        const auto hf = parseTbcSkyBatches(wowee::test::readTbcData("environments/stars/hellfireskybox.m2"));
        REQUIRE(hf.size() == 34u);
        // Prio 1: STARBRIGHTENERMEDIUM (11, 13, 15, 17, 23, 33) > GALAXY_01 (25) > PLANET03 (24) > PLANET01 (4) > PLANET04 (18)
        CHECK(hf[17].skyShellRadius > hf[25].skyShellRadius);
        CHECK(hf[25].skyShellRadius > hf[24].skyShellRadius);
        CHECK(hf[24].skyShellRadius > hf[4].skyShellRadius);
        CHECK(hf[4].skyShellRadius > hf[18].skyShellRadius);
        // Prio 2: Lowerdome_FogCurtain (28) > HELLFIRESKYNEBULA01 (27) > HELLFIRESKYNEBULA01SMALL (26)
        CHECK(hf[28].skyShellRadius > hf[27].skyShellRadius);
        CHECK(hf[27].skyShellRadius > hf[26].skyShellRadius);

        const auto ns = parseTbcSkyBatches(wowee::test::readTbcData("environments/stars/netherstormskybox.m2"));
        REQUIRE(ns.size() == 39u);
        // Prio 2: GALAXY_02 (batch 1, r ~ 129.1) draws behind NETHERSTORMCLOUDS01 (batch 38, r ~ 82.2; batch 8, r ~ 45.3)
        CHECK(ns[1].skyShellRadius > ns[38].skyShellRadius);
        CHECK(ns[38].skyShellRadius > ns[8].skyShellRadius);
    }

    SECTION("BladesedgeNightElfSkyBox.m2 animated cloud rings sort dynamically by bone-scaled shell radius") {
        const auto be = parseTbcSkyBatches(wowee::test::readTbcData("environments/stars/bladesedgenightelfskybox.m2"));
        REQUIRE(be.size() == 18u);
        // Batches 16 (bone 1, r ~ 47.3), 6 (bone 2, r ~ 54.5), 7 (bone 3, r ~ 66.4) share priorityPlane = 3.
        // At t = 11.1 s (bone 1 scale = 1.6152, bone 2 = 0.6572, bone 3 = 0.7582), batch 16 expands outside
        // batches 6 and 7 and must draw first when skyShellRadius is scaled by the active bone scale.
        CHECK(be[16].priorityPlane == 3);
        CHECK(be[6].priorityPlane == 3);
        CHECK(be[7].priorityPlane == 3);
        const float d16 = m2TransparentBatchSortDepth(true, 0.0f, be[16].skyShellRadius, 1.6152f);
        const float d6 = m2TransparentBatchSortDepth(true, 0.0f, be[6].skyShellRadius, 0.6572f);
        const float d7 = m2TransparentBatchSortDepth(true, 0.0f, be[7].skyShellRadius, 0.7582f);
        CHECK(m2TransparentBatchBefore({3, d16}, {3, d7}));
        CHECK(m2TransparentBatchBefore({3, d7}, {3, d6}));
    }

    SECTION("Layered skybox instances sort outer-before-inner via skyLayerOrder without interleaving") {
        // Outermost enclosing skybox (skyLayerOrder = 0, e.g. BladesEdgeSkyBox orange clouds at
        // priorityPlane = 3, r = 45) must draw completely before inner local skybox overlay
        // (skyLayerOrder = 1, e.g. BladesedgeNightElfSkyBox purple clouds at priorityPlane = 2, r = 120).
        M2TransparentBatchKey outerCloud{3, -45.0f, false, 0.0f, 0};
        M2TransparentBatchKey innerCloud{2, -120.0f, false, 0.0f, 1};
        CHECK(m2TransparentBatchBefore(outerCloud, innerCloud));
        CHECK_FALSE(m2TransparentBatchBefore(innerCloud, outerCloud));
    }
}
