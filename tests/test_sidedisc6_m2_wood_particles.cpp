#include "tbc_data_test_util.hpp"
#include <catch_amalgamated.hpp>

#include "pipeline/m2_loader.hpp"
#include "rendering/m2_blend_mode.hpp"
#include "rendering/particle_emission.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

namespace {

std::filesystem::path findTbcAsset(const std::filesystem::path& relPath) {
    const std::filesystem::path root(wowee::test::tbcAssetPath());
    const std::filesystem::path candidate = root / relPath;
    if (std::filesystem::exists(candidate)) return candidate;
    return {};
}

std::vector<uint8_t> readBinaryFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    REQUIRE(in.is_open());
    const auto sz = static_cast<size_t>(in.tellg());
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(sz);
    if (sz > 0) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
    }
    return buf;
}

} // namespace

TEST_CASE("resolveIndoorGameObjectFog preserves interior MFOG for suspended indoor GameObjects",
          "[m2][fog][sidedisc6]") {
    using wowee::rendering::resolveIndoorGameObjectFog;

    // Outdoor GameObject (no WMO room, no indoor floor sample) stays on Light.dbc outdoor fog.
    CHECK_FALSE(resolveIndoorGameObjectFog(
        /*floorInteriorFog=*/false, /*hasCustomRig=*/false, /*wmoRoomInstance=*/0u));

    // Indoor GameObject standing on an interior WMO floor with exteriorBlend < 1.0 uses MFOG.
    CHECK(resolveIndoorGameObjectFog(
        /*floorInteriorFog=*/true, /*hasCustomRig=*/true, /*wmoRoomInstance=*/7706u));

    // Open entryway / foyer GameObject whose interior floor sample explicitly resolved
    // exteriorBlend == 1.0 (hasCustomRig == true, floorInteriorFog == false) keeps outdoor fog.
    CHECK_FALSE(resolveIndoorGameObjectFog(
        /*floorInteriorFog=*/false, /*hasCustomRig=*/true, /*wmoRoomInstance=*/7706u));

    // Suspended indoor GameObject above a deep lava chasm with no floor triangle within
    // sampleHeight (e.g. Ironforge Great Forge GO 5430 FORGELAVAA.m2 / GO 5258 FORGELAVAB.m2
    // or Molten Core GO 178107 LavaSteam.m2 / GO 178108 LavaParticleSplash.m2) preserves
    // interior WMO MFOG whenever interiorRoomAt confirmed wmoRoomInstance != 0.
    CHECK(resolveIndoorGameObjectFog(
        /*floorInteriorFog=*/false, /*hasCustomRig=*/false, /*wmoRoomInstance=*/7706u));
}

TEST_CASE("encodeRibbonAlphaAndFogMode round-trips alpha and interiorFog without changing vertex stride",
          "[m2][ribbon][fog][sidedisc6]") {
    using wowee::rendering::decodeRibbonAlphaAndFogMode;
    using wowee::rendering::encodeRibbonAlphaAndFogMode;

    for (const float alpha : {0.0f, -0.0f, 0.004f, 0.25f, 0.5f, 0.85f, 1.0f}) {
        const float encIndoor = encodeRibbonAlphaAndFogMode(alpha, /*interiorFog=*/true);
        CHECK(encIndoor >= 0.0f);
        const auto [decAlphaIn, decIndoor] = decodeRibbonAlphaAndFogMode(encIndoor);
        CHECK(decIndoor);
        CHECK(decAlphaIn == Catch::Approx(alpha).margin(1e-6f));

        const float encOutdoor = encodeRibbonAlphaAndFogMode(alpha, /*interiorFog=*/false);
        CHECK(encOutdoor < 0.0f);
        const auto [decAlphaOut, decOutdoor] = decodeRibbonAlphaAndFogMode(encOutdoor);
        CHECK_FALSE(decOutdoor);
        CHECK(decAlphaOut == Catch::Approx(alpha).margin(1e-6f));
    }

    // Out-of-range inputs clamp cleanly to [0, 1].
    const auto [clampedLo, modeLo] = decodeRibbonAlphaAndFogMode(
        encodeRibbonAlphaAndFogMode(-0.3f, false));
    CHECK_FALSE(modeLo);
    CHECK(clampedLo == Catch::Approx(0.0f));

    const auto [clampedHi, modeHi] = decodeRibbonAlphaAndFogMode(
        encodeRibbonAlphaAndFogMode(1.7f, true));
    CHECK(modeHi);
    CHECK(clampedHi == Catch::Approx(1.0f));
}

