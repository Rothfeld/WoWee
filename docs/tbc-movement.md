# TBC movement and collision

## Floor contact, landing and idle transitions

Grounded creatures select the nearest reachable terrain, WMO or M2 floor.
Terrain corrections do not require a previous corrected render position; static
server spawn Z can differ from the ADT triangle. Structure corrections retain
continuity checks for overlapping floors. `WOWEE_CREATURE_GROUND_TRACE=<GUID>`
logs one creature's server position, support position and slope rotation each second;
a value below 2^32 is a creature entry (`=6487`, Arcanist Doan) and also logs the
facing inputs: UNIT_FIELD_TARGET, whether that unit is known, both positions,
moving, stand state and unit flags.

Looping Stand animations choose among authored M2 sequences using their frequency
weights and repetition bounds. The TBC wolf has four Stand sequences, all with
variationIndex zero; filtering on that field cannot identify its fidgets.
Selection happens at sequence boundaries and uses authored transition blend time.
One-shots draw their sequence by frequency as well: Murloc.m2 AttackUnarmed is
sequence 5 (a leap upright toward the target) or 8 (a low lunge); native 2.4.3
played each in two of four swings. Always taking the first-listed one made
every WoWee murloc swing the leap.

A creature given a new display (`.npc setmodel`, a VALUES display change) is
respawned with the new model but does not play Birth: Tree Disguise (16977,
AshenvaleTreeFalling01.m2, Birth grows bone 1 from 0.09) stands at full height
in native right after setmodel. A display whose CreatureDisplayInfo skin is
empty leaves its texture type 11-13 slots white: Riding Wyvern 20413 (display
19608) and Teron Gorefiend's mount (21263) are white in native, with their
type-0 parts textured. Evidence: `_experiments/20261119T0840Z.sweepfx_verify/`
in the workspace (`base/` is the unchanged build).

Airborne terrain contact compares feet against the terrain height at each end
of the movement segment. Comparing both endpoints against the destination floor
misses uphill landings and leaves jump momentum active after penetration recovery.
Regression target: `test_hill_climbing`.

