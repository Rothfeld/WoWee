#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "pipeline/m2_loader.hpp"

namespace wowee::rendering {

/// UV span threshold separating atlas sub-rect overhangs from genuinely tiled
/// detail strips across TBC 2.4.3 GroundEffectDoodad models.
///
/// Multi-sprite detail atlases (BarrensDetailDoodad_256, DustwallowDetailDoodads_256,
/// EasternPlaguelandsDetails_256, etc.) have single-sprite UV spans <= 1.018
/// even when triangle corners overhang [0, 1] (e.g. BarGra05 v=-0.010..1.001,
/// BarGra06 v=0.489..1.313, DwmGra03 u=0.706..1.023). Genuinely repeating
/// detail strips span >= 1.47 UV units along their tiled axis (LchGra02/03 on
/// WetlandsTallGrass01 u=-0.406..2.229; LakGra02/03 on LakeDetails v=0.007..2.104).
inline constexpr float kM2GroundDetailTilingSpanThreshold = 1.1f;

/// 8-bit alpha reference (128 / 255, D3D9 ALPHAREF 0x80) separating the
/// depth-writing opaque blade core (Pass 1A) from the non-depth-writing blended
/// anti-aliased fringe (Pass 1B) on TBC 2.4.3 ground-effect detail doodads.
inline constexpr float kM2GroundDetailCoreAlphaCutoff = 128.0f / 255.0f;

/// Minimum non-zero alpha rendered in the soft fringe pass (Pass 1B).
inline constexpr float kM2GroundDetailFringeAlphaMin = 1.0f / 255.0f;

/// Push-constant drawMode values for ground-detail two-pass rendering.
inline constexpr int kM2DrawModeGroundDetailCore = 2;
inline constexpr int kM2DrawModeGroundDetailFringe = 3;

/// Maximum RGBA8 mip pyramid levels generated for GroundEffectDoodad atlases
/// (256x256 -> 128x128 -> 64x64 -> 32x32, maxLod = 3.0).
/// Covers all visible ground-clutter distances (0..140 yd) with trilinear +
/// anisotropic anti-aliasing while stopping before coarse 16x16..1x1 mips where
/// neighboring sprites packed onto a 256x256 detail sheet would bleed across seams.
inline constexpr uint32_t kM2GroundDetailMaxMipLevels = 4u;

/// Fraction of `groundEffectDist` at which ground-effect detail doodads begin
/// fading out (0.85 -> 59.5..70.0 yd fade band at default groundEffectDist = 70).
/// Keeping full opacity out to 85% of groundEffectDist matches Native TBC 2.4.3
/// hillside clutter visibility instead of Bayer-dithering tufts away at 0.55x (38.5 yd).
inline constexpr float kM2GroundDetailFadeStartFraction = 0.85f;

/// Compute UV extent (uSpan, vSpan) across finite vertex UVs for uvSet (0 or 1).
[[nodiscard]] inline std::pair<float, float> m2GroundDetailTextureUVSpan(
    std::span<const pipeline::M2Vertex> vertices,
    uint32_t uvSet = 0) {
    const uint32_t setIdx = uvSet > 1u ? 0u : uvSet;
    float uMin = std::numeric_limits<float>::max();
    float uMax = std::numeric_limits<float>::lowest();
    float vMin = std::numeric_limits<float>::max();
    float vMax = std::numeric_limits<float>::lowest();
    bool any = false;
    for (const auto& v : vertices) {
        const float tu = v.texCoords[setIdx].x;
        const float tv = v.texCoords[setIdx].y;
        if (!std::isfinite(tu) || !std::isfinite(tv)) continue;
        uMin = std::min(uMin, tu);
        uMax = std::max(uMax, tu);
        vMin = std::min(vMin, tv);
        vMax = std::max(vMax, tv);
        any = true;
    }
    if (!any) return {0.0f, 0.0f};
    return {uMax - uMin, vMax - vMin};
}

/// Effective M2Texture wrap flags (bit 0 = WrapS, bit 1 = WrapT) for a
/// ground-effect detail doodad.
///
/// 407 of 496 TBC GroundEffectDoodad M2s leave M2Texture.flags = 3 (WrapS|WrapT)
/// while packing multiple vegetation/rock sprites onto one shared 256x256 atlas.
/// Repeating UVs that merely overhang [0, 1] wraps into opaque stems/rocks on
/// the opposite atlas border (floating mid-air streaks above BarGra05/DwmGra03
/// and wrapped grass tendrils under BarGra06). Keep WrapS/WrapT only on axes
/// whose authored UV span genuinely tiles past one full texture width/height.
[[nodiscard]] inline uint32_t m2GroundDetailEffectiveTexFlags(
    uint32_t authoredTexFlags,
    float uSpan,
    float vSpan) {
    uint32_t out = authoredTexFlags & ~0x3u;
    if ((authoredTexFlags & 0x1u) != 0u && uSpan > kM2GroundDetailTilingSpanThreshold) {
        out |= 0x1u;
    }
    if ((authoredTexFlags & 0x2u) != 0u && vSpan > kM2GroundDetailTilingSpanThreshold) {
        out |= 0x2u;
    }
    return out;
}

/// Ground-effect detail atlases use a rebuilt coverage-preserving RGBA8 mipchain
/// (mip 0..3, trilinear + anisotropic filtering) rather than disabling mipmaps:
/// sampling mip 0 alone (maxLod = 0) shreds 1-3 texel foliage blades on
/// TerokkarDetails01 / DarkshoreDetailDoodads into 1-pixel salt-and-pepper noise,
/// whereas rebuilding mip 1..3 from mip 0 also discards the broken 1-bit on-disk
/// mips shipped in BarrensDetailDoodad_256 / NewElynnGrassFlowerRock128.
[[nodiscard]] inline constexpr bool m2GroundDetailDisableMipmaps(bool /*isGroundDetail*/) {
    return false;
}

struct M2GroundDetailMipChain {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<std::vector<uint8_t>> levels;
};

/// Build a bounded (mip 0..3), color-bleed-free, coverage-preserving RGBA8 mip
/// pyramid from decoded mip 0 of a GroundEffectDoodad atlas:
///   1. Dilates opaque/semi-opaque leaf RGB by 2 texel rings into adjacent
///      alpha == 0 texels on mip 0 while keeping mip 0 alpha 100% unchanged,
///      preventing DXT1 punch-through black (0, 0, 0, 0) texels from darkening
///      linear-filtered leaf fringes.
///   2. Downsamples each mip level with alpha-weighted RGB and coverage-preserving
///      alpha scaling so Pass 1A's >=128/255 silhouette coverage stays constant
///      out to groundEffectDist while Pass 1B receives smooth 8-bit anti-aliased
///      fringe alpha even on DXT1 1-bit detail sheets (TerokkarDetails01.blp) and
///      sheets whose on-disk mip 1..N were quantized to binary (BarrensDetailDoodad_256).
[[nodiscard]] inline M2GroundDetailMipChain buildM2GroundDetailMipChain(
    std::span<const uint8_t> mip0Rgba,
    uint32_t width,
    uint32_t height,
    uint32_t maxLevels = kM2GroundDetailMaxMipLevels) {
    M2GroundDetailMipChain out;
    const size_t pixelCount0 = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (width == 0u || height == 0u || maxLevels == 0u ||
        mip0Rgba.size() < pixelCount0 * 4u) {
        return out;
    }

    out.width = width;
    out.height = height;

    std::vector<uint8_t> level0(mip0Rgba.begin(),
                                mip0Rgba.begin() + static_cast<std::ptrdiff_t>(pixelCount0 * 4u));

    // Dilate RGB into alpha == 0 border texels (2 rings) without altering alpha.
    // Track which texels already carry valid RGB (originally alpha > 0, or filled
    // by an earlier dilation ring) so punch-through black never bleeds into leaves.
    std::vector<uint8_t> hasValidRgb(pixelCount0, 0u);
    size_t coreTexels0 = 0u;
    for (size_t idx = 0u; idx < pixelCount0; ++idx) {
        const uint8_t a = level0[idx * 4u + 3u];
        if (a > 0u) hasValidRgb[idx] = 1u;
        if (a >= 128u) ++coreTexels0;
    }

    for (int ring = 0; ring < 2; ++ring) {
        std::vector<uint8_t> nextRgba = level0;
        std::vector<uint8_t> nextValid = hasValidRgb;
        for (uint32_t y = 0u; y < height; ++y) {
            for (uint32_t x = 0u; x < width; ++x) {
                const size_t idx = static_cast<size_t>(y) * width + x;
                if (hasValidRgb[idx] != 0u) continue;
                uint32_t rSum = 0u;
                uint32_t gSum = 0u;
                uint32_t bSum = 0u;
                uint32_t wSum = 0u;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = static_cast<int>(y) + dy;
                    if (ny < 0 || ny >= static_cast<int>(height)) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = static_cast<int>(x) + dx;
                        if (nx < 0 || nx >= static_cast<int>(width)) continue;
                        const size_t nIdx = static_cast<size_t>(ny) * width + static_cast<size_t>(nx);
                        if (hasValidRgb[nIdx] == 0u) continue;
                        const uint32_t w = std::max<uint32_t>(level0[nIdx * 4u + 3u], 1u);
                        rSum += static_cast<uint32_t>(level0[nIdx * 4u + 0u]) * w;
                        gSum += static_cast<uint32_t>(level0[nIdx * 4u + 1u]) * w;
                        bSum += static_cast<uint32_t>(level0[nIdx * 4u + 2u]) * w;
                        wSum += w;
                    }
                }
                if (wSum > 0u) {
                    nextRgba[idx * 4u + 0u] = static_cast<uint8_t>((rSum + wSum / 2u) / wSum);
                    nextRgba[idx * 4u + 1u] = static_cast<uint8_t>((gSum + wSum / 2u) / wSum);
                    nextRgba[idx * 4u + 2u] = static_cast<uint8_t>((bSum + wSum / 2u) / wSum);
                    nextValid[idx] = 1u;
                }
            }
        }
        level0 = std::move(nextRgba);
        hasValidRgb = std::move(nextValid);
    }

    const float targetCoverage =
        static_cast<float>(coreTexels0) / static_cast<float>(pixelCount0);
    out.levels.push_back(std::move(level0));

    uint32_t curW = width;
    uint32_t curH = height;
    while (out.levels.size() < maxLevels && (curW > 1u || curH > 1u)) {
        const auto& prev = out.levels.back();
        const uint32_t nextW = std::max(1u, curW / 2u);
        const uint32_t nextH = std::max(1u, curH / 2u);
        const size_t nextPixels = static_cast<size_t>(nextW) * static_cast<size_t>(nextH);
        std::vector<uint8_t> nextLevel(nextPixels * 4u, 0u);
        std::vector<float> boxAlpha(nextPixels, 0.0f);

        for (uint32_t ny = 0u; ny < nextH; ++ny) {
            const uint32_t y0 = std::min(ny * 2u, curH - 1u);
            const uint32_t y1 = std::min(ny * 2u + 1u, curH - 1u);
            for (uint32_t nx = 0u; nx < nextW; ++nx) {
                const uint32_t x0 = std::min(nx * 2u, curW - 1u);
                const uint32_t x1 = std::min(nx * 2u + 1u, curW - 1u);
                const size_t i00 = (static_cast<size_t>(y0) * curW + x0) * 4u;
                const size_t i10 = (static_cast<size_t>(y0) * curW + x1) * 4u;
                const size_t i01 = (static_cast<size_t>(y1) * curW + x0) * 4u;
                const size_t i11 = (static_cast<size_t>(y1) * curW + x1) * 4u;

                const uint32_t a00 = prev[i00 + 3u];
                const uint32_t a10 = prev[i10 + 3u];
                const uint32_t a01 = prev[i01 + 3u];
                const uint32_t a11 = prev[i11 + 3u];
                const uint32_t aSum = a00 + a10 + a01 + a11;

                const size_t outIdx = static_cast<size_t>(ny) * nextW + nx;
                if (aSum > 0u) {
                    const uint32_t r = (prev[i00 + 0u] * a00 + prev[i10 + 0u] * a10 +
                                        prev[i01 + 0u] * a01 + prev[i11 + 0u] * a11 + aSum / 2u) / aSum;
                    const uint32_t g = (prev[i00 + 1u] * a00 + prev[i10 + 1u] * a10 +
                                        prev[i01 + 1u] * a01 + prev[i11 + 1u] * a11 + aSum / 2u) / aSum;
                    const uint32_t b = (prev[i00 + 2u] * a00 + prev[i10 + 2u] * a10 +
                                        prev[i01 + 2u] * a01 + prev[i11 + 2u] * a11 + aSum / 2u) / aSum;
                    nextLevel[outIdx * 4u + 0u] = static_cast<uint8_t>(std::min(r, 255u));
                    nextLevel[outIdx * 4u + 1u] = static_cast<uint8_t>(std::min(g, 255u));
                    nextLevel[outIdx * 4u + 2u] = static_cast<uint8_t>(std::min(b, 255u));
                } else {
                    nextLevel[outIdx * 4u + 0u] = static_cast<uint8_t>(
                        (uint32_t(prev[i00 + 0u]) + prev[i10 + 0u] + prev[i01 + 0u] + prev[i11 + 0u] + 2u) / 4u);
                    nextLevel[outIdx * 4u + 1u] = static_cast<uint8_t>(
                        (uint32_t(prev[i00 + 1u]) + prev[i10 + 1u] + prev[i01 + 1u] + prev[i11 + 1u] + 2u) / 4u);
                    nextLevel[outIdx * 4u + 2u] = static_cast<uint8_t>(
                        (uint32_t(prev[i00 + 2u]) + prev[i10 + 2u] + prev[i01 + 2u] + prev[i11 + 2u] + 2u) / 4u);
                }
                boxAlpha[outIdx] = static_cast<float>(aSum) * 0.25f;
            }
        }

        float alphaScale = 1.0f;
        if (targetCoverage > 0.005f && targetCoverage < 0.995f) {
            float lo = 0.75f;
            float hi = 2.25f;
            for (int iter = 0; iter < 10; ++iter) {
                const float mid = 0.5f * (lo + hi);
                size_t passCount = 0u;
                for (float a : boxAlpha) {
                    if (a * mid >= 128.0f) ++passCount;
                }
                const float cov = static_cast<float>(passCount) / static_cast<float>(nextPixels);
                if (cov < targetCoverage) {
                    lo = mid;
                } else {
                    hi = mid;
                }
            }
            alphaScale = 0.5f * (lo + hi);
        }

        for (size_t idx = 0u; idx < nextPixels; ++idx) {
            const float scaled = std::clamp(std::rint(boxAlpha[idx] * alphaScale), 0.0f, 255.0f);
            nextLevel[idx * 4u + 3u] = static_cast<uint8_t>(scaled);
        }

        out.levels.push_back(std::move(nextLevel));
        curW = nextW;
        curH = nextH;
    }

    return out;
}

/// Pass 1A predicate: opaque depth-writing core of a ground-detail blade.
[[nodiscard]] inline constexpr bool m2GroundDetailCorePassesAlpha(float alpha) {
    return alpha >= kM2GroundDetailCoreAlphaCutoff;
}

/// Pass 1B predicate: soft non-depth-writing fringe of a ground-detail blade.
/// Strictly disjoint from Pass 1A so core texels are never double-shaded and
/// near-transparent fringes never write depth over crossing blades or water.
[[nodiscard]] inline constexpr bool m2GroundDetailFringePassesAlpha(float alpha) {
    return alpha >= kM2GroundDetailFringeAlphaMin && alpha < kM2GroundDetailCoreAlphaCutoff;
}

}  // namespace wowee::rendering