TEST_CASE("evaluateRibbonFragment matches TBC 2.4.3 M2Blend 0..6 and ChainModAdd fog rules",
          "[m2][ribbon][fog][sidedisc6]") {
    using wowee::rendering::computeParticleFogTerms;
    using wowee::rendering::evaluateRibbonFragment;
    using wowee::rendering::kRibbonBlendChainModAdd;
    using wowee::rendering::ParticleBlendPipeline;
    using wowee::rendering::particleBlendPipeline;

    const glm::vec3 mfogColor(0.39f, 0.25f, 0.22f);   // Ironforge Great Forge MFOG
    const glm::vec2 mfogRange(0.0f, 300.0f);
    const glm::vec3 outFogColor(0.65f, 0.72f, 0.85f); // Dun Morogh outdoor fog
    const glm::vec3 outFogParams(100.0f, 477.0f, 477.0f);

    // 50% indoor MFOG at 150 yd inside Ironforge vs 0% outdoor fog at 70 yd.
    const auto indoorHalfFog = computeParticleFogTerms(
        150.0f, /*interiorFog=*/true, mfogColor, mfogRange, outFogColor, outFogParams);
    REQUIRE(indoorHalfFog.visibility == Catch::Approx(0.5f));

    // 1. Alpha-blended ribbon (M2Blend 2, e.g. Shadowbolt_Missile.m2, StonesOfBinding.m2):
    // fogs RGB toward active fogColor (NOT toward black!) while keeping baseAlpha.
    const auto alphaRib = evaluateRibbonFragment(
        2, glm::vec4(0.10f, 0.05f, 0.15f, 0.80f), glm::vec3(1.0f), 0.75f, indoorHalfFog);
    REQUIRE_FALSE(alphaRib.discarded);
    CHECK(alphaRib.outColor.a == Catch::Approx(0.80f * 0.75f));
    CHECK(alphaRib.outColor.r == Catch::Approx(0.5f * 0.10f + 0.5f * mfogColor.r));
    CHECK(alphaRib.outColor.g == Catch::Approx(0.5f * 0.05f + 0.5f * mfogColor.g));
    CHECK(alphaRib.outColor.b == Catch::Approx(0.5f * 0.15f + 0.5f * mfogColor.b));

    // 2. Additive ribbons (M2Blend 3 NoAlphaAdd & M2Blend 4 Add, pipeline SRC_ALPHA, ONE):
    // attenuate toward black via foggedAlpha without adding fogColor; mode 3 forces tex.a = 1.
    const auto addNoAlpha = evaluateRibbonFragment(
        3, glm::vec4(1.0f, 0.6f, 0.2f, 0.25f), glm::vec3(1.0f), 0.8f, indoorHalfFog);
    REQUIRE_FALSE(addNoAlpha.discarded);
    CHECK(addNoAlpha.outColor.r == Catch::Approx(1.0f));
    CHECK(addNoAlpha.outColor.a == Catch::Approx(1.0f * 0.8f * 0.5f));

    const auto addAlpha = evaluateRibbonFragment(
        4, glm::vec4(1.0f, 0.6f, 0.2f, 0.25f), glm::vec3(1.0f), 0.8f, indoorHalfFog);
    REQUIRE_FALSE(addAlpha.discarded);
    CHECK(addAlpha.outColor.a == Catch::Approx(0.25f * 0.8f * 0.5f));

    // 3. Mod (M2Blend 5) and Mod2x (M2Blend 6, e.g. ShadowWordFumble_Head.m2 and
    // ShadowWordDominate_Chest.m2): route to Mod / Mod2x pipelines (never Additive!)
    // and fade toward neutral 1.0 / 0.5 under fog.
    CHECK(particleBlendPipeline(5) == ParticleBlendPipeline::Mod);
    CHECK(particleBlendPipeline(6) == ParticleBlendPipeline::Mod2x);

    const auto modRib = evaluateRibbonFragment(
        5, glm::vec4(0.2f, 0.1f, 0.3f, 1.0f), glm::vec3(1.0f), 0.5f, indoorHalfFog);
    REQUIRE_FALSE(modRib.discarded);
    // foggedAlpha = 1.0 * 0.5 * 0.5 = 0.25 -> mix(1.0, 0.2, 0.25) = 0.80
    CHECK(modRib.outColor.r == Catch::Approx(0.80f));
    CHECK(modRib.outColor.a == Catch::Approx(1.0f));

    const auto mod2xRib = evaluateRibbonFragment(
        6, glm::vec4(0.1f, 0.2f, 0.3f, 1.0f), glm::vec3(1.0f), 0.5f, indoorHalfFog);
    REQUIRE_FALSE(mod2xRib.discarded);
    // foggedAlpha = 0.25 -> mix(0.5, 0.1, 0.25) = 0.40
    CHECK(mod2xRib.outColor.r == Catch::Approx(0.40f));
    CHECK(mod2xRib.outColor.a == Catch::Approx(1.0f));

    // 4. SpellChainEffects ModAdd (7, pipeline DST_COLOR, ONE):
    const auto chainModAdd = evaluateRibbonFragment(
        static_cast<int>(kRibbonBlendChainModAdd),
        glm::vec4(0.8f, 0.4f, 1.0f, 0.5f),
        glm::vec3(0.6f, 0.6f, 0.6f),
        0.6f,
        indoorHalfFog);
    REQUIRE_FALSE(chainModAdd.discarded);
    CHECK(chainModAdd.outColor.r == Catch::Approx(0.8f * 0.6f * (0.5f * 0.5f)));

    // 5. Outdoor ribbon beyond outdoorFogParams.y discards, whereas an indoor ribbon
    // at the same depth inside a large WMO cavern stays visible under MFOG.
    const auto outdoorPastEnd = computeParticleFogTerms(
        500.0f, /*interiorFog=*/false, mfogColor, mfogRange, outFogColor, outFogParams);
    CHECK(outdoorPastEnd.culledPastOutdoorFogEnd);
    CHECK(evaluateRibbonFragment(2, glm::vec4(1.0f), glm::vec3(1.0f), 1.0f, outdoorPastEnd).discarded);

    const glm::vec2 largeCavernMfog(0.0f, 600.0f);
    const auto indoorAt500 = computeParticleFogTerms(
        500.0f, /*interiorFog=*/true, mfogColor, largeCavernMfog, outFogColor, outFogParams);
    CHECK_FALSE(indoorAt500.culledPastOutdoorFogEnd);
    CHECK_FALSE(evaluateRibbonFragment(2, glm::vec4(1.0f), glm::vec3(1.0f), 1.0f, indoorAt500).discarded);
}

