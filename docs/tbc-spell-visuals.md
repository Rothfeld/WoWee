# TBC spell visual kits

## State and channel kit effects

Remote NPCs and players consume `UNIT_FIELD_BYTES_1` stand states. Persistent
aura visuals use `SpellVisual.StateKit` and its authored attachment slots;
their lifetime follows aura fields and owner existence, not cast duration.
For example, Draenei Survivor (16483) sleeps (state 3) under spell 35046,
visual 8270, kit 6608, `Spells/RedGhost_state.m2`.
State kits and active channel kits also change the unit's own model through
`CharProc`: type 1 multiplies the shaded model by `CharParamZero` (an `0xRRGGBB`
integer stored as a float), type 11 freezes the unit's animation clock and
current pose in place while any active kit carries it (Stoned 10255, Freeze
Anim 16245, Ice Block 27619/45438, Petrification 17624; attached spell effects
and particle emitters keep running, and removing the aura resumes animation
immediately), type 13 starts a timed kit light, and type 14 sets its opacity to
`CharParamZero`. An active `ChannelKit` (e.g. Uldaman Boss Object Visual 11206
at Altar of Archaedas 133234, visual 2166, kit 2044: colour `0xEA00F0`) takes
precedence over background aura `StateKit`s while channeling and restores them
when `MSG_CHANNEL_UPDATE 0`, `UNIT_CHANNEL_SPELL` clear, expiry, or caster death
ends the channel. For auras, the latest applied aura's kit wins for colour and
opacity; removing it restores the previous one. A ghost is
Ghost (8326), visual 886, kit 989: colour `0x8CB9FD`, opacity 0.5. Vertex Color
Black (39662) draws a black silhouette, Transparency (75%) (37802) opacity 0.25.
The colour changes in one frame and stays for the aura's lifetime;
`CharParamOne`-`Three` do not modulate it (original 2.4.3: Brood Affliction
Blue/Red, Ignite Flesh, Enrage, also during a Chromaggus fight). Opacity moves
to the new value over 1 s as the cube of elapsed time, both ways, whatever the
kit's parameters (Transparency 25%/75%, Steal Magic, Banish). Evidence for
ritual channel animation, weapon sheath, and `ChannelKit` `CharProc`:
`_experiments/20261120T094200Z.ritual_channel_anim/` in the workspace.

## Missile miss and resist effects

Missed/resisted/immune spell missiles (`SMSG_SPELL_GO` `missTargets` with
`MISS`, `RESIST`, `EVADE`, `IMMUNE`, `IMMUNE2`, or `DEFLECT`) fly to the victim
and play `SpellVisualEffectName` 3207 (`HARDCODED Resist Spell`,
`spells\resist_immune_effect.m2`) oriented along the incoming trajectory on
arrival, together with the victim's reaction animation (`Dodge`/`Parry`/`ShieldBlock`).
`SPELL_MISS_REFLECT` bounces the missile back to the caster using the packet's
`reflectResult` byte. Non-missile misses play the victim reaction immediately
without the resist dome. `M2Renderer` samples `M2TextureTransform::scale` around
`(0.5, 0.5)` so UV-scaled shockwaves expand at their authored size. Evidence:
`_experiments/20261120T092500Z.spell_miss_resist_fx/` in the workspace.

## Projected quad winding

Projected-texture M2 quads (`M2Batch::flags & 0x4`, `projected_texture::orderQuadCorners`)
preserve the authored winding of their first triangle by rotating it cyclically
around its outer corner before draping the grid. Ordering the shared diagonal
arbitrarily flipped single-sided quads such as `Spells\ResistanceAura_Base.m2`
(Shadow/Frost/Fire Resistance, Sanctity, and Crusader Auras) and `g_blanket.m2`
to back-facing so Vulkan backface culling dropped them. Evidence:
`_experiments/20261120T112000Z.paladin_aura_visuals/` in the workspace.

## Form changes

