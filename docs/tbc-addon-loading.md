# TBC Lua and addon loading

## TBC Lua answer conventions and protected functions

On a TBC login `applyApiConventions` (src/addons/expansion_api_surface.cpp)
wraps measured globals and widget methods: 1/nil instead of true/false
(UnitExists, IsShown, ...), 2.4.3 result counts (UnitClass 2, UnitPowerType 1,
GetQuestLogTitle 8, ...), and refusal of 33 protected functions (TargetUnit,
CastSpellByName, UseAction, ...) from insecure code with
MACRO_ACTION_FORBIDDEN / ADDON_ACTION_FORBIDDEN. Insecure means a Lua frame on
the stack from a RunScript or /run chunk or from a file of an AddOn whose name
starts with neither Blizzard_ nor Wowee. Gotcha: compare answers by truth, not
with `== true`/`== false`; FrameXML compares `IsShown() ~= UnitExists(...)`,
so a function and a widget method must answer in the same kind. Combat-only
restrictions (ADDON_ACTION_BLOCKED) and data taint are not modelled.
Evidence and probe addon: `_experiments/20261118T010104Z.lua_conventions`
in the workspace.

## AddOn loading as 2.4.3 does it

Measured on build 8606 with twenty 2.4.3-era addons (Recount, Omen, PitBull,
X-Perl, Titan Panel, Prat, Bagnon, DBM, BigWigs, QuestHelper, ...):

- Folder-name order without regard to case; each addon after its required
  dependencies (`## Dependencies`, `## RequiredDeps`, `## Dep*`, a
  load-on-demand one included) and its present optional ones. A missing or
  disabled required dependency is DEP_MISSING / DEP_DISABLED.
- With checkAddonVersion "1" (default) only `## Interface: 20400` loads:
  20300/30000 are INTERFACE_VERSION, no Interface line is INCOMPATIBLE.
  Blizzard_* are exempt.
- ADDON_LOADED fires even when one of the addon's files raised.
- XML `<Script file>`/`<Include file>` run where they stand in the document
  (`__WoweeXmlStep`), not before the frames. UTF-8 byte order marks in .toc and
  XML are skipped. `$Parent` is `$parent`.
- IsLoggedIn() is nil while addon files run and 1 from PLAYER_LOGIN on; /reload
  sends PLAYER_LEAVING_WORLD and PLAYER_LOGOUT first. UIParent is screen-sized
  while addons load.
- No built-in LibStub or CallbackHandler (the addons bring their own);
  collectgarbage and the `bit` library exist.
- The frame references this client keeps per frame (parent, tooltip owner,
  font string, bar fill, scroll child) live in `__WoweePriv(frame)`, not in
  the frame's table: PitBull resets every frame-valued field of its unit
  frames and collapsed UIParent when they were plain fields. A frame's
  table still carries `__scripts` and a few other `__` fields.

- Every script error (handlers, slash commands, bindings, file bodies,
  files that do not compile, /script) goes to the function seterrorhandler
  installed; OnLoad errors do not stop the rest of the XML file.
- A frame with no parent is level 0; CreateFrame without a parent has none.
  A frame with no anchors, or anchored to one without a position, answers
  nil for GetLeft/GetCenter/GetRect and is not drawn; drawing does not depend
  on the parent being drawn (Titan's plugin buttons sit in an unanchored
  container and draw).
- Frame and region tables hold only `[0]` (the widget id) and what the addon
  stores; region methods live in a per-kind metatable with exactly 2.4.3's
  44 Texture / 58 FontString methods on a TBC interface. Internal frame
  references are in `__WoweePriv(frame)`.
- `$parent` names the nearest named frame up from the owner; at the top of a
  file it is the frame `parent=` names.
- Addons never toggled follow `## DefaultState`; disabled addons are listed
  with reason DISABLED. Blizzard_* addons are listed by GetAddOnInfo here and
  not on 2.4.3 (open difference).

Gotcha: a GM-mode character (`.gm on`) has faction template 35, so
UnitFactionGroup("player") is nil on both clients and AceDB-3.0 fails to load.
Evidence, sources and per-addon table: `_experiments/20261119T093431Z.tbc_addons`
in the workspace.
