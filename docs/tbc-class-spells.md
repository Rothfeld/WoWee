# TBC class spells and action bars

## TBC talents and spell tooltips

`build/bin/test_spell_description_format` checks Spell.dbc description tokens
against native 2.4.3 text ("by $/1000;S1 sec." is "by 0.5 sec.").

The 2.4.3 talent frame (TalentFrameBase.lua) reads GetTalentPrereqs in
threes (tier, column, isLearnable); a fourth value aborts TalentFrame_Update
and leaves every icon coloured with no branches. GetTalentInfo's meetsPrereq
is not the prerequisite talent (native answers 1 for Riposte without
Deflection). Unspent points are PLAYER_CHARACTER_POINTS1. TBC
SMSG_REMOVED_SPELL and SMSG_SUPERCEDED_SPELL carry uint16 spell ids.

Talent and spell tooltip texts come from GlobalStrings (TOOLTIP_TALENT_*,
SPELL_*). Unmet requirements are ff2020, descriptions NORMAL_FONT_COLOR.
Gotcha: Talent.dbc prerequisites, the description columns and
UNIT_FIELD_BASEATTACKTIME live in `dbc_layouts.json`/`update_fields.json`;
an installed data tree keeps old copies. Not modelled: spell modifiers in
descriptions and tooltip values other than cost, and the hidden range of
self-cast spells such as Slice and Dice (native omits its 100 yd range).

The 2.4.3 spellbook has General plus one tab per class skill line:
SkillLine.dbc category 7 whose SkillRaceClassInfo row for the player's race
and class has flag 0x400 (rogue: Assassination, Combat, Subtlety; Internal
once a test spell of it is known). Professions, Lockpicking, Poisons,
racials, another class's spells and spells without a skill line (Hearthstone)
are in General. Tabs and spells are in name order without case ("Judgement
of the Crusader" before "Judgement of Vengeance"), spells of one name by the
number in their Rank text (Consecration Rank 1, 26573, before Rank 2, 20116;
Holy Light Rank 10 after Rank 9), then by id; all known ranks are listed.
Only the server's spells are in the book: no Hearthstone or Attack is added,
and an action slot the server sends empty is empty. Attack shows the main
hand's icon, or Interface\Buttons\Spell-Reset with none. `/cast` and
`CastSpellByName` look names up in the book (Righteous Fury is 25780 there,
not the hidden 25781 the server also sends). Gotcha: `SkillRaceClassInfo` is a
`dbc_layouts.json` entry, so an installed data tree needs the new copy.

An M2 batch whose animated colour alpha or texture weight is zero is not
drawn in any blend mode (opaque would otherwise stay solid, additive would
still add). Rookery Egg (175124, G_DragonEggFreeze.m2) shows its ice shell
only in Open/Opened; READY is the bare spiky egg.

## Class buffs, armour and unit tokens

Measured against native 2.4.3 on pair 21 with every caster class at 70
(`_experiments/20261119T095500Z.class_ui_b` in the workspace: probe addon,
provisioning and paired captures).

- `UnitBuff`/`UnitDebuff` answer the Spell.dbc Rank ("Rank 8" for Devotion
  Aura on the player and on party members, "" for Righteous Fury), and
  duration and timeLeft only for an aura the player cast (the server's
  SMSG_SET_EXTRA_AURA_INFO goes to the caster alone): Water Shield 600,
  260.8; Devotion Aura 0, 0; nothing for a totem's Strength of Earth or a
  party member's Totem of Wrath. `GetPlayerBuffName(slot)` answers name and
  rank.
- Shaman: Windfury and Flametongue Weapon (SPELL_ATTR_HELD_ITEM_ONLY 0x200)
  are cast at the main-hand item without a cursor; empty-handed "Your weapon
  hand is empty". `GetWeaponEnchantInfo` answers per enchanted hand (1,
  1744738, 0 for Windfury on the main hand; nothing without an imbue).
  `GetTotemInfo` names the totem unit ("Searing Totem VII"),
  `GetTotemTimeLeft` whole seconds. Ghost Wolf and other forms draw at
  their display's CreatureModelAlpha (4613: 102).
