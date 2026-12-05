# TBC unit animation and rendering

## Footprint decals

Footprint decals (`FootprintRenderer`, `footprint.vert.glsl`, `footprint.frag.glsl`)
render on `TerrainType.dbc` surfaces with bit 0 set (`Snow`, `Sand`) using the
shipped `FootprintTextures.dbc` BLP RGB (pure black, neutral darkening rather
than a fixed brown tint) at `0.5x` BLP alpha (`kFootprintPeakOpacity`), held
for 3 s and faded linearly to 0 at 6 s (`footprintOpacity`), attenuated by
distance fog. Evidence: `_experiments/20261120T125526Z.snow_footprints_parity/`
in the workspace.

## Creature support and idle variations

Creature, player and attached-item batches cull back faces unless their M2
material has the two-sided flag 0x04, as world M2s do; an instance whose
transform reflects keeps both sides. Two-sided materials are lit alike on
both sides under TBC light (no normal flip for back faces). Drake.m2 (Azurous,
display 6373; all three materials flags 0) builds each wing from two
one-sided sheets: drawn two-sided, the far sheet's back showed through and,
lit as a back face, painted the membranes dark brown where build 8606 shows
them pink-beige from either side. Chimera.m2's wing materials (2-3) carry
0x04: a Chillwind Chimaera's wings from below were dark grey in WoWee and
are pale in the original. Drake.m2 has two Stand sequences (2 and 5, equal
frequency); 5 is a wing beat, so a drake's wing pose differing between the
clients from moment to moment is the variation draw, not skinning. Paired
captures with the original character morphed to 6373 and 10810:
`_experiments/20261118T211000Z.azurous/` in the workspace.

Units (creatures, players, what they carry) take the TBC light, ambient plus
sun by N.L, times 1 + 2 x AreaTable field 34 (AmbientMultiplier) of the
player's area, before saturating; an area with 0 there uses its parent zone's
(Agama'gor, 0, is lit as The Barrens, 0.3). Native unit pixels divided by the
same texels (WoWee unlit render) against WoWee's own light, ambient and sun
side alike: GM Island (0) 0.85, Stone Cairn Lake in Elwynn (0) 1.0, The
Barrens (0.3) 1.65, Thousand Needles (0.5) 2.0 at 09:00 and at 21:45, Hellfire
Peninsula (0.6) 2.2; terrain in the same frames matches without the gain.
LightParams HighlightSky looked like the switch at first (1 in Thousand
Needles, 0 on GM Island) and is not: Elwynn has 1 and Hellfire 0. The
2.4.3 model vertex shaders (`Shaders\Vertex\model2.bls`) light with nine
spherical-harmonic constants, so the gain sits in what the client feeds
them. Whether it follows the player's or the unit's area, and whether
subzones with their own value (Tarren Mill 0.6 under Old Hillsbrad 0.3)
use it, is not observed. Evidence: `_experiments/20261119T0840Z.creature_light`
in the workspace.
A unit under the pointer, and the targeted unit, take one more unit of that
gain, still before saturating (`hoverHighlight` in character.frag.glsl): the
lit pixel goes up by (g + 1) / g and never past its texel. Native per pixel
against WoWee's unlit texel, Fel Steed 1951 and Silver Riding Talbuk 21075:
2.0x in Elwynn (g 1), 1.63-1.68x in the Barrens (g 1.6), 1.45-1.50x in
Hellfire (g 2.2), where most of a unit is already saturated and the whole
model brightens only 1.14x. Doubling the shaded colour after saturation
(this renderer before) gave 2.06x there. Game objects take no area gain;
the one under the pointer gets its M2 light doubled before saturating (2x in
Elwynn and Hellfire: chest, Peacebloom, mailbox, wanted poster, campfire).
Every object type lights up except a GENERIC object without its highlight
field (data1), also one the mouse otherwise passes through (the campfire is a
SPELL_FOCUS: no cursor, no name; `ScenePick::highlightObjectGuid`). Evidence: `_experiments/20261119T1255Z.hover_highlight` in the
workspace.

## Locomotion stops and camera fades

Local locomotion stops (on foot, mounted, and swimming) transition immediately
to `Stand` / `SwimIdle` on the input release frame with no grace hold, matching
Native TBC 2.4.3. Swim, swim-backward, swim-left/right, and swim-idle poses
cross-fade using the destination M2 sequence's authored blend time, including
transitions to ground locomotion. `WOWEE_SWIM_ANIMATION_TRACE=1` logs animation
IDs and applied blend durations for live stop/start verification.
Local swim strafing keeps the model aligned with gameplay facing. The authored
swim-left/right poses provide the lateral lean; land-stride travel yaw and
spine counter-rotation must not be applied on top of those poses. Verify both
Q and E underwater, where the whole body is visible.

Player camera fade uses actual camera-to-pivot distance, becoming transparent
between 1.2 and 0.2 yards (build 8606 zoom steps: opaque at 1.31, gone by 0.2). Collision can shorten that distance while requested
zoom stays far away. Camera opacity multiplies ghost/stealth/spawn opacity and
propagates to weapons and their effects. Renderer visibility recovery respects
the camera controller's fully transparent state.

Camera fades render a depth-only pass for solid character batches before color
blending. Blending while writing depth in one pass leaves previously drawn
backfaces visible through the front. The color pass tests equal depth; transparent
cards retain their authored blending and depth behavior.

Every whole-model fade (camera, stealth/invisibility/ghost kit, display alpha,
spawn and despawn fades) uses that path, per instance, in the back-to-front
blended stream: prepass, then colour. Running the prepass with the solid
geometry cut opaque units behind a stealthed one out of the picture (the sand
showed where 2.4.3 shows the other rogue through the faded body). A faded
model's blended material layers test LESS_OR_EQUAL without layer depth bias and
composite over its faded base, so items with stacked layers stay denser than
the body: under Stealth (opacity 0.3) 2.4.3 draws the body at about 0.33 and the
sheathed Warglaive of Azzinoth at about 0.56 (opaque base plus its alpha layer).
The fade comes only from the aura's SpellVisualKit CharProc 14 (Stealth, Prowl,
Vanish, Shadowmeld: kit 312, 0.3; potion Invisibility 11392 and the mage's
Fading 66: kit 3450, 0.5; mage Invisibility 32612: kit 6859, 0.35) times the
CreatureDisplayInfo alpha. UNIT_VIS_FLAG_CREEP does not fade a unit: a creature
under Stealth 31621 (CREEP, no kit) stays opaque in 2.4.3. Evidence:
`_experiments/20261118T201300Z.stealth_alpha/` in the workspace.

