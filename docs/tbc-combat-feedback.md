# TBC targeting and combat feedback

## Pet combat text and action bar

TBC 2.4.3 pet world floating combat text draws pet melee swings (normal and crit) in orange `(255, 132, 0)` gated by `PetMeleeDamage`, and pet spell abilities (e.g. Imp `Firebolt`) in yellow `(255, 222, 0)` gated by `PetSpellDamage`. `PetActionBarFrame` updates local command/reaction state and fires `PET_BAR_UPDATE` on `CMSG_PET_ACTION` (`Stay=0x07000000` and `Passive=0x06000000` have zero low 24 bits), `CMSG_PET_SPELL_AUTOCAST`, `CMSG_PET_STOP_ATTACK`, and `CMSG_PET_SET_ACTION`, and draws `UI-AutoCastButton.mdx` as animated orbiting golden sparkles. Evidence: `_experiments/20261120T132000Z.pet_bar_and_combat_text/` in the workspace.

## Cast failure text

`build/bin/test_tbc_cast_results` checks the result-to-GlobalStrings names.

Every cast failure shows the interface's own GlobalStrings line, named after
the result: TBC 0x14 is `SPELL_FAILED_CASTER_AURASTATE`, "You can't do that
yet" (Riposte without a parry). `include/game/cast_result_text.hpp` holds the
names; the loaded expansion's `GlobalStrings.lua` supplies the words. The
original shows them only on the red error line (UI_ERROR_MESSAGE, colour
1.0/0.1/0.1), never in chat. `SPELL_FAILED_DONT_REPORT` shows nothing.

Parameterised lines, as the 2.4.3 client fills them:

| Result | Example | Argument |
|---|---|---|
| NO_POWER | Not enough energy | `ERR_OUT_OF_<power>` by the spell's Spell.dbc PowerType |
| REQUIRES_SPELL_FOCUS | Requires Forge | SpellFocusObject.dbc name from the packet |
| TOTEMS / TOTEM_CATEGORY | Requires Blacksmith Hammer | first tool of the spell's two not carried |
| REAGENTS | Missing reagent: Copper Ore | item named by the packet |
| EQUIPPED_ITEM_CLASS(_MAINHAND) | Must have a Dagger equipped in the main hand | ItemSubClassMask.dbc name, else ItemSubClass.dbc DisplayName |
| ONLY_SHAPESHIFT | Must be in Stealth | SpellShapeshiftForm.dbc name of the spell's one Stances bit |

The original refuses a missing tool and missing equipment before sending:
Copper Modulator with nothing reads "Requires Blacksmith Hammer" although the
server checks reagents first, and Backstab unarmed reads the dagger line
instead of "You must be behind your target". WoWee checks both locally
(`missingEquipment`, `firstMissingTool`). An interrupted cast shows one
"Interrupted" from the cast result that follows SMSG_SPELL_FAILURE; a broken
channel shows nothing. Gotcha: the parameterised lines need the `Spell`
`Stances`/`Totem*`/`AttributesEx3`, `ItemSubClassMask` and
`SpellShapeshiftForm` layouts in the installed `dbc_layouts.json`.
Evidence: `_experiments/20261117T182446Z.pair7_cast_errors/` in the workspace.

## Cast bar text

`build/bin/test_cast_bar_text` and
`build/bin/test_input_integration '[cast-text],[channel-text]'` check the rule.

The player's cast bar shows UnitCastingInfo's third value (`text`), which
`include/game/cast_bar_text.hpp` decides as 2.4.3 does: for an OPEN_LOCK cast
at a game object, the object's opening text when it has one (its closing text
for a lock action 2); otherwise nothing for a spell with AttributesEx3 0x4
(NO_CASTING_BAR_TEXT: Opening 6477, Opening - No Text 22810); otherwise the
spell name. The first value stays the spell name. Measured on the original:

