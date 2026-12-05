# TBC widget layout and text

## Texture desaturation and font outlines

Interface textures honor `SetDesaturated` using a separate grayscale texture
variant; atlas UVs and alpha stay unchanged. `GameTooltip:SetText("")` hides
the tooltip, while `AddLine("")` remains a valid spacer.
Outlined interface font strings follow 2.4.3's width and pen inset rules
(`NativeTextMeasure::outlinePixels`, `outlinePixelsForFlag`): `OUTLINE` adds
4 px to the final glyph extent and insets the drawn pen by +1 px, while
`THICKOUTLINE` adds 8 px to the final glyph extent, +1 px per outlined glyph
advance, and +2 px pen inset; `THICKOUTLINE` also fills the 1 px outline ring
so thin digits such as action button hotkeys have no hollow gap. Evidence:
`_experiments/20261120T122707.241094Z.action_button_hotkeys/` in the workspace.

## Unit tooltip level and loot lines

The level line is built from GlobalStrings as 2.4.3 draws it: players
`TOOLTIP_UNIT_LEVEL_RACE_CLASS_TYPE` ("Level 60 Human Rogue (Player)"),
creatures `TOOLTIP_UNIT_LEVEL_CLASS[_TYPE]` with the creature type and ELITE
for rank 1 and rare elite 2, BOSS for rank 3 ("Level 55 Humanoid (Elite)",
"Level ?? Demon (Boss)"; UnitLevel answers -1 for rank 3), nothing for rare
(rank 4: "Level 54 Humanoid"). A corpse puts CORPSE in the type's place and
keeps the classification ("Level 55 Corpse (Elite)", "Level ?? Corpse
(Boss)"). The creature type appears only when the player is not a friend
of the unit (`UnitIsFriend("player", unit)`, player's reaction better than
neutral): a faction with a standing counts as a friend at any standing short
of at war. Native: Gadgetzan Bruiser and Quinn at Neutral show "Level 67" /
"Level 35", Katrina Turner (friendly template) "Level 70", Kurenai at
Unfriendly no type; Wastewander Bandit "Level 41 Humanoid", neutral wildlife
"Level 9 Beast", Bloodsail at Hated "Level ?? Humanoid". `UnitCreatureType`
still answers Humanoid for all of them; the rule is in the tooltip. Corpses
keep CORPSE either way. Evidence:
`_experiments/20261118T195000Z.unit_creature_type/`. Type 10
(CREATURE_TYPE_NOT_SPECIFIED, "Not specified") is never in the level line,
though `UnitCreatureType` answers "Not specified": Hakkar "Level ?? (Boss)",
Green Sludge and Hakkari Minion "Level 46". A creature of type 0 (Furbolg,
Rankist) answers nil and has no type either. CreatureType.dbc's last column
does not mark this (1 for Critter, Non-combat Pet, Gas Cloud; 0 for Not
specified). All other types are named for non-friends: "Level 1 Critter",
"Level 11 Mechanical", "Level 69 Totem", "Level 60 Gas Cloud", and wild
Non-combat Pets "Level 1 Non-combat Pet" (Cockroach, Orcish Orphan); an own
companion is a friend ("Level 1"). Evidence:
`_experiments/20261118T225800Z.type_not_specified/`. In a group, a corpse's tooltip adds "Master Looter: <name>" under
master loot and "Loot: <name>" (LOOT, MASTER_LOOTER) from SMSG_LOOT_LIST
(corpse guid, packed master, packed current looter). Group loot, need before
greed and round robin name the packet's looter, alternating kill by kill;
free for all sends no list and shows neither; alive tapped units show none.
Measured on GM Island with Edrike and Edrice grouped:
`_experiments/20261118T094616Z.group_loot_tooltip/` in the workspace root.

## Tooltip text layout

```sh
build/bin/test_native_text_metrics
```

GameTooltip text is measured, wrapped and drawn by the original 2.4.3 rules
(`ui/native_text_metrics.hpp`, `ui/tooltip_layout.hpp`): fonts at whole pixel
heights (`floor(height * pixelsPerUnit + 0.5)`), glyphs on whole-pixel pens,
default wrap 230.4 units, box = content + 20.48 units, right text 38.4 units
past the left. Item 28909 "Greater Inscription of the Orb" on a 720-pixel
window wraps its Use: text into five rows at 216 pixels.

Gotchas:

- The original draws with the install's loose `Fonts\*.ttf`, not the archive
  copies. On this install common.MPQ's `frizqt__.ttf` is a different, wider
  face; measuring with it puts every break in the wrong place. `asset_extract`
  copies the loose fonts over the extracted ones; an older extraction needs
  `fonts/frizqt__.ttf`, `morpheus.ttf`, `skurri.ttf` replaced by hand.
- The tooltip's size is computed during layout, so `GameTooltip:GetWidth()`
  and `GetHeight()` read in the same Lua call as `SetHyperlink` return the
  previous tooltip's size; the original answers immediately.
- Every other FontString, chat line, SimpleHTML page and edit box goes through
  the same measure; see "Interface text layout" below.

## Interface text layout

```sh
build/bin/test_text_wrap '[place]'; build/bin/test_interface_text_lines
```

All interface text (FontString, ScrollingMessageFrame, SimpleHTML, EditBox,
GameTooltip) is measured, wrapped and drawn by the 2.4.3 rules of
`ui/native_text_metrics.hpp`: whole-pixel font height, whole-pixel pens,
rows one pixel height apart. ImGui's own fractional advances drew text about
7% narrower with 1.2-line leading; the quest log wrapped "as if you" one word
early and its lines sat 14.5 pixels apart where native has 12. Measured on
2.4.3 at 0.9375 and 0.5625 pixels per unit (FontProbe addon):

- GetStringWidth adds a right drop shadow, round(x * ppu) pixels, and a wrapped
  shadowed string has that much less room (`shadowPixels`). Every MasterFont
  font (GameFontNormal and family) has a (1, -1) shadow, so their labels are
  one pixel wider than the bare measure; the y offset changes nothing.
- SetSpacing adds ceil(spacing * ppu) pixels between rows (`spacingPixels`).
- A line starts at floor(left) + 2 (LEFT), floor(left + box / 2) + 2 -
  ceil((width + shadow) / 2) (CENTER), and floor(right) + 1 - width with a
  shadow or ceil(right) + 1 - width without (RIGHT); the box top snaps to the
  next pixel down (`placeTextLine`, `textOriginY`). The centre and right rules
  come from boxes off the pixel grid at all sixteen 1/16-pixel lefts
  (`_experiments/20261119T0935Z.raidinfo_clip`, CT()); on a whole-pixel box
  they agree with the integer-box measurements below.
- Shadows are drawn whole pixels away from the glyphs.

Gotchas:

- Glyph shapes and the baseline come from the faces' font loader, see
  "Interface glyph raster" below.
- An edge that lands exactly on a whole pixel (a centre, a right edge, a box
  top) follows native float error: native's GetStringWidth reads 36.0000014
  for 36 pixels, so such ties often fall a pixel left or down there. Both
  experiments' autosized TOP/TOPRIGHT cells off by one were these ties; the
  raid information list's fifth row (top 330.0) is one pixel higher here.
- GetStringWidth of a multi-paragraph string can differ by a few pixels
  (quest description: native 1237, here 1234 = widest paragraph).

Evidence: `_experiments/20261119T092759Z.questlog_fonts/` in the workspace.

## MessageFrame and ScrollingMessageFrame layout

```sh
build/bin/test_interface_text_lines '[message-frame]'; build/bin/test_input_integration '[message-frame]'
```

`MessageFrame` (`UIErrorsFrame`) and `ScrollingMessageFrame` (`ChatFrame1`..`7`,
`GuildEventMessageFrame`, `GuildBankMessageFrame`) keep lines in chronological
order and place them by build 8606's rules (`ui/message_frame_layout.hpp`),
measured on pair 22 at 1280x720 (0.9375 px/unit) and frame scale 0.8:

- `insertMode="TOP"` places the newest message (`count - 1 - scroll`) at `y0`
  and stacks older ones downward until the next message crosses `y1`. On
  1280x720, `UIErrorsFrame` (`TOP` `y = -122`, height 60, `ErrorFont` 16) holds
  three 15-pixel rows starting at `y0 = 114.375` (`textOriginY = 115`).
- `insertMode="BOTTOM"` stacks upward from the newest message: `ScrollingMessageFrame`
  starts at `y1`; `MessageFrame` divides its box into `floor((y1 - y0) / slotAdvance)`
  slots from `y0` and starts at the bottom of the last whole slot. `SetJustifyV`
  does not move slots on either widget type.
- Within a wrapped message, rows step by `pixelHeight + spacingPixels`. Between
  messages, `ScrollingMessageFrame` steps by that row height while `MessageFrame`
  steps its first row by `(ceil(scaledFontSize) + spacingPixels) / effScale`.
- `CreateFrame` starts both types with `timeVisible = 10`, `fadeDuration = 3`,
  `fading = true`, `insertMode = "BOTTOM"`, and `ScrollingMessageFrame` with
  `maxLines = 8` (`UI.xsd`). `SetTimeVisible` sets the full-alpha hold interval;
  the linear fade runs for `fadeDuration` seconds after it (`UIErrorsFrame` holds
  alpha 1 until 5 s and reaches 0 at 8 s). Omitted `AddMessage` RGB arguments
  default to white on `MessageFrame` and to the frame's text colour on
  `ScrollingMessageFrame`.

Evidence: `_experiments/20261119T1700Z.uierrors_position/` in the workspace.

## Scroll frame clipping

```sh
build/bin/test_native_text_metrics '[native-pixels]'
```

Which pixels a scroll frame leaves visible (`ui/native_pixel_rules.hpp`),
measured at 1280x720 through all sixteen phases of the 15/16 scale: its
textures from round(left) to round(right) and round(top) to round(bottom), far
ends included; its glyphs on every column it touches (floor(left) ..
ceil(right) - 1) and on even rows only. RaidInfoScrollFrame starts at 367.5 px
and native draws column 367 of its text; ImGui's truncated scissor cut the
first letter of every line. The texture and text rules differ on purpose.

## Interface glyph raster

The [vendored FreeType rasterizer](../third_party/freetype-2.1.10-grays/README.md) records its source revision, license and integration.

Set `WOWEE_TBC_DATA_DIR` to the [extracted TBC fixtures](../TESTING.md#extracted-tbc-test-fixtures) before running this check.

```sh
build/bin/test_native_glyph_raster
```

The faces FrameXML names (FRIZQT__, MORPHEUS, SKURRI, ARIALN, FRIENDS) are
rasterized by `ui/native_glyph_loader.hpp`, an ImGui font loader, the way
2.4.3 draws them. Compared pixel by pixel with native captures of all four
faces at 9..24 pixels (62 glyphs each, white on black, GlyphProbe addon):

- Unhinted outlines, the em square the pixel height tall, as FreeType loads
  them with `FT_LOAD_NO_HINTING`. FreeType's hinting (TrueType bytecode
  v35/v40, autohinter, light) matches none of the captures.
  `NativeGlyphFace` reads the glyf points itself (stb_truetype finds the
  tables, cmap and hmtx) and scales them with FreeType's arithmetic: 16.16
  scale `FT_DivFix(em * 64, unitsPerEm)`, each point `FT_MulFix`-rounded,
  outline moved left by the scaled xMin - lsb, components transformed after
  scaling, USE_MY_METRICS taking the component's advance.
- Coverage from FreeType 2.1.10's anti-aliasing rasterizer
  (`third_party/freetype-2.1.10-grays`, standalone). Current FreeType loads the
  same outlines but flattens curves differently: inside bowls ("O", "6", "e")
  it gives up to one 4-bit level more coverage. 2.1.4, 2.1.9 and 2.1.10 give the same
  result; 2.2.1, 2.3.5 and 2.13.2 match native less well.
- 4-bit coverage: `value >> 4`, drawn as level * 17 alpha.
- Only the first pixel-height rows of a glyph are drawn (SKURRI's long "f",
  "h", "k", "j" tails are cut).
- The bitmap starts ceil(xMin) - 1 pixels from the pen: one pixel left of
  FreeType's box when the outline starts exactly on a pixel edge.
- Baseline: row top + h + 1 - round(h * descender / (ascender + descender)),
  hhea ascender and descender (FRIZQT 12 px: 10 rows down).

Every probe glyph lands where this predicts. What is left: 273 4-bit levels
over all 2728 glyphs (MORPHEUS 220 of them), against 17812 with current
FreeType's rasterizer and FRIZQT "I" two pixels wide with stb_truetype. Text
in the quest log, tooltips, chat and character frame has native's glyph shapes
at native's positions (side-by-side captures; the backgrounds differ).

Gotchas:

- The bitmap test compares every cmap glyph of FRIZQT__, ARIALN, SKURRI and
  MORPHEUS at 9..24 px (advance, placement, rows, coverage) with hashes
  recorded from the FreeType 2.13.2 outline loader this replaced; it skips
  without `WOWEE_TBC_DATA_DIR`.
- `stbtt_GetGlyphShape` outlines do not give these bitmaps: it turns two
  consecutive off-curve points into an on-curve midpoint computed in font
  units, where the rasterizer takes the midpoint after scaling. Through the
  same rasterizer they differ in 8126 of 24912 glyphs (14576 4-bit levels;
  17 ARIALN glyphs also placed differently).
- A cmap entry past the face's last glyph is no glyph (FRIZQT__ maps U+FFFF
  to 65535), as `FT_Get_Char_Index` has it.