Shapeshift and transform auras (`SPELL_AURA_MOD_SHAPESHIFT` 36, `SPELL_AURA_TRANSFORM` 56)
play their `SpellVisual.ImpactKit` when applied without a preceding `SMSG_SPELL_GO`
(e.g. server `AddAura` / `.aura 8041`) and replay it when the aura ends as the unit leaves form
alive or on death (Ghost Wolf 2645 `Purge_Impact_Chest.m2`, Bear/Cat Form 5487/768 and
Druid of the Fang `Serpent Form` 8041 `DruidMorph_Impact_Base.m2`, Polymorph 118
`Polymorph_Impact_Base.m2`; `.demorph` / `.npc setmodel` without an aura plays nothing).
`EntitySpawner::removeCreatureForNewDisplay` preserves `unitTransformAuraVisuals_`, skips spawn
fade-in (`creatureSpawnFadeDuration`), and holds the old instance (`setInstanceReplaced`) until
`spawnOnlineCreature` transfers active spell, aura, and channel visuals (`transferUnitVisuals`),
matching `EntitySpawner::syncPlayerMorphs`.

## Morphed players

A player whose `UNIT_FIELD_DISPLAYID` differs from `UNIT_FIELD_NATIVEDISPLAYID`
(TBC index 153) is drawn as that creature display, local player included,
and its portrait follows: Little Red Riding Hood 30753 (transform to creature
17602, display 17629, a gnome girl in a red hood) in the original. The
character instance stays (position, facing, animation, attachment points)
but is not drawn; a creature instance with the display's appearance
(CreatureDisplayInfoExtra clothing and helmet) copies its transform,
animation and first-person visibility each frame. Gotcha: the field is new
in `update_fields.json`; an installed data tree without it draws no morph.
Mouse hover, click and the hover highlight test the creature model, not the
hidden character: hovering Red Riding Hood's body shows the tooltip, the air
where the character's head would be does not. Measured side by side with the
original: a morphed player draws no weapons, also with weapons drawn (Z); a
morphed rider sits on the mount as the creature. Not established: where the
original puts a morphed player's name.

## Projected ground textures

`build/bin/test_projected_texture` checks the draping. An M2 skin batch with
flag 0x4 is a projected texture: in the TBC data every such batch is a single
quad (533 of them, mostly under `Spells/`), such as LavaGround in
Flamestrike_Impact_Base and CrackedGround in ThunderClap_Cast_Base (War
Stomp). The original client lays these onto the ground. WoWee rebuilds each
one per frame as a grid with about 1 yard spacing, set on the terrain or the
WMO floor nearest the quad's height. The grid keeps the quad's texture
coordinates (a vertical projection) and draws through the normal M2
material, blend and animation path. Doodad (M2) surfaces do not receive it,
and vertical faces such as step risers stay bare. In UBRS the original also
paints step sides.

## Kalecgos's Spectral Realm

