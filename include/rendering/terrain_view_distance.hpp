#pragma once

#include <cassert>
#include <glm/glm.hpp>

namespace wowee::rendering {

// Terrain range is horizontal. Keep a chunk while any part of its bounding
// sphere overlaps the range; a center-only test clips nearby mountain faces.
inline bool terrainWithinViewDistance(const glm::vec3& center, float radius,
                                      const glm::vec3& camera, float viewDistance) {
    assert(radius >= 0.0f && viewDistance > 0.0f);
    const glm::vec2 delta = glm::vec2(center - camera);
    const float reach = viewDistance + radius;
    return glm::dot(delta, delta) <= reach * reach;
}

// Planar view-space far-clip test matching terrain.frag.glsl (eyeDepth <= farclip)
// and Native TBC 2.4.3's hardware far plane. Off-axis mountain chunks near the
// edges/corners of a 16:9 viewport have 2D radial distance > viewDistance while
// still sitting in front of the planar farclip plane; culling them by a 2D circle
// opens stair-stepped chunk holes along mountain silhouettes.
inline bool terrainWithinViewPlane(const glm::vec3& center, float radius,
                                   const glm::vec3& cameraPos,
                                   const glm::vec3& cameraForward,
                                   float viewDistance) {
    assert(radius >= 0.0f && viewDistance > 0.0f);
    const float fwdLenSq = glm::dot(cameraForward, cameraForward);
    if (fwdLenSq <= 1e-8f) {
        return terrainWithinViewDistance(center, radius, cameraPos, viewDistance);
    }
    const glm::vec3 delta = center - cameraPos;
    const glm::vec3 fwd = cameraForward * glm::inversesqrt(fwdLenSq);
    if (glm::dot(delta, fwd) - radius > viewDistance) {
        return false;
    }
    const float maxRadialReach = viewDistance * 2.0f + radius;
    return glm::dot(delta, delta) <= maxRadialReach * maxRadialReach;
}

} // namespace wowee::rendering
