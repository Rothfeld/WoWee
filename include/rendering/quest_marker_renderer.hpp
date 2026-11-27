#pragma once

#include "rendering/placement_transform.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

namespace wowee::pipeline { class AssetManager; }
namespace wowee::rendering {
class M2Renderer;

/// Extract local coordinates of M2 Attachment 18 ($NAME) if authored on the model.
template <typename AttachmentRange>
[[nodiscard]] inline std::optional<glm::vec3> findQuestMarkerAttachment18(
    const AttachmentRange& attachments) {
    for (const auto& att : attachments) {
        if (att.id == 18u) {
            return att.position;
        }
    }
    return std::nullopt;
}

/// World-space M2 Attachment 18 ($NAME) anchor for a GameObject quest marker.
/// Across all 383 TBC GameObject quest givers, each M2 authors Attachment 18
/// at the exact local point where TalkToMe*.m2's origin sits before scaling.
[[nodiscard]] inline glm::vec3 transformGameObjectAttachment18(
    const glm::vec3& goWorldPosition,
    const glm::quat& goWorldRotation,
    float goScale,
    const glm::vec3& localAttachment18) {
    const float s = (std::isfinite(goScale) && goScale > 0.001f) ? goScale : 1.0f;
    const glm::mat4 goMat = placementModelMatrix(goWorldPosition, goWorldRotation, s);
    return glm::vec3(goMat * glm::vec4(localAttachment18, 1.0f));
}

/// Fallback anchor for WMO or non-standard GameObjects without M2 Attachment 18:
/// centered over the visual bounding box in XY at the top of the box in Z
/// (TalkToMe*.m2 already bakes +0.158 yd bottom clearance into its mesh vertices).
[[nodiscard]] inline glm::vec3 gameObjectQuestMarkerFallbackAnchor(
    const glm::vec3& worldMin,
    const glm::vec3& worldMax) {
    return glm::vec3(0.5f * (worldMin.x + worldMax.x),
                     0.5f * (worldMin.y + worldMax.y),
                     std::max(worldMin.z, worldMax.z));
}

/// Legacy signature preserved for callers computing AABB top span directly.
inline void gameObjectQuestMarkerAnchor(const glm::vec3& worldMin,
                                        const glm::vec3& worldMax,
                                        glm::vec3& outPosition,
                                        float& outBoundingHeight) {
    outPosition = glm::vec3(0.5f * (worldMin.x + worldMax.x),
                            0.5f * (worldMin.y + worldMax.y),
                            worldMin.z);
    outBoundingHeight = std::max(0.0f, worldMax.z - worldMin.z);
}

/// Effective uniform scale for a 3D world marker:
/// - Flight-point discovery (`markerType == 3`, TalkToMeGreen.m2) stays at 1.0f
///   (docs/tbc-flight-discovery.md).
/// - Quest markers (`markerType != 3`, TalkToMe*.m2) inherit the host unit or
///   GameObject's model scale linearly across both < 1.0 and > 1.0 scales
///   (e.g. 0.40x scaled NPCs and 2.65x Grok in Shattrath Lower City).
[[nodiscard]] inline float effectiveQuestMarkerScale(float hostScale, int markerType) noexcept {
    if (markerType == 3) return 1.0f;
    return (std::isfinite(hostScale) && hostScale > 0.001f) ? hostScale : 1.0f;
}

inline constexpr uint32_t kQuestMarkerAnimStand = 0;
inline constexpr uint32_t kQuestMarkerAnimStandHigh = 190;

/// Select the authored TalkToMe*.m2 sequence ID for a 3D world marker:
/// - Flight-point discovery markers (`markerType == 3`, TalkToMeGreen.m2)
///   already receive their +0.5 yd world-name lift at the caller's anchor,
///   so they stay on Stand (0) without double-lifting.
/// - Unit quest markers (`isUnit && markerType != 3`) play StandHigh (190,
///   +0.517 -> +0.427 yd bob in model space, scaled by hostScale) while the
///   unit's plain world name is drawn above its head (`unitWorldNameVisible`),
///   and Stand (0, 0.000 -> -0.089 yd) when no plain world name is drawn.
/// - GameObject quest markers (`!isUnit`) always play Stand (0).
inline constexpr uint32_t selectQuestMarkerAnimation(int markerType,
                                                     bool isUnit,
                                                     bool unitWorldNameVisible) {
    if (!isUnit || markerType == 3) return kQuestMarkerAnimStand;
    return unitWorldNameVisible ? kQuestMarkerAnimStandHigh : kQuestMarkerAnimStand;
}

// Owns the quest-marker placements; the shared M2 renderer draws their
// original geometry, materials and authored animation with the world.
class QuestMarkerRenderer {
public:
    void setMarker(uint64_t guid, const glm::vec3& anchorPosition, int markerType,
                   float scale = 1.0f, float grayscale = 0.0f,
                   bool isUnit = false, bool unitWorldNameVisible = false);
    void clear();
    void syncModels(M2Renderer& renderer, pipeline::AssetManager& assets, const glm::vec3& cameraPosition);

    /// Resolve and cache M2 Attachment 18 ($NAME) local coordinates for a GameObject
    /// displayId via GameObjectDisplayInfo.dbc -> ModelName -> M2Loader.
    std::optional<glm::vec3> resolveGameObjectAttachment18(uint32_t displayId,
                                                           pipeline::AssetManager& assets);

private:
    struct Marker {
        glm::vec3 anchorPosition;
        int type;
        float scale;
        float grayscale;
        bool isUnit;
        bool unitWorldNameVisible;
    };
    struct Placement {
        uint32_t instanceId = 0;
        uint32_t modelId = 0;
        uint32_t animationId = kQuestMarkerAnimStand;
        glm::vec3 position{0.0f};
        float scale = 1.0f;
    };
    std::unordered_map<uint64_t, Marker> markers_;
    std::unordered_map<uint64_t, Placement> placements_;
    std::unordered_map<uint32_t, std::optional<glm::vec3>> goAttachment18ByDisplay_;
};
} // namespace wowee::rendering
