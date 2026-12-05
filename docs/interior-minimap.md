# Interior minimaps

Authored WMO room tiles use two pixels per local yard. Tile padding extends from
the group's minimum bounds; it must not be stretched across the room bounds.

All authored indoor room tiles participate in the map. Height orders overlapping
tiles, with the closest vertical layer drawn last; it does not remove rooms.
Testing the player's exact Z excludes lower corridor tiles while standing on
entrance stairs. The Stockades entrance is a useful regression location: its
cross corridor and cells must remain visible at wide zoom.

Blizzard FrameXML owns the compass marker and difficulty presentation. Do not hide
`MinimapNorthTag` or draw an additional difficulty label over its minimap.

Territory color comes from `GetZonePVPInfo`. The renderer emits
`ZONE_CHANGED_NEW_AREA` when its resolved zone changes: destination geometry may
become available after the server packet's zone event. WMO-only maps must update
this state even when the current group has no AreaTable assignment.

WMO-only instances use Map.dbc's linked zone when geometry supplies no area.
TBC's `Map.LinkedZone` column is 27. Keep the extracted runtime
`expansions/tbc/dbc_layouts.json` synchronized with the shipped layout when
adding columns. A fresh Stockades login must resolve zone 717 without first
crossing the entrance; territory color must not depend on a world-state packet.

For validation, compare equal positions and zoom levels, then cross an instance
boundary. Keep room layout, scale, player marker, compass, title, and party portrait
in the review; matching one widget does not validate the whole frame.

## Tile coordinates

Interior minimaps use the authored WMO tiles in `md5translate.trs`, at two pixels
per local yard. Group filenames use the original group index, including empty
groups omitted from rendering. Match minimap zoom before comparing screenshots;
indoor and outdoor zoom levels have different radii.

## Indoor selection and terrain holes

`scene_pick.hpp` tests terrain surface crossings, not the solid volume beneath
outdoor height samples. Terrain holes break the crossing interval. A camera in
Anvilmar can see NPCs beneath adjacent outdoor terrain without crossing any
rendered terrain surface. WMO walls and foreground M2 geometry still occlude. Cursor rays test the
retained, skinned M2 render triangles, so gaps between candelabra branches
remain clickable. Transparent/additive effect batches do not occlude these
rays. Body and camera collision use their collision meshes.
Click diagnostics in `scene_pick.cpp` identify mesh misses and WMO/M2/terrain
rejection; hover does not emit these logs. Run `build/bin/test_scene_pick` for
selection ordering and terrain-hole regression checks.

## Sunwell Plateau entrance (WMO groups, minimap tiles, rain)

Map 530 at 12574.1, -6774.81, 15.09 (game_tele `SunwellPlateau`), facing west into
`world\wmo\dungeon\qt_sunwell_facades\sunwell_raid_facade.wmo`, compared on a private pair:

- Every WMO group is drawn at every distance; portals alone choose what a camera sees.
  2.4.3 has no distance-only groups. Group 40 "entryfacade" (outdoor, 2406 vertices) is the
  bright arch around the portal; with it missing, the dark outer walls of the indoor portal
  hall (groups 38/39, 0x2000) and the `instanceportal_green.m2` haze showed as a black box
  with a hard-edged green volume. Same model family: `sunwell.wmo` group 39, Shadowfang's
  "towerfacade01", Dire Maul's "facadesatyr", Silvermoon's 0x10000 groups, Stormwind's
  unreachable cathedral copies (checked against native from Cathedral Square and inside the
  cathedral: no overlapping shell; unreachable groups are culled by portals).
- `md5translate.trs` keys use two-digit tile indices (`Expansion01\map44_08`). Any tile with
  an index below 10 (all of Isle of Quel'Danas) needs the padding or it has no minimap.
- Weather particles and weather sound stop only when the camera is in an indoor (0x2000)
  group. The entrance lies inside the box of the facade's outdoor groups (group 53 spans the
  whole model), and the zone's server rain (zone 4080, SMSG_WEATHER state 4) falls there natively.
  Rain there is drawn as everywhere else (see Rain, snow and mist below).