Moving landings resolve directly to walk/run. Character rendering cross-fades
every change of animation using the destination sequence's authored blend time
(see [Missing animations and cross-fades](tbc-unit-animation.md#missing-animations-and-cross-fades)).
Outgoing one-shots clamp at their final frame during the blend; looping
sequences wrap. Stationary landings retain JumpEnd.

In the air the lower body keeps the direction it left the ground with until
landing. Native 2.4.3, own character and as seen by others: strafing right,
jump, switch to strafe left (or release, or add forward) mid-air, and the leg
twist stays on the takeoff side; on touching down it turns to the new keys over
about 0.2 s. A standing jump takes the direction of the first key pressed in
the air, which is also the drift direction. Local player: `CameraController`
aims `getTravelYaw` at the airborne momentum (`legsFollowTravel`); remote
players: `rendering::airborneLegDirection` latches the movement-flag
direction at takeoff. `build/bin/test_entity '[animation]'`. Evidence:
`_experiments/20261119T1040.jump_legs/` in the workspace.

Floor selection by height queries (`groundFollowedCharacter`) applies to the
movement modes that are not on foot; see "Walking and falling on foot" below.
Descending floor selection there excludes prop/structure candidates above
previous feet. A nearby log rim must not hide terrain crossed beneath it.

Authored M2 contact uses an upright beveled box. TBC build 8606's shape
constructor at `0x632650` supplies nine points: the sole, four corners at
`radius * 1.8493989706039429`, and four corners at collision height. Its flat
head and tapered foot both participate in contact. Radius/height use the scaled
M2 collision bounds; the dwarf's 0.30556/1.60660-yard dimensions agree with
CreatureModelData's width/height to file rounding.

Continuous separating-axis tests sweep that body against placed triangles,
including triangles classified as local floors. Native collision geometry stays
solid regardless of the name or local orientation of its model.

## Walking and falling on foot

`build/bin/test_body_mover` runs the rules below on made-up geometry.

On foot (not swimming, flying, hovering, seated, water walking or on a taxi)
`CameraController::moveBodyOnFoot`
moves that body among the triangles of terrain, WMOs and doodads alike, with
`walkBody` / `fallBody` from `include/rendering/body_mover.hpp`. It decides
position, grounding and step-up in one place; the floor queries of
`groundFollowedCharacter` serve only the other movement modes. The rules were
read off native per-frame positions (200 Hz reads of the native player
position) replayed against WoWee's own triangles for the same places:

- One step per frame with the whole frame's move (`kMaxPhysicsDelta` 50 ms),
  as long as that move is no longer than the body's radius: at run speed
  native moves a 16 to 36 ms frame in one piece, and whether it steps up
  depends on that whole move. A longer move (`.modify speed 5`: 1.16 yd a
  frame) is taken in equal parts no longer than the radius; native runs the
  Gorefiend's Vigil stairs in Black Temple both ways at that speed, 0.93 yd
  of rise or drop a frame.
- Walking: level when nothing is in the way. Otherwise lift by what is left of
  one yard over where the sole last stood on ground, carry the whole move,
  lower onto what is there. It is a step only if the lifted move meets nothing.
- A step from ground over a wall that stops the body's box (its upright part,
  from the lower corners 0.565 yd up) before anything meets the underside
  lifts by the move over the radius and lowers by no more than the move times
  the bevel. At run speed that leaves the body in the air above the nose of a
  step higher than its lower corners: it falls back down the nose and steps
  again from the floor, on the top eight frames after the first step where a
  walker lowered onto the nose was there in three (native at Dun Morogh
  -5164.4, 664.7, a riser of 0.654 yd; at speeds 0.3 and 0.5 the nose is
  within the lowering and native climbs it). Not for the parts of a move
  longer than the radius.
- Ground is a face up to 50 degrees under the body, whether the sole stands
  on it or the bevel hangs on its edge (native rides the nose of the
  Northshire Abbey steps down that way).
- A step that does not put the sole on ground (it ends on a steeper face, or
  hung on an edge) is taken only when repeating the same move from there does,
  within the yard. On a steeper face the body is perched, and next frame steps
  on or falls.
- A slope the sole itself rests on (a face that is not ground, flatter than
  the underside's 61.6 degrees) is no perch: the body walks on from it
  wherever its move carries it - native walks down the 52.7 degree side of an
  Undercity barrel a whole move a frame - and falls from it only where it is
  carried nowhere (no key, or the whole move refused).
- Up ground of the terrain between its steep faces (a gully) the move itself
  is stopped by such a face only where a lower corner of the box meets it
  within the move, that corner is the foremost one along the move, and the
  sole stands within the body's radius of the face's plane; and the move may
  end hung by the bevel on an edge of the terrain's ground, from where it is
  turned by the face a corner meets as for a body on its sole. Native walks
  8.1 to 8.8 yd up an Eastern Plaguelands gully (2679.98, -4976.53) at speeds
  0.5 to 1.25, a whole move and one or two moves along the 65 degree face on
  its right in turn; WoWee stood still or bobbed 2.2 yd in. Faces of
  buildings and objects stop a walk up as before: any corner, at any distance
  within the move, and no hold on a ledge's nose that leads nowhere.
- A step refused, the move is replaced by its part along the refusing face
  and tried from the same place, without first closing the gap to the face;
  refused again, by its part along both faces; in a corner the body stays.
- A step refused because it would end on a hold that leads nowhere (hung on
  an edge, or on a steep face), with no wall in the way of the body's box
  within the move, is walked over the ground up to what the body meets there
  that is not ground - when that belongs to a building or an object - and the
  rest of the move is turned from there. At a kerb with a wall 0.15 yd behind
  its nose (Stormwind -8774.14, 832.54) native takes the part of its move up
  to the nose (8 runs of 8, the wall beyond the move) and is turned along the
  wall from where it stands once the wall is within the move (16 runs of 16);
  WoWee, turned along the kerb's riser from where it stood, crept the other
  way in half of the arrival phases. Sliding 0.19 yd off the 53 degree skirt
  of the Orgrimmar wall past the end of its 77 degree section native goes up
  to the skirt in that frame (9 recorded runs). Toward a steep face of the
  terrain it is turned from where it stands (Valley of Trials, 5 recorded
  runs). `kerbscan.py` in
  `_experiments/20261124T202000Z.movement_collision_parity_round24/`.
- After a level move the body is lowered up to a yard onto ground; held up by
  a steep face instead, it is lowered as a fall would, turned aside by it.
  With no ground there it falls, at the velocity it actually had that frame.
- Triangles are solid from their front only, the side their winding faces
  (WMO and M2 collision triangles are wound outward; terrain is turned up).
  A body moving with a triangle's normal passes it. A triangle the body
  already stands in by more than the contact skin (1.4 mm) still carries it -
  the downward part of a move is stopped - and is otherwise not there.
- Falling: horizontal move and drop are swept together; ground ends the fall,
  under the sole or caught by the bevel (native gets onto the Northshire
  fence hull, 1.60 to 1.65 yd, with a 1.64 yd jump); any other face turns the
  body aside horizontally and leaves the drop alone.
- The bevel catches the body on the edge of ground only where the sole is
  within 0.0832 yd of standing over that ground (`kEdgeCatch`; native: caught
  at 0.0829, not at 0.0834). That is what gets a jump pressed against a wall
  onto a ledge a little above the jump's top: up to 0.154 yd above it where
  the wall runs along a world axis (the body's box is square to the axes),
  0.125 yd at 16 degrees off, 0.11 yd at 37 to 45 degrees - and only in a
  frame that goes down and begins with the body touching the edge that near
  (at the Undercity ledge, 0.12 yd above the top at 16 degrees: a frame that
  begins within 17 ms of the top), so it depends on the frame rate. Further
  from the edge the edge turns the fall and the drop pushes the body back
  off.
- Wedged between faces that are not ground the body is held as on a perch (on
  the ground for the controller): its fall starts over each frame, and the
  keys' move is taken from there when it steps on. Left a fall, it kept
  falling in place with the keys ignored (the Undercity barrel gap, 1578.43,
  182.30).
- Where an edge crosses an edge of the underside (from the sole to a lower
  corner) the drop pushes the body off along both sides of the underside that
  meet there: (d / bevel, d / bevel) for a drop of d, 45 degrees from the
  axes whatever way the edge runs. The level part of the move slides along
  the edge.
- A fall that lands part way through a frame walks the rest of the frame with
  the move the keys ask for on the ground (`bodyGroundVelocity_`), whatever
  level velocity the fall had left.
- Turned aside while rising, the body keeps its level velocity whole: a jump
  pressed against a fence slides along it and goes over once its sole is
  above it. Falling it keeps what the faces leave.

Gotchas:

- `moveBodyOnFoot` first stands a body found inside ground within a step
  above its feet on that ground: server and teleport heights are not this
  client's triangles to the millimetre, and a floor can stream in over a body
  already set down on the terrain under it. Sunk deeper it stays at that
  depth, carried by the floor it is in.
- A body lifted to be lowered (for a step, or for the check above) is not
  carried by triangles it overlaps at the lifted height (`lowerBody`'s
  `fromLifted`): a head lifted into the single-sided floor of the storey above
  would otherwise be stood up there.
- While gravity is held off after a world entry or teleport
  (`gravitySuspendTimer_`) and over terrain not yet streamed in, the mover
  still runs: the fall is already out of the move, the buildings that have
  arrived are solid, and the body is stood on ground as soon as there is some
  within a step below.
- Single-sided sheets (the coral around the Karabor Sewers rock at Black
  Temple 346.8, 816.5): a walker steps over such a sheet's edge and comes down
  through its back, native and WoWee alike. Native is then turned aside by
  the sheet it is astride (one frame without horizontal move, a second of
  sliding off sideways, then on around the rock); WoWee walks on, over the
  rock. Solid from both sides, as triangles were before, the body rested on
  the sheet's back, wedged against the rock, falling without end.
- The collision floor has gaps native does not fall through: inside the
  rubble block at Black Temple (347.5, 815.7) there is no triangle under the
  block's own steep face. A body in such a face hangs there, as native does.
- Perched counts as grounded for animation, jumping and movement flags
  (`bodyPerched_` only decides step-or-fall); a walker on a steep bump would
  otherwise flicker into the falling state.
- Native steps onto some holds this refuses: the 74.6 degree sides of the
  Exodar table DR_TABLE_MEDIUM_01 and a Northshire Abbey pillar base, where it
  hops up to a yard, hangs or falls back. It refuses others of every slope
  measured (55 to 84 degrees: tree hull, rock face, leaning wall). What tells
  them apart natively is not established; "leads to ground" matches the plank
  ramp bump, tree, rock face, fence and walls and gives a slide at the table.
- Running at the Orgrimmar wall at five times run speed, native ends the
  frame that reaches the wall exactly one yard up it and hangs there, when it
  had more than about half a yard of free run in that frame; arriving within
  0.07 yd it slides as at run speed. With the Exodar table (steps when a
  face is met after 0.15 yd or more of free run in the frame, slides when met
  within 0.12) this is the best lead on native's step rule: a full-yard lift
  is taken on arrival, not from standing contact. Not built; WoWee slides.
- Along the foot of the Orgrimmar wall's 77 degree section native slides at
  about three quarters of the speed the projection gives.
- Under a low overhang (leaning trunk at Orgrimmar 1823.7, -4235.4) native
  stops dead; WoWee slides along the underside and gets through.
- The hop at a step is native's: 0.33 yd up, about 0.2 s in the air, a
  landing packet. `tests/test_body_mover.cpp`'s `Walker` takes a frame as
  `moveBodyOnFootOnce` does; a test that drives `walkBody` / `fallBody` with
  the key's run as the air move of every frame hides what a fall does to
  its level velocity (it hid a jump that could not get onto a ledge it
  touched).
- Let go on a slope the sole rests on (a face that is not ground), the body
  falls with the velocity it had, as one that walks off an edge: native on the
  52.7 degree side of an Undercity barrel goes on its run a frame and drops
  0.0111, 0.0322, 0.0532 yd (15 runs of 16;
  `CameraController::moveFollowedCharacter`).
- Over the Undercity barrels (1578, 183) WoWee still ends on the floor where
  its two frames on a barrel's side take it more than a yard under the ledge
  (about 1 run in 10): native steps over the ledge's wall from the edge of
  the barrel's top, is left in the air, falls back with no level velocity and
  steps up again; WoWee counts the yard from the lowest point reached,
  takes that step only standing by its sole, and keeps its slide along the
  ledge's edge as it falls. Not solved; measurements in
  `_experiments/20261124T160500Z.movement_collision_parity_round22/`.
- In that gully 4 native frames of 16 runs take the whole move with the
  sole 0.19 to 0.25 yd from a steep face the foremost corner meets (WoWee
  turns); and a body a teleport sets inside objects (Orgrimmar 1979.69,
  -4805.06, 56.85, between two leaning beams) walks out along three headings
  of twelve on native and along none on WoWee. Not solved; measurements in
  `_experiments/20261124T183500Z.movement_collision_parity_round23/`.
- Native frames longer than 36 ms were not measured (typing into the native
  client at 10 frames per second failed); WoWee splits frames over 50 ms.

Workspace evidence and the replay tool (`sim.cpp`, native frames, triangle
dumps): `_experiments/20261123T182500Z.movement_collision_parity/` and the
later `*.movement_collision_parity_*` folders beside it (the latest holds the
current tools and the lists of what still differs).
`WOWEE_BODY_DUMP=/path/prefix` makes the client write the collision triangles
around the character to `/path/prefix.tris` whenever `/path/prefix.request`
(one number, the half-extent in yards) appears.

`test_collision_geometry` covers fast thin-wall crossings in both directions,
ceiling winding, and sustained contact with an overhang without downward drift.

Paired movement tests must wait for teleport acknowledgement and world entry.
Use established movement or obstacle contact before jump input; simultaneous
start/jump events produced different native outcomes across runs. A blocked
jump alone is insufficient evidence: compare valid climbs and landings too.

Outgoing movement packets are stamped with the instant their position belongs
to: a frame's physics integrates up to the instant that frame began
(MovementHandler::beginFrame), so the state synced in the next frame carries
the previous frame's start time. Heartbeats go out exactly 500 ms after the
previous movement packet of any opcode, with the position interpolated between
the two physics samples around that instant; none while standing or only
turning. Measured on native 2.4.3: 7.00 yards per 500 ms running, 4.50
backpedalling, no idle or turn-in-place heartbeats. Stamping send time instead
made observers see speeds from 3.9 to 8.2 yards/s at 17 fps and far worse during
frame hitches. A direction released in the air keeps its flag with
PENDING_STOP 0x4000 / PENDING_STRAFE_STOP 0x8000 until FALL_LAND (native STOP
0x5001, FALL_LAND 0x0). FALL_LAND carries the whole fall time and later packets
keep it, as native does. FALL_LAND is stamped at the touchdown substep and
place within the frame. A running jump keeps its takeoff velocity to the
landing whether keys are held or released. After a standing jump (packet
horizontal speed 0) the first direction pressed in the air drifts the
character at 2.50 yards/s that way until landing, held or released; later
keys leave it (native, run and walk mode). Walk/run toggles send
MSG_MOVE_SET_WALK_MODE / SET_RUN_MODE (flag 0x100) when they happen, moving or
not. Keyboard turning starts from the character's facing, not the camera yaw,
and no SET_FACING follows STOP_TURN. `stream_stats.py` in
`_experiments/20261118T0800.movesend/` prints rates from a debug log.

Knockback, root and control (native 2.4.3 on a private pair, `kb.py` in
`_experiments/20261124T202000Z.movement_collision_parity_round24/` and
`_experiments/20261124T231500Z.movement_collision_parity_round25/`):

- A knockback (SMSG_MOVE_KNOCK_BACK) is airborne momentum like a running
  jump's: its level speed is kept whole to the landing (native: 20.0 and 15.0
  yd/s over flights of 2.0 to 2.6 s), keys do not steer it, and its packets
  say 0x5001 - falling, forward, pending stop - until MSG_MOVE_FALL_LAND with
  flags 0. The landing is reported however short the flight.
- The flight is counted from the acknowledgement: it carries the position and
  the instant the flight starts from, the heartbeats follow it 500, 1000,
  1500 ms on and lie on the arc for those fall times (native: 9.99 yd along at
  fall time 500 with 20 yd/s). Orders are therefore taken up by the frame
  loop after it has recorded the body's physics state
  (`Application::applyServerMovementState`), not while packets are handled:
  at that point the recorded state is still the frame before's.
- A landing packet names the instant and the place the fall met the ground,
  not the end of the frame: native's standing jump lands with fall time 825
  (2 x 7.9555 / 19.2911 s) whatever the frames, and a knockback lands on its
  arc. `fallBody` says when in the frame it touched down
  (`BodyMove::landedAfter`, `landedAt`). From the touchdown on the body moves
  as the keys ask; the flight's level velocity ends there (native knocked back
  at 20 yd/s stops where it comes down, part way through its last frame).
- If the server took control in the tick of the knockback
  (SMSG_CLIENT_CONTROL_UPDATE allow=0: Fear, Blind, a charm) the knockback is
  acknowledged with the flags the body had and is not flown; native stays on
  the ground and walks the server's splines (Fear and Blind 3 runs of 3;
  Incite Chaos' charm 33684, the user's case, 5 of 5).