| Object | Spell | Bar |
|---|---|---|
| Battered Chest 2843 (no text) | Opening 3365 | Opening |
| Sapphire Signal Fire 185216 ("Extinguishing") | Opening 3365 | Extinguishing |
| Glowcap 182053 ("Collecting") | Opening - No Text 22810 | Collecting |
| Scarlet Monastery Torch 97701 (no text) | Opening 6477 | (empty) |
| Rizzle's Guarded Plans 179888 ("Examining") | Opening 6477 | Examining |
| none (Hearthstone) | Hearthstone 8690 | Hearthstone |

A channel's text is GlobalStrings CHANNELING. On TBC both functions answer
seven values (name, rank, text, texture, startTime, endTime, isTradeSkill;
no castID or notInterruptible), whole milliseconds, and nothing at all, not
one nil, while the unit casts nothing of that kind. LockType.dbc has no
"Opening" verb: its verbs are "Pick", "Gather", "Mine", "Open"; the words on
the bar come from Spell.dbc and the object's query response.
Gotcha: WoWee opens a chest it has no known spell for with CMSG_GAMEOBJ_USE,
so the server picks the spell: Glowcap gets Opening 6478 (no 0x4) where the
original casts 22810, and no UNIT_SPELLCAST_SENT fires. The text matches
either way. Evidence: `_experiments/20261119T1330Z.castbar_text/`.

## TBC combat feedback

Outgoing melee damage uses white numbers; ability damage uses yellow numbers.
XP appears above the player as `XP: <amount>` in purple, using FRIZQT__.TTF.
Ordinary damage lasts 1.5 seconds; XP lasts 4.5 seconds. The build-8606 popup
parameter table begins at 0xBBF1C0 (28-byte records); XP formatting is at
0x6089E0. Incoming floating combat text follows the `enableCombatText` setting.
Damage numbers over a unit (include/ui/floating_combat_text.hpp) keep a fixed
on-screen size at any distance: 30 interface units, critical 45 after a pop to
twice that over 150 ms. Ability yellow is (255,222,0). Every text is born with its
baseline 0.23 yd below the unit's name attachment (M2 attachment 18), a world offset
that does not scale with the model; an ordinary number climbs 1.33 yd/s, a critical
stays. Opacity ramps to 0.1 over 150 ms, then is full until 0.76 s
(critical and outcome words 1.0 s) and fades out by 1.5 s.
A hit shows its damage only: the absorbed, resisted or blocked part of a hit that
did damage is not written. A hit stopped whole is named by the GlobalStrings word
(MISS, DODGE, PARRY, BLOCK, EVADE, IMMUNE, DEFLECT, REFLECT, ABSORB, RESIST) at
number size, white for a swing and yellow for a spell; a swing of 0 with no reason
reads Miss. The pet's swings and spells are written over its victim too
(`PetMeleeDamage`). UNIT_COMBAT fires for every unit with a token whoever struck it,
with the school mask as arg5 (CombatFeedback colours non-physical yellow) and a
fully absorbed hit as WOUND, ABSORB, 0. Measured on pair 13 in
`_experiments/20261119T122954Z.combat_text`. Shadow: black at half opacity, 3 px right
and 1 px up at 720 lines. Texts over one unit never overlap: the newest keeps its
place, older ones are lifted a row (two font heights) at a time while within one
row of their own height, otherwise set to the right. Check with
`build/bin/test_floating_combat_text`.

Particle births retain their time within each render frame. Existing particles advance
before emission; new particles start at their elapsed age since birth, including
ballistic displacement. Short effects such as LootFX's 0.2-second stars must retain
their authored live population even at low rendering rates.

Terrain height queries can return the selected fan triangle's exact normal.
Walking collision must use that face normal: averaging heights across triangle
creases changes the 50-degree classification. Steep contact currently projects
falling motion onto terrain; the paired rockface route still shows a 3-5 yard
endpoint discrepancy and needs further native support-contact investigation.
WMO wall distance is measured after clipping the triangle to the player's body
span above the step budget, so low ramp edges do not block entry.

Warden scan-boundary validation must include payload semantics. A code-scan
address can decode as a DRIVER opcode by chance; a driver request still requires
a valid nonzero string-table index. Accepting an invented driver consumes later
memory checks and makes the server disconnect on a truncated response.

