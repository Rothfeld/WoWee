#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace wowee::rendering {

// Sort key for Pass 2 transparent M2 batches across all visible instances.
// priorityPlane is the M2 batch's signed priorityPlane (negative draws under
// plane 0, positive draws over plane 0). Within the same plane, viewDepth is
// the primary depth scalar (more negative = further from camera = drawn
// earlier, back-to-front). When a placed M2 instance is distance-faded into
// Pass 2, viewDepth is the instance origin view-space Z, fadedOpaqueBase sorts
// solid/cutout base batches (blendMode <= 1, drawn with depth prepass + EQUAL
// alpha blend) ahead of additive/alpha overlays (e.g. swath_skull.m2 eye glow)
// on the same priority plane, and secondaryViewDepth preserves submesh depth
// order within each group.
struct M2TransparentBatchKey {
    int8_t priorityPlane = 0;
    float viewDepth = 0.0f;
    bool fadedOpaqueBase = false;
    float secondaryViewDepth = 0.0f;
    // Layered skybox M2 pass order (0 = outermost enclosing skybox drawn first,
    // higher = inner local skybox overlay drawn on top). Always 0 for world M2s.
    int32_t skyLayerOrder = 0;
};

inline bool m2TransparentBatchBefore(const M2TransparentBatchKey& a,
                                     const M2TransparentBatchKey& b) {
    if (a.skyLayerOrder != b.skyLayerOrder) {
        return a.skyLayerOrder < b.skyLayerOrder;
    }
    if (a.priorityPlane != b.priorityPlane) {
        return a.priorityPlane < b.priorityPlane;
    }
    if (a.viewDepth != b.viewDepth) {
        return a.viewDepth < b.viewDepth;
    }
    if (a.fadedOpaqueBase != b.fadedOpaqueBase) {
        return a.fadedOpaqueBase && !b.fadedOpaqueBase;
    }
    return a.secondaryViewDepth < b.secondaryViewDepth;
}

// Compute the mean radial distance from the model origin across a batch's
// indexed vertices. Camera-centered skybox M2s (skyMode == true) author
// concentric spherical/hemispherical shells around (0, 0, 0) (e.g.
// ShadowMoonSkyBox.m2 outer backdrop dome at r ~ 137.7 yd over meteors at
// r ~ 121..132 yd and cloud domes at r ~ 48..110 yd, CavernsOfTimeSky.m2
// star brightener at r ~ 161 yd over planets at r ~ 72..78 yd over asteroid
// belts at r ~ 12..17 yd). Symmetric shells have 3D centroids near (0, 0, 0),
// so planar view-space Z (-dot(sortCenter, camForward)) inverts outer shells
// in front of inner clouds when pitching upward and flips order on yaw turns.
template <typename PositionAtFn>
inline float m2ComputeSkyShellRadius(const uint16_t* indices,
                                     uint32_t totalIndices,
                                     uint32_t indexStart,
                                     uint32_t indexCount,
                                     uint32_t totalVertices,
                                     PositionAtFn&& positionAt) {
    if (!indices || indexCount == 0 || totalVertices == 0 || indexStart >= totalIndices) {
        return 0.0f;
    }
    const uint64_t end = std::min<uint64_t>(
        static_cast<uint64_t>(indexStart) + indexCount, totalIndices);
    double radiusSum = 0.0;
    uint32_t counted = 0;
    for (uint64_t i = indexStart; i < end; ++i) {
        const uint16_t vi = indices[i];
        if (vi >= totalVertices) {
            continue;
        }
        float vx = 0.0f;
        float vy = 0.0f;
        float vz = 0.0f;
        positionAt(vi, vx, vy, vz);
        radiusSum += std::sqrt(static_cast<double>(vx) * vx +
                               static_cast<double>(vy) * vy +
                               static_cast<double>(vz) * vz);
        ++counted;
    }
    return counted > 0 ? static_cast<float>(radiusSum / counted) : 0.0f;
}

// Effective Pass-2 sort depth within a priorityPlane (more negative draws first).
// Placed world M2s (skyMode == false) use planar view-space Z (modelView * point).z.
// Camera-centered skybox M2s (skyMode == true) use negative radial shell distance
// -skyShellRadius * instanceScale so concentric sky layers draw strictly outer-to-inner
// across all camera pitch and yaw angles.
inline float m2TransparentBatchSortDepth(bool skyMode,
                                         float planarViewZ,
                                         float skyShellRadius,
                                         float instanceScale = 1.0f) {
    if (skyMode && skyShellRadius > 0.0f) {
        const float effScale = instanceScale > 0.0f ? instanceScale : 1.0f;
        return -(skyShellRadius * effScale);
    }
    return planarViewZ;
}

// Blended character batches live on priority plane 0. Negative-plane M2
// batches draw before any blended character; plane-0 batches interleave with
// blended characters back-to-front by viewDepth; positive-plane batches flush
// all remaining blended characters first so they composite on top.
inline bool m2CharacterFlushBeforeBatch(const M2TransparentBatchKey& key,
                                        float& flushDepth) {
    if (key.priorityPlane < 0) {
        return false;
    }
    flushDepth = (key.priorityPlane > 0)
        ? std::numeric_limits<float>::infinity()
        : key.viewDepth;
    return true;
}

} // namespace wowee::rendering