## Invisibility

Mage Invisibility (66, then 32612 after 5 s) makes the server drop every unit
and game object the invisible player cannot detect: cmangos
`Unit::IsVisibleForOrDetect` returns false when the viewer has an invisibility
mask and the other unit neither shares it nor detects it. The client gets
out-of-range updates for creatures, enemies included, and creates them again
when the aura ends. 2.4.3 shows the same thing on this server: Goldshire guards
and the NPCs in the inn door disappear for the caster. Group members stay
visible (group visibility in `IsFogOfWarVisibleStealth`). It is not a client
fade, so do not look for it in the kit or renderer code.

Any MOD_INVISIBILITY aura (11392 as well as 32612) sets
`PLAYER_FIELD_BYTE2_INVISIBILITY_GLOW` (0x40 in `PLAYER_FIELD_BYTES2` byte 1,
TBC wire index 1518). Two effects follow: outdoor lighting switches to
`Light.dbc` column 11 (`lightParamsIdDeath`, e.g. Elwynn LightParams 4 with
`DeathClouds.mdx` skybox, dark blue ambient/diffuse/fog, and `glow=0.800`)
independently of `ffxNetherWorld` (indoor WMO lighting is unchanged), and when
both `ffx` and `ffxNetherWorld` (defaults `"1"`) are enabled, the compositor
replaces `ffxGlow` with the Nether World postprocess (`ffxnetherblur.bls` 4-tap
directional blur at 256x192 scale with `c_fSampleOffs=0.008` in UV space and
`ffxnethercombine.bls` `out = mix(S, (0.5*T + (T.r+T.g+T.b)/6) * vColorMul.rgb, vColorMul.a)`
with `T = 0.5*S + blur` and measured `vColorMul = (0.60, 0.60, 0.77, 0.76)`),
easing in over 1.0 s and turning off immediately when the flag clears while
leaving the UI and minimap untouched.
Evidence: `_experiments/20261119T1915Z.invisibility_nether_fx/` in the workspace.

Which observers see the kit fade differs by spell, measured from the native
observer of a grouped player with `.aura` (opacity): 11392 0.59, 41253 0.37,
44036 0.37, 30037 0.37, 66 0.46, 1784 0.31, 132 + 11392 0.54, but 32612 0.98
and 9587 0.95. The two opaque spells are the ones holding
MOD_INVISIBILITY_DETECTION misc 0 in the same spell as their MOD_INVISIBILITY;
44036 (same layout, misc 4) fades. The rule behind this is not established.
WoWee fades all of them. On the caster's own screen 2.4.3 fades the caster
by the kit (32612 looks fainter than 11392).
Evidence: `_experiments/20261119T1525Z.invisibility_others/` in the workspace.

## Unit draw distance

2.4.3 draws every unit the server keeps in range; it has no distance or model
size cut of its own for units. What arrives is decided by the server (cmangos
`Visibility.Distance.*`: 100 yd on continents, 170 in instances, 533 in
battlegrounds; LARGE_AOI/GIGANTIC_AOI creatures 200/400, e.g. Lady Jaina 4968,
Frost Wyrm 17907, Archimonde 17968). Far units fade into the fog, which ends
at the `farclip` CVar (477): at farclip 177 a Sea Giant fades out smoothly over
150-180 yd, no pop. Native's `DistCull` (500) and `SmallCull` (0.04) CVars do
not touch units: at DistCull 60 and SmallCull 1 a human 190 yd away is still
drawn. CharacterRenderer culls units at the view distance (the one terrain and
WMOs stop at) and the frustum. Game objects, the emitters of units
(`externalPose`) and spell visuals draw to the view distance as well
(`M2Instance::serverVisibility`), so a unit's glow comes and goes with it.
Gotcha: a unit's name plate is drawn independently of its model; a culled
model leaves a name floating over nothing. Evidence:
`_experiments/20261118T235900Z.unit_distance/` in the workspace.

## Idle loop boundaries

Stand variants blend from their outgoing final pose using the incoming sequence's authored blend time. This also applies when the same variant repeats, either through random selection or its replay count. TBC `DwarfMale.m2` sequence 40 has different first and last spine poses; a direct wrap produces a visible snap.

Every looping animation starts on a variation drawn by M2 frequency and redraws at a sequence end once that sequence's replay count is spent, Stand or not. DoomGuardOutland.m2 has two Walks: 0 (on its feet) and 33 (wings beating, feet off the ground, replay 3-5). Native Illidari Fearbringers (22954) in Black Temple switch between them along their patrol; their create block carries only FORWARD, WALK_MODE and SPLINE_ENABLED (0x08000101), and the spline flag 0x100 is the Runmode CMaNGOS adds to every monster move, so neither flying nor hover state is involved. `WOWEE_TBC_DATA_DIR=... build/bin/test_ready_stance_data`. Evidence: `_experiments/20261118T1350Z.akama_gait` in the workspace (bt1 native, bt2 WoWee).

