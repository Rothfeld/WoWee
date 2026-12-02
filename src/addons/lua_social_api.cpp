#include "rendering/animation/stand_pose.hpp"
#include "rendering/animation/emote_registry.hpp"
// lua_social_api.cpp - Chat, guild, friends, ignore, gossip, party management, and emotes Lua API bindings.
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#include <iterator>
#include "game/gossip_quest_status.hpp"
#include <vector>
#include "addons/lua_api_helpers.hpp"
#include "game/chat_handler.hpp"
#include "game/reputation_standing.hpp"
#include "game/stationery.hpp"
#include "ui/chat/chat_utils.hpp"
#include "ui/chat/macro_evaluator.hpp"
#include <cassert>
#include "rendering/animation_controller.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/audio_engine.hpp"
#include "audio/player_voice_manager.hpp"
#include "core/coordinates.hpp"
#include "game/update_field_table.hpp"

namespace wowee::addons {

/// The name of whoever holds a raid index (game::raidRosterGuids order, the
/// player last), or "" for an index nobody holds. CMSG_GROUP_CHANGE_SUB_GROUP
/// and the swap name their members.
static std::string raidIndexName(game::GameHandler* gh, int index) {
    const auto guids = game::raidRosterGuids(gh->getPartyData(), gh->getPlayerGuid());
    if (index < 1 || index > static_cast<int>(guids.size())) return {};
    const uint64_t guid = guids[static_cast<size_t>(index) - 1];
    if (guid == gh->getPlayerGuid()) {
        const auto* character = gh->getActiveCharacter();
        assert(character && "raid index of the player without an active character");
        return character->name;
    }
    const auto* member = findPartyMember(gh, guid);
    assert(member);
    return member->name;
}

// Social APIs accept either a unit token or a literal player name. Resolve
// tokens before constructing name-based party packets, including remote members.
static std::string partyRecipient(lua_State* L, game::GameHandler* gh) {
    const char* argument = luaL_optstring(L, 1, "");
    const std::string recipient = *argument ? argument : "target";
    std::string token = recipient;
    toLowerInPlace(token);
    const uint64_t guid = resolveUnitGuid(gh, token);
    if (guid == 0) return *argument ? recipient : std::string();
    if (auto* unit = resolveUnit(L, token.c_str()); unit && !unit->getName().empty())
        return unit->getName();
    for (const auto& member : gh->getPartyData().members) {
        if (member.guid == guid && !member.name.empty()) return member.name;
    }
    const auto& name = gh->lookupName(guid);
    if (name.empty()) LOG_WARNING("Party recipient name unavailable for unit ", token);
    return name;
}

// The languages a character can speak: their racial one, plus the faction
// tongue every member of that faction is taught. Human and Orc are the two
// where those are the same, so they know exactly one.
//
// Returned as (name, id) pairs rather than read from Languages.dbc: the wire
// ids are fixed across every expansion this client speaks, and the dbc adds
// nothing but a localised name we do not have a table for.
struct LanguageEntry { const char* name; int id; };

// The right each guild control permission checkbox stands for, in the panel's
// order rather than the mask's.
//
// The two orders are not the same and must not be confused: the panel lists
// Promote and Demote fifth and sixth while their bits are 0x80 and 0x100, above
// Invite's 0x10 and Remove's 0x20 - so walking the mask in order would tick the
// wrong four boxes. The names come from GUILDCONTROL_OPTION1..17, which is what
// GuildControlPopupFrame_OnLoad labels each checkbox with; the bits from
// AzerothCore's GuildRankRights.
//
// Seventeen entries, of which the fourteenth has no checkbox - its option
// string exists but the frame was never given the button, and FrameXML's update
// loop skips the gap with a comment saying the flag is deprecated. The slot is
// filled anyway because everything after it is found by counting: drop it and
// the two guild bank rights land on the wrong boxes.
//
// One table for the getter and the setter both. They are inverses over the same
// order, so two copies of it is two chances to renumber only one.
static constexpr uint32_t kGuildRankFlagBits[] = {
    0x00000001u,  // 1  Guildchat Listen
    0x00000002u,  // 2  Guildchat Speak
    0x00000004u,  // 3  Officerchat Listen
    0x00000008u,  // 4  Officerchat Speak
    0x00000080u,  // 5  Promote
    0x00000100u,  // 6  Demote
    0x00000010u,  // 7  Invite Member
    0x00000020u,  // 8  Remove Member
    0x00001000u,  // 9  Set MOTD
    0x00002000u,  // 10 Edit Public Note
    0x00004000u,  // 11 View Officer Note
    0x00008000u,  // 12 Edit Officer Note
    0x00010000u,  // 13 Modify Guild Info
    0u,           // 14 deprecated, no checkbox
    0x00040000u,  // 15 Repair - GR_RIGHT_WITHDRAW_REPAIR
    0x00080000u,  // 16 Gold - GR_RIGHT_WITHDRAW_GOLD
    0x00100000u,  // 17 Create Guild Event
};
static constexpr size_t kGuildRankFlagCount = std::size(kGuildRankFlagBits);

static void collectKnownLanguages(uint8_t raceId, std::vector<LanguageEntry>& out) {
    const bool horde = (raceId == 2 || raceId == 5 || raceId == 6 ||
                        raceId == 8 || raceId == 10);
    // Racial language first - that is the order the dropdown shows them in.
    switch (raceId) {
        case 1:  out.push_back({"Common", 7});      break;
        case 2:  out.push_back({"Orcish", 1});      break;
        case 3:  out.push_back({"Dwarvish", 6});    break;
        case 4:  out.push_back({"Darnassian", 2});  break;
        case 5:  out.push_back({"Gutterspeak", 33}); break;
        case 6:  out.push_back({"Taurahe", 3});     break;
        case 7:  out.push_back({"Gnomish", 13});    break;
        case 8:  out.push_back({"Troll", 14});      break;
        case 10: out.push_back({"Thalassian", 10}); break;
        case 11: out.push_back({"Draenei", 35});    break;
        default: break;
    }
    const LanguageEntry faction = horde ? LanguageEntry{"Orcish", 1}
                                        : LanguageEntry{"Common", 7};
    // Skipped when it is the racial one, so Human does not list Common twice.
    if (out.empty() || out[0].id != faction.id) out.push_back(faction);
}

/// Whether the player's guild rank holds one right. Shared by the nine Can*
/// queries, which differ only in which bit they ask about.
static int luaGuildRight(lua_State* L, uint32_t bit) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, (gh && (gh->getPlayerGuildRankRights() & bit)) ? 1 : 0);
    return 1;
}

static int lua_GetNumLanguages(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::vector<LanguageEntry> langs;
    if (gh) collectKnownLanguages(gh->getPlayerRace(), langs);
    if (langs.empty()) langs.push_back({"Common", 7});
    lua_pushnumber(L, static_cast<double>(langs.size()));
    return 1;
}

static int lua_GetLanguageByIndex(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::vector<LanguageEntry> langs;
    if (gh) collectKnownLanguages(gh->getPlayerRace(), langs);
    if (langs.empty()) langs.push_back({"Common", 7});

    const int idx = static_cast<int>(luaL_optnumber(L, 1, 1));
    if (idx < 1 || idx > static_cast<int>(langs.size())) return 0;
    lua_pushstring(L, langs[static_cast<size_t>(idx) - 1].name);
    lua_pushnumber(L, langs[static_cast<size_t>(idx) - 1].id);
    return 2;
}

static int lua_SendChatMessage(lua_State* L) {
    const char* msg = luaL_checkstring(L, 1);
    if (!ui::chat_utils::hasValidChatEscapeCodes(msg)) {
        return luaL_error(L, "SendChatMessage(): Invalid escape code in chat message");
    }
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const char* chatType = luaL_optstring(L, 2, "SAY");
    // language arg (3) ignored - server determines language
    const char* target = luaL_optstring(L, 4, "");

    std::string typeStr(chatType);
    for (char& c : typeStr) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

    // Eight of the thirteen were mapped and the rest fell to the SAY this is
    // initialised with, which is the worst possible default: a message meant
    // for a channel or a raid warning went to everyone standing nearby, and
    // nothing about it looked like a failure.
    //
    // CHANNEL is the one that mattered most. Every numbered channel - General,
    // Trade, LookingForGroup - sends through here, so with FrameXML drawing
    // the chat every channel line was said out loud instead.
    game::ChatType ct = game::ChatType::SAY;
    bool known = true;
    if (typeStr == "SAY")            ct = game::ChatType::SAY;
    else if (typeStr == "YELL")      ct = game::ChatType::YELL;
    else if (typeStr == "PARTY")     ct = game::ChatType::PARTY;
    else if (typeStr == "GUILD")     ct = game::ChatType::GUILD;
    else if (typeStr == "OFFICER")   ct = game::ChatType::OFFICER;
    else if (typeStr == "RAID")      ct = game::ChatType::RAID;
    else if (typeStr == "WHISPER")   ct = game::ChatType::WHISPER;
    else if (typeStr == "BATTLEGROUND") ct = game::ChatType::BATTLEGROUND;
    else if (typeStr == "CHANNEL")   ct = game::ChatType::CHANNEL;
    else if (typeStr == "RAID_WARNING") ct = game::ChatType::RAID_WARNING;
    // The custom emote, /e and /me. A different thing from DoEmote: this one
    // carries the player's own words rather than an EmotesText row.
    else if (typeStr == "EMOTE")     ct = game::ChatType::EMOTE;
    // The messages sent to whoever whispers while away. Their own chat types
    // on the wire, and said aloud if they are not.
    else if (typeStr == "AFK")       ct = game::ChatType::AFK;
    else if (typeStr == "DND")       ct = game::ChatType::DND;
    else known = false;
    if (!known) {
        LOG_WARNING("SendChatMessage: unknown chat type '", typeStr,
                    "', not sending - SAY would say it out loud");
        return 0;
    }

    std::string targetStr(target && *target ? target : "");
    // A channel is named on the wire and numbered in the interface.
    // ChatEdit_ParseText stores what GetChannelName answered - an index into
    // the joined list - as the edit box's channelTarget and hands that back
    // here, so a bare number has to be turned into the name before it is sent.
    if (ct == game::ChatType::CHANNEL && lua_isnumber(L, 4)) {
        const int index = static_cast<int>(lua_tonumber(L, 4));
        const auto& joined = gh->getJoinedChannels();
        if (index >= 1 && index <= static_cast<int>(joined.size()) &&
            !joined[static_cast<size_t>(index) - 1].empty()) {
            targetStr = joined[static_cast<size_t>(index) - 1];
        } else {
            LOG_WARNING("SendChatMessage: channel index ", index,
                        " is outside the ", joined.size(), " joined, not sending");
            return 0;
        }
    }
    gh->sendChatMessage(ct, msg, targetStr);
    return 0;
}

// SendAddonMessage(prefix, text, chatType, target) - send addon message
static int lua_SendAddonMessage(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const char* prefix = luaL_checkstring(L, 1);
    const char* text = luaL_checkstring(L, 2);
    const char* chatType = luaL_optstring(L, 3, "PARTY");
    const char* target = luaL_optstring(L, 4, "");

    // Build addon message: prefix + TAB + text, send via the appropriate channel
    std::string typeStr(chatType);
    for (char& c : typeStr) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

    game::ChatType ct = game::ChatType::PARTY;
    if (typeStr == "PARTY")           ct = game::ChatType::PARTY;
    else if (typeStr == "RAID")       ct = game::ChatType::RAID;
    else if (typeStr == "GUILD")      ct = game::ChatType::GUILD;
    else if (typeStr == "OFFICER")    ct = game::ChatType::OFFICER;
    else if (typeStr == "BATTLEGROUND") ct = game::ChatType::BATTLEGROUND;
    else if (typeStr == "WHISPER")    ct = game::ChatType::WHISPER;

    // Encode as prefix\ttext (WoW addon message format)
    std::string encoded = std::string(prefix) + "\t" + text;
    std::string targetStr(target && *target ? target : "");
    gh->sendAddonMessage(ct, encoded, targetStr);
    return 0;
}

// RegisterAddonMessagePrefix(prefix) - register prefix for receiving addon messages
static int lua_RegisterAddonMessagePrefix(lua_State* L) {
    const char* prefix = luaL_checkstring(L, 1);
    // Store in a global Lua table for filtering
    lua_getglobal(L, "__WoweeAddonPrefixes");
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setglobal(L, "__WoweeAddonPrefixes");
    }
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, prefix);
    lua_pop(L, 1);
    lua_pushboolean(L, 1); // success
    return 1;
}

// IsAddonMessagePrefixRegistered(prefix) → boolean
static int lua_IsAddonMessagePrefixRegistered(lua_State* L) {
    const char* prefix = luaL_checkstring(L, 1);
    lua_getglobal(L, "__WoweeAddonPrefixes");
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, prefix);
        lua_pushboolean(L, lua_toboolean(L, -1));
        return 1;
    }
    lua_pushboolean(L, 0);
    return 1;
}

static int lua_GetNumFriends(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 0); lua_pushnumber(L, 0); return 2; }
    // Two values. FrameXML reads the second and adds it to another count on
    // the same line - local _, numWoWOnline = GetNumFriends() - so returning
    // only the total leaves that arithmetic against nil.
    int count = 0, online = 0;
    for (const auto& c : gh->getContacts()) {
        if (!c.isFriend()) continue;
        ++count;
        if (c.status != 0) ++online;   // 0 is offline; 1/2/3 are on, AFK, DND
    }
    lua_pushnumber(L, count);
    lua_pushnumber(L, online);
    return 2;
}

namespace {
/// The friends list in 2.4.3's order: online friends first, then offline, each
/// half by name (pair 11: Edricj, Edrick, Edrikb online, then Edricc, Edrik,
/// Gearbefore, Gearoqqt - not the server's guid order). A name still being
/// queried sorts last in its half.
std::vector<const game::ContactEntry*> friendsView(game::GameHandler* gh) {
    std::vector<const game::ContactEntry*> view;
    if (!gh) return view;
    for (const auto& c : gh->getContacts())
        if (c.isFriend()) view.push_back(&c);
    std::stable_sort(view.begin(), view.end(), [](const auto* a, const auto* b) {
        if (a->isOnline() != b->isOnline()) return a->isOnline();
        if (a->name.empty() != b->name.empty()) return b->name.empty();
        return a->name < b->name;
    });
    return view;
}

/// The ignore list by name (pair 11: Gearoqqtr before Gearugsy).
std::vector<const game::ContactEntry*> ignoresView(game::GameHandler* gh) {
    std::vector<const game::ContactEntry*> view;
    if (!gh) return view;
    for (const auto& c : gh->getContacts())
        if (c.isIgnored()) view.push_back(&c);
    std::stable_sort(view.begin(), view.end(), [](const auto* a, const auto* b) {
        if (a->name.empty() != b->name.empty()) return b->name.empty();
        return a->name < b->name;
    });
    return view;
}

std::vector<const game::ContactEntry*> mutesView(game::GameHandler* gh) {
    std::vector<const game::ContactEntry*> view;
    if (!gh) return view;
    for (const auto& c : gh->getContacts())
        if ((c.flags & 0x4u) != 0) view.push_back(&c);
    std::stable_sort(view.begin(), view.end(), [](const auto* a, const auto* b) {
        if (a->name.empty() != b->name.empty()) return b->name.empty();
        return a->name < b->name;
    });
    return view;
}

/// The selected friend and ignored player, held by guid: the selection stays
/// on the same player when the order changes (native kept Edrick selected
/// as he moved from row 1 to row 2), and is gone with them.
uint64_t& selectedFriendGuid() { static uint64_t v = 0; return v; }
uint64_t& selectedIgnoreGuid() { static uint64_t v = 0; return v; }
uint64_t& selectedMuteGuid()   { static uint64_t v = 0; return v; }

int rowOf(const std::vector<const game::ContactEntry*>& view, uint64_t guid) {
    for (size_t i = 0; i < view.size(); ++i)
        if (guid != 0 && view[i]->guid == guid) return static_cast<int>(i) + 1;
    return 0;
}

uint64_t guidAtRow(const std::vector<const game::ContactEntry*>& view, int row) {
    return (row >= 1 && row <= static_cast<int>(view.size())) ? view[static_cast<size_t>(row) - 1]->guid : 0;
}

/// A friend named by row or by name, as GetFriendInfo, SetFriendNotes and
/// RemoveFriend all accept (FriendsFrame_RemoveFriend passes the row).
const game::ContactEntry* friendArg(lua_State* L, game::GameHandler* gh, int arg) {
    const auto view = friendsView(gh);
    if (lua_type(L, arg) == LUA_TNUMBER) {
        const int row = static_cast<int>(lua_tonumber(L, arg));
        return (row >= 1 && row <= static_cast<int>(view.size())) ? view[static_cast<size_t>(row) - 1] : nullptr;
    }
    const char* name = lua_tostring(L, arg);
    if (!name) return nullptr;
    for (const auto* c : view)
        if (c->name == name) return c;
    return nullptr;
}
}  // namespace

// GetFriendInfo(index or name) → name, level, class, area, connected, status[, note]
//
// A name as well as a row, because both are passed. The friends list asks by
// row; the right-click menu's Set Note stores the name in FriendsFrame.NotesID
// and the note dialog reads it back through here.
//
// 2.4.3 (pair 11): an offline friend is name, 0, "Unknown", "Unknown", nil,
// ""; the note is a seventh value only when there is one - FriendsList_Update
// draws "(note)" whenever it is non-nil, so an empty string drew "()". A row
// past the end answers the offline shape with no name.
static int lua_GetFriendInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* c = gh ? friendArg(L, gh, 1) : nullptr;
    if (!c || !c->isOnline()) {
        if (c) lua_pushstring(L, c->name.c_str()); else lua_pushnil(L);
        lua_pushnumber(L, 0);
        lua_pushstring(L, "Unknown");
        lua_pushstring(L, "Unknown");
        lua_pushnil(L);
        lua_pushstring(L, "");
        if (!c || c->note.empty()) return 6;
        lua_pushstring(L, c->note.c_str());
        return 7;
    }
    lua_pushstring(L, c->name.c_str());                          // 1: name
    lua_pushnumber(L, c->level);                                  // 2: level
    lua_pushstring(L, c->classId < 12 ? kLuaClasses[c->classId] : "Unknown"); // 3: class
    lua_pushstring(L, c->areaId ? gh->getWhoAreaName(c->areaId).c_str() : "Unknown"); // 4: area
    lua_pushboolean(L, 1);                                        // 5: connected
    // friendsframe tests these against CHAT_FLAG_AFK and CHAT_FLAG_DND,
    // which are these strings.
    constexpr uint8_t kAway = 0x02, kBusy = 0x04;
    lua_pushstring(L, (c->status & kAway) ? "<AFK>"
                    : ((c->status & kBusy) ? "<DND>" : ""));     // 6: status
    if (c->note.empty()) return 6;
    lua_pushstring(L, c->note.c_str());                           // 7: note
    return 7;
}

// --- Guild API ---

/// The guild roster as the panel is currently asking to see it: offline members
/// dropped if the tick is clear, and ordered by whichever column was last
/// clicked. Everything that takes a roster row index reads it from here.
///
/// The roster arrives in the server's order and used to be handed over in it,
/// with SortGuildRoster and SetGuildRosterShowOffline both doing nothing. That
/// is the whole of the guild panel's sorting and filtering - FrameXML keeps no
/// order of its own, it re-reads the API and redraws - so every column header
/// was a button that played a click and changed nothing, and the "show offline"
/// tick could be cleared with the offline members still listed beneath it.
///
/// Pointers into the roster, which is owned by the handler and outlives the
/// call; the view is rebuilt per call rather than cached, because the roster is
/// replaced wholesale whenever SMSG_GUILD_ROSTER arrives and a cache would go
/// stale exactly when the panel redraws.
namespace {
/// The direction argument these targeting commands take: Bindings.xml gives
/// each of them two keys, one plain and one with a 1 for backwards.
inline bool wantsReverseArg(lua_State* L) {
    return lua_toboolean(L, 1) != 0 || (lua_isnumber(L, 1) && lua_tonumber(L, 1) != 0);
}
}  // namespace

