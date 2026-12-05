# Foliage face culling

The Storm Peaks snow trees around an Icecrown viewpoint contain
near-coincident triangles facing opposite directions, sometimes sampling
different parts of the texture. Drawing both sides can make those triangles
compete for depth. The M2 materials for these trees are one-sided; the camera's
projection makes the authored front face counter-clockwise in Vulkan.

In a v3.1.54 test build, the culling option stopped the flicker.
Other areas and lighting settings still need testing.

When enabled, the main M2 pass culls back faces only when a foliage batch has
a known, one-sided, opaque or alpha-keyed material. Sky, transparent effects,
other models, and materials marked two-sided retain their previous pipelines.
An instanced LOD group containing a reflected or degenerate model transform
also stays two-sided, because a draw has only one front-face convention.
Shadow-caster face culling is unchanged.

Launch with `WOWEE_M2_FOLIAGE_CULL_DIAG=1` to enable the experiment. Without
that flag, foliage retains the previous two-sided behavior. For comparisons,
`WOWEE_M2_NO_FOLIAGE_CULL=1` overrides the diagnostic flag.

Other foliage families and lighting/shadow configurations still need in-game
comparison. In particular, a passing projection test or the Icecrown result
does not establish visual parity across the world.

## Ground detail tables, placement and draw order

Ground clutter uses expansion-specific DBC layouts. Vanilla/TBC
`GroundEffectTexture.dbc` has seven columns: ID, four doodad IDs, density,
terrain type. Its doodad slots have equal weights; `0xffffffff` means empty.
Wrath has eleven columns with four explicit weights. Vanilla/TBC
`GroundEffectDoodad.dbc` stores the model path in column 2 (zero-based),
while Wrath stores it in column 1. Reading the Wrath offsets on TBC yields
zero density and malformed model paths. Validate both tables together when
changing terrain detail rendering. TBC model references use `DoodadIdTag`
(column 1, zero is valid), rather than the DBC row ID. Placement uses authored
models only; it does not substitute Elwynn grass for missing data or empty tiles.
Detail paths pass through `modelPathToM2`: TBC uses both `.mdl` and `.mdx`
names for shipped `.m2` files. Placements use MCNK's 8x8 layer and suppression
maps, including terrain holes. Cached placements become live instances only
near the camera, within the ground-detail distance plus patch bounds. Models
stay pinned while their terrain tiles reference them, and unpin on unload.
`DoodadIdTag` is confirmed by data and by native: Nagrand's grass effect 23807
names tags 464-483, which are not row IDs, and 2.4.3 grows grass there. Over
all ADTs, tag lookup resolves every used effect; row-ID lookup misses 21% of
growing cells. The 2-bit MCNK layer map is read low bits first, y-major: it
agrees with the dominant alpha layer in 96% of cells (MSB-first: 66%).
2.4.3 lights clutter as the ground it stands on and blends it by texture
alpha. Detail quads have horizontal normals; lighting those left every tuft
facing away from the sun ambient-only blue-grey (Beezil's Wreck), and the
224 alpha key thinned mipmapped fronds to specks (Hyjal Summit's HyjGra
ferns). Native blade edges are soft and see-through near the camera while its
alpha-key tree branches stay hard, so clutter alone skips the key.
Clutter is what the scatterer places (`classifyM2Model(..., groundEffect)`,
its own model ids), not what sits in a `Detail` folder: 61 models there are
ADT/WMO doodads (1184 MMDX references; `StranglePlant08/10`,
`StranglethornFern05`, `ElwynnRock1/2`) and ADTs place 36
`World\NoDXT\Detail` models directly. Native draws them with their authored
materials; StranglePlant10's alpha-key fronds by Stranglethorn's big trees
stay hard and opaque. Taken as clutter they were blended with depth written
in the solid pass, before what stands behind them, so the clear/sky colour
showed as a cyan rim round every frond. Evidence:
`_experiments/20261119T083411Z.foliage_alpha/` in the workspace.
Evidence: `_experiments/20261118T210330Z.ground_effects/` in the workspace.
Blended clutter writes depth, so overlapping tufts depend on draw order: a
faint blade fringe drawn first hides the blades behind it. M2Renderer draws
clutter after every other opaque model, far to near; grouped only by model,
the order changed with each change of the visible set and grass blinked while
the camera turned (Stranglethorn). M2 visibility is culled on the CPU against
the current frame's camera. The former GPU cull compute was read back two
frames late (frames in flight) and dropped small models entering view during
turns; its HiZ occlusion pyramid was never built. Evidence:
`_experiments/20261119T083457Z.clutter_flicker/` in the workspace.

## Doodad motion and silhouette

Placed doodads, banners, boats and ground clutter move only by their own keyed
bones: no shader wind, cloth sway, boat bob or player push-aside, whatever the name. `StranglethornTree02` and `BadlandsPalmTree02` sway their canopies from keyed
bones; `StranglethornRoot01`-`03`, Elwynn bushes and trees, the palm trunks and the
unkeyed banners (`dr_banner01` at the Temple of Telhamat) stand still in 2.4.3 and
here. Native grass tufts stand upright through a walking character's legs.
Nothing about collision, fade, cutouts or shadows is read from a model's name.
Collision is the authored collision triangles alone (`ElwynnBush01` has none and is
walked through; `ElwynnTreeMid01` has 12 round its trunk). A batch is cut out by its
material: alpha-key batches with texture alpha, and opaque batches whose texture
alpha is a silhouette (`alphaIsSilhouette`: DXT1 punch-through, e.g. the
`MullgoreThorn01`-`07` arches, which native cuts along the ragged edge). The shadow
pass casts each batch with the same coverage. Distance fade starts at one fraction
of the draw distance for every model except `disableAnimation` (chest) models.
Gotcha: the M2 draw distances themselves (`M2_MAX_RENDER_DISTANCE_*`, radius/12
factor) are WoWee constants, not measured against native.
Evidence: `_experiments/20261119T083245Z.stv_root_anim/` and
`_experiments/20261119T085643Z.doodad_motion/` in the workspace.

## Ground detail settings

Ground-detail settings preserve fractional internal percentages: native
`groundEffectDensity=24` maps to `groundclutter=56.25` through the CVar scale
150/64. Both login and world settings readers retain that fraction.