Walk or Run (rendering::splineGroundGaitWalks) compares the spline speed with the Walk stride at the display's own size: OBJECT_FIELD_SCALE_X enlarges the model but not the stride. Native Akama 21700 (display 20681 x1.3, Walk 2.5) ran at 6.94 yd/s at object scale 1, 2 and 3; Akama 22990 (same display, created at object scale 2) ran at 8.0; El Pollo Grande (display 589 x10) walked at 8.0. For Black Temple Akama 23089 (display 21112 x2.6, run speed 10) the rule gives Walk (stride 6.5, threshold 13); a native 21700 given display 21112 also walked at 10.4. The real Illidan event was not observed natively.

## Missing animations and cross-fades

Set `WOWEE_TBC_DATA_DIR` to the [extracted TBC fixtures](../TESTING.md#extracted-tbc-test-fixtures) before running this check.

```sh
build/bin/test_playable_animation
```

A model asked for an animation it has no sequence for shows the stand-in its
own playable animation lookup names (pre-Wrath M2 header 0x2C: uint16 animation,
uint16 flags per AnimationData id, 203 entries in every 2.4.3 creature and
character model). Flags 3 show the stand-in frozen on its last frame (Dead ->
Death, SitGround -> SitGroundDown, LootHold -> Loot), 1 play it backwards
(Walkbackwards -> Walk, LootUp -> Loot); 0, 1 and 3 are the only values. Ids
past the lookup (StealthRun 223, ...) and models without one follow
AnimationData.dbc's Fallback chain, whose Flags give the same modes: 0x20 frozen,
0x10 backwards on the direct Fallback only. The lookup agrees with the chain
except for Fly (135) and SpellKneelLoop (141) -> Stand, and wound, parry, dodge
and block -> Stand on 25 models with a ready stance but no StandWound (dragons,
drakonids, gnolls, NetherDragon.m2, wyrms): there the chain goes StandWound ->
ReadyUnarmed. Native build 8606 follows the lookup: `.npc playemote 39`
(ParryUnarmed) and `43` (ShieldBlock) left JAB Nether Serpent (21329) in Stand,
`44` (ReadyUnarmed, which it has) raised its ready stance; WoWee had shown the
ready stance for all three. `rendering/animation/playable_animation.hpp`.

Every change of animation cross-fades from the shown pose into the new sequence
over that sequence's authored blend time, into and out of one-shots too. Native
Ice Thistle Yeti (7458, Wendigo.m2: no ready stance, AttackUnarmed 1000 ms,
Stand blend 350 ms) moved on 1.27-1.30 s after each swing and eased back into
Stand; WoWee cut from the swing's last frame to Stand's first after 1.0 s, the
reported snap to the idle pose after every attack (Qiraji Gladiator, Wendigo
yetis, every model whose swing ends away from its idle pose). A stand-in frozen
on its last frame (a corpse coming into view) shows at once.

M2 sequence flags 0x2, 0x4 and 0x8 copy AnimationData BodyFlags 0x200, 0x400
and 0x800 (0x2 on every Death and SleepDown, 0x4 on SleepUp, 0x8 on Sleep, Fly
and Dead); nothing observed depends on them yet. Gotcha: pair avatars are hidden
from each other (`debug viewsync hide`); a creature fighting the WoWee character
then attacks an unseen unit on native. `paired_sync.server_request('show')`
before melee observations.

Evidence and tools: `_experiments/20261118T205000Z.anim_fallback` in the workspace.

## Hit reactions

A melee hit (SMSG_ATTACKERSTATEUPDATE) plays the victim's CombatWound (9), or
CombatCritical (10) on a critical, unless the victim's display's model has
CreatureModelData.Flags 0x2 or the creature's type flags have 0x8
(`rendering/animation/hit_reaction.hpp`). Flag 0x2 is set on 136 of 773 models:
Lich, Skeleton, Ghoul, Ghost, golems, elementals, totems. Character models
(0x4), gnolls and nagas (0x1) have it clear. The rule depends only on the
model: native Ras Frostwhisper (10508, Lich.mdx, flags 0x3) stays still
through every hit, out of combat too. Given HumanMale.mdx with `.npc setmodel`,
he flinches. A Defias Thug given Lich.mdx, Skeleton.mdx or Ghoul.mdx stops
flinching, and keeps flinching as a gnoll. The blood or dust spurt still shows.
A melee crit (HITINFO 0x80) flinches too. A hit with HITINFO_NOACTION (0x10000,
which CMaNGOS sends for on-next-swing spell results) shows its damage and
nothing else: no flinch, no spurt. Spell damage (SMSG_SPELLNONMELEEDAMAGELOG)
plays no wound, crits included. Not established: whether flag 0x2 also
suppresses parry or dodge. No model with flag 0x2 that was tested has the
parry its ready stance asks for.
Gotcha: dbc_layouts.json must name CreatureModelData `Flags` (column 1). An
older deployed copy logs an error at startup, and every model then flinches.
Evidence and tools (fake hits through `.debug send opcode` on a stationary
`.npc add` spawn): `_experiments/20261119T1311Z.wound_rule` in the workspace.

## Turning in place

The standing local character plays `ShuffleLeft` (11) while the player turns it
left and `ShuffleRight` (12) while turning right, with the turn keys or by
mouse-look (right button). Each shuffle cycle (HumanMale.m2: 500 ms, blend
250 ms) that contained a turn is followed by another; a cycle without one
returns to Stand, so the feet keep stepping briefly after the turn stops and a
one-frame mouse turn still steps once. Moving, jumping and swimming take over
at once. A model without the sequence plays its AnimationData fallback, Stand.
Combat ready stances, emotes and sitting keep their animation. Native 2.4.3
shuffles its own character for keyboard and mouse-look turns, including a
ten-pixel mouse turn. `build/bin/test_locomotion_fsm '[turn]'`. Evidence:
`_experiments/20261118T1952.turn_shuffle` in the workspace.

Other players and creatures turning in place shuffle by the same rule
(`rendering::TurnShuffle`), driven by the per-frame change of their drawn
facing, while they stand alive in Stand (not moving, airborne, swimming,
mounted, in a ready stance, emote or stand state). A model without the
sequence keeps standing. NPC conversation turns keep their own single shuffle.

Another player's facing between packets: a standing keyboard turn sends
`MSG_MOVE_START_TURN_LEFT/RIGHT` with the start facing, no heartbeat, then
`MSG_MOVE_STOP_TURN` with the final facing (measured 3.14 rad/s, the movement
block's turn rate). The facing keeps turning at the mover's turn rate while
`TURN_LEFT/RIGHT` is set; a running player's velocity turns with it, so it
follows the arc between heartbeats. Mouse-look sends one `MSG_MOVE_SET_FACING`
per mouse step, about every 100 ms; any other facing change is drawn over the
mover's packet interval (120 ms after a pause), not as a step. A teleport sets
facing at once. Native draws all of these smoothly with the shuffle.
`build/bin/test_input_integration '[remote-turn]'`,
`build/bin/test_entity '[remote-turn]'`. Gotcha: native draws a WoWee
player's movement about 1.05 s after WoWee sends it (turns, running starts,
backpedals alike; cause not found), while WoWee draws a native player's at
once; compare shapes, not timing. Evidence: `_experiments/20261118T2030.remote_turn`.

## NPC conversation facing

Greeting callbacks play voice audio. Opening a gossip panel plays the emotes
of its npc_text option (SMSG_NPC_TEXT_UPDATE: three delay ms / Emotes.dbc id
pairs); a quest greeting (SMSG_QUESTGIVER_QUEST_LIST) plays its one emote. Native
does this on every open, cached text or not: Marshal Dughan exclaims (npc_text
16211, emote 5), Challe and Gryan Stoutmantle talk (emote 1); an all-zero text
(Gilbarta Grandhammer) and a vendor-only NPC (Brother Danil) play nothing. Each
later emote waits for the previous animation to end, then its delay. Gotcha:
native started Mizli Crankwheel's second emote (delay 3) about 0.6 s after her
talk ended; that gap is not modelled. Quest detail and reward emotes are not
played. `build/bin/test_input_integration '[npc-panel-emote]'`. Other body
emotes come from server animation messages. Local conversation turns play the authored directional `ShuffleLeft`
or `ShuffleRight` once, then return to idle; repeated gossip does not restart
the shuffle. Combat, locomotion, and server emotes keep their animation.
While an NPC service or quest panel is open, its stationary living NPC turns
toward the local player. Closing the panel returns it to the server heading.
Only an NPC in stand state 0 (UNIT_FIELD_BYTES_1 byte 0) without
UNIT_FLAG_STUNNED (0x40000) turns. Native 2.4.3 kept the heading of Marshal
Dughan (240) sitting, in chair states, sleeping, dead, kneeling, submerged and
stunned, and turned him while pacified, in combat, confused, fleeing, possessed,
rooted or with an emote state. Vaelastrasz the Corrupt (13020) lies in stand
state 7 when first talked to and does not turn; standing, the same dragon
model turns. The same rule (game::unitTurnsInPlace) gates turning toward
UNIT_FIELD_TARGET: native Dughan targeting the player turned while standing,
not while sitting or stunned. Measurements: `_experiments/20261118T075345Z.npc_interaction_turn`
in the workspace.
A unit attacking the player is not turned toward it otherwise: standing, it
faces UNIT_FIELD_TARGET; with that cleared it keeps the facing of its last
SMSG_MONSTER_MOVE. During Dark Glare the Eye of C'Thun clears its target and
the server turns it pi/35 a second with facing-only splines (boss_cthun.cpp,
Rotate 360 26009/26136); its CthuneEyeAttack beam (Dark Glare 26029 cast kit,
left hand) sweeps round with it natively. WoWee held every attacker toward
the player each frame, so the beam stayed pointed where the sweep began
(`_experiments/20261118T1800Z.cthun_beams/`, sheet_darkglare_before.jpg, sheet_darkglare_after.jpg).
Facing settles over 50 ms, matching native frame captures. The foot shuffle
finishes at its authored duration (500 ms for DwarfMale). Repeated clicks do not
restart either interval.
This facing is local presentation and never changes entity movement or patrol
orientation. Other clients can see a different facing for the same vendor.
`build/bin/test_input_integration '[npc-facing],[merchant]'` checks turning and merchant
interaction lifetime.

## Corpses keep their death pose

A dead unit stays in Death/Dead whatever animation the server asks of it.
CMaNGOS DB scripts go on talking after the speaker died, each text playing its
emote (Vashj'ir Honor Guard 21218 relays: ONESHOT_TALK, ONESHOT_ROAR), and
UNIT_NPC_EMOTESTATE survives death. Native build 8606 kept a killed Honor Guard
lying through `.npc playemote 15`, `1`, `0` and `10`/`64`, and through an
SMSG_SPELL_GO of Whirlwind 37641 (cast kit animation 126) sent from the corpse
with `.debug send opcode`. WoWee stood those corpses up (Leotheras the Blind
whirling on the ground). `GameHandler::playServerEmote` drops server emotes on
a corpse (the state is still stored); `CharacterRenderer::isInstanceDead`
gates cast, kit, field-channel, swing and hit-reaction animations of remote
units. `build/bin/test_game_replay '[death][emote]'`. Evidence:
`_experiments/20261118T1320Z.death_over_emote` in the workspace. Unverified
against native: swing/hit/channel-field packets aimed at a corpse.

A corpse's own model emitters keep going on the held last frame of Death,
their tracks sampled there, except emitters with pre-264 flag 0x8000
(`kParticleStopsOnHeldFrame`, 39 TBC creature emitters, the death bursts).
Native, pair 15, tempspawned and killed with `.die`: a dead Shivarra (Priestess
of Dementia 22957 / of Delight 22962, `Shivan.m2` #0-#7, flags 0x29-0x239,
ParticleColor 312) keeps the green fel fire in its hands (the Black Temple
Den of Mortal Delights report); a Harvest Golem (36) keeps its smoke (#0, 0x2,
rate keyed 10 at Death's end); a Ravenclaw Apparition (2056, `Ghost.m2`) keeps
its flare (#2, 0x9) but not its sparks and shockwave (#0/#1, 0x8009); a Stone
Rumbler (4528, `ElementalEarth.m2`) shows none of its 0x8001 bursts, which are
keyed 100/30/12/100 past Death's end. Evidence:
`_experiments/20261119T0900Z.corpse_fire` in the workspace.

A display change keeps the death pose too. Native Akama (21700) under Shape of the Bear (42377) killed with `.die` loses the aura with its life: the bear becomes Akama, and that model plays the whole of Death, then lies. A corpse given another display later (`.npc setmodel`) shows the new model lying at once. `EntitySpawner::removeCreatureForNewDisplay` keeps a corpse marked dead through the rebuild: Death on the new model while the old one was still falling, else Dead. A morphed player's creature model follows the same rule. Nalorakk (23576) dying in bear form is the reported case. Evidence: `_experiments/20261118T1620Z.corpse_display_change` in the workspace.

## Sheathed weapons

The unit sheath state (`UNIT_FIELD_BYTES_2` byte 0: 0 unarmed, 1 melee,
2 ranged) puts main and off hand in hand in state 1 and the ranged slot in
state 2; otherwise each item hangs at the attachment named by its Item
SheatheType (Item.dbc, item query, `UNIT_VIRTUAL_ITEM_INFO` word 1 byte 1),
oriented by that attachment's bone alone:

| SheatheType | Main hand / ranged | Off hand | Examples |
|---|---|---|---|
| 1 two-hander | 26 SheathMainHand | 27 SheathOffHand | Battleworn Hammer 2361 |
| 2 staff | 30 LargeWeaponLeft | 31 LargeWeaponRight | Monster - Staff, Ornate Priest Staff 2176 |
| 3 one-hander | 32 HipWeaponLeft | 33 HipWeaponRight | Worn Shortsword 25, Worn Dagger 2092 |
| 4 shield | 28 SheathShield | 28 SheathShield | Worn Wooden Shield 2362 |
| 0, 5, 6, 7 | not drawn | not drawn | bows, guns, rods, fist/held props |

A bow is held in the left hand, a gun in the right.

The local character's state is sent with `CMSG_SETSHEATHED`, so other clients
see it. Z (ToggleSheath) cycles unarmed -> melee -> ranged -> unarmed and skips
a state with no item: melee-only 1 -> 0 -> 1, ranged-only 0 -> 2 -> 0 (native
build 8606). Native keeps weapons drawn after combat ends (90 s observed after
/stopattack and combat end); WoWee does not sheathe on combat end either. A model without the
SheatheType's attachment draws nothing while sheathed (HumanMaleCaster.m2,
Kobold.m2): there is no fallback point. Native observation, build 8606, on
GnomeFemale, HumanMale, HumanMaleCaster and Kobold models:
`_experiments/20261117T190000Z.sheath_attachments` in the workspace.

While a unit plays an animation whose AnimationData.WeaponFlags has 0x04 or
0x10 its weapons show sheathed, whatever its sheath state: spell casts
(ReadySpell*, SpellCast*, ChannelCast*, SpellPrecast 4), swimming and Mount
(4), emotes, SitGround and Kneel (16). NOSHEATHE emotes (Emotes.dbc flag 4,
e.g. 70 ONESHOT_WAVE_NOSHEATHE) keep them drawn. Such an animation starting
on the local character also sends `CMSG_SETSHEATHED 0`, so the weapons stay
away afterwards. Native, pair 1: a remote player at sheath state 1 and a
Scarlet Wizard (staff) show their weapons on the back through Guile of the
Raptor (4153) precast; the native client sends 0 about 0.1 s after its own
SMSG_SPELL_START and on /wave and /cheer.
Unverified: Loot (4) and instant casts on the local character.
Evidence: `_experiments/20261117T233000Z.flag400_spokes` (bursts/edc_*, wzc_fix4).

An animation with WeaponFlags 0x20 (Attack1H/2H/2HL, AttackOff, Ready1H/2H/2HL,
Whirlwind, Special1H/2H, ...) draws the melee weapons at any sheath state, and
they stay drawn for the life of the unit's model (`animationSheathState`).
Leotheras the Blind (21215) has sheath state 0 from creature_template_addon for
his whole fight; native holds his glaives through every swing and Whirlwind,
WoWee had them on his back. A Defias Thug set to sheath state 0 shows its sword
at the hip until its first fight, then holds it through Stand and Walk for 50+ s
after combat and through a server sheath change 1 -> 0. The rule lifts only
sheath state 0: a drawn ranged weapon (state 2, a creature's ranged spell) stays
the one in hand. Native and WoWee, pair 16: Defias Watchman (bow, sheath 1 and 0),
Southsea Cannoneer (gun), Redridge Poacher (crossbow), Defias Smuggler (thrown)
hold only the ranged weapon while shooting and the melee weapon in melee.
Unverified: what ends the drawn state other than re-creating the unit.
Evidence: `_experiments/20261118T1330Z.leotheras_glaives` in the workspace.

## Held weapon grips

Palm attachments 1 and 2 apply the model's `HandsClosed` animation (15) at 1 ms
to right and left finger keybones and their descendants. Wrists and arms retain
their body animation. The shared character renderer applies this to NPCs and
players; removing or sheathing the weapon removes the grip. Shield attachment 0
does not force a closed hand. Models without `HandsClosed` retain their authored
pose.

The animation and keybone convention also appears in
[WoW Model Viewer](https://github.com/wowmodelviewer/wowmodelviewer/blob/develop/Source/games/wow/WoWModel.cpp).
`test_hand_grip` checks finger mapping and hierarchy validation.

## Selection circle on the ground

The ring's size is where a sphere of the selection radius r
(`core/unit_size.hpp`) around the unit's position meets the ground under it
(terrain, WMO or M2 floor). A unit h yards above the ground gets a ring of
radius sqrt(r^2 - h^2) and none once h reaches r: a flying or jumping unit
leaves it on the ground, shrinking. `Textures/UnitSelectTexture.blp` is
projected straight down over the square centre +- that radius onto the drawn
terrain and WMO triangles within r above and below the unit: walls and step
sides get vertical streaks, as native paints Northshire Abbey's wall and stair
block; doodads (M2: the abbey's lantern pillars, a cypress) stay bare. It
draws on the world's own triangles, depth-biased; a grid draped over sampled
floor heights let every WMO crease between grid points poke through as a dark
shard (Huhuran's hall in Ahn'Qiraj). Paired captures:
`_experiments/20261118T174257Z.selection_ring_holes/` in the workspace root. A rider's ring is
centred on the mount. The renderer reads the target's instance position when
it records the ring, the frame its model is drawn; the UI sets the target
after the world is recorded, so the ring used to trail a running unit by a
frame. No ring under the local player, even self-targeted. Measured in the
original on the GM Island hilltop with tempspawned flying creatures:
`_experiments/20261118T084140Z.selection_circle_ground/` in the workspace
root. Not established: native also fades the ring as h grows (Infernal 7950,
r 6.45: ring intensity about 0.6 at 2 yd, 0.2 at 3, 0.08 at 4 of that at 0);
WoWee draws it at full strength until it vanishes. Over WMO liquid (the grey
sludge in Huhuran's hall, group 6 MLIQ of `ahn_qiraj.wmo`) native shows the
ring at full strength; WoWee draws its water after the ring, which dims it
there.

## Ground blob shadows under units

2.4.3 multiplies `Textures/ShadowBlob.blp` (32x32, grey 160 in the middle,
white at the rim) onto the ground under every unit: on the ground directly
under a hovering bat or nether ray as under a standing troglodyte. The quad is
the unit's CreatureModelData GeoBox seen from above (x/y extents times the
unit scale), centred on the unit's position, not on the box's centre, and
turned with its facing. It is fogged with the ground. Fitting the texture to
the native ground darkening of 74 sweep cases gave 0.98 of the box extents
(median) and a centre depth of 0.63 of the plate (160/255); Riding Nether Ray
21152 (box x -4.53..1.99) sits centred on the ray. The shadow is drawn on
ground no further than GeoBox height x scale / sqrt(2) below the unit:
hovering 2852 tempspawns kept a full shadow until the ground left that range,
then lost it pixel by pixel (ray 21152 at h 3 / 3.5, the same at scale 0.5 at
1.5 / 1.75, shark 12195 at 1.25 / 1.5, bat 9750 at 1.25). The cut lies between
0.70 and 0.73 of the box height in all four; WoWee uses 1/sqrt(2), a value
chosen inside that bracket (fitted, not derived; finer height steps would
narrow it). WoWee draws it with the
selection circle's projection (terrain and WMO triangles, not doodads),
after the ground and before units (`rendering/unit_shadow.hpp`,
`OverlaySystem::renderUnitShadows`). Not measured: whether ground above the
unit (uphill) takes it, WMO floors, dead units, and the player's own shadow in
first person. WoWee's sun shadow map still darkens units' surroundings by day;
2.4.3 has no unit shadow other than the blob.
Evidence: `_experiments/20261119T082500Z.orient_shadow/` in the workspace
(blob_fit.py, blob_batch.txt, hoverblob.py, sweep_fix).

## Character-style NPC size and head turn

A character-style NPC (CreatureDisplayInfoExtra) is drawn at its display scale
times its race and sex's player display scale (ChrRaces columns 4/5): tauren
male NPCs are 1.35 times taller than their display says, gnomes 1.15, as
tauren and gnome players are. In the sweep scene 3793 and 1624 (1.0) stood
1.35 times WoWee's height, 1941 (1.2) 1.62; tauren female 1905 and human 4397
as WoWee.

Open: in 2.4.3 a standing NPC turns its head and upper body toward the
player character a few yards away, the hips and legs keep the server facing.
Human 4397 at 5 yd: player 15-40 degrees off its facing, the head looks at
the player and the chest follows part way; at 45 degrees and beyond it does
not turn. The Chaos Gazer (beholder, 23266) turns its whole body, which hangs
under its head bone. WoWee does not do this, which is most of the "faces a
different way" of 23266, 3793 and other humanoids in the visual sweep;
range, angle limit, turn rate and how the turn splits between head and spine
bones are not measured. 830 and 17627 differ only by the Stand variation
drawn at that moment (fidget sequences).
Evidence: `_experiments/20261119T082500Z.orient_shadow/headlook/`.

## Mounts and riders

Mounted NPCs use the same mount-display field and mount instances as remote
players. `EntityController` dispatches mount changes for every unit;
`EntitySpawner` resolves either a creature or player render instance. Creature
updates place the horse on the sampled floor, raise the rider to the saddle,
and animate locomotion on the mount while keeping the rider in the mount pose.
Despawn removes both instances. Mounted nameplates use attachment 29 on the
posed rider. General Marcus Jonathan uses mount display 2410.

A mount is drawn at its own display and model scale times its rider's drawn
scale, and the seat (MountMain) rises with it. In the original the Dragonmaw
Wind Reaver (rider display 21546, authored at 2.0) sits on a nether drake
twice a player's; `.npc setmodel 1139` (1.0) on the same unit shrinks the
drake to player size. Players follow the same rule: a mounted player morphed
to display 21546 (`.modify morph`) rides a horse and a gryphon twice the
size, and `.modify scale 1.5` grows the horse with the rider, natively. A
morphed rider's mount follows the morph's creature
(`EntitySpawner::refreshRemoteMountScale`). A character, local or other, is
drawn at its native display's CreatureDisplayInfo scale times its
CreatureModelData scale times OBJECT_FIELD_SCALE_X
(`rendering/character_scale.hpp`): native tauren males (display 59, 1.35) and
gnomes (1563, 1.15) stand and ride larger, their horse and gryphon by the same
factor; the local player's own mount follows its display and the character's
scale now too. ChrRaces float column 7 (night elf 1.2, gnome 0.8, tauren 0.75)
changes nothing visible on a horse natively. The third-person camera pivots
over the feet at the followed model's CreatureModelData CollisionHeight less
0.167, and mounted at the seat (MountMain at the mount display's scale, not the
rider's) plus half of it less 0.167 (`CameraController::nativePivotHeight`).
Fitted on the original's camera, pair 22 in Nagrand, within 0.01 for human
male and female, blood elf, night elf, draenei and dwarf, on foot, on a horse
and on a gryphon; a blood elf pivots exactly as a human, whose CollisionHeight
it shares, not its own skeleton. Not fitted: tauren male (native 1.83 on foot,
rule 1.49), and the scaled races mounted (tauren and gnome 0.12-0.48 higher
natively). The pivot setting moves it in proportion; the default is the
original's. Evidence: `_experiments/20261118T160000Z.player_scale` (fit.py).
A rider sits where its mount's pose carries the mount's MountMain (M2
attachment 0): the attachment's animated bone times its offset, in the
mount's position, facing and scale, and turned with that bone
(`CharacterRenderer::setInstanceSeat`, `riderSeatPose` in
`rendering/animation/rider_pose.hpp`). Every rider takes it: creatures,
other players, the local player and a morph's creature. Only a mount model
without attachment 0 falls back to its height over the mount's origin.
The bind-pose height alone is not the seat: the riding tiger's Stand pose
carries MountMain from (-0.28, 0, 1.24) to (-0.66, 0.04, 1.03), and Tyrande
Whisperwind (17948, 2.0, on tiger 6080 at 1.5) sat 2 yards forward, over
the shoulders, and 0.6 yards high, where natively she sits on the saddle.
The kodo (-1.98 forward), mechanostrider, wyverns, nether drakes and the
nether ray move theirs as well; the horse and ram barely. Gotcha: the camera
pivot keeps the bind-pose height (`cameraSeat`), which is what was fitted
to the original. Evidence: `_experiments/20261118T221740.rider_seat`.
A rider stays seated: its idle, locomotion and melee
stances are Mount (91), and its swings, casts, cast holds and wounds play
from SpineLow up over it (`setInstanceRiding`, `rendering/animation/rider_pose.hpp`).
Natively the Wind Reaver's legs stayed in the seat through every swing and
cast. A display change rebuilds the rider and puts the mount back. A dying
creature loses its mount in the same update (CMaNGOS unmounts on death); the
rider keeps its death pose and lies on the ground, as natively. A unit that
comes into view mid-way along a Flying spline (0x200 in its create block, as
Dragonmaw Sky Stalkers on their HOVER paths) flies, as SMSG_MONSTER_MOVE
already made it. `build/bin/test_rider_pose` covers these rules. Evidence:
`_experiments/20261118T150000Z.npc_mount` in the workspace. Not established:
the Wyrmcaller's orange cast beam. In combat both clients' drakes stand on
four legs, compared by eye only.

A creature whose movement flags carry LEVITATING (0x400) idles in Hover (193)
whatever its height above the ground; CMaNGOS sets the flag from InhabitType
air (`Creature.cpp`, SetLevitate), and in TBC it reaches the client only in
the create block. Native 2.4.3 hovers a levitating Frost Wyrm (17907,
FrostWurm.m2) spawned on flat ground, stands the same creature re-created
after `.debug flight 1 0`, keeps it in Hover through Frost Breath
(DragonSpitHover 183), back in Hover after a Talk emote, in combat and after
a follow move. A model without Hover falls back to Stand through
AnimationData (Gargoyle 17906; Drake.m2, Blackrock Drake 8964, looks the same
in both). This differs from the hover flag, which hovers only after LiftOff
or when the unit is created with it, and drops to Stand after an emote
(Sapphiron). `remoteIdlesInHover` decides it. Evidence:
`_experiments/20261118T220958Z.wyrm_fly` in the workspace.
A rider's weapons follow what plays above its spine, else the seat: Mount
has WeaponFlags 4 and puts them on the back; a swing (WeaponFlags 0x20) has
them in hand for its length (`riderWeaponPoseAnimation`). Native Bonechewer
Raider (16925) and Amani'shi Warbringer (23580) at sheath state 1 sit with
their axes on their backs, fresh, after swings and with combat flags set.
The mount keeps its own idle through the rider's swings, emotes and wounds:
a riding horse (2410), cockatrice (20937) and riding elekk (17063) never
reared or pecked natively in real and fake fights, though the same models
standing alone do. Not established: the Warbringer's war bear (22467,
bearmount.m2) does lunge on some swings natively, in real fights more than
in fake ones; what selects it was not found, and WoWee leaves it in its idle.
Furious Roar (42496) grows rider and bear together over about 1.2 s both
ways in both clients. Evidence: `_experiments/20261118T231500Z.rider_attack`.
A player's mount moves as its rider would on foot: on the ground and in water
the player's LocomotionFSM runs on the mount model's sequences (Walkbackwards
backing up, Shuffle turning, JumpStart/Jump/JumpEnd on a running jump, which is
the ordinary jump and sends MSG_MOVE_JUMP); other players' jumps, falls and
swims play on their mount, not the seated rider. Jump pressed standing rears
the mount (MountSpecial 94) without leaving the ground and sends
CMSG_MOUNTSPECIAL_ANIM; the server shows it to the others only
(SMSG_MOUNTSPECIAL_ANIM), so each client plays its own rear locally. No mount
bob, roll or random idle one-shots: MountSpecial has an M2 frequency and was
picked as an idle fidget. Outdoors-only spells (Attributes 0x8000) are refused
client-side where IsIndoors() is 1, after the moving check: a spell applying
aura 78 says SPELL_FAILED_NO_MOUNTS_ALLOWED, others SPELL_FAILED_ONLY_OUTDOORS
(Black Temple: the server let mounts through). Gotchas: CAN_FLY can go while
FLYING is set (flying mount dismissed in the air), and FLYING must still clear
on landing, or the server treats the player as moving (`debug viewsync align`
refuses). A mount summon shows a smoke cloud natively whose data source was not
found. Evidence: `_experiments/20261119T0900Z.mount_audit`.

## Creature walk/run state

Creature gait comes from movement-block WALKING and explicit
SMSG_SPLINE_MOVE_SET_WALK_MODE / SET_RUN_MODE messages. MonsterMove path flags
must not replace that state: CMaNGOS TBC packet_builder.cpp deliberately sets
Runmode (0x100) even on walking paths. The same rule applies to transport paths.
Source: mangos-tbc/src/game/Movement/packet_builder.cpp, WriteCommonMonsterMovePart;
mangos-tbc/src/game/Entities/Creature.cpp, Creature::SetWalk.

### Creature locomotion cadence and stopping

Creature Walk/Run clocks use authoritative path length divided by duration,
then divide by the M2 sequence's `movingSpeed` and rendered instance scale.
Ground projection does not feed this clock. Global sequences and stationary
animations keep real-time clocks. For `creature/troglodyte/troglodyte.m2`, Walk
is 900 ms at 2.5 yards/s; display 606 has scale 0.55. At 2.5 yards/s this means
1.81818 playback rate and a 495 ms stride cycle.

Stand/Walk/Run transitions use the incoming sequence's authored `blendTime`
(150 ms for the trogg). Translation and scale blend linearly with smoothstep
weight; rotation uses shortest-arc slerp. The outgoing sequence continues at
its previous playback rate during the transition. One-shot chains and
independent arm/upper-body layers keep their existing ownership.

Format reference: https://skarndev.github.io/wowlib/python/m2/records/
Cross-fade mechanism reference (1.12.1, not a TBC binary proof):
https://github.com/samwhosung/wow-1121-client-internals/blob/main/docs/animation.md

Validation: production renderer probe loads original trogg/wolf M2 files and
checks clocks, global-time independence, pose continuity at stop, blend expiry,
and death transition exclusion. Workspace experiments named `trogg_stride_rate`,
`locomotion_stop_blend`, and `trogg_stride_stop` hold probe and paired footage.
Exact TBC transition easing remains a visual comparison, not binary-verified.

### Creature ground tilt

Grounded creature orientation honors M2 global flags `0x1` (slope along local X)
and `0x2` (slope along local Y). The original TBC wolf and boar models carry
`0x1`; trogg and dwarf models carry zero. These are M2 header flags, not
CreatureModelData flags. Flag reference:
https://skarndev.github.io/wowlib/python/m2/root/

The local +X forward axis pitches around -Y on an uphill slope. Floor probes
span the inner half of the scaled collision footprint and use the same floor
arbitration as creature placement, including WMO/M2 support. Unknown support
leaves that axis upright. Flying, swimming and transport-attached creatures
skip ground alignment. Probe spacing is an implementation choice; exact native
sampling distances and tilt smoothing have not been reverse-engineered.

The `creature_ground_tilt` experiment loads original models and checks rendered
forward vectors on uphill/downhill/flat planes at four headings, flags-disabled
models, and missing floor samples. Paired clips preserve visual comparisons.

## Locomotion, selection and footprints

Standing, locomotion, and weapon-ready poses cross-fade using the destination
M2 sequence's blendTime. DwarfMale TBC Stand and Ready1H both specify 150 ms.
This skeletal transition does not request a draw/sheath animation. One-shot
attack and activity chains retain their own completion handling.

Local-player ground locomotion supplies the movement controller's selected
speed to the renderer. Walk, Run, and WalkBackwards playback uses movement
speed divided by abs(M2 movingSpeed) and model scale. Negative movingSpeed
encodes a backwards stride, not a disabled speed track. DwarfMale's backwards
sequence has duration 800 ms and movingSpeed -2.5; at 4.5 yards/s its playback
rate is 1.8, giving a roughly 444 ms cycle. Diagonal input uses normalized
movement speed.

Selection ground artwork uses source-alpha additive blending. This preserves
the ground brightness beneath its glow; ordinary alpha blending turns the
unflagged player ring dark violet despite its pale blue tint. Depth testing
and terrain fitting remain enabled. Visual evidence: workspace experiment
20261115T132046.645965Z.selection_ground_blend.

Footprint profiles match both CreatureModelData paths and extensionless internal
M2 names such as DwarfMale and Wolf. Instance scale applies to decal dimensions.
DBC dimensions are calibrated as full decal extents (including transparent mask
padding), using matched-camera original-client captures; do not infer a physical
unit from the column names. Decal planes follow the supporting surface slope.
Remote characters keep independent footfall-event trackers, sharing the local
player's authored M2 event detection. Nearby walking/running players and creatures
with a DBC footprint profile emit prints; local player and mount remain owned by
FootstepDriver to prevent duplicate emissions. The shared pool holds 512 prints.
Evidence: workspace experiment 20261115T132510.671257Z.footprint_size_remote.