namespace {

/// Turn every addon this client knows about on or off.
///
/// The list is the registry table GetAddOnInfo reads, so the two cannot come to
/// disagree about which addons exist.
int setAllAddOnsEnabled(lua_State* L, bool enabled) {
    auto* svc = getLuaServices(L);
    if (!svc || !svc->setAddOnEnabled) return 0;
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_addon_info");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
    const int count = static_cast<int>(lua_objlen(L, -1));
    for (int i = 1; i <= count; ++i) {
        lua_rawgeti(L, -1, i);
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "name");
            const char* name = lua_tostring(L, -1);
            if (name && *name) svc->setAddOnEnabled(name, enabled);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return 0;
}


/// Whether the npc a dialog is waiting on is still in interact range.
/// An npc with no entity counts as in range, so the dialog does not close on open.
bool npcWithinInteractRange(game::GameHandler* gh, uint64_t npcGuid) {
    return !gh || gh->isWithinInteractRange(npcGuid);
}

/// Which arena team a one-based index names, or zero for none.
///
/// The interface counts teams 1, 2, 3 for the three bracket sizes and passes
/// that position; the wire wants the team's own id, which is what every arena
/// command is addressed by. The same mapping the roster request uses.
bool& guildShowOffline() { static bool show = true; return show; }
// TBC 2.4.3 defaults the guild roster to lowest rank first (rankIndex
// descending, tie-breaking by name ascending): e.g. Initiate -> Member ->
// Officer -> Guild Master (verified against :91 Social Audit capture).
std::string& guildSortField() { static std::string field = "rank"; return field; }
bool& guildSortReverse() { static bool rev = false; return rev; }

std::vector<const game::GuildRosterMember*> guildRosterView(game::GameHandler* gh) {
    std::vector<const game::GuildRosterMember*> view;
    if (!gh) return view;
    const auto& roster = gh->getGuildRoster();
    view.reserve(roster.members.size());
    for (const auto& m : roster.members) {
        if (!guildShowOffline() && !m.online) continue;
        view.push_back(&m);
    }
    const std::string& by = guildSortField();
    if (by.empty()) return view;
    // Ties break on name so a redraw cannot reorder equal rows under the
    // player's cursor - a level sort over a guild of forty otherwise shuffles
    // every row of the same level each time the roster arrives.
    auto less = [&](const game::GuildRosterMember* a, const game::GuildRosterMember* b) {
        if (by == "level")  { if (a->level != b->level) return a->level < b->level; }
        else if (by == "class")  { if (a->classId != b->classId) return a->classId < b->classId; }
        // The lowest rank first: 2.4.3 lists Initiates above the Guild Master
        // by default, and clicking Rank reverses it.
        else if (by == "rank")   { if (a->rankIndex != b->rankIndex) return a->rankIndex > b->rankIndex; }
        else if (by == "note")   { if (a->publicNote != b->publicNote) return a->publicNote < b->publicNote; }
        else if (by == "zone")   {
            const std::string za = a->zoneId != 0 ? gh->getWhoAreaName(a->zoneId) : std::string();
            const std::string zb = b->zoneId != 0 ? gh->getWhoAreaName(b->zoneId) : std::string();
            if (za != zb) return za < zb;
        } else if (by == "online") {
            // Longest offline last, which is what the "last online" column
            // means; anyone online sorts above everyone who is not.
            if (a->online != b->online) return a->online > b->online;
            if (a->lastOnline != b->lastOnline) return a->lastOnline < b->lastOnline;
        }
        return a->name < b->name;
    };
    std::stable_sort(view.begin(), view.end(), less);
    if (guildSortReverse()) std::reverse(view.begin(), view.end());
    return view;
}

/// The who results in the order 2.4.3 keeps them (pair 11, measured with
/// SortWho and re-queries): a chain of sort keys, most recent first, each with
/// its own direction. SortWho(field) toggles the direction when the field
/// already leads; otherwise it moves the field to the front keeping the
/// direction it had (ascending if new). Every comparison walks the chain, so
/// ties fall to the earlier keys, and a fresh answer from the server is drawn
/// in the same order. Before any SortWho the chain is zone, level, name, all
/// ascending: the first answer of a session listed Ironforge 40, 40, 70 and
/// Stormwind by name. Zone, class and race compare by their names (Elwynn
/// Forest before GM Island before Westfall, whatever the area ids).
struct WhoSortKey { std::string field; bool descending = false; };
std::vector<WhoSortKey>& whoSortChain() {
    static std::vector<WhoSortKey> chain = {{"zone"}, {"level"}, {"name"}};
    return chain;
}

void sortWhoBy(const std::string& field) {
    auto& chain = whoSortChain();
    if (!chain.empty() && chain.front().field == field) {
        chain.front().descending = !chain.front().descending;
        return;
    }
    WhoSortKey key{field};
    for (auto it = chain.begin(); it != chain.end(); ++it) {
        if (it->field != field) continue;
        key = *it;
        chain.erase(it);
        break;
    }
    chain.insert(chain.begin(), key);
}

std::vector<const game::WhoEntry*> whoResultsView(game::GameHandler* gh) {
    std::vector<const game::WhoEntry*> view;
    if (!gh) return view;
    for (const auto& w : gh->getWhoResults()) view.push_back(&w);
    // -1, 0, 1 for one key.
    auto compare = [&](const game::WhoEntry* a, const game::WhoEntry* b, const std::string& by) -> int {
        auto order = [](const auto& x, const auto& y) { return x < y ? -1 : (y < x ? 1 : 0); };
        if (by == "name")  return order(a->name, b->name);
        if (by == "level") return order(a->level, b->level);
        if (by == "guild") return order(a->guildName, b->guildName);
        if (by == "zone")  return order(gh->getWhoAreaName(a->zoneId), gh->getWhoAreaName(b->zoneId));
        if (by == "class") return order(std::string(a->classId < 12 ? kLuaClasses[a->classId] : ""),
                                        std::string(b->classId < 12 ? kLuaClasses[b->classId] : ""));
        if (by == "race")  return order(std::string(a->raceId < 12 ? kLuaRaces[a->raceId] : ""),
                                        std::string(b->raceId < 12 ? kLuaRaces[b->raceId] : ""));
        return 0;
    };
    std::stable_sort(view.begin(), view.end(), [&](const game::WhoEntry* a, const game::WhoEntry* b) {
        for (const auto& key : whoSortChain()) {
            if (const int c = compare(a, b, key.field); c != 0) return key.descending ? c > 0 : c < 0;
        }
        return false;
    });
    return view;
}

}  // namespace

// Declared in lua_api_helpers.hpp: the system API asks the same question and
// had its own copy under another name.
uint32_t arenaTeamIdAtIndex(game::GameHandler* gh, int index) {
    if (!gh || index < 1) return 0;
    const auto& teams = gh->getArenaTeamStats();
    if (index > static_cast<int>(teams.size())) return 0;
    return teams[static_cast<size_t>(index) - 1].teamId;
}

// IsInGuild() → boolean
static int lua_IsInGuild(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isInGuild());
    return 1;
}

// GetGuildInfo(unit) → guildName, guildRankName, guildRankIndex
static int lua_GetGuildInfoFunc(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return luaReturnNil(L);
    const char* unitArg = luaL_optstring(L, 1, "player");
    const uint64_t guid = resolveUnitGuid(gh, unitArg ? unitArg : "player");
    if (guid == 0) return luaReturnNil(L);

    if (guid == gh->getPlayerGuid()) {
        if (!gh->isInGuild()) return luaReturnNil(L);
        const uint32_t guildId = gh->getEntityGuildId(guid);
        std::string gName = gh->getGuildName();
        if (gName.empty() && guildId != 0) gName = gh->lookupGuildName(guildId);
        if (gName.empty()) return luaReturnNil(L);
        lua_pushstring(L, gName.c_str());
        const auto& roster = gh->getGuildRoster();
        std::string rankName;
        uint32_t rankIndex = gh->getEntityGuildRank(guid);
        bool foundInRoster = false;
        for (const auto& m : roster.members) {
            if (m.guid == guid) {
                rankIndex = m.rankIndex;
                foundInRoster = true;
                break;
            }
        }
        const auto& rankNames = gh->getGuildRankNames();
        if (rankIndex < rankNames.size()) {
            rankName = rankNames[rankIndex];
        } else if (!foundInRoster && guildId != 0) {
            if (const auto* qd = gh->getGuildQueryData(guildId); qd && rankIndex < 10) {
                rankName = qd->rankNames[rankIndex];
            }
        }
        lua_pushstring(L, rankName.c_str());
        lua_pushnumber(L, rankIndex);
        return 3;
    }

    const uint32_t guildId = gh->getEntityGuildId(guid);
    if (guildId == 0) return luaReturnNil(L);
    const std::string& gName = gh->lookupGuildName(guildId);
    if (gName.empty()) return luaReturnNil(L);
    const uint32_t rankIndex = gh->getEntityGuildRank(guid);
    std::string rankName;
    if (const auto* qd = gh->getGuildQueryData(guildId); qd && rankIndex < 10) {
        rankName = qd->rankNames[rankIndex];
    }
    lua_pushstring(L, gName.c_str());
    lua_pushstring(L, rankName.c_str());
    lua_pushnumber(L, rankIndex);
    return 3;
}

// GetNumGuildMembers() → totalMembers, onlineMembers
static int lua_GetNumGuildMembers(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 0); lua_pushnumber(L, 0); return 2; }
    // The first count is how many rows there are to draw, so it has to be the
    // filtered one: the panel loops 1..this and reads each index, and counting
    // the whole roster while indexing a filtered view walked off the end of it.
    // The second is how many of the guild are online, filtered or not, which is
    // what the "N of M online" line means.
    const auto view = guildRosterView(gh);
    int online = 0;
    for (const auto& m : gh->getGuildRoster().members)
        if (m.online) online++;
    lua_pushnumber(L, view.size());
    lua_pushnumber(L, online);
    return 2;
}

// GetGuildRosterInfo(index) → name, rank, rankIndex, level, class, zone, note, officerNote, online, status, classId
static int lua_GetGuildRosterInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    int index = static_cast<int>(luaL_checknumber(L, 1));
    const auto view = guildRosterView(gh);
    // A row past the end, as 2.4.3 answers it (pair 11).
    if (!gh || index < 1 || index > static_cast<int>(view.size())) {
        lua_pushnil(L); lua_pushnil(L);
        lua_pushnumber(L, 0); lua_pushnumber(L, 0);
        for (int i = 0; i < 5; ++i) lua_pushnil(L);
        lua_pushstring(L, "");
        return 10;
    }
    const auto& m = *view[static_cast<size_t>(index) - 1];

    lua_pushstring(L, m.name.c_str());                      // 1: name
    const auto& rankNames = gh->getGuildRankNames();
    lua_pushstring(L, m.rankIndex < rankNames.size()
        ? rankNames[m.rankIndex].c_str() : "");              // 2: rank name
    lua_pushnumber(L, m.rankIndex);                          // 3: rankIndex
    lua_pushnumber(L, m.level);                              // 4: level
    lua_pushstring(L, m.classId < 12 ? kLuaClasses[m.classId] : "Unknown"); // 5: class
    // The last zone of an offline member too, and nil without one: 2.4.3
    // listed offline Gearoqqt in "Elwynn Forest" and Gearbefore, who has
    // never been anywhere (zone 0), with no zone (pair 11).
    if (m.zoneId != 0) lua_pushstring(L, gh->getWhoAreaName(m.zoneId).c_str());
    else lua_pushnil(L);                                     // 6: zone
    lua_pushstring(L, m.publicNote.c_str());                 // 7: note
    lua_pushstring(L, m.officerNote.c_str());                // 8: officerNote
    lua_pushboolean(L, m.online);                            // 9: online
    // The away/busy tag, a string: "" with neither (pair 11). The TBC roster
    // carries no flags for it.
    lua_pushstring(L, "");                                   // 10: status
    // The uppercase token, not the id. This position is classFileName and it
    // is a key, not a number:
    //
    //     if ( classFileName ) then
    //         classTextColor = RAID_CLASS_COLORS[classFileName];
    //     else
    //         classTextColor = NORMAL_FONT_COLOR;
    //     end
    //     ... buttonText:SetTextColor(classTextColor.r, ...)
    //
    // An id is truthy, so it took the first branch, found no such key, and
    // read .r off a nil one line later - inside GuildStatus_Update, which
    // takes the whole roster down with it. Only on the online branch, so a
    // guild whose members were all offline drew fine and one with anybody on
    // showed nothing, which is what "mostly unpopulated" looks like.
    //
    // The guard is there because the value can be absent. A binding that
    // answers something of the wrong kind defeats it, the same way "UNKNOWN"
    // did in UnitClass and a boolean did in GetChecked.
    // The refusal as well as the answer, from one place: "" is truthy in Lua
    // and would pass the same guard and fail the same lookup as the id did.
    luaPushClassToken(L, m.classId);                          // 11: classFileName
    return 11;
}

// GetGuildRosterMOTD() → motd
static int lua_GetGuildRosterMOTD(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushstring(L, ""); return 1; }
    lua_pushstring(L, gh->getGuildRoster().motd.c_str());
    return 1;
}

// GetNumIgnores() → count
static int lua_GetNumIgnores(lua_State* L) {
    lua_pushnumber(L, ignoresView(getGameHandler(L)).size());
    return 1;
}

// GetIgnoreName(index) → name; "Unknown" past the end, as 2.4.3 answers.
static int lua_GetIgnoreName(lua_State* L) {
    const auto view = ignoresView(getGameHandler(L));
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (index < 1 || index > static_cast<int>(view.size())) {
        lua_pushstring(L, "Unknown");
        return 1;
    }
    lua_pushstring(L, view[static_cast<size_t>(index) - 1]->name.c_str());
    return 1;
}

// --- Talent API ---

// GetNumTalentTabs() → count (usually 3)

/// Battle.net friends: none, and none online. Two values, because FriendsFrame
/// reads them together and does arithmetic on the second the line it is read -
/// numBNetTotal - numBNetOnline.
// ── Battle.net, which this client has none of ──────────────────────────────
//
// Answering rather than omitting. An unbound name is a raise, and these are
// not all behind BNFeaturesEnabled the way the takeover notes assumed:
// IgnoreList_Update opens with GetNumIgnores, BNGetNumBlocked and
// BNGetNumBlockedToons on three consecutive lines with no guard between them,
// so the ignore tab died on the second of the three. FriendsFrameTooltip_Show
// and FriendsFriendsList_Update are unguarded in the same way.
//
// Zero friends, zero blocks and nil rows is what a client with no Battle.net
// honestly has, and every reader above them treats that as an empty list.
static int lua_BNZero(lua_State* L)  { lua_pushnumber(L, 0.0); return 1; }
static int lua_BNFalse(lua_State* L) { lua_pushboolean(L, 0); return 1; }
static int lua_BNNothing(lua_State* L) { (void)L; return 0; }

/// n nils, for the row readers. Each is asked for a row of a list that is
/// empty, so the count of values matters and none of them does.
template <int N>
static int lua_BNNilRow(lua_State* L) {
    luaL_checkstack(L, N, "BNNilRow");
    for (int i = 0; i < N; ++i) lua_pushnil(L);
    return N;
}

/// BNGetNumFOF() → total, online. Two, because both are read.
static int lua_BNTwoZeros(lua_State* L) {
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    return 2;
}

/// BNGetCustomMessageTable(t) → t, online broadcasts, offline broadcasts.
///
/// The two counts go straight into the scroll height arithmetic, so they have
/// to be numbers rather than nil. The table is handed back as it came: the
/// caller keeps it between calls and replaces it with a fresh one on nil.
static int lua_BNCustomMessageTable(lua_State* L) {
    if (lua_istable(L, 1)) lua_pushvalue(L, 1);
    else                   lua_newtable(L);
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    return 3;
}

static int lua_BNGetNumFriends(lua_State* L) {
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    return 2;
}


// GetAutoCompleteResults(text, include, exclude, max, cursorPos) → names
//
// What the box under a whisper or a mail address offers as you type. Returns
// the names themselves, one value each, because AutoComplete_UpdateResults
// reads them with select rather than out of a table.
//
// The sources are the ones this client actually knows: the group, the guild
// roster and the friends list. Battle.net has none here, so its flag matches
// nothing rather than pretending.
static int lua_GetAutoCompleteResults(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::string prefix = luaL_optstring(L, 1, "");
    const uint32_t include = static_cast<uint32_t>(luaL_optnumber(L, 2, 0xFFFFFFFFu));
    const uint32_t exclude = static_cast<uint32_t>(luaL_optnumber(L, 3, 0));
    const int wanted = static_cast<int>(luaL_optnumber(L, 4, 5));
    if (!gh || wanted <= 0) return 0;

    constexpr uint32_t kInGroup = 0x01, kInGuild = 0x02, kFriend = 0x04, kOnline = 0x20;

    auto lower = [](std::string v) {
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v;
    };
    const std::string want = lower(prefix);

    // One name may be a guildmate and a friend both, so what it is comes first
    // and the flags are merged before anything is decided about it.
    std::map<std::string, uint32_t> byName;
    auto note = [&](const std::string& name, uint32_t flag, bool online) {
        if (name.empty()) return;
        if (!want.empty() && lower(name).compare(0, want.size(), want) != 0) return;
        byName[name] |= flag | (online ? kOnline : 0u);
    };

    for (const auto& mbr : gh->getPartyData().members) note(mbr.name, kInGroup, mbr.isOnline != 0);
    for (const auto& mbr : gh->getGuildRoster().members) note(mbr.name, kInGuild, mbr.online);
    for (const auto& c : gh->getContacts()) {
        if (c.isFriend()) note(c.name, kFriend, c.isOnline());
    }

    // `wanted` comes from the caller and nothing bounds it; the names come
    // from a guild roster, which can be a thousand. Room first - pushing past
    // the stack top corrupts the heap rather than raising.
    if (!lua_checkstack(L, wanted + 1)) return 0;
    int pushed = 0;
    for (const auto& [name, flags] : byName) {
        if (pushed >= wanted) break;
        if ((flags & exclude) != 0) continue;
        if (include != 0 && (flags & include) == 0) continue;
        lua_pushstring(L, name.c_str());
        ++pushed;
    }
    return pushed;
}



/// Which row the friends and ignore lists have selected. The client has no
/// opinion about either; they are what the player last clicked.

// SendSystemMessage(text) - put a line in the chat as the client itself would
static int lua_SendSystemMessage(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* msg = luaL_optstring(L, 1, "");
    if (gh && msg && *msg) gh->addSystemChatMessage(msg);
    return 0;
}

// AddOrRemoveFriend(name, note) / AddOrDelIgnore(name) - the slash commands
//
// /friend and /ignore both toggle: naming someone already on the list takes
// them off it. That is what the "OrRemove" and "OrDel" in the names mean, and
// getting it backwards would remove the friend the player was trying to add.
static int lua_AddOrRemoveFriend(lua_State* L) {
    auto* gh = getGameHandler(L);
    const std::string name = luaL_optstring(L, 1, "");
    const std::string note = luaL_optstring(L, 2, "");
    if (!gh || name.empty()) return 0;
    for (const auto& c : gh->getContacts()) {
        if (c.isFriend() && c.name == name) { gh->removeFriend(name); return 0; }
    }
    gh->addFriend(name, note);
    return 0;
}

static int lua_AddOrDelIgnore(lua_State* L) {
    auto* gh = getGameHandler(L);
    const std::string name = luaL_optstring(L, 1, "");
    if (!gh || name.empty()) return 0;
    for (const auto& c : gh->getContacts()) {
        if (c.isIgnored() && c.name == name) { gh->removeIgnore(name); return 0; }
    }
    gh->addIgnore(name);
    return 0;
}

// --- The confirmations that answer another player ---
//
// Every one of these popups already appears: the client fires
// PARTY_INVITE_REQUEST, GUILD_INVITE_REQUEST, RESURRECT_REQUEST and
// DUEL_REQUESTED, and StaticPopup draws them. None of the buttons did anything,
// because the functions behind them were never bound - so an invitation could
// be seen and not taken.
static int lua_AcceptGroup(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->acceptGroupInvite();
    return 0;
}
static int lua_DeclineGroup(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->declineGroupInvite();
    return 0;
}
static int lua_AcceptGuild(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->acceptGuildInvite();
    return 0;
}
static int lua_DeclineGuild(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->declineGuildInvite();
    return 0;
}
static int lua_AcceptResurrect(lua_State* L) {
    // The other end of the same question: whether the popup's Accept button
    // reached this at all. StaticPopup_OnClick decides accept from the
    // button's GetID, so a button answering zero would run OnCancel instead
    // and decline the offer while looking like it accepted.
    LOG_INFO("AcceptResurrect called from the interface");
    if (auto* gh = getGameHandler(L)) gh->acceptResurrect();
    return 0;
}
static int lua_DeclineResurrect(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->declineResurrect();
    return 0;
}
static int lua_AcceptDuel(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->acceptDuel();
    return 0;
}
// A duel is refused by forfeiting it, which is the only way this client has to
// say no and is what the server reads as a decline before it starts.
static int lua_CancelDuel(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->forfeitDuel();
    return 0;
}

// --- Reputation ---
//
// The panel is a list of factions with a bar showing how far through the
// current standing the player is. The bands are the game's own and fixed:
// hated starts at -42000 and exalted at 42000, with the rest between.
namespace {

/// Give or take raid assistant for the group member with this name.
///
/// Names are how the unit popup identifies people here, and the group roster is
/// the only name-to-guid map this client keeps - which is enough, because only
/// a group member can be an assistant.
static void setGroupAssistantByName(lua_State* L, bool apply) {
    auto* gh = getGameHandler(L);
    const char* who = luaL_optstring(L, 1, "");
    if (!gh || !who || !*who) return;
    // A unit token as well: native PromoteToAssistant("raid1") and
    // DemoteAssistant("raid1") change the assistant flag of that member.
    std::string token(who);
    toLowerInPlace(token);
    if (const uint64_t guid = resolveUnitGuid(gh, token); findPartyMember(gh, guid)) {
        gh->setGroupAssistant(guid, apply);
        return;
    }
    for (const auto& m : gh->getPartyData().members) {
        if (m.name != who) continue;
        gh->setGroupAssistant(m.guid, apply);
        return;
    }
    LOG_WARNING(apply ? "PromoteToAssistant" : "DemoteAssistant", ": not a group member: ", who);
}


/// Which guild roster row is selected. Panel state with no counterpart in the
/// game, so it lives here - the same shape as selectedFriend and selectedSkill.
///
/// The getter answered a flat zero and the setter forgot, which is what killed
/// note editing: every dialog that edits a note reads the selection to know
/// whose note it is, and index zero is nobody.
int& selectedGuildRosterRow() { static int row = 0; return row; }

/// The name in a guild roster row, or empty. The note calls take an index and
/// the client's own verbs take a name, so this is where the two meet.
std::string guildRosterNameAt(game::GameHandler* gh, int index) {
    if (!gh || index < 1) return {};
    const auto view = guildRosterView(gh);
    if (index > static_cast<int>(view.size())) return {};
    return view[static_cast<size_t>(index) - 1]->name;
}

/// Whether the player has opted out of loot rolls. The server is told and
/// keeps the real state; nothing sends it back, so it is remembered here for
/// the menu that shows a tick beside it.
bool& optOutOfLoot() { static bool out = false; return out; }

/// Which faction the panel has selected, held as the faction rather than its
/// row: 2.4.3 keeps Darnassus selected when it comes back from Inactive two
/// rows higher, and selects nothing (closing the detail panel) while it sits
/// under the closed Inactive heading. Nothing until a row is clicked: 2.4.3
/// answers 0 before that.
uint32_t& selectedFactionId() {
    static uint32_t selected = 0;
    return selected;
}

}  // namespace