TEST_CASE("Shipped TBC barrel, Ironforge forge, Molten Core steam/splash, and Mod2x ribbon M2 assets parse cleanly",
          "[m2][assets][sidedisc6]") {
    using wowee::pipeline::M2Loader;

    const auto barrelPath = findTbcAsset("world/azeroth/westfall/passivedoodads/barrel/westfallbarrel01.m2");
    if (barrelPath.empty()) {
        SKIP("Extracted TBC M2 assets not present on this machine");
    }

    // 1. Northshire westfallbarrel01.m2: 1 standard opaque lit batch, no authored lights or tint.
    {
        const auto barrel = M2Loader::load(readBinaryFile(barrelPath));
        REQUIRE(barrel.batches.size() == 1);
        REQUIRE(barrel.materials.size() == 1);
        CHECK(barrel.materials[0].flags == 0u);
        CHECK(barrel.materials[0].blendMode == 0u);
        CHECK(barrel.batches[0].colorIndex == 0xFFFFu);
        CHECK(barrel.lights.empty());
    }

    // 2. Ironforge LAVAPOTS.M2: authored color[0..1] = (1.0, 0.894, 0.855), 4700 ms global sequence,
    // unlit M2_BLEND_ALPHA_KEY (1) molten pour batches #1 and #3.
    {
        const auto potsPath = findTbcAsset("world/khazmodan/ironforge/passivedoodads/lavasteam/lavapots.m2");
        REQUIRE_FALSE(potsPath.empty());
        const auto pots = M2Loader::load(readBinaryFile(potsPath));
        REQUIRE(pots.globalSequenceDurations.size() == 1);
        CHECK(pots.globalSequenceDurations[0] == 4700u);
        REQUIRE(pots.colorRGB.size() == 2);
        CHECK(pots.colorRGB[0].r == Catch::Approx(1.0f).margin(0.01f));
        CHECK(pots.colorRGB[0].g == Catch::Approx(0.894f).margin(0.01f));
        CHECK(pots.colorRGB[0].b == Catch::Approx(0.855f).margin(0.01f));
        REQUIRE(pots.batches.size() == 4);
        CHECK(pots.materials.at(pots.batches[1].materialIndex).blendMode == 1u);
        CHECK((pots.materials.at(pots.batches[1].materialIndex).flags & 0x01u) != 0u);
        CHECK(pots.materials.at(pots.batches[3].materialIndex).blendMode == 1u);
        CHECK((pots.materials.at(pots.batches[3].materialIndex).flags & 0x01u) != 0u);
    }

    // 3. Ironforge FORGELAVAA.M2 & FORGELAVAB.M2: unlit opaque molten-steel GameObjects.
    for (const char* rel : {
             "world/khazmodan/ironforge/passivedoodads/lavasteam/forgelavaa.m2",
             "world/khazmodan/ironforge/passivedoodads/lavasteam/forgelavab.m2"}) {
        const auto p = findTbcAsset(rel);
        REQUIRE_FALSE(p.empty());
        const auto m = M2Loader::load(readBinaryFile(p));
        REQUIRE(m.batches.size() == 1);
        REQUIRE_FALSE(m.materials.empty());
        CHECK(m.materials[0].blendMode == 0u);
        CHECK((m.materials[0].flags & 0x01u) != 0u);
        REQUIRE_FALSE(m.colorRGB.empty());
        CHECK(m.colorRGB[0].g == Catch::Approx(0.776f).margin(0.01f));
    }

    // 4. LavaSteam.m2 (8 additive 0x39 emitters) & LavaParticleSplash.m2 (3 M2Blend 2 alpha emitters).
    {
        const auto steam = M2Loader::load(readBinaryFile(
            findTbcAsset("world/khazmodan/ironforge/passivedoodads/lavasteam/lavasteam.m2")));
        REQUIRE(steam.particleEmitters.size() == 8);
        for (const auto& em : steam.particleEmitters) {
            CHECK(em.blendingType == 4u);
            CHECK((em.flags & wowee::rendering::kParticleOwnColor) != 0u);
            CHECK((em.flags & wowee::rendering::kParticleNoTrail) != 0u);
            CHECK((em.flags & wowee::rendering::kParticleScaledSprite) != 0u);
        }

        const auto splash = M2Loader::load(readBinaryFile(
            findTbcAsset("world/generic/passivedoodads/particleemitters/lavaparticlesplash.m2")));
        REQUIRE(splash.particleEmitters.size() == 3);
        for (const auto& em : splash.particleEmitters) {
            CHECK(em.blendingType == 2u);
        }
    }

    // 5. ShadowWordFumble_Head.m2 & ShadowWordDominate_Chest.m2: M2Blend 6 (Mod2x) ribbons.
    for (const char* rel : {
             "spells/shadowwordfumble_head.m2",
             "spells/shadowworddominate_chest.m2"}) {
        const auto p = findTbcAsset(rel);
        REQUIRE_FALSE(p.empty());
        const auto m = M2Loader::load(readBinaryFile(p));
        REQUIRE(m.ribbonEmitters.size() == 6);
        for (const auto& rib : m.ribbonEmitters) {
            const uint16_t blend = m.materials.at(rib.materialIndex).blendMode;
            CHECK(blend == 6u);
            CHECK(wowee::rendering::particleBlendPipeline(static_cast<uint8_t>(blend)) ==
                  wowee::rendering::ParticleBlendPipeline::Mod2x);
        }
    }
}