- Losing control ends a fall of the body's own. No stop is sent for a body
  that stood (native sends no movement packet then); a held key is stopped by
  the controller. When control comes back and the server's last spline has
  ended, the body falls and lands: a heartbeat with the falling flag
  (MSG_MOVE_STOP instead where control came back while a spline was moving
  it), then MSG_MOVE_FALL_LAND with flags 0, the same timestamp and fall time
  0 (native: 10 runs of 10). An unroot is answered the same way: the
  acknowledgement says falling, the landing of the same instant follows
  (native: 22 of 22). In the air the landing comes when the body lands.
- A remote mover's MSG_MOVE_KNOCK_BACK is flown only when its flags say
  falling.
- CMaNGOS drops a held player's movement packets while its server spline runs
  (`WorldSession::ProcessMovementInfo`: `movespline->Finalized()`), so what a
  client sends at the loss of control, or when control returns mid-spline, is
  mostly not relayed to observers.
- Not measured on native: what it sends at the loss of control while a key is
  held, a knockback with level speed 0, what a native observer draws for a
  knockback acknowledged without the falling flag, and the same while
  swimming, flying or mounted.

Water-jump packets use the ballistic clock, excluding time spent swimming.
Takeoff resets that clock; heartbeat position and fallTime describe the same
completed physics sample. START_SWIM reports the current water-contact position
and ends the arc. JUMP already clears swimming, so it needs no STOP_SWIM packet.
The camera compares swimming against the reported network state, which can reset
at login or teleport without a physical water transition.