// --- Gossip quest lists ---
//
// Which of an NPC's quests are on offer and which are already taken is decided
// by the icon the server sent, not by anything the client tracks. The values
// depend on the expansion and share classification with quest_handler.cpp.
// Keep both consumers in step, since a quest sorted into
// the wrong list is offered twice or not at all.
namespace {

/// Daily quests take a different icon in the list. Protocol-defined, WotLK.
constexpr uint32_t kQuestFlagsDaily = 0x1000;

bool gossipQuestIsAvailable(lua_State* L, uint32_t icon)   { return wowee::game::gossipQuestState(icon, interfaceVersion(L) >= 20000 && interfaceVersion(L) < 30000) == wowee::game::GossipQuestState::Available; }
bool gossipQuestIsCompletable(lua_State* L, uint32_t icon) { return wowee::game::gossipQuestState(icon, interfaceVersion(L) >= 20000 && interfaceVersion(L) < 30000) == wowee::game::GossipQuestState::Completable; }
bool gossipQuestIsIncomplete(lua_State* L, uint32_t icon)  { return wowee::game::gossipQuestState(icon, interfaceVersion(L) >= 20000 && interfaceVersion(L) < 30000) == wowee::game::GossipQuestState::Incomplete; }
/// Taken already, finished or not - which is one list in the gossip window.
bool gossipQuestIsActive(lua_State* L, uint32_t icon) {
    return gossipQuestIsIncomplete(L, icon) || gossipQuestIsCompletable(L, icon);
}

/// The i-th quest of one kind, or null past the end. One walk shared by
/// everything that indexes these lists, so they cannot disagree about which
/// quest is second.
const game::GossipQuestItem* gossipQuestAt(lua_State* L, bool available, int index) {
    auto* gh = getGameHandler(L);
    if (!gh || index < 1) return nullptr;
    int seen = 0;
    for (const auto& q : gh->getCurrentGossip().quests) {
        const bool matches = available ? gossipQuestIsAvailable(L, q.questIcon)
                                       : gossipQuestIsActive(L, q.questIcon);
        if (matches && ++seen == index) return &q;
    }
    return nullptr;
}

int countGossipQuests(lua_State* L, bool available) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    int n = 0;
    for (const auto& q : gh->getCurrentGossip().quests) {
        if (available ? gossipQuestIsAvailable(L, q.questIcon)
                      : gossipQuestIsActive(L, q.questIcon)) ++n;
    }
    return n;
}

int pushGossipQuestTitle(lua_State* L, bool available) {
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    const auto* q = gossipQuestAt(L, available, index);
    lua_pushstring(L, q ? q->title.c_str() : "");
    return 1;
}

/// Index into whichever of the two lists the caller means, then ask for that
/// quest by id - the position in the filtered list is not the position in the
/// packet, so the id is the only thing safe to send.
int selectGossipQuestAt(lua_State* L, bool available) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || index < 1) return 0;
    int seen = 0;
    for (const auto& q : gh->getCurrentGossip().quests) {
        const bool matches = available ? gossipQuestIsAvailable(L, q.questIcon)
                                       : gossipQuestIsActive(L, q.questIcon);
        if (!matches) continue;
        if (++seen != index) continue;
        gh->selectGossipQuest(q.questId, /*activeOverride=*/!available);
        return 0;
    }
    return 0;
}

}  // namespace

// --- GM tickets ---
//
// GetGMTicket asks; it does not answer. The reply arrives as UPDATE_TICKET,
// fired from the SMSG_GMTICKET_GETTICKET handler, with no arguments at all when
// there is no ticket - which is how the help frame tells the two apart.

// GetGMTicket() → asks the server what ticket this player has open
static int lua_GetGMTicket(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->requestGmTicket();
    return 0;
}

// NewGMTicket(text, needResponse) → opens one
static int lua_NewGMTicket(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const char* text = luaL_checkstring(L, 1);
    // needResponse is not carried by the packet this client sends, so it is
    // read and dropped rather than quietly changing what is submitted.
    gh->submitGmTicket(text);
    return 0;
}

// DeleteGMTicket() → withdraws it
static int lua_DeleteGMTicket(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->deleteGmTicket();
    return 0;
}

// --- Icon pickers ---
//
// The macro frame and the guild bank tab dialog are both grids over the same
// list of icons: how many, then one at a time by index. WoW numbers them from
// one, and the first is the question mark every unset macro shows.

static const std::vector<std::string>* iconList(lua_State* L) {
    auto* services = getLuaServices(L);
    if (!services || !services->listIconTextures) return nullptr;
    return &services->listIconTextures();
}

static const std::vector<std::string>* itemIconList(lua_State* L) {
    auto* services = getLuaServices(L);
    if (!services) return nullptr;
    if (services->listItemIconTextures) return &services->listItemIconTextures();
    if (services->listIconTextures) return &services->listIconTextures();
    return nullptr;
}

static int lua_GetNumMacroIcons(lua_State* L) {
    const auto* icons = iconList(L);
    lua_pushnumber(L, icons ? static_cast<double>(icons->size()) : 0.0);
    return 1;
}

// GetMacroIconInfo(index) → a texture path, or nil past the end
static int lua_GetMacroIconInfo(lua_State* L) {
    const auto* icons = iconList(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!icons || index < 1 || index > static_cast<int>(icons->size())) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, (*icons)[static_cast<size_t>(index - 1)].c_str());
    return 1;
}

static int lua_GetNumMacroItemIcons(lua_State* L) {
    const auto* icons = itemIconList(L);
    lua_pushnumber(L, icons ? static_cast<double>(icons->size()) : 0.0);
    return 1;
}

static int lua_GetMacroItemIconInfo(lua_State* L) {
    const auto* icons = itemIconList(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!icons || index < 1 || index > static_cast<int>(icons->size())) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, (*icons)[static_cast<size_t>(index - 1)].c_str());
    return 1;
}

// ── Guild and arena charters ──────────────────────────────────────────
//
// Every one of these was missing while the client underneath had the whole
// flow: it parses the signature list, tracks who has signed, and its own popup
// signs and turns in. SMSG_PETITION_SHOW_SIGNATURES already fires PETITION_SHOW,
// so the interface's frame opened on cue and then raised on the first call it
// made, which is worse than never opening.
//
// This client only ever holds a guild charter - arena charters are bought
// through a registrar it does not implement - so the type is reported as
// "guild" rather than guessed from the signature count. Saying "arena" wrongly
// would relabel the whole frame and ask for a team size that is not there.

/// The petition currently being shown, or nullptr when there is none.
static const game::PetitionInfo* shownPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return nullptr;
    const auto& info = gh->getPetitionInfo();
    return info.petitionGuid != 0 ? &info : nullptr;
}

// GetPetitionInfo() → type, title, bodyText, maxSignatures, originatorName,
//                     isOriginator, minSignatures
static int lua_GetPetitionInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    if (!gh || !info) return 0;
    const bool isOwner = info->ownerGuid == gh->getPlayerGuid();
    const std::string& owner = gh->lookupName(info->ownerGuid);
    // The heading and both confirmations branch on this, so a charter called
    // a guild charter when it is an arena one is wrong twice over. The query
    // reply says which; until it lands, guild is the commoner answer.
    lua_pushstring(L, info->isArena ? "arena" : "guild");
    lua_pushstring(L, info->guildName.c_str());
    lua_pushstring(L, "");                                   // body text: not sent
    lua_pushnumber(L, info->signaturesRequired);
    lua_pushstring(L, owner.empty() ? "Unknown" : owner.c_str());
    lua_pushboolean(L, isOwner ? 1 : 0);
    lua_pushnumber(L, info->signaturesRequired);
    return 7;
}

// CanSignPetition() → whether the Sign button should be live.
//
// The originator cannot sign their own charter, and neither can someone who
// already has. Both are answered from the signature list rather than assumed,
// so the button greys out the moment the server confirms the signature.
static int lua_CanSignPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    if (!gh || !info) { lua_pushboolean(L, 0); return 1; }
    const uint64_t me = gh->getPlayerGuid();
    if (info->ownerGuid == me) { lua_pushboolean(L, 0); return 1; }
    for (const auto& sig : info->signatures) {
        if (sig.playerGuid == me) { lua_pushboolean(L, 0); return 1; }
    }
    lua_pushboolean(L, info->signatureCount < info->signaturesRequired ? 1 : 0);
    return 1;
}

static int lua_GetNumPetitionNames(lua_State* L) {
    const auto* info = shownPetition(L);
    lua_pushnumber(L, info ? static_cast<double>(info->signatures.size()) : 0.0);
    return 1;
}

// GetPetitionNameInfo(index) → the signer's name.
//
// Only GUIDs come down the wire, so the name is resolved the same way this
// client's own popup resolves it. A signer who has never been seen has no name
// to give, and the row says so rather than going blank.
static int lua_GetPetitionNameInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || !info || index < 1 || index > static_cast<int>(info->signatures.size())) {
        lua_pushnil(L);
        return 1;
    }
    const std::string& name = gh->lookupName(info->signatures[static_cast<size_t>(index - 1)].playerGuid);
    lua_pushstring(L, name.empty() ? "Unknown" : name.c_str());
    return 1;
}

static int lua_SignPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (const auto* info = shownPetition(L); gh && info) gh->signPetition(info->petitionGuid);
    return 0;
}

// OfferPetition() → hand the charter to the current target to sign.
//
// The interface offers this only to the originator, which matches the server:
// nobody else can present someone else's charter.
static int lua_OfferPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    if (!gh || !info) return 0;
    const uint64_t target = gh->getTargetGuid();
    if (target == 0) {
        gh->addUIError("You have no target.");
        return 0;
    }
    gh->offerPetition(info->petitionGuid, target);
    return 0;
}

static int lua_ClosePetition(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->clearPetitionSignaturesUI();
    return 0;
}

// GetNumGuildEvents() / GetGuildEventInfo(i) → the guild's event log.
//
// The log arrives as MSG_GUILD_EVENT_LOG_QUERY and is parsed against
// AzerothCore's own writer rather than guessed - see handleGuildEventLog.
//
// GetGuildEventInfo answers type, player1, player2, rank, year, month, day,
// hour. The wire sends an age in seconds, not a date, so the four time fields
// are derived from it the way the interface expects them: year and month count
// backwards from now in whole units, day is days-ago within the month, hour is
// hours-ago within the day. That is what FriendsFrame formats, and it is why a
// log entry reads "3 days ago" rather than a calendar date.
static int lua_GetNumGuildEvents(lua_State* L) {
    auto* gh = getGameHandler(L);
    // Asked for the first time it is wanted, because nothing else asks.
    //
    // The whole chain is here - MSG_GUILD_EVENT_LOG_QUERY goes out,
    // handleGuildEventLog reads the reply and fires GUILD_EVENT_LOG_UPDATE,
    // and friendsframe registers for it - with one link missing at each end.
    // FrameXML would have made the request from ToggleGuildEventLog, and
    // Blizzard commented that line out, so opening the tab asked nobody for
    // anything and drew an empty log.
    //
    // GuildEventLog_Update calls this first, so the tab opening is what sends
    // it: empty log, request, reply, event, and the update runs again with
    // entries. Once per session, so a guild with genuinely no events does not
    // ask again every time the tab is drawn.
    static bool asked = false;
    if (gh && !asked && gh->getGuildEventLog().empty() && gh->isInGuild()) {
        asked = true;
        gh->requestGuildEventLog();
    }
    lua_pushnumber(L, gh ? static_cast<double>(gh->getGuildEventLog().size()) : 0.0);
    return 1;
}

static int lua_GetGuildEventInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh) return luaReturnNil(L);
    const auto& log = gh->getGuildEventLog();
    if (index < 1 || index > static_cast<int>(log.size())) return luaReturnNil(L);
    const auto& e = log[static_cast<size_t>(index - 1)];

    static const char* kTypes[] = {
        "", "invite", "join", "promote", "demote", "remove", "quit"
    };
    lua_pushstring(L, (e.type < 7) ? kTypes[e.type] : "");
    lua_pushstring(L, gh->lookupName(e.playerGuid).c_str());
    lua_pushstring(L, e.otherGuid ? gh->lookupName(e.otherGuid).c_str() : "");
    lua_pushnumber(L, e.newRank);

    // Whole units of age, largest first, each within its parent.
    const uint32_t secs = e.secondsAgo;
    lua_pushnumber(L, secs / (365u * 86400u));            // years ago
    lua_pushnumber(L, (secs / (30u * 86400u)) % 12u);     // months within the year
    lua_pushnumber(L, (secs / 86400u) % 30u);             // days within the month
    lua_pushnumber(L, (secs / 3600u) % 24u);              // hours within the day
    return 8;
}

namespace {

/// The pet spell a name refers to, or zero. Named rather than numbered because
/// the autocast slash commands pass what the player typed.
uint32_t petSpellByName(game::GameHandler* gh, const char* name) {
    if (!gh || !name || !*name) return 0;
    std::string want(name);
    toLowerInPlace(want);
    for (uint32_t id : gh->getPetSpells()) {
        std::string have = gh->getSpellName(id);
        toLowerInPlace(have);
        if (have == want) return id;
    }
    return 0;
}

/// Put a pet spell's autocast into a definite state.
int setPetAutocastByName(lua_State* L, bool on) {
    auto* gh = getGameHandler(L);
    const uint32_t id = petSpellByName(gh, luaL_optstring(L, 1, ""));
    if (gh && id != 0 && gh->isPetSpellAutocast(id) != on) {
        gh->togglePetSpellAutocast(id);
    }
    return 0;
}

}  // namespace

