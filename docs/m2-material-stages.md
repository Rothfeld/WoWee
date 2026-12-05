# M2 texture stages

`build/bin/test_m2_ribbon_tracks '[m2]'` checks texture-coordinate lookup decoding
alongside M2 track and particle-layout tests.

The doodad renderer supports two-texture modulation. Each stage resolves its
texture and coordinate selector through the model's combo tables. Selectors 0
and 1 use the respective mesh UV sets; -1 uses view-space normal coordinates.
Each stage samples its own UV translation track. Static models can carry a zero
transform combo without any transform tracks; this represents identity mapping.

`narru_crystal_pure.m2` combines `ENERGY_SCROLL_ALPHA.BLP` with
`ENERGY_SCROLL2.BLP`. Sampling the mask alone produces white Exodar pillars.
The second texture contains their purple pattern. Native and WoWee captures at
map 530, (-4099.21, -11522.9, -135.623) verify the resulting pillar surface.

Models with global flag 0x08 name each stage's mode in their combiner combos,
read at the batch's shader id (0 Opaque, 1 Mod, 2 Decal, 3 Add, 4 Mod2x), the
same rule as the character renderer: an Opaque first stage drops texture alpha;
a second stage multiplies (Opaque/Mod/Decal), adds weighted by its alpha (Add)
or doubles both colour and alpha (Mod2x). Sunwell Plateau's fire barrier
around the Brutallus arena (GameObject 188075,
`spells/sunwell_fire_barrier_ext.m2`) is Mod then Mod2x over
`FIREWALL COPY 3.BLP` and `T_VFX_BORDER6/7.BLP`; plain modulation burned it at
half brightness, dark brown against native's yellow-orange. Paired captures:
`_experiments/20261118T093139Z.brutallus_fire_wall` in the workspace. Shader ids
with bit 0x8000 (0xFFFE, 0xFFFD: Tempest Keep crystals, the Caverns of Time
hourglass) keep modulating both stages; their rule is not established. UV
rotation/scaling tracks are not implemented.

## Multiply blend modes and batch order

M2 material blend modes 5 (Mod) and 6 (Mod2x) multiply the framebuffer by the
unlit texture (`dst * src`, `dst * src * 2`), fogged and faded toward the
factor that changes nothing (1, 0.5), as in the character renderer. 135 TBC
world M2s use them: Magisters' Terrace's scrying orb (`BE_ScryingOrb.m2`, MODD
955 by Kael'thas's throne: ball and both `ORBREFLECT.BLP` layers Mod2x), the
corrupted Bloodmyst crystals, Hellfire, Ogri'la and Shadowmoon crystals,
Hellfire Citadel floor braziers. Drawn additively the scrying orb was a
pink-white ball on a pale stand; 2.4.3 shows a deep red ball on a dark gold
stand.

A model's blended batches are drawn far to near by their submesh sort point
(TBC submesh `+0x20` sortCenter, carried by its center bone `+0x12`), stable for
batches of one submesh. The scrying orb's additive `SHOCKWAVE10.BLP` halo sits at
its billboard's origin, 0.112 behind the Mod2x dome's sort point: native
multiplies the halo into the red ball; in skin order it lay on top as a white
ring. Whether native ranks priority plane above this order is not observed.
Paired captures (pair 23):
`_experiments/20261119T1400Z.red_orb/` in the workspace.

## Draw order, particle headers and billboard bones

World M2 and character opaque/alpha-key batches complete before blending.
Their blended meshes share one camera-depth-ordered stream, far to near:
crystal surface layers and moth wings must sort across renderer boundaries.
One worker records both streams; inline recording uses the same merge.
Particles follow the mesh passes. Particle headers use model version, not
expansion: `BubblingBowl01.m2`
(260) has 16-bit blend/emitter fields, while `DR_Cookpot_01.m2` (263) packs
them into bytes. Both ship in TBC. Pre-264 head/tail (0 head, 1 tail, 2 both)
is byte `0x2c`; `0x2d` is zero in every TBC emitter. Wrath uses `0x2d`.
Billboard bones require per-frame updates
even without animation tracks, and cannot reuse another instance's camera-facing
pose. Silvermyst crystal glow cards are an example. Character models
and the items attached to them (helms, shoulders, weapons) turn their
billboard bones toward the camera too, in the frame the wearer places them
in, and a billboard bone's children ride the turned frame
(`rendering::billboardBoneMatrix`, shared with M2 doodads). The raid warlock
helm on High Astromancer Solarian (18805,
`Helm_Robe_RaidWarlock_D_01_BEF.m2`) hangs its black smoke 0.43 yd along -X
of billboard bone 1: native keeps it behind her torso seen from front and side; left
in the helm's authored frame it trailed behind her back, out beside her when
seen from the side or while casting
(`_experiments/20261118T124000Z.astromancer_glow/` in the workspace). Visible
character and M2 bones update every frame; distance/frustum culling still
limits work. Units are drawn and animated out to the view distance.

## Sampler identity

M2 texture caching: GPU entries include WrapS/WrapT flags as well as normalized
asset path, because each `VkTexture` owns its sampler. `barrel01.m2` clamps
`barrel04dark2.blp`, while `barrellowpoly.m2` repeats that same texture with U
coordinates reaching 2.915. Sharing their sampler stretches edge pixels across
the repeated barrel faces. File decoding remains keyed by asset path.

## Small props

Small solid M2 props keep their geometry even when they contain multiple
emitters. Spherical emitters use their authored area and radial velocity;
flag 0x100 selects vertical velocity. Ordinary particle colors retain their
authored values. `build/bin/test_m2_classifier_foliage` and
`build/bin/test_m2_ribbon_tracks '[m2][particle]'` cover these rules.

## Alpha-key threshold

M2 alpha-key materials use a fixed 224/255 alpha threshold, as in Noggit's
`ModelRenderPass` alpha-key state. Surviving fragments are opaque. Do not boost
alpha with mip level or replace edge RGB with a blurred mip: these change the
authored silhouette and expose dark backing around DXT1 leaves. Reference:
https://github.com/wowdev/noggit3/blob/master/src/noggit/Model.cpp