## Tab targeting

`build/bin/test_tab_target` checks the rule. Tab (TargetNearestEnemy) and
TargetNearestFriend pick only units within 30 degrees of the character's
facing, on screen and within 41 yards (3D), nearest first; each further press
steps one unit farther and wraps. A press more than 3 seconds after the
previous one starts again at the nearest. Corpses are skipped. These values
were measured on the 2.4.3 client; `include/game/tab_target.hpp` lists the
measurements. Gotcha: the native client also sometimes appends units within
about 10 yards outside the cone after the cone units; that set could not be
reduced to a rule and is not reproduced.

## Hostile auto-target acquisition

`Attack` (6603), `/startattack`, `StartAttack()`, `AttackTarget()`, and spells
carrying `AttributesEx & 0x200` (enables auto-attack: Sinister Strike, Backstab,
Kick, Riposte, ...), `Attributes & 0x04` (on-next-swing: Heroic Strike, Raptor
Strike), or `AttributesEx2 & 0x20` (auto-repeat: Auto Shot, Shoot) auto-acquire
the nearest live attackable enemy using the Tab-target rule when invoked unnamed
with no target or a friendly/self target. Hostile spells without those flags
(Gouge, Sap, Blind, Throw, Fireball, Frostbolt, Smite, Shadow Word: Pain) do not
auto-acquire. A selected dead corpse is never auto-switched and refuses with
`ERR_INVALID_ATTACK_TARGET`. Equipment, combo-point, and dead-caster checks run
before auto-acquisition; power and range checks run after it. Measured on native
2.4.3 (`_experiments/20261120T091749Z.attack_autotarget` in the workspace) and
checked by `test_spell_classification '[autotarget]'` and
`test_game_replay '[autotarget]'`.

## Duel requests

The duel menu casts spell 7266 through the active expansion packet parser.
TBC writes spell ID first, then cast count and target mask; it has no Wrath
cast-flags byte. `test_input_integration '[duel]'` checks the actual Lua menu
API through the outgoing packet, including the opponent GUID.

## Target removal

Selected entities leaving visibility or despawning must use `clearTarget()`;
raw GUID assignment bypasses `PLAYER_TARGET_CHANGED` and leaves FrameXML showing
stale names with invalid portrait, level and health. Melee ability autoattack
follows Spell.dbc `AttributesEx` bit 0x200, including Sinister Strike ranks.

## Cursors, melee feedback and selection

The in-game default cursor uses `Interface/Cursor/Point.blp` over empty world
space and FrameXML. Contextual world cursors take precedence. Software cursor
rendering stops while SDL relative mouse mode is active or mouse focus is absent.

Attack mode stays armed outside melee range. Local attack intent drives the
action-button checked state, combat ready pose, and selected attack target's
ground-circle pulse. Server swing-error packets report range; explicit stop,
target death, or server attack stop ends attack mode. No local distance timer
cancels or periodically resends attack commands.

The ground-circle pulse approximates the roughly one-second pink/yellow cycle
observed in build 8606 footage; exact native color curve is not established.
AppearanceComposer owns weapon attachment changes and requests draw animations
through ActivityFSM. Combat stance transitions do not draw or sheath again.
Explicit draw animation completes over combat idle; attack animations retain
priority. Regression test: `test_character_animator`.

Clearing selection (including Escape) sends attack stop and zero selection to
the server. Attack-button toggling and stop-on-target-change use local attack
intent, including the interval before server swing confirmation. Cancelling
attack does not require a currently selected target.

CMaNGOS emits melee range errors only when its swing error changes. The client
repeats the active range warning at the UI warning interval until a successful
swing, a different swing error, or attack cancellation clears it. This does
not resend attacks or cancel attack intent. TBC melee uses ERR_BADATTACKPOS
("You are too far away!"). MessageFrame text and shadows honor justifyH,
including UIErrorsFrame's CENTER and chat frames' LEFT alignment.
