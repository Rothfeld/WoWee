# Game-object interaction

`build/bin/test_scene_pick '[quest-object]'` checks conditional activation and
large-object surface picking.

`GAMEOBJECT_FLAGS` bit4 requires the per-player `GAMEOBJECT_DYNAMIC` activation
bit1. Quest3524 activates Beached Sea Creature175207: flags remain4, dynamic
changes from0 to9 (activation plus sparkle). Picker and direct use share this
eligibility check. Runtime expansion metadata must match the packaged table.

Renderable M2 objects use their visible triangles for pick distance. The bound
sphere only rejects rays outside the object. Its far exit is not a valid surface
when the camera is inside the sphere; terrain behind the actual mesh must not
occlude the object. `ScenePickParams::trace` logs intersected object candidates,
actual server fields, mesh distance, and any occlusion rejection on clicks.

Lock.dbc slots describe alternative opening methods. The first skill method
chooses the cursor. An empty LockType cursor uses the normal opening/gear cursor;
it does not request the icon from a later alternative. Lock259 uses Open13 first
and Herbalism2 later. Native quest-active sea creature shows the gear cursor.

## Quest object sparkle

A game object whose `GAMEOBJECT_DYN_FLAGS` carry SPARKLE (0x08) glitters with
the corpse loot model, `Particles\LootFX.m2` (SpellVisualEffectName 14,
"HARDCODED Loot Art"). CMaNGOS sends the bit per player, with ACTIVATE, on a
chest, goober, generic or spell focus a quest of that player needs, and on all
of them to a game master; it clears the bit when the quest is removed,
completed or the chest is looted. Zeppelin Debris (quest 10161) shows none
before `.quest add 10161`, sparkles after it, and stops after `.quest remove`.
The effect sits at the object's model origin, scaled by the height of the
model's M2 header bounding box times the object scale, never below 1:
RuinedSteamTankGear01 (0.55) and Bush_Sansam (no box) at 1, GnomeBigGear 3.78,
AllianceVeteranBanner02 5.79. Gotcha: the scale is fitted to build 8606
captures, not read from the client; a scaled Fel Iron Deposit (box 2.05)
looked nearer 1.5 natively. Particle trails of LootFX's flare emitter still
read stronger than the original's.
Evidence: `_experiments/20261117T2300Z.go_sparkle/` in the workspace.

## Naj'entus Spine

