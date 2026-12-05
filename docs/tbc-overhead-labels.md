# TBC overhead labels and hover

Overhead health plates and plain world names use different presentation rules.
TBC plates use `Interface/Tooltips/Nameplate-Border.blp` and
`Interface/TargetingFrame/UI-TargetingFrame-BarFill.blp`, with white names,
yellow hovered names, a separate level field, and reaction-colored health.
Friendly unflagged player plates use blue health. NPC subtitles, percentage
text, and custom aura dots are omitted from legacy plates.

Plate anchors use M2 attachment 18 (29 when mounted), plus the native
2/3-yard plate offset. The frame's top aligns to that point; its health bar
sits below it according to the original artwork geometry. Plain names use
perspective-scaled text with a raised baseline, calibrated against build 8606.
They sample scene depth per pixel, so tent fabric and other model geometry
can hide part of a name. The final water pass must preserve resolved depth
with STORE for this to work. Character hover also illuminates attached weapons.

Plate range is measured from the player, independently of camera zoom. Units
outside plate range can still show a plain world name according to name settings.
Legacy plate eligibility also requires its original projected anchor inside the
viewport. Visible artwork clamps horizontally inside the viewport; its top stays
at least 1.5 frame heights below the top edge. Once the anchor leaves, the unit
uses the ordinary world-name path. Native WorldFrame queries measured a
156.651184 by 39.162796 frame and a clamped top of 709.255859 in a 768-unit UI.
These are frame-relative dimensions, so viewport and UI scaling apply together.
Use `test_nameplate_stacking` for viewport, artwork, and overlap regressions.
Legacy world names follow visible units without an additional 40-yard camera
cutoff or five-yard label fade. Scene depth still occludes their pixels.
Dead units retain gray plain names under the normal category-name settings and
the target override. Their health plates are hidden regardless of plate toggles.
Neutral attackable creatures use the enemy-plate toggle. A visible plate retains
its name even when the ordinary NPC-name setting is disabled. Plain names scale
with perspective and have no clickable plate rectangle.

World picking and visible plate hit tests produce one mouseover GUID. It drives
mouseover macros and character highlight. It does not reveal a world name: with
`UnitNameNPC` 0 a hovered NPC shows no name in build 8606 (Daelyshia capture,
`_experiments/20261117T102218Z.flight_marker_name_offset/h2-hover-original.png`);
only the target, a visible plate, or the category setting shows one. FrameXML and
ImGui mouse ownership suppress underlying world input. Character hover adds
neutral texture illumination before fog, without modifying texture alpha or
preview rendering. Moving off the unit or plate clears the highlighted instance.

Build 8606's anonymous WorldFrame children expose the original textures, text
fonts, region geometry, and health colors. Geometry was queried at a 768-unit
logical UI height with 1280x720 presentation. Native and WoWee captures cover
Adlin Pridedrift, Balir Frosthammer, Coldridge Mountaineers, and another player.
They verify plate artwork, name colors, level placement, model/plate hover,
and range at the comparison camera distance. They do not
establish pixel-exact anchor placement, highlight intensity under every lighting
condition, or boss/elite artwork parity.

In TBC, `ShowFriendNameplates()` / `HideFriendNameplates()` and the saved
`FRIENDNAMEPLATES_ON` variable control friendly plates. Stock FrameXML restores
this variable through `UpdateNameplates()`. A comparison restart must close the
client normally: SIGTERM bypasses saved-variable shutdown and resets this state.

NPC equipment uses the three server update slots. In TBC these contain
ItemDisplayInfo IDs, with inventory type in UNIT_VIRTUAL_ITEM_INFO; in Wrath
these contain item entries, resolved through Item.dbc. Main hand, off hand,
and ranged weapons use the same model attachments and sheath transforms as
player equipment. Changes to slot metadata or sheath state rebuild attachments.
Non-humanoid creature models can carry weapons when their M2 defines the required
attachment; CreatureDisplayInfoExtra is not a prerequisite.

Broken weapons (`include/core/broken_weapon_visibility.hpp`): the original stops
drawing the local player's weapon when its ITEM_FIELD_DURABILITY drops to 0,
and draws it again on repair, any sheath change, re-equip or a new player model
(login, map change). Hidden too is a weapon held in the same hand in the current
sheath state (off hand vs bow, left hand). A weapon already broken at login is
drawn. Armour never hides; other players' broken weapons stay drawn (their item
objects never reach the client). The character frame's figure follows the world
model. Evidence: `_experiments/20261118T124909.broken_items/` in the workspace.

NPC corner tooltips use GameTooltip:SetUnit and the default FrameXML anchor.
The engine supplies trade title, level, faction, PvP flag, and a named child
health StatusBar. Non-unit tooltip setters clear the unit identity so item and
spell tooltips cannot retain an NPC health bar. TBC Faction.dbc's English name
is field 19; Wrath uses field 23. Always consult the active DBC layout.

Shader-only builds must refresh `build/bin/assets/shaders`, where the running
executable loads SPIR-V. Copying assets only on executable POST_BUILD leaves
shader-only edits stale. The shader build target copies changed outputs on each
build. For validation, compare source and runtime shader hashes.

