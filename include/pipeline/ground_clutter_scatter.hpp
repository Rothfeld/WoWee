#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include <glm/glm.hpp>

#include "core/coordinates.hpp"
#include "pipeline/adt_alpha.hpp"
#include "pipeline/adt_loader.hpp"

namespace wowee {
namespace pipeline {

/// Minimal DBC effect record needed by the ground-clutter scatterer.
struct GroundClutterEffectSpec {
    std::array<uint32_t, 4> doodadIds{};
    std::array<uint32_t, 4> weights{};
    uint32_t density = 0;
};

/// One scattered detail doodad in chunk-local quad coordinates ([0, 8) x [0, 8)).
struct GroundClutterSample {
    int qx = 0;
    int qy = 0;
    float fracX = 0.0f;
    float fracY = 0.0f;
    uint32_t doodadId = UINT32_MAX;
    float yaw = 0.0f;
    float scale = 1.0f;
};

/// Minimum terrain normal Z (cos(slope)) that holds ground-effect clutter.
/// Steep rocky slopes and cliff faces (~>38.7 deg) stay bare in TBC 2.4.3 even
/// when their dominant paint layer carries a non-zero GroundEffectTexture id.
inline constexpr float kGroundClutterMinNormalZ = 0.78f;

/// Quad-center terrain normal Z from MCNR ([-127, 127] -> [-1, 1]).
/// Returns 1.0 when normals are absent/unpopulated (e.g. synthetic flat chunks).
inline float chunkQuadNormalZ(const MapChunk& chunk, int qy, int qx) {
    const size_t idx = static_cast<size_t>(9 + qy * 17 + qx);
    if (idx * 3 + 2 >= chunk.normals.size()) return 1.0f;
    const int8_t nx = chunk.normals[idx * 3 + 0];
    const int8_t ny = chunk.normals[idx * 3 + 1];
    const int8_t nz = chunk.normals[idx * 3 + 2];
    if (nx == 0 && ny == 0 && nz == 0) return 1.0f;
    return static_cast<float>(nz) / 127.0f;
}

/// Convert WoWee's ground-clutter density scale (0%..150% UI slider = 0.0..1.5,
/// up to 6.0 = 256 via console) into TBC 2.4.3's `groundEffectDensity`
/// (24 default = 56.25%, 64 max UI slider = 150%, 256 console maximum).
inline float effectiveGroundEffectDensity(float groundClutterDensityScale) {
    return std::clamp(groundClutterDensityScale, 0.0f, 6.0f) * (64.0f / 1.5f);
}

inline uint32_t mixGroundClutterSeed(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

/// Decompose `R_tilt((0,0,1) -> surfaceNormal) * Rz(yawRadians)` into exact
/// `(ex, ey, ez)` radians for `rendering::placementModelMatrix` (`Rz(ez)*Ry(ey)*Rx(ex)`).
/// Native TBC 2.4.3 tilts all `GroundEffectDoodad` instances perpendicular to the
/// terrain triangle normal so flat rock domes (`BstRoc01/02`) and slope shrubs sit
/// flush on hillsides rather than having their uphill half buried underground.
inline glm::vec3 groundClutterSlopeEuler(const glm::vec3& surfaceNormal, float yawRadians) {
    const float lenSq = glm::dot(surfaceNormal, surfaceNormal);
    if (lenSq <= 1e-8f) {
        return glm::vec3(0.0f, 0.0f, yawRadians);
    }
    const glm::vec3 n = surfaceNormal * (1.0f / std::sqrt(lenSq));
    if (n.z <= -0.9999f) {
        return glm::vec3(core::coords::PI, 0.0f, yawRadians);
    }
    const float k = 1.0f / (1.0f + n.z);
    const float cyw = std::cos(yawRadians);
    const float syw = std::sin(yawRadians);
    const float d0 = n.x * cyw + n.y * syw;
    const float c0x = cyw - n.x * d0 * k;
    const float c0y = syw - n.y * d0 * k;
    const float c0z = -d0;
    const float c1z = n.x * syw - n.y * cyw;
    const float ey = std::asin(std::clamp(-c0z, -1.0f, 1.0f));
    const float ez = std::atan2(c0y, c0x);
    const float ex = std::atan2(c1z, n.z);
    return glm::vec3(ex, ey, ez);
}

/// Scatter ground-effect detail doodads across one 8x8 MCNK chunk.
///
/// TBC 2.4.3's `groundEffectDensity` (16..64 on the UI slider, 24 default,
/// up to 256 via console) is the per-quad clump activation probability
/// `clamp(N / 256, 0, 1)` across the chunk's 64 terrain quads (`4.17 x 4.17 yd`):
///   - Each valid growing quad `(qx, qy)` rolls one deterministic activation
///     check against `N / 256` (`4/64 = 6.25%` at N=16, `6/64 = 9.375%` at N=24,
///     `10/64 = 15.625%` at N=40, `16/64 = 25.0%` at N=64, `32/64 = 50.0%` at
///     N=128, `64/64 = 100.0%` at N=256).
///   - Every activated quad spawns a full meadow clump of `ge.density` (`8` in
///     Deadwind/Elwynn/Barrens, `10` in Nagrand, `12` in Terokkar Forest) mixed
///     detail doodads uniformly within `[qx, qx+1) x [qy, qy+1)`.
///   - Expected tufts per growing quad = `ge.density * N / 256` (`48` tufts/chunk
///     at N=24 / density=8, `60` at N=24 / density=10, `72` at N=24 / density=12,
///     `160` at N=64 / density=10), producing authentic multi-tuft meadow patches
///     separated by open grass quads rather than isolated 1-tuft scatter.
///   - Because each quad compares its fixed deterministic roll against `N / 256`,
///     raising `groundEffectDensity` (16 -> 24 -> 40 -> 64 -> 128 -> 256)
///     activates strict supersets of quads while preserving every lower-density
///     clump identically.
///   - When MCAL alpha maps are present, each sample point (fracX, fracY) checks
///     the dominant painted terrain layer so tufts on mixed road-edge quads stay
///     off bare road/snow texels whose layer carries no ground-effect doodads.
template <typename LookupEffectFn, typename EmitFn>
size_t scatterChunkGroundClutter(const MapChunk& chunk,
                                 int tileX, int tileY, int cx, int cy,
                                 float groundClutterDensityScale,
                                 LookupEffectFn&& lookupEffect,
                                 EmitFn&& emit,
                                 size_t* outNoEffectMatch = nullptr) {
    if (!chunk.hasHeightMap() || chunk.layers.empty()) return 0;

    const float effectiveDensity = effectiveGroundEffectDensity(groundClutterDensityScale);
    if (effectiveDensity <= 0.0f) return 0;

    const uint32_t chunkKey =
        (static_cast<uint32_t>(tileX & 0x3F) << 20) |
        (static_cast<uint32_t>(tileY & 0x3F) << 14) |
        (static_cast<uint32_t>(cy & 0xF) << 10) |
        (static_cast<uint32_t>(cx & 0xF) << 6);

    // Decode MCAL alpha maps once per chunk when multi-layer alpha data is
    // present so individual tufts respect painted road/snow boundaries inside
    // mixed quads.
    const size_t nLayers = std::min<size_t>(chunk.layers.size(), 4);
    std::array<std::vector<uint8_t>, 4> layerAlphas;
    bool hasAlphaMaps = false;
    if (nLayers > 1 && !chunk.alphaMap.empty()) {
        for (size_t i = 1; i < nLayers; ++i) {
            if (decodeLayerAlpha(chunk, i, layerAlphas[i], 0)) {
                hasAlphaMaps = true;
            }
        }
    }

    auto dominantPaintedLayerAt = [&](float fracX, float fracY) -> size_t {
        const float u = std::clamp(fracX / 8.0f, 0.0f, 1.0f);
        const float v = std::clamp(fracY / 8.0f, 0.0f, 1.0f);
        float rem = 1.0f;
        size_t domLayer = 0;
        float domWeight = -1.0f;
        for (size_t i = nLayers; i-- > 1;) {
            const float a = layerAlphas[i].empty() ? 0.0f : sampleAlpha(layerAlphas[i], u, v);
            const float w = rem * a;
            if (w > domWeight) {
                domWeight = w;
                domLayer = i;
            }
            rem -= w;
        }
        if (std::max(rem, 0.0f) > domWeight) {
            domLayer = 0;
        }
        return domLayer;
    };

    constexpr float kTwoPi = 2.0f * core::coords::PI;
    constexpr float kRand16Max = 65535.0f;
    size_t attemptsTotal = 0;

    for (int cell = 0; cell < 64; ++cell) {
        const int qx = cell % 8;
        const int qy = cell / 8;

        if (chunk.isHole(qy, qx) || chunk.isEffectDisabled(qy, qx)) continue;
        if (chunkQuadNormalZ(chunk, qy, qx) < kGroundClutterMinNormalZ) continue;
        const size_t layerIdx = chunk.effectLayerFor(qy, qx);
        if (layerIdx >= chunk.layers.size()) continue;
        const auto& layer = chunk.layers[layerIdx];
        if (layer.effectId == 0) continue;

        const GroundClutterEffectSpec* ge = lookupEffect(layer.effectId);
        if (!ge) {
            if (outNoEffectMatch) ++(*outNoEffectMatch);
            continue;
        }

        const uint32_t totalWeight = ge->weights[0] + ge->weights[1] + ge->weights[2] + ge->weights[3];
        if (ge->density == 0 || totalWeight == 0) continue;

        const uint32_t cellSeed = mixGroundClutterSeed((chunkKey | static_cast<uint32_t>(cell)) ^ 0xA511E9B3u);
        const float quadProb = std::clamp(effectiveDensity / 256.0f, 0.0f, 1.0f);

        uint32_t candidateSlots = ge->density;
        if (effectiveDensity > 256.0f) {
            const float exactCount = static_cast<float>(ge->density) * (effectiveDensity / 256.0f);
            candidateSlots = static_cast<uint32_t>(exactCount);
            const float fracCount = exactCount - static_cast<float>(candidateSlots);
            if (fracCount > 0.0f) {
                const uint32_t roundRoll = mixGroundClutterSeed(cellSeed ^ 0x517CC1B7u);
                if (static_cast<float>(roundRoll >> 8) / 16777216.0f < fracCount) {
                    ++candidateSlots;
                }
            }
        }

        // Partition each quad's ge->density tufts into up to 4 independent
        // sub-clumps (~2..3 tufts per sub-clump for density 8..12), each
        // rolling deterministically against N / 256. Preserves the exact
        // expected tuft count (ge->density * N / 256) and strict monotonic
        // supersets across N while raising N=24 quad coverage from 9.4% to
        // ~32.5% so narrow shorelines (e.g. Mulgore Stonebull Lake) populate
        // natural multi-tuft reed clusters instead of leaving 91% of quads bare.
        const uint32_t subClumps = std::min<uint32_t>(candidateSlots, 4u);
        uint32_t activeSubClumpMask = 0u;
        for (uint32_t sc = 0; sc < subClumps; ++sc) {
            const uint32_t scRoll = mixGroundClutterSeed(cellSeed ^ (sc * 0x9E3779B9u + 0x7F4A7C15u));
            if (effectiveDensity >= 256.0f ||
                static_cast<float>(scRoll >> 8) / 16777216.0f < quadProb) {
                activeSubClumpMask |= (1u << sc);
            }
        }
        if (activeSubClumpMask == 0u) continue;

        for (uint32_t a = 0; a < candidateSlots; ++a) {
            if (((activeSubClumpMask >> (a % subClumps)) & 1u) == 0u) continue;
            ++attemptsTotal;
            uint32_t seed = mixGroundClutterSeed(cellSeed ^ (a * 0x85EBCA6Bu + 0xC2B2AE35u));
            auto nextRand = [&seed]() -> uint32_t {
                seed = seed * 1664525u + 1013904223u;
                return seed;
            };

            const float fracX = static_cast<float>(qx) + static_cast<float>(nextRand() >> 8) / 16777216.0f;
            const float fracY = static_cast<float>(qy) + static_cast<float>(nextRand() >> 8) / 16777216.0f;

            const uint32_t roll = (nextRand() >> 8) % totalWeight;
            int slot = 0;
            uint32_t acc = 0;
            for (int i = 0; i < 4; ++i) {
                acc += ge->weights[i];
                if (roll < acc) {
                    slot = i;
                    break;
                }
            }
            const uint32_t doodadId = ge->doodadIds[slot];
            const float yaw = static_cast<float>(nextRand() & 0xFFFFu) / kRand16Max * kTwoPi;
            const float scale = 0.80f + (static_cast<float>(nextRand() & 0xFFFFu) / kRand16Max) * 0.35f;
            if (doodadId == UINT32_MAX) continue;

            if (hasAlphaMaps) {
                const size_t paintedLayer = dominantPaintedLayerAt(fracX, fracY);
                if (paintedLayer != layerIdx && paintedLayer < chunk.layers.size()) {
                    const uint32_t paintedEffectId = chunk.layers[paintedLayer].effectId;
                    if (paintedEffectId == 0) continue;
                    const GroundClutterEffectSpec* paintedGe = lookupEffect(paintedEffectId);
                    if (!paintedGe || paintedGe->density == 0) continue;
                    const uint32_t paintedWeight =
                        paintedGe->weights[0] + paintedGe->weights[1] +
                        paintedGe->weights[2] + paintedGe->weights[3];
                    if (paintedWeight == 0) continue;
                }
            }

            emit(GroundClutterSample{qx, qy, fracX, fracY, doodadId, yaw, scale});
        }
    }

    return attemptsTotal;
}

} // namespace pipeline
} // namespace wowee