Captured TBC stationary water jumps advertise a 9.09675 yards/s upward launch
(negative on the wire) and 4.72222 yards/s horizontal speed despite having no
directional movement flags. Preserve the mode speed field; directional flags
determine horizontal travel. Validate outgoing jumps on a native observer as well
as checking packet trajectories. A server session still marked teleporting drops
movement packets even while local physics and outgoing client logs look valid.

A liquid's bed is the highest floor below the swimmer's probe height (feet + 2
yd, as the WMO floor query), and heightfield over a swimmer who is already
under it is a ceiling, not a shore that stops swimming
(`rendering/swim_wall.hpp`, `build/bin/test_swim_wall`). Ahn'Qiraj's desert
lies 300 yd over C'Thun's stomach (server GroundZ 204.8, slime surface -98.0,
bed -106.6): taken as the bed it left WoWee walking on the bottom of the acid,
taken as a shore it froze a swimmer in place; native swims there (`.gps`:
liquid type flags 4 slime, status 4 in water). Evidence:
`_experiments/20261118T1800Z.cthun_beams/` (stomach-00.jpg, acid*-00.jpg).
Open: native draws that acid dark green and nearly opaque from above, WoWee
bright green.

## Patrol interpolation

TBC `SMSG_MONSTER_MOVE` intermediate points must reach entity interpolation.
Ground routes follow linear segments; facing follows each segment. Discarding
those points turns an obstacle-avoiding patrol into a straight line. Stand
variation blends sample the outgoing final pose, rather than restarting it.

