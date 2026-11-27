#pragma once

#include <cstdint>

namespace wowee::game {

/// What a skinnable corpse asks of the player (CMaNGOS CreatureInfo::
/// GetRequiredLootSkill): the skill line, the SPELL_EFFECT_SKINNING (95)
/// EffectMiscValue of the spell that harvests it (Skinning 0, Herb Gathering
/// 1, Mining 2), the Interface\\Cursor name shown over it, and the global
/// string of the tooltip line.
struct CorpseHarvestRequirements {
    uint32_t skill;
    uint32_t effectMiscValue;
    const char* cursorName;
    const char* tooltipGlobal;
};

constexpr CorpseHarvestRequirements corpseHarvestRequirements(uint32_t creatureTypeFlags) {
    if (creatureTypeFlags & 0x100) return {182, 1, "GatherHerbs", "UNIT_SKINNABLE_HERB"};
    if (creatureTypeFlags & 0x200) return {186, 2, "Mine", "UNIT_SKINNABLE_ROCK"};
    return {393, 0, "Skin", "UNIT_SKINNABLE_LEATHER"};
}

constexpr uint32_t corpseHarvestRequiredRank(uint32_t level) {
    return level < 10 ? 0 : level < 20 ? (level - 10) * 10 : level * 5;
}

enum class HarvestDifficulty { Unavailable, Orange, Yellow, Green, Gray };

/// The tooltip colour follows the skill alone: original 2.4.3 (pair 12) shows
/// Requires Mining green at Mining 375 against a level 65 spirit (required 325)
/// with no Mining Pick carried; the tool is only asked for by the cast.
constexpr HarvestDifficulty corpseHarvestDifficulty(uint32_t level, uint32_t rank) {
    const uint32_t required = corpseHarvestRequiredRank(level);
    if (!rank || rank < required) return HarvestDifficulty::Unavailable;
    if (rank >= required + 100) return HarvestDifficulty::Gray;
    if (rank >= required + 50) return HarvestDifficulty::Green;
    if (rank >= required + 25) return HarvestDifficulty::Yellow;
    return HarvestDifficulty::Orange;
}

} // namespace wowee::game