- Pets: `GetPetActionInfo` in 1/nil with the rank as a spell's subtext and
  Follow lit for the current command; `GetPetActionCooldown` ready is 0, 0, 1
  for a spell and 0, 0, 0 for a command; `GetPetHappiness` without happiness
  nil, 100, 0; `GetSpellAutocast(slot, "pet")` 1 for an active pet spell.
  `UnitClass` of a pet or creature answers its name first. UNIT_PET
  "player" fires again when the pet comes into sight (the pet bar shows on
  summon) and UNIT_PET "party1" for a member's pet; `partypet1`/`raidpet1`
  are tokens, and a member in sight names its pet in UNIT_FIELD_SUMMON.
- `IsUsableAction` is nil, nil without a spell's reagent (Slow Fall without
  a Light Feather). `GetSpellPenetration` is PLAYER_FIELD_MOD_TARGET_RESISTANCE
  negated (10 with Arcane Subtlety).
- `UNIT_AURA` and `PLAYER_AURAS_CHANGED` fire when a unit's aura fields
  change, not with every values update (a mana tick every two seconds).
- `UnitArmor` answers base, effective, armor, posBuff, negBuff from the
  resistance fields: 154, 1359, 1359, 1205, 0 under Devotion Aura, which the
  paper doll draws in green. `GetSpellBonusDamage(school)` answers that
  school's PLAYER_FIELD_MOD_DAMAGE_DONE_POS (0 for physical).
- `GetTalentInfo`'s isExceptional is Talent.dbc Flags bit 0 (Aura Mastery,
  Divine Favor, Holy Shock).
- `party1pet`, `raid3pet` are the member's pet (GROUP_UPDATE_FLAG_PET_GUID
  of SMSG_PARTY_MEMBER_STATS), nothing without one; `party1target` its
  target. The number used to be read and the rest ignored, so `party1pet`
  was party1.