The realm (spell 46019, map 580 at 1704.31, 927.98, -74.56) is WMO group
`sunwell_046.wmo` (indoor 0x2000, no portals, WMOAreaTable "Inner Veil")
128 yards under the plateau terrain. Terrain is drawn one-sided, so from
below it is not drawn, as in native. Sathrovarr's template 1959 (faction
960) is friendly to players by its template; aura 44852 makes the server send
SMSG_SET_FORCED_REACTIONS 960 -> 1 (hostile), 14 -> 4 (friendly), which
override template and standing (CMaNGOS Unit::GetReactionTo). Gotcha: a level
40 test character dies to Sathrovarr within seconds once the reaction is
forced; entering map 580 needs `.gm on` (level 70 + raid otherwise).
The group a point is in is the one whose surface lies nearest below it,
among the group boxes the vertical through the point crosses; the point is
indoors when that group is indoor (0x2000) and the point lies inside some
group box of the building. Group boxes overlap: Black Temple's indoor Den of
Mortal Delights box covers the outdoor Supremus ramp, the Lion's Pride Inn
kitchen box its porch and roof. Unreachable groups (MOGP 0x80: Black Temple 39/40/46/48, Stormwind's
cathedral copies, a few in Darnassus, Shadowfang, Blackrock Spire) have no
collision and never contain a point. With the camera in a reachable group's
box one is drawn (with its doodads) only through an in-view portal of the
camera's or the character's group that leads to it (Illidan's summit, group 2
-> 48). IsIndoors() and [indoors] additionally need
the group to lack MOGP 0x8000 (Undercity, the Great Forge: nil in 8606).
Game objects, their GM quest sparkle (LootFX) and WMO liquids follow the
same rooms: from 120-200 yards above Orgrimmar (pair 13 against native) none
of the city's interior groups is drawn, nor its Mighty Blaze braziers,
signs or pools. Orgrimmar's valleys are terrain inside interior group boxes,
so a point over no WMO surface belongs to every interior-only group whose
box holds it (WMORenderer::interiorRoomsOf). Gotcha: CMaNGOS turns the
sparkle on for every GENERIC, SPELL_FOCUS and GOOBER object (and ready
chests) while `.gm on`; native draws it too (Mighty Blaze with and without
GM mode), so a city full of sparkles is the GM view, not a quest state.
Native WMO movement collision looked one-sided in Black Temple and
Undercity (walls passed from behind, ceilings fallen through from above);
WoWee's is two-sided.
A camera in an interior group from which no portal path reaches an exterior
group (WMORenderer::findSealedInterior) sees only those groups: terrain,
grass, sky and every model or unit outside their box are not drawn, and the
background is the WMO fog colour. Native shows (59,28,107) there; MFOG 0 is
(56,27,98). Ironforge, Undercity, the Deadmines and Blackrock Depths reach an
exterior group and are unaffected (checked at their teleport points). Units in
the realm are lit by the floor MOCV under them (interiorObjectLight): the
player there gets (0.31,0.31,0.70), and native's player is the same dark
blue. Native creatures facing the camera (Sathrovarr, chest (59,43,28) on
a grey texture) show a warm lit side that WoWee, replacing the light by the
MOCV, does not draw (open). `WOWEE_INTERIOR_LIGHT_TRACE=1` logs each unit's
interior light. Spectral Blast 46648's SpellVisual 10441 plays ImpactAreaKit 9254
(Shadow_Fissure_Base, pink beams and shards) at the SMSG_SPELL_GO destination
besides PersistentAreaKit 9566 on its DynamicObject; TBC column 23 is
ImpactAreaKit.

## One-shot world effects

Duel arbiters play Spawn (animation 145) once, then Stand (animation 0).
M2 sequence order does not identify the idle sequence: DuelingFlag.m2 stores
Spawn first. Level-up effects start Stand at time zero and hold its final pose
until effect cleanup; they do not loop during the particle drain interval.
Both skeletal and particle-only instance clocks honor animation speed and
hold-at-end playback.

Duel hostility follows public PLAYER_DUEL_TEAM and PLAYER_DUEL_ARBITER updates.
Opposing nonzero teams with the same flag are hostile even when factions match.
Zero teams retain normal faction reactions during invitation/countdown and after
completion. Player field updates refresh cached hostility and UNIT_FACTION UI.

Duel countdown uses the localized DUEL_COUNTDOWN chat string once per remaining
second. Right-clicking a hostile player starts auto-attack; active duel opponents
use the red selection circle regardless of PvP flags. Player creation refreshes
hostility for both duel participants, including reconnects where the opponent
arrives before the local player. UnitCanAttack uses the live reaction rather
than cached presentation state. Friendly target cycling excludes opponents.

Each unit's hostility (`Unit::isHostile`: plate colour, name colour,
UnitIsEnemy) is cached from the faction maps when it appears. World packets
are applied as they arrive, so at login the units around the player - a party
member beside them included - exist before the world loader builds the maps,
and against no map every template counts as hostile. Building the maps
(`GameHandler::registerFactionMapBuilder`) uses the player's live faction
template (35 while a game master) and re-judges every existing unit.
`test_input_integration '[faction]'` checks it. Gotcha: when the live template
equals the race's (a non-GM player), nothing else re-judges those units; a
party member's plate drew red and UnitReaction answered 2. Native shows a
grouped player's plate blue.

## Spell visual kit selection

`SMSG_PLAY_SPELL_VISUAL` carries a `SpellVisualKit.dbc` ID, not a
`SpellVisual.dbc` ID. Kit 406 contains animation 61 and the food-heal effect;
it schedules one eating gesture. A seated gesture preserves the lower-body
pose and waits for sit-down to finish. Food auras do not loop the gesture.
Learning spells emits `UPDATE_SHAPESHIFT_FORMS` so the stance bar refreshes.

