# TBC spell beams and chains

## Channel and cast beams

Channel beams come from the channel's fields, not from `MSG_CHANNEL_START`:
`UNIT_CHANNEL_SPELL` (TBC index 165) and `UNIT_FIELD_CHANNEL_OBJECT` (20/21)
stay set for the whole channel, so a unit that was already channelling when it
came into view still shows it. Netherstorm Trigger's Green Beam (33346) at
Forge Camp: Mageddon is cast every ten minutes and was never seen starting.
`SpellVisual.ChannelKit` -> `SpellVisualKit` CharProc 0 names a
`SpellChainEffects.dbc` row in CharParamZero (all 284 such TBC kits do; Green
Beam kit 6674 -> 269 SoulBeam.blp, Drain Life kit 402 -> 8). The beam is a
camera-facing strip from caster to target, both at attachment 34 (Chest),
except that a visual whose SpellVisual MissileAttachment is -1 (Fel Energy
Cosmetic 44574, Fel Crystal Cosmetic 44374, Mind Flay, Drain Life, Chain
Lightning; 38034's 3 and 44355's 1 keep the chest) leaves the caster's
attachment 2, the hand a missile of that visual leaves, following the
animated pose. Build 8606, Magisters' Terrace Observation Grounds with both
clients grouped into one instance: the Sunblade Warlock's green beam leaves
its outstretched hand; WoWee started it at the chest (BloodElfMale's 34 sits
inside the torso). A human player channelling Drain Life 689 or 44374 with
the other arm raised starts next to the chest in both clients, where
attachment 2 is in that pose (`_experiments/20261119T1530Z.beam_caster_end/`).
Gotcha: pair characters are in separate instances of a dungeon unless
grouped (`.instance unbind all` on both, `/invite`, `/script AcceptGroup()`),
and the creatures' patrols and channels then differ between the clients.
WoWee does not draw helper models (InvisibleStalker.mdx), so their bind-pose
chest is read from the model file. Measured against the original at Mageddon
(`_experiments/20261117T230336Z.channel_beam_fel_sigil/`): Width is half the
strip, the wave is
`WaveHeight * sin(WaveFreq * s - WaveSpeed * t)` with s yards from the caster,
in the plane of world up turned about the beam by Min/MaxWaveAngle (plus
spin), and colour/alpha/blend come from the record's bytes. The TBC record is
173 bytes: dwords 0-38, then Alpha, Red, Green, Blue, BlendMode bytes at +156.
After it: Combo (string offset) +161, RenderLayer +165, TextureLength (float)
+169, not read. Rules in `include/rendering/chain_effect.hpp`, measured on paired
captures of one server beam (`_experiments/20261118T1328Z.hydross_beam_scroll/`,
`_experiments/20261118T221857Z.chain_rate/`): one copy of the texture spans the
beam at any length and moves TexCoordScale beam lengths a second, toward the
target when positive. The chain textures hold two waves, so a point sees
2 x |TexCoordScale| crests a second: native ManaBeam (chain 4, -2) at 24 yd and
SoulBeam (chain 30, Archimonde's Drain World Tree 39140, +2) show brightness
periods of the whole beam at 2.0 Hz and half the beam at 4.0 Hz; WhiteBeam
(1.66) crests 3.34 Hz. Drawing TextureLength (2.0 on 317 of 320 rows) copies
doubled the crests and their rate: Hydross's beams, Archimonde's soul beam and
the SSC lightning looked "animated way too quickly". Gotcha: on a loaded
machine WoWee rendered 6-9 fps, and an 8 Hz crest rate aliases to about 4 Hz in
a kymograph; compare spatial periods against the beam's pixel length, not
temporal peaks alone. RopeBeam rows 473/510/511 (TextureLength 1.5) are not
measured. Interior vertices stray up to NoiseScale x length across the beam
(a uniform draw in that disc). They never hold still: every rendered frame
each keeps JointSmoothness (field 16; 0.75 on 190 of 320 rows) of its offset
and moves the rest toward a fresh draw (fresh every frame, or every
MinDurBetweenJoints when that is set); a new beam starts at a full draw.
Build 8606, pair 13, Blue Beam 38034 (chain 4, the row of every Mind Flay and
of Jeklik's "lightning") between still units 24 yd apart, texture motion
cancelled by subtracting each texture phase's mean: the bends' correlation
one frame later is 0.74-0.75 whether native renders 15, 30 or 57 fps (0.53
after 2 frames, 0.30 after 4 at 57 fps), so the step is per frame, not per
second, and their rms is 0.93 px at every rate, the 0.38 x draw rms this step
gives. WoWee after: 0.69 / 0.48 / 0.35 / 0.28 at 1-4 frames (native 0.69 /
0.50 / 0.37 / 0.30), rms 0.81 px; Drain Life (chain 8) 0.73 px (native
0.83-0.86). Before, the offsets were drawn once and kept: a still, jagged
beam (static bend rms 2.4-2.6 px, native 0.7) that the user saw as "almost
static" Fel Crystal, Mind Flay and Zul'Gurub lightning; redrawn whole each
frame, as even earlier, they jittered at full amplitude. The same rule
gives native's jagged first frames (Chain Lightning, chain 1) settling within
0.1-0.2 s. When the units move and the segment count changes, the offsets are
read at the same fractions of the beam.
Evidence: `_experiments/20261119T1500Z.beam_bend_motion/`.
A channel spell with EffectChainTarget above 1 runs on from its target through
its other SMSG_SPELL_GO targets (hits, then misses) in packet order: native Jeklik's Mind Flay
23953 (chain targets 5) cast at one of two rooted, stunned Bloodwarder Vindicators (both
listed as misses) runs caster -> first -> second (`mindflay_hop_native.jpg`); the channel fields name
only the first.
The beam bows ArcHeight yards at its middle (half a sine), in the plane of
Min/MaxArcAngle plus spin. Combo is 4-byte entries naming further rows, ID
bits 0-6 in the first byte, bit 7 as 0x02 of the fourth; each named row is
drawn whole, with its own shape and look, between the same ends. Tear of
Azzinoth Summon Channel 39857 (237 -> 239 twice): three interweaving green
waves, as native. Sunshatter 45215 / the Black Temple door channel 41269
(215 -> 211, 209 x4, 217 x3): green bolt, blue bolt, broad pink-white wave and
thin purple bolts, all seen natively. An entry with 0x20 in its fourth byte
(105 of 245) adds another copy of the row itself, whatever ID it spells
(read as bit 8 it names the next row): the Fel Crystals' Fel Crystal Visual
44355 at Selin Fireheart (292, one 0x21 entry spelling 293 DrainManaLightning)
natively shows only thin yellow 292 strands, no green lightning; Fel
Consumption 45023 (314, two entries spelling 315 Beam_Purple) three green
SoulBeam strands lit together, no purple. Gotcha: `.cast 41269` (script
target 23412) on a tempspawned trigger outside Black Temple coincided with a
world server crash; use `.cast 45215` (same chain, dummy aura) on any unit.
Also crashing the world server: `.cast 44328` (Vexallus' Energy Feedback) by
a player, whose aura removal calls the caster's AI, and `.npc tempspawn 22841`
(Shade of Akama) outside Black Temple.

Pulse (fields 36-38), on rows with Flags 0x20: a window PulseOnLength yards
long, fading over PulseFadeLength on each side, sweeps along the beam at
PulseSpeed yd/s, from the caster when positive, from the target when
negative, and enters again once it has left the far end; the rest of the
strand is dark, and the row's Combo copies share the window. Such rows ignore
their flicker fields. Build 8606, Fel Consumption (314: Flags 0x68, -13,
3.8, 1.8) over 24 yd: band about 7 yd long from target to caster every 2.50 s
(WoWee 2.42 s, (24 + 3.8 + 2 x 1.8) / 13); Soul Cannon 41291 (72, Flags
0x68) lights only part of its waves; Selin's crystals (292: 0x68, 6 yd/s,
flicker 0.48-0.66 / 0.26-0.55 s) sweep unbroken yellow bands crystal to Selin
for about 2 s each; Drain Life (8: Flags 0x44, -24 yd/s) stays lit whole.
Open Portal 46801 (chain 411: Flags 0x36, 100 yd/s, 2.5 on, 15 fade), whose
strands natively are lit first at the caster and reach the target in about
0.15-0.2 s, is the same rule but not re-measured. Not implemented: the Combo
fourth byte's 0x10, blend 6, chains on impact kits. Open: Selin's yellow
strands (292: WaveHeight 1.45, WaveFreq 0.157, wave angle range 0-0, no
noise or joint radius) take a different curve, bowing up, down or barely,
at each native sweep (max-over-6-s image
`_experiments/20261119T1530Z.beam_caster_end/selin_strand_paths_max_*`),
while every WoWee strand keeps one upward bow, so the row's two strands
overlap; which value is drawn anew per sweep is not established. Flicker on rows without pulse is not
compared with native.
Unverified: the arc's shape. Open: native draws the Hydross
Beam Helpers (InvisibleStalker, display scale 3) about 11 yd below their server
position (.gps z 38.81, floor 38.75): nameplate ~3 yd and beam start ~5-6 yd
below it, a beam aimed at the helper ends there too; WoWee draws the unit at
the server z, so its beams start ~6 yd above and are ~25% longer. The idle and
channel (124) poses put the chest at +1.8 (x3), so the pose is not it. Open:
the dark quad at ManaFunnel_Impact_Chest's centre is its emitter 1
(Gradient64FlipA tail, flags 0x429, blend 2, colour keys all 0,0,0); native
shows a white core there. Channel kit effects of a channel
known only from the fields are held until the fields clear.

A CastKit's chain is drawn at `SMSG_SPELL_GO` from the caster to every
target in the packet, hit or missed, else to its destination, for as long as
the kit plays (its longest effect model). Kits name the SpellChainEffects row
with CharProc 0 (83 cast kits) or CharProc 12 (33 cast kits, all naming
existing rows: Chain Lightning 421 kit 321 -> 1 Lightning, Chain Heal 1064
kit 3169 -> 2 HealBeam, C'Thun's Eye Beam 26134/32950 kit 6480 -> 18
SoulBeam). Build 8606, a Voidwalker casting Lady Vashj's Forked Lightning
38145 (kit 965, chain 95 ShockLightning, Lightning_Cast_Hand 1 s) at players
it missed: lit 0.92-1.0 s, one bolt per missed player. Native's bolt is
jagged and bows above the line (ArcHeight dword 26: 0.9 here, 5 on chain
260); drawn with the channel beam's noise and arc, not re-measured against
native. Native Eye of C'Thun's Eye Beam (chain targets 60) is a green wave
from the eye to the first player, then on to the second; WoWee drew nothing
before reading CharProc 12 (`_experiments/20261118T1800Z.cthun_beams/`,
hop2_*.jpg). A kit with no effect model lasts the spell's duration: Spite
41376 (Essence of Anger, kit 7979, chain 220, 6 s aura) held its beams 6.1 s.
Gotcha: with neither a model nor a duration the chain is not drawn: Wrath of
the Astromancer 42784 (kit 8183, chain 260), which native shows for
0.24-0.32 s as a tall pink arc from the player to the spell's random
destination. Evidence: `_experiments/20261118T124000Z.astromancer_glow/`
(fork*-pairs.jpg, w84*.jpg, spite2.json). Unverified: CharParamOne of
CharProc 12 (1 on most kits, 3 on Chain Burn 24684) is not read; Eye Beam's
lit time against native was not measured.

## Joints and channel transitions

Joints (fields 9-18): JointCount points evenly between the ends, each
straying up to JointOffsetRadius yards, times MinorJointScale every
JointsPerMinorJoint-th joint and MajorJointScale every (JointsPerMinorJoint x
MinorJointsPerMajorJoint)-th; the beam runs straight between joints. They walk
to new random spots at JointMoveSpeed / MajorJointMoveSpeed yd/s, redrawn at
most every MinDurBetweenJoints. Flicker (fields 32-35): a row is drawn for
U(Min,MaxFlickerOn) s, hidden for U(Min,MaxFlickerOff) s, repeatedly. Native
Open Portal from Shattrath 46801 (chain 411 drawn eight times: 27 joints,
0.07 / 3.7 / 8.45, flicker 0.3-0.5 on, 0.4-0.65 off) over 24 yd: 1.33 strands
visible per column, spread 0.5-0.9 yd; WoWee before: one straight dense
bundle, after: 1.65 strands, 0.7-1.7 yd (strands wider than native's). The
same rows are Akil'zon's Electrical Storm 43648 (279) and Electrical Arc
43653 (278), not cast natively here. Unverified: radius in yards vs a
fraction of length (only one length measured), whether joints move or jump,
pulse (PulseSpeed/OnLength/FadeLength). Public format docs name fields 16-18
JointSmoothness, MinDurationBetweenJointJumps, MaxDurationBetweenJointJumps;
WoWee reads 18 as the major joints' speed (0.72 on 278/279/411) and ignores
16; not checked against native. Natively a lit chain 411 strand keeps nearly
the same shape over 50-80 ms frames. Hex Lord Malacrass: Siphon Soul 43501
is chain 272 (flicker 0.48-0.66 / 0.26-0.55, joint radius 0) plus 273 from
Combo, so it now breaks up; its beam end height and Spirit Bolts 43383 (aura
23 triggering 43382, AoE enemies within 28 yd at the caster, missile 3435)
are not compared: a tempspawned creature's `.cast target 43383` channelled
but the server sent no 43382.

A channel whose ChannelKit names no beam draws its StateKit's (the channel's
target holds that aura): Black Temple's Sister of Pain (22956) and Sister of
Pleasure (22964) channel Shared Bonds 41363 (visual 8244, StateKit 7030 ->
chain 2 HealBeam) at each other once in combat; native shows the yellow beam
between them (pair 15, `.damage 1` on a tempspawned pair). Open: native shows
7030's HolyDivineShield_State_Base dome only on the first channel's target
(Pleasure) although both hold 41363 (`.list auras`); WoWee shows it on both.
A cast kit beam of a spell with EffectChainTarget above 1 hops caster ->
first hit -> second hit in SMSG_SPELL_GO order (native Sinister Beam 40859,
chain targets 10: two bolts meeting at the first target); others fan out.
Open: BlendMode 4 rows (23, all with black-on-white `*_Inverted`/WebBlack
textures; Mother Shahraz's beams 40827/40859-40861 -> 173-179) natively show
a thin purple bolt with dark edges; WoWee adds the texture and draws a broad
pale band. Adding the inverted texture made it thin but pink-white, so that
rule was not kept.