## Camera views, zoom floor and contact

SetView(1-5) as build 8606: 0 yd/0 deg (first person), 5.55/-10, 5.55/-20,
13.88/-30, 13.88/-10, camera put back behind the character. NextView (End)
and PrevView (Home) step 1-5 without wrapping; SaveView keeps the current
distance and pitch; ResetView of the current view applies it. SETVIEW,
SAVEVIEW and RESETVIEW are unbound by default. Zoom runs to 0 yd. The camera
stops 0.111 yd short of the surface its ray hits, along the ray, at any
incidence (Shattrath Terrace wall, offline raycast of native camera rays).
WMO triangles flagged MOPY 0x02 do not stop the camera; every other WMO
triangle does (detail, rendered or hull, from either side), and so does M2
collision geometry (Black Temple: golden statue, banner pole, tapestry).
Contact hold: once any obstacle (terrain, floor, wall) stops the camera while
it is below the pivot, pitching up further keeps the camera in place and turns
only the view; pitching below that orbit pitch moves it again (native Elwynn:
orbit held at 5.5 deg, view to 42; Terrace wall: slid along the ray to orbit
-1, held at +2 with the camera 1.65 yd above the feet). Mouse-look turns
cameraYawMoveSpeed/800 deg of yaw and cameraPitchMoveSpeed/600 of pitch per
pixel (defaults 180 and 90: 0.225 and 0.15, equal at 1280x720 and 800x600).
SetCVar keeps 0.1 to 360 for either (a leading number, "200x" is 200) and
keeps the old value otherwise. Interface -> WoWee -> Camera -> Mouse Look Speed
is the game's own slider: 90 to 270 by 10, writing cameraPitchMoveSpeed at
half. mouseSpeed (Mouse Sensitivity, 0.5 to 1.5) is the cursor's speed in the
original; it changes neither mouse-look nor, on Wine, the cursor, and this
client reads it nowhere. Gotcha: cvars.cfg without `wowee_cvarsversion=1` was
written when all three held this client's own 0.05-1 sensitivity; loading it
drops them to the defaults. settings.cfg `mouse_sensitivity` is ignored.