Caster animations come from the spell's kits, for the player, other players
and creatures alike: `Spell.SpellVisualID` -> `SpellVisual` Precast/Cast/
ChannelKit -> `SpellVisualKit` column 2 (`AnimationData` id, -1 none). The
precast animation is held while a cast bar fills (`SMSG_SPELL_START` with a
cast time), the cast animation plays once at `SMSG_SPELL_GO` (instant, timed
and triggered casts), the channel animation is held for `MSG_CHANNEL_START`.
Scarlet Wizard Arcane Explosion 8439: no hold, SpellCastOmni (54). Frostbolt
9672: ReadySpellDirected (51), then SpellCastDirected (53). Scarlet Chaplain
Renew 8362 and Power Word: Shield 6066 use ReadySpellOmni/SpellCastOmni (52/54)
even on an ally; the target does not choose the animation. Evocation 12051 holds
ChannelCastOmni (125). `SpellVisualKit` column 1 is not an animation: it holds
0-7 and groups kits by stage. A remote caster's hold is its idle while casting,
so a movement update that stops the unit resumes the cast pose.
A remote unit holds its aura's `StateKit` animation as its idle while the aura
lasts (latest applied aura with one): Rend Blackhand's Whirlwind (13736, kit
370) and Brood Power: Bronze (22291, kit 5769, applied with `.aura`, no cast)
spin with Whirlwind (126) in the original. A held animation other than Stand
also replaces walk/run/jump, for remote units and the local player alike
(`CharacterAnimator::setAuraHoldAnimation`): native spins a running or jumping
player and a following creature under Whirlwind 13736, holds SpellCastOmni (54)
while moving under Consuming Shadows 17715 and ReadyRifle (48) under Hold
Rifle 16723. About 110 spells (Shadowguard 18137) have a Stand state kit; those
units keep walking and running. Casts, swings, hit reactions, stuns and sitting
still play over the hold. Evidence:
`_experiments/20261117T2335Z.aura_state_locomotion/` in the workspace root.
An impact kit's animation plays on the unit it lands on, local player
included: Knockdown (5164/16790) and Backhand (6253) impact kit 348 throw the
target down with Knockdown (121). The local player's kit animation plays once
over its combat state and the stun the spell applies (`CombatFSM::triggerKitAnimation`).

Kit effects on a unit (precast, cast, impact, aura and channel kits) are as
large as their attachment: the unit's model scale (OBJECT_FIELD_SCALE_X x
CreatureDisplayInfo x CreatureModelData scale) times the attachment bone's
authored scale. BaseEffect is attachment 19 (Base), whose bone is 0.5 in
GnomeMale, 1 in HumanMale, 1.8 in Infernal and 5.5 in Dragon; Dragon's Chest
(34) bone is 4.5. Vaelastrasz's Corruption glow (23642, kit 6229,
Shadow_Precast_Uber_Base, display 13992 at 1.5) is therefore several yards
across. Measured with Ice Block's cube on a morphed and `.modify scale`d
creature in the original: cube width / that scale is 3.8-4.4 yd for every
model and scale. WorldEffect (Entangling Roots) stays at the unit's position,
unscaled; native draws it equal on a gnome and a human but far larger on a
dragon, a rule not yet established. Evidence:
`_experiments/20261118T075132Z.fxscale_unit_size/` in the workspace root.

## Stage placement and release

Where each SpellVisual stage plays (build 8606, same experiment):

| Stage | Placed at |
|---|---|
| PrecastKit, CastKit, ChannelKit | caster, slots at its attachments |
| ImpactKit | each hit target (missile: when it lands) |
| StateKit | the aura's owner |
| InstantAreaKit (col 22) | `SMSG_SPELL_GO` destination (TARGET_FLAG_DEST_LOCATION), unattached; none without one |
| ImpactAreaKit (col 23) | the destination (missile spell: when the missile gets there) |
| PersistentAreaKit (col 24) | the DynamicObject |

InstantAreaKit examples: Bonechewer Behemoth's Meteor 41276 (flags 0x42,
dest = its victim) drops Meteor_Impact_Base on the player, not the caster;
Smoke Bomb 7964 (0x60) and Summon Burning Exile 4929 (0x40) carry the
caster's own position as destination and play there; Volcanic Geyser 42052
(0x20, source only) plays none. Spell-hand (21/22) and breath (17) slots on
a model lacking that attachment are not drawn (Soul Scream 41545 on
WellofSoulsPain.m2); other slots fall back to the unit position.

