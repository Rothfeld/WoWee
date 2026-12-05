# Authored water lighting

`LightingManager` samples river and ocean shallow/deep colors from
LightIntBand channels 16/17 and 14/15 respectively. Both time-of-day sampling
and spatial light-volume blending apply to all four colors. LightParams supplies
separate shallow/deep alpha pairs; they blend with the same light-volume weights
and temporal smoothing as the colors.

Original TBC LightParams.dbc contains nine 32-bit fields. Fields 4 through 8
are Glow, WaterShallowAlpha, WaterDeepAlpha, OceanShallowAlpha, OceanDeepAlpha.
Field 3 is CloudTypeID. The original table has 582 records. Darkshore volume
197 uses clear profile 204: glow 1, river alpha (0.5, 1), ocean alpha (0.75, 1).

The [MaNGOS TBC schema](https://www.getmangos.eu/wiki/referenceinfo/dbcfiles/mangosonedbc/LightParams-r7666/)
matches these offsets. WoWDBDefs' legacy LightParams definition currently omits
CloudTypeID and appends Flags. Applying that definition shifts the floats and
interprets the final 1.0 alpha as integer flags 1065353216. Check original table
data before changing these offsets.

LightIntBand stores packed color values and half-minute time keys. Darkshore
profile 204 has different noon river/ocean shallow values (82 versus 86), while
both deep colors are 60. This distinction must survive sampling and blending.

## Paired capture settings

Light.dbc condition columns are 7 clear, 8 underwater, 9 storm, 10 underwater
storm and 11 death. Combined underwater storm takes precedence over either
individual condition when its authored profile is present. Death takes
precedence over weather. The source expansion layouts must also be deployed
beside extracted assets; the asset directory supplies the runtime layout.

The production loader was checked against all 580 original TBC Light records
and their condition combinations. Cliffspring volume199 selects profiles
204/207/426/207 for clear/underwater/storm/underwater-storm. Rain must not select
blue underwater profile207. A reconnect may start with weather zero until a
server weather update arrives; compare received weather state as well as images.

Query `GetCVar("ffxGlow")` in both running clients before comparing brightness.
The dedicated WoWee profile can differ from the shared client profile. A saved
native Config.wtf may omit a CVar that still has a nonzero runtime default.

The Cliffspring comparison on 2026-11-16 had native ffxGlow=1 and dedicated
WoWee ffxGlow=0, confirmed by runtime chat queries. Profile204's authored glow
is1. Applying the existing glow compositor to the captured WoWee pixels predicts
water RGB (61.04,60.70,60.80), close to native (60.82,60.60,60.60). Dry terrain
also becomes brighter. Brightness differences in screenshot averages alone
cannot justify water shader compensation; establish matching runtime settings,
camera, time and weather first.

## Viewing angle and optical depth

Legacy TBC water (`water.frag.glsl` `legacyWmoMode`) scales optical depth by
`1 / max(|viewDir.z|, 0.05)` (and MCLQ `depth_byte = floor(9 * depth_yards)`
by `255 / 90` for a 10-yard optical depth ramp), obscuring submerged geometry
at grazing viewing angles while keeping shorelines smooth where `LiquidDepth`
is zero. Evidence: `_experiments/20261120T100100Z.waterfall_and_water_fresnel/`
in the workspace.

## Underwater lighting

Underwater lighting uses water height at the camera, independently of swimming.
Terrain water and WMO pools both receive underwater fog. Surface swimmers keep
the orbit camera above water; diving below surface float depth keeps it below.
Both limits shorten the pivot-to-eye ray and preserve the requested zoom.
Swimming disables the artificial camera floor at player feet, so underwater
upward views can place the eye below the player. Real geometry still obstructs
the camera. Validate with live pitch sweeps in both swimming states and
camera-only above/below captures while leaving the swimmer submerged.

## Terrain water, magma and slime

TBC MCLQ freshwater preserves per-vertex depth and authored surface height
through both individual and merged terrain meshes. Liquid IDs use the same
1=water, 2=ocean, 3=magma, 4=slime convention as the renderer. Legacy terrain
freshwater uses the animated lake texture and outdoor zone lighting shared
with exterior WMO pools. Terrain ocean rendering remains a separate material.
Terrain freshwater repeats its texture every four liquid cells (16.67 yards),
including merged tile meshes; WMO pools repeat once per liquid cell.
`build/bin/test_adt_truncation '[adt][water]'` checks MCLQ depth, liquid IDs
and magma s,t.

TBC magma and slime follow `psLiquidMagma.bls`/`vsLiquidMagma.bls`: opaque
vertex colour times one animated texture (`XTextures/lava/lava.N.blp`,
`slime/slime.N.blp`, 30 frames per 1.25 s), unlit and fogged. Texture
coordinates are the authored vertex s,t. Fits of native 2.4.3 captures give:
MCLQ (ADT) texture repeats every 256/3 s,t units and drifts +0.025/s along s;
MLIQ (WMO) repeats every 256 units and drifts +0.1/s along t. Vertex colour is
white on terrain and MOMT color2 for interior WMO groups (0x959595: Blackrock
Mountain lava measured 0.585 of its texels). Outland terrain magma (all of it in
Shadowmoon Valley) draws `XTextures/lavagreen`. No TBC data selects that set:
LiquidType.dbc has four fields (ID, name, type, spell) and no textures, and
AreaTable.dbc's LiquidType overrides (fields 29-32: water, ocean, magma, slime)
are used only by Naxxramas slime 21, Hyjal Summit water 61 and Serpentshrine
water 41; the magma override is 0 in all 1643 rows. So the map selects it. Native's extra red brightness on lava is full-screen glow
(`ffxGlow`); with it off native lava equals its texels. Gotcha: magma s,t wrap
by multiples of 256 inside visible quads, which is seamless only at the 256/3
repeat. Evidence and fitting scripts (`uvfit.py`, `wmofit.py`, `burst.py`):
`_experiments/20261118T180500Z.lava_rendering/` in the workspace.