- An instant cast fires `UNIT_SPELLCAST_SENT`, `UNIT_SPELLCAST_SUCCEEDED`,
  `UNIT_SPELLCAST_STOP`: no `UNIT_SPELLCAST_START`, and STOP after
  SUCCEEDED. A refusal fires `UNIT_SPELLCAST_FAILED` (after "Requires Earth
  Totem", "You have no target.") and STOP only if a START came first. A
  channel ends with `UNIT_SPELLCAST_CHANNEL_STOP` "player", "Evocation", "".
- After `PLAYER_ENTERING_WORLD` of a newly built interface (login and
  ReloadUI) come `UPDATE_INVENTORY_ALERTS`, `PLAYER_AURAS_CHANGED`,
  `PET_BAR_UPDATE` and `UPDATE_FACTION`, as 2.4.3 sends them. UPDATE_FACTION
  is what puts the max-level bar in place of the experience bar at 70, and
  with it the stance and pet bars 5 pixels lower.

## Power regeneration and unit power events

`build/bin/test_game_replay '[power]'`

Measured against native 2.4.3 on pair 13 with a logging proxy on both
clients (`_experiments/20261119T115417Z.mana_regen_pair13` in the workspace).

- Neither client predicts regeneration. Mana, energy and rage move only when
  UNIT_FIELD_POWER1..5 arrive; CMaNGOS Player::RegenerateAll sends them every
  2 s (mage level 10: +12, level 70: +36, energy +20, rage -2.5). The five
  second rule pauses mana for about 6 s after a cast.
- Every changed power field fires its own event, in field order: a druid's
  Cat Form block is UNIT_MANA, UNIT_RAGE, UNIT_ENERGY, UNIT_DISPLAYPOWER,
  UPDATE_SHAPESHIFT_FORM; a level-up UNIT_HEALTH, UNIT_MANA, UNIT_MAXHEALTH,
  UNIT_MAXMANA, UNIT_LEVEL. 2.4.3 never fires UNIT_POWER.
- A party member out of sight (SMSG_PARTY_MEMBER_STATS) fires the per-power
  name for a value that changed, not for a flag that was sent: UNIT_MANA
  party1 every 5 s while it regenerates; a level-up UNIT_LEVEL, UNIT_HEALTH,
  UNIT_MAXHEALTH; a shift UNIT_DISPLAYPOWER, UNIT_ENERGY, UNIT_MAXENERGY.

Gotcha: above level 70 mana does not regenerate on either client. That is
the server's data, not the client: rows 71-100 of the TBC
gtRegenMPPerSpt.dbc hold 0.00009 (level 70: 0.00933), CMaNGOS clamps only
above level 100, and Player::Regenerate truncates the 2 s amount to an
integer, so a level 71 mage with PLAYER_FIELD_MOD_MANA_REGEN 0.185 gains 0.

## Action button usability

`IsUsableAction`/`IsUsableSpell` follow Spell.dbc data, measured against
native 2.4.3 (rogue): Stances/StancesNot with SpellShapeshiftForm.dbc flag 1
(Stealth acts as no form, so Vanish stays usable in it), CasterAuraState and
CasterAuraStateNot against `UNIT_FIELD_AURASTATE` (Riposte needs state 1),
EquippedItemClass with the main/off-hand attributes (Shiv, Fishing), Totem
tools (Pick Lock, Disarm Trap), not-in-combat, finishing-move combo points,
then power. Only power answers `notEnoughMana`; everything else is
(nil, nil): Ambush out of stealth at 30/60 energy is (nil, nil). Cooldowns
are not part of it. Item actions count equipped items and use their on-use
spell (food is unusable in combat). Gotcha: these columns live in the
installed `dbc_layouts.json`, which does not refresh with the build.

`ACTIONBAR_UPDATE_USABLE` fires only when some slot's answer changes
(compared every frame): native fires it as energy crosses a cost, on
combat, stealth and cooldown-event changes, and not for 100 -> 90 -> 80
energy. A spell with attribute 0x02000000 (Stealth, Cold Blood) is
unusable while its own aura is up; its cooldown starts at
SMSG_COOLDOWN_EVENT and `GetActionCooldown` answers enable 0 until then.
`IsActionInRange` is nil for spells not aimed at a unit (Distract, Pick
Lock), harmful spells at an unattackable unit and excluded creature types
(Sap at a deer); a ranged-weapon range (SpellRange flag 2) is 0 inside
melee reach. The global cooldown comes from StartRecoveryCategory 133 and
StartRecoveryTime (1 s for rogue abilities; Stealth, Vanish and Attack
none). Spell buttons count their reagent (Vanish shows Flash Powder).
Evidence and probe addon: `_experiments/20261117T214218Z.usable_action_pair2`
in the workspace.

## Spell and melee range

Range to a unit is 3D, centre to centre, and takes both units'
`UNIT_FIELD_COMBATREACH` (`spellclass::checkSpellRange`,
`GameHandler::unitSpellRange`). Melee (SpellRange flag 1, Sinister Strike)
reaches both reaches plus 4/3 yard, never less than 5: a human (1.5)
reaches Onyxia (23.4) from 26.23 yards. Other ranges are MaxRange plus both
reaches (from Onyxia: Blind 10 -> 34.9, Fireball 35 -> 59.9); a MinRange gets
both reaches too (Charge 8-25 -> 32.9-49.9); a ranged weapon (flag 2: Throw, Shoot) is too
close inside melee reach. Bounding radius and model size play no part.
`IsSpellInRange`, `IsActionInRange` (button colour) and the cast itself use the
same answer: out of range the cast is refused before sending, with
"Out of range." or "Target too close" and `UNIT_SPELLCAST_FAILED`, after the
equipment check. Auto-attack out of melee reach says "You are too far away!"
at once, again for the server's `SMSG_ATTACKSWING_NOTINRANGE`, then every 4 s.
`CheckInteractDistance` is 30 yards for 1 and 4, 11.11 for 2, 10 for 3,
whatever the reaches. Measured on pair 2 with a stunned Mottled Boar whose
reach was set by `.debug setvaluebyname UNIT_FIELD_COMBATREACH`; evidence,
probe addon and scripts: `_experiments/20261118T170000Z.melee_range_pair2` in
the workspace. Gotcha: a GM (`.gm on`) gets nil for every harmful spell, so
range answers need `.gm off`.

## Ground-targeted spells

A spell whose Spell.dbc Targets has TARGET_FLAG_DEST_LOCATION (0x40: Blizzard,
Flamestrike, Rain of Fire, Hurricane, Mass Dispel) arms a ground target instead
of casting (`GameHandler::beginGroundTarget`; `SpellIsTargeting` is true). Under
the cursor build 8606 lays `Interface\SpellShadow\Spell-Shadow-Acceptable.blp`
on the terrain and WMO triangles at the largest SpellRadius.dbc radius of the
spell's effects (Spice Mortar 31364: 10 and 20 yards, drawn at 20), fixed to
the world with the triangle's apex north and the texture mirrored left to right
as seen from above, with the `Cast` cursor. The click casts at the first
terrain or WMO surface the cursor ray meets; units do not stop it (Blizzard
clicked on a Target Dummy lands 6.5 yards behind it). TBC CMSG_CAST_SPELL
carries mask 0x40 and the server-order x, y, z, and nothing else even with a
unit selected (the server's SMSG_SPELL_GO echoes flags 0x40, no unit).
Measured on pair 8: WoWee and native destinations for the same pixel under the
same camera agree within 0.05 yd on ground, a WMO porch and through an NPC.

Reach is 3D from the player to the point, SpellRange max range with the
player's range modifiers, no combat reach (CMaNGOS `Spell::CheckRange` for a
destination). Beyond it the cursor is `UnableCast` and the reticle turns to
`Spell-Shadow-Unacceptable.blp`; the colour switches at the same hover step as
native. A click beyond it fires UNIT_SPELLCAST_SENT, "Out of range."
(ERR_SPELL_OUT_OF_RANGE, with the full stop) and UNIT_SPELLCAST_FAILED and puts
the target down. Right-click puts it down with UNIT_SPELLCAST_FAILED; Escape
through `SpellStopTargeting`. A click on the sky leaves it armed. Volley
without a ranged weapon is refused before arming; Consecration (Targets 0)
casts at once. Line of sight is the server's (SPELL_FAILED_LINE_OF_SIGHT).

Not matched: native draws the red Unacceptable art at a fixed size of about
1.4 yards half side whatever the spell's radius (Flamestrike 5 and Blizzard 8
measured alike); WoWee draws it at the spell radius. Native paints only the
lowest yard or two of a wall (Goldshire smithy foundation, at 5, 8 and 20 yard
radii alike) where WoWee paints the wall up to the radius. Native Escape fires
UNIT_SPELLCAST_STOP; WoWee fires none. Native fires more
CURRENT_SPELL_CAST_CHANGED / CURSOR_UPDATE pairs around arming and casting.
Evidence: `_experiments/20261119T1555Z.ground_target_pair8/` in the workspace.