Raid targets use `Interface/TargetingFrame/UI-RaidTargetingIcons.blp`, a 4-column
atlas with 64-pixel cells. Build 8606 uses a one-yard camera-facing quad above
the name attachment when the unit has no visible plate. A visible legacy plate
uses an icon anchored to its left edge. Own markers use the player's renderer
instance and remain visible when `unitNameOwn` is disabled. The native quad
vertices are at executable VA 0xbbf124; atlas UVs start at 0xbbf154, and drawing
starts at 0x6d46b0. Nameplate icon setup is at 0x7bdd52.

Group rosters exclude the local character. Leader-name notifications must resolve
the active character separately, and roster leader changes must emit
`PARTY_LEADER_CHANGED`: stock party crowns do not refresh on roster events alone.
Joining or reconnecting to a group requests the authoritative raid target list
with MSG_RAID_TARGET_UPDATE payload 0xff; the roster itself contains no marks.

## World text size and visibility

Names over units (build 8606) are world text: their size follows perspective
(projected 0.2 yd line, larger only over name attachments above 4 yd), with no
distance fade and no distance cut of their own; a human's name is a few
pixels at 120 yd and gone at 190 yd. A corpse keeps its name, grey, at the height it had
standing, so corpses at the camera's feet print large grey names across the
upper screen in both clients (Sun's Reach Harbor). Which units are named:
`ui::tbcUnitNameCVar`. 2.4.3 has eleven name CVars and none of Wrath's totem,
guardian or critter ones: a player's totems and guardians follow
UnitName*CreationName, critters and every NPC's summons UnitNameNPC, whose
default is 0. Evidence: `_experiments/20261119T093137Z.far_unit_names/` in the
workspace.

## Names, markers and speech bubbles

World names use per-pixel scene depth. A whole-label anchor test can erase a
visible name when a beam covers only its anchor. Unit picking tests the current
skinned body after the broad sphere test, so a nearby player's sphere does not
steal a vendor hover. Crafting spell-focus objects, including anvils, are not
click targets. Repair takes precedence over vendor when both flags are set.

Unavailable quest status 1 uses the grey world exclamation model and no minimap
dot. Local speech creates its bubble before the duplicated server echo is
suppressed; bubbles use the client tooltip backdrop and tail assets.

## Quest marker rendering and hover

World quest markers use the client M2 materials, including each batch's authored opacity. `TalkToMeGrey.m2` has an opaque gradient base and a 40% alpha-additive highlight. Marker instances skip collision without being classified as spell effects; that classification overrides material blending.

Cursor selection receives quest status separately from the overhead symbol
(`questGiverCursor` in `include/game/quest_giver_status.hpp`, units and quest
giver objects alike). Build 8606: NONE and UNAVAILABLE (grey !) keep the
giver's ordinary cursor (Felix Whindlebolt the plain gauntlet); available,
taken-but-unfinished (grey ?), daily and out-levelled quests show `Quest`;
ready to hand in `QuestTurnIn`, a repeatable ready again (REWARD_REP)
`QuestRepeatable`. Out-levelled is TBC `DIALOG_STATUS_CHAT` (wire 2: every
offered quest more than `Quests.LowLevelHideDiff` levels below): no mark, yet
the Quest cursor - Haughty Modiste, Yeh'kinya and Wanted Poster 142122 to a
level 70 character. Gotcha: `QuestGiverStatus::CHAT` (11) is this client's own
value for it; reading it as NONE gave the vendor/gossip/gear cursor and let
gossip-derived status overwrite it. Evidence:
`_experiments/20261118T181000Z.pair16_quest_cursor/README.md`.

Status refresh: build 8606 sends `CMSG_QUESTGIVER_STATUS_QUERY` for a giver
only as it comes into view, and `CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY` (every
giver in view) whenever its quest log changes: any `PLAYER_QUEST_LOG_*` slot
field (accept, hand-in, removal, a kill counter, `.quest add/complete/remove`)
or the carried count of an objective item (0->9, 9->10, 10->11, 11->9 Cactus
Apples each sent one, Linen Cloth none). Entering the world with quests sends
one; with an empty log none. WoWee does the same (`queryAllQuestGiverStatuses`
in `quest_handler.cpp`). Gotcha: asking only the giver a quest came from left
Gornek with the ! of Cutting Teeth after Your Place In The World (Kaltunk,
complete on accept) instead of the ? of the turn-in. The server itself sends
the multiple status only after a reward and on level-up. Native wire captured
with a logging proxy (header decrypt from the realm's session key):
`_experiments/20261119T102200Z.questmarker_status_refresh/README.md`.

Gossip and greeting lists mark a quest more than 5 levels below the player as
trivial (grey icon, "(low level)"; `questIsTrivial` in
`include/game/level_difficulty.hpp`): measured at levels 17/18, 43-46, 55/56
and 63/64, below 17 unmeasured. Gotcha: this is not `GetQuestGreenRange`,
which build 8606 answers as 4 below level 10, one more every ten levels and 8
from 40 (quest log colours).