An instant spell (cast time 0) shows no PrecastKit, only its CastKit at
`SMSG_SPELL_GO`, in build 8606 as here: Evasion 5277 (precast kit 266
Magic_PreCast_Hand, cast kit 425 Magic_Cast_Hand) cast by a player shows the
cast pose, then the rune and burst on both hands, no hand glow in the frame
before; Arcanist Doan's Arcane Explosion 9433 (precast 266, cast kit 1004
ArcaneExplosion_Base) twice shows no hand glow before the ring. Evidence:
`_experiments/20261119T1420Z.instant_cast_kits/` in the workspace.

A missile spell's ImpactAreaKit waits for the missile to reach the
destination, SPELL_GO + distance / Spell.dbc Speed, also when the spell hit
units (those get their own missiles). Missiles fly the full distance / speed;
there is no cap. Hyjal's Giant Infernals arrive by Infernal 32148 (cast by an
Infernal Relay 18242 at an Infernal Target 21075, visual 7920: Infernal_Ball
missile, speed 20, no ImpactKit, ImpactAreaKit 9322 infernal_impact at
effect scale 2: the green column, shards and burning ground). The server's
TRIGGER_MISSILE then casts 32150 (damage, stun) and 32151 (summons 17908).
Native 2.4.3 (pair 13, relay 116 yd away, `.cast back 32148`): the ball falls
for about 6 s and the column rises where it lands, nothing at SPELL_GO. WoWee
played the kit at SPELL_GO (the spell hit two units) and cut the ball's
flight at 4 s, so on a 187 yd Hyjal relay the column was gone 9 s before the
infernal arrived. Same rule: Infernal Rain 32785/33814, Hellfire's Infernal
33240/35431 (kit 9320, scale 5), engineering grenades (Iron Grenade 4068,
Bomb_ExplosionA). Open: native's area impact starts about 0.4 s after the
missile lands (infernal and Iron Grenade alike), WoWee's at the landing.
Evidence: `_experiments/20261118T221323.261150Z.infernal_landing/`.

A missile leaves the caster at the release event of its cast animation and
lands at SPELL_GO + distance / speed; when that landing has already passed at
the release, it is drawn at the hand and crosses to the target in the next
frame. It lands the frame after it was drawn at the target: its mesh goes, its
emitters stop, and its trail (ribbon edges, a first one laid at the hand and a
last one at the target) and its particles live out their lifetimes where they
are (`M2Renderer::retireMissileInstance`). The missile model's sequence plays
once over the flight, posed at the flown fraction of its length. Build 8606,
Ras Frostwhisper (display 7919, release 0.37 s) casting Frostbolt Volley 8398
(speed 28, Frostbolt.m2, ribbon edge lifetime 0.5 s) at one target, side view
at 30 Hz: at 15.7 yd the bolt leaves at the release and reaches the target
0.70 s after SPELL_GO (WoWee 0.57 s); at 7.8 yd it crosses in about 0.1 s,
at 6.8 yd it shows near the target with its straight trail back to the hand
in one frame; the trail stays 0.3-0.4 s after the bolt is gone. WoWee dropped
any missile whose landing came before its release, so the volley at melee
range showed nothing but impacts. Ras casting Darkmaster Gandling's Arcane
Missiles 15791 (speed 20, Arcane_Missile_Lvl3.m2: three missiles that part
to a third of its 1 s Stand and meet at its end): native's three trails part
and meet at the target's chest at 7.3 yd (0.36 s) and 16 yd (0.81 s). Played
by the clock, WoWee's landed 2.5 yd apart at 7.3 yd and barely parted at
melee range. Evidence: `_experiments/20261119T1315Z.ras_frostbolt_volley/`
(sd4n/sd8n/sd15n.jpg Frostbolt, fa4n.jpg and top20n.jpg Arcane Missiles;
native left/`n`, WoWee `w`). Open: native's 15.7 yd landing is 0.13 s later
than WoWee's, not separated from capture latency; the Frostbolt impact at
6.8 yd showed about 0.24 s after the bolt in native.

## Effect attachment slots