## Action bar macros, stances and keys

Measured on pair 2 against native 2.4.3 (rogue). A macro button stands for
the spell or item of its `#showtooltip <name>` line, else of its first
`/cast`, `/use` or `/castsequence` line whose conditions hold (`[stealth]`
picks Ambush in stealth, Sinister Strike out of it). Its icon is its own,
or for the question mark (macro icon 1) that spell's or item's icon;
`IsUsableAction`, `GetActionCooldown`, `IsActionInRange`, `GetActionCount`,
`IsConsumableAction` and `IsCurrentAction` answer for that spell or item.
`/say hi` is usable with enable 0; a name the player lacks
(`/cast Sinister Strike(Rank 1)`, `/use 13` on an empty slot) is unusable.
The tooltip is the spell's with `#showtooltip`, else the macro name.
Macros are listed by name in each half and kept by identity: account n,
character 0x01000000|n (server action type 0x40/0x41, as native). The
interface's index is the place in the sorted half, so a rename moves a
macro's index while its buttons keep it. 2.4.3 indexes are 1-18
(account) and 19-36 (character), and
`CreateMacro(name, iconIndex, body, local, perCharacter)` takes an index
into the 780-entry icon list: the question mark, then Ability_* and
Spell_* icons by name. Gotcha: a character config with 3.3.5 ids (37-54)
keeps those macros, but on TBC the interface no longer lists them.

