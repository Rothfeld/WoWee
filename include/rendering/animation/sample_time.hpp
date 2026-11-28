#pragma once

// The time a sequence is sampled at for the pose that is shown, and how that
// pose moves, for animations that play a sequence held or backwards.
//
// AnimationData.dbc declares LootHold (188) and LootUp (189) as aliases of
// Loot (50) with flags 0x20 (hold the end) and 0x10 (reverse); TBC player
// models ship only sequence 50 (BloodElfMale.m2 seq 133, HumanMale.m2 seq 19,
// NightElfMale.m2 seq 49, all 500 ms). A stand-in with playable lookup flag 1
// runs backwards (Walkbackwards -> Walk on a model without Walkbackwards).
//
// The clock of such an animation (CharacterInstance::animationTime) runs
// forward from 0; the pose shown is sampled elsewhere. A cross-fade that
// keeps the outgoing animation as its source has to keep the pose that was
// shown, not the clock: LootUp's clock at its end is 500 ms, its pose is
// sequence 50 at 0 ms (upright), and sequence 50 at 500 ms is fully knelt.
// Blending Stand in from the clock knelt the character a second time after
// it had stood up (_experiments/20261127T230712Z.herb_kneel_standup_anim).

#include "rendering/animation/animation_ids.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace wowee::rendering {

/// Sequence time shown for an animation `requestedId` playing sequence
/// `sequenceId` (duration `durationMs`) whose clock reads `elapsedMs`.
inline float animationSampleTime(uint32_t requestedId, uint32_t sequenceId, float durationMs,
                                 float elapsedMs, bool reversed) {
    if (reversed) return std::max(0.0f, durationMs - elapsedMs);
    if (sequenceId == anim::LOOT) {
        if (requestedId == anim::LOOT_HOLD) return durationMs;
        if (requestedId == anim::LOOT_UP) return std::max(0.0f, durationMs - elapsedMs);
    }
    return elapsedMs;
}

/// Rate at which the shown sequence time moves per unit of clock: 0 for a
/// held end pose, negative for a sequence played backwards.
inline float animationSampleRate(uint32_t requestedId, uint32_t sequenceId, bool reversed,
                                 float playbackRate) {
    if (reversed) return -playbackRate;
    if (sequenceId == anim::LOOT) {
        if (requestedId == anim::LOOT_HOLD) return 0.0f;
        if (requestedId == anim::LOOT_UP) return -playbackRate;
    }
    return playbackRate;
}

/// Advance a cross-fade source's sequence time by `deltaMs` of clock at the
/// signed `sampleRate`: a looping source wraps into [0, duration), a one-shot
/// stays within [0, duration] at whichever end it reaches.
inline float advanceBlendSourceTime(float sampleTimeMs, float sampleRate, float deltaMs,
                                    float durationMs, bool loop) {
    // A held pose stays where it is: LootHold shows sequence 50 at exactly its
    // duration, which a loop wrap would turn into the upright first frame.
    if (sampleRate == 0.0f) return sampleTimeMs;
    float t = sampleTimeMs + deltaMs * sampleRate;
    if (durationMs <= 0.0f) return t;
    if (loop) {
        t = std::fmod(t, durationMs);
        if (t < 0.0f) t += durationMs;
        return t;
    }
    return std::clamp(t, 0.0f, durationMs);
}

} // namespace wowee::rendering
