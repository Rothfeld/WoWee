# TBC inventory and social interface

## Inventory and mail results

SMSG_INVENTORY_CHANGE_FAILURE and SMSG_SEND_MAIL_RESULT refusals show the
GlobalStrings line named in `include/game/inventory_result_text.hpp`, on the
error line only. A mail refusal of MAIL_ERR_EQUIP_ERROR carries an
InventoryResult: a second unique item taken from mail reads "You can't carry
any more of those items." (ERR_ITEM_MAX_COUNT). A sent letter shows
ERR_MAIL_SENT on the info line; taking an item or money shows nothing. TBC
MailFrame hears MAIL_FAILED, without an argument, after every mail result,
successes included.

## Keyring button

```sh
build/bin/test_game_replay '[keyring]'
```

`HasKey()` answers from PLAYER_FIELD_KEYRING_SLOT_1's 32 slots only; bank,
bank bag, buyback and vanity pet slots beside them do not count. FrameXML
sets the per-character `SHOW_KEYRING` to 1 the first time HasKey answers
true (PLAYER_ENTERING_WORLD, VARIABLES_LOADED, BAG_UPDATE) and never back:
on 2.4.3 a key added with `.additem 8444` and removed again leaves
`KeyRingButton` shown and `SHOW_KEYRING = 1` saved. Gotcha: a quest key
looted into the ring and used up seconds later (Executioner's Key on a Troll
Cage) leaves no trace in `character_inventory`; the debug log line
`Rebuilt online inventory: ... keyring=N` shows it. Evidence:
`_experiments/20261118T194107.keyring_show/` in the workspace.

## Client notices

The lines the client writes itself use the loaded GlobalStrings.lua through
`GameHandler::systemGlobal` (chat, CHAT_MSG_SYSTEM), `errorGlobal` (red
UI_ERROR_MESSAGE line) and `infoGlobal` (yellow UI_INFO_MESSAGE line). Where
2.4.3 puts each was measured on pair 6 with an event spy that echoes
SYSMSG/UI_ERROR_MESSAGE/UI_INFO_MESSAGE into chat:

| Action | 2.4.3 |
|---|---|
| `.gm on` (SMSG_NOTIFICATION) | error line only: "GM mode is ON" |
| `/afk`, `/dnd` | chat, from PLAYER_FLAGS: MARKED_AFK_MESSAGE, CLEARED_AFK, MARKED_DND, CLEARED_DND (none when DND gives way to AFK) |
| invite / accept / leave / kick | ERR_INVITE_PLAYER_S, ERR_JOINED_GROUP_S (inviter only), ERR_INVITED_TO_GROUP_SS, ERR_LEFT_GROUP_YOU, ERR_LEFT_GROUP_S |
| party command errors | chat: ERR_BAD_PLAYER_NAME_S, ERR_NOT_IN_GROUP, ...; `/invite` self: error line |
| duel | ERR_DUEL_REQUESTED (challenger), DUEL_WINNER_KNOCKOUT in chat; declined: info line ERR_DUEL_CANCELLED |
| trade | ERR_INITIATE_TRADE_S in chat; the one asked gets the window, no line; cancelled: info line |
| channels | CHAT_MSG_CHANNEL_NOTICE(_USER) for ChatFrame to word: "Joined Channel: [6. chantestx]" |
| `/who` | WHO_LIST_FORMAT rows, WHO_NUM_RESULTS |
| `/p` without a party | ERR_NOT_IN_GROUP in chat, nothing sent |
| reputation | one FACTION_STANDING_INCREASED/DECREASED (CHAT_MSG_COMBAT_FACTION_CHANGE) for the packet's first faction, FACTION_STANDING_CHANGED in chat for any rank crossed |
| login, zone change | "Joined Channel: [1. General - Elwynn Forest]" ... after the MOTD; "Changed Channel: [1. General - Stormwind City]" |
| quests | "Quest accepted: X" in chat; "Tough Wolf Meat: 1/8", "Kobold Vermin slain: 1/10" on the info line; nothing on objectives done or abandon |
| ready check | asker: READY_CHECK_START, then READY_CHECK_ALL_READY / RAID_MEMBER_NOT_READY + READY_CHECK_FINISHED / RAID_MEMBERS_AFK; members: ERR_RAID_LEADER_READY_CHECK_START_S |