## Following another character

`/follow Graulberto` resolves a nearby character by name without changing the
selected target. `FollowUnit("target")` and party unit tokens use the same path.
The graphical camera controller owns movement, collision and movement packets;
the headless direct-position driver runs only without that controller. Follow
uses render-space facing, stops within three yards and resumes when the target
moves away. Forward/backward, strafe and turn input cancel follow. Follow does
not latch the independent autorun toggle.

## Confused, feared or charmed

`SMSG_CLIENT_CONTROL_UPDATE` with allowMove 0 hands the character to the
server. Movement keys, jump, autorun and mouse steering stop moving or turning
it; the mouse still orbits the camera. CMaNGOS then walks it with
`SMSG_MONSTER_MOVE` splines for the player's own guid. The character's ground
position and facing follow that spline; height comes from the normal floor
physics. No movement packet or heartbeat is sent until control returns. Gotcha:
the spline's Runmode bit is set on every packet (CMaNGOS PacketBuilder), so it
says nothing about gait. Gait comes from spline speed, which is the walk speed
(confuse) or run speed (fear). Charm uses the same path but was not checked
live.
While the server moves the character, CMaNGOS sends root changes as
`SMSG_SPLINE_MOVE_ROOT`/`UNROOT` for the player's own guid (no ack) instead of
`SMSG_FORCE_MOVE_(UN)ROOT`. Big Bad Wolf (Karazhan) stuns with Wide Swipe
30761 and fears with Terrifying Howl 30752; a stun ending during the fear
arrives as a spline unroot. Ignored, it left the character rooted after the
fear (39 s on pair 5) and standing still while the fear moved it. For other
units the ROOT bit is retained with their other spline-synthesised flags;
nothing draws differently from it yet.