Impaling Spine 39837 shows no kit model on the impaled player: its StateKit
7776 only holds animation 6, its ImpactKit 7682 plays
`nagalordshell_impact` on the chest. The spine is a game object. The stun
aura makes the target cast server-side 39929, which summons Naj'entus Spine
185584 (goober, display 7362 `G_NagaShellMissile`, size 6) at the target.
Its linked trap 185601 (Naj'entus Spine Trap, same display, size 1) appears
with it. Native draws both: the size-6 spine around the player and, on its
own, a small spine. Each server game object has its own M2 instance. The M2
renderer's same-model, same-position merge used to give the spine the size-1
trap's instance whenever the trap's create came first. The model has no bone
keyframes; its slight lean is authored and turns with the target's facing.
Reproduce with `.modify hp 60000` then `.aura 39837` at Black Temple 440.6
817.0 12.5: 39837 deals 4.5-5k and kills a level 40 test character. Gotcha: a
dead player's chat `.revive` did nothing on the pair; `revive <name>` on the
world console works. Spawning Naj'entus outside Black Temple dereferences the
missing instance script in `Reset()`. Evidence:
`_experiments/20261118T140851Z.najentus_spine/` in the workspace.

## Chair clicks and object picking

Right-clicking a chair sends the normal game-object use request. Camera drags
are rejected before picking; a previously selected chair cannot activate from
a click elsewhere. M2 cursor spheres use the local geometry box center and
half-diagonal, transformed without rotation-dependent radius inflation or
extra padding. Native TBC chair hover includes gaps between the chair's parts.
The picked object is excluded from its own collision-hull occlusion test.

TBC `GameObjectDisplayInfo.dbc` contains range-box fields 12 through 17. Chair
reach expands that local box by 3 yards. Object cursor color uses the same range
check as interaction; chairs have no name tooltip. When updating extracted
assets, update their `dbc_layouts.json` as well: the running client reads it from
its expansion asset directory, not the source `Data` directory.

Chair stand states retain the server seat heading while mouse, touch, or idle
orbit moves the camera. Leaving the chair restores normal camera-driven facing.

## World mouse clicks

Mouse press and release edges survive between rendered frames. NPC interaction,
loot, and targeting use the event's press/release coordinates, so a short click
is not lost when both edges arrive before the next frame. Virtual controller
mouse buttons retain their sampled held-state transitions.

`WOWEE_INPUT_TRACE=1` logs SDL button/motion events, sampled cursor coordinates,
button mask, and relative-mode state for diagnosing capture problems.

Mouse-look release restores the pointer to its press position. SDL's accumulated
relative movement remains available to click-versus-drag detection; it does not
change the visible cursor's restoration point.

## TBC interaction compatibility

`build/bin/test_input_integration '[guard-gossip],[npc-attack],[mail-coin],[mail-stationery],[gm-mail]'`
checks server gossip dispatch, direction-map refresh, NPC attack immunity,
coin artwork boundaries, and the TBC stationery callback.

Creature query `iconName` selects service cursors such as `Directions`.
Reaction color and attack permission differ: neutral NPCs may be immune to
player attacks or belong to a peaceful reputation faction. Gossip selection
sends the selected option to the server; destination labels such as "Auction
House" do not identify service activation requests. Guard destinations enter
both the FrameXML map landmark API and the minimap POI atlas renderer.

A usable game object's cursor, as build 8606 shows it
(`include/game/game_object_cursor.hpp`): a `GO_FLAG_LOCKED` object is
`UnableInteract` whatever the player knows or carries (Battered Footlocker
179486 with Pick Lock, Coilskar Chest 184716 with its key); a quest giver
object shows its status's `Quest`/`QuestTurnIn` (see quest marker section); lock slot 0 naming a
LockType cursor shows it without any skill check (Peacebloom `GatherHerbs`
without Herbalism); otherwise the type's cursor - the gear for chests, `Mail`
for mailboxes, `Buy` for guild vaults. Out of reach adds `Unable`. Gotcha:
only lock slot 0 counts - Alliance Strongbox 4095 (Lock 23, Lockpicking in
slot 1) is the gear. Native table: `_experiments/20261117T195204Z.pair0_go_cursors`.

A unit's cursor (`include/ui/world_cursor.hpp`), measured on spawned NPCs in
build 8606: a lootable corpse shows `Pickup` (the bag; not `LootAll`); a living
NPC its quest status's cursor, then Innkeeper, the server icon (Directions for
guards), RepairNPC, Trainer, Pickup for vendors, Buy for bankers and
auctioneers, Taxi, Speak for gossip and battlemasters; a stable master or a
quest giver with nothing for the player the plain pointer. Beyond 5.5555 yards
(3D, from the unit's position, whatever its size) the service cursor is the
`Unable` one, and right-clicking sends no gossip hello: native opened no
panel there for Marshal Dughan or Vaelastrasz (3D 5.536 yd opened, 5.562 did
not) whatever either unit's UNIT_FIELD_COMBATREACH, UNIT_FIELD_BOUNDINGRADIUS
or the player's scale, while CMaNGOS would answer out to 5 yd plus both combat
reaches (about 19.5 yd for Vaelastrasz). `build/bin/test_game_replay '[gossip]'`.
A game master (`.gm on`: the server makes the player immune to
NPCs) gets the plain pointer over attackable creatures, as in the original.
Gotcha: the corpse loot range is different and not modelled - the original's
bag turns `UnablePickup` at about 6.7 yards for a Clefthoof, 7.0 for a Warmaul
Brute and 11.6 for Gruul; table in
`_experiments/20261117T235000Z.pair8_unit_cursor_cavein/README.md`.

Readable game objects (type 9), including the Valley of Heroes monument
plaques, use `Interface\\Cursor\\Inspect.blp`. Out-of-range readable objects
use `UnableInspect.blp` through the shared interaction-range check.

A game object takes cursor, name tooltip and click only while it regards the
player better than unfriendly (`CGUnit_C::CanInteract`, mirrored in CMaNGOS
`Relations.cpp`): its creator's reaction when a unit created it, else its
`GAMEOBJECT_FACTION` template's, else neutral. The Blackrock Depths rune
doodads (`Doodad_DarkIronDwarfRune_*`, template 114) are hostile to players
and are scenery. Gotcha: this needs `GAMEOBJECT_FACTION`/`GAMEOBJECT_CREATED_BY`
in `update_fields.json` and `Friend0..3` in the `FactionTemplate` layout; an
installed data tree carries copies of both files that do not refresh.

Unit cursor picking intersects the active animation's authored bounding box,
transformed with the rendered instance. Unanimated models use their bind-pose
geometry box. Collision bounds can retain human dimensions on larger creatures
such as ForceofNature and must not determine their hover area. Picking accepts
gaps between limbs. Prop occlusion
uses visible triangles, so openings in objects such as candelabra remain
transparent to picking. Do not replace unit hover volumes with skinned-triangle
hits when changing scenery occlusion.