Breath (17) and Special (23-25) slot effects take their attachment bone's
full orientation every frame, so a breath follows the head through the cast
animation; other slots turn with the unit's yaw only. Dragons breathe from
SpecialEffect0 at 23 (the mouth): Onyxia's Flame Breath 18435 (cast kit 4450,
dragonflamebreath.m2, SpellCastDirected 53) natively dips with the lowered
head, runs level, then curls upward as the head lifts at the end; it is not
aimed at the target, and from melee range it passes over the victim. With
yaw only it was a level stream throughout. Ebonroc's drake (display 6377)
casting Shadow Flame 22539 (kit 5851) breathes steeply down to the ground in
both clients. Measured on a script-less creature morphed to the display with
`.modify morph` and forced with `.cast target`, so no other cast animation
interrupts 53. Evidence: `_experiments/20261118T1700Z.onyxia_breath/` in the
workspace. Open: native draws the fire as about a dozen separate puffs, WoWee
as a dense continuous stream; Onyxia's Wing Buffet 18500 started right
after the breath replaced WoWee's breath animation with its precast 54 (wing
spread, head down, the fire pointing at the ground); native showed no wing
spread in that one capture (`.cast target` while her AI ran).

## Kit lifetime and scale

When a kit effect ends - its one play or the stage length (cast time,
channel, aura, DynamicObject), a Decay, or an interrupted precast - its mesh
and ribbons go at once, its emitters stop, and the particles already out live
out their lifespans (`M2Renderer::retireInstance`). Build 8606, Evocation
12051 interrupted by moving after 3.6 s: CycloneWater_State's cone and the
Lightning_PreCast_Low_Hand ribbons are gone the next frame, the smoke at the
feet (emitter 4, 3 s life) stays and fades over about 0.8 s. Azurous's Frost
Breath 16099 (cast kit 2610, FrostBreath.m2: Stand 2.33 s, mist rate 70,
3 s life) thins out over about 1.9 s after its peak; WoWee cut it from full to
nothing in one frame at 2.33 s and now thins it over about 2.3 s (same breath,
paired capture). Aura removal without Decay is the same: `.unaura` of
Blazerunner's Aura 13913 (CycloneWater_State) leaves the smoke for about
0.8 s. Of the TBC kit
models, 316 cast-kit, 136 impact-kit and 188 channel-kit uses are still
emitting at the end of their Stand. Not compared: the drain of a unit's
effects when the unit leaves.
Evidence: `_experiments/20261118T211000Z.azurous/` in the workspace.

An interrupted or failed cast (`SMSG_SPELL_FAILURE`, any caster) ends that
caster's precast kit this way, only that caster's; `MSG_CHANNEL_UPDATE` 0 ends
its channel kit and, at once, its channel beam, though `UNIT_CHANNEL_SPELL`
stays set until the next object update (0.27-0.35 s later with CMaNGOS).
Death is different: when the caster dies its own precast, cast and channel
kit effects and cast kit beams vanish whole, particles included, those still
draining from the interrupt that came just before too
(`SpellVisualSystem::removeCasterStages`); impact and aura kits on it are not
touched. Build 8606, Scholomance Dark Summoner (11582, tempspawned) killed
with `.die` in its 10 s Summon Frail Skeleton 16531 (precast kit 137:
Summon_PreCast_Hand glows, SummonPet_Impact_Base circle): hand glows gone the
next frame, circle sparks gone within 0.3 s as it falls; WoWee played the
precast out. Stunned (`.aura 853`): the same at the stun. Killed 0.4 s into
the CastKit (SummonPet_Cast_Impact_Base, 0.3 s sparks, about 1.1 s alive)
while channelling Evocation 12051: cone, smoke and sparks gone between two
15 Hz frames when the death update arrives. Sunshatter 45215's beam at the
player goes 0.06-0.13 s after `MSG_CHANNEL_UPDATE` 0. Evidence:
`_experiments/20261119T1300Z.channel_end/` (die5_kill.jpg, stun5_sheet.jpg,
evdie9_fine.jpg, bmdie10_sheet.jpg, bmstun10_sheet.jpg). Gotcha: `.cast back`
from a creature at a player in GM mode fails (Invalid target) for hostile
spells, `.cast self` makes the selected unit cast, and `.cast 2139` at the
creature fails the same way; stun with `.aura 853` instead.

