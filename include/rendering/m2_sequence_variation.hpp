#pragma once

#include "pipeline/m2_loader.hpp"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace wowee::rendering {

/// Collect all playable variation sequence indices sharing the same animation ID
/// as `baseSequenceIndex`.
///
/// WoW M2 models chain idle/stand variations through `M2Sequence::nextAnimation`
/// (terminated by -1) with per-variation 15-bit `frequency` weights. If the
/// linked chain contains only the base sequence, fall back to scanning all
/// sequences with the same animation ID and positive duration.
inline std::vector<int> collectSequenceVariations(
    std::span<const pipeline::M2Sequence> sequences,
    int baseSequenceIndex) {
    std::vector<int> variations;
    const int count = static_cast<int>(sequences.size());
    if (baseSequenceIndex < 0 || baseSequenceIndex >= count) return variations;

    const uint32_t targetId = sequences[baseSequenceIndex].id;
    std::vector<uint8_t> visited(sequences.size(), 0);

    int cur = baseSequenceIndex;
    while (cur >= 0 && cur < count && !visited[cur]) {
        visited[cur] = 1;
        if (sequences[cur].id == targetId && sequences[cur].duration > 0) {
            variations.push_back(cur);
        }
        cur = sequences[cur].nextAnimation;
    }

    if (variations.size() <= 1) {
        variations.clear();
        for (int i = 0; i < count; ++i) {
            if (sequences[i].id == targetId && sequences[i].duration > 0) {
                variations.push_back(i);
            }
        }
    }

    return variations;
}

/// Select the next variation index for a looping sequence using the authored
/// `M2Sequence::frequency` weights. Falls back to uniform selection if all
/// candidate weights are zero or negative.
inline int selectSequenceVariation(
    std::span<const pipeline::M2Sequence> sequences,
    int baseSequenceIndex,
    uint32_t roll) {
    const std::vector<int> candidates = collectSequenceVariations(sequences, baseSequenceIndex);
    if (candidates.empty()) return baseSequenceIndex;
    if (candidates.size() == 1) return candidates[0];

    uint64_t totalWeight = 0;
    for (int idx : candidates) {
        if (sequences[idx].frequency > 0) {
            totalWeight += static_cast<uint64_t>(sequences[idx].frequency);
        }
    }

    if (totalWeight == 0) {
        return candidates[roll % candidates.size()];
    }

    const uint64_t target = static_cast<uint64_t>(roll) % totalWeight;
    uint64_t cumulative = 0;
    for (int idx : candidates) {
        if (sequences[idx].frequency > 0) {
            cumulative += static_cast<uint64_t>(sequences[idx].frequency);
            if (target < cumulative) {
                return idx;
            }
        }
    }
    return candidates.back();
}

/// M2Sequence::flags bit 0 marks a non-looping (one-shot / hold-at-end) sequence.
inline constexpr uint32_t kM2SequenceFlagNonLooping = 0x01u;

/// Returns true when a state/channel/persistent-area effect sequence should
/// hold on its final frame instead of wrapping back to 0.
[[nodiscard]] inline constexpr bool stateEffectSequenceHoldsAtEnd(const pipeline::M2Sequence& seq) {
    return (seq.flags & kM2SequenceFlagNonLooping) != 0u;
}

struct StateEffectPlan {
    int firstSequence = -1;
    int idleSequence = -1;
    bool playingVariation = false;
    bool holdAtEnd = false;
};

/// Resolve the playback plan for a SpellVisualKit StateKit / ChannelKit /
/// PersistentAreaKit M2 model.
///
/// Models authoring Stand (0) + Hold (158) play Stand once and transition into
/// Hold. Models with no Hold (158) stay on their initial sequence; if that
/// sequence carries M2Sequence::flags & 0x01 (non-looping), hold at its final
/// frame rather than wrapping back to 0:
/// - One-shot impact/burst M2s (e.g. Disarm_Impact_Chest.m2 on StateKit 787,
///   HuntersMark_Impact_Chest.m2 on StateKit 2950) end with squirt emitters
///   spent, emitters disabled, or alpha=0, so holding at end stops them after
///   one play instead of re-bursting forever.
/// - Sustained-state 0x01 M2s (e.g. Ghost_State.m2, Cripple_State_Chest.m2,
///   Item_Bread.m2) keep single-key continuous emitters or alpha=1 active at
///   t=duration, so holding at end preserves them.
[[nodiscard]] inline StateEffectPlan resolveStateEffectPlan(
    std::span<const pipeline::M2Sequence> sequences) {
    StateEffectPlan plan{};
    if (sequences.empty()) return plan;
    int stand = -1, hold = -1;
    for (int i = 0; i < static_cast<int>(sequences.size()); ++i) {
        if (sequences[i].id == 0 && stand < 0) stand = i;
        if (sequences[i].id == 158 && hold < 0) hold = i;
    }
    plan.firstSequence = stand >= 0 ? stand : (hold >= 0 ? hold : 0);
    plan.idleSequence = hold >= 0 ? hold : plan.firstSequence;
    plan.playingVariation = plan.firstSequence != plan.idleSequence;
    plan.holdAtEnd = !plan.playingVariation &&
                     stateEffectSequenceHoldsAtEnd(sequences[plan.idleSequence]);
    return plan;
}

} // namespace wowee::rendering