## Patrol restoration and learned forms

`build/bin/test_input_integration '[tbc-patrol],[learned-forms]'` checks patrol
restoration from create packets and the learned-spell stance-bar refresh.
TBC create splines contain padded control points, elapsed time, and total
travel time. Discarding them leaves moving NPCs at their initial position until
the next segment. Single-segment updates start at the position in their packet.

## Remote movement and jump packets

Online player and remote mount positions copy Entity's evaluated position each
frame. Movement packet callbacks do not also schedule CharacterRenderer motion:
that second interpolation competes with the per-frame sync and repeatedly
restarts movement. Remote movement packet logs include timestamp, flags,
interpolation duration and position for diagnosing packet-cadence stalls.

Remote ground players integrate movement flags at the speeds supplied by their
server movement blocks and speed updates. Heartbeats correct position over
100 ms; they do not define spline destinations or stop the locomotion clock.
Stopping a turn/strafe uses the remaining movement flags, so forward movement
continues when another input ends. Prediction expires after two seconds without
packets, preserving the last rendered position. Explicit position/spline changes
cancel prediction. Swimming and transported movement retain separate packet
interpolation. TBC MSG_MOVE_SET_*_SPEED broadcasts use packed
GUIDs (CMaNGOS MovementHandler.cpp, HandleForceSpeedChangeAck).
Regression coverage: test_entity continuous motion, correction, stop and timeout.
Live evidence: workspace 20261115T134433.233751Z.remote_prediction_strafe,
210 paired frames at 30 fps; tracked moving segments have no stationary frames.

Remote player rendering retains the full masked movement flags. Ground legs
rotate onto the travel axis; backpedal faces opposite travel and selects M2
WalkBackwards (13). Torso counter-rotation retains gameplay facing. Forward/back
transitions change animation even when movement never stops; strafe direction
changes retain the locomotion cycle. Instance playback uses actual movement
speed, authored movingSpeed magnitude and model scale, including remote mounts.
Directional state is removed with the instance. Regression coverage includes
left/right, forward/backward diagonals, backpedal and idle pose reset in test_entity.
Paired native/remote clips and unobscured avatar crops: workspace experiment
20261115T134821.271647Z.remote_directional_animation.

Remote player jumps integrate horizontal launch velocity and vertical gravity
between movement packets. TBC MovementInfo has FALLING=0x1000, followed by
fallTime and downward-positive zspeed, cosine, sine, horizontal speed. Native
2.4.3 takeoff sends zspeed=-7.95555; heartbeat fallTime measures milliseconds
since takeoff. Gravity is 19.29110527038574, terminal speed 60.148003, matching
CMaNGOS Movement/util.cpp. Heartbeats correct the current arc without restarting
it. Airborne players bypass floor projection. Remote render state explicitly
advances JumpStart -> Jump and JumpEnd -> idle/locomotion: CharacterRenderer
holds these one-shot end poses until their owning state machine advances them.
Regression tests cover stationary flight, heartbeat continuity, horizontal
momentum, descent below takeoff height, landing and explicit position resets.
Matched-camera stationary/running jump and landing evidence: workspace experiment
20261115T135427.190485Z.remote_jump; final paired footage
20261115T140204.621244Z.remote_jump_verified. Mounted jumps were not exercised.

Outgoing TBC jump packets use FALLING=0x1000 and a 45-byte untransported
MovementInfo payload (29 bytes after landing). Internal upward-positive launch
speed is negated for the TBC wire; cosine precedes sine. Launch heading includes
strafe/backpedal direction in server coordinates and uses server movement speeds.
The physics step emits a successful-takeoff event; checking grounded after
physics loses the jump opcode. Third-person physics consumes the full frame in
steps no longer than 50 ms, with constant-acceleration vertical displacement.
Airborne heartbeats sample position and airborne elapsed time from the same
completed physics frame before network update; landing packets use the grounded
position immediately. This keeps
fallTime, position and native prediction consistent across frame boundaries.
Packet regression: test_prewotlk_build_packets. Native observer recordings and
frame measurements: workspace experiment 20261115T140724.449882Z.outgoing_jump.
