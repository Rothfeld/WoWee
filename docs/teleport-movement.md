# Teleport movement and entity visibility

CMaNGOS TBC sends two different teleport packet layouts:

* `MSG_MOVE_TELEPORT`: packed GUID followed immediately by `MovementInfo`.
  This observer broadcast updates a remote entity and its render position
  immediately, without interpolation across the teleport distance.
* `MSG_MOVE_TELEPORT_ACK`: packed GUID, order counter, then `MovementInfo`.
  This request updates the local player and requires an acknowledgement.

In TBC `MovementInfo`, the one-byte secondary flags field precedes the
four-byte movement timestamp. See `Unit::SendTeleportPacket` and
`MovementInfo::Write` in CMaNGOS `src/game/Entities/Unit.cpp`.

Same-map teleports stream destination terrain without resetting entity render
instances. The server may retain nearby entities and send only field updates;
discarding their models would require CREATE packets that will not arrive.
Cross-map entry still uses the full world loader.

Reset the camera controller with `teleportTo`, including floor and fall state.
Assigning only its follow target leaves the previous ground height active and
can trigger void recovery back to the departure location during streaming.

## Teleports and map transfers

Native 2.4.3, measured on a private pair with `.go xyz`, `.tele`, `.appear`
and `.summon`: a short hop on the same map moves the player at once. A far
teleport on the same map (GM Island to Gadgetzan) shows no loading screen;
the old frame stays on screen until the destination is loaded, then the
loaded destination appears. A map change shows the loading screen. Native
sends MSG_MOVE_WORLDPORT_ACK only when its load is nearly done: the server
cannot find it for the whole loading screen, and a summon during that time
answers "(offline)".

WoWee re-centres terrain streaming on the destination of a same-map teleport
(`TerrainManager::streamFrom`, nearest tile first). It does not hold the old
frame: for about a second after a far hop the character can stand in a
partly streamed world. The worldport acknowledgement waits for the
destination terrain (start of warmup), and a world entry that arrives while a
load runs is deferred to the end of that load.

Gotcha: with `WOWEE_VIEW_SYNC` set, a camera "hold" request pins the camera,
and terrain streams around the camera, not the character. A request file
written before the client started is ignored; one written while it runs
holds until a `release`. A held camera looks like "the world stayed behind
after a teleport": the minimap and tooltips follow the character, the view
does not, and the own model is out of sight.
Evidence: `_experiments/20261118T210500Z.teleport_world/` in the workspace.

A same-map teleport (MSG_MOVE_TELEPORT_ACK) keeps spell effects and combat
state; only a map load or reconnect resets them. CMaNGOS sends a self-teleport
spell's SMSG_SPELL_GO just before the teleport: Blink 1953 (visual 263) plays
CastKit 267 (Magic_Cast_Hand, both hands), ImpactKit 3394
(blink_impact_chest at the chest) and InstantAreaKit 9159 (the same model at
the destination, TARGET_FLAG_DEST_LOCATION). Native 2.4.3 shows all three
around the character after the jump and nothing at the departure point, for
its own cast and for another player's. WoWee's world entry reset removed them
the moment the teleport arrived, so a player's own Blink showed nothing while
other players' Blinks looked right. Shadowstep's 36563 (Vanish_Cast_Base
cast and area kits at the arrival) went the same way. Evidence:
`_experiments/20261119T1520Z.blink_effects/` in the workspace.
