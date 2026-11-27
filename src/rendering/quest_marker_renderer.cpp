#include "rendering/quest_marker_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/m2_loader.hpp"
#include "core/logger.hpp"
#include <array>
#include <cmath>
#include <stdexcept>
#include <glm/gtc/matrix_transform.hpp>

namespace wowee::rendering {

void QuestMarkerRenderer::setMarker(uint64_t guid, const glm::vec3& anchorPosition,
                                    int markerType, float scale, float grayscale,
                                    bool isUnit, bool unitWorldNameVisible) {
    markers_[guid] = {
        .anchorPosition = anchorPosition,
        .type = markerType,
        .scale = scale,
        .grayscale = grayscale,
        .isUnit = isUnit,
        .unitWorldNameVisible = unitWorldNameVisible,
    };
}

void QuestMarkerRenderer::clear() { markers_.clear(); }

std::optional<glm::vec3> QuestMarkerRenderer::resolveGameObjectAttachment18(
    uint32_t displayId,
    pipeline::AssetManager& assets) {
    if (displayId == 0) return std::nullopt;
    if (auto it = goAttachment18ByDisplay_.find(displayId); it != goAttachment18ByDisplay_.end()) {
        return it->second;
    }
    std::optional<glm::vec3> result;
    if (auto godi = assets.loadDBC("GameObjectDisplayInfo.dbc"); godi && godi->isLoaded()) {
        const auto* godiL = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("GameObjectDisplayInfo")
            : nullptr;
        const uint32_t modelNameField = godiL ? (*godiL)["ModelName"] : 1u;
        const int32_t row = godi->findRecordById(displayId);
        if (row >= 0 && modelNameField != 0xFFFFFFFFu && modelNameField < godi->getFieldCount()) {
            const std::string rawName = godi->getString(static_cast<uint32_t>(row), modelNameField);
            if (!rawName.empty()) {
                const std::string m2Path = pipeline::modelPathToM2(rawName);
                const auto bytes = assets.readFileOptional(m2Path);
                if (!bytes.empty()) {
                    const auto model = pipeline::M2Loader::load(bytes);
                    result = findQuestMarkerAttachment18(model.attachments);
                }
            }
        }
    }
    goAttachment18ByDisplay_.emplace(displayId, result);
    return result;
}

void QuestMarkerRenderer::syncModels(M2Renderer& renderer, pipeline::AssetManager& assets,
                                     const glm::vec3& cameraPosition) {
    constexpr uint32_t firstModelId = 999910;
    constexpr std::array<const char*, 7> paths{
        "Interface\\Buttons\\TalkToMe.m2",
        "Interface\\Buttons\\TalkToMeQuestionMark.m2",
        "Interface\\Buttons\\TalkToMeQuestion_Grey.m2",
        "Interface\\Buttons\\TalkToMeGrey.m2",
        "Interface\\Buttons\\TalkToMeGreen.m2",
        "Interface\\Buttons\\TalkToMeBlue.m2",
        "Interface\\Buttons\\TalkToMeQuestion_ltblue.m2"
    };
    for (auto it = placements_.begin(); it != placements_.end();) {
        if (!markers_.contains(it->first)) {
            renderer.removeInstance(it->second.instanceId);
            it = placements_.erase(it);
        } else ++it;
    }
    for (const auto& [guid, marker] : markers_) {
        if (marker.type < 0 || marker.type > 5) throw std::logic_error("Invalid quest marker type");
        // Types: 0 !, 1 ?, 2 grey ?, 3 flight discovery, 4 blue !, 5 light-blue ?.
        const uint32_t variant = marker.type == 3 ? 4 : marker.type == 4 ? 5 : marker.type == 5 ? 6 :
            (marker.type == 0 && marker.grayscale > 0.5f ? 3 : marker.type);
        const uint32_t modelId = firstModelId + variant;
        const bool modelWasMissing = !renderer.hasModel(modelId);
        if (modelWasMissing) {
            auto model = pipeline::M2Loader::load(assets.readFile(paths[variant]));
            model.name = paths[variant];
            if (model.version >= 264) {
                const auto skin = assets.readFile(pipeline::skinPathForM2(paths[variant]));
                pipeline::M2Loader::loadSkin(skin, model);
            }
            if (model.vertices.empty() || !renderer.loadModel(model, modelId)) {
                LOG_ERROR("Cannot load quest marker model: ", paths[variant]);
                throw std::runtime_error("Quest marker model failed to load");
            }
            // Keep authored base and highlight materials. Spell-effect overrides
            // turn the grey marker additive and wash it out to white.
            LOG_INFO("Quest marker model loaded: ", paths[variant]);
        }

        // TalkToMe*.m2 already bakes its bottom clearance (minZ = +0.158 yd)
        // into its mesh and its world-name lift (+0.517 yd) into StandHigh (190),
        // anchored directly at M2 Attachment 18 ($NAME, or 29 when mounted) and
        // scaled by the host unit or GameObject's model scale.
        const glm::vec3 position = marker.anchorPosition;
        const bool flightDiscovery = (marker.type == 3);
        const float scale = effectiveQuestMarkerScale(marker.scale, marker.type);
        const uint32_t desiredAnim =
            selectQuestMarkerAnimation(marker.type, marker.isUnit, marker.unitWorldNameVisible);

        auto it = placements_.find(guid);
        if (it != placements_.end() &&
            (modelWasMissing || it->second.modelId != modelId ||
             !renderer.hasInstance(it->second.instanceId))) {
            renderer.removeInstance(it->second.instanceId);
            placements_.erase(it);
            it = placements_.end();
        }
        if (it == placements_.end()) {
            const uint32_t instance = renderer.createInstance(modelId, position, glm::vec3(0.0f), scale, false);
            if (!instance) throw std::runtime_error("Quest marker instance failed to create");
            renderer.setSkipCollision(instance, true);
            // Server-driven world marker: must not be exterior-culled inside
            // WMO interiors/dungeons or dropped at ambient doodad distance, and
            // inherits WMO room visibility from its world position.
            renderer.setInstanceIsGameObject(instance, true);
            uint32_t appliedAnim = kQuestMarkerAnimStand;
            if (desiredAnim != kQuestMarkerAnimStand && renderer.hasAnimation(instance, desiredAnim)) {
                renderer.setInstanceAnimation(instance, desiredAnim, true);
                appliedAnim = desiredAnim;
            }
            placements_[guid] = {
                .instanceId = instance,
                .modelId = modelId,
                .animationId = appliedAnim,
                .position = position,
                .scale = scale,
            };
        } else {
            if (!flightDiscovery) {
                const glm::vec3 dp = position - it->second.position;
                if (std::abs(scale - it->second.scale) > 1e-5f) {
                    const glm::mat4 transform =
                        glm::scale(glm::translate(glm::mat4(1.0f), position), glm::vec3(scale));
                    renderer.setInstanceTransform(it->second.instanceId, transform);
                    it->second.position = position;
                    it->second.scale = scale;
                } else if (glm::dot(dp, dp) > 1e-8f) {
                    renderer.setInstancePosition(it->second.instanceId, position);
                    it->second.position = position;
                }
            }
            if (it->second.animationId != desiredAnim &&
                renderer.hasAnimation(it->second.instanceId, desiredAnim)) {
                renderer.setInstanceAnimation(it->second.instanceId, desiredAnim, true);
                it->second.animationId = desiredAnim;
            }
        }
        if (flightDiscovery) {
            // TalkToMeGreen is a solid +X-facing mesh, with no billboard bone.
            // Service markers face the viewer while keeping world Z upright.
            auto& pl = placements_.at(guid);
            const glm::vec3 toCamera = cameraPosition - position;
            const float yaw = std::atan2(toCamera.y, toCamera.x);
            const glm::mat4 transform =
                glm::scale(glm::rotate(glm::translate(glm::mat4(1.0f), position),
                                       yaw, glm::vec3(0.0f, 0.0f, 1.0f)),
                           glm::vec3(scale));
            renderer.setInstanceTransform(pl.instanceId, transform);
            pl.position = position;
            pl.scale = scale;
        }
    }
}
} // namespace wowee::rendering