- Component point matching and SCALED_COMPONENT_OFFSET are not implemented
  (no interface face uses them); such a glyph fails to load with an error.
- A size given to these faces is the em size (`ExtraSizeScale` stays 1).
  The client's own ImGui windows keep the stb_truetype FRIZQT face.
- Not matched: OUTLINE and THICKOUTLINE. Native draws the glyph 1 pixel right
  (THICK: 2 right, 1 up) inside a ring whose alpha is 9/15 along straight
  edges and 5/15 at corners (THICK: a full ring, then the same soft one), on
  odd alpha levels only; this client draws eight black copies one pixel
  around. Nameplates and overhead names are drawn by the HUD in the client's
  own face, not by this loader.
- A CENTER-justified label sized by its own text starts one pixel left of
  this client's when its width is odd (measured on single glyphs, whose
  GetStringWidth is ceil(xMax) + 1); LEFT-justified ones match.

Evidence: `_experiments/20261119T112856Z.freetype_glyphs/` in the workspace.

## Quest text reveal

FontString `SetAlphaGradient(start, length)` applies a character-edge alpha fade
and returns 1 while text remains to reveal, or nil when complete. TBC FrameXML
uses this to reveal quest descriptions, then show objectives and enable Accept.
The Instant Quest Text option uses the same path with a completed reveal.
Widget opacity multiplies through the parent chain, so `TextAlphaDependentFrame`
keeps objectives and rewards hidden until the description finishes, then fades
them in. Local `GetAlpha()` values remain unchanged.
`test_input_integration '[quest-text]'` checks markup-aware completion and reset.
`test_widget_tree '[alpha]'` checks inherited opacity and draw visibility.

