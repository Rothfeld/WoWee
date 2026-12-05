#include "rendering/m2_renderer.hpp"
#include "audio/footstep_manager.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/camera_shake.hpp"
#include "rendering/footfall_window.hpp"

namespace wowee::rendering {

void M2Renderer::emitCameraShakes(const CameraShakeTable& shakes,
                                  CameraController& cameraController,
                                  const glm::vec3& cameraPosition) {
    for (auto& inst : instances) {
        if (inst.externalPose || inst.retiring || inst.cachedDisableAnimation || !inst.cachedModel) {
            inst.shakePrevSequence = -1;
            continue;
        }
        const auto& events = inst.cachedModel->cameraShakeEvents;
        if (events.empty()) continue;

        const int sequence = inst.currentSequenceIndex;
        if (sequence < 0 || static_cast<size_t>(sequence) >= inst.cachedModel->sequences.size()) {
            inst.shakePrevSequence = -1;
            continue;
        }

        const float to = inst.animTime;
        if (inst.holdAtEnd && inst.animDuration > 0.0f && to >= inst.animDuration && inst.animSpeed == 0.0f) {
            inst.shakePrevSequence = sequence;
            inst.shakePrevAnimTime = to;
            continue;
        }

        float from = -1.0f;
        if (inst.shakePrevSequence == sequence) {
            from = inst.shakePrevAnimTime;
        } else if (to > 250.0f) {
            inst.shakePrevSequence = sequence;
            inst.shakePrevAnimTime = to;
            continue;
        }
        inst.shakePrevSequence = sequence;
        inst.shakePrevAnimTime = to;
        if (from == to) continue;

        const float dist = glm::length(cameraPosition - inst.position);
        const float atten = cameraShakeDistanceAttenuation(dist);
        if (atten <= 0.0f) continue;

        for (const auto& ev : events) {
            if (ev.spellEffectShakeId == 0 || static_cast<size_t>(sequence) >= ev.times.size()) continue;
            for (const uint32_t t : ev.times[sequence]) {
                if (!footfallPassed(t, from, to)) continue;
                const auto ids = shakes.findSpellEffectShakes(ev.spellEffectShakeId);
                for (const uint32_t csId : ids) {
                    if (csId == 0) continue;
                    if (const auto* entry = shakes.findShake(csId)) {
                        cameraController.triggerDbcShake(*entry, atten);
                    }
                }
                break;
            }
        }
    }
}

void M2Renderer::emitAudioEvents(audio::FootstepManager& footstepManager) {
    // Stop any $DSL / $GO2 looping handles on instances that were removed or retired.
    for (auto it = trackedAudioInstances_.begin(); it != trackedAudioInstances_.end();) {
        const auto idxIt = instanceIndexById.find(*it);
        if (idxIt == instanceIndexById.end() || idxIt->second >= instances.size() ||
            instances[idxIt->second].retiring) {
            footstepManager.stopModelAudioInstance(*it);
            it = trackedAudioInstances_.erase(it);
        } else {
            ++it;
        }
    }

    for (auto& inst : instances) {
        if (inst.externalPose || inst.retiring || inst.cachedDisableAnimation ||
            inst.suppressAudioEvents || !inst.cachedModel) {
            continue;
        }
        const auto& events = inst.cachedModel->audioEvents;
        if (events.empty()) continue;

        const int sequence = inst.currentSequenceIndex;
        if (sequence < 0 || static_cast<size_t>(sequence) >= inst.cachedModel->sequences.size()) {
            footstepManager.stopModelAudioInstance(inst.id);
            trackedAudioInstances_.erase(inst.id);
            continue;
        }

        trackedAudioInstances_.insert(inst.id);
        const bool heldAtEnd = inst.holdAtEnd && inst.animDuration > 0.0f &&
                               inst.animTime >= inst.animDuration && inst.animSpeed == 0.0f;

        auto boneWorldPos = [&](uint16_t bone, const glm::vec3& localOffset) -> glm::vec3 {
            glm::vec3 p = localOffset;
            if (bone < inst.boneMatrices.size()) {
                p = glm::vec3(inst.boneMatrices[bone] * glm::vec4(p, 1.0f));
            }
            return glm::vec3(inst.modelMatrix * glm::vec4(p, 1.0f));
        };

        std::function<uint32_t(uint32_t)> goSlotResolver;
        if (inst.isGameObject && gameObjectSoundResolver_) {
            const uint32_t instId = inst.id;
            goSlotResolver = [this, instId](uint32_t slot) {
                return gameObjectSoundResolver_(instId, slot);
            };
        }

        footstepManager.stepModelAudioEvents(
            inst.id, events, sequence, inst.animTime, inst.animDuration,
            heldAtEnd, boneWorldPos, goSlotResolver);
    }
}

} // namespace wowee::rendering