Gotchas: TBC SMSG_WHO has a gender byte before the zone. JoinPermanentChannel
must answer zone channel 0, not nil, or SlashCmdList JOIN prints "Invalid
channel name" and never lists the channel. The realm answers nothing to
`/friend` of an unknown name; "Player not found." is `/removefriend`'s own.
TBC item links have eight fields (no level). Zone channels are joined by
ChatChannels.dbc id (flag 0x1, plus GuildRecruitment by CVar) and named from
the pattern and the zone under the player; the realm moves them on zone change.
See [Chat channels](#chat-channels).
Notices raised before FrameXML loads (the login roster, loot rules) are held
and printed once it is up. The ready check's asker sends
MSG_RAID_READY_CHECK_FINISHED (all answered or 30 s); the realm only relays it. GM mail is from "Customer
Support" with stationery icon Mail_GMIcon (Stationery.dbc item icon).
Evidence: `_experiments/20261118T074332Z.chatlines_native/` in the workspace.

## Group loot rolls

At most four rolls are announced (START_LOOT_ROLL); TBC FrameXML has four
GroupLootFrames and drops any announcement beyond them. Every roll that ends,
by the player's choice inside RollOnLoot or by the server's result, raises
CANCEL_LOOT_ROLL and then announces the oldest waiting roll whose item is
cached, with the packet's full countdown. Roll ids count from 0 per session.
Gotcha: the announced count is unsigned and also drops for rolls that were
still waiting, as in the original client. Once the server times out waiting
rolls it wraps, and no further roll is announced that session. The original
client measured the same on three later boss drops. Evidence:
`_experiments/20261118T002549Z.loot_roll_queue_pair7` in the workspace root.

## Switching loot

`build/bin/test_game_replay '[loot]'`

Original 2.4.3 releases an open corpse loot itself; CMaNGOS answers a client
release of a corpse with nothing and does not release corpse A when corpse B
is looted. Measured wire order (pair 4, through a header-decrypting relay):
right-click B with A open sends `CMSG_LOOT_RELEASE` A, `CMSG_SET_SELECTION` 0,
`CMSG_SET_SELECTION` B, `CMSG_LOOT` B; F1 the same with the player's guid; the
close button, Escape or an auto-loot that empties A sends the release and
`SET_SELECTION` 0; a left click on empty ground sends the release and two
`SET_SELECTION` 0. Releasing loot drops the target only when the target is the
looted unit: a clam opened with a corpse or the player selected keeps it, and
selecting another unit leaves the clam's loot open. A second right-click on
the open corpse sends nothing, and a right-click on bare ground does nothing
with a corpse or a living enemy selected. Gotcha: LootFrame rebuilds its
buttons only in OnShow, so a `LOOT_OPENED` while it is shown keeps the old
corpse's buttons. `SMSG_LOOT_RELEASE_RESPONSE` names its loot; one for another
guid leaves the open window alone. Using a game object with corpse loot open
releases it first (native released it before a refused chest use; `.gobject
add` chests and veins answer "That is already being used" natively, so a
chest's loot after a corpse was not observed).

## Merchant refresh and item usability

`build/bin/test_input_integration '[merchant]'`

A merchant row is red when `GetMerchantItemInfo`'s sixth value, isUsable, is
false. One rule (`GameHandler::itemRequirementsMet` plus the vendor's arena
rating) answers it and colours the item tooltip's requirement lines. Measured
on native 2.4.3 with a level 70 human rogue (pair 4):

| Requirement | Row red when unmet | Tooltip line, red when unmet | Example |
|---|---|---|---|
| Class mask | yes | `Classes: Priest` | Big Zokk Torquewrench: Brutal Gladiator's Satin Gloves |
| Race mask | yes | `Races: ...` | not measured |
| Required level | yes | `Requires Level 70` | not measured at a lower level |
| Skill and rank | yes | `Requires Jewelcrafting (360)` | Karaaz: Design: Crimson Sun |
| Required spell | yes | `Requires Spellfire Tailoring` | Cloth Armor Vendor (26301, spawned): Spellfire Robe |
| Reputation | yes | `Requires The Consortium - Exalted` | Karaaz: neutral red, exalted not |
| Weapon/armour proficiency | yes | subclass (`Gun`) | Karaaz: Consortium Blaster without Guns |
| Vendor arena rating (ItemExtendedCost) | yes | `Requires personal and team arena rating of 2200`, merchant tooltip only | Big Zokk: Brutal Gladiator's Leather Spaulders |
| Money, honor, arena points, tokens | no | - | Tristia's Vindicator's bracers with 0 honor and no marks |
| Unique item already carried | no | - | Karaaz: second Consortium Tabard |
| Recipe already known | no | `Already known` (its colour not measured) | Karaaz: Pattern: Fel Leather Gloves |

An item whose template has not arrived answers on the arena rating alone, as
native does: Big Zokk's gloves for other classes read usable until their page
was shown, his rated items were red from the start. The arena rating is the
best, over the player's arena teams, of the lower of personal rating
(`PLAYER_FIELD_ARENA_TEAM_INFO_1_1`, slot field 5) and team rating
(`SMSG_ARENA_TEAM_STATS`); without a team it is zero. Buying a rated item
anyway draws `ERR_CANT_EQUIP_RATING` from the server's inventory result 80,
lacking points `ERR_NOT_ENOUGH_ARENA_POINTS` (70); a purchase prints no chat
line of its own beyond the item push. `.modify arena 5000` gives points for a
test. Honor rank requirements are not shown or checked: no 2.4.3 vendor sells
such an item. Evidence: `_experiments/20261118T1910Z.merchant_usable/` in the
workspace.

Gotchas: ItemExtendedCost.dbc has 14 columns in 2.4.3 and 16 in 3.3.5 (arena
slot after the points, purchase group at the end); both are layouts in
`dbc_layouts.json`, which an installed data tree needs refreshed, and
`PLAYER_FIELD_ARENA_TEAM_INFO_1_1` (1544) is new in the TBC
`update_fields.json`. Without the layout a token vendor shows coin and honor
only and nothing is red for rating. Pair characters are game masters: CMaNGOS
gives a GM faction template 35, so this client's `UnitFactionGroup("player")`
answers nil there and the honor icon is not drawn, while native answers
Alliance.

Selecting gossip sends one selection packet. NPC-text updates cannot select the
same pending option again, and vendor selection does not send an additional
inventory request. Repeated interaction with the same vendor refreshes inventory
with `MERCHANT_UPDATE`, preserving the open shop and backpack.

## Auction sell slot

`build/bin/test_auction_sell_slot`. The Auctions tab's sell slot
(`include/game/auction_sell_slot.hpp`) names a bag slot; the item stays in the
bag, locked (greyed), until it is taken back onto the cursor, swapped out,
posted, or the auction house closes - the last two fire `ITEM_LOCK_CHANGED`
then `NEW_AUCTION_UPDATE`. Dropping an item on an occupied slot puts the old one
on the cursor. Build 8606 refuses items itself and changes nothing else (item
stays on the cursor): a bound item is `ERR_AUCTION_BOUND_ITEM`, or
`ERR_AUCTION_QUEST_ITEM` when its template binds as a quest item (Gnoll Paw
725, Wailing Essence 6464); conjured (flag 0x2) and has-loot (flag 0x4) items
get their own messages. Gotchas: "bound" is the item's ITEM_FIELD_FLAGS bit,
and `.additem` leaves BoP and quest items unbound, so those are accepted;
item class 12 plays no part. An empty slot answers `GetAuctionSellItemInfo()`
with `nil, nil, 1, -1, nil, 0`; a lone nil breaks
`AuctionSellItemButton_OnEvent` and leaves the old item's count and prices on
the panel. Native measurements: `_experiments/20261118T1935Z.auction_sell_slot/`
in the workspace.

## Mail stationery and coin

TBC mail uses `StationeryPopupButton_OnClick(index)`. Coin attachments use
`Interface\Icons\INV_Misc_Coin_01` through `_06`, including separate
single-coin and ten-coin denomination thresholds. WMO area names use the
MOGP authored group ID, which differs from the numbered group filename.

GM stationery (61) identifies support mail, including console mail with sender
GUID zero. Its sender label is `Blizzard Support`; `GetInboxHeaderInfo` reports
`isGM` and disables replies independently of player-name resolution.

## TBC social panel

FriendsFrame, measured against 2.4.3 on a private pair
(`_experiments/20261118T200713Z.social_audit/` in the workspace;
`build/bin/test_game_replay '[social]'`, `build/bin/test_guild_roster_layout`).
Friends list online first, each half by name; ignores by name; the selection
follows the player. FriendStatus 2 (away) is online: CMaNGOS assigns one status.
Contacts arrive as guids and are name-queried, ignores too. SortWho keeps a
chain of keys (most recent first; the same field reverses, another moves to the
front with its direction; zone, level, name before any) and fires
WHO_LIST_UPDATE; SortGuildRoster fires GUILD_ROSTER_UPDATE and the roster keeps
the realm's order until sorted. The TBC guild roster has a gender byte after
the class. The channel panel is Group / World / Custom headers with the group's
own channel, built-in channels by their ChatChannels name and custom ones;
every channel event carries the panel row, not the chat number. A city-only
channel joined in a capital is named after AreaTable's "City" row. Gotchas:
SetGuildRosterShowOffline and SetWhoToUI get 0 for off, which is true in Lua;
GameTooltip:SetUnit answers nil on TBC, or UnitFrame_UpdateTooltip rebuilds the
tooltip every 0.2 s and drops lines added after it; 2.4.3 has no /reload
(`/script ReloadUI()`).
## Ready check

`build/bin/test_game_replay '[readycheck]'`

Measured against 2.4.3 on pair 5 with a probe addon, party and raid, the
native client asking, answering, as assistant and as plain member
(`_experiments/20261119T094500Z.readycheck_audit/` in the workspace).
CMaNGOS broadcasts MSG_RAID_READY_CHECK (asker's guid) to the group, relays
each answer (sent on MSG_RAID_READY_CHECK with one byte;
MSG_RAID_READY_CHECK_CONFIRM from a client is discarded) to the leader and
assistants only, and relays MSG_RAID_READY_CHECK_FINISHED from the asker.
The asker prints "Starting ready check...", everyone else "Edrike has
initiated a ready check."; READY_CHECK gets the asker's name and the whole
seconds left (29, sometimes 30). GetReadyCheckTimeLeft counts whole seconds
down from 30. The leader and raid assistants keep a status per member
(GetReadyCheckStatus: asker "ready", the rest "waiting"), which is what puts
the icons on PlayerFrame, PartyMemberFrame and the raid buttons; plain members
answer nil. READY_CHECK_CONFIRM gets the member's raid number (party number
in a party) and 1 or 0. A "no" is printed by the asker alone, at once, before
the event ("Edrike is not ready"). When nobody waits any more the leader and
assistants drop statuses and timer; the asker prints "Everyone is Ready" or
"Ready check finished" and sends the finish. After 30 s the asker prints "The
following players are AFK: Edrike" and sends the finish; an assistant just
drops. A plain member's timer runs on after the finish, and its FrameXML popup
prints "You were AFK for a ready check" when its own 29/30 s are up. A new
leader or leaving the group ends the check with no line and no event; the
popup closes on GetReadyCheckTimeLeft() == 0. DoReadyCheck while a check runs:
UI error "You are already running a ready check", nothing sent.
Gotcha: a member out of sight has no entity; names come from the group roster.



## Chat channels

`build/bin/test_game_replay '[channels]'`

Measured on pair 15 against native 2.4.3 with the SocialProbe addon
(`_experiments/20261119T093133Z.chat_channels/` in the workspace).

| ChatChannels.dbc | flags | joined at login |
|---|---|---|
| 1 General - %s | 0x3 | yes |
| 2 Trade - %s | 0x3b | yes; "Trade - City" in a capital (0x20) |
| 22 LocalDefense - %s | 0x10003 | yes |
| 23 WorldDefense | 0x10004 | no |
| 25 GuildRecruitment - %s | 0x20032 | when `guildRecruitmentChannel` is on (default "1") and not in a guild (0x20000); "- City" in a capital |
| 26 LookingForGroup | 0x40001 | yes |

In Tanaris, outside a guild: "1. General - Tanaris", "2. Trade - Tanaris",
"3. LocalDefense - Tanaris", "4. GuildRecruitment - Tanaris", "5.
LookingForGroup". Each join is CMSG_JOIN_CHANNEL with the row's id; a zone
change is the realm's (Player::UpdateLocalChannels: "Changed Channel: [1.
General - Shattrath City]", same number), the client sends nothing.
Joining a guild leaves GuildRecruitment, leaving one joins it again.
SetGuildRecruitmentMode(0/1) leaves/joins it without touching the CVar.

A channel left gives up its number and the others keep theirs; the next join
takes the lowest free number. GetChannelList answers built-in channels by
their ChatChannels name ("General"), GetChannelName(1) the full name.
CHAT_MSG_CHANNEL and the channel notices carry arg4 "1. General - Tanaris",
arg7 the ChatChannels id (0 custom), arg8 the number, arg9 the full name; a
chat window keeps a line whose arg7 is one of its zone channel ids
(GetChatWindowChannels: General 1, Trade 2, LocalDefense 22,
GuildRecruitment 25, LookingForGroup 0 by name) or whose arg9 is one of its
channel names. The Chat tab lists Group (Party / Raid (n), no number), World
(built-in, by number) and Custom headers.

Native keeps per character, in `WTF/.../chat-cache.txt`, which built-in
channels are joined (`ZONECHANNELS`, bit id-1, default 0x3200003) and the custom
channels with their numbers (`CHANNELS`, "zzprobe 1 6"): `/leave 3` in
Shattrath and a relog leaves LocalDefense out, and "zzprobe" comes back as 6.
WoWee does not keep this yet; it joins its chat settings' channels every
login and no custom ones. Gotchas: the stock FrameXML options checkbox and
WoWee's settings row both write the CVar, so a `guildrecruitmentchannel=0`
saved by an earlier build (whose default was "0") still keeps
GuildRecruitment out until it is removed from `cvars.cfg`. A ScrollFrame
measured while hidden reads rows the last layout did not place:
ChannelListScrollFrame reported a range of 621 for nine rows and the tab
opened with a scroll bar; ranges are now measured on resolved rects and only
for shown frames (native has no rect for a hidden frame).

## The held cursor

`build/bin/test_input_integration '[action-cursor]'`

Measured on pair 14 against native 2.4.3 with a probe addon and window
captures (native runs with `gxCursor 0`, so its pointer is in the frame).
Whatever the cursor holds - a spell, a macro, a bag item, an action swapped
off a bar, money - is the pointer: its icon, 32x32 with the top left at the
hotspot, under `Interface\Cursor\Item.blp` (the gold corner). No gauntlet,
no service cursor, and the same picture over every target, valid drop or not.
Money shows `GetCoinIcon` of the amount (5 -> Coin_05, 50 -> Coin_06,
500 -> Coin_03, 4000 -> Coin_04). WoWee derives the picture from the cursor
state each frame (`cursorPicture`); nothing stores it beside the state.

A right-button press anywhere - world, unit, frame, action button, bag
slot - with something held puts it back (bag item: `ITEM_LOCK_CHANGED`,
`ACTIONBAR_HIDEGRID`, `CURSOR_UPDATE`; money to the purse; an action dropped)
and does nothing else: no OnClick, no `UseAction`, no item use, no NPC
interaction, no mouse-look. It is taken on the press, with its release, before
any other reader (`Application`, `returnHeldCursor`). Escape does not touch
the cursor: it closes windows or opens the game menu as usual.

Swaps (`PickupAction`, `PlaceAction`, a click on a button while holding):
the held thing goes down first (`ITEM_LOCK_CHANGED` for a bag item, then
`ACTIONBAR_HIDEGRID`, `CURSOR_UPDATE`), the slot's old action comes up
(`ACTIONBAR_SHOWGRID`), `ACTIONBAR_SLOT_CHANGED` comes last. Dropping the
action a slot already holds, or `PickupSpell` of the spell already held,
empties the cursor and leaves the slot. An item reference off a bar answers
`GetCursorInfo` "item" and `CursorHasItem` nil. Money fires no grid events and
does not go on a bar. `ClearCursor` with nothing held still fires
`CURSOR_UPDATE`. A locked bar lifts only with Shift. Gotcha: native fires
`PLAYER_MONEY` when money is picked up and put back; WoWee does not.
Evidence: `_experiments/20261118T203647Z.action_cursor` in the workspace.

## Trade skill and craft windows

Measured on pair 8 against native 2.4.3 with every profession at 375 and a
probe addon (`_experiments/20261119T101632Z.professions_audit/` in the
workspace; `build/bin/test_text_wrap '[text-wrap]'`).

- A trade skill window lists the known spells of its skill line flagged
  SPELL_ATTR_TRADESPELL (0x20); Basic Campfire is not one. The craft frame
  (Enchanting; the opener's TRADE_SKILL effect has a non-zero misc value: 3
  Enchanting, 1 Beast Training) lists the line's spells without 0x10.
- Headings are the made item's ItemSubClass.dbc verbose name, else its display
  name (One-Handed Axes, Item Enhancement), by item class, then name. Under a
  heading: colour (orange first), then the made item's level, highest first,
  then name. An item not cached yet has no heading and is in neither dropdown.
- Colours from SkillLineAbility's trivial ranks against the skill without its
  permanent bonus: orange below low, yellow below (low + high) / 2, green below
  high, grey from it. GetSkillLineInfo folds the permanent bonus (Arcane
  Affinity, Gemcutting) into rank and max: Enchanting 375 + 10 is 385/385.
- GetTradeSkillTools / GetCraftSpellFocus: spell focus, tool items, tool kinds,
  each followed by 1 or nil. The spell focus is always 1 - native printed
  "Anvil" white in the open Thousand Needles.
- Event order: open Tailoring TRADE_SKILL_UPDATE, TRADE_SKILL_SHOW,
  UNIT_SPELLCAST_SUCCEEDED (no SENT; casting it again closes the window, and
  the panel's OnHide fires a second TRADE_SKILL_CLOSE inside the first). A
  craft: UPDATE_TRADESKILL_RECAST, SENT, START ... SUCCEEDED, STOP, the next
  SENT, UPDATE_TRADESKILL_RECAST, SPELL_UPDATE_COOLDOWN, CHAT_MSG_LOOT,
  CHAT_MSG_TRADESKILLS "You create Linen Bandage." (shown in the Combat Log
  window, not General). ReloadUI fires TRADE_SKILL_CLOSE, CRAFT_CLOSE and
  SOCKET_INFO_CLOSE to the old interface every time.
- Item tooltips: the permanent enchantment in green after the stats; a gem
  "+8 Strength" and a meta gem's "Requires at least 2 Red gems" lines (grey
  while the worn gems fall short, SpellItemEnchantmentCondition.dbc, a file of
  byte columns); a filled socket shows its gem instead of "Red Socket", and
  the socket bonus turns green when every gem fits. The socketing panel's
  description leaves out binding, classes, the set, empty sockets and
  "<Shift Right Click to Socket>".
- Gotchas: SMSG_INITIAL_SPELLS for such a character carries 2244 spells (a
  1024 cap dropped half the recipes). A TBC item-target CMSG_CAST_SPELL is
  spellId, castCount, uint32 TARGET_FLAG_ITEM; the WotLK shape is dropped by
  CMaNGOS without an answer. "Reagents: |n" is one line high: a final break
  opens no line. Native recipe order for items it has not cached is not
  reproduced.