## Quest log rows and selection

```sh
build/bin/test_quest_rewards '[quest_rewards]'
```

TBC quest queries are read field by field (`QuestQueryResponseParser::parseTbc`).
The quest log rows live in `QuestHandler::questLogRows()`: headers by name
(QuestSorts among zones), quests by level then title, as 2.4.3 orders them.
The selection is a quest, not a row. `CollapseQuestHeader(i)` with anything
but a visible header row folds every header; QUEST_LOG_UPDATE follows after the
script (`GameHandler::queueAddonEvent`).

Gotchas:

- Every quest-log index is a row index, headers counted. Never subscript
  `getQuestLog()` with one; go through `questAtLogRow` / `questLogIndexOf`.
- Quests under collapsed headers answer at indexes past
  GetNumQuestLogEntries (watch frame, selection). 2.4.3 reorders those hidden
  rows between updates; here they keep header order.
- Watches do not persist: 2.4.3 starts every session with none, leaves an
  accepted quest unwatched, and ends a timed watch (AddQuestWatch(i, seconds),
  the autoQuestWatch watch on objective progress) after its seconds.
- "[1]" before a quest title is QuestLogTitleNGroupMates: how many party
  members are on that quest (IsUnitOnQuest). It reads the member's
  PLAYER_QUEST_LOG quest-id fields, which the server sends only to group
  members in sight; UNIT_QUEST_LOG_CHANGED("partyN") fires when they change.

