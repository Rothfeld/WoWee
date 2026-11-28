#include <catch_amalgamated.hpp>
#include "rendering/m2_blend_mode.hpp"
#include "rendering/m2_env_map.hpp"
#include "pipeline/m2_loader.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace wowee::rendering;

TEST_CASE("m2SphereEnvMapUV computes camera-space reflection vector UV", "[m2_env_map]") {
    // Center normal facing directly at camera maps to texture center (0.5, 0.5).
    const glm::vec2 center = m2SphereEnvMapUV(glm::vec3(0.0f, 0.0f, -5.0f), glm::vec3(0.0f, 0.0f, 1.0f));
    REQUIRE(center.x == Catch::Approx(0.5f).margin(1e-5f));
    REQUIRE(center.y == Catch::Approx(0.5f).margin(1e-5f));

    // Upper-right surface normal reflects into +X, +Y (u > 0.5, v > 0.5).
    const glm::vec2 upperRight = m2SphereEnvMapUV(
        glm::vec3(1.0f, 1.0f, -5.0f), glm::normalize(glm::vec3(0.6f, 0.5f, 0.62f)));
    REQUIRE(upperRight.x > 0.7f);
    REQUIRE(upperRight.y > 0.6f);

    // Grazing silhouette folds back toward eyeDir rather than saturating at 1.0,
    // matching Native TBC 2.4.3's bright crescent slightly inward from the rim.
    const glm::vec2 midRight = m2SphereEnvMapUV(
        glm::vec3(1.5f, 0.0f, -5.0f), glm::normalize(glm::vec3(0.707f, 0.0f, 0.707f)));
    const glm::vec2 grazingRight = m2SphereEnvMapUV(
        glm::vec3(1.5f, 0.0f, -5.0f), glm::normalize(glm::vec3(0.99f, 0.0f, 0.14f)));
    REQUIRE(midRight.x > grazingRight.x);

    // Degenerate zero-length inputs stay finite without NaN.
    const glm::vec2 zeroInput = m2SphereEnvMapUV(glm::vec3(0.0f), glm::vec3(0.0f));
    REQUIRE(std::isfinite(zeroInput.x));
    REQUIRE(std::isfinite(zeroInput.y));

    // Modulate (5) and Modulate2x (6) never use alpha-test fallback even on
    // opaque DXT1 textures (alphaDepth == 0, e.g. SUNWELL_REPLICA_EFFECT.BLP);
    // forcing cutout would reroute them off mod2xPipeline_ onto additivePipeline_.
    REQUIRE_FALSE(m2BatchNeedsAlphaTest(M2_BLEND_MODULATE, false));
    REQUIRE_FALSE(m2BatchNeedsAlphaTest(M2_BLEND_MODULATE2X, false));
    REQUIRE_FALSE(m2BatchNeedsAlphaTest(M2_BLEND_MODULATE, true));
    REQUIRE_FALSE(m2BatchNeedsAlphaTest(M2_BLEND_MODULATE2X, true));
    REQUIRE(m2BatchNeedsAlphaTest(M2_BLEND_ALPHA, false));
}

TEST_CASE("Sunwell_Replica.m2 Submesh 3 dome maps upper-right and lower-right into primary BLP lobe", "[m2_env_map][tbc_data]") {
    const char* dataDir = std::getenv("WOWEE_TBC_DATA_DIR");
    if (!dataDir || !*dataDir) {
        SKIP("WOWEE_TBC_DATA_DIR not set");
    }
    const std::filesystem::path m2Path =
        std::filesystem::path(dataDir) /
        "world/expansion01/doodads/sunwell/passivedoodads/sunwell/sunwell_replica.m2";
    REQUIRE(std::filesystem::exists(m2Path));

    std::ifstream in(m2Path, std::ios::binary | std::ios::ate);
    REQUIRE(in.is_open());
    const std::streamsize sz = in.tellg();
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(static_cast<size_t>(sz));
    REQUIRE(in.read(reinterpret_cast<char*>(bytes.data()), sz).good());

    const auto model = wowee::pipeline::M2Loader::load(bytes);
    REQUIRE(model.batches.size() == 4);
    const auto& domeBatch = model.batches[3];
    REQUIRE(domeBatch.materialIndex < model.materials.size());
    REQUIRE(model.materials[domeBatch.materialIndex].blendMode == 6);
    REQUIRE(domeBatch.textureUnit < model.textureCoordLookup.size());
    REQUIRE(model.textureCoordLookup[domeBatch.textureUnit] == -1);

    // Simulate camera looking at the Terrace of Light diorama from 5.93 yd.
    const glm::vec3 camPos(-1860.90f, 5424.90f, -8.30f);
    const glm::vec3 goPos(-1863.77f, 5430.10f, -9.95547f);
    const glm::mat4 view = glm::lookAt(camPos, goPos + glm::vec3(0.0f, 0.0f, 0.4f), glm::vec3(0.0f, 0.0f, 1.0f));
    const glm::mat4 modelMat = glm::rotate(glm::translate(glm::mat4(1.0f), goPos), 0.471239f, glm::vec3(0.0f, 0.0f, 1.0f));

    bool hitUpperRightLobe = false;
    bool hitLowerRightLobe = false;
    for (uint32_t i = domeBatch.indexStart; i < domeBatch.indexStart + domeBatch.indexCount; ++i) {
        const auto& v = model.vertices[model.indices[i]];
        const glm::vec3 worldPos = glm::vec3(modelMat * glm::vec4(v.position, 1.0f));
        const glm::vec3 worldNorm = glm::mat3(modelMat) * v.normal;
        const glm::vec3 eyePos = glm::vec3(view * glm::vec4(worldPos, 1.0f));
        const glm::vec3 eyeNorm = glm::normalize(glm::mat3(view) * worldNorm);
        if (glm::dot(eyeNorm, -glm::normalize(eyePos)) <= 0.05f) continue;

        const glm::vec2 uv = m2SphereEnvMapUV(eyePos, eyeNorm);
        REQUIRE(std::isfinite(uv.x));
        REQUIRE(std::isfinite(uv.y));
        // Primary gold lobe in SUNWELL_REPLICA_EFFECT.BLP sits around (u=0.75, v=0.63).
        if (eyePos.x > 0.5f && eyePos.y > 0.5f && uv.x > 0.65f && uv.x < 0.90f && uv.y > 0.55f && uv.y < 0.80f) {
            hitUpperRightLobe = true;
        }
        if (eyePos.x > 0.5f && eyePos.y < 0.5f && uv.x > 0.65f && uv.x < 0.90f && uv.y > 0.48f && uv.y < 0.75f) {
            hitLowerRightLobe = true;
        }
    }
    REQUIRE(hitUpperRightLobe);
    REQUIRE(hitLowerRightLobe);
}