void registerSocialLuaAPI(lua_State* L) {
    static const struct { const char* name; lua_CFunction func; } api[] = {
                {"BNGetNumFriends",     lua_BNGetNumFriends},
                {"BNConnected",              lua_BNFalse},
                {"BNIsSelf",                 lua_BNFalse},
                {"BNGetMatureLanguageFilter", lua_BNFalse},
                {"BNGetNumBlocked",          lua_BNZero},
                {"BNGetNumBlockedToons",     lua_BNZero},
                {"BNGetNumFriendToons",      lua_BNZero},
                {"BNGetSelectedFriend",      lua_BNZero},
                {"BNGetSelectedBlock",       lua_BNZero},
                {"BNGetSelectedToonBlock",   lua_BNZero},
                {"BNGetNumFOF",              lua_BNTwoZeros},
                {"BNGetBlockedInfo",         lua_BNNilRow<2>},
                {"BNGetBlockedToonInfo",     lua_BNNilRow<2>},
                {"BNGetFOFInfo",             lua_BNNilRow<4>},
                {"BNGetInfo",                lua_BNNilRow<5>},
                {"BNGetFriendToonInfo",      lua_BNNilRow<12>},
                {"BNGetCustomMessageTable",  lua_BNCustomMessageTable},
                // The verbs. Nothing to send them to, and a name that is not
                // there raises where a verb that does nothing simply does
                // nothing - which is the truth for a client with no
                // Battle.net.
                {"BNSetSelectedFriend",      lua_BNNothing},
                {"BNSetSelectedBlock",       lua_BNNothing},
                {"BNSetSelectedToonBlock",   lua_BNNothing},
                {"BNSetBlocked",             lua_BNNothing},
                {"BNSetCustomMessage",       lua_BNNothing},
                {"BNSetFriendNote",          lua_BNNothing},
                {"BNSetAFK",                 lua_BNNothing},
                {"BNSetDND",                 lua_BNNothing},
                {"BNSendFriendInvite",       lua_BNNothing},
                {"BNSendFriendInviteByID",   lua_BNNothing},
                {"BNDeclineFriendInvite",    lua_BNNothing},
                {"BNRemoveFriend",           lua_BNNothing},
                {"BNReportPlayer",           lua_BNNothing},
                {"BNCreateConversation",     lua_BNNothing},
                {"GetGMTicket",         lua_GetGMTicket},
                // UpdateGMTicket(text) - rewrite the ticket already open.
                // Creating one carries the player's position because a new
                // ticket records where it was raised; editing does not move it,
                // and the request is the text alone.
                {"UpdateGMTicket", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* text = luaL_optstring(L, 1, "");
            if (gh && text && *text) gh->updateGmTicket(text);
            return 0;
        }},
                {"GetNumMacroIcons",    lua_GetNumMacroIcons},
                {"GetMacroIconInfo",    lua_GetMacroIconInfo},
                {"GetNumGuildEvents",   lua_GetNumGuildEvents},
                {"GetGuildEventInfo",   lua_GetGuildEventInfo},
                {"GetPetitionInfo",     lua_GetPetitionInfo},
                {"CanSignPetition",     lua_CanSignPetition},
                {"GetNumPetitionNames", lua_GetNumPetitionNames},
                {"GetPetitionNameInfo", lua_GetPetitionNameInfo},
                {"SignPetition",        lua_SignPetition},
                {"OfferPetition",       lua_OfferPetition},
                {"ClosePetition",       lua_ClosePetition},
                // GMResponseResolve() - the "close this reply" button on a GM
                // ticket's answer. An empty packet; the server replies by
                // deciding whether to ask for a survey. Unbound, the button
                // raised and the reply could not be dismissed.
                {"GMResponseResolve", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->resolveGMResponse();
            return 0;
        }},
                // GetPetitionItemInfo(index) → name, texture, price.
                //
                // The arena registrar prices whichever tab is open, and its
                // three tabs are the three charters the vendor listed - the
                // two, three and five person teams. It calls this on opening a
                // tab and waits for a callback when the answer is nothing,
                // which is what happens before the item query comes back.
                {"GetPetitionItemInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 1)) - 1;
            uint32_t itemId = 0, displayId = 0, cost = 0;
            if (!gh || !gh->getPetitionCharter(index, itemId, displayId, cost)) return 0;
            const auto* info = gh->getItemInfo(itemId);
            if (!info || !info->valid) { gh->ensureItemInfo(itemId); return 0; }
            lua_pushstring(L, info->name.c_str());
            lua_pushstring(L, gh->getItemIconPath(
                displayId ? displayId : info->displayInfoId).c_str());
            lua_pushnumber(L, cost);
            return 3;
        }},
                // TurnInArenaPetition(teamSize, bgR, bgG, bgB, iconStyle,
                //                     iconR, iconG, iconB, borderStyle,
                //                     borderR, borderG, borderB)
                //
                // ArenaRegistrarFrame.lua:199 submits the team size (2, 3, 5)
                // and banner design from PVPBannerFrame. Unlike guild charters
                // (type 9, 8-byte GUID only), HandleTurnInPetitionOpcode reads
                // five trailing uint32 fields (background, icon, iconColor,
                // border, borderColor) for arena charters and calls SetEmblem.
                {"TurnInArenaPetition", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const int teamSize = static_cast<int>(luaL_optnumber(L, 1, 0));
            uint32_t charterItemId = 0;
            if (teamSize == 2) charterItemId = 23560;
            else if (teamSize == 3) charterItemId = 23561;
            else if (teamSize == 5) charterItemId = 23562;

            uint64_t petitionGuid = 0;
            if (charterItemId != 0) {
                const auto& inv = gh->getInventory();
                for (int i = 0; i < inv.getBackpackSize() && petitionGuid == 0; ++i) {
                    if (inv.getBackpackSlot(i).item.itemId == charterItemId) {
                        petitionGuid = gh->getBackpackItemGuid(i);
                    }
                }
                for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS && petitionGuid == 0; ++b) {
                    for (int sl = 0; sl < inv.getBagSize(b) && petitionGuid == 0; ++sl) {
                        if (inv.getBagSlot(b, sl).item.itemId == charterItemId) {
                            petitionGuid = gh->getBagItemGuid(b, sl);
                        }
                    }
                }
            }
            if (petitionGuid == 0) {
                petitionGuid = gh->getPetitionInfo().petitionGuid;
            }
            if (petitionGuid == 0) return 0;

            auto packArgb = [](double r, double g, double b) -> uint32_t {
                auto toByte = [](double c) -> uint32_t {
                    if (!(c > 0.0)) return 0u;
                    if (c >= 1.0) return 255u;
                    return static_cast<uint32_t>(c * 255.0 + 0.5);
                };
                return 0xFF000000u | (toByte(r) << 16) | (toByte(g) << 8) | toByte(b);
            };
            const uint32_t bgColor = packArgb(luaL_optnumber(L, 2, 0.0),
                                              luaL_optnumber(L, 3, 0.0),
                                              luaL_optnumber(L, 4, 0.0));
            const uint32_t iconStyle =
                static_cast<uint32_t>(static_cast<int32_t>(luaL_optnumber(L, 5, 0.0)));
            const uint32_t iconColor = packArgb(luaL_optnumber(L, 6, 0.0),
                                                luaL_optnumber(L, 7, 0.0),
                                                luaL_optnumber(L, 8, 0.0));
            const uint32_t borderStyle =
                static_cast<uint32_t>(static_cast<int32_t>(luaL_optnumber(L, 9, 0.0)));
            const uint32_t borderColor = packArgb(luaL_optnumber(L, 10, 0.0),
                                                  luaL_optnumber(L, 11, 0.0),
                                                  luaL_optnumber(L, 12, 0.0));

            gh->turnInArenaPetition(petitionGuid, bgColor, iconStyle, iconColor,
                                    borderStyle, borderColor);
            return 0;
        }},
                // --- The guild registrar ---
                //
                // Reachable since PETITION_SHOWLIST started firing an event,
                // which is what made these three matter: the panel opened and
                // its Purchase button raised.
                //
                // BuyGuildCharter takes the name typed into the frame; the
                // vendor is whichever one this client is standing at.
                {"BuyGuildCharter", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name) gh->buyPetition(gh->getPetitionNpcGuid(), name);
            return 0;
        }},
                // BuyPetition(index, name) - the arena registrar's Purchase.
                // The index is the tab that was open, which is the arena slot
                // plus one, and it is the only thing telling the server a
                // five-person charter from a two-person one.
                {"BuyPetition", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 1));
            const char* name = luaL_optstring(L, 2, "");
            if (gh && name && *name && index >= 1)
                gh->buyPetition(gh->getPetitionNpcGuid(), name,
                                static_cast<uint32_t>(index));
            return 0;
        }},
                {"CloseGuildRegistrar", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closePetitionVendor();
            return 0;
        }},
                // What the charter costs, in copper, as the offer said. This
                // was noise until the showlist was read properly: the count is
                // one byte and there is an index in front of every charter,
                // and reading neither put the cost three bytes out.
                {"GetGuildCharterCost", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getPetitionCost() : 0);
            return 1;
        }},
                // RenamePetition(name) - the Accept on the rename dialog,
                // which is how a charter gets the guild or team name it will
                // be turned in under. The petition being renamed is the one
                // whose window is open.
                {"RenamePetition", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* newName = luaL_optstring(L, 1, "");
            if (gh && newName && *newName) {
                gh->renamePetition(gh->getPetitionInfo().petitionGuid, newName);
            }
            return 0;
        }},
                // --- Arena team invitations, and disbanding one ---
                //
                // All three sit on a static popup's buttons, so each was a
                // raise on the click rather than on the window: the invite
                // arrived, the dialog appeared, and answering it took the
                // interface down. Accept and decline carry no payload; the
                // server answers from the invite it is already holding.
                {"AcceptArenaTeam", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->acceptArenaTeamInvite();
            return 0;
        }},
                {"DeclineArenaTeam", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->declineArenaTeamInvite();
            return 0;
        }},
                {"ArenaTeamDisband", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L))
                gh->disbandArenaTeam(static_cast<uint32_t>(luaL_optnumber(L, 1, 0)));
            return 0;
        }},
                // DeclineInvite(name) - the group invite popup's Decline.
                // The same refusal DeclineGroup sends; the name is which
                // invite the dialog was showing, and this client only ever
                // holds one.
                {"DeclineInvite",       lua_DeclineGroup},
                // ComplainInboxItem(index) - reporting a mail as spam.
                //
                // Type 0 is mail, and the three values after the sender are
                // the ones the server logs and ignores: a zero, the mail's own
                // id, and another zero.
                {"ComplainInboxItem", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            if (!gh) return 0;
            const auto& inbox = gh->getMailInbox();
            if (index < 0 || index >= static_cast<int>(inbox.size())) return 0;
            gh->reportMailSpam(inbox[index].senderGuid, inbox[index].messageId);
            return 0;
        }},
                // ComplainChat(lineID) - reporting a chat line as spam.
                //
                // The line id is a chat frame's own numbering for a message it
                // is still holding, and this client keeps no such number: the
                // report would have to name the sender, the language, the
                // channel and the text, and none of that can be recovered from
                // an id nothing recorded. Sending it with a zero guid would
                // report nobody, which is worse than not sending - so this
                // takes the click and does nothing, and the popup closes.
                // Report a chat line as spam. The unit menu offers it on a
                // right-click of a name in chat and hands back the line id from
                // the player link; the popup that confirms it calls this with
                // the same id.
                //
                // The report itself was already built - CMSG_COMPLAIN, which
                // this server has a real handler for - and reachable only from
                // this client's own window, because every chat line carried the
                // id zero and CanComplainChat is asked about that id before the
                // entry is shown at all.
                {"ComplainChat", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t lineId = static_cast<uint32_t>(luaL_optnumber(L, 1, 0));
            if (!gh || lineId == 0) return 0;
            const uint64_t guid = gh->chatLineSender(lineId);
            if (guid != 0) gh->reportPlayer(guid, "");
            return 0;
        }},
                // The petition *vendor* - the guild master or arena
                // registrar offering a charter - as opposed to the charter
                // itself, which ClosePetition above shuts. Both windows read
                // different state, so closing one has to close the other.
                {"ClosePetitionVendor", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closePetitionVendor();
            return 0;
        }},
                // HasFilledPetition() gates the arena registrar's turn-in
                // buttons. Whether a charter has *enough* signatures is not
                // something this client is told - SMSG_PETITION_SHOW_SIGNATURES
                // carries a count, but only for the charter whose window is
                // open, and the required number lives in the server's own
                // config. What can be answered is whether the player is
                // carrying a charter at all, which is the question that
                // decides whether those buttons could ever do anything: an
                // unfilled one is refused by the server with its own error,
                // where hiding the button leaves no way to find out.
                {"HasFilledPetition", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Guild Charter, then the 2v2, 3v3 and 5v5 arena charters. Fixed
            // ids in every expansion that has them.
            static const uint32_t kCharters[] = {5863, 23560, 23561, 23562};
            bool carrying = false;
            if (gh) {
                const auto& inv = gh->getInventory();
                for (uint32_t id : kCharters) {
                    for (int i = 0; i < inv.getBackpackSize() && !carrying; ++i)
                        carrying = inv.getBackpackSlot(i).item.itemId == id;
                    for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS && !carrying; ++b)
                        for (int sl = 0; sl < inv.getBagSize(b) && !carrying; ++sl)
                            carrying = inv.getBagSlot(b, sl).item.itemId == id;
                    if (carrying) break;
                }
            }
            lua_pushboolean(L, carrying ? 1 : 0);
            return 1;
        }},
                // CloseTabardCreation() - the tabard designer shutting itself
                // when ShowUIPanel could not put it on screen.
                //
                // Nothing to close. This client has no tabard window and no
                // tabard session: MSG_TABARDVENDOR_ACTIVATE is not handled and
                // OPEN_TABARD_FRAME is never fired, so TabardFrame is only
                // reachable through its own close path - which is this, and
                // which raised. A no-op is the honest shape of that until the
                // vendor side exists; answering it wrongly would be inventing
                // a session to end.
                {"CloseTabardCreation", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closeTabardCreation();
            return 0;
        }},
                // TBC 2.4.3 GuildBankPopupFrame and item macros pick from the
                // INV_* item icon list (3106 entries: INV_Misc_QuestionMark + INV_*),
                // distinct from GetMacroIconInfo's Ability_*/Spell_* list (780).
                {"GetNumMacroItemIcons", lua_GetNumMacroItemIcons},
                {"GetMacroItemIconInfo", lua_GetMacroItemIconInfo},
                {"NewGMTicket",         lua_NewGMTicket},
                {"DeleteGMTicket",      lua_DeleteGMTicket},
                // The long-form guild information, which is a different field
                // from the message of the day and has its own opcode. The
                // roster already carries the current text.
                {"GetGuildInfoText", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return luaReturnNil(L);
            lua_pushstring(L, gh->getGuildRoster().guildInfo.c_str());
            return 1;
        }},
                {"SetGuildInfoText", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* text = luaL_optstring(L, 1, "");
            if (gh && text) gh->setGuildInfoText(text);
            return 0;
        }},
                {"SaveGuildRoster", [](lua_State* L) -> int {
            (void)L;
            return 0;
        }},
                {"GetVoiceSessionMemberInfoBySessionID", [](lua_State* L) -> int {
            return luaReturnNil(L);
        }},
                // Whether the roster lists members who are offline. A display
                // choice the client does not keep, and the roster it is given
                // holds everyone either way - so the list shows them, which is
                // what answering true says.
                {"GetGuildRosterShowOffline", [](lua_State* L) -> int {
            lua_pushboolean(L, guildShowOffline() ? 1 : 0);
            return 1;
        }},
                {"SetGuildRosterShowOffline", [](lua_State* L) -> int {
            // 1 or 0 from SHOW_OFFLINE_GUILD_MEMBERS, and 0 is true in Lua:
            // read as a boolean, clearing the tick kept the offline members
            // listed (pair 11).
            guildShowOffline() = lua_isnumber(L, 1) ? lua_tonumber(L, 1) != 0
                                                    : lua_toboolean(L, 1) != 0;
            return 0;
        }},
                // SortWho(field) - name, zone, guild, race, level, class or
                // group, from a column header or the sort dropdown. Same
                // contract as SortGuildRoster: the same field twice reverses.
                {"SortWho", [](lua_State* L) -> int {
            sortWhoBy(luaL_optstring(L, 1, "name"));
            // As with the guild roster: the headers and the dropdown call
            // SortWho alone and the list redraws on WHO_LIST_UPDATE, which
            // 2.4.3 fires inside the call (pair 11).
            if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("WHO_LIST_UPDATE", {});
            return 0;
        }},
                // Voice again: nothing can be muted, so nothing is added to the
                // list and there is no list to update.
                // The last two the social frame reaches for, both belonging to
                // systems this server has no counterpart to: Battle.net
                // presence, and picking which voice channel is live.
                {"GetAutoCompletePresenceID", [](lua_State* L) -> int { return luaReturnNil(L); }},
                {"SetActiveVoiceChannelBySessionID", [](lua_State* L) -> int { (void)L; return 0; }},
                {"AddMute",         [](lua_State* L) -> int { (void)L; return 0; }},
                {"MutedList_Update", [](lua_State* L) -> int { (void)L; return 0; }},

                // ---- Guild rank permissions ----
                //
                // SMSG_GUILD_ROSTER carries a rights bitmask per rank and names
                // which rank each member holds. Both were already parsed and
                // stored; nothing read them, so every one of these answered
                // through the missing-API fallback and the guild panel offered
                // actions the player may not have.
                //
                // The bits are the server's own: invite 0x10, remove 0x20,
                // promote 0x80, demote 0x100, set MOTD 0x1000, edit public note
                // 0x2000, view officer note 0x4000, edit officer note 0x8000.
                {"CanGuildInvite",      [](lua_State* L) -> int { return luaGuildRight(L, 0x00000010u); }},
                {"CanGuildRemove",      [](lua_State* L) -> int { return luaGuildRight(L, 0x00000020u); }},
                {"CanGuildPromote",     [](lua_State* L) -> int { return luaGuildRight(L, 0x00000080u); }},
                {"CanGuildDemote",      [](lua_State* L) -> int { return luaGuildRight(L, 0x00000100u); }},
                {"CanEditMOTD",         [](lua_State* L) -> int { return luaGuildRight(L, 0x00001000u); }},
                {"CanEditPublicNote",   [](lua_State* L) -> int { return luaGuildRight(L, 0x00002000u); }},
                {"CanViewOfficerNote",  [](lua_State* L) -> int { return luaGuildRight(L, 0x00004000u); }},
                {"CanEditOfficerNote",  [](lua_State* L) -> int { return luaGuildRight(L, 0x00008000u); }},
                {"CanEditGuildInfo",    [](lua_State* L) -> int { return luaGuildRight(L, 0x00010000u); }},

                // GetGuildRosterLastOnline(index) → how long since that member
                // was last seen, as years, months, days, hours.
                {"GetGuildRosterLastOnline", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || idx < 1) return luaReturnNil(L);
            const auto view = guildRosterView(gh);
            if (idx > static_cast<int>(view.size())) return luaReturnNil(L);
            // Nothing for a member who is on: 2.4.3 answers no values for
            // them and four for an offline one (pair 11).
            if (view[static_cast<size_t>(idx) - 1]->online) return 0;
            // The roster reports it in days, fractionally.
            const float days = view[static_cast<size_t>(idx) - 1]->lastOnline;
            const int totalDays = static_cast<int>(days);
            lua_pushnumber(L, totalDays / 365);          // years
            lua_pushnumber(L, (totalDays % 365) / 30);   // months
            lua_pushnumber(L, (totalDays % 365) % 30);   // days
            lua_pushnumber(L, static_cast<int>((days - totalDays) * 24.0f)); // hours
            return 4;
        }},
                // GetGuildEventInfo is registered once, further up, with the
                // implementation that reads the log. A second entry here
                // answered nil and, being later, won - so the reader above it
                // could never run and the tab was empty whatever arrived. The
                // note that stood here said the request is never made, which
                // was true of the request and not of the reader.
                // One realm, so everyone is on it.
                {"UnitIsSameServer", [](lua_State* L) -> int { lua_pushboolean(L, 1); return 1; }},
                // Recruit-a-Friend summoning, which needs a linked account.
                {"CanSummonFriend", luaReturnFalse},
                {"SummonFriend",    [](lua_State* L) -> int { (void)L; return 0; }},
                {"GetNumMutes",     [](lua_State* L) -> int {
            lua_pushnumber(L, mutesView(getGameHandler(L)).size());
            return 1;
        }},
                {"GetSelectedMute", [](lua_State* L) -> int {
            lua_pushnumber(L, rowOf(mutesView(getGameHandler(L)), selectedMuteGuid()));
            return 1;
        }},
                {"SetSelectedMute", [](lua_State* L) -> int {
            selectedMuteGuid() = guidAtRow(mutesView(getGameHandler(L)), static_cast<int>(luaL_optnumber(L, 1, 0)));
            return 0;
        }},
                {"GetMuteName",     [](lua_State* L) -> int {
            const auto view = mutesView(getGameHandler(L));
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (index < 1 || index > static_cast<int>(view.size())) {
                lua_pushstring(L, "Unknown");
                return 1;
            }
            lua_pushstring(L, view[static_cast<size_t>(index) - 1]->name.c_str());
            return 1;
        }},
                {"DelMute",         [](lua_State* L) -> int { (void)L; return 0; }},
                // GetGuildBankTabPermissions(tab) → canView, canDeposit,
                //   canUpdateText, withdrawPerDay
                //
                // The roster carries these per rank per tab; they were read
                // past to stay aligned with the packet and discarded. The bits
                // are view 0x01, deposit 0x02, update text 0x04.
                {"GetGuildBankTabPermissions", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || tab < 1 || tab > 6) return luaReturnNil(L);
            const auto& roster = gh->getGuildRoster();
            const int sel = gh->getSelectedGuildRank();
            if (sel < 1 || sel > static_cast<int>(roster.ranks.size())) return luaReturnNil(L);
            const auto& rank = roster.ranks[static_cast<size_t>(sel) - 1];
            const uint32_t flags = rank.bankTabRights[static_cast<size_t>(tab) - 1];
            lua_pushboolean(L, (flags & 0x01u) ? 1 : 0);   // 1: canView
            lua_pushboolean(L, (flags & 0x02u) ? 1 : 0);   // 2: canDeposit
            lua_pushboolean(L, (flags & 0x04u) ? 1 : 0);   // 3: canUpdateText
            lua_pushnumber(L, static_cast<int32_t>(rank.bankTabSlotsPerDay[static_cast<size_t>(tab) - 1]));
            return 4;
        }},
                // GetGuildBankWithdrawLimit() → gold per day for the selected
                // rank. The roster calls it goldLimit and it was already parsed.
                {"GetGuildBankWithdrawLimit",  [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnumber(L, 0); return 1; }
            const auto& roster = gh->getGuildRoster();
            const int sel = gh->getSelectedGuildRank();
            if (sel < 1 || sel > static_cast<int>(roster.ranks.size())) { lua_pushnumber(L, 0); return 1; }
            lua_pushnumber(L, static_cast<int32_t>(roster.ranks[static_cast<size_t>(sel) - 1].goldLimit));
            return 1;
        }},
                // The three that stage the bank half of a rank edit. Bits are
                // view 0x01, deposit 0x02, update text 0x04 - the same the
                // roster reports.
                {"SetGuildBankTabPermissions", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int tab  = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int perm = static_cast<int>(luaL_optnumber(L, 2, 0));
            // SavePendingGuildBankTabPermissions passes 0 when unchecked, and 0
            // is truthy in Lua.
            const bool on  = lua_isnumber(L, 3) ? (lua_tonumber(L, 3) != 0)
                                                : (lua_toboolean(L, 3) != 0);
            if (!gh || tab < 1 || tab > 6 || perm < 1 || perm > 3) return 0;
            const uint32_t bit = 1u << (perm - 1);
            auto& p = gh->pendingGuildRankRef();
            if (on) p.tabRights[static_cast<size_t>(tab) - 1] |= bit;
            else    p.tabRights[static_cast<size_t>(tab) - 1] &= ~bit;
            return 0;
        }},
                {"SetGuildBankTabWithdraw", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(luaL_optnumber(L, 1, 0));
            const auto n  = static_cast<uint32_t>(luaL_optnumber(L, 2, 0));
            if (!gh || tab < 1 || tab > 6) return 0;
            gh->pendingGuildRankRef().tabSlots[static_cast<size_t>(tab) - 1] = n;
            return 0;
        }},
                {"SetGuildBankWithdrawLimit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->pendingGuildRankRef().goldLimit =
                static_cast<uint32_t>(luaL_optnumber(L, 1, 0));
            return 0;
        }},

                // ---- Mail: invoices, stationery, and the spam report ----
                //
                // GetInboxInvoiceInfo(id) → invoiceType, itemName, playerName,
                //   bid, buyout, deposit, consignment, moneyDelay, etaHour, etaMin
                //
                // This answered ten nils beside a comment saying nothing here
                // parsed an invoice body. Something did: parseAuctionMailBody
                // has been decoding them all along, and this client's own mail
                // window has been printing the breakdown from it. Handing mail
                // over left that behind, so a sale arrived as a letter with the
                // raw colon-separated body and no figures.
                //
                // Found by asking which parsed fields nothing reads.
                // AuctionMailInvoice::ownerGuidLow was one, and a field nobody
                // reads usually means a branch nobody runs.
                {"GetInboxInvoiceInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh) {
                for (int i = 0; i < 10; ++i) lua_pushnil(L);
                return 10;
            }
            // Bound after the null check rather than through a conditional
            // with an empty vector on the other side: that ternary yields a
            // prvalue, so it copies the whole inbox on every call in the case
            // that matters and only looks like it binds a reference.
            const auto& inbox = gh->getMailInbox();
            if (index < 1 || index > static_cast<int>(inbox.size())) {
                for (int i = 0; i < 10; ++i) lua_pushnil(L);
                return 10;
            }
            const auto& mail = inbox[static_cast<size_t>(index) - 1];
            game::AuctionMailInvoice invoice;
            if (mail.messageType != 2 ||
                !game::parseAuctionMailBody(mail.body, invoice)) {
                for (int i = 0; i < 10; ++i) lua_pushnil(L);
                return 10;
            }

            // Which side of the sale this letter is. The auction house sends
            // the buyer a "won" mail and the seller a "sold" one, and the two
            // halves of OpenMail_Update draw entirely different panels from it
            // - the buyer's shows what was paid, the seller's the deposit and
            // the house's cut.
            //
            // The subject carries the response code that says which.
            game::AuctionMailSubject subject;
            const bool haveSubject =
                game::parseAuctionMailSubject(mail.subject, subject);
            // A sold-auction invoice names a deposit and a cut; a purchase
            // does not, which is the difference the panel is drawn from.
            const bool seller = invoice.deposit > 0 || invoice.consignment > 0;
            lua_pushstring(L, seller ? "seller" : "buyer");

            const uint32_t entry = haveSubject ? subject.itemEntry : 0;
            const auto* info = entry ? gh->getItemInfo(entry) : nullptr;
            lua_pushstring(L, info ? info->name.c_str() : "");

            // The other party. Their guid low is what the invoice carries, and
            // the name cache is asked rather than the server: an invoice is
            // read long after the sale and the seller may be anywhere.
            std::string other;
            if (invoice.ownerGuidLow != 0) {
                for (const auto& [guid, name] : gh->getPlayerNameCache()) {
                    if (static_cast<uint32_t>(guid & 0xFFFFFFFFu) != invoice.ownerGuidLow) {
                        continue;
                    }
                    other = name;
                    break;
                }
            }
            // A name, even an unknown one: FrameXML draws the whole panel
            // behind `if ( playerName )`, so answering nothing here would keep
            // it shut for the sake of a label.
            lua_pushstring(L, other.empty() ? "Unknown" : other.c_str());

            lua_pushnumber(L, invoice.bid);
            lua_pushnumber(L, invoice.buyout);
            lua_pushnumber(L, invoice.deposit);
            lua_pushnumber(L, invoice.consignment);
            // The hour the money becomes available, which the server does not
            // send. Nil rather than a guess: the panel guards each of these and
            // shows "not yet sent" without them, which is true.
            lua_pushnil(L);
            lua_pushnil(L);
            lua_pushnil(L);
            return 10;
        }},
                // Stationery is the letterhead a mail is written on. The list
                // is empty - GetNumStationeries answers zero from the counting
                // table in lua_engine.cpp - so the picker has no rows and these
                // are the calls around it.
                //
                // Deliberately NOT bound here. That table records every name it
                // answers for under a "count:" prefix so it stays in the
                // missing-API report, and binding it explicitly would take it
                // out - which is the one thing that report exists to prevent.
                // The stationery list is a real feature this client does not
                // have, and it should keep saying so.
                // Stationery is the paper a letter is written on. There is one
                // - the plain parchment every letter uses unless the player
                // bought something else - and answering that there are none
                // left the popup empty with nothing to pick.
                //
                // That is not cosmetic. SendMailFrame_CanSend counts three
                // things before it will enable the Send button, and one of them
                // is that a stationery has been chosen. With an empty list
                // there was no way to choose one, so the button could never be
                // enabled and no letter could be sent at all.
                //
                // GetStationeryInfo(index) → name, texture, cost. A nil cost
                // means free, which is what the frame draws as no price.
                {"GetStationeryInfo", [](lua_State* L) -> int {
                    if (static_cast<int>(luaL_optnumber(L, 1, 0)) != 1) return luaReturnNil(L);
                    lua_pushstring(L, "Default");
                    // The plain parchment, by the name its art carries:
                    // STATIONERY_PATH..texture.."1" has to reach a file, and
                    // "Default" reached none - so the letter being written had
                    // the same black background the one being read did.
                    lua_pushstring(L, game::stationeryTexture(1, 0));
                    lua_pushnil(L);                 // free
                    return 3;
                }},
                {"GetSelectedStationeryTexture", [](lua_State* L) -> int {
                    lua_pushstring(L, game::stationeryTexture(1, 0));
                    return 1;
                }},
                // Which one is chosen is the frame's business - it keeps the
                // index itself and hands it here. Nothing on this side varies
                // with it while there is only one.
                {"SelectStationery", [](lua_State* L) -> int { (void)L; return 0; }},
                // Guarded with `if ( texture )` before being pasted into a
                // path, so nil leaves the default parchment rather than
                // building a texture name out of nothing.
                // TBC 2.4.3 shows OpenMailReportSpamButton on ordinary player mail
                // from another player (hidden on NPC/AH/GM mail and self-sent mail).
                {"CanComplainInboxItem", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) { lua_pushboolean(L, 0); return 1; }
            const auto& inbox = gh->getMailInbox();
            if (index > static_cast<int>(inbox.size())) { lua_pushboolean(L, 0); return 1; }
            const auto& mail = inbox[static_cast<size_t>(index - 1)];
            const bool canComplain = mail.messageType == 0 &&
                                     mail.senderGuid != 0 &&
                                     mail.senderGuid != gh->getPlayerGuid() &&
                                     !game::isGmStationery(mail.stationeryId);
            lua_pushboolean(L, canComplain ? 1 : 0);
            return 1;
        }},
                // Turning a letter into a keepable item. Called from the mail
                // frame's XML rather than its Lua, which is why a scan of the
                // Lua alone never reported it.
                {"TakeInboxTextItem", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) return 0;
            const auto& inbox = gh->getMailInbox();
            if (index > static_cast<int>(inbox.size())) return 0;
            gh->takeInboxTextItem(inbox[static_cast<size_t>(index - 1)].messageId);
            return 0;
        }},
                // SetSendMailShowing(showing) - the send-mail tab is open, or
                // is not.
                //
                // This client does hold a draft: the letter's attachments live
                // on its side, and clicking an item in a bag attaches it only
                // while the compose frame is up. Discarding this left that flag
                // false for as long as FrameXML owned the mail window, so a
                // click on a bag item went to the branch below it and used the
                // item instead - the food got eaten rather than posted.
                {"SetSendMailShowing", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    if (gh) gh->setMailComposeShowing(lua_toboolean(L, 1) != 0);
                    return 0;
                }},

                // ---- The help frame's GM requests ----
                //
                // There is no GM to reach: tickets are submitted through
                // NewGMTicket, and these three are the paths beside it - asking
                // for a lag report, saying an answer did not help, and polling
                // whether a GM is available. Answered rather than left missing
                // because the help frame calls the last one from its OnLoad.
                // Stuck() - the help frame's "I'm stuck" button.
                //
                // In WoW this casts the Stuck spell, which the server answers
                // by moving the character to a graveyard. Cast rather than
                // stubbed, because the button hides the help frame straight
                // after and a no-op would look like the request was made.
                {"Stuck", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->castSpell(7355);
            return 0;
        }},
                {"GMReportLag", [](lua_State* L) -> int { (void)L; return 0; }},
                {"GMResponseNeedMoreHelp", [](lua_State* L) -> int { (void)L; return 0; }},
                // GetGMStatus() - ask whether the ticket queue is open.
                //
                // A request, not a getter: the answer comes back as
                // UPDATE_GM_STATUS. The help frame calls this from OnShow and
                // waits for the event, so a no-op here meant it waited forever
                // and kept whatever it was last told.
                {"GetGMStatus", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestGmSystemStatus();
            return 0;
        }},

                // ---- Guild rank editing ----
                // GuildControlGetNumRanks() - how many ranks the guild has.
                //
                // This answered zero, and every other verb in this block
                // worked. The panel builds its rank dropdown with
                // `for i = 1, GuildControlGetNumRanks()`, so the loop never ran
                // once: an empty dropdown, no rank to select, and therefore no
                // rank to edit, promote to or demote to. friendsframe also
                // takes `GuildControlGetNumRanks() - 1` as the lowest rank
                // index, which was minus one.
                //
                // Counted from the roster's ranks rather than the ten name
                // slots in the guild query, because that is where
                // GuildControlGetRankFlags reads rights from - a rank listed
                // here whose flags come back empty is worse than one not
                // listed. The query's names fill in before any roster has
                // arrived, and it pads to ten with empty strings, so those are
                // counted only up to the last one that has a name.
                {"GuildControlGetNumRanks", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return luaReturnZero(L);
            const auto& ranks = gh->getGuildRoster().ranks;
            if (!ranks.empty()) {
                lua_pushnumber(L, static_cast<double>(ranks.size()));
                return 1;
            }
            const auto& names = gh->getGuildRankNames();
            size_t named = 0;
            for (size_t i = 0; i < names.size(); ++i)
                if (!names[i].empty()) named = i + 1;
            lua_pushnumber(L, static_cast<double>(named));
            return 1;
        }},
                {"GuildControlGetRankName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || idx < 1) return luaReturnNil(L);
            const auto& ranks = gh->getGuildRankNames();
            if (idx > static_cast<int>(ranks.size())) return luaReturnNil(L);
            lua_pushstring(L, ranks[static_cast<size_t>(idx) - 1].c_str());
            return 1;
        }},
                // GuildControlSetRank(index) - which rank the panel is editing.
                // Remembered rather than sent: GuildControlGetRankFlags below
                // takes no argument, so this is the only thing that says which
                // rank it is being asked about.
                {"GuildControlSetRank", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (gh && idx >= 1) gh->setSelectedGuildRank(idx);
            return 0;
        }},
                // GuildControlGetRankFlags() → one boolean per permission
                // checkbox, in the panel's order. See kGuildRankFlagBits for
                // what that order is and why it is not the mask's.
                //
                // All seventeen, because the consumer loops select('#', ...)
                // and finds each checkbox by counting: an answer thirteen long
                // never reaches boxes 15 and 16, the guild bank's repair and
                // withdraw-gold rights, and WithdrawGoldEditBox_Update enables
                // itself off their checked state. Stopping short does not leave
                // those two clear, it leaves them showing the previous rank's.
                {"GuildControlGetRankFlags", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto& roster = gh->getGuildRoster();
            const int sel = gh->getSelectedGuildRank();
            if (sel < 1 || sel > static_cast<int>(roster.ranks.size())) return 0;
            const uint32_t rights = roster.ranks[static_cast<size_t>(sel) - 1].rights;
            for (uint32_t bit : kGuildRankFlagBits) lua_pushboolean(L, (rights & bit) ? 1 : 0);
            return static_cast<int>(kGuildRankFlagCount);
        }},
                // CONFIRM_BUY_GUILDBANK_TAB's accept, from the guild bank's
                // "purchase tab" button. Same story: the packet builder and
                // the handler verb were both here already.
                {"BuyGuildBankTab", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->buyGuildBankTab();
            return 0;
        }},
                // CONFIRM_GUILD_DISBAND's accept. The verb has existed the
                // whole time; nothing named it.
                {"GuildDisband", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->disbandGuild();
            return 0;
        }},
                {"GuildControlAddRank", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name) gh->addGuildRank(name);
            return 0;
        }},
                {"GuildControlDelRank", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->delGuildRank();
            return 0;
        }},
                // GuildControlSetRankFlag(checkboxIndex, checked) - stage one
                // permission. Called from the checkbox's own OnClick in the
                // XML, which is why it never appeared in a scan of the Lua.
                //
                // Same order as GuildControlGetRankFlags reads them, off the
                // same table, and for the same reason: the panel's order is not
                // the bit order.
                {"GuildControlSetRankFlag", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            const bool on = lua_isnumber(L, 2) ? (lua_tonumber(L, 2) != 0)
                                               : (lua_toboolean(L, 2) != 0);
            if (!gh || idx < 1 || idx > static_cast<int>(kGuildRankFlagCount)) return 0;
            const uint32_t bit = kGuildRankFlagBits[static_cast<size_t>(idx) - 1];
            // Slot 14 has no bit to set. Nothing calls it - the checkbox that
            // would is not in the frame - but a zero bit here would clear
            // nothing on the way in and revoke nothing on the way out, so the
            // early return keeps that accident from ever being silent.
            if (bit == 0) return 0;
            auto& p = gh->pendingGuildRankRef();
            if (on) p.rights |= bit; else p.rights &= ~bit;
            return 0;
        }},
                // GuildControlSaveRank(name) - commit the staged rank.
                //
                // One packet rewrites the rank whole: rights, name, gold per
                // day and all six bank tabs. A field left at zero is not
                // "unchanged", it is revoked - which is why the staging copy is
                // seeded from the rank as it stands when the panel selects it,
                // and only what the panel edits moves.
                {"GuildControlSaveRank", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name) gh->saveGuildRank(name);
            return 0;
        }},
                // JoinPermanentChannel(name, password, frameId, permanent)
                //   → zoneChannel, channelName
                //
                // The same join as JoinChannelByName, plus the chat frame the
                // channel should show in. The frame binding is handled entirely
                // in FrameXML, so only the join happens here.
                //
                // The first value is the zone channel id, zero for a channel
                // joined by name - and it must be a number: SlashCmdList JOIN
                // prints CHAT_INVALID_NAME_NOTICE and stops when it is nil, so
                // "/join chantestx" said "Invalid channel name", never put the
                // channel in the frame's list, and its "Joined Channel" and
                // "Left Channel" notices were dropped. 2.4.3 prints "Joined
                // Channel: [6. chantestx]" (pair 6).
                {"JoinPermanentChannel", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            const char* pass = luaL_optstring(L, 2, "");
            if (!gh || !name || !*name) return luaReturnNil(L);
            gh->joinChannel(name, pass ? pass : "");
            lua_pushnumber(L, 0);
            lua_pushstring(L, name);
            return 2;
        }},
                // GetChannelList() → id, name per channel, and a disabled
                // flag with them from 4.0 on.
                //
                // Three was answered to every interface, and 1.12 through
                // 3.3.5 all read two at a time - so the flag was taken for the
                // next channel's id. 1.12's FCFDropDown_LoadChannels is
                // `for i=1, arg.n, 2` and writes `info.value = "CHANNEL"..arg[i]`;
                // 3.3.5's CreateChatChannelList is that same loop written with
                // select. From the second channel on, both concatenated a
                // boolean and took the handler down with them: the chat menu's
                // channel list on turtle, and the chat config panel's on wotlk.
                //
                // The flag is 4.x's, so 4.x keeps it. Nothing here has been
                // read against a 4.3.4 interface and the answer it already had
                // is the one it should keep until something has.
                {"GetChannelList", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto& joined = gh->getJoinedChannels();
            const int per = interfaceVersion(L) >= 40000 ? 3 : 2;
            // Lua guarantees a C function twenty free slots and no more, so
            // seven channels ran past the end of three-value answers and ten
            // runs past it for two - and the default set plus a couple of
            // custom ones is more than either.
            if (!joined.empty() &&
                !lua_checkstack(L, static_cast<int>(joined.size()) * per)) {
                return 0;
            }
            // A built-in channel by its ChatChannels name: 2.4.3 in Tanaris
            // answers 1, "General", ..., 5, "LookingForGroup", 6, "zzprobe"
            // (pair 15), where GetChannelName(1) is "General - Tanaris". A
            // number given up by leaving is not listed.
            const auto* chat = gh->getChatHandler();
            int values = 0;
            for (size_t i = 0; i < joined.size(); ++i) {
                if (joined[i].empty()) continue;
                const uint32_t id = chat ? chat->joinedChannelId(joined[i]) : 0;
                lua_pushnumber(L, static_cast<lua_Number>(i + 1));
                lua_pushstring(L, id != 0 ? chat->builtinChannelName(id).c_str() : joined[i].c_str());
                if (per == 3) lua_pushboolean(L, 0);   // disabled
                values += per;
            }
            return values;
        }},
                // Channel moderation is not modelled, so the player owns none.
                // IsDisplayChannelOwner lives in lua_system_api.cpp, beside
                // the selected-channel state it has to read. Two registrations
                // of one name would be settled by load order.
                // ChangeChatColor(type, r, g, b) - recolour one kind of chat
                // message.
                //
                // The colour lives in FrameXML's ChatTypeInfo table, which its
                // UPDATE_CHAT_COLOR handler fills from the event's own
                // arguments, so firing the event is the whole of the change.
                //
                // Three decimal places, because an event argument is only read
                // back as a number when it is under twelve characters - a full
                // float would arrive as a string and be assigned straight into
                // a colour field.
                {"ChangeChatColor", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* type = luaL_optstring(L, 1, "");
            if (!gh || !type || !*type) return 0;
            char r[16], g[16], b[16];
            std::snprintf(r, sizeof(r), "%.3f", luaL_optnumber(L, 2, 1.0));
            std::snprintf(g, sizeof(g), "%.3f", luaL_optnumber(L, 3, 1.0));
            std::snprintf(b, sizeof(b), "%.3f", luaL_optnumber(L, 4, 1.0));
            gh->fireAddonEvent("UPDATE_CHAT_COLOR", {type, r, g, b});
            return 0;
        }},
                // UnitIsRaidOfficer(unit) → whether that unit is an assistant.
                // The bit rides along with the group list, same as the main
                // tank and main assist flags read above.
                {"UnitIsRaidOfficer", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "");
            if (!gh || !unit || !*unit) return luaReturnFalse(L);
            std::string uid(unit);
            toLowerInPlace(uid);
            const uint64_t guid = resolveUnitGuid(gh, uid);
            if (guid == 0) return luaReturnFalse(L);
            // The player is not in the member list; their flags are the
            // roster header's.
            if (guid == gh->getPlayerGuid() && gh->isInGroup()) {
                lua_pushboolean(L, (gh->getPartyData().flags & 0x01) ? 1 : 0);
                return 1;
            }
            for (const auto& mem : gh->getPartyData().members) {
                if (mem.guid == guid) { lua_pushboolean(L, (mem.flags & 0x01) ? 1 : 0); return 1; }
            }
            return luaReturnFalse(L);
        }},
                // ---- Loot rules and party assignments ----
                //
                // SetLootMethod(method, masterPlayer) and SetLootThreshold(q)
                // both write CMSG_LOOT_METHOD, which carries all three settings
                // at once - so each resends the other two as they stand rather
                // than clearing them.
                {"SetLootMethod", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            std::string method(luaL_optstring(L, 1, ""));
            toLowerInPlace(method);
            const uint8_t m = lootMethodFromToken(method);

            const auto& pd = gh->getPartyData();
            uint64_t masterGuid = 0;
            if (m == 2) {
                // The second argument is a unit id or a name, depending on who
                // is calling - the loot dropdown passes a name.
                const char* who = luaL_optstring(L, 2, nullptr);
                if (who && *who) {
                    for (const auto& mem : pd.members) {
                        if (mem.name == who) { masterGuid = mem.guid; break; }
                    }
                    if (masterGuid == 0) masterGuid = gh->getPlayerGuid();
                }
            }
            gh->setLootMethod(m, masterGuid, pd.lootThreshold);
            return 0;
        }},
                {"SetLootThreshold", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto quality = static_cast<uint8_t>(luaL_optnumber(L, 1, 2));
            const auto& pd = gh->getPartyData();
            gh->setLootMethod(pd.lootMethod, pd.looterGuid, quality);
            return 0;
        }},
                // GetPartyAssignment(assignment, unit) → whether that unit
                // holds it. The flags come with the group list.
                {"GetPartyAssignment", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::string what(luaL_optstring(L, 1, ""));
            const char* unit = luaL_optstring(L, 2, "");
            toLowerInPlace(what);
            if (!gh || !unit || !*unit) return luaReturnFalse(L);
            // CMaNGOS TBC Group.h: GROUP_MAIN_ASSISTANT 0x02, GROUP_MAIN_TANK 0x04.
            const uint8_t bit = (what == "maintank") ? 0x04
                              : (what == "mainassist") ? 0x02 : 0x00;
            if (bit == 0) return luaReturnFalse(L);
            std::string uid(unit);
            toLowerInPlace(uid);
            const uint64_t guid = resolveUnitGuid(gh, uid);
            if (guid == 0) return luaReturnFalse(L);
            for (const auto& mem : gh->getPartyData().members) {
                if (mem.guid == guid) { lua_pushboolean(L, (mem.flags & bit) ? 1 : 0); return 1; }
            }
            return luaReturnFalse(L);
        }},
                {"SetPartyAssignment", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::string what(luaL_optstring(L, 1, ""));
            const char* unit = luaL_optstring(L, 2, "");
            toLowerInPlace(what);
            if (!gh || !unit || !*unit) return 0;
            const int assignment = (what == "maintank") ? 0 : (what == "mainassist") ? 1 : -1;
            if (assignment < 0) return 0;
            std::string uid(unit);
            toLowerInPlace(uid);
            const uint64_t guid = resolveUnitGuid(gh, uid);
            if (guid) gh->setPartyAssignment(static_cast<uint8_t>(assignment), guid, true);
            return 0;
        }},
                {"ClearPartyAssignment", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::string what(luaL_optstring(L, 1, ""));
            const char* unit = luaL_optstring(L, 2, "");
            toLowerInPlace(what);
            if (!gh || !unit || !*unit) return 0;
            const int assignment = (what == "maintank") ? 0 : (what == "mainassist") ? 1 : -1;
            if (assignment < 0) return 0;
            std::string uid(unit);
            toLowerInPlace(uid);
            const uint64_t guid = resolveUnitGuid(gh, uid);
            if (guid) gh->setPartyAssignment(static_cast<uint8_t>(assignment), guid, false);
            return 0;
        }},
                // ---- Raid group management ----
                // SetRaidSubgroup(raidIndex, group) - move a member into a
                // different group of eight. SwapRaidSubgroup exchanges two,
                // which is what the raid UI uses when the destination is full.
                // The group number stays as the interface counts it, from one.
                // SocialHandler::setRaidSubgroup takes 1..8 and writes group - 1
                // itself - subtracting here as well makes Group 1 a zero, which
                // that function then rejects, and every other group land one
                // short. The wire is zero-based; the conversion is just already
                // done a layer down.
                {"SetRaidSubgroup", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int idx   = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int group = static_cast<int>(luaL_optnumber(L, 2, 0));
            if (!gh || idx < 1) return 0;
            const std::string name = raidIndexName(gh, idx);
            if (!name.empty()) gh->setRaidSubgroup(name, static_cast<uint8_t>(group));
            return 0;
        }},
                {"SwapRaidSubgroup", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int a = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int b = static_cast<int>(luaL_optnumber(L, 2, 0));
            if (!gh || a < 1 || b < 1) return 0;
            const std::string first = raidIndexName(gh, a), second = raidIndexName(gh, b);
            if (!first.empty() && !second.empty()) gh->swapRaidSubgroup(first, second);
            return 0;
        }},
                // Which row the raid roster has highlighted. Purely local,
                // nothing is sent; native reads it back through
                // GetRaidRosterSelection (Set(1) then Get() answers 1).
                {"SetRaidRosterSelection", [](lua_State* L) -> int {
            lua_pushinteger(L, luaL_checkinteger(L, 1));
            lua_setfield(L, LUA_REGISTRYINDEX, "wowee.raidRosterSelection");
            return 0;
        }},
                {"GetRaidRosterSelection", [](lua_State* L) -> int {
            lua_getfield(L, LUA_REGISTRYINDEX, "wowee.raidRosterSelection");
            if (lua_isnil(L, -1)) { lua_pop(L, 1); lua_pushinteger(L, 0); }
            return 1;
        }},
                // Voice chat again: there is none, so nobody is muted or
                // silenced and asking to mute them does nothing.
                {"IsMuted", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* who = lua_tostring(L, 1);
            if (!gh || !who || !*who) return luaReturnFalse(L);
            std::string target(who);
            std::string lower(target);
            toLowerInPlace(lower);
            const uint64_t unitGuid = resolveUnitGuid(gh, lower);
            for (const auto* c : mutesView(gh)) {
                if ((unitGuid != 0 && c->guid == unitGuid) || c->name == target) {
                    lua_pushboolean(L, 1);
                    return 1;
                }
            }
            return luaReturnFalse(L);
        }},
                {"UnitIsSilenced",      luaReturnFalse},
                {"AddOrDelMute",        [](lua_State* L) -> int { (void)L; return 0; }},
                {"ChannelSilenceVoice", [](lua_State* L) -> int { (void)L; return 0; }},
                {"ChannelUnSilenceVoice", [](lua_State* L) -> int { (void)L; return 0; }},
                // Vehicles are not modelled in the raid frames.
                {"UnitTargetsVehicleInRaidUI", luaReturnFalse},
                {"GetNumLanguages",   lua_GetNumLanguages},
                // The 1.12 client's own spelling, and not a typo on this side:
                // stock ChatFrame.lua opens LanguageMenu_LoadLanguages with
                // `local numLanguages = GetNumLaguages();`, so the client it
                // was written against must answer to that name. Missing, the
                // no-op fallback answered something that is not a number and
                // the next line - `for i = 1, numLanguages` - raised, leaving
                // the language menu empty. Reported in #132.
                {"GetNumLaguages",    lua_GetNumLanguages},
                {"GetLanguageByIndex", lua_GetLanguageByIndex},
                {"SendChatMessage",   lua_SendChatMessage},
                {"SendAddonMessage",  lua_SendAddonMessage},
                {"RegisterAddonMessagePrefix", lua_RegisterAddonMessagePrefix},
                {"IsAddonMessagePrefixRegistered", lua_IsAddonMessagePrefixRegistered},
                {"IsInGuild",               lua_IsInGuild},
                {"GetGuildInfo",            lua_GetGuildInfoFunc},
                {"GetNumGuildMembers",      lua_GetNumGuildMembers},
                {"GuildRoster", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->requestGuildRoster();
            return 0;
        }},
                // SortGuildRoster(field) - one of name, zone, level, class,
                // rank, note, online, from whichever column header was
                // clicked. Clicking the same one again reverses it, which is
                // the header's only way of saying so: it sends the field and
                // nothing else, and expects the API to remember.
                {"SortGuildRoster", [](lua_State* L) -> int {
            const std::string field = luaL_optstring(L, 1, "name");
            if (field == guildSortField()) guildSortReverse() = !guildSortReverse();
            else { guildSortField() = field; guildSortReverse() = false; }
            // The roster redraws on this event and on nothing else: the column
            // headers call SortGuildRoster alone. 2.4.3 fires it inside the
            // call (pair 11); without it a header click changed nothing on
            // screen until the next roster arrived.
            if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("GUILD_ROSTER_UPDATE", {});
            return 0;
        }},
                // The three answers to a battlefield manager prompt. All were
                // unbound, so FrameXML's BFMGR dialogs raised on accept - and
                // the client fires the events that put them on screen.
                {"BattlefieldMgrEntryInviteResponse", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (lua_toboolean(L, 2)) gh->acceptBfMgrInvite();
            else                     gh->declineBfMgrInvite();
            return 0;
        }},
                {"BattlefieldMgrQueueInviteResponse", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto battleId = static_cast<uint32_t>(luaL_optnumber(L, 1, 0));
            gh->respondBfMgrQueueInvite(battleId ? battleId : gh->getBfMgrBattleId(),
                                        lua_toboolean(L, 2) != 0);
            return 0;
        }},
                {"BattlefieldMgrExitRequest", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto battleId = static_cast<uint32_t>(luaL_optnumber(L, 1, 0));
            gh->requestBfMgrExit(battleId ? battleId : gh->getBfMgrBattleId());
            return 0;
        }},
                // The area spirit healer, which is how anyone gets up again
                // in a battleground. None of the three existed, and
                // UIParent_OnEvent calls the first of them the moment the
                // healer is in range.
                {"AcceptAreaSpiritHeal", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->queueAreaSpiritHeal();
            return 0;
        }},
                // There is no opcode for leaving the queue - AzerothCore drops
                // a player from it when they leave the battleground and at no
                // other time - so this accepts the click and does nothing,
                // which is the honest answer rather than a raise.
                {"CancelAreaSpiritHeal", [](lua_State* L) -> int { (void)L; return 0; }},
                {"GetAreaSpiritHealerTime", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getAreaSpiritHealerTime() : 0.0f);
            return 1;
        }},
                {"GetGuildRosterInfo",      lua_GetGuildRosterInfo},
                {"SetGuildRosterSelection", [](lua_State* L) -> int {
            selectedGuildRosterRow() = static_cast<int>(luaL_optnumber(L, 1, 0));
            return 0;
        }},
                {"GetGuildRosterSelection", [](lua_State* L) -> int {
            lua_pushnumber(L, selectedGuildRosterRow());
            return 1;
        }},
                // The two note editors. Both dialogs read the selection to
                // know whose note they are editing and then send by index;
                // this client's own verbs take a name, so the row is resolved
                // here. Neither was bound at all, so both dialogs accepted
                // text and threw it away.
                {"GuildRosterSetPublicNote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const std::string name = guildRosterNameAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (!name.empty()) gh->setGuildPublicNote(name, luaL_optstring(L, 2, ""));
            return 0;
        }},
                {"GuildRosterSetOfficerNote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const std::string name = guildRosterNameAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (!name.empty()) gh->setGuildOfficerNote(name, luaL_optstring(L, 2, ""));
            return 0;
        }},
                {"GetGuildRosterMOTD",      lua_GetGuildRosterMOTD},
                {"GetNumFriends",           lua_GetNumFriends},
                {"GetFriendInfo",           lua_GetFriendInfo},
                // SetFriendNotes(index or name, note) - the note dialog's
                // accept. Unbound, so typing a note and pressing Okay did
                // nothing and the old note came back on the next roster
                // update.
                {"SetFriendNotes", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* note = lua_tostring(L, 2);
            if (!gh || !note) return 0;
            const auto* c = friendArg(L, gh, 1);
            const std::string name = c ? c->name
                : (lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : "");
            if (!name.empty()) gh->setFriendNote(name, note);
            return 0;
        }},
                {"GetNumIgnores",           lua_GetNumIgnores},
                {"GetIgnoreName",           lua_GetIgnoreName},
                {"GuildInvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->inviteToGuild(luaL_checkstring(L, 1));
            return 0;
        }},
                {"GuildUninvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->kickGuildMember(luaL_checkstring(L, 1));
            return 0;
        }},
                {"GuildPromote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->promoteGuildMember(luaL_checkstring(L, 1));
            return 0;
        }},
                {"GuildDemote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->demoteGuildMember(luaL_checkstring(L, 1));
            return 0;
        }},
                {"GuildLeave", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->leaveGuild();
            return 0;
        }},
                {"GuildSetPublicNote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->setGuildPublicNote(luaL_checkstring(L, 1), luaL_checkstring(L, 2));
            return 0;
        }},
                // DoEmote(token) - every emote FrameXML offers, and there
                // are three hundred and twenty-three of them.
                //
                // This was a hand-written map of thirty-one names, and a token
                // outside it fell off the end of the lookup and returned
                // having done nothing at all: no packet, no animation, no
                // text. /rasp, /moo, /train and roughly two hundred and ninety
                // others simply did not happen, and nothing said so.
                //
                // It went unnoticed because this client's own chat never
                // called DoEmote - it has an emote fallthrough of its own that
                // reads the same registry directly. Handing chat over made
                // DoEmote the only route, and shrank the emote set to
                // thirty-one on the way through.
                //
                // EmoteRegistry keys its table on lower-cased command names
                // out of EmotesText.dbc; FrameXML's tokens are upper case.
                //
                // Stand-state procedures update the local stance immediately;
                // gesture procedures preserve compatible seated poses.
                {"DoEmote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* token = luaL_checkstring(L, 1);
            if (!gh || !token) return 0;
            std::string name(token);
            toLowerInPlace(name);
            auto& emotes = rendering::EmoteRegistry::instance();
            emotes.loadFromDbc();
            const auto standState = emotes.standStateFor(name);
            if (!standState && !emotes.allowsStandState(name, gh->getStandState())) return 0;
            if (standState) gh->setStandState(*standState);
            const uint32_t emoteId = rendering::AnimationController::getEmoteDbcId(name);
            if (emoteId == 0) return 0;
            // The second argument is whoever the emote is aimed at, and it was
            // read by nothing - so "/wave Bob" waved at the current target, or
            // at nobody, whatever Bob was standing there. chatframe hands over
            // the text after the command, which may be a unit token or a name.
            //
            // The current target when none is named, which is what the emote
            // buttons and a bare "/dance" mean.
            const char* aimedAt = luaL_optstring(L, 2, "");
            uint64_t target = (aimedAt && *aimedAt) ? resolveUnitOrName(gh, aimedAt) : 0;
            if (target == 0 && (!aimedAt || !*aimedAt)) {
                target = gh->hasTarget() ? gh->getTargetGuid() : 0;
            }
            gh->sendTextEmote(emoteId, target);
            if (auto* ac = gh->services().audioCoordinator;
                ac && ac->areEmoteSoundsEnabled() && ac->getPlayerVoiceManager()) {
                uint8_t gender = 0;
                glm::vec3 renderPos = audio::AudioEngine::instance().getListenerPosition();
                if (const auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
                    const uint32_t bytes0 = player->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0));
                    gender = static_cast<uint8_t>((bytes0 >> 16u) & 0xFFu);
                    renderPos = core::coords::canonicalToRender(
                        glm::vec3(player->getX(), player->getY(), player->getZ()));
                }
                ac->getPlayerVoiceManager()->playLocalEmote(
                    emoteId, gh->getPlayerRace(), gender, renderPos, ac->isListenerAtCharacter());
            }
            // And the animation, which this did not do. Telling the server is
            // the half that is seen by everyone else; playing it is the half
            // seen by the player, and standing still while the room is told you
            // danced is what an emote that "does nothing" looks like.
            if (auto* svc = getLuaServices(L); !standState && svc && svc->playEmoteAnimation) {
                svc->playEmoteAnimation(name);
            }
            return 0;
        }},
                // A unit token or a name: the Add Friend and Ignore buttons
                // call these with "target" when a player is targeted.
                {"AddFriend", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaL_checkstring(L, 1);
            const char* note = luaL_optstring(L, 2, "");
            if (gh) gh->addFriend(partyRecipient(L, gh), note);
            return 0;
        }},
                // By row as well as by name: FriendsFrame_RemoveFriend passes
                // FriendsFrame.selectedFriend, a row, and it was read as the
                // name "3" and answered "Player not found."
                {"RemoveFriend", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaL_checkany(L, 1);
            const auto* c = gh ? friendArg(L, gh, 1) : nullptr;
            const std::string name = c ? c->name
                : (lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : "");
            if (gh && !name.empty()) gh->removeFriend(name);
            return 0;
        }},
                {"AddIgnore", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaL_checkstring(L, 1);
            if (gh) gh->addIgnore(partyRecipient(L, gh));
            return 0;
        }},
                {"DelIgnore", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_checkstring(L, 1);
            if (gh) gh->removeIgnore(name);
            return 0;
        }},
                // ShowFriends() - not a panel verb despite the name: it asks
                // the server to resend the friend, ignore and mute lists, and
                // FriendsFrame_Update calls it every time the list redraws.
                // It did nothing, on the reading that the panel is drawn by
                // this client rather than by Lua - but what it is for is the
                // request, and without it the list was whatever had last been
                // pushed, with an online column that went stale and stayed
                // stale until a friend happened to log in or out.
                //
                // CMSG_CONTACT_LIST was in all three opcode maps with nothing
                // building it.
                {"ShowFriends", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestContactList();
            return 0;
        }},
                {"GetNumWhoResults", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnumber(L, 0); lua_pushnumber(L, 0); return 2; }
            lua_pushnumber(L, gh->getWhoResults().size());
            lua_pushnumber(L, gh->getWhoOnlineCount());
            return 2;
        }},
                {"GetWhoInfo", [](lua_State* L) -> int {
            // GetWhoInfo(index) → name, guild, level, race, class, zone, classFileName
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto view = whoResultsView(gh);
            // A row past the end is a blank one on 2.4.3 (pair 11).
            if (!gh || index < 1 || index > static_cast<int>(view.size())) {
                lua_pushstring(L, "");
                lua_pushstring(L, "");
                lua_pushnumber(L, 0);
                lua_pushstring(L, "Unknown");
                lua_pushstring(L, "Unknown");
                lua_pushstring(L, "Unknown");
                return 6;
            }
            const auto& w = *view[static_cast<size_t>(index) - 1];

            const char* raceName = (w.raceId < 12) ? kLuaRaces[w.raceId] : "Unknown";
            const char* className = (w.classId < 12) ? kLuaClasses[w.classId] : "Unknown";
            lua_pushstring(L, w.name.c_str());
            lua_pushstring(L, w.guildName.c_str());
            lua_pushnumber(L, w.level);
            lua_pushstring(L, raceName);
            lua_pushstring(L, className);
            // The zone column, which was always empty here: the area id is
            // on every row and the realm's own name for it is what 2.4.3
            // prints ("Stormwind City", "GM Island", pair 11).
            lua_pushstring(L, gh->getWhoAreaName(w.zoneId).c_str());
            // The who list reads this exactly as the guild roster does, so it
            // gets the same answer from the same place. It used to keep a
            // private copy of the token table with a fallback of "WARRIOR",
            // which paints an unknown class a confident wrong colour.
            luaPushClassToken(L, w.classId);
            return 7;
        }},
                {"SendWho", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* query = luaL_optstring(L, 1, "");
            if (gh) gh->queryWho(query);
            return 0;
        }},
                // SetWhoToUI(toUI) - whether a /who answer should fill the
                // panel or be printed as chat lines. Nothing to switch: this
                // client's who handler only ever stores the rows and fires
                // WHO_LIST_UPDATE, so the panel is already the one place they
                // go and there is no chat print to turn off.
                // SetWhoToUI(toUI) - where a /who answer should go.
                //
                // FriendsFrame turns this on while its Who tab is up and off
                // again on the way out. A no-op meant the client never printed
                // results to chat, so a /who typed with the panel closed
                // answered nothing at all: the rows were parsed and stored and
                // kept, which looks exactly like a search the server ignored.
                {"SetWhoToUI", [](lua_State* L) -> int {
            // A number, not a boolean: FrameXML passes 1 and 0, and zero is
            // true in Lua, so lua_toboolean would read "off" as "on" and this
            // would be a no-op with extra steps.
            if (auto* gh = getGameHandler(L)) {
                gh->setWhoToUI(luaOptNumberText(L, 1, 0.0) != 0.0);
            }
            return 0;
        }},
                {"GetNumGossipOptions", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getCurrentGossip().options.size() : 0);
            return 1;
        }},
                // The gossip window's two quest lists. Both are flat runs of
                // values rather than tables - five per available quest and four
                // per active one, which is the stride GossipFrame reads them at.
                {"GetGossipAvailableQuests", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // Reserve the maximum record width; TBC uses three values. Room
            // first: pushing past the stack top corrupts the heap rather than
            // raising.
            if (!lua_checkstack(
                    L, static_cast<int>(gh->getCurrentGossip().quests.size()) * 5 + 1)) {
                return 0;
            }
            int n = 0;
            for (const auto& q : gh->getCurrentGossip().quests) {
                if (!gossipQuestIsAvailable(L, q.questIcon)) continue;
                lua_pushstring(L, q.title.c_str());
                lua_pushnumber(L, q.questLevel);
                // Trivial: GossipFrame greys the icon and writes the title
                // with TRIVIAL_QUEST_DISPLAY, "(low level)".
                lua_pushboolean(L, questIsTrivial(tbcInterface(L), static_cast<int>(gh->getPlayerLevel()), q.questLevel) ? 1 : 0);
                n += 3;
                if (interfaceVersion(L) >= 30000) {
                    lua_pushboolean(L, (q.questFlags & kQuestFlagsDaily) ? 1 : 0);
                    lua_pushboolean(L, q.isRepeatable ? 1 : 0);
                    n += 2;
                }
            }
            return n;
        }},
                {"GetGossipActiveQuests", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // Reserve the maximum record width; TBC uses three values. Room
            // first: pushing past the stack top corrupts the heap rather than
            // raising.
            if (!lua_checkstack(
                    L, static_cast<int>(gh->getCurrentGossip().quests.size()) * 5 + 1)) {
                return 0;
            }
            int n = 0;
            for (const auto& q : gh->getCurrentGossip().quests) {
                if (!gossipQuestIsActive(L, q.questIcon)) continue;
                lua_pushstring(L, q.title.c_str());
                lua_pushnumber(L, q.questLevel);
                lua_pushboolean(L, questIsTrivial(tbcInterface(L), static_cast<int>(gh->getPlayerLevel()), q.questLevel) ? 1 : 0);
                n += 3;
                if (interfaceVersion(L) >= 30000) {
                    lua_pushboolean(L, gossipQuestIsCompletable(L, q.questIcon) ? 1 : 0);
                    ++n;
                }
            }
            return n;
        }},
                {"SelectGossipAvailableQuest", [](lua_State* L) -> int {
            return selectGossipQuestAt(L, /*available=*/true);
        }},
                {"SelectGossipActiveQuest", [](lua_State* L) -> int {
            return selectGossipQuestAt(L, /*available=*/false);
        }},
                // The greeting panel, shown when a quest giver has several
                // quests and nothing else to say. It reads the same list as the
                // gossip window - this client routes both through one - but
                // asks for it a quest at a time rather than all at once.
                {"GetGreetingText", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushstring(L, gh ? serverText(L, gh->getQuestGreeting()).c_str() : "");
            return 1;
        }},
                {"GetNumAvailableQuests", [](lua_State* L) -> int {
            lua_pushnumber(L, countGossipQuests(L, /*available=*/true));
            return 1;
        }},
                {"GetNumActiveQuests", [](lua_State* L) -> int {
            lua_pushnumber(L, countGossipQuests(L, /*available=*/false));
            return 1;
        }},
                {"GetAvailableTitle", [](lua_State* L) -> int {
            return pushGossipQuestTitle(L, /*available=*/true);
        }},
                {"GetActiveTitle", [](lua_State* L) -> int {
            return pushGossipQuestTitle(L, /*available=*/false);
        }},
                {"SelectAvailableQuest", [](lua_State* L) -> int {
            return selectGossipQuestAt(L, /*available=*/true);
        }},
                {"SelectActiveQuest", [](lua_State* L) -> int {
            return selectGossipQuestAt(L, /*available=*/false);
        }},
                // Greys the title of a quest the player has outlevelled. The
                // gossip list carries each quest's level and the threshold is
                // the server's own formula, so this is a comparison rather than
                // the guess the old comment here declined to make.
                {"IsActiveQuestTrivial", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto* q = gossipQuestAt(L, /*available=*/false, index);
            lua_pushboolean(L, (gh && q &&
                questIsTrivial(tbcInterface(L), static_cast<int>(gh->getPlayerLevel()), q->questLevel)) ? 1 : 0);
            return 1;
        }},
                // The greeting panel's offered quests (questframe.lua
                // QuestFrameGreetingPanel_OnShow), as IsActiveQuestTrivial.
                {"IsAvailableQuestTrivial", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto* q = gossipQuestAt(L, /*available=*/true, index);
            lua_pushboolean(L, (gh && q &&
                questIsTrivial(tbcInterface(L), static_cast<int>(gh->getPlayerLevel()), q->questLevel)) ? 1 : 0);
            return 1;
        }},
                // isTrivial, isDaily, isRepeatable - which icon the greeting
                // panel puts beside an offered quest.
                {"GetAvailableQuestInfo", [](lua_State* L) -> int {
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto* q = gossipQuestAt(L, /*available=*/true, index);
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, (gh && q &&
                questIsTrivial(tbcInterface(L), static_cast<int>(gh->getPlayerLevel()), q->questLevel)) ? 1 : 0);
            lua_pushboolean(L, q && (q->questFlags & kQuestFlagsDaily) ? 1 : 0);
            lua_pushboolean(L, q && q->isRepeatable ? 1 : 0);
            return 3;
        }},
                // Whether the gossip window must be shown even when there is
                // one thing to click. The server sends no such flag here, and
                // the frame reads it as "not ForceGossip()" to decide whether
                // to go straight to a lone vendor or flight master - which is
                // what the real client does, so a definite no keeps that.
                // GuildSetMOTD(text) - what /gmotd does
                //
                // The rest of the guild commands were already bound; this one
                // was not, and the server refuses it from a rank without the
                // right, which is where that decision belongs while nothing
                // here reads rank rights.
                {"GuildSetMOTD", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* motd = luaL_optstring(L, 1, "");
            if (gh && motd) gh->setGuildMotd(motd);
            return 0;
        }},
                {"SendSystemMessage",   lua_SendSystemMessage},
                {"GetSelectedFriend", [](lua_State* L) -> int {
            lua_pushnumber(L, rowOf(friendsView(getGameHandler(L)), selectedFriendGuid())); return 1; }},
                {"SetSelectedFriend", [](lua_State* L) -> int {
            selectedFriendGuid() = guidAtRow(friendsView(getGameHandler(L)),
                                             static_cast<int>(luaL_optnumber(L, 1, 0)));
            return 0; }},
                {"GetSelectedIgnore", [](lua_State* L) -> int {
            lua_pushnumber(L, rowOf(ignoresView(getGameHandler(L)), selectedIgnoreGuid())); return 1; }},
                {"SetSelectedIgnore", [](lua_State* L) -> int {
            selectedIgnoreGuid() = guidAtRow(ignoresView(getGameHandler(L)),
                                             static_cast<int>(luaL_optnumber(L, 1, 0)));
            return 0; }},
                {"AddOrRemoveFriend",   lua_AddOrRemoveFriend},
                {"AddOrDelIgnore",      lua_AddOrDelIgnore},
                // Whole seconds, 0 when no check runs: ReadyCheckFrame closes on
                // 0, so a promotion mid-check closes it without "You were AFK".
                {"GetReadyCheckTimeLeft", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->readyCheckTimeLeft() : 0);
            return 1;
        }},
                // UIParent's OnUpdate calls it every frame: the asker's check
                // ends when its thirty seconds are up.
                {"CheckReadyCheckTime", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->checkReadyCheckTime();
            return 0;
        }},
                // What /readycheck does once chatframe.lua has checked leadership.
                {"DoReadyCheck", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->initiateReadyCheck();
            return 0;
        }},
                // ConfirmReadyCheck(ready) - the Yes and No buttons on
                // FrameXML's ReadyCheckFrame. readycheck.xml passes 1 for yes
                // and passes NOTHING for no, so the absent argument has to read
                // as false rather than as a missing parameter.
                {"ConfirmReadyCheck", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->respondToReadyCheck(lua_toboolean(L, 1) != 0);
            return 0;
        }},
                // The buttons on FrameXML's summon and talent-wipe popups.
                // Both prompts are raised - uiparent.lua answers CONFIRM_SUMMON
                // and CONFIRM_TALENT_WIPE, and this client fires both - so
                // without these the popup appeared and neither button did
                // anything. The client's own dialogs were the only way to
                // answer either, which is the shape this branch keeps finding:
                // a capability reachable from one of this client's own windows
                // and from nowhere else.
                {"ConfirmSummon", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->acceptSummon();
            return 0;
        }},
                {"CancelSummon", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->declineSummon();
            return 0;
        }},
                // The popup's own OnCancel only hides the talent frame, so
                // there is no DeclineTalentWipe to bind - cancelTalentWipe is
                // this client's bookkeeping and runs when the popup goes.
                {"ConfirmTalentWipe", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->confirmTalentWipe();
            return 0;
        }},
                // The pet's talent reset has no popup of FrameXML's own; the
                // one in lua_engine.cpp is raised from CONFIRM_PET_UNLEARN and
                // answers through these two.
                {"ConfirmPetUnlearn", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->confirmPetUnlearn();
            return 0;
        }},
                {"CancelPetUnlearn", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->cancelPetUnlearn();
            return 0;
        }},
                {"AcceptGroup",         lua_AcceptGroup},
                {"DeclineGroup",        lua_DeclineGroup},
                {"AcceptGuild",         lua_AcceptGuild},
                {"DeclineGuild",        lua_DeclineGuild},
                {"AcceptResurrect",     lua_AcceptResurrect},
                // --- The spirit healer ---
                //
                // Its prompt is the XP_LOSS popup, raised from CONFIRM_XP_LOSS.
                // activateSpiritHealer had exactly one caller, this client's
                // own gossip window, so with gossip handed over nothing could
                // reach it and standing at a spirit healer did nothing.
                {"AcceptXPLoss", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) {
                const uint64_t healer = gh->resurrectCasterGuidRef();
                if (healer) gh->activateSpiritHealer(healer);
                gh->resurrectRequestPendingRef() = false;
            }
            return 0;
        }},
                // The popup hides itself and closes the gossip when this turns
                // false, so it answers true for as long as the offer stands.
                // The server withdraws the offer by other means; there is no
                // distance to measure against a healer this client is not
                // tracking the position of.
                {"CheckSpiritHealerDist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->resurrectRequestPendingRef() &&
                                gh->resurrectIsSpiritHealerRef() &&
                                npcWithinInteractRange(gh, gh->resurrectCasterGuidRef()) ? 1 : 0);
            return 1;
        }},
                // GetResSicknessDuration() → how long the sickness lasts, as
                // the text this goes into is "%s of Resurrection Sickness".
                //
                // The server's own rule (Player::ResurrectPlayer): below the
                // sickness level there is none, 11 to 19 is a minute for each
                // level above ten, and twenty and up is the full ten minutes.
                // nil is what "none" looks like here, and it picks the
                // no-sickness wording rather than printing "0 min".
                {"GetResSicknessDuration", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t level = gh ? gh->getPlayerLevel() : 0;
            constexpr uint32_t kSicknessLevel = 11;
            if (level < kSicknessLevel) { lua_pushnil(L); return 1; }
            const uint32_t minutes = level >= kSicknessLevel + 9
                ? 10u : (level - kSicknessLevel + 1u);
            lua_pushstring(L, (std::to_string(minutes) + " min").c_str());
            return 1;
        }},
                {"DeclineResurrect",    lua_DeclineResurrect},
                {"AcceptDuel",          lua_AcceptDuel},
                {"CancelDuel",          lua_CancelDuel},
                {"GetAutoCompleteResults", lua_GetAutoCompleteResults},
                // Every "faction index" below is a position in the *drawn*
                // rows, not in the flat list the server sent: headers are rows
                // too, and a collapsed one takes its children out of the list
                // entirely. Resolving one against the flat list would act on
                // whatever faction happened to sit at that offset instead.
                {"GetNumFactions", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(gh->getReputationRows().size()) : 0.0);
            return 1;
        }},
                // name, description, standingID, barMin, barMax, barValue,
                // atWarWith, canToggleAtWar, isHeader, isCollapsed, hasRep,
                // isWatched, isChild
                {"GetFactionInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            if (!gh || index < 1) { return luaReturnNil(L); }
            const auto& rows = gh->getReputationRows();
            if (index > static_cast<int>(rows.size())) { return luaReturnNil(L); }
            return pushFactionRow(L, gh, rows[index - 1]);
        }},
                // The reputation tab's controls. Every one of these has a verb
                // on GameHandler and none had a binding, so the tab could show
                // a standing and change nothing about it - this client's own
                // reputation panel was the only way to declare war on a faction
                // or pick which bar to watch.
                //
                // All take a position in the drawn rows above. A header row
                // the player has no standing with carries reputationIndex 0
                // and cannot be acted on, which is why each checks hasRep
                // before sending anything: declaring war on "Classic" is not a
                // request the server has an answer for.
                {"SetWatchedFactionIndex", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh) return 0;
            // Zero is FrameXML's "watch nothing", not a missing argument.
            if (index < 1) { gh->setWatchedFactionId(0); return 0; }
            const auto& rows = gh->getReputationRows();
            if (index <= static_cast<int>(rows.size())) {
                const auto& row = rows[static_cast<size_t>(index) - 1];
                if (row.hasRep) gh->setWatchedFactionId(row.factionId);
            }
            return 0;
        }},
                {"FactionToggleAtWar", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) return 0;
            const auto& rows = gh->getReputationRows();
            if (index > static_cast<int>(rows.size())) return 0;
            const auto& f = rows[static_cast<size_t>(index) - 1];
            if (!f.hasRep) return 0;
            const bool atWar = (f.flags & game::GameHandler::FACTION_FLAG_AT_WAR) != 0;
            gh->setFactionAtWar(f.reputationIndex, !atWar);
            return 0;
        }},
                {"SetFactionActive", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) return 0;
            const auto& rows = gh->getReputationRows();
            if (index <= static_cast<int>(rows.size())) {
                const auto& row = rows[static_cast<size_t>(index) - 1];
                if (row.hasRep) gh->setFactionInactive(row.reputationIndex, false);
            }
            return 0;
        }},
                {"SetFactionInactive", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) return 0;
            const auto& rows = gh->getReputationRows();
            if (index <= static_cast<int>(rows.size())) {
                const auto& row = rows[static_cast<size_t>(index) - 1];
                if (row.hasRep) gh->setFactionInactive(row.reputationIndex, true);
            }
            return 0;
        }},
                // GetFactionInfo reports every row as isHeader false, because
                // the list it walks is flat - the client does not read each
                // faction's parent to build categories. With no headers there
                // is nothing to open or close, and the tab calls these from a
                // row's click handler regardless of what the row is.
                // Opening and closing a group. FrameXML calls these from a
                // row's click handler regardless of what the row is, so a
                // non-header index is ignored rather than refused.
                {"ExpandFactionHeader", [](lua_State* L) -> int {
            return factionHeaderSetCollapsed(L, false);
        }},
                {"CollapseFactionHeader", [](lua_State* L) -> int {
            return factionHeaderSetCollapsed(L, true);
        }},
                {"IsFactionInactive", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto* rows = gh ? &gh->getReputationRows() : nullptr;
            const bool inactive = rows && index >= 1 &&
                index <= static_cast<int>(rows->size()) &&
                ((*rows)[index - 1].flags & game::GameHandler::FACTION_FLAG_INACTIVE) != 0;
            lua_pushboolean(L, inactive ? 1 : 0);
            return 1;
        }},
                {"GetSelectedFaction", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            int index = 0;
            if (gh && selectedFactionId() != 0) {
                const auto& rows = gh->getReputationRows();
                for (size_t i = 0; i < rows.size(); ++i) {
                    if (rows[i].factionId == selectedFactionId() &&
                        !rows[i].isInactiveGroup && !rows[i].isOtherGroup) {
                        index = static_cast<int>(i) + 1;
                        break;
                    }
                }
            }
            lua_pushnumber(L, index);
            return 1;
        }},
                {"SetSelectedFaction", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            selectedFactionId() = 0;
            if (gh && index >= 1) {
                const auto& rows = gh->getReputationRows();
                if (index <= static_cast<int>(rows.size()) &&
                    !rows[static_cast<size_t>(index) - 1].isInactiveGroup &&
                    !rows[static_cast<size_t>(index) - 1].isOtherGroup)
                    selectedFactionId() = rows[static_cast<size_t>(index) - 1].factionId;
            }
            return 0;
        }},
                {"ForceGossip", [](lua_State* L) -> int {
            lua_pushboolean(L, 0);
            return 1;
        }},
                {"GetGossipOptions", [](lua_State* L) -> int {
            // Returns pairs of (text, type) for each option
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto& opts = gh->getCurrentGossip().options;
            // Two values per option, and the option count is the server's.
            // Room first: pushing past the stack top corrupts the heap rather
            // than raising.
            if (!lua_checkstack(L, static_cast<int>(opts.size()) * 2 + 1)) return 0;
            int n = 0;
            static constexpr const char* kIcons[] = {"gossip","vendor","taxi","trainer","healer","binder","banker","petition","tabard","battlemaster","vendor"};
            for (const auto& o : opts) {
                lua_pushstring(L, o.text.c_str());
                lua_pushstring(L, o.icon < 11 ? kIcons[o.icon] : "gossip");
                n += 2;
            }
            return n;
        }},
                // SelectGossipOption(index, text, confirmed)
                //
                // An option can come with a confirmation box: SMSG_GOSSIP_MESSAGE
                // carries boxText and boxMoney per option, and this client has
                // parsed both for as long as it has read the packet. Nothing
                // raised the prompt, so an option costing a thousand gold - the
                // dual talent specialisation, a guild tabard - was bought by
                // the click that selected it, with no confirmation at all.
                //
                // The third argument is FrameXML saying the player has now
                // answered: GOSSIP_CONFIRM's Accept calls back with it true.
                {"SelectGossipOption", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            int index = static_cast<int>(luaL_checknumber(L, 1));
            if (!gh || index < 1) return 0;
            const auto& opts = gh->getCurrentGossip().options;
            if (index > static_cast<int>(opts.size())) return 0;
            const auto& opt = opts[static_cast<size_t>(index - 1)];
            const bool confirmed = lua_toboolean(L, 3) != 0;

            // A coded option wants a string typed rather than a price agreed,
            // and the interface asks for it with a different dialog.
            if (!confirmed && opt.isCoded) {
                gh->fireAddonEvent("GOSSIP_ENTER_CODE", {std::to_string(index)});
                return 0;
            }
            if (!confirmed && (opt.boxMoney > 0 || !opt.boxText.empty())) {
                // arg1 is handed straight back to this function as the index,
                // so it is the position rather than the option's id.
                gh->fireAddonEvent("GOSSIP_CONFIRM",
                                   {std::to_string(index), opt.boxText,
                                    std::to_string(opt.boxMoney)});
                return 0;
            }
            gh->selectGossipOption(opt.id, luaL_optstring(L, 2, ""));
            return 0;
        }},
                {"GetNumGossipAvailableQuests", [](lua_State* L) -> int {
            lua_pushnumber(L, countGossipQuests(L, /*available=*/true));
            return 1;
        }},
                {"GetNumGossipActiveQuests", [](lua_State* L) -> int {
            lua_pushnumber(L, countGossipQuests(L, /*available=*/false));
            return 1;
        }},
                {"CloseGossip", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->closeGossip();
            return 0;
        }},
                {"InviteUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) {
                const std::string recipient = partyRecipient(L, gh);
                if (!recipient.empty()) gh->inviteToGroup(recipient);
            }
            return 0;
        }},
                {"UninviteUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) {
                const std::string recipient = partyRecipient(L, gh);
                if (!recipient.empty()) gh->uninvitePlayer(recipient);
            }
            return 0;
        }},
                {"LeaveParty", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->leaveGroup();
            return 0;
        }},
                // Resolve unit tokens and typed names without changing selection.
                {"FollowUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const char* who = luaL_optstring(L, 1, "target");
            const uint64_t guid = resolveUnitOrName(gh, *who ? who : "target");
            // Nothing to follow: "You have no target." (pair 6, /follow).
            if (guid) gh->followTarget(guid);
            else gh->errorGlobal("ERR_GENERIC_NO_TARGET");
            return 0;
        }},
                // Inspect and duel, both of which unitpopup.lua calls straight
                // out of the unit right-click menu - and neither was bound at
                // all, so choosing either raised. A missing global is worse
                // than a stub: an unanswered call throws where an unfired event
                // only goes unheard.
                {"InspectUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "target");
            if (!gh || !unit) return 0;
            std::string uid(unit);
            toLowerInPlace(uid);
            // "/inspect" with nothing targeted: "You have no target." (pair 6).
            if (const uint64_t guid = resolveUnitGuid(gh, uid)) gh->inspectUnit(guid);
            else gh->errorGlobal("ERR_GENERIC_NO_TARGET");
            return 0;
        }},
                // The achievement comparison the same menu offers. The query
                // goes out with the inspect above, and there is no comparison
                // window to show it in - but it is bound rather than absent so
                // that picking it does nothing instead of throwing.
                {"InspectAchievements", [](lua_State* L) -> int { (void)L; return 0; }},

                // ---- The rest of what the unit right-click menu calls ----
                //
                // UnitPopup_ShowMenu asks several of these while deciding which
                // entries to show, so a missing one does not skip an entry - it
                // throws part way through building the menu and there is no
                // menu at all. Right-clicking the player's own frame reached
                // GetPVPDesired that way.
                //
                // Everything here is either answered properly or answered
                // safely. A conservative answer hides a menu entry; a missing
                // global breaks the whole menu.
                {"GetPVPDesired", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            bool on = false;
            if (gh) {
                if (auto e = gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
                    // Preference differs from the active flag during expiry.
                    on = (e->getField(game::fieldIndex(game::UF::PLAYER_FLAGS)) & 0x00000200u) != 0;
                }
            }
            lua_pushnumber(L, on ? 1 : 0);   // the menu compares it against 1 and 0
            return 1;
        }},
                {"SetPVP", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const bool want = lua_isnumber(L, 1) ? (lua_tonumber(L, 1) != 0)
                                                 : (lua_toboolean(L, 1) != 0);
            gh->setPvp(want);
            return 0;
        }},
                {"UnitIsInMyGuild", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (!gh || !name || !*name) { lua_pushboolean(L, 0); return 1; }
            bool found = false;
            for (const auto& m : gh->getGuildRoster().members) {
                if (m.name == name) { found = true; break; }
            }
            lua_pushboolean(L, found);
            return 1;
        }},
                // Answered no rather than left missing. Each hides one menu
                // entry, which is what should happen for something this client
                // cannot do - party promotion and demotion, channel moderation,
                // granting levels, reporting chat, and the recruit-a-friend and
                // Battle.net pieces have no client support behind them.
                // A pet can be named once, after the first tame, and the
                // client has tracked that all along - PET_RENAMEABLE is fired
                // and this answered no regardless, so the unit menu never
                // offered it.
                {"PetCanBeRenamed", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->isPetRenameable() ? 1 : 0);
            return 1;
        }},
                // The other end: PETRENAMECONFIRM's accept calls this, so the
                // naming dialog appeared, took a name, asked for confirmation
                // and then raised on an unbound global. The packet has existed
                // the whole time.
                {"PetRename", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name) gh->renamePet(name);
            return 0;
        }},
                {"CanGrantLevel",             [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                // Whether that line can be reported: it has to be one this
                // client still remembers the sender of, and not one of the
                // player's own.
                {"CanComplainChat", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t lineId = static_cast<uint32_t>(luaL_optnumber(L, 1, 0));
            const uint64_t guid = (gh && lineId) ? gh->chatLineSender(lineId) : 0;
            lua_pushboolean(L, (guid != 0 && guid != gh->getPlayerGuid()) ? 1 : 0);
            return 1;
        }},
                {"CanChangePlayerDifficulty", [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                {"IsSilenced",                [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                // The party menu passes a unit token; /promote and the raid
                // menu can pass a name. Resolve both against the party roster.
                {"PromoteToLeader", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            std::string name = partyRecipient(L, gh);
            if (name.empty()) {
                LOG_WARNING("PromoteToLeader could not resolve recipient");
                return 0;
            }
            toLowerInPlace(name);
            for (const auto& m : gh->getPartyData().members) {
                std::string n = m.name;
                toLowerInPlace(n);
                if (n == name) { gh->promoteToLeader(m.guid); return 0; }
            }
            LOG_WARNING("PromoteToLeader recipient is not in party: ", name);
            return 0;
        }},
                // Raid assistant, given and taken. The unit menu passes a
                // *name* rather than a unit token - PromoteToAssistant(fullname,
                // 1) - and the group roster is the one place a name can be
                // turned into a guid here, which is also the only place it needs
                // to be: assistant is a thing only a group member can hold.
                //
                // Both were no-ops while the opcode sat in all three expansion
                // maps, so the entry appeared in the menu and did nothing.
                {"PromoteToAssistant", [](lua_State* L) -> int {
            setGroupAssistantByName(L, true);
            return 0;
        }},
                {"DemoteAssistant", [](lua_State* L) -> int {
            setGroupAssistantByName(L, false);
            return 0;
        }},
                {"GrantLevel",                [](lua_State* L) -> int { (void)L; return 0; }},
                // Whether the player passes on every loot roll. The setter
                // accepted and forgot, and the getter beside it answered a
                // flat false - so the unit menu's "Opt out of loot" entry
                // never showed a tick and never turned itself off again.
                {"SetOptOutOfLoot", [](lua_State* L) -> int {
            const bool out = lua_toboolean(L, 1) != 0;
            optOutOfLoot() = out;
            if (auto* gh = getGameHandler(L)) gh->sendOptOutOfLoot(out);
            return 0;
        }},
                {"GetOptOutOfLoot", [](lua_State* L) -> int {
            lua_pushboolean(L, optOutOfLoot() ? 1 : 0);
            return 1;
        }},
                // Both send a real opcode now; sendSetDifficulty used to write
                // CMSG_CHANGEPLAYER_DIFFICULTY, which the server reads off the
                // wire and throws away.
                // The menu row, which counts from one, less one for the wire,
                // which counts from zero. Sent as it came, picking Normal set
                // Heroic, and picking Heroic sent 2 - which the server tests
                // against MAX_DUNGEON_DIFFICULTY and drops, so it did nothing.
                {"SetDungeonDifficulty", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int row = static_cast<int>(luaL_optnumber(L, 1, 1));
            if (gh && row >= 1) gh->sendSetDifficulty(static_cast<uint32_t>(row - 1), /*raid=*/false);
            return 0;
        }},
                {"SetRaidDifficulty", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int row = static_cast<int>(luaL_optnumber(L, 1, 1));
            if (gh && row >= 1) gh->sendSetDifficulty(static_cast<uint32_t>(row - 1), /*raid=*/true);
            return 0;
        }},
                                {"ChannelBan", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_BAN, ch, who);
            return 0;
        }},
                                {"ChannelKick", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_KICK, ch, who);
            return 0;
        }},
                                {"ChannelModerator", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_MODERATOR, ch, who);
            return 0;
        }},
                                {"ChannelUnmoderator", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_UNMODERATOR, ch, who);
            return 0;
        }},
                // SetChannelOwner(channel, name) - the same two strings the
                // eight moderation commands send, on an opcode that was mapped
                // and never built.
                {"SetChannelOwner", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_SET_OWNER, ch, who);
            return 0;
        }},
                {"BNSetToonBlocked",          [](lua_State* L) -> int { (void)L; return 0; }},

                // ---- What the summon and resurrect popups read ----
                //
                // These two prompts were handed to FrameXML so they would stop
                // being asked twice, and that put their text and timer
                // functions on a live path for the first time. Both were
                // missing, so the summon popup threw in its OnShow and
                // ShowResurrectRequest threw before it could show anything -
                // the handover fixed a duplicate and replaced it with a raise.
                {"GetSummonConfirmSummoner", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushstring(L, gh ? gh->getSummonerName().c_str() : "");
            return 1;
        }},
                {"GetSummonConfirmTimeLeft", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getSummonTimeoutSec() : 0.0f);
            return 1;
        }},
                {"GetSummonConfirmAreaName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushstring(L, gh ? gh->getSummonAreaName().c_str() : "");
            return 1;
        }},
                // Asked every frame by the popup's OnUpdate to grey the accept
                // button. The server refuses a summon it will not honour, so
                // the client does not second-guess it.
                {"PlayerCanTeleport", [](lua_State* L) -> int {
            lua_pushboolean(L, 1); return 1;
        }},
                // Which of three resurrect popups to raise. Both false picks
                // RESURRECT_NO_TIMER, the plain "accept?" prompt, which is the
                // right one for a player casting a resurrect - sickness and the
                // release timer belong to the spirit healer path, which this
                // client answers itself.
                // Which of the three resurrect dialogs is raised. Both
                // answered false, so ShowResurrectRequest always took the last
                // branch and offered the no-timer one - the variant that does
                // not warn about sickness and does not run out. The flag that
                // decides has been on the wire the whole time, four bytes past
                // where this client was reading.
                {"ResurrectHasSickness", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, (gh && gh->resurrectHasSickness()) ? 1 : 0);
            return 1;
        }},
                {"ResurrectHasTimer", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, (gh && gh->resurrectHasTimer()) ? 1 : 0);
            return 1;
        }},
                // StaticPopup_Show calls this on *every* popup, before it does
                // anything else: `if ( InCinematic() and not
                // info.interruptCinematic )`. It was unbound, so every popup
                // raised there and none of them appeared - and handing the
                // confirmation prompts to FrameXML is what put that call on a
                // live path. The resurrect dialog was the visible half; the
                // group invite, the summon, the talent wipe and the delete-item
                // confirmation were all going the same way.
                //
                // False because this client plays no cinematics, and there is
                // no state to read.
                // ---- The death and release popup ----
                //
                // StaticPopupDialogs["DEATH"] is raised every time the player
                // dies, and its OnShow calls HasSoulstone while its OnAccept
                // calls RepopMe and CannotBeResurrected. All three were
                // unbound, so the release popup raised in OnShow and never
                // appeared - and releasing spirit from it was impossible even
                // if it had.
                {"RepopMe", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->releaseSpirit();
            return 0;
        }},
                // The text for the second button, or nil for no button at all.
                // Driven by PLAYER_SELF_RES_SPELL (Soulstone Resurrection,
                // Reincarnation, Twisting Nether) or SMSG_PRE_RESURRECT.
                {"HasSoulstone", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) {
                const std::string text = gh->getSelfResOptionText();
                if (!text.empty()) {
                    lua_pushlstring(L, text.data(), text.size());
                    return 1;
                }
            }
            lua_pushnil(L);
            return 1;
        }},
                {"UseSoulstone", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->useSelfRes();
            return 0;
        }},
                // False: the corpse is always recoverable here. Answering true
                // would make the death popup close itself.
                {"CannotBeResurrected", [](lua_State* L) -> int {
            lua_pushboolean(L, 0); return 1;
        }},
                // IsActiveBattlefieldArena is not here. lua_system_api has the
                // one that answers it - whether the current map is an arena,
                // in the two values the caller unpacks - and registers after
                // this file, so it was already the one in use. This copy was a
                // flat false in a single value, dead and one value short of
                // the contract if it had ever won.
                // Seconds until the corpse is released automatically, -1 for
                // no timer, 0 when none runs. Latched at death from the
                // server's PLAYER_FIELD_BYTES flags (game/death_release.hpp):
                // a timer gives DEATH_RELEASE_TIMER ("6 Minutes until
                // release"), -1 gives DEATH_RELEASE_NOTIMER.
                {"GetReleaseTimeRemaining", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getReleaseTimeRemainingSec() : 0.0);
            return 1;
        }},
                // Asked from an OnUpdate, so this runs on every frame the
                // popup is up rather than once.
                //
                // IsOutOfBounds decides whether the death popup shows the
                // falling-to-your-death variant, and nothing here says which
                // it is.
                {"IsOutOfBounds", [](lua_State* L) -> int {
            lua_pushboolean(L, 0); return 1;
        }},
                {"CheckTalentMasterDist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L,
                gh && npcWithinInteractRange(gh, gh->getTalentWipeNpcGuid()) ? 1 : 0);
            return 1;
        }},
                {"CheckPetUntrainerDist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && npcWithinInteractRange(gh, gh->getPetUnlearnNpcGuid())) {
                lua_pushnumber(L, 1);
            } else {
                lua_pushnil(L);
            }
            return 1;
        }},
                // ---- Reached through FrameXML's own calls, not directly ----
                //
                // Found by walking outward from each unbound name to the live
                // file that reaches it, rather than judging by the file the
                // call is written in. That distinction had already cost two
                // live raises: GetQuestGreenRange is written in uiparent.lua
                // and reached from the target frame, GetBindingByKey the same
                // way from static popups.
                //
                // The Battle.net set arrives through the unit menu:
                // UnitPopup_OnUpdate asks CanCooperateWithToon, which calls
                // BNGetToonInfo with nothing guarding it. Answering nothing
                // makes the comparison that follows false, which is the same
                // outcome as having no Battle.net friends.
                {"BNGetToonInfo",               [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetFriendInfo",             [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetFriendInfoByID",         [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetFriendInviteInfo",       [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetNumConversationMembers", [](lua_State* L) -> int { lua_pushnumber(L, 0); return 1; }},
                {"BNGetConversationMemberInfo", [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNRequestFOFInfo",            [](lua_State* L) -> int { (void)L; return 0; }},
                // The battleground queue timer, read in a loop from the
                // minimap's battlefield icon while it is shown.
                {"GetBattlefieldPortExpiration", [](lua_State* L) -> int {
            lua_pushnumber(L, 0); return 1; }},
                // The innkeeper's prompt: CONFIRM_BINDER's accept sends the
                // reply, and its OnUpdate hides the popup when the player walks
                // away. Distance to the innkeeper is not tracked, and staying
                // up is the lesser wrong - the server refuses a bind from too
                // far off anyway.
                {"ConfirmBinder", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->confirmBinder();
            return 0;
        }},
                // Both are asked from the confirmation's own OnUpdate and both
                // used to answer a flat yes, so neither dialog ever closed
                // itself: walking away from the innkeeper left the bind
                // confirmation on screen, and the server refuses the request
                // that button then sends.
                //
                // Five yards is what the server means by interacting -
                // AzerothCore's INTERACTION_DISTANCE - measured against the
                // npc each dialog names. A dialog whose npc has gone out of
                // sight has no entity to measure, and that answers no for the
                // same reason: it is no longer there to talk to.
                {"CheckBinderDist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && npcWithinInteractRange(gh, gh->getBinderGuid()) ? 1 : 0);
            return 1;
        }},
                {"InCinematic", [](lua_State* L) -> int {
            lua_pushboolean(L, 0); return 1;
        }},
                // The other half of RESURRECT_NO_TIMER's OnCancel:
                // `UnitIsDead("player") and not UnitIsControlling("player")`.
                // Controlling means driving a vehicle or a possessed creature,
                // neither of which this client has.
                {"UnitIsControlling", [](lua_State* L) -> int {
            lua_pushboolean(L, 0); return 1;
        }},

                // ---- What chatframe.lua's slash commands call ----
                //
                // Forty-eight names in that file were unbound, and unlike the
                // Battle.net set they sit behind no feature flag: each is a
                // slash command handler, so each is a raise the moment someone
                // types that command. That is what kept "chat" out of the
                // candidate list, and binding them is what lets it back in.
                //
                // Implemented where this client can do the thing, answered
                // safely where it cannot. A safe answer makes the command do
                // nothing, which is the honest outcome for a feature that is
                // not there; a missing name takes the chat frame down with it.

                // The conditional parser every secure slash command runs its
                // argument through: "/cast [target=player] Arcane Intellect",
                // "/cast [mod:shift] A; B", "/stopcasting [combat]".
                // Returns (action, target) when an alternative matches, nil
                // when none does.
                {"SecureCmdOptionParse", [](lua_State* L) -> int {
            if (lua_isnoneornil(L, 1)) { lua_pushnil(L); return 1; }
            const char* msg = lua_tostring(L, 1);
            if (!msg) { lua_pushnil(L); return 1; }
            const auto res = ui::evaluateMacroDetailed(msg, getGameHandler(L));
            if (!res.matched) { lua_pushnil(L); return 1; }
            lua_pushstring(L, res.action.c_str());
            if (!res.targetToken.empty()) lua_pushstring(L, res.targetToken.c_str());
            else lua_pushnil(L);
            return 2;
        }},
                {"GuildInfo", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestGuildInfo();
            return 0;
        }},
                {"GuildSetLeader", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name) gh->setGuildLeader(name);
            return 0;
        }},
                // Not logging, and there is nothing to turn on - false is the
                // true answer rather than a placeholder.
                {"LoggingChat",   [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                {"LoggingCombat", [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                {"BNIsFriend",      [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                {"BNIsToonBlocked", [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                {"BNGetNumFriendInvites", [](lua_State* L) -> int { lua_pushnumber(L, 0); return 1; }},
                {"GetClickFrame", [](lua_State* L) -> int {
            // Ensure __WoweeFrameMT:Click coerces down to boolean (TBC 2.4.3
            // SecureCmdList["CLICK"] passes "" when omitted and "1" when down).
            // Applied lazily here because registerSocialLuaApi runs before
            // LuaEngine::initialize creates __WoweeFrameMT.
            lua_getglobal(L, "__WoweeFrameMT");
            if (lua_istable(L, -1)) {
                lua_getfield(L, -1, "__clickBoolFixed");
                const bool alreadyFixed = lua_toboolean(L, -1) != 0;
                lua_pop(L, 2);
                if (!alreadyFixed) {
                    if (luaL_dostring(L,
                            "if __WoweeFrameMT and __WoweeFrameMT.Click and not __WoweeFrameMT.__clickBoolFixed then\n"
                            "    local rawClick = __WoweeFrameMT.Click\n"
                            "    __WoweeFrameMT.__clickBoolFixed = true\n"
                            "    function __WoweeFrameMT:Click(button, down)\n"
                            "        local isDown = (down == true) or (down ~= nil and down ~= false and down ~= '' and tonumber(down) ~= 0)\n"
                            "        return rawClick(self, button, isDown)\n"
                            "    end\n"
                            "end\n") != 0) {
                        lua_pop(L, 1);
                    }
                }
            } else {
                lua_pop(L, 1);
            }

            const char* name = luaL_optstring(L, 1, nullptr);
            if (!name || !*name) return luaReturnNil(L);
            lua_getglobal(L, name);
            if (tableWidgetId(L, -1) != 0) {
                return 1;
            }
            lua_pop(L, 1);
            return luaReturnNil(L);
        }},
                // Pet autocast is left alone deliberately rather than wired to
                // togglePetSpellAutocast: these two say enable and disable, the
                // client can only toggle, and nothing reads back which state a
                // pet spell is in - so "enable" on an already-autocasting spell
                // would turn it off. Doing nothing beats doing the opposite.
                // The three pet-autocast slash commands. They pass the spell by
                // *name*, since that is what the player typed and what
                // SecureCmdOptionParse hands back - the pet bar's own toggle
                // takes a slot and is bound separately.
                //
                // Only sent when the state would actually change: the wire has
                // a toggle and nothing else, so asking to enable something
                // already on would turn it off, which is the opposite of what
                // was typed.
                {"EnableSpellAutocast",  [](lua_State* L) -> int {
            return setPetAutocastByName(L, true);
        }},
                {"DisableSpellAutocast", [](lua_State* L) -> int {
            return setPetAutocastByName(L, false);
        }},
                // ToggleSpellAutocast(spell, bookType) - asked in two shapes.
                //
                // The spellbook passes a book *slot* and the book it belongs
                // to; /petautocasttoggle passes a name. Only the name was
                // handled, so right-clicking a pet spell in the spellbook
                // looked up a pet spell called "12" and toggled nothing at all.
                {"ToggleSpellAutocast",  [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = (!lua_isnoneornil(L, 2) && lua_isnumber(L, 1))
                ? spellIdForCall(L, gh)
                : petSpellByName(gh, luaL_optstring(L, 1, ""));
            if (gh && id != 0) gh->togglePetSpellAutocast(id);
            return 0;
        }},
                // The four chat-window list editors moved to
                // lua_system_api.cpp, beside the chat window store they write
                // to. Two registrations of one name would be settled by load
                // order, so they are not also here.
                                // The eight channel moderation commands. Every one is the
                // same packet - channel name then player name - and none of
                // them was ever sent: the opcodes existed and nothing built
                // them, so /cinvite and the channel entries on the unit menu
                // reached bindings with nothing behind them.
                {"ChannelInvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_INVITE, ch, who);
            return 0;
        }},
                                {"ChannelMute", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_MUTE, ch, who);
            return 0;
        }},
                                {"ChannelUnmute", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_UNMUTE, ch, who);
            return 0;
        }},
                                {"ChannelUnban", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* who = luaL_optstring(L, 2, "");
            if (gh && ch && who && *ch && *who)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_UNBAN, ch, who);
            return 0;
        }},
                {"ChannelToggleAnnouncements", [](lua_State* L) -> int { (void)L; return 0; }},
                {"DisplayChannelOwner",      [](lua_State* L) -> int { (void)L; return 0; }},
                // /chatlist with a name: the server's member list, which the
                // client prints as CHAT_MSG_CHANNEL_LIST ("[6. chantestx]
                // *Edrikf", pair 6). Without one, the joined channels in one
                // CHAT_MSG_CHANNEL_LIST line with no channel, which ChatFrame
                // prints as it comes: "[1. General - Stormwind City] [2.
                // Trade - Stormwind City] ... [5. LookingForGroup]" (pair 6).
                {"ListChannels", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    if (!gh) return 0;
                    const auto& joined = gh->getJoinedChannels();
                    std::string line;
                    for (size_t i = 0; i < joined.size(); ++i) {
                        if (joined[i].empty()) continue;
                        if (!line.empty()) line += ' ';
                        line += "[" + std::to_string(i + 1) + ". " + joined[i] + "]";
                    }
                    gh->fireAddonEvent("CHAT_MSG_CHANNEL_LIST",
                        {line, "", "", "", "", "", "0", "0", "", "0", "0", "0x0000000000000000"});
                    return 0;
                }},
                {"ListChannelByName", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    if (!gh) return 0;
                    std::string name = lua_isstring(L, 1) ? lua_tostring(L, 1) : "";
                    if (lua_isnumber(L, 1)) {
                        const int index = static_cast<int>(lua_tonumber(L, 1));
                        const auto& joined = gh->getJoinedChannels();
                        if (index < 1 || index > static_cast<int>(joined.size())) return 0;
                        name = joined[static_cast<size_t>(index) - 1];
                    }
                    if (!name.empty()) gh->requestChannelList(name, true);
                    return 0;
                }},
                // SetChannelPassword(channel, password) - the same shape again,
                // and the one place an empty second string is meant: sending
                // no password is how a channel's password is taken off.
                {"SetChannelPassword", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* ch = luaL_optstring(L, 1, "");
            const char* pass = luaL_optstring(L, 2, "");
            if (gh && ch && *ch)
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_PASSWORD, ch,
                                      pass ? pass : "", /*allowEmptyTarget=*/true);
            return 0;
        }},
                // The four arena team commands. Each is named by a static
                // popup's button and by a slash command - /teaminvite,
                // /teamquit, /teamkick, /teamcaptain - and all four did
                // nothing: the popup closed, the command was accepted, and no
                // packet was sent. The opcodes have been in the maps the whole
                // time with nothing building them.
                //
                // The first argument is the team's position in the list, which
                // is how the interface counts the three bracket sizes; the wire
                // is addressed by the team's own id.
                {"ArenaTeamInviteByName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = arenaTeamIdAtIndex(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            const char* name = luaL_optstring(L, 2, "");
            if (gh && id) gh->arenaTeamInvite(id, name ? name : "");
            return 0;
        }},
                {"ArenaTeamLeave", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = arenaTeamIdAtIndex(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (gh && id) gh->arenaTeamLeave(id);
            return 0;
        }},
                {"ArenaTeamSetLeaderByName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = arenaTeamIdAtIndex(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            const char* name = luaL_optstring(L, 2, "");
            if (gh && id) gh->arenaTeamSetLeader(id, name ? name : "");
            return 0;
        }},
                {"ArenaTeamUninviteByName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = arenaTeamIdAtIndex(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            const char* name = luaL_optstring(L, 2, "");
            if (gh && id) gh->arenaTeamRemove(id, name ? name : "");
            return 0;
        }},
                {"BNGetConversationInfo",    [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNInviteToConversation",   [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNLeaveConversation",      [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNListConversation",       [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNSendConversationMessage",[](lua_State* L) -> int { (void)L; return 0; }},
                {"BNSendWhisper",            [](lua_State* L) -> int { (void)L; return 0; }},
                // ConsoleExec(command) - the console, of which one command is
                // reachable and worth honouring.
                //
                // SlashCmdList["RELOAD"] is ConsoleExec("reloadui") and nothing
                // else, and this client's chat tries SlashCmdList before its
                // own registry - so /reload, /reloadui and /rl all landed here
                // and did nothing while the client's own reload sat behind
                // them. Routed to the same request ReloadUI makes.
                //
                // And `name value`, which is /console's everyday use: setting a
                // CVar from a macro. Handed to SetCVar so it is applied exactly
                // as the options panel would apply it.
                {"ConsoleExec", [](lua_State* L) -> int {
            const std::string line(luaL_optstring(L, 1, ""));
            const size_t start = line.find_first_not_of(' ');
            if (start == std::string::npos) return 0;
            const size_t space = line.find(' ', start);
            std::string name = line.substr(start, space == std::string::npos ? std::string::npos : space - start);
            std::string lower = name;
            toLowerInPlace(lower);
            if (lower == "reloadui") {
                if (auto* svc = getLuaServices(L); svc && svc->requestReloadUI) {
                    svc->requestReloadUI();
                }
                return 0;
            }
            if (space == std::string::npos) return 0;
            const size_t valueStart = line.find_first_not_of(' ', space);
            if (valueStart == std::string::npos) return 0;
            const size_t valueEnd = line.find_last_not_of(' ');
            lua_pushstring(L, name.c_str());
            lua_pushstring(L, line.substr(valueStart, valueEnd - valueStart + 1).c_str());
            callGlobal(L, "SetCVar", 2);
            return 0;
        }},
                // The two buttons under the AddOns list. EnableAddOn and
                // DisableAddOn have driven the real setting for a while; these
                // two were left discarding the click, so "Disable All" looked
                // like a button that does not work. They are the same
                // instruction, once per addon.
                //
                // The character argument is ignored for the same reason
                // EnableAddOn ignores it: this client keeps one enabled list,
                // not one per character.
                {"DisableAllAddOns",         [](lua_State* L) -> int {
                    return setAllAddOnsEnabled(L, false);
                }},
                {"EnableAllAddOns",          [](lua_State* L) -> int {
                    return setAllAddOnsEnabled(L, true);
                }},
                {"SetTaxiBenchmarkMode",     [](lua_State* L) -> int { (void)L; return 0; }},
                {"StopMacro",                [](lua_State* L) -> int { (void)L; return 0; }},
                // The targeting variants this client has no equivalent for.
                // targetEnemy and targetFriend do not filter to players, and
                // one last-target is tracked rather than one per side - so
                // wiring these to the nearest thing would target the wrong
                // unit, which is worse than not answering the command.
                {"TargetLastEnemy", [](lua_State* L) -> int {
                    if (auto* gh = getGameHandler(L)) gh->targetLastEnemy();
                    return 0;
                }},
                {"TargetLastFriend", [](lua_State* L) -> int {
                    if (auto* gh = getGameHandler(L)) gh->targetLastFriend();
                    return 0;
                }},
                {"TargetNearestEnemyPlayer", [](lua_State* L) -> int {
                    if (auto* gh = getGameHandler(L)) gh->targetNearestEnemyPlayer(wantsReverseArg(L));
                    return 0;
                }},
                {"TargetNearestFriendPlayer", [](lua_State* L) -> int {
                    if (auto* gh = getGameHandler(L)) gh->targetNearestFriendPlayer(wantsReverseArg(L));
                    return 0;
                }},
                {"TargetNearestPartyMember", [](lua_State* L) -> int {
                    if (auto* gh = getGameHandler(L)) gh->targetNearestPartyMember(wantsReverseArg(L));
                    return 0;
                }},
                {"TargetNearestRaidMember", [](lua_State* L) -> int {
                    if (auto* gh = getGameHandler(L)) gh->targetNearestRaidMember(wantsReverseArg(L));
                    return 0;
                }},
                {"StartDuel", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "target");
            if (!gh || !unit) return 0;
            // SecureCmdList DUEL passes the bare "/duel" through as "".
            std::string uid(*unit ? unit : "target");
            toLowerInPlace(uid);
            if (const uint64_t guid = resolveUnitGuid(gh, uid)) gh->proposeDuel(guid);
            return 0;
        }},
                {"RandomRoll", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            int mn = static_cast<int>(luaL_optnumber(L, 1, 1));
            int mx = static_cast<int>(luaL_optnumber(L, 2, 100));
            if (gh) gh->randomRoll(mn, mx);
            return 0;
        }},
                {"JoinChannelByName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_checkstring(L, 1);
            const char* pw = luaL_optstring(L, 2, "");
            if (gh) gh->joinChannel(name, pw);
            return 0;
        }},
                {"LeaveChannelByName", [](lua_State* L) -> int {
            // The panel's Leave passes the name it shows, "General" for
            // "General - Stormwind City" (ChannelListDropDown.channelName).
            auto* gh = getGameHandler(L);
            const char* name = luaL_checkstring(L, 1);
            if (!gh) return 0;
            const std::string joined = gh->getChatHandler() ? gh->getChatHandler()->resolveChannelName(name) : "";
            gh->leaveChannel(joined.empty() ? std::string(name) : joined);
            return 0;
        }},
                // GetChannelName(indexOrName) → id, name, instanceID
                //
                // Three values, and the first is a NUMBER. This was returning
                // the seven-value shape GetChannelDisplayInfo uses, so the
                // channel number came back as the channel's name and
                // chatframe.lua compared a string to a number -
                // `if ( channelNum <= 0 )` - which raises rather than failing
                // quietly. Addressing a channel by number, "/1 hello", went
                // through exactly that line.
                //
                // Zero means "not in that channel", which is what every caller
                // tests for.
                {"GetChannelName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnumber(L, 0); lua_pushnil(L); lua_pushnumber(L, 0); return 3; }
            const auto& joined = gh->getJoinedChannels();

            int index = 0;
            if (lua_isnumber(L, 1)) {
                index = static_cast<int>(lua_tonumber(L, 1));
            } else if (const char* wanted = lua_tostring(L, 1)) {
                // Accepts a name as well as an index; chat's slash handlers
                // pass whichever the player typed.
                for (size_t i = 0; i < joined.size(); ++i) {
                    if (!joined[i].empty() && joined[i] == wanted) { index = static_cast<int>(i) + 1; break; }
                }
            }
            if (index < 1 || index > static_cast<int>(joined.size()) ||
                joined[static_cast<size_t>(index) - 1].empty()) {
                lua_pushnumber(L, 0);
                lua_pushnil(L);
                lua_pushnumber(L, 0);
                return 3;
            }
            lua_pushnumber(L, index);
            lua_pushstring(L, joined[static_cast<size_t>(index) - 1].c_str());
            lua_pushnumber(L, 0);   // instanceID - one instance of each here
            return 3;
        }},
    };
    for (const auto& [name, func] : api) {
        lua_pushcfunction(L, func);
        lua_setglobal(L, name);
    }

    // TBC 2.4.3 Button:Click(mouseButton, down) coerces the second argument to
    // a Lua boolean: SecureCmdList["CLICK"] passes "" when down is omitted on
    // "/click Name RightButton" and "1" on "/click Name MiddleButton 1".
    if (luaL_dostring(L,
            "if __WoweeFrameMT and __WoweeFrameMT.Click and not __WoweeFrameMT.__clickBoolFixed then\n"
            "    local rawClick = __WoweeFrameMT.Click\n"
            "    __WoweeFrameMT.__clickBoolFixed = true\n"
            "    function __WoweeFrameMT:Click(button, down)\n"
            "        local isDown = (down == true) or (down ~= nil and down ~= false and down ~= '' and tonumber(down) ~= 0)\n"
            "        return rawClick(self, button, isDown)\n"
            "    end\n"
            "end\n") != 0) {
        lua_pop(L, 1);
    }
}

} // namespace wowee::addons