Evidence: `_experiments/20261118T2010Z.questlog_audit/` in the workspace root.
## $-tokens in server text

Gossip, quest and page text keep the server's tokens ("$N", "$c",
"$gsir:madam;") until a Lua getter hands it out; `addons::serverText` then
applies `game::resolveTextTokens` for the logged-in character. Native 2.4.3
resolves in GetGossipText, GetGreetingText, GetQuestText, GetObjectiveText,
GetProgressText, GetRewardText, GetQuestLogQuestText and ItemTextGetText only.
Titles, gossip options, GetQuestLogLeaderBoard and NPC say/yell/emote/whisper
keep "$N" as two characters on native, so they do here.
Rule: `$n` name, `$c`/`$r` class/race lower-cased (`$C`/`$R` as UnitClass/
UnitRace), `$b` newline, `$gmale:female;`, `$tmale:female;` the honour rank
name (PVP_RANK_0_<team> global string, team by race), `$<id>w` a world state,
`$d`/`$e` always 0 on native (source unknown), anything else left as "$".
`build/bin/test_text_tokens` holds native's strings for a human male rogue and
a blood elf female paladin. Evidence and probe scripts:
`_experiments/20261118T203000Z.text_tokens/` in the workspace.

## Scroll lists, sliders and template anchors

