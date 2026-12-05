# Current map zone

World-map opening and updates use Renderer::getCurrentZoneId(). Inside a named WMO, the renderer resolves WMOAreaTable field 10 through AreaTable parent IDs. Groups without an area assignment inherit the root WMO assignment. Outdoors, terrain area resolution supplies the zone.

WMO display names alone do not establish area identity. Keep numeric area resolution alongside containment and use it for GetCurrentAreaId and GetCurrentZoneId. Server world-state zones can remain stale during local movement; do not feed those directly into the world map.

Validated with all 186 Ironforge WMO area assignments in extracted TBC data and live map opening/reopening in Mystic Ward. Artifacts: workspace `_experiments/20261116T085457.758223Z.map_current_wmo_zone/`.

## Building names and area membership

WMO area names use the root ID, placement name-set and authored group ID with
`WMOAreaTable.dbc`. A building can have area ID zero: Anvilmar is root 752,
name-set 1, with its building name on the group -1 row. That name overrides
`GetZoneText`; named group rows supply `GetSubZoneText`. An unnamed room in a
named building has an empty subzone. Original TBC FrameXML then displays the
building heading and territory subtitle.

Area membership follows the closest WMO surface below the player's feet,
including outdoor entrance stairs. Terrain above that surface takes precedence.
Indoor lighting and minimap containment remain separate: crossing from outdoor
stairs into the same building's indoor group must not replay the zone title.

## World map (FrameXML WorldMapFrame)

M opens FrameXML's WorldMapFrame (the world map element is handed over); the
ImGui map in `src/ui/map_window.cpp` is only the separate second-monitor
window. WorldMapFrame draws tiles, overlays, landmarks, highlight and party
markers itself; every answer it gets comes from
`rendering/world_map/MapNavigator` (all continents at once, DBC data),
not from the ImGui map's facade. Only the player arrow is drawn by the client
(2.4.3 creates it in code), at the position GetPlayerMapPosition answers,
28 units of the 1002-unit frame.

Native 2.4.3 answers, read through its own Lua API on a private pair:

- GetCurrentMapContinent: -1 cosmic, 0 world, 1 Kalimdor, 2 Eastern
  Kingdoms, 3 Outland. GetMapInfo is nil at world and cosmic level.
  SetMapZoom(c, z) with z past the zone list shows the continent.
- Landmarks: AreaPOI flag 4 on zone maps, 8 on continents, 16 on the world
  sheet, and only when the POI's area is explored (world-state POIs, flag
  128, when their world state is set). Zone-level landmarks answer texture 15,
  an empty POIIcons cell: they are hover names only. GetMapLandmarkInfo
  returns five values in TBC.
- UpdateMapHighlight: zone maps name the explored overlay under the cursor
  (its first area) or a neighbouring zone (by the continent ZMP); continents
  give the zone and its highlight art; the world sheet gives the continent
  rectangle from WorldMapContinent: x = 501 + 12*(column-32) + 16*offsetX
  (scale 0.75), the same for rows with 334. Numbers are 0, not nil, without art.
- ProcessMapClick: world -> continent, continent -> zone; zone maps do nothing.
- Inside an instance the map opens on the zone of its Map.dbc entrance
  (Karazhan -> Deadwind Pass) with no player arrow.

Gotchas: this client's "canonical" X/Y are the server's exchanged
(core::coords::serverToCanonical); the navigator uses the DBC convention (X
north), so bindings swap. Exploration differs per character: compare two
characters only after copying exploredZones between them.
Evidence: `_experiments/20261118T223042.worldmap_audit/`.

## World map ownership and comparison

Blizzard FrameXML draws the world map tiles, explored overlays, landmarks,
party/corpse textures, controls and hover highlights. The embedded renderer
supplies its player arrow without compositing another map or custom zone labels
above the interface. The separate map window retains its own renderer.
Weather draws behind interface widgets.

Top-level XML frames without a declared or inherited parent remain parentless.
This matters for DropDownList1: fullscreen ShowUIPanel hides UIParent, so
implicitly parenting dropdowns there makes an open dropdown invisible.

GetMapOverlayInfo exposes only overlays revealed by server exploration bits.
Continent hover resolves ZMP subareas through AreaTable's parent chain, including
coastal water without an exploration overlay. UpdateMapHighlight supplies the
zone's original highlight texture, cropped to its aspect ratio, and the
WorldMapArea rectangle projected into continent coordinates. Native 2.4.3 probe
at (0.52, 0.43) on Eastern Kingdoms returns Hinterlands with texture UV
(1, 0.6640625), dimensions (0.09449898, 0.09453761), and offset
(0.48469314, 0.35763493). Coastal (0.4057508, 0.6964856) resolves to Westfall.

TBC's 32-pixel font rasterization cap applies after effective UI scale.
Measurement and rendering use the same physical cap; ordinary small labels
still scale normally. The world-map player marker uses the 16-unit FrameXML
marker footprint and scales with the detail frame. It remains a textured quad;
native uses MinimapArrow.m2 plus an effect model, so full 3D/glow parity is not
established by the size correction.

Stock TBC has no automatic quest-giver/objective world-map pins. QuestHelper
adds them. The workspace original client has QuestHelper disabled and moved
outside Interface/AddOns; comparisons use that addon-free reference. NPC and
minimap quest markers remain separate from world-map quest pins.

Evidence: workspace experiment `20261115T094832.882389Z.world_map_completion`,
including paired zone/continent hover captures and native API probes.

Minimap terrain renders opaque. The custom ImGui panel opacity setting does not
fade its terrain; otherwise a saved `ui_opacity=65` leaks the world scene through
an otherwise opaque FrameXML minimap border.