Account ("General") macros are the account's, character macros the
character's, as on native 2.4.3 (`WTF/Account/<ACCOUNT>/macros-cache.txt`
and `.../<Realm>/<Character>/macros-cache.txt`). WoWee keeps the account's
in `<config root>/accounts/<ACCOUNT>/macros.cfg` and the character's in
`characters/<Name>.cfg`, both as `macro_<id>_text/_name/_icon` keys. Both
halves are read anew whenever a character is selected (native picked up an
edit made to its account file between two logins), so a General macro made
on one character is there on the next one, in the same session or after a
restart, and nothing of one character's own half reaches another. Ids are
one past the highest of the half (native: GenA 1, GenB 2, delete GenA,
GenC is 3). Configs written before the account file kept account macros
per character: the first login with the new layout takes the logging-in
character's and then the account's other characters' account macros into
the account file and removes them from their configs (log lines "Account
macro <id> (<name>) of <character>: ..."). Identical macros become one; a
different macro under an id already taken waits for its own character's
login, where it gets the next free id (or joins an identical macro) and that
character's buttons follow it (CMSG_SET_ACTION_BUTTON). With both halves
full it stays in the character's config. Gotcha: native also uploads both
halves to the server (`account_data` type 4, `character_account_data`
type 5, at the next login) and fetches them when its local copy differs;
WoWee does not exchange account data, so macros made by native on the same
account do not reach WoWee and the other way round.
`build/bin/test_macro_store`; evidence:
`_experiments/20261119T102205Z.macros_account_split` in the workspace.

An item goes onto a button only if it can be equipped or has an on-use
spell; Blinding Powder or Copper Ore stays on the cursor, silently. A
button whose spell the player does not know (a superseded rank stored
by the server) is empty: `HasAction` nil.

The stance bar lists the known spells with Spell.dbc AttributesEx2 0x10
(USE_SHAPESHIFT_BAR: the paladin auras) or an aura 36 (MOD_SHAPESHIFT) effect
without AttributesEx2 0x2 (NO_SHAPESHIFT_UI keeps Shadowform and Ghost Wolf
off it), ordered by Spell.dbc StanceBarOrder: Battle, Defensive, Berserker
Stance; Bear, Aquatic, Cat, Travel, Moonkin, Flight Form; Devotion,
Retribution, Concentration, Shadow, Frost, Fire Resistance, Sanctity,
Crusader Aura. A button is lit while its form is on or, for an aura, its
spell's aura is on the player. `GetShapeshiftForm` is the place of the
active one in that list with the hidden forms counted (1 in Stealth, 1
under Devotion Aura, 1 in Shadowform with `GetNumShapeshiftForms` 0). An
active form spell shows its `ActiveIconID` and counts as current. A spell
whose StancesNot holds the current form (Flash Heal in Shadowform) is
refused without a word: `UNIT_SPELLCAST_FAILED`, nothing sent. Gotcha:
StanceBarOrder is only in the TBC `dbc_layouts.json`; the other expansions
log an error and fall back to forms only, by spell id. A cast also counts as current from `UNIT_SPELLCAST_SENT` until
the server answers it. Default keys: Shift-1..6 page the main bar,
Ctrl-1..0 are the bonus bar, Ctrl-F1..F10 the stance bar.

Using a spell that has a Spell.dbc ActiveIconID while its own aura is on
the player sends CMSG_CANCEL_AURA instead of a cast, from the action bar,
stance bar, spellbook or /cast, before cooldown, power and usability
refusals: Stealth, Shadowmeld, druid forms, Shadowform, Ghost Wolf, paladin
auras, hunter aspects, summoned mounts. If the aura has no buff icon
(AttributesEx 0x10000000: warrior stances) nothing is sent. Spells without an
ActiveIconID cast again (Trueshot Aura, tracking, timed buffs) or refuse as
not ready (Cold Blood). Duration, form and attribute 0x02000000 do not decide
it. While the aura is up the button shows the ActiveIconID, and
ACTIONBAR_SLOT_CHANGED <slot> fires as it lands and goes. `CancelShapeshiftForm`
(/cancelform) cancels the aura holding the current form under the same
buff-icon rule. Measured on pair 13 with a packet-logging proxy:
`_experiments/20261118T205000Z.toggle_aura` in the workspace.

Spell descriptions apply the damage modifier (SpellModOp 0) to direct
damage effects only; a fractional result reads as "316 to 317%". Gotcha:
CMaNGOS sends SMSG_SET_FLAT/PCT_SPELL_MODIFIER only while it applies
auras. A relaunch inside the 30 s logout window resumes the old session
and receives none, so costs and damage read unmodified. Evidence and
probe addon: `_experiments/20261118T074449Z.actionbar_pair2` in the
workspace.

## Class interface: warrior

Measured on pair 9 against native 2.4.3 with a level 70 human warrior made
by `.learn all_myclass` / `.learn all_mytalents` (probe addon and tables:
`_experiments/20261119T095335Z.class_ui_a` in the workspace).

- Rage and runic power are held in tenths; `UnitMana`/`UnitManaMax` answer
  whole points (warrior maximum 100), `UnitPower` too. Rage ticks, decay and
  stance changes then match native point for point.
- Execute's TargetAuraState 2 is tested on the target's
  `UNIT_FIELD_AURASTATE`: unusable with no target or one above 20%, usable
  (nil, 1 without rage) below. Overpower needs the target's combo point
  (AttributesEx 0x100000), as finishing moves do.
- Refusals in native order: a melee ability (SpellRange flag 1) with
  nothing selected ("There is nothing to attack.", no
  `UNIT_SPELLCAST_FAILED`: Execute without rage, Shield Bash in Berserker
  Stance), then power ("Not enough rage", with `UNIT_SPELLCAST_FAILED`),
  then the form ("Must be in Berserker Stance" for Intercept with nothing
  selected, with `UNIT_SPELLCAST_FAILED`), then the target.
- Spell names (`IsUsableSpell("Cleave")`, `GetSpellTexture`,
  `IsCurrentSpell`) resolve through the spellbook: the highest rank, or the
  `Name(Rank n)` asked for. A known spell outside the book (the Enrage
  talent aura) answers nothing. `IsCurrentSpell` answers as
  `IsCurrentAction` does (Battle Stance while in it).
- The action bar is the server's `SMSG_ACTION_BUTTONS`: empty slots are
  empty (no client Attack/Hearthstone defaults; a new warrior's page one is
  empty, its Battle Stance page holds Attack, Heroic Strike and bread). When
  `SMSG_SUPERCEDED_SPELL` replaces a rank on a button the client sends
  `CMSG_SET_ACTION_BUTTON` with the new rank, as native does.
- A talent whose spell a trainer rank replaced (Mortal Strike rank 1 by
  rank 6) counts as learned through SkillLineAbility `SupercededBySpell`
  (column 8, a `dbc_layouts.json` entry).
- Paper doll: `UnitDamage` is the server's UNIT_FIELD_MINDAMAGE..
  MAXOFFHANDDAMAGE (76.94 - 79.14, off hand 42.86 for sword and shield);
  `UnitAttackSpeed` has no off-hand value for a shield; an empty weapon slot
  (ranged too) trains Unarmed, a non-weapon (shield) nothing; skill readouts
  put SKILL_INFO's permanent (talent) bonus into the base: Defense 1 with
  Anticipation is 21, 0.
- `UNIT_AURA`/`PLAYER_AURAS_CHANGED` fire when an update block carries an
  aura field, not on every rage tick.

## Class interface: rogue, druid, hunter

Same pair and probe as the warrior section.

- Rogue: `/use Instant Poison VII` then `/use 16` poisons the main hand:
  `GetItemInfo`/`GetItemCount` take item names (from the item cache), which
  is how `/use` tells an item from a spell. Any item not yet soulbound asks
  `BIND_ENCHANT` first (a Worn Dagger, bonding 0). `ERR_SKILL_GAINED_S` is
  printed when a skill line appears ("You have gained the Poisons skill.").
- A form change fires `UPDATE_BONUS_ACTIONBAR` then `UPDATE_SHAPESHIFT_FORM`
  only (Defensive Stance, Stealth, Cat Form alike).
- Druid: stance bar order is StanceBarOrder, then form id (Tree of Life,
  form 2, before Moonkin, form 31; both order 4). In a real shapeshift
  (SpellShapeshiftForm flags 0x1 and 0x100 clear) a NOT_SHAPESHIFT spell
  without Stances is usable, and casting it cancels the form first (Healing
  Touch, Dire Bear Form from Cat Form). The player's portrait shows the form:
  a display other than `UNIT_FIELD_NATIVEDISPLAYID` is drawn as a creature,
  and a display change fires `UNIT_MODEL_CHANGED`/`UNIT_PORTRAIT_UPDATE` for
  every token of the unit. `UnitDamage`/`UnitRangedDamage` percent is
  `PLAYER_FIELD_MOD_DAMAGE_DONE_PCT` (1.1 with Naturalist).
- Hunter: `HasPetUI` 1, 1 for a pet with happiness; `GetPetHappiness` gives
  the loyalty rate (-10, 5, 20); `GetPetLoyalty` is PetLoyalty.dbc;
  `GetPetTrainingPoints` the two halves of `UNIT_TRAINING_POINTS`;
  `GetPetFoodTypes` ItemPetFood names by CreatureFamily PetFoodMask;
  `GetPetExperience` reads the pet's fields. Auto Shot (AttributesEx2 0x20)
  wears the ranged weapon's icon. A quiver's `GetInventoryItemCount` is what
  it holds. Beast Training (SkillRaceClassInfo 0x492: 0x400 with 0x80) is in
  General.
- A hit taken during a cast or channel plays its reaction once and the held
  animation returns (Tame Beast while the beast fights back), as a remote
  unit's cast hold already did. Gotcha: whether native plays CombatWound over
  a channel at all was not observed; a native tame on the pair kept failing.