```sh
build/bin/test_input_integration '[faux],[anchor]'
```

Values are held as build 8606 holds them. `ScrollFrame:SetVerticalScroll` is not
clamped to the scroll range and fires OnVerticalScroll once per change. Slider
and StatusBar `SetValue`/`SetMinMaxValues` clamp to the range; a slider snaps to
its step counted from the minimum (round half up), the last whole step being the
maximum: 0..50 by 16 holds 0, 16, 32, 50. A new slider spans 0..0. A bar whose value
SetValue has never moved keeps it through `SetMinMaxValues`/`SetValueStep`, with
no OnValueChanged: a fresh slider given 90..270 reads 0. The options panels set
the range before `SetValue(GetCVar(...))`, and their OnValueChanged writes the CVar. The wheel goes
to the topmost wheel-enabled frame under the cursor, passing over frames that only
take the mouse (a FauxScrollFrame's rows are siblings laid over it).

Gotchas:

- An empty script element (`<OnScrollRangeChanged></OnScrollRangeChanged>` in
  FauxScrollFrameTemplate) replaces the inherited handler; it is emitted as an
  empty function.
- `$parent` in a name or an anchor's `relativeTo` means the nearest named
  ancestor. PartyMemberFrameTemplate anchors its debuff ring to
  `$parentPortrait` from two unnamed frames down.
- The wheel glides a scroll bar through several `SetValue` calls where 2.4.3
  jumps half the bar in one; handlers that redraw before reading the new offset
  (MangAdmin's teleport lists) lag by a fraction of a page here and by a whole
  wheel step there.

Measured with `/script` probes on the 2.4.3 client:
`_experiments/20261118T140302.014047Z.faux_scroll_api/` in the workspace root.

## Model frames and the dressing room

```lua
/run DressUpItemLink("item:7711") DressUpModel:TryOn("item:1168")
```

Native 2.4.3 answers, measured on a private pair (pair 19):

- A Model's XML `scale` is its model scale, not the frame's (the 2.4.3 schema
  declares it on ModelType only): DressUpModel scale="2.0" answers GetScale() 1,
  GetModelScale() 2; MiniMapPing 1 and 0.4.
- A player in a Model frame is seen through the M2's own character-sheet
  camera (camera type 1), its diagonal FOV spread over the frame's aspect
  (vertical = fov / sqrt(1 + (w/h)^2)); SetRotation(r) turns the figure, 0
  faces the camera, FrameXML starts at 0.61. SetUnit places that camera for
  the model scale at that moment, so a load looks the same at any scale; a
  later SetModelScale(s) grows the figure by s / scale-at-load. A 316x331
  frame shows a human 238 px high at 720p, a 233x331 one 208 px.
- SetUnit resets the try-on list. Undress() strips everything, weapons too;
  Dress() (the Reset button) returns to what the unit wears. The worn ranged
  slot is not drawn. Hands: a one-hander (13, 21) always takes the right hand,
  a two-hander, thrown or gun empties the left, a bow goes to the left hand and
  empties the right, a shield or off-hand item empties a right hand holding a
  two-hander or ranged weapon. Robes and chests share a slot; tabards draw
  over robes.
- A child frame draws over every layer of its parent: DressUpFrame's racial
  background is OVERLAY art and the figure (DressUpModel, one level up) is on
  top. The draw order compares levels doubled for this (frame 2L, its
  regions 2L+1, children from 2L+2).
- OnHyperlinkClick's text is the whole escape, colour included
  (`|cffa335ee|Hitem:1168:...|h[Skullflame Shield]|h|r`); SetItemRef hands it
  to HandleModifiedItemClick, which is how Ctrl-click on a chat link tries the
  item on.

Gotchas: TryOn of an item with InventoryType 0 (or a quick series of
uncached ranged items) crashed native Wow.exe once on the pair (ERROR #132);
keep native probes to cached, equippable items. Pair characters are clones
with different appearance bytes (Edrics is bald, skin 0), so skin and hair
differ between the two clients by data, not by rendering.
Not compared: a tried-on thrown weapon or gun (kept in the right hand), the
paperdoll's sheathed weapons (native 2.4.3 shows a sheathed dagger at the hip
in CharacterModelFrame; WoWee draws it in hand), the auction house and
merchant entry points (same HandleModifiedItemClick path as the bags).
Evidence: `_experiments/20261119T1337Z.dressup/` (workspace root).
