#pragma once

#include "game/corpse_harvesting.hpp"
#include "game/game_handler.hpp"
#include "game/game_utils.hpp"
#include <optional>

namespace wowee::ui {

struct CorpseHarvestPresentation {
    const char* tooltipGlobal;
    game::HarvestDifficulty difficulty;
    /// The player has any rank in the skill (the cursor and a click apply).
    bool knowsProfession;
    /// Interface\\Cursor name: Skin, GatherHerbs or Mine.
    const char* cursorName;
};

inline std::optional<CorpseHarvestPresentation> corpseHarvestPresentation(
    game::GameHandler& handler, const game::Unit& unit) {
    if (!(unit.getUnitFlags() & game::UNIT_FLAG_SKINNABLE) ||
        !game::isUnitCorpseState(unit.getHealth(), unit.getMaxHealth(), unit.getDynamicFlags()))
        return std::nullopt;
    const auto& creatures = handler.getCreatureInfoCache();
    const auto info = creatures.find(unit.getEntry());
    if (info == creatures.end()) return std::nullopt; // Query response pending.
    const auto requirements = game::corpseHarvestRequirements(info->second.typeFlags);
    const auto& skills = handler.getPlayerSkills();
    const auto skill = skills.find(requirements.skill);
    const uint32_t rank = skill == skills.end() ? 0 : skill->second.effectiveValue();
    return CorpseHarvestPresentation{requirements.tooltipGlobal,
        game::corpseHarvestDifficulty(unit.getLevel(), rank), rank != 0,
        requirements.cursorName};
}

} // namespace wowee::ui