Every spell effect model is drawn at its `SpellVisualEffectName.Scale` (TBC
field 4), on top of the unit/attachment scale. One file has rows at several
sizes: `Shock_Missile` 1, 4 and 8 - Void Reaver's Arcane Orb (34172, visual
8159, effect 3431) is the 8 and natively a ball several yards across even
when a human casts it (`.cast 34172`); `icebarrier_state` 0.5/1/2/4.
Evidence: `_experiments/20261118T121312Z.glaive_glow/castorb-*` in the
workspace root. Gotcha: needs the `Scale` field in the installed
`dbc_layouts.json`; without it every effect is drawn at 1 (one warning).

A DynamicObject's PersistentAreaKit plays its models at the area's centre for
the object's life, and a kit with CharProc 9 also drops impacts across the
area: CharParamZero picks the model (0 Blizzard_Impact_Base, 1
RainOfFire_Impact_Base, 2 CallLightning_Impact, 3 FlamestrikeSmall_Impact_Base,
4 DeathAndDecay_Area_Base, 5 ArcaneShot_Area, 6 StarShards_Impact_Base, 7
Fel_RainOfFire_Impact_Base, 8 HellfireRaid_Dust_Impact_Base), CharParamOne is
impacts a second, each one play of the model at a random point within the
radius of the spell's PERSISTENT_AREA_AURA effect. Gruul's Cave In (36240,
kit 9373: Smash_Impact_Chest glow at the centre, rocks of index 8 at 5 a
second) and Rain of Fire (5740, about five fireballs a second) measured
against the original: `_experiments/20261117T235000Z.pair8_unit_cursor_cavein/`.
Gotcha: CharParamOne0-3 are new `SpellVisualKit` layout fields; an installed
data tree's `dbc_layouts.json` does not refresh, and without them no impacts
are drawn (one warning). Not implemented: CharProc 9 on other kit stages
(Rain of Fire 42223's InstantAreaKit 9160), impacts on uneven ground (all land
at the area's height), the original's impact positions and orientations
(uniform in the disc, unrotated, evenly spaced in time here).

## Persistent area effects

A `DynamicObject` (`DYNAMICOBJECT_SPELLID`, `DYNAMICOBJECT_RADIUS`,
`DYNAMICOBJECT_POS_X/Y/Z`, ignoring `DYNAMIC_OBJECT_FARSIGHT_FOCUS` type 2 in
`DYNAMICOBJECT_BYTES`) plays its spell's `SpellVisual.PersistentAreaKit` models
at `SpellVisualEffectName.Scale` (`Flamestrike_Impact_Base.m2`,
`FlameCircleEffect.m2`, `LightningStorm_Cloud_State.m2`) through the state
sequence lifecycle (`Stand` 0 -> `Hold` 158 -> `Decay` 159 on object removal).
When the kit carries `CharProc` 9 (`Blizzard_Impact_Base.m2`,
`RainOfFire_Impact_Base.m2`, `CallLightning_Impact.m2`), impacts drop at the
kit's rate across `DYNAMICOBJECT_RADIUS` and resolve the nearest terrain or WMO
floor height at each impact's own `(x, y)` (`projected_texture::nearestSurfaceZ`),
following uphill ledges, ramps and cliff drop-offs. Discrete M2 `Squirt`
emitters (`flags & 0x8000`, `interpolationType == 0`) fire keyframe burst counts
when the sequence clock crosses each positive key while `EnabledIn` is on
(`Blizzard_Impact_Base.m2` emitters 3 and 4: 35 glow + 35 snowflake sprites at
800 ms; `Consecration_Impact_Base.m2` emitter 0: 200 sparks at 67 ms). Per-batch
`M2Color` RGB tracks animate per instance (`Flamestrike_Impact_Base.m2` outer
flame sheets turning deep red by 1133 ms), and M2 plane emitters measure azimuth
from `+Y` (`planeParticleDirection`) so `LightningStorm_Cloud_State.m2` emitter
0 (`verticalRange = pi, horizontalRange = 0` on `bone[3]`) spins a flat
horizontal storm cloud at `z = 9.21` yards. Verified at 30 Hz on pair 8 across
flat ground and a 26-degree slope for both caster and observer; evidence:
`_experiments/20261119T1700Z.areafx_pair8/`.
