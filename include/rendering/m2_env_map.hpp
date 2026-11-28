#pragma once

#include <cmath>
#include <glm/glm.hpp>

namespace wowee::rendering {

/// Camera-space reflection UV for M2 environment-mapped batches
/// (textureCoordLookup == -1, e.g. Sunwell_Replica.m2 Submesh[3] soft dome).
///
/// Mirrors assets/shaders/m2.vert.glsl and assets/shaders/character.vert.glsl:
/// computes the camera-space reflection vector R = reflect(normalize(eyePos),
/// normalize(eyeNormal)) and maps R.xy to [0, 1]^2 via R.xy * 0.5 + 0.5.
inline glm::vec2 m2SphereEnvMapUV(const glm::vec3& eyePos, const glm::vec3& eyeNormal) {
    const float posLen2 = glm::dot(eyePos, eyePos);
    const glm::vec3 eyeDir = (posLen2 > 1e-20f)
        ? (eyePos / std::sqrt(posLen2))
        : glm::vec3(0.0f, 0.0f, -1.0f);

    const float normLen2 = glm::dot(eyeNormal, eyeNormal);
    const glm::vec3 n = (normLen2 > 1e-20f)
        ? (eyeNormal / std::sqrt(normLen2))
        : glm::vec3(0.0f, 0.0f, 1.0f);

    const glm::vec3 refl = glm::reflect(eyeDir, n);
    return glm::vec2(refl.x * 0.5f + 0.5f, refl.y * 0.5f + 0.5f);
}

} // namespace wowee::rendering
