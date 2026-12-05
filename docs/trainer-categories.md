# Profession trainer groups

`shownTrainerServices` in `src/addons/lua_quest_api.cpp` groups profession
services by their authored `SkillLineAbility.dbc` membership. Abilities with a
row belong to Recipes, including Mining Apprentice (2575), which neither creates
an item nor consumes reagents. Rank-teaching spells without a row, such as
Journeyman Miner (2582), belong to Development Skills.

The player's learned skills do not determine the heading. Filters, selection,
costs and training calls all resolve the same grouped rows, including headings.
The `[trainer]` integration regression covers initial training, subsequent ranks,
recipes and collapsed groups.

Native references: Muaat's trainer API rows in
`../_experiments/20261116T202100Z.trainer_recipes/`, and Kurdram Stonehammer's
Mining Apprentice view plus authored DBC probe in
`../_experiments/20261116T214820.890029Z.mining_trainer_category/`.

## Service filtering and recipe previews

Trainer services sit under 2.4.3's headers: a class trainer's are the
SkillLine names of each service's SkillLineAbility row (Assassination,
Poisons, Defense), a tradeskill trainer's are GlobalStrings
TRADESKILL_SERVICE_STEP/LEARN. All service APIs resolve the same filtered
rows so selecting or buying a row uses its actual spell. Service states are
recomputed from known and superseded spells, so a learned rank turns the next
one green without a new list. Addon saved globals restore after source files
and before ADDON_LOADED; loading them before source lets Blizzard_TrainerUI
defaults erase saved filters. Gotcha: native return counts matter (a
collapsed header answers three values, GetTrainerSelectionIndex nothing when
none); measured shapes are in
`_experiments/20261117T203052Z.trainer_skill_headers/README.md`.
GetNumTrainerServices counts only the shown rows, but every index API answers
past it with the trainer's other rows (headers too): at Pikkle with only
"available" showing and nothing to learn, the count is 0, row 2 is
"Journeyman Miner" and GetTrainerSelectionIndex is 2. Blizzard_TrainerUI then
selects row 2; answering nil there made it call CollapseTrainerSkillLine(2),
whose "Bad skill line" error stopped ClassTrainerFrame_Update before it set
the title, greeting, portrait and "All" button. The original orders those
extra rows by its earlier filtering; WoWee keeps list order
(`_experiments/20261118T191500Z.trainer_empty_list/` in the workspace).
Recipe item previews follow the spellTrigger=6 taught spell to its crafted item
and reagents rather than displaying the generic Learning spell.
