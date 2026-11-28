// lua_unit_api.cpp - Unit query, stats, party/raid, and player state Lua API bindings.
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#include "game/shapeshift_forms.hpp"
#include "game/spell_prerequisites.hpp"
#include "game/update_field_helpers.hpp"
#include <bit>
#include <optional>
#include "game/game_utils.hpp"
#include "game/bg_score_defs.hpp"
#include "game/world_state_ui.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "ui/unit_portrait.hpp"
#include "addons/lua_api_helpers.hpp"

namespace wowee::addons {

static int lua_UnitName(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* unit = resolveUnit(L, uid);
    // No game object branch here either, for the reason in UnitExists: a name
    // is the one answer about an object that would have been right, and giving
    // it while UnitExists says no is a unit that half exists.
    // Second return is the realm. Build 8606 answers nil for a unit it can
    // see and "" for a group member it cannot (UnitName("raid1") and
    // UnitName("party1") of a member in another zone return "Edricc", "" -
    // _experiments/20261118T000639Z.raid_roster/measurements.log).
    if (unit && !unit->getName().empty()) {
        lua_pushstring(L, unit->getName().c_str());
        lua_pushnil(L);
        return 2;
    } else {
        // Fallback: party member name for out-of-range members
        auto* gh = getGameHandler(L);
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        const auto* pm = findPartyMember(gh, guid);
        const auto* pmPet = pm ? nullptr : findPartyMemberByPet(gh, guid);
        const auto object = (gh && guid != 0 && (uidStr == "npc" || uidStr == "questnpc"))
            ? gh->getEntityManager().getEntity(guid) : nullptr;
        if (pm && !pm->name.empty()) {
            lua_pushstring(L, pm->name.c_str());
            lua_pushstring(L, "");
            return 2;
        } else if (pmPet && !pmPet->petName.empty()) {
            lua_pushstring(L, pmPet->petName.c_str());
            lua_pushnil(L);
            return 2;
        } else if (object && object->getType() == game::ObjectType::GAMEOBJECT) {
            // The object whose gossip or quest window is open. GossipFrame
            // titles itself UnitName("npc"); on Rizzle's Unguarded Plans the
            // original shows the object's name there, WoWee said "Unknown"
            // (_experiments/20261117T171500Z.pair0_go_ghost_pet). Only these
            // two tokens: no other unit token names an object.
            const auto name = std::static_pointer_cast<game::GameObject>(object)->getName();
            assert(!name.empty());
            lua_pushstring(L, name.c_str());
        } else if (gh && guid != 0) {
            // Try player name cache
            const std::string& cached = gh->lookupName(guid);
            if (!cached.empty()) {
                lua_pushstring(L, cached.c_str());
            } else {
                // The player's own name, from the list they picked it off.
                //
                // "Unknown" is a real answer for a stranger whose name query
                // has not come back, and a wrong one for the player: the
                // client knows who they are before it knows anything else -
                // world_loader reads this very name to set up per-character
                // SavedVariables, two lines before it loads the addons.
                //
                // Addons ask at load and keep the answer. Bagnon takes
                // UnitName('player') into a local at file scope and compares
                // every later answer against it to decide whether a bag is the
                // live one or a remembered one; given "Unknown" once, it spent
                // the session certain it was looking at an offline character
                // and drew its bags out of an empty database. No error, no
                // warning, an empty window.
                std::string own;
                if (guid == gh->getPlayerGuid()) {
                    for (const auto& c : gh->getCharacters()) {
                        if (c.guid == guid) { own = c.name; break; }
                    }
                }
                lua_pushstring(L, own.empty() ? "Unknown" : own.c_str());
            }
        } else {
            // No such unit: nil, as build 8606 answers UnitName("target")
            // with nothing targeted. Addons test the name for presence
            // (MangAdmin's Selection("none") does `not UnitName("target")`).
            lua_pushnil(L);
        }
    }
    return 1;
}


static int lua_UnitHealth(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    auto* unit = resolveUnit(L, uid);
    if (unit) {
        lua_pushnumber(L, unitAppearsDeadByDynFlags(gh, unit) ? 0 : unit->getHealth());
    } else {
        // Fallback: party member stats for out-of-range members and their pets
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        const auto* pm = findPartyMember(gh, guid);
        const auto* pmPet = pm ? nullptr : findPartyMemberByPet(gh, guid);
        lua_pushnumber(L, pm ? pm->curHealth : (pmPet ? pmPet->petCurHealth : 0));
    }
    return 1;
}

static int lua_UnitHealthMax(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* unit = resolveUnit(L, uid);
    if (unit) {
        lua_pushnumber(L, unit->getMaxHealth());
    } else {
        auto* gh = getGameHandler(L);
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        const auto* pm = findPartyMember(gh, guid);
        const auto* pmPet = pm ? nullptr : findPartyMemberByPet(gh, guid);
        lua_pushnumber(L, pm ? pm->maxHealth : (pmPet ? pmPet->petMaxHealth : 0));
    }
    return 1;
}

/// Rage (1) and runic power (6) are held in tenths: the update field says 155
/// where the interface says 15. Build 8606 answers UnitMana/UnitManaMax in
/// whole points (a warrior's maximum is 100, not 1000), and the power bar,
/// its text and every addon reading them count in those.
static uint32_t interfacePower(uint8_t type, uint32_t raw) {
    return (type == 1 || type == 6) ? raw / 10 : raw;
}

/// UnitPower(unit, powerType) - the second argument names *which* bar.
///
/// Absent, it means the one the unit is using, which is what the main power
/// bar wants. Given, it names one of the seven, and alternatepowerbar.lua is
/// the caller that needs it: a druid in a form has energy or rage as its
/// current power and mana as an alternate, and that frame asks for the
/// alternate by index. Ignoring the argument answered with the current power,
/// so the mana bar shown beside a cat's energy bar was that same energy.
///
/// The seven are all tracked - Entity keeps powers[7] and maxPowers[7] - so
/// this is a matter of reading the one asked for.
static int lua_UnitPower(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    const bool byType = lua_isnumber(L, 2);
    const uint8_t want = byType ? static_cast<uint8_t>(lua_tonumber(L, 2)) : 0;
    auto* unit = resolveUnit(L, uid);
    if (unit) {
        const uint8_t type = byType ? want : (unit->getPowerType() < 7 ? unit->getPowerType() : 0);
        lua_pushnumber(L, interfacePower(type, unit->getPowerByType(type)));
    } else {
        auto* gh = getGameHandler(L);
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        const auto* pm = findPartyMember(gh, guid);
        const auto* pmPet = pm ? nullptr : findPartyMemberByPet(gh, guid);
        if (pm) {
            const bool same = (!byType || pm->powerType == want);
            lua_pushnumber(L, same ? interfacePower(pm->powerType, pm->curPower) : 0);
        } else if (pmPet) {
            const bool same = (!byType || pmPet->petPowerType == want);
            lua_pushnumber(L, same ? interfacePower(pmPet->petPowerType, pmPet->petCurPower) : 0);
        } else {
            lua_pushnumber(L, 0);
        }
    }
    return 1;
}

/// UnitPowerMax(unit, powerType) - the same, and the one that decides whether
/// the alternate bar is drawn at all: alternatepowerbar tests this against zero
/// before showing itself.
static int lua_UnitPowerMax(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    const bool byType = lua_isnumber(L, 2);
    const uint8_t want = byType ? static_cast<uint8_t>(lua_tonumber(L, 2)) : 0;
    auto* unit = resolveUnit(L, uid);
    if (unit) {
        const uint8_t type = byType ? want : (unit->getPowerType() < 7 ? unit->getPowerType() : 0);
        lua_pushnumber(L, interfacePower(type, unit->getMaxPowerByType(type)));
    } else {
        auto* gh = getGameHandler(L);
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        const auto* pm = findPartyMember(gh, guid);
        const auto* pmPet = pm ? nullptr : findPartyMemberByPet(gh, guid);
        if (pm) {
            const bool same = (!byType || pm->powerType == want);
            lua_pushnumber(L, same ? interfacePower(pm->powerType, pm->maxPower) : 0);
        } else if (pmPet) {
            const bool same = (!byType || pmPet->petPowerType == want);
            lua_pushnumber(L, same ? interfacePower(pmPet->petPowerType, pmPet->petMaxPower) : 0);
        } else {
            lua_pushnumber(L, 0);
        }
    }
    return 1;
}

static int lua_UnitLevel(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* unit = resolveUnit(L, uid);
    if (unit) {
        // A world boss (creature rank 3) answers -1, which the target frame
        // draws as the skull and the tooltip as "Level ??" - native shows
        // Chromaggus (rank 3, level 63) that way to a level-255 GM, so it is
        // the rank and not the level gap.
        auto* gh = getGameHandler(L);
        if (gh && unit->getType() == game::ObjectType::UNIT &&
            gh->getCreatureRank(unit->getEntry()) == 3) {
            lua_pushnumber(L, -1);
            return 1;
        }
        const int reaction = (!gh || unit->getGuid() == gh->getPlayerGuid())
                                 ? 5
                                 : gh->unitReactionToPlayer(*unit);
        lua_pushnumber(L, game::drunkPerceivedUnitLevel(
            static_cast<int>(unit->getLevel()),
            gh ? gh->getPlayerDrunkValue() : 0u,
            reaction));
    } else {
        auto* gh = getGameHandler(L);
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        const auto* pm = findPartyMember(gh, guid);
        lua_pushnumber(L, pm ? pm->level : 0);
    }
    return 1;
}

static int lua_UnitExists(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* unit = resolveUnit(L, uid);
    // A game object is not a unit, and saying otherwise here does not stop at
    // the name. This client targets objects because its right-click path reads
    // the selection back, and its own target frame drew one greyed out and
    // asked nothing further. FrameXML asks a great deal further - dead, level,
    // classification, reaction - and every one of those reads the zero behind
    // an object that has no such field, so a targeted mailbox came up dead, at
    // skull level, with an attackable portrait. Retail never targets one at
    // all; the selection stays for the interaction path, and the interface is
    // told what it asked, which is that there is no unit here.
    if (unit) {
        lua_pushboolean(L, 1);
    } else {
        // Party members and their pets in other zones don't have entities but still "exist"
        auto* gh = getGameHandler(L);
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        lua_pushboolean(L, guid != 0 &&
                        (findPartyMember(gh, guid) != nullptr || findPartyMemberByPet(gh, guid) != nullptr));
    }
    return 1;
}

static int lua_UnitIsDead(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    auto* unit = resolveUnit(L, uid);
    if (unit) {
        lua_pushboolean(L, unit->getHealth() == 0 || unitAppearsDeadByDynFlags(gh, unit));
    } else {
        // Fallback: party member stats for out-of-range members and their pets
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
        const auto* pm = findPartyMember(gh, guid);
        const auto* pmPet = pm ? nullptr : findPartyMemberByPet(gh, guid);
        // MEMBER_STATUS_DEAD (CMaNGOS GroupMemberStatus); a ghost is not dead.
        const bool dead = pm ? ((pm->onlineStatus & 0x04) != 0)
                             : (pmPet ? (pmPet->petMaxHealth > 0 && pmPet->petCurHealth == 0) : false);
        lua_pushboolean(L, dead);
    }
    return 1;
}

static int lua_UnitClass(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    auto* unit = resolveUnit(L, uid);
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    // A group member out of sight has no entity but still a class: native
    // answers "Rogue", "ROGUE" for raid1 in another zone, from the name query
    // cache (the only packet that carries a class).
    const bool groupMember = gh && !unit && findPartyMember(gh, resolveUnitGuid(gh, uidStr));
    if ((unit || groupMember) && gh) {

        uint8_t classId = 0;
        if (uidStr == "player") {
            classId = gh->getPlayerClass();
        } else {
            // Read class from UNIT_FIELD_BYTES_0 (class is byte 1)
            uint64_t guid = resolveUnitGuid(gh, uidStr);
            if (guid != 0) {
                auto entity = gh->getEntityManager().getEntity(guid);
                if (entity) {
                    uint32_t bytes0 = entity->getField(
                        game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0));
                    classId = static_cast<uint8_t>((bytes0 >> 8) & 0xFF);
                }
            }
            // Fallback: check name query class/race cache
            if (classId == 0 && guid != 0) {
                classId = gh->lookupPlayerClass(guid);
            }
        }
        // Nothing at all when the class is not known, because that is what WoW
        // answers for a unit it cannot see and what every caller is written
        // against: `local _, class = UnitClass(self.unit); if ( class ) then`.
        //
        // "UNKNOWN" passes that guard and then indexes nothing -
        // CLASS_ICON_TCOORDS has no such key - so the line after it unpacked a
        // nil. ArenaEnemyFrame_OnLoad does exactly this, which took the whole
        // of Blizzard_ArenaUI down at load. A binding that answers a constant
        // where the real one answers nothing defeats every guard written for
        // it, and the guard is the caller saying it already knows how to cope.
        //
        // The token decides: it is the one thing that knows which class ids
        // WoW actually uses, and the two callers in the social API ask it the
        // same question for the same reason.
        const char* token = luaClassToken(classId);
        if (!token) return 0;
        // Second is the uppercase token, not the display name again. Every
        // class-indexed table in FrameXML is keyed by it, so answering "Mage"
        // where "MAGE" was meant looked up nothing: SetPortraitTexture found no
        // CLASS_ICON_TCOORDS entry and fell back to the placeholder portrait,
        // which is the blue question mark on the character sheet.
        // A unit that is not a player answers its own name first: native
        // 2.4.3 UnitClass("pet") of a felhunter is "Flaajhom", "PALADIN".
        if (unit && unit->getType() != game::ObjectType::PLAYER) lua_pushstring(L, unit->getName().c_str());
        else lua_pushstring(L, kLuaClasses[classId]);
        lua_pushstring(L, token);
        lua_pushnumber(L, classId);
        return 3;
    }
    // The unit does not exist, which is the case WoW answers nothing for. See
    // above: a constant here reads as a class the caller then looks up.
    return 0;
}

// UnitIsGhost(unit) - true if unit is in ghost form
static int lua_UnitIsGhost(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    if (uidStr == "player") {
        lua_pushboolean(L, gh->isPlayerGhost());
    } else {
        // Check UNIT_FIELD_FLAGS for UNIT_FLAG_GHOST (0x00000100) - best approximation
        uint64_t guid = resolveUnitGuid(gh, uidStr);
        bool ghost = false;
        if (guid != 0) {
            auto entity = gh->getEntityManager().getEntity(guid);
            if (entity) {
                // Ghost is PLAYER_FLAGS bit 0x10, NOT UNIT_FIELD_FLAGS bit 0x100
                // (which is UNIT_FLAG_IMMUNE_TO_PC - would flag immune NPCs as ghosts).
                uint32_t pf = entity->getField(game::fieldIndex(game::UF::PLAYER_FLAGS));
                ghost = (pf & 0x00000010) != 0;
            } else if (const auto* pm = findPartyMember(gh, guid)) {
                // Out of view: MEMBER_STATUS_GHOST from the party stats.
                ghost = (pm->onlineStatus & 0x08) != 0;
            }
        }
        lua_pushboolean(L, ghost);
    }
    return 1;
}

// UnitIsDeadOrGhost(unit)
static int lua_UnitIsDeadOrGhost(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* unit = resolveUnit(L, uid);
    auto* gh = getGameHandler(L);
    bool dead = unit && (unit->getHealth() == 0 || unitAppearsDeadByDynFlags(gh, unit));
    if (!dead && gh) {
        std::string uidStr(uid);
        toLowerInPlace(uidStr);
        if (uidStr == "player") dead = gh->isPlayerGhost() || gh->isPlayerDead();
        else if (!unit) {
            // Out of view: MEMBER_STATUS_DEAD or _GHOST from the party stats.
            if (const auto* pm = findPartyMember(gh, resolveUnitGuid(gh, uidStr)))
                dead = (pm->onlineStatus & (0x04 | 0x08)) != 0;
        } else {
            // A released player keeps health 1 as a ghost.
            dead = (unit->getField(game::fieldIndex(game::UF::PLAYER_FLAGS)) & 0x10u) != 0 &&
                   unit->getType() == game::ObjectType::PLAYER;
        }
    }
    lua_pushboolean(L, dead);
    return 1;
}

// UnitIsAFK(unit), UnitIsDND(unit)
/// A unit predicate answered from one bit of PLAYER_FLAGS.
///
/// Answers 1 or nil, the way WoW answers a Unit predicate. bnet.lua tests
/// `UnitIsAFK("player") == 1`, which a boolean fails silently, and the two
/// chat sites test it for truth - 1 and nil satisfy both, where true/false
/// and 1/0 each break one of them.
///
/// PLAYER_FLAGS, not UNIT_FIELD_FLAGS: 0x01 there is UNIT_FLAG_SERVER_CONTROLLED
/// and has nothing to do with being away.
static int pushPlayerFlagPredicate(lua_State* L, uint32_t bit, uint16_t partyStatusBit) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid != 0) {
        auto entity = gh->getEntityManager().getEntity(guid);
        if (entity) {
            uint32_t playerFlags = entity->getField(game::fieldIndex(game::UF::PLAYER_FLAGS));
            if (playerFlags & bit) lua_pushnumber(L, 1); else lua_pushnil(L);
            return 1;
        }
        if (const auto* pm = findPartyMember(gh, guid)) {
            if (pm->onlineStatus & partyStatusBit) lua_pushnumber(L, 1); else lua_pushnil(L);
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

// PLAYER_FLAGS: 0x1 is the group leader, 0x2 AFK, 0x4 DND.
static int lua_UnitIsAFK(lua_State* L) {
    return pushPlayerFlagPredicate(L, 0x02, 0x40);
}

static int lua_UnitIsDND(lua_State* L) {
    return pushPlayerFlagPredicate(L, 0x04, 0x80);
}

// UnitPlayerControlled(unit) - true for players and player-controlled pets
static int lua_UnitPlayerControlled(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { return luaReturnFalse(L); }
    auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity) { return luaReturnFalse(L); }
    // Players are always player-controlled; pets check UNIT_FLAG_PLAYER_CONTROLLED
    if (entity->getType() == game::ObjectType::PLAYER) {
        lua_pushboolean(L, 1);
    } else {
        uint32_t flags = entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_FLAGS));
        lua_pushboolean(L, (flags & game::UNIT_FLAG_PLAYER_CONTROLLED) != 0);
    }
    return 1;
}

// UnitIsTapped(unit) - someone holds the tap. See unitIsTapped.
static int lua_UnitIsTapped(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "target");
    auto* unit = resolveUnit(L, uid);
    if (!unit) { return luaReturnFalse(L); }
    lua_pushboolean(L, game::unitIsTapped(unit->getDynamicFlags()));
    return 1;
}

// UnitIsTappedByPlayer(unit) - the player holds the tap. See unitIsTappedByPlayer.
static int lua_UnitIsTappedByPlayer(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "target");
    auto* unit = resolveUnit(L, uid);
    if (!unit) { return luaReturnFalse(L); }
    lua_pushboolean(L, game::unitIsTappedByPlayer(unit->getDynamicFlags(), game::isPreWotlk()));
    return 1;
}

// UnitIsTappedByAllThreatList(unit) - shared tag (WotLK only).
static int lua_UnitIsTappedByAllThreatList(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "target");
    auto* unit = resolveUnit(L, uid);
    if (!unit) { return luaReturnFalse(L); }
    lua_pushboolean(L, game::unitIsTappedByAllThreatList(unit->getDynamicFlags(), game::isPreWotlk()));
    return 1;
}

namespace {

/// A unit's standing on a mob's threat list: the status WoW reports, its raw
/// threat, and the leader's.
///
/// One place, because UnitThreatSituation and UnitDetailedThreatSituation must
/// agree - the indicator's colour comes from the first and its number from the
/// second, and two copies of the rule would eventually disagree about which
/// unit is tanking while the number beside it said otherwise.
///
/// Answers false when no list has arrived for this mob, which is not the same
/// as being absent from one: the caller falls back to guessing from whom the
/// mob is attacking, and only a list that exists can say "not on it".
struct ThreatStanding {
    int status = 0;          ///< 0 none, 1 threat, 2 insecurely, 3 securely tanking
    uint32_t threat = 0;
    uint32_t topThreat = 0;
    bool onList = false;
};

bool threatStandingFor(game::GameHandler* gh, uint64_t unitGuid, uint64_t mobGuid,
                       ThreatStanding& out) {
    if (!gh || unitGuid == 0 || mobGuid == 0) return false;
    const auto* list = gh->getThreatList(mobGuid);
    if (!list || list->empty()) return false;
    out.topThreat = (*list)[0].threat;
    for (size_t i = 0; i < list->size(); ++i) {
        if ((*list)[i].victimGuid != unitGuid) continue;
        out.onList = true;
        out.threat = (*list)[i].threat;
        if (i != 0) { out.status = 1; return true; }
        // Securely tanking only when the lead is clear. WoW's own rule is a
        // percentage margin over the runner-up; at the head with someone close
        // behind it is "insecurely", which is what turns the indicator amber
        // before it turns red.
        const uint32_t next = (list->size() > 1) ? (*list)[1].threat : 0;
        out.status = (list->size() > 1 && next * 11 >= out.topThreat * 10) ? 2 : 3;
        return true;
    }
    return true;  // the list exists and this unit is not on it
}

}  // namespace

// UnitThreatSituation(unit, mobUnit) → 0=not tanking, 1=not tanking but threat, 2=insecurely tanking, 3=securely tanking
static int lua_UnitThreatSituation(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    const char* uid = luaL_optstring(L, 1, "player");
    const char* mobUid = luaL_optstring(L, 2, nullptr);
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t playerUnitGuid = resolveUnitGuid(gh, uidStr);
    if (playerUnitGuid == 0) { return luaReturnZero(L); }
    // If no mob specified, check general combat threat against current target
    uint64_t mobGuid = 0;
    if (mobUid && *mobUid) {
        std::string mStr(mobUid);
        toLowerInPlace(mStr);
        mobGuid = resolveUnitGuid(gh, mStr);
    }
    // The mob's own threat list first, which is what the server actually sent.
    // This used to go straight to the guess below because the list was built
    // from a misread packet and was never worth consulting - SMSG_THREAT_UPDATE
    // was read as though it carried the second guid that only
    // SMSG_HIGHEST_THREAT_UPDATE has.
    ThreatStanding standing;
    if (threatStandingFor(gh, playerUnitGuid, mobGuid, standing)) {
        lua_pushnumber(L, standing.status);
        return 1;
    }
    // Approximate threat: check if the mob is targeting this unit
    if (mobGuid != 0) {
        auto mobEntity = gh->getEntityManager().getEntity(mobGuid);
        if (mobEntity) {
            if (game::unitTargetGuid(*mobEntity) == playerUnitGuid) {
                lua_pushnumber(L, 3); // securely tanking
                return 1;
            }
        }
    }
    // Check if player is in combat (basic threat indicator)
    if (playerUnitGuid == gh->getPlayerGuid() && gh->isInCombat()) {
        lua_pushnumber(L, 1); // in combat but not tanking
        return 1;
    }
    lua_pushnumber(L, 0);
    return 1;
}

// UnitDetailedThreatSituation(unit, mobUnit) → isTanking, status, threatPct, rawThreatPct, threatValue
static int lua_UnitDetailedThreatSituation(lua_State* L) {
    // Use UnitThreatSituation logic for the basics
    auto* gh = getGameHandler(L);
    if (!gh) {
        lua_pushboolean(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 0);
        return 5;
    }
    const char* uid = luaL_optstring(L, 1, "player");
    const char* mobUid = luaL_optstring(L, 2, nullptr);
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t unitGuid = resolveUnitGuid(gh, uidStr);
    uint64_t mobGuid = 0;
    if (mobUid && *mobUid) {
        std::string mStr(mobUid);
        toLowerInPlace(mStr);
        mobGuid = resolveUnitGuid(gh, mStr);
    }

    ThreatStanding standing;
    if (threatStandingFor(gh, unitGuid, mobGuid, standing)) {
        const bool isTanking = (standing.status >= 2);
        double rawPct = 0.0;
        if (standing.topThreat > 0)
            rawPct = 100.0 * standing.threat / standing.topThreat;
        // Against the point where aggro changes hands rather than against the
        // leader: WoW pulls at a tenth clear of the current tank, so a hundred
        // here means "about to take it" and is what the numeric indicator
        // colours on. Whoever holds it is already at a hundred by definition.
        const double pullPct = isTanking ? 100.0 : std::min(100.0, rawPct / 1.1);
        lua_pushboolean(L, isTanking);
        lua_pushnumber(L, standing.status);
        lua_pushnumber(L, pullPct);
        lua_pushnumber(L, rawPct);
        lua_pushnumber(L, standing.threat);
        return 5;
    }

    // No list for this mob yet. The same guess UnitThreatSituation falls back
    // to, and the same lack of a number behind it.
    bool isTanking = false;
    int status = 0;
    if (unitGuid != 0 && mobGuid != 0) {
        auto mobEnt = gh->getEntityManager().getEntity(mobGuid);
        if (mobEnt && game::unitTargetGuid(*mobEnt) == unitGuid) {
            isTanking = true;
            status = 3;
        }
    }
    lua_pushboolean(L, isTanking);
    lua_pushnumber(L, status);
    lua_pushnumber(L, isTanking ? 100.0 : 0.0); // threatPct
    lua_pushnumber(L, isTanking ? 100.0 : 0.0); // rawThreatPct
    lua_pushnumber(L, 0); // threatValue - unknown without the list
    return 5;
}

// UnitDistanceSquared(unit) → distSq, canCalculate
static int lua_UnitDistanceSquared(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 0); lua_pushboolean(L, 0); return 2; }
    const char* uid = luaL_checkstring(L, 1);
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0 || guid == gh->getPlayerGuid()) { lua_pushnumber(L, 0); lua_pushboolean(L, 0); return 2; }
    auto targetEnt = gh->getEntityManager().getEntity(guid);
    auto playerEnt = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (!targetEnt || !playerEnt) { lua_pushnumber(L, 0); lua_pushboolean(L, 0); return 2; }
    float dx = playerEnt->getX() - targetEnt->getX();
    float dy = playerEnt->getY() - targetEnt->getY();
    float dz = playerEnt->getZ() - targetEnt->getZ();
    lua_pushnumber(L, dx*dx + dy*dy + dz*dz);
    lua_pushboolean(L, 1);
    return 2;
}

// CheckInteractDistance(unit, distIndex) → boolean
// distIndex: 1 inspect and 4 follow 30 yards, 2 trade 11.11, 3 duel 10: 3D,
// centre to centre, whatever either unit's combat reach. Native 2.4.3 at a
// boar with reach 0.5, 5 and 23.4, player reach 1.5 and 3: 1 and 4 in at
// 29.978, out at 30.008; 2 in at 11.093, out at 11.113; 3 in at 9.991, out
// at 10.011 (_experiments/20261118T170000Z.melee_range_pair2).
static int lua_CheckInteractDistance(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    const char* uid = luaL_checkstring(L, 1);
    int distIdx = static_cast<int>(luaL_optnumber(L, 2, 4));
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { return luaReturnFalse(L); }
    auto targetEnt = gh->getEntityManager().getEntity(guid);
    auto playerEnt = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (!targetEnt || !playerEnt) { return luaReturnFalse(L); }
    float dx = playerEnt->getX() - targetEnt->getX();
    float dy = playerEnt->getY() - targetEnt->getY();
    float dz = playerEnt->getZ() - targetEnt->getZ();
    float dist = std::sqrt(dx*dx + dy*dy + dz*dz);
    float maxDist = 30.0f; // 1 inspect, 4 follow
    switch (distIdx) {
        case 2: maxDist = 11.11f; break; // trade
        case 3: maxDist = 10.0f; break; // duel
        default: break;
    }
    lua_pushboolean(L, dist <= maxDist);
    return 1;
}

// UnitInRange(unit) → inRange, checkedOk
//
// The raid frames dim a member who has gone too far to help. Forty yards is
// what WoW means by it - the range most party-useful spells share - and the
// second return says whether the question could be answered at all: a member
// on another part of the map has no entity here, and dimming them for being
// out of range would be a guess dressed as a measurement.
static int lua_UnitInRange(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushboolean(L, 0); lua_pushboolean(L, 0); return 2; }
    std::string uidStr(luaL_optstring(L, 1, "player"));
    toLowerInPlace(uidStr);
    const uint64_t guid = resolveUnitGuid(gh, uidStr);
    auto other  = guid ? gh->getEntityManager().getEntity(guid) : nullptr;
    auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (!other || !player) {
        lua_pushboolean(L, 0);
        lua_pushboolean(L, 0);   // could not be checked
        return 2;
    }
    const float dx = player->getX() - other->getX();
    const float dy = player->getY() - other->getY();
    const float dz = player->getZ() - other->getZ();
    lua_pushboolean(L, (dx*dx + dy*dy + dz*dz) <= (40.0f * 40.0f));
    lua_pushboolean(L, 1);
    return 2;
}

// IsRaidLeader() / IsPartyLeader-style check against the group's leader guid.
static int lua_IsRaidLeader(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    const auto& group = gh->getPartyData();
    // 1 or nil, as native answers (measured as raid leader and as member).
    if (group.leaderGuid != 0 && group.leaderGuid == gh->getPlayerGuid()) {
        lua_pushnumber(L, 1);
        return 1;
    }
    return luaReturnNil(L);
}

// UnitIsVisible(unit) → boolean (entity exists in the client's entity manager)
static int lua_UnitIsVisible(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "target");
    auto* unit = resolveUnit(L, uid);
    lua_pushboolean(L, unit != nullptr);
    return 1;
}

/// UnitGroupRolesAssigned(unit) → isTank, isHealer, isDamage.
///
/// Three booleans, not a role name. Both callers in this interface are written
/// the same way:
///
///     local isTank, isHealer, isDamage = UnitGroupRolesAssigned(unit)
///     if ( isTank ) then ... elseif ( isHealer ) then ...
///
/// A single string filled the first of those and left the other two nil - and
/// every string is truthy in Lua, "NONE" included, so the first branch always
/// won. The player frame and every party member frame showed the tank icon
/// regardless of role, including for a player with no role and no party.
///
/// Nothing here reads the returned name, so there is no caller to keep happy:
/// playerframe.lua and partymemberframe.lua are the only two.
static int lua_UnitGroupRolesAssigned(lua_State* L) {
    auto pushRoles = [L](bool tank, bool healer, bool damage) {
        lua_pushboolean(L, tank   ? 1 : 0);
        lua_pushboolean(L, healer ? 1 : 0);
        lua_pushboolean(L, damage ? 1 : 0);
        return 3;
    };
    auto* gh = getGameHandler(L);
    if (!gh) return pushRoles(false, false, false);
    const char* uid = luaL_optstring(L, 1, "player");
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) return pushRoles(false, false, false);
    const auto& pd = gh->getPartyData();
    for (const auto& m : pd.members) {
        if (m.guid != guid) continue;
        // WotLK LFG roles bitmask (from SMSG_GROUP_LIST / SMSG_LFG_ROLE_CHECK_UPDATE).
        // Bit 0x01 = Leader (not a combat role), 0x02 = Tank, 0x04 = Healer, 0x08 = DPS.
        constexpr uint8_t kRoleTank    = 0x02;
        constexpr uint8_t kRoleHealer  = 0x04;
        constexpr uint8_t kRoleDamager = 0x08;
        return pushRoles((m.roles & kRoleTank)   != 0,
                         (m.roles & kRoleHealer) != 0,
                         (m.roles & kRoleDamager) != 0);
    }
    // Not in the party, or in no party at all: no role, and the icon is hidden
    // rather than guessed at.
    return pushRoles(false, false, false);
}

/// Friendly is an answer of its own rather than "not hostile": neutral
/// wildlife is neither, and can be attacked but not helped. A faction with a
/// standing is friendly only from Friendly up, as the reaction says.
static bool isFriendlyUnit(game::GameHandler* gh, const game::Unit& unit) {
    return !unit.isHostile() && gh->unitReactionToPlayer(unit) >= 5;
}

/// Attackable unless its faction is friendly: neutral wildlife can be fought,
/// a faction with a standing only while at war with it.
static bool canAttackUnit(game::GameHandler* gh, const game::Unit& unit) {
    return gh->canPlayerAttackUnit(unit);
}

static game::Unit* unitAskedAbout(lua_State* L);

// UnitCanAttack(unit, otherUnit) → boolean
static int lua_UnitCanAttack(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    const char* uid1 = luaL_checkstring(L, 1);
    const char* uid2 = luaL_checkstring(L, 2);
    std::string u1(uid1), u2(uid2);
    toLowerInPlace(u1);
    toLowerInPlace(u2);
    uint64_t g1 = resolveUnitGuid(gh, u1);
    uint64_t g2 = resolveUnitGuid(gh, u2);
    if (g1 == 0 || g2 == 0 || g1 == g2) { return luaReturnFalse(L); }
    auto* unit = unitAskedAbout(L);
    lua_pushboolean(L, unit && canAttackUnit(gh, *unit));
    return 1;
}

// UnitCanCooperate(unit, otherUnit) → boolean
static int lua_UnitCanCooperate(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    (void)luaL_checkstring(L, 1); // unit1 (unused - cooperation is based on unit2's hostility)
    const char* uid2 = luaL_checkstring(L, 2);
    auto* unit2 = resolveUnit(L, uid2);
    if (!unit2) { return luaReturnFalse(L); }
    lua_pushboolean(L, isFriendlyUnit(gh, *unit2));
    return 1;
}

// UnitCreatureFamily(unit) → familyName or nil
static int lua_UnitCreatureFamily(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    const char* uid = luaL_optstring(L, 1, "target");
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { return luaReturnNil(L); }
    auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity || entity->getType() == game::ObjectType::PLAYER) { return luaReturnNil(L); }
    auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
    if (!unit) { return luaReturnNil(L); }
    uint32_t family = gh->getCreatureFamily(unit->getEntry());
    if (family == 0) { return luaReturnNil(L); }
    static constexpr const char* kFamilies[] = {
        "", "Wolf", "Cat", "Spider", "Bear", "Boar", "Crocolisk", "Carrion Bird",
        "Crab", "Gorilla", "Raptor", "", "Tallstrider", "", "", "Felhunter",
        "Voidwalker", "Succubus", "", "Doomguard", "Scorpid", "Turtle", "",
        "Imp", "Bat", "Hyena", "Bird of Prey", "Wind Serpent", "", "Dragonhawk",
        "Ravager", "Warp Stalker", "Sporebat", "Nether Ray", "Serpent", "Moth",
        "Chimaera", "Devilsaur", "Ghoul", "Silithid", "Worm", "Rhino", "Wasp",
        "Core Hound", "Spirit Beast"
    };
    lua_pushstring(L, (family < sizeof(kFamilies)/sizeof(kFamilies[0]) && kFamilies[family][0])
        ? kFamilies[family] : "Beast");
    return 1;
}

// UnitOnTaxi(unit) → boolean (true if on a flight path)
static int lua_UnitOnTaxi(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    if (uidStr == "player") {
        lua_pushboolean(L, gh->isOnTaxiFlight());
    } else {
        lua_pushboolean(L, 0); // Can't determine for other units
    }
    return 1;
}

// UnitSex(unit) → 1=unknown, 2=male, 3=female
static int lua_UnitSex(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 1); return 1; }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid != 0) {
        auto entity = gh->getEntityManager().getEntity(guid);
        if (entity) {
            // Gender is byte 2 of UNIT_FIELD_BYTES_0 (0=male, 1=female)
            uint32_t bytes0 = entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0));
            uint8_t gender = static_cast<uint8_t>((bytes0 >> 16) & 0xFF);
            lua_pushnumber(L, gender == 0 ? 2 : (gender == 1 ? 3 : 1)); // WoW: 2=male, 3=female
            return 1;
        }
        const uint8_t cachedGender = gh->lookupPlayerGender(guid);
        if (cachedGender == 0 || cachedGender == 1) {
            lua_pushnumber(L, cachedGender == 0 ? 2 : 3);
            return 1;
        }
    }
    lua_pushnumber(L, 1); // unknown
    return 1;
}

// --- Player/Game API ---

/// A word of a unit's update fields, or nullopt where this expansion's
/// table does not map the field or the unit is not in the world. The
/// character sheet's numbers are the server's own: it sends weapon damage,
/// stat buffs and block value already worked out, so reading them is exact
/// where modelling the formulas here is an approximation.
static std::optional<uint32_t> unitFieldWord(lua_State* L, const char* unitId, game::UF field, int offset = 0) {
    const uint16_t base = game::fieldIndex(field);
    if (base == 0xFFFF) return std::nullopt;
    auto* unit = resolveUnit(L, unitId);
    if (!unit) return std::nullopt;
    return unit->getField(static_cast<uint16_t>(base + offset));
}
static std::optional<float> unitFieldFloat(lua_State* L, const char* unitId, game::UF field, int offset = 0) {
    const auto word = unitFieldWord(L, unitId, field, offset);
    if (!word) return std::nullopt;
    return std::bit_cast<float>(*word);
}

/// The player's skill line a weapon in an equipment slot trains, from the
/// server's own table (CMaNGOS Item::GetSkill, indexed by weapon subclass).
/// An empty slot is Unarmed, the ranged one too; a slot holding something
/// that is no weapon trains nothing. Native 2.4.3, a new warrior with a
/// shield and no ranged weapon: UnitAttackBothHands off hand 0, 0 and
/// UnitRangedAttack 1, 0 (Unarmed at 1).
static uint32_t weaponSkillLineFor(game::GameHandler* gh, game::EquipSlot slot) {
    static constexpr uint32_t kWeaponSkills[] = {
        44, 172, 45, 46, 54, 160, 229, 43, 55, 0,
        136, 0, 0, 162, 0, 173, 176, 253, 226, 228, 356};
    constexpr uint32_t kUnarmed = 162;
    const auto& item = gh->getInventory().getEquipSlot(slot);
    if (item.empty()) return kUnarmed;
    if (item.item.itemClass != game::ITEM_CLASS_WEAPON) return 0;
    return item.item.subClass < std::size(kWeaponSkills) ? kWeaponSkills[item.item.subClass] : 0;
}

/// (base, modifier) for a skill line as the sheet's skill readouts answer it.
/// The base is the trained value with the permanent bonus talents give
/// (SKILL_INFO's permanent half); the modifier is the temporary bonus and the
/// given combat rating. Native 2.4.3, a warrior at Defense 1 with Anticipation
/// (+20): UnitDefense 21, 0.
static std::pair<int, int> skillWithModifier(game::GameHandler* gh, uint32_t skillLine, int ratingIndex) {
    const auto& skills = gh->getPlayerSkills();
    const auto it = skills.find(skillLine);
    int base = 0, modifier = 0;
    if (it != skills.end()) {
        base = it->second.value + it->second.bonusPerm;
        modifier = it->second.bonusTemp;
    }
    if (ratingIndex >= 0) modifier += static_cast<int>(gh->getCombatRatingBonus(ratingIndex));
    return {base, modifier};
}

static int lua_UnitStat(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 0); return 4; }
    int statIdx = static_cast<int>(luaL_checknumber(L, 2)) - 1; // WoW API is 1-indexed
    // Whose stat. This ignored the unit and answered from the player, so the
    // paperdoll's pet tab listed the hunter's own Strength as the pet's.
    std::string who(luaL_optstring(L, 1, "player"));
    toLowerInPlace(who);
    int32_t val = 0;
    if (who == "pet") {
        if (statIdx >= 0 && statIdx < 5) {
            // Read directly off the pet entity's fields (create blocks arrive before
            // SMSG_PET_SPELLS sets petGuid_, leaving the cached copy at 0).
            if (auto w = unitFieldWord(L, "pet", game::UF::UNIT_FIELD_STAT0, statIdx)) {
                val = static_cast<int32_t>(*w);
            } else {
                val = gh->getPetStats()[static_cast<size_t>(statIdx)];
            }
        }
    } else if (who == "player") {
        val = gh->getPlayerStat(statIdx);
    }
    if (val < 0) val = 0;
    // UNIT_FIELD_STAT already counts the buffs; the server sends them apart
    // in POSSTAT/NEGSTAT, and the base is what is left - the same split
    // UnitResistance makes.
    int32_t positive = 0, negative = 0;
    if (statIdx >= 0 && statIdx < 5) {
        positive = static_cast<int32_t>(unitFieldWord(L, who.c_str(), game::UF::UNIT_FIELD_POSSTAT0, statIdx).value_or(0));
        negative = static_cast<int32_t>(unitFieldWord(L, who.c_str(), game::UF::UNIT_FIELD_NEGSTAT0, statIdx).value_or(0));
    }
    lua_pushnumber(L, val - positive - negative); // base
    lua_pushnumber(L, val);                       // effective
    lua_pushnumber(L, positive);
    lua_pushnumber(L, negative);
    return 4;
}

// GetDodgeChance() → percent
static int lua_GetDodgeChance(lua_State* L) {
    auto* gh = getGameHandler(L);
    float v = gh ? gh->getDodgePct() : 0.0f;
    lua_pushnumber(L, v >= 0 ? v : 0.0);
    return 1;
}

// GetParryChance() → percent
static int lua_GetParryChance(lua_State* L) {
    auto* gh = getGameHandler(L);
    float v = gh ? gh->getParryPct() : 0.0f;
    lua_pushnumber(L, v >= 0 ? v : 0.0);
    return 1;
}

// GetBlockChance() → percent
static int lua_GetBlockChance(lua_State* L) {
    auto* gh = getGameHandler(L);
    float v = gh ? gh->getBlockPct() : 0.0f;
    lua_pushnumber(L, v >= 0 ? v : 0.0);
    return 1;
}

// GetCritChance() → percent (melee crit)
static int lua_GetCritChance(lua_State* L) {
    auto* gh = getGameHandler(L);
    float v = gh ? gh->getCritPct() : 0.0f;
    lua_pushnumber(L, v >= 0 ? v : 0.0);
    return 1;
}

// GetRangedCritChance() → percent
static int lua_GetRangedCritChance(lua_State* L) {
    auto* gh = getGameHandler(L);
    float v = gh ? gh->getRangedCritPct() : 0.0f;
    lua_pushnumber(L, v >= 0 ? v : 0.0);
    return 1;
}

// GetSpellCritChance(school) → percent. FrameXML counts schools from 1 for
// Physical (2 Holy ... 7 Arcane); PLAYER_SPELL_CRIT_PERCENTAGE1 counts from 0
// for Physical. Reading the field at the FrameXML number shifted every school
// by one and left Arcane, the seventh, past the end: 0.00% where 2.4.3 reads
// the same 4.73% as the other schools for a level 40 dwarf hunter.
static int lua_GetSpellCritChance(lua_State* L) {
    auto* gh = getGameHandler(L);
    int school = static_cast<int>(luaL_checknumber(L, 1));
    float v = gh ? gh->getSpellCritPct(school - 1) : 0.0f;
    lua_pushnumber(L, v >= 0 ? v : 0.0);
    return 1;
}

// GetCombatRating(ratingIndex) → value.
// The FrameXML CR_* constants are 1-based (CR_WEAPON_SKILL=1 … CR_ARMOR_PENETRATION=25),
// but the player-field array and the combat game tables are 0-based (AzerothCore's
// CombatRating enum, weapon skill at 0). Convert at the boundary or every rating reads
// its neighbour's slot.
static int lua_GetCombatRating(lua_State* L) {
    auto* gh = getGameHandler(L);
    int cr = static_cast<int>(luaL_checknumber(L, 1)) - 1;
    int32_t v = gh ? gh->getCombatRating(cr) : 0;
    lua_pushnumber(L, v >= 0 ? v : 0);
    return 1;
}

// GetSpellBonusDamage(school) → value  (1-6 magic schools)
static int lua_GetSpellBonusDamage(lua_State* L) {
    // School 1 (physical) to 7 (arcane): that school's
    // PLAYER_FIELD_MOD_DAMAGE_DONE_POS. Native 2.4.3 paladin: 0 for
    // physical, 31 for the six magic schools.
    auto* gh = getGameHandler(L);
    const int school = static_cast<int>(luaL_optnumber(L, 1, 2));
    if (!gh || school < 1 || school > 7) { return luaReturnZero(L); }
    const int32_t sp = gh->playerSpellDmgBonusArr()[school - 1];
    lua_pushnumber(L, sp >= 0 ? sp : 0);
    return 1;
}

// GetSpellBonusHealing() → value
static int lua_GetSpellBonusHealing(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    int32_t v = gh->getHealingPower();
    lua_pushnumber(L, v >= 0 ? v : 0);
    return 1;
}

/// GetAttackPowerForStat(statIndex, effectiveStat) -> the melee attack power
/// that one stat gives. The class formulas are CMaNGOS
/// Player::UpdateAttackPowerAndDamage: warriors, paladins, shamans and druids
/// get two per Strength, rogues and hunters one per Strength and one per
/// Agility, everyone else one per Strength, less a flat twenty (ten for the
/// one-stat classes). 2.4.3 charges that flat part to the stats it comes
/// from, ten per point of coefficient: a level 40 rogue with Strength 57 and
/// Agility 90 reads 47 and 80.
static int lua_GetAttackPowerForStat(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int stat = static_cast<int>(luaL_checknumber(L, 1));
    const double value = luaL_checknumber(L, 2);
    int coefficient = 0;
    if (gh) {
        enum : uint8_t { Warrior = 1, Paladin, Hunter, Rogue, Priest, Shaman = 7, Mage, Warlock, Druid = 11 };
        const uint8_t cls = gh->getPlayerClass();
        constexpr int kStrength = 1, kAgility = 2;
        if (stat == kStrength) {
            coefficient = (cls == Warrior || cls == Paladin || cls == Shaman || cls == Druid) ? 2 : 1;
        } else if (stat == kAgility) {
            coefficient = (cls == Rogue || cls == Hunter) ? 1 : 0;
        }
    }
    lua_pushnumber(L, std::max(0.0, (value - 10.0) * coefficient));
    return 1;
}

static int pushAttackPowerParts(lua_State* L, int32_t baseRaw, int32_t posMod, int32_t negMod, float mult) {
    if (baseRaw < 0) baseRaw = 0;
    const float scale = 1.0f + mult;
    const int32_t baseOut = static_cast<int32_t>(std::lround(static_cast<float>(baseRaw) * scale));
    const int32_t posOut  = static_cast<int32_t>(std::lround(static_cast<float>(posMod) * scale));
    const int32_t negOut  = static_cast<int32_t>(std::lround(static_cast<float>(negMod) * scale));
    lua_pushnumber(L, baseOut);
    lua_pushnumber(L, posOut);
    lua_pushnumber(L, negOut);
    return 3;
}


static int lua_IsInGroup(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isInGroup());
    return 1;
}

static int lua_IsInRaid(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isInGroup() &&
                       game::groupIsRaid(gh->getPartyData().groupType));
    return 1;
}

// PlaySound(soundId) - play a WoW UI sound by ID or name

static int lua_UnitRace(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushstring(L, "Unknown"); lua_pushstring(L, "Unknown"); lua_pushnumber(L, 0); return 3; }
    std::string uid(luaL_optstring(L, 1, "player"));
    toLowerInPlace(uid);

    const uint8_t raceId = unitRaceOf(gh, uid);
    const bool known = (raceId > 0 && raceId < 12);
    const char* name = known ? kLuaRaces[raceId] : "Unknown";
    const char* file = known ? kLuaRaceFileNames[raceId] : "Unknown";
    lua_pushstring(L, name);      // 1: localized race
    lua_pushstring(L, file);      // 2: race file name, spliced into asset paths
    lua_pushnumber(L, raceId);    // 3: raceId (WoW returns 3 values)
    return 3;
}

static int lua_UnitPowerType(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* unit = resolveUnit(L, uid);

    if (unit) {
        uint8_t pt = unit->getPowerType();
        lua_pushnumber(L, pt);
        lua_pushstring(L, (pt < 7) ? kLuaPowerNames[pt] : "MANA");
        return 2;
    }
    // Fallback: party member stats for out-of-range members
    auto* gh = getGameHandler(L);
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
    const auto* pm = findPartyMember(gh, guid);
    if (pm) {
        uint8_t pt = pm->powerType;
        lua_pushnumber(L, pt);
        lua_pushstring(L, (pt < 7) ? kLuaPowerNames[pt] : "MANA");
        return 2;
    }
    if (const auto* pmPet = findPartyMemberByPet(gh, guid)) {
        uint8_t pt = pmPet->petPowerType;
        lua_pushnumber(L, pt);
        lua_pushstring(L, (pt < 7) ? kLuaPowerNames[pt] : "MANA");
        return 2;
    }
    lua_pushnumber(L, 0);
    lua_pushstring(L, "MANA");
    return 2;
}

static int lua_GetNumGroupMembers(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->getPartyData().memberCount : 0);
    return 1;
}

static int lua_UnitGUID(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { return luaReturnNil(L); }
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%016llX", (unsigned long long)guid);
    lua_pushstring(L, buf);
    return 1;
}

/// UnitPVPName(unit) → the name with the player's title around it, or just
/// the name when there is no title.
///
/// The comment here used to say titles were not tracked. They are - the known
/// bits and the chosen one both come off the player - so the character sheet
/// showed a bare name for someone wearing a title.
///
/// Only for the player: a title is a bit index on the unit's own fields and
/// this client reads that for itself alone, so anyone else answers their name,
/// which is what WoW answers for a character wearing none.
static int lua_UnitPVPName(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    if (gh && uid) {
        std::string id(uid);
        toLowerInPlace(id);
        if (id == "player" && gh->getChosenTitleBit() > 0) {
            const std::string titled =
                gh->getFormattedTitle(static_cast<uint32_t>(gh->getChosenTitleBit()));
            if (!titled.empty()) { lua_pushstring(L, titled.c_str()); return 1; }
        }
    }
    return lua_UnitName(L);
}

static int lua_UnitIsPlayer(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    auto entity = guid ? gh->getEntityManager().getEntity(guid) : nullptr;
    if (entity) {
        lua_pushboolean(L, entity->getType() == game::ObjectType::PLAYER);
    } else {
        lua_pushboolean(L, guid != 0 && findPartyMember(gh, guid) != nullptr);
    }
    return 1;
}

// Vehicles are not modelled at all, and the honest answer to every question
// about one is no. It matters that these are real rather than left to the
// fallback: PlayerFrame_UpdateStatus asks first thing, and a wrong yes swaps
// the whole frame to vehicle art and hides the rest of it.
static int lua_UnitHasVehicleUI(lua_State* L) {
    (void)L;
    return luaReturnFalse(L);
}
/// Whether that unit is riding a vehicle. Only the player's own state is
/// known - no per-unit vehicle field is parsed - so everyone else answers
/// false, which is what this answered for the player too.
///
/// UnitHasVehicleUI beside it stays false deliberately. Turning it on hands
/// the action bar to VehicleMenuBar, whose own readers - GetVehicleUIIndicator,
/// UnitVehicleSeatInfo, CanEjectPassengerFromSeat - are not bound, so the bar
/// would raise where it now simply does not appear.
static int lua_UnitInVehicle(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* unit = lua_tostring(L, 1);
    const bool isPlayer = unit && (std::strcmp(unit, "player") == 0);
    lua_pushboolean(L, (isPlayer && gh && gh->isInVehicle()) ? 1 : 0);
    return 1;
}
static int lua_UnitControllingVehicle(lua_State* L) { return luaReturnFalse(L); }
/// The guid held in a two-word unit field, or zero.
///
/// Absent on an expansion whose table does not name the field, which is every
/// one but WotLK for these two - an index that is not known is not guessed at.
static uint64_t guidField(game::GameHandler* gh, uint64_t unitGuid, game::UF field) {
    if (!gh) return 0;
    const uint16_t idx = game::fieldIndex(field);
    if (idx == 0xFFFF) return 0;
    auto entity = gh->getEntityManager().getEntity(unitGuid);
    if (!entity) return 0;
    const uint64_t lo = entity->getField(idx);
    const uint64_t hi = entity->getField(static_cast<uint16_t>(idx + 1));
    return (hi << 32) | lo;
}

/// Whether this unit is driving something else.
///
/// UNIT_FIELD_CHARM names what it controls, and it was not read because the
/// field was not in the table. Both these answered a flat false and said so.
static int lua_UnitIsPossessed(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    const uint64_t guid = gh ? resolveUnitGuid(gh, uid) : 0;
    lua_pushboolean(L, guidField(gh, guid, game::UF::UNIT_FIELD_CHARM) != 0);
    return 1;
}

/// Whether something else is driving this unit - the other end of the same
/// relationship, in UNIT_FIELD_CHARMEDBY.
///
/// ToggleGameMenu reads it on every Escape that clears a target:
/// `ClearTarget() and (not UnitIsCharmed("player"))`.
static int lua_UnitIsCharmed(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    const uint64_t guid = gh ? resolveUnitGuid(gh, uid) : 0;
    lua_pushboolean(L, guidField(gh, guid, game::UF::UNIT_FIELD_CHARMEDBY) != 0);
    return 1;
}
/// Whether the unit stands in a sanctuary, where PvP is off.
///
/// TargetFrame_CheckFaction asks it about the target and the player before it
/// colours a PvP-flagged ally green. Missing, that call raised and took the
/// rest of TargetFrame_Update with it, so TargetFrame_CheckClassification
/// never ran for a targeted friendly player: the frame kept whatever border the
/// previous target had - the elite dragon after an elite.
///
/// Before WotLK the flag is the controlling player's PLAYER_FLAGS_SANCTUARY
/// (0x10000), which is how CMaNGOS TBC Unit::IsPvPSanctuary reads it; WotLK
/// moved it to UNIT_FIELD_BYTES_2 byte 1, UNIT_BYTE2_FLAG_SANCTUARY (0x08).
static int lua_UnitIsPVPSanctuary(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    const uint64_t guid = gh ? resolveUnitGuid(gh, uid) : 0;
    if (guid == 0) return luaReturnFalse(L);
    auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity) return luaReturnFalse(L);
    if (!game::isPreWotlk()) {
        const uint32_t bytes2 = entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2));
        lua_pushboolean(L, ((bytes2 >> 8) & 0x08u) != 0);
        return 1;
    }
    // Unit::GetControllingPlayer: a player charmed by a player is that
    // player's; a creature is its charming or summoning player's, if any.
    auto playerAt = [&](uint64_t g) -> std::shared_ptr<game::Entity> {
        if (g == 0) return nullptr;
        auto e = gh->getEntityManager().getEntity(g);
        return e && e->getType() == game::ObjectType::PLAYER ? e : nullptr;
    };
    std::shared_ptr<game::Entity> controller =
        playerAt(guidField(gh, guid, game::UF::UNIT_FIELD_CHARMEDBY));
    if (!controller && entity->getType() == game::ObjectType::PLAYER) controller = entity;
    if (!controller) controller = playerAt(guidField(gh, guid, game::UF::UNIT_FIELD_SUMMONEDBY_LO));
    if (!controller) return luaReturnFalse(L);
    const uint32_t playerFlags = controller->getField(game::fieldIndex(game::UF::PLAYER_FLAGS));
    lua_pushboolean(L, (playerFlags & 0x00010000u) != 0);
    return 1;
}
static int lua_UnitIsTalking(lua_State* L) { return luaReturnFalse(L); }
static int lua_UnitInBattleground(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return luaReturnNil(L);
    const char* uid = luaL_optstring(L, 1, "player");
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    const uint64_t guid = (uidStr == "player") ? gh->getPlayerGuid() : resolveUnitGuid(gh, uidStr);
    if (guid == 0) return luaReturnNil(L);
    const auto& party = gh->getPartyData();
    const bool inBg = party.isBattleGroup || gh->isBattlegroundMap(gh->getCurrentMapId());
    if (!inBg) return luaReturnNil(L);
    if (const int idx = game::raidRosterIndex(party, gh->getPlayerGuid(), guid); idx > 0) {
        lua_pushinteger(L, idx);
        return 1;
    }
    if (guid == gh->getPlayerGuid()) {
        lua_pushinteger(L, 1);
        return 1;
    }
    return luaReturnNil(L);
}

/// True for a unit in the player's own group, and for its pet. The party
/// frames use this to decide whether a unit is one of ours at all.
static int lua_UnitPlayerOrPetInParty(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    // "partypet2" asks about party member 2's pet, and the answer is whatever
    // holds for the member.
    const size_t petPos = uidStr.find("pet");
    if (petPos != std::string::npos) uidStr.erase(petPos, 3);
    if (uidStr.empty() || uidStr == "player") {
        lua_pushboolean(L, gh->isInGroup());
        return 1;
    }
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { return luaReturnFalse(L); }
    const auto& pd = gh->getPartyData();
    bool found = false;
    for (const auto& m : pd.members) {
        if (m.guid == guid) { found = true; break; }
    }
    lua_pushboolean(L, found);
    return 1;
}

static int lua_UnitPlayerOrPetInRaid(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh || !game::groupIsRaid(gh->getPartyData().groupType)) { return luaReturnFalse(L); }
    return lua_UnitPlayerOrPetInParty(L);
}

/// Talent points, and the two the interface actually reads: unspent points and
/// the total spent. The micro button flashes on the first.
// UnitCharacterPoints(unit) → talent points, primary professions still learnable
//
// Two values. The trainer's confirmation reads the second bare -
// `if ( cp2 < MAX_LEARNABLE_PROFESSIONS )` - to decide whether it is offering a
// first profession or a second, so returning one value made confirming a
// profession an error rather than a question.
//
// Two is the limit, and a primary profession is category 11 in SkillLine.dbc,
// which is the same test isProfessionSpell uses rather than a second opinion
// about what counts.
static int lua_UnitCharacterPoints(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    if (!gh || uidStr != "player") { lua_pushinteger(L, 0); lua_pushinteger(L, 0); return 2; }

    lua_pushinteger(L, static_cast<lua_Integer>(gh->getUnspentTalentPoints()));
    lua_pushinteger(L, freePrimaryProfessionSlots(*gh));
    return 2;
}

static int lua_PetHasActionBar(lua_State* L) {
    auto* gh = getGameHandler(L);
    // nil while FrameXML is still loading (PetActionBarFrame.xml loads before
    // BonusActionBarFrame.xml creates ShapeshiftBarFrame; PET_BAR_UPDATE after
    // PLAYER_ENTERING_WORLD brings the bar up with the stance offset), and nil
    // under Mind Control in build 8606 (possessed unit uses bonus bar five).
    lua_pushboolean(L, gh && !gh->isInterfaceLoading() && gh->hasPet() && gh->getPossessedGuid() == 0);
    return 1;
}
static int lua_PetCanBeDismissed(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->hasPet());
    return 1;
}
// Abandoning is for a hunter's pet, and the server says which pets those are:
// UNIT_FIELD_BYTES_2 byte 2 carries UNIT_CAN_BE_ABANDONED (0x02) on them and on
// no other. The pet menu offers Rename, Abandon and the pet paperdoll on it.
static int lua_PetCanBeAbandoned(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint64_t pet = gh ? gh->getPetGuid() : 0;
    auto entity = pet ? gh->getEntityManager().getEntity(pet) : nullptr;
    constexpr uint32_t kCanBeAbandoned = 0x02;
    const uint32_t bytes2 = entity ? entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2)) : 0;
    lua_pushboolean(L, ((bytes2 >> 16) & kCanBeAbandoned) != 0);
    return 1;
}

/// UnitIsFeignDeath(unit) -> 1 while the unit feigns death
/// (UNIT_FLAG2_FEIGN_DEATH), else nil. A 2.4.3 global; LibDogTag-Unit-3.0
/// registers its IsFeignedDeath tag with it while loading.
static int lua_UnitIsFeignDeath(lua_State* L) {
    constexpr uint32_t UNIT_FLAG2_FEIGN_DEATH = 0x1;
    const auto* unit = resolveUnit(L, luaL_optstring(L, 1, "player"));
    const uint16_t flags2 = game::fieldIndex(game::UF::UNIT_FIELD_FLAGS_2);
    if (unit && flags2 != 0xFFFF && (unit->getField(flags2) & UNIT_FLAG2_FEIGN_DEATH) != 0)
        lua_pushnumber(L, 1);
    else
        lua_pushnil(L);
    return 1;
}

static int lua_InCombatLockdown(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isInCombat());
    return 1;
}

static int lua_IsMounted(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isMounted());
    return 1;
}

static int lua_IsFlying(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isPlayerFlying());
    return 1;
}

static int lua_IsSwimming(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isSwimming());
    return 1;
}

static int lua_IsResting(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->isPlayerResting());
    return 1;
}

static int lua_IsFalling(lua_State* L) {
    auto* gh = getGameHandler(L);
    // Check FALLING movement flag
    if (!gh) { return luaReturnFalse(L); }
    const auto& mi = gh->getMovementInfo();
    lua_pushboolean(L, (mi.flags & 0x2000) != 0); // MOVEFLAG_FALLING = 0x2000
    return 1;
}

static int lua_IsStealthed(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    bool stealthed = false;
    if (auto pe = gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
        if (auto pu = std::dynamic_pointer_cast<game::Unit>(pe)) {
            if (pu->hasCreepVisibility()) stealthed = true;
        }
    }
    if (!stealthed) {
        for (const auto& a : gh->getPlayerAuras()) {
            if (a.isEmpty() || a.spellId == 0) continue;
            // Common stealth IDs: 1784 (Stealth), 5215 (Prowl), 66 (Invisibility)
            if (a.spellId == 1784 || a.spellId == 5215 || a.spellId == 66 ||
                a.spellId == 1785 || a.spellId == 1786 || a.spellId == 1787 ||
                a.spellId == 11305 || a.spellId == 11306) {
                stealthed = true;
                break;
            }
        }
    }
    lua_pushboolean(L, stealthed);
    return 1;
}

static int lua_GetUnitSpeed(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    if (!gh || std::string(uid) != "player") {
        lua_pushnumber(L, 0);
        return 1;
    }
    lua_pushnumber(L, gh->getServerRunSpeed());
    return 1;
}

// --- Container/Bag API ---
// WoW bags: container 0 = backpack (16 slots), containers 1-4 = equipped bags


static int lua_UnitXP(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    std::string u(uid);
    toLowerInPlace(u);
    if (u == "player") lua_pushnumber(L, gh->getPlayerXp());
    else lua_pushnumber(L, 0);
    return 1;
}

static int lua_UnitXPMax(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 1); return 1; }
    std::string u(uid);
    toLowerInPlace(u);
    if (u == "player") {
        uint32_t nlxp = gh->getPlayerNextLevelXp();
        lua_pushnumber(L, nlxp > 0 ? nlxp : 1);
    } else {
        lua_pushnumber(L, 1);
    }
    return 1;
}

// GetXPExhaustion() → rested XP pool remaining (nil if none)
static int lua_GetXPExhaustion(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    uint32_t rested = gh->getPlayerRestedXp();
    if (rested > 0) lua_pushnumber(L, rested);
    else lua_pushnil(L);
    return 1;
}

/// GetWatchedFactionInfo() → name, standingID, barMin, barMax, barValue.
///
/// The reputation bar under the experience bar, which draws nothing at all
/// without this. Returns nothing when no faction is being watched, which is
/// what MainMenuBar_UpdateExperienceBars checks for before showing the bar.
///
/// The bounds are the rank's own, not the whole scale: WoW's bar fills from
/// the bottom of the current rank to the top of it, so a character halfway
/// through Honored shows a half-full bar rather than one two-thirds along.
static int lua_GetWatchedFactionInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    // Nothing watched is nil and four zeros in 2.4.3, and a watched faction
    // is five values: the faction id sixth is a later addition.
    const auto none = [L] {
        lua_pushnil(L);
        for (int i = 0; i < 4; ++i) lua_pushnumber(L, 0);
        return 5;
    };
    if (!gh) return none();
    const uint32_t factionId = gh->getWatchedFactionId();
    if (factionId == 0) return none();
    const auto& standings = gh->getFactionStandings();
    auto it = standings.find(factionId);
    if (it == standings.end()) return none();
    const int32_t standing = it->second;

    // Blizzard's own thresholds, and the standing id that goes with each. Hated
    // is 1 and Exalted is 8, which is what the interface indexes FACTION_BAR_
    // COLORS and the standing names by.
    static const struct { int32_t min, max; } kRanks[8] = {
        {-42000, -6000}, {-6000, -3000}, {-3000, 0}, {0, 3000},
        {3000, 9000}, {9000, 21000}, {21000, 42000}, {42000, 43000},
    };
    int rank = 7;
    for (int i = 0; i < 8; ++i) {
        if (standing < kRanks[i].max) { rank = i; break; }
    }

    lua_pushstring(L, gh->getFactionNamePublic(factionId).c_str());
    lua_pushnumber(L, rank + 1);
    lua_pushnumber(L, kRanks[rank].min);
    lua_pushnumber(L, kRanks[rank].max);
    lua_pushnumber(L, standing);
    if (game::isActiveExpansion("tbc")) return 5;
    lua_pushnumber(L, factionId);
    return 6;
}

/// GetNumBagSlots() → the four bags beside the backpack. A constant in every
/// expansion this client speaks, but the interface reads it rather than
/// assuming, and arithmetic on nil is what it gets otherwise.
static int lua_GetNumBagSlots(lua_State* L) {
    lua_pushnumber(L, 4);
    return 1;
}

/// GetMirrorTimerProgress(timer) → milliseconds left on breath, fatigue or
/// feign death. None of the three is tracked yet, and the honest answer is
/// zero rather than a stub that reads as a timer running.
/// GetMirrorTimerProgress(timer) → milliseconds left on that timer.
///
/// It answered a constant zero, and MirrorTimerFrame_OnUpdate divides it by a
/// thousand and calls SetValue with the result on every frame - so the breath
/// bar was reset to empty as fast as it could be drawn. An empty frame with a
/// label was the whole of what it could ever show.
///
/// Named, not numbered: WoW passes the timer's name through the event and
/// FrameXML hands the same string back here.
static int lua_GetMirrorTimerProgress(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::string name(luaL_optstring(L, 1, ""));
    toLowerInPlace(name);
    int type = -1;
    if (name == "exhaustion") type = 0;
    else if (name == "breath") type = 1;
    else if (name == "feigndeath" || name == "death") type = 2;
    if (!gh || type < 0) { lua_pushnumber(L, 0); return 1; }
    lua_pushnumber(L, gh->getMirrorTimer(type).value);
    return 1;
}

/// GetTimeToWellRested() → seconds until fully rested, or nil.
///
/// Confirmed called rather than guessed at: it turned up in the missing-API
/// report from a real session, read by the experience bar's tooltip. Rest
/// accrual is not modelled, and nil is what WoW itself answers when there is
/// no timer to report - which is the branch the tooltip already handles.
static int lua_GetTimeToWellRested(lua_State* L) {
    return luaReturnNil(L);
}


// ── Character sheet ────────────────────────────────────────────────────────
//
// PaperDollFrame reads about forty functions and does arithmetic with nearly
// all of them, so a missing one is not a blank field - it is "attempt to
// perform arithmetic on a nil value" and the rest of the panel never draws.
// The server sends most of what these want; where it does not, the honest
// answer is a zero of the right shape rather than nothing.

/// UnitAttackPower(unit) → base, positive buff, negative buff.
static int lua_UnitAttackPower(lua_State* L) {
    auto* gh = getGameHandler(L);
    // Whose. PaperDollFrame_SetAttackPower is shared and the pet tab calls it
    // with "Pet", so the pet's line showed the hunter's attack power.
    std::string who(luaL_optstring(L, 1, "player"));
    toLowerInPlace(who);
    if (who == "pet") {
        int32_t petAp = 0;
        int32_t posMod = 0;
        int32_t negMod = 0;
        float mult = 0.0f;
        if (auto w = unitFieldWord(L, "pet", game::UF::UNIT_FIELD_ATTACK_POWER)) {
            petAp = static_cast<int32_t>(*w);
        } else if (gh) {
            petAp = gh->getPetAttackPower();
        }
        if (auto m = unitFieldWord(L, "pet", game::UF::UNIT_FIELD_ATTACK_POWER_MODS)) {
            posMod = static_cast<int16_t>(*m & 0xFFFFu);
            negMod = static_cast<int16_t>((*m >> 16) & 0xFFFFu);
        }
        if (auto f = unitFieldFloat(L, "pet", game::UF::UNIT_FIELD_ATTACK_POWER_MULTIPLIER)) {
            mult = *f;
        }
        return pushAttackPowerParts(L, petAp, posMod, negMod, mult);
    }
    if (!gh) return pushAttackPowerParts(L, 0, 0, 0, 0.0f);
    return pushAttackPowerParts(L,
                                gh->getMeleeAttackPowerBase(),
                                gh->getMeleeAttackPowerPos(),
                                gh->getMeleeAttackPowerNeg(),
                                gh->getMeleeAttackPowerMult());
}
static int lua_UnitRangedAttackPower(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return pushAttackPowerParts(L, 0, 0, 0, 0.0f);
    return pushAttackPowerParts(L,
                                gh->getRangedAttackPowerBase(),
                                gh->getRangedAttackPowerPos(),
                                gh->getRangedAttackPowerNeg(),
                                gh->getRangedAttackPowerMult());
}

/// UnitDefense(unit) → base, modifier. Base defense skill is five per level -
/// the cap a character sits at in practice, which is all the server lets us
/// infer since it does not send the trained skill. The modifier is the defense
/// skill granted by defense rating: AzerothCore takes int32(GetRatingBonusValue(
/// CR_DEFENSE_SKILL)) and each point is worth 0.04% avoidance. It was a flat
/// zero, so a geared tank's defense showed only the level cap with no sign of
/// the defence rating that pushes it to the crit-immunity threshold.
static int lua_UnitDefense(lua_State* L) {
    auto* gh = getGameHandler(L);
    constexpr uint32_t kDefenseSkill = 95;
    constexpr int kCrDefenseSkill = 1;  // 0-based CombatRating enum
    // The trained Defense skill, which the skill packet does carry: 2.4.3
    // reads 198 for a level 40 character at 198/200 and 95 at 95/200.
    const auto [base, modifier] = gh ? skillWithModifier(gh, kDefenseSkill, kCrDefenseSkill) : std::pair{0, 0};
    lua_pushnumber(L, base);
    lua_pushnumber(L, modifier);
    return 2;
}

/// UnitAttackSpeed(unit) → main hand, off hand, in seconds. Nothing here
/// tracks weapon speed yet; two seconds is a one-handed weapon and keeps the
/// damage-per-second division that follows from dividing by zero.
/// UnitAttackSpeed(unit) → mainHandSpeed, offHandSpeed.
///
/// The off-hand speed is nil when nothing is in that hand, and that is what
/// the character sheet branches on: PaperDollFrame_SetAttackSpeed does
/// `if ( offhandSpeed )` and then prints a two-handed line. Answering a speed
/// unconditionally claimed an off-hand weapon for everyone, and the line it
/// then built concatenated a value nothing had filled in.
static int lua_UnitAttackSpeed(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    std::string u(uid);
    toLowerInPlace(u);
    // The comment above used to say nothing tracked weapon speed. The equipped
    // item carries delayMs and always has, so both hands answer from the
    // weapon rather than from a flat two seconds - which every damage-per-
    // second figure on the sheet is divided by.
    double mainSpeed = 2.0;      // unarmed, which is what WoW uses bare-handed
    double offSpeed = 0.0;
    bool hasOffHand = false;
    if (gh && u == "player") {
        const auto& inv = gh->getInventory();
        const auto& mh = inv.getEquipSlot(game::EquipSlot::MAIN_HAND);
        if (!mh.empty() && mh.item.delayMs > 0) mainSpeed = mh.item.delayMs / 1000.0;
        // A shield is no off-hand attack: native 2.4.3 answers one value
        // for a warrior with sword and shield.
        const auto& oh = inv.getEquipSlot(game::EquipSlot::OFF_HAND);
        hasOffHand = !oh.empty() && oh.item.itemClass == game::ITEM_CLASS_WEAPON;
        if (hasOffHand) offSpeed = oh.item.delayMs > 0 ? oh.item.delayMs / 1000.0 : 2.0;
    }
    lua_pushnumber(L, mainSpeed);
    if (hasOffHand) lua_pushnumber(L, offSpeed);
    else            lua_pushnil(L);
    return 2;
}

/// The physical damage multiplier the sheet prints beside both damage lines:
/// PLAYER_FIELD_MOD_DAMAGE_DONE_PCT[0], fourteen fields past the positive
/// bonuses (seven schools each). Native 2.4.3, a druid with Naturalist: 1.1
/// for UnitDamage and UnitRangedDamage alike. The player's own field.
static double physicalDamagePercent(lua_State* L, const char* unit) {
    std::string who(unit ? unit : "");
    toLowerInPlace(who);
    if (who != "player") return 1.0;
    constexpr int kPctAfterPos = 14;
    const auto pct = unitFieldFloat(L, "player", game::UF::PLAYER_FIELD_MOD_DAMAGE_DONE_POS, kPctAfterPos);
    return pct && *pct > 0.0f ? *pct : 1.0;
}

/// UnitDamage(unit) → min, max, off-hand min, off-hand max, positive bonus,
/// negative bonus, percent.
///
/// The comment here used to say weapon damage was not tracked, so it reported
/// the attack-power contribution alone against a two-second swing. The
/// equipped weapon carries its damage range and its speed, so the figure is
/// the weapon's own damage plus what attack power adds over one swing -
/// attack power divided by fourteen is damage per second, times the speed.
static int lua_UnitDamage(lua_State* L) {
    auto* gh = getGameHandler(L);
    // The pet's damage comes off its own fields rather than from a weapon it
    // does not carry, so it is answered before any of the equipment below.
    std::string who(luaL_optstring(L, 1, "player"));
    toLowerInPlace(who);
    if (who == "pet") {
        double lo = gh ? gh->getPetMinDamage() : 0.0;
        double hi = gh ? gh->getPetMaxDamage() : 0.0;
        if (auto fLo = unitFieldFloat(L, "pet", game::UF::UNIT_FIELD_MINDAMAGE)) lo = *fLo;
        if (auto fHi = unitFieldFloat(L, "pet", game::UF::UNIT_FIELD_MAXDAMAGE)) hi = *fHi;
        double dmgPct = 1.0;
        if (auto* pet = resolveUnit(L, "pet")) {
            const uint32_t maxHap = pet->getMaxPowerByType(4);
            if (maxHap > 0) {
                const uint32_t hap = pet->getPowerByType(4);
                dmgPct = (hap * 3 >= maxHap * 2) ? 1.25 : (hap * 3 >= maxHap) ? 1.0 : 0.75;
            }
        }
        lua_pushnumber(L, lo);     // minDamage
        lua_pushnumber(L, hi);     // maxDamage
        lua_pushnumber(L, 0.0);    // minOffHand
        lua_pushnumber(L, 0.0);    // maxOffHand
        lua_pushnumber(L, 0.0);    // physical bonus, positive
        lua_pushnumber(L, 0.0);    // ...and negative
        lua_pushnumber(L, dmgPct); // damage percent
        return 7;
    }
    // The server works both hands' damage out (UNIT_FIELD_MINDAMAGE,
    // MAXDAMAGE, MINOFFHANDDAMAGE, MAXOFFHANDDAMAGE, consecutive floats) and
    // 2.4.3 shows those: 76.94 - 79.14 and an off hand of 42.86 for a new
    // level 70 warrior with sword and shield. Vanilla layouts here do not
    // name the fields, so their sheet still adds attack power to the weapon.
    if (const auto lo = unitFieldFloat(L, who.c_str(), game::UF::UNIT_FIELD_MINDAMAGE)) {
        lua_pushnumber(L, *lo);
        lua_pushnumber(L, unitFieldFloat(L, who.c_str(), game::UF::UNIT_FIELD_MINDAMAGE, 1).value_or(0.0f));
        lua_pushnumber(L, unitFieldFloat(L, who.c_str(), game::UF::UNIT_FIELD_MINDAMAGE, 2).value_or(0.0f));
        lua_pushnumber(L, unitFieldFloat(L, who.c_str(), game::UF::UNIT_FIELD_MINDAMAGE, 3).value_or(0.0f));
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, physicalDamagePercent(L, who.c_str()));
        return 7;
    }
    const int32_t ap = gh ? gh->getMeleeAttackPower() : -1;
    double baseMin = 1.0, baseMax = 2.0;   // bare hands
    double speed = 2.0;
    double offMin = 0.0, offMax = 0.0;
    if (gh) {
        const auto& inv = gh->getInventory();
        const auto& mh = inv.getEquipSlot(game::EquipSlot::MAIN_HAND);
        if (!mh.empty() && mh.item.damageMax > 0.0f) {
            baseMin = mh.item.damageMin;
            baseMax = mh.item.damageMax;
            if (mh.item.delayMs > 0) speed = mh.item.delayMs / 1000.0;
        }
        const auto& oh = inv.getEquipSlot(game::EquipSlot::OFF_HAND);
        if (!oh.empty() && oh.item.damageMax > 0.0f) {
            offMin = oh.item.damageMin;
            offMax = oh.item.damageMax;
        }
    }
    const double apSwing = (ap > 0) ? (ap / 14.0) * speed : 0.0;
    lua_pushnumber(L, baseMin + apSwing);
    lua_pushnumber(L, baseMax + apSwing);
    lua_pushnumber(L, offMin > 0.0 ? offMin + apSwing / 2.0 : 0.0);
    lua_pushnumber(L, offMax > 0.0 ? offMax + apSwing / 2.0 : 0.0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 1.0);
    return 7;
}

/// UnitRangedDamage(unit) → speed, min, max, positive, negative, percent.
///
/// The speed and the damage range are the server's (UNIT_FIELD_RANGEDATTACKTIME
/// and MIN/MAXRANGEDDAMAGE): 2.4.3 reads 1.60 and 14.71 - 15.71 for a level 40
/// rogue's Light Throwing Knife, where a flat 2.8-second guess read 2.80 and
/// 24 - 24.
static int lua_UnitRangedDamage(lua_State* L) {
    const char* unit = luaL_optstring(L, 1, "player");
    const double speedMs = unitFieldWord(L, unit, game::UF::UNIT_FIELD_RANGEDATTACKTIME).value_or(0);
    lua_pushnumber(L, speedMs / 1000.0);
    lua_pushnumber(L, unitFieldFloat(L, unit, game::UF::UNIT_FIELD_MINRANGEDDAMAGE).value_or(0.0f));
    lua_pushnumber(L, unitFieldFloat(L, unit, game::UF::UNIT_FIELD_MAXRANGEDDAMAGE).value_or(0.0f));
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, physicalDamagePercent(L, unit));
    return 6;
}

/// UnitRangedAttack(unit) → skill, modifier: the skill of the weapon in the
/// ranged slot (2.4.3: Thrown 2 for a rogue at 2/200 Thrown).
static int lua_UnitRangedAttack(lua_State* L) {
    auto* gh = getGameHandler(L);
    constexpr int kCrWeaponSkillRanged = 22;  // 0-based CombatRating enum (CMaNGOS Unit.h)
    const auto [base, modifier] = gh
        ? skillWithModifier(gh, weaponSkillLineFor(gh, game::EquipSlot::RANGED), kCrWeaponSkillRanged)
        : std::pair{0, 0};
    lua_pushnumber(L, base);
    lua_pushnumber(L, modifier);
    return 2;
}

/// UnitAttackBothHands(unit) → main skill, main modifier, off skill, off
/// modifier: the skill each hand's weapon trains, Unarmed for an empty hand
/// (2.4.3: 8, 0, 1, 0 for Daggers 8 and Unarmed 1 with no off-hand weapon).
static int lua_UnitAttackBothHands(lua_State* L) {
    auto* gh = getGameHandler(L);
    constexpr int kCrWeaponSkillMainhand = 20;  // 0-based CombatRating enum (CMaNGOS Unit.h)
    constexpr int kCrWeaponSkillOffhand = 21;
    const auto [mainBase, mainMod] = gh
        ? skillWithModifier(gh, weaponSkillLineFor(gh, game::EquipSlot::MAIN_HAND), kCrWeaponSkillMainhand)
        : std::pair{0, 0};
    const auto [offBase, offMod] = gh
        ? skillWithModifier(gh, weaponSkillLineFor(gh, game::EquipSlot::OFF_HAND), kCrWeaponSkillOffhand)
        : std::pair{0, 0};
    lua_pushnumber(L, mainBase);
    lua_pushnumber(L, mainMod);
    lua_pushnumber(L, offBase);
    lua_pushnumber(L, offMod);
    return 4;
}

/// GetShieldBlock() → what a block stops, PLAYER_SHIELD_BLOCK. 2.4.3 reads 1
/// for a rogue without a shield: the server's value has a Strength term.
static int lua_GetShieldBlock(lua_State* L) {
    lua_pushnumber(L, unitFieldWord(L, "player", game::UF::PLAYER_SHIELD_BLOCK).value_or(0));
    return 1;
}

/// GetManaRegen() → while not casting, while casting. Both per second; the
/// paperdoll multiplies by five to show mana-per-5-seconds. The server sends
/// both figures already computed (UNIT_FIELD_POWER_REGEN_FLAT_MODIFIER and its
/// interrupted twin), so this reads them rather than modelling the spirit and
/// intellect formula - it was a flat zero, so every caster's mana regen read 0.
static int lua_GetManaRegen(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->getManaRegen() : 0.0);
    lua_pushnumber(L, gh ? gh->getManaRegenCasting() : 0.0);
    return 2;
}

// GetCritChanceFromAgility([unit]) → the melee crit percent the player's Agility
// gives, from the combat game tables. Was a flat zero, so the crit stat's
// flyout read "0.00% from Agility" for every character.
static int lua_GetCritChanceFromAgility(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->getMeleeCritFromAgility() : 0.0);
    return 1;
}

// GetSpellCritChanceFromIntellect([unit]) → the spell crit percent Intellect
// gives, from the spell-crit game tables. Was a flat zero.
static int lua_GetSpellCritChanceFromIntellect(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->getSpellCritFromIntellect() : 0.0);
    return 1;
}

// GetCombatRatingBonus(ratingIndex) → the percent that combat rating grants.
// The paperdoll reads it for dodge, parry, haste, defense, weapon skill and the
// other rating-based stats; it was a flat zero for all of them.
static int lua_GetCombatRatingBonus(lua_State* L) {
    auto* gh = getGameHandler(L);
    // Same 1-based CR_* → 0-based table convention as GetCombatRating above.
    const int cr = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
    lua_pushnumber(L, gh ? gh->getCombatRatingBonus(cr) : 0.0);
    return 1;
}

// GetArmorPenetration() → the percent of the target's armour the player ignores.
// The server stores armour penetration as a rating in the combat-rating field
// (Player::UpdateArmorPenetration writes PLAYER_FIELD_COMBAT_RATING_1 +
// CR_ARMOR_PENETRATION), and the paperdoll shows the rating's converted percent
// beside it - so this is the CR_ARMOR_PENETRATION rating bonus, index 24 in the
// 0-based internal scheme. Takes no unit; the flyout only asks about the player.
static int lua_GetArmorPenetration(lua_State* L) {
    auto* gh = getGameHandler(L);
    constexpr int kCrArmorPenetration = 24;  // 0-based CombatRating enum
    lua_pushnumber(L, gh ? gh->getCombatRatingBonus(kCrArmorPenetration) : 0.0);
    return 1;
}

// Health / mana regenerated per second from Spirit - the pair the Spirit stat
// flyout shows. Were flat zeros. Only the player's Spirit and class are tracked,
// so any other unit answers zero rather than the player's value under its name.
static int lua_GetUnitHealthRegenRateFromSpirit(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::string unit(luaL_optstring(L, 1, "player"));
    toLowerInPlace(unit);
    lua_pushnumber(L, (gh && unit == "player") ? gh->getHealthRegenFromSpirit() : 0.0);
    return 1;
}
static int lua_GetUnitManaRegenRateFromSpirit(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::string unit(luaL_optstring(L, 1, "player"));
    toLowerInPlace(unit);
    lua_pushnumber(L, (gh && unit == "player") ? gh->getManaRegenFromSpirit() : 0.0);
    return 1;
}

/// GetUnitMaxHealthModifier(unit) → the multiplier on maximum health. One,
/// because nothing here modifies it - and one rather than zero because the
/// sheet multiplies by it.
static int lua_GetUnitMaxHealthModifier(lua_State* L) {
    lua_pushnumber(L, 1.0);
    return 1;
}

/// GetInventoryItemCooldown(unit, slot) → start, duration, enabled. All zero
/// is "nothing on cooldown", which is what the sheet checks for before doing
/// arithmetic with the first two.
/// GetInventoryItemCooldown(unit, slot) → start, duration, enable.
///
/// The same as the container one and for the same reason: an equipped trinket
/// on cooldown drew nothing on the paperdoll, which is handed over.
static int lua_GetInventoryItemCooldown(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int slot = static_cast<int>(luaL_optnumber(L, 2, 0));
    double start = 0.0, duration = 0.0;
    if (gh && slot >= 1 && slot <= 19) {
        const auto& sl = gh->getInventory().getEquipSlot(
            static_cast<game::EquipSlot>(slot - 1));
        if (!sl.empty()) itemUseCooldown(gh, sl.item.itemId, start, duration);
    }
    lua_pushnumber(L, start);
    lua_pushnumber(L, duration);
    lua_pushnumber(L, 1);
    return 3;
}

// SetPortraitTexture(texture, unit) - put a unit's face in a texture.
//
// The player's and the target's, each rendered to an offscreen image of its
// own. Any other unit leaves the texture as it was and clears every claim on
// it, so a portrait frame reused for a party member does not keep showing
// whichever of the two it last held.
//
// The texture is remembered rather than filled here: the handle is rebuilt
// whenever the portrait's render target is, so it has to be assigned every
// frame, which the render loop does for everything on this list.
static int lua_SetPortraitTexture(lua_State* L) {
    auto* tree = getWidgetTree(L);
    if (!tree || !lua_istable(L, 1)) return 0;
    // The widget id the frame table carries. widgetIdOf lives in lua_engine.cpp
    // and is not declared anywhere this file can see it.
    const uint32_t id = tableWidgetId(L, 1);
    if (id == 0) return 0;

    std::string unit(luaL_optstring(L, 2, ""));
    toLowerInPlace(unit);
    // Only the units this client can build a face for. Anything else releases
    // the texture rather than claiming it, so a portrait frame reused for a
    // unit with no picture does not keep the last one it had.
    const bool answerable =
        (unit == "player" || unit == "target" || unit == "pet" ||
         unit == "focus" || unit == "npc" || unit == "questnpc" ||
         (unit.rfind("party", 0) == 0 && unit.size() == 6 &&
          unit[5] >= '1' && unit[5] <= '4'));
    tree->setPortraitUnit(id, answerable ? unit : std::string());

    // Populate the TBC 2.4.3 fallback 2D portrait (TemporaryPortrait-*)
    // immediately so out-of-range / never-seen units and non-3D unit tokens
    // show the stock fallback instead of an empty ring or class icon.
    if (ui::Widget* w = tree->get(id)) {
        auto* gh = getGameHandler(L);
        const uint64_t guid = gh ? resolveUnitGuid(gh, unit) : 0;
        if (guid != 0 && unit != "player") {
            const bool isPetSlot = (unit == "pet");
            const bool isPlayerGuid = ((guid >> 48) == 0);
            uint8_t raceId = 0;
            uint8_t gender = 0xFF;
            if (isPlayerGuid) {
                if (auto entity = gh->getEntityManager().getEntity(guid)) {
                    const uint16_t b0Idx = game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0);
                    if (b0Idx != 0xFFFF) {
                        const uint32_t b0 = entity->getField(b0Idx);
                        raceId = static_cast<uint8_t>(b0 & 0xFF);
                        gender = static_cast<uint8_t>((b0 >> 16) & 0xFF);
                    }
                }
                if (raceId == 0) raceId = gh->lookupPlayerRace(guid);
                if (gender == 0xFF) gender = gh->lookupPlayerGender(guid);
                if (raceId == 0) gh->queryPlayerName(guid);
            }
            w->texturePath = ui::temporaryPortraitPath(
                raceId, gender, isPetSlot, !isPlayerGuid && !isPetSlot);
            w->texCoord[0] = 0.0f;
            w->texCoord[1] = 1.0f;
            w->texCoord[2] = 0.0f;
            w->texCoord[3] = 1.0f;
            w->texCoordRotated = false;
        }
    }
    return 0;
}

// --- What the barber shop calls the two things it can change ---
//
// These name a category rather than describing it, and the barber builds a
// global's name out of the answer:
//
//     BarberShopFrameSelector1Category:SetText(_G["HAIR_"..GetHairCustomization().."_STYLE"])
//
// Concatenating nil raises, and this runs from BarberShop_OnLoad - which the
// client reaches the moment a player sits down, because BARBER_SHOP_OPEN is
// fired and the interface answers it by loading the barber addon. So sitting
// in the chair took the addon down as it loaded.
//
// The hair category is NORMAL for everyone but tauren, who have horns where
// other races have hair - the barber offers them "Horn Style" and "Horn Color",
// and HAIR_HORNS_STYLE and HAIR_HORNS_COLOR are both there in globalstrings
// beside the NORMAL pair. It is the only race that differs, which is why the
// facial-hair function below has a switch and this has an if.
static int lua_GetHairCustomization(lua_State* L) {
    auto* gh = getGameHandler(L);
    const bool tauren = gh &&
        static_cast<game::Race>(gh->getPlayerRace()) == game::Race::TAUREN;
    lua_pushstring(L, tauren ? "HORNS" : "NORMAL");
    return 1;
}

/// The facial category, which genuinely differs by race - a troll's is tusks
/// and a night elf's is markings, and calling either "hair" reads as a mistake
/// rather than as a shortcut. These are the game's own categories; anything
/// unlisted falls back to NORMAL, which is what a beard is.
static int lua_GetFacialHairCustomization(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* category = "NORMAL";
    if (gh) {
        switch (static_cast<game::Race>(gh->getPlayerRace())) {
            case game::Race::NIGHT_ELF: category = "MARKINGS"; break;
            case game::Race::UNDEAD:    category = "FEATURES"; break;
            case game::Race::TAUREN:    category = "HORNS";    break;
            case game::Race::TROLL:     category = "TUSKS";    break;
            case game::Race::BLOOD_ELF: category = "EARRINGS"; break;
            default: break;
        }
    }
    lua_pushstring(L, category);
    return 1;
}

/// CanAlterSkin() - whether the barber offers a fourth selector for skin.
///
/// False, and not merely for want of data: answering yes would put a selector
/// on screen that this client cannot fill, and the barber tests every selector
/// it has drawn before it will let the player buy anything.
static int lua_CanAlterSkin(lua_State* L) {
    lua_pushboolean(L, 0);
    return 1;
}

// --- The barber's selectors, its price and its two exits ---
//
// The style lists and the originals used to be built inside this client's own
// barber window, so with the panel handed over nothing had built them. They
// come from WindowManager through LuaServices now, from a version that runs
// whether or not this client is drawing the chair.

/// GetBarberShopStyleInfo(selector) → name, category, cost, isCurrent
///
/// blizzard_barbershopui.lua reads the first and the fourth, and reads the
/// fourth through select(4, ...) - so all four have to be there for the index
/// to land on the right one.
static int lua_GetBarberShopStyleInfo(lua_State* L) {
    const int selector = static_cast<int>(luaL_optinteger(L, 1, 0));
    auto* svc = getLuaServices(L);
    std::string name;
    bool isCurrent = false;
    if (!svc || !svc->getBarberStyleInfo ||
        !svc->getBarberStyleInfo(selector, name, isCurrent)) {
        return 0;
    }
    lua_pushstring(L, name.c_str());
    lua_pushstring(L, "");     // category, which this client does not name
    lua_pushinteger(L, 0);     // per-selector cost; the total is the one asked for
    lua_pushboolean(L, isCurrent ? 1 : 0);
    return 4;
}

/// SetNextBarberShopStyle(selector, direction) - the arrows beside a selector.
///
/// The forward arrow passes 1 and the back arrow passes nothing at all
/// (blizzard_barbershopui.xml:31 and :56), so an absent argument means back
/// rather than a missing parameter.
static int lua_SetNextBarberShopStyle(lua_State* L) {
    const int selector = static_cast<int>(luaL_optinteger(L, 1, 0));
    const int direction = lua_isnoneornil(L, 2) ? -1 : 1;
    if (auto* svc = getLuaServices(L); svc && svc->setNextBarberStyle) {
        svc->setNextBarberStyle(selector, direction);
    }
    return 0;
}

/// GetBarberShopTotalCost() → copper for everything currently changed.
static int lua_GetBarberShopTotalCost(lua_State* L) {
    auto* svc = getLuaServices(L);
    lua_pushinteger(L, svc && svc->getBarberTotalCost
                           ? static_cast<lua_Integer>(svc->getBarberTotalCost()) : 0);
    return 1;
}

/// BarberShopReset() - put every selector back to what the character wears.
static int lua_BarberShopReset(lua_State* L) {
    if (auto* svc = getLuaServices(L); svc && svc->barberReset) svc->barberReset();
    return 0;
}

/// CancelBarberShop() - leave the chair without buying anything.
static int lua_CancelBarberShop(lua_State* L) {
    // The preview has been changing the character as the selectors moved, so
    // leaving without buying has to put them back. Before the close, because
    // closing the shop is what drops the state the reset is read from.
    if (auto* svc = getLuaServices(L); svc && svc->barberReset) svc->barberReset();
    if (auto* gh = getGameHandler(L)) gh->closeBarberShop();
    return 0;
}

/// GetMaxCombatRatingBonus(rating) → the cap on what a rating can give. Zero
/// would read as "capped at nothing", so this answers with a hundred percent,
/// which is no cap in any practical sense.
static int lua_GetMaxCombatRatingBonus(lua_State* L) {
    lua_pushnumber(L, 100);
    return 1;
}

/// GetRestState() → stateID, stateName, xpMultiplier.
///
/// One is rested and two is normal, which is the way round WoW numbers them -
/// this answered the opposite. MainMenuBar multiplies by the third return the
/// line after reading it, so returning only the id was arithmetic on nil every
/// time the cursor crossed the experience bar.
///
/// Rested means there is rested experience left to spend, not that the player
/// is standing in an inn. Those are different questions and this asked the
/// second: it read IsResting, which ends the moment you walk outside, while
/// the pool you earned in there is spent over the next several levels. So the
/// bar went back to the normal purple with the exhaustion tick still several
/// bubbles ahead of the fill - the two disagreeing on screen about the same
/// thing.
///
/// IsResting reads PLAYER_FLAGS 0x20, which is the right source for the
/// "Resting" indicator it feeds.
static int lua_GetRestState(lua_State* L) {
    auto* gh = getGameHandler(L);
    const bool rested = gh && gh->getPlayerRestedXp() > 0;
    lua_pushnumber(L, rested ? 1 : 2);
    lua_pushstring(L, rested ? "Rested" : "Normal");
    lua_pushnumber(L, rested ? 1.5 : 1.0);
    return 3;
}

// --- Quest Log API ---

static int lua_UnitAffectingCombat(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    if (uidStr == "player") {
        lua_pushboolean(L, gh->isInCombat());
    } else {
        // Check UNIT_FLAG_IN_COMBAT (0x00080000) in UNIT_FIELD_FLAGS
        uint64_t guid = resolveUnitGuid(gh, uidStr);
        bool inCombat = false;
        if (guid != 0) {
            auto entity = gh->getEntityManager().getEntity(guid);
            if (entity) {
                uint32_t flags = entity->getField(
                    game::fieldIndex(game::UF::UNIT_FIELD_FLAGS));
                inCombat = (flags & 0x00080000) != 0; // UNIT_FLAG_IN_COMBAT
            }
        }
        lua_pushboolean(L, inCombat);
    }
    return 1;
}



// HasFullControl() - whether the player is in command of their own character
//
// Read as `not HasFullControl()` to grey out the right-click menu, so an absent
// answer disabled duelling, trading and inviting permanently. Nothing here
// charms, fears or confuses anyone, so control is never lost and saying so is
// the truthful answer rather than a convenient one.
// GetPetSpellBonusDamage() → the spell power a pet inherits
//
// The pet tab formats this with %d before testing it, and %d against nil raises
// on the spot - on a tab of the character frame, which is drawn by default.
// Nothing here works out what a pet inherits, and zero is the honest figure
// rather than a guess at a scaling rule.
static int lua_GetPetSpellBonusDamage(lua_State* L) {
    lua_pushnumber(L, 0);
    return 1;
}

static int lua_HasFullControl(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) {
        lua_pushboolean(L, 1);
        return 1;
    }
    const uint64_t playerGuid = gh->getPlayerGuid();
    const auto entity = playerGuid != 0 ? gh->getEntityManager().getEntity(playerGuid) : nullptr;
    const auto* unit = entity ? dynamic_cast<const game::Unit*>(entity.get()) : nullptr;
    if (!unit) {
        lua_pushboolean(L, 1);
        return 1;
    }
    const bool full = game::playerHasFullControl(unit->getUnitFlags(), game::unitCharmedByGuid(*unit));
    lua_pushboolean(L, full ? 1 : 0);
    return 1;
}

// --- Dying, and getting back up ---
//
// The death popup already appears; its buttons had nothing behind them, so a
// player could be told they had died and be unable to do anything about it.

// RepopMe() - release the spirit and run back

// RetrieveCorpse() - resurrect where the body is
static int lua_RetrieveCorpse(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->reclaimCorpse();
    return 0;
}

// Dismount() - what /dismount does
static int lua_Dismount(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->dismount();
    return 0;
}

// StartAttack([unit]) / StopAttack() / AttackTarget() - swing at what is targeted
// (acquiring the nearest enemy in cone when no target or a friendly target is selected).
static int lua_StartAttack(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    uint64_t named = 0;
    if (const char* unit = lua_tostring(L, 1); unit && *unit) {
        std::string uid(unit);
        toLowerInPlace(uid);
        named = resolveUnitGuid(gh, uid);
    }
    if (const uint64_t target = gh->acquireAttackTarget(named)) {
        gh->startAutoAttack(target);
    }
    return 0;
}

static int lua_AttackTarget(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    if (gh->hasAutoAttackIntent()) {
        gh->stopAutoAttack();
        return 0;
    }
    if (const uint64_t target = gh->acquireAttackTarget(0)) {
        gh->startAutoAttack(target);
    }
    return 0;
}

static int lua_StopAttack(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->stopAutoAttack();
    return 0;
}

/// GetNumRaidMembers() → everyone in the raid, this player included, or nought
/// when the group is not a raid.
///
/// The player is counted because the interface counts them: GetDisplayedAllyFrames
/// compares this against MEMBERS_PER_RAID_GROUP to decide between the party
/// frames and the raid frames, and a raid of five that answered four would be
/// drawn as a party for ever.
static int lua_GetNumRaidMembers(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh || !gh->isInGroup()) { return luaReturnZero(L); }
    const auto& pd = gh->getPartyData();
    if (!game::groupIsRaid(pd.groupType)) { return luaReturnZero(L); }
    lua_pushnumber(L, static_cast<int>(pd.members.size()) + 1);
    return 1;
}

/// GetNumPartyMembers() → the other members of this player's own party.
///
/// The roster the server sends is already written without the player in it -
/// SMSG_GROUP_LIST carries members-minus-one and then that many entries - and
/// this subtracted one from it again. A pair answered nought, which is a party
/// the interface draws no frames for at all, and a five-man answered three and
/// lost its last member.
///
/// In a raid it is the player's own subgroup that is asked about, which is what
/// the party frames along the left of the screen show for a raid of one group.
static int lua_GetNumPartyMembers(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh || !gh->isInGroup()) { return luaReturnZero(L); }
    const auto& pd = gh->getPartyData();
    if (!game::groupIsRaid(pd.groupType)) {
        lua_pushnumber(L, static_cast<int>(pd.members.size()));
        return 1;
    }
    int inSubgroup = 0;
    for (const auto& member : pd.members) {
        if (member.subGroup == pd.subGroup) ++inSubgroup;
    }
    lua_pushnumber(L, inSubgroup);
    return 1;
}

// GetPartyMember(index) → 1 when that party slot is filled. The party frames
// show and hide on it.
static int lua_GetPartyMember(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checkinteger(L, 1));
    if (!gh || index < 1 || index > 4) { return luaReturnNil(L); }
    if (resolveUnitGuid(gh, "party" + std::to_string(index)) == 0) { return luaReturnNil(L); }
    lua_pushnumber(L, 1);
    return 1;
}

/// UnitInParty(unit) → 1 or nil.
///
/// In a raid the party is the player's own subgroup: native answers nil for
/// raid1 in another group and 1 once both are in the same one
/// (_experiments/20261118T000639Z.raid_roster/measurements.log, "pf").
static int lua_UnitInParty(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    const uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { return luaReturnNil(L); }
    // The player is always in their own party: 2.4.3 answers 1 for
    // UnitInParty("player") alone as well as grouped (pair 11).
    if (guid == gh->getPlayerGuid()) { lua_pushnumber(L, 1); return 1; }
    if (!gh->isInGroup()) { return luaReturnNil(L); }
    const auto& pd = gh->getPartyData();
    const bool raid = game::groupIsRaid(pd.groupType);
    for (const auto& m : pd.members) {
        if (m.guid != guid) continue;
        if (raid && m.subGroup != pd.subGroup) break;
        lua_pushnumber(L, 1);
        return 1;
    }
    return luaReturnNil(L);
}

/// UnitInRaid(unit) → the unit's zero-based raid index, or nil.
///
/// Not a boolean: native answers 0 for raid1 and 1 for raid2, and "player"
/// answers its own index (the last one).
static int lua_UnitInRaid(lua_State* L) {
    const char* uid = luaL_optstring(L, 1, "player");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    const int index = game::raidRosterIndex(gh->getPartyData(), gh->getPlayerGuid(),
                                            resolveUnitGuid(gh, uidStr));
    if (index == 0) { return luaReturnNil(L); }
    lua_pushnumber(L, index - 1);
    return 1;
}

/// GetRaidRosterInfo(index) → name, rank, subgroup, level, class, fileName,
/// zone, online, isDead, role, isML.
///
/// Build 8606, measured on a pair (_experiments/20261118T000639Z.raid_roster):
///   Edricc,0,1,40,Rogue,ROGUE,Thousand Needles,1,nil,nil,nil   in sight
///   Edricc,2,1,40,Rogue,ROGUE,Goldshire,1,nil,nil,nil          another zone
///   Edricc,0,1,0,Rogue,ROGUE,Offline,nil,nil,nil,nil           offline
///   Aedricc,0,1,40,Rogue,ROGUE,Elwynn Forest,1,1,nil,nil       dead
/// Index order is raidRosterGuids: the others in roster order, the player
/// last. Rank 2 leader, 1 assistant. Flags are 1 or nil, never false.
/// Zone: the player's own zone text; a member out of sight names the area
/// SMSG_PARTY_MEMBER_STATS reports (a subzone such as Goldshire or Theramore
/// Isle); a member in sight names that area's zone (the server reported
/// Mirage Raceway, native showed Thousand Needles). Class comes from the
/// name cache for members never seen. Role is "MAINTANK"/"MAINASSIST" from
/// the roster flags (GROUP_MAIN_TANK 0x04, GROUP_MAIN_ASSISTANT 0x02).
static int lua_GetRaidRosterInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh) { return luaReturnNil(L); }
    const auto& pd = gh->getPartyData();
    const uint64_t self = gh->getPlayerGuid();
    const auto guids = game::raidRosterGuids(pd, self);
    // A row nobody holds, in or out of a raid: nil, 0, 1, 1 on 2.4.3
    // (pair 11).
    if (index < 1 || index > static_cast<int>(guids.size())) {
        lua_pushnil(L); lua_pushnumber(L, 0); lua_pushnumber(L, 1); lua_pushnumber(L, 1);
        return 4;
    }
    const uint64_t guid = guids[static_cast<size_t>(index) - 1];
    constexpr uint8_t kAssistant = 0x01, kMainAssist = 0x02, kMainTank = 0x04;
    constexpr uint16_t kStatusDead = 0x0004;

    std::string name, zone;
    uint8_t flags = 0, subGroup = 0, classId = 0;
    uint32_t level = 0;
    bool online = false, dead = false;
    if (guid == self) {
        const auto* character = gh->getActiveCharacter();
        assert(character && "raid roster without an active character");
        name = character->name;
        flags = pd.flags;
        subGroup = pd.subGroup;
        level = gh->getPlayerLevel();
        classId = gh->getPlayerClass();
        online = true;
        dead = gh->isPlayerDead() && !gh->isPlayerGhost();
        lua_getglobal(L, "GetRealZoneText");
        lua_call(L, 0, 1);
        if (const char* text = lua_tostring(L, -1)) zone = text;
        lua_pop(L, 1);
    } else {
        const auto* m = findPartyMember(gh, guid);
        assert(m);
        name = m->name;
        flags = m->flags;
        subGroup = m->subGroup;
        online = m->isOnline != 0;
        auto entity = gh->getEntityManager().getEntity(guid);
        if (entity) {
            const uint32_t bytes0 = entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0));
            classId = static_cast<uint8_t>((bytes0 >> 8) & 0xFF);
        }
        if (!luaClassToken(classId)) classId = gh->lookupPlayerClass(guid);
        if (online) {
            level = m->level;
            dead = (m->onlineStatus & kStatusDead) != 0;
            if (m->zoneId != 0)
                zone = gh->getAreaName(entity ? gh->getAreaZoneId(m->zoneId) : m->zoneId);
        } else {
            zone = "Offline";  // PLAYER_OFFLINE
        }
    }
    lua_pushstring(L, name.c_str());
    lua_pushnumber(L, guid == pd.leaderGuid ? 2 : ((flags & kAssistant) ? 1 : 0));
    lua_pushnumber(L, subGroup + 1);
    lua_pushnumber(L, level);
    if (const char* token = luaClassToken(classId)) {
        lua_pushstring(L, kLuaClasses[classId]);
        lua_pushstring(L, token);
    } else {
        lua_pushnil(L);
        lua_pushnil(L);
    }
    if (zone.empty()) lua_pushnil(L); else lua_pushstring(L, zone.c_str());
    if (online) lua_pushnumber(L, 1); else lua_pushnil(L);
    if (dead) lua_pushnumber(L, 1); else lua_pushnil(L);
    if (flags & kMainTank) lua_pushstring(L, "MAINTANK");
    else if (flags & kMainAssist) lua_pushstring(L, "MAINASSIST");
    else lua_pushnil(L);
    if (pd.lootMethod == 2 && pd.looterGuid == guid) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 11;
}

// GetThreatStatusColor(statusIndex) → r, g, b
static int lua_GetThreatStatusColor(lua_State* L) {
    int status = static_cast<int>(luaL_optnumber(L, 1, 0));
    switch (status) {
        case 0: lua_pushnumber(L, 0.69f); lua_pushnumber(L, 0.69f); lua_pushnumber(L, 0.69f); break; // gray (no threat)
        case 1: lua_pushnumber(L, 1.0f);  lua_pushnumber(L, 1.0f);  lua_pushnumber(L, 0.47f); break; // yellow (threat)
        case 2: lua_pushnumber(L, 1.0f);  lua_pushnumber(L, 0.6f);  lua_pushnumber(L, 0.0f);  break; // orange (high threat)
        case 3: lua_pushnumber(L, 1.0f);  lua_pushnumber(L, 0.0f);  lua_pushnumber(L, 0.0f);  break; // red (tanking)
        default: lua_pushnumber(L, 1.0f); lua_pushnumber(L, 1.0f);  lua_pushnumber(L, 1.0f);  break;
    }
    return 3;
}

// GetReadyCheckStatus(unit): "waiting", "ready" or "notready" while a check
// runs, on the leader's and raid assistants' clients only; nil otherwise.
// PlayerFrame, PartyMemberFrame and the raid buttons draw their check icons
// from it.
static int lua_GetReadyCheckStatus(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::string unit = luaL_optstring(L, 1, "player");
    toLowerInPlace(unit);
    const auto status = gh ? gh->readyCheckStatus(resolveUnitGuid(gh, unit)) : std::nullopt;
    if (!status) { lua_pushnil(L); return 1; }
    switch (*status) {
        case game::ReadyCheckStatus::Waiting: lua_pushstring(L, "waiting"); break;
        case game::ReadyCheckStatus::Ready: lua_pushstring(L, "ready"); break;
        case game::ReadyCheckStatus::NotReady: lua_pushstring(L, "notready"); break;
    }
    return 1;
}

// RegisterUnitWatch / UnregisterUnitWatch - secure unit frame stubs
static int lua_RegisterUnitWatch(lua_State* L) { (void)L; return 0; }
static int lua_UnregisterUnitWatch(lua_State* L) { (void)L; return 0; }

static int lua_UnitIsUnit(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    const char* uid1 = luaL_checkstring(L, 1);
    const char* uid2 = luaL_checkstring(L, 2);
    std::string u1(uid1), u2(uid2);
    toLowerInPlace(u1);
    toLowerInPlace(u2);
    uint64_t g1 = resolveUnitGuid(gh, u1);
    uint64_t g2 = resolveUnitGuid(gh, u2);
    lua_pushboolean(L, g1 != 0 && g1 == g2);
    return 1;
}

/// UnitIsFriend(unit1, unit2) - is unit2 friendly to unit1.
///
/// Two units, and the answer is about the *second*. This read only the first,
/// which every caller in the interface passes as "player" - and the player is
/// never hostile, so it answered true for whatever was being asked about.
/// targetframe.lua colours the name from it, picks the debuff layout from it
/// and filters with it, so every target read as a friend.
///
/// Hostility is modelled relative to the player, so the unit that carries the
/// answer is whichever of the pair is *not* the player - and the interface
/// passes both orders: UnitIsFriend("player", self.unit) beside
/// UnitIsEnemy(self.unit, "player"). Keying on position would be right for one
/// of them and wrong for the other.
static game::Unit* unitAskedAbout(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* a = luaL_optstring(L, 1, "player");
    const char* b = luaL_optstring(L, 2, nullptr);
    if (!b) return resolveUnit(L, a);
    if (!gh) return resolveUnit(L, b);
    std::string ua(a), ub(b);
    toLowerInPlace(ua);
    toLowerInPlace(ub);
    const uint64_t player = gh->getPlayerGuid();
    if (resolveUnitGuid(gh, ua) == player) return resolveUnit(L, b);
    if (resolveUnitGuid(gh, ub) == player) return resolveUnit(L, a);
    // Neither is the player: answered about the second, which is the one the
    // question is grammatically about.
    return resolveUnit(L, b);
}

static uint64_t resolveUnitGuidAskedAbout(lua_State* L, game::GameHandler* gh) {
    if (!gh) return 0;
    const char* a = luaL_optstring(L, 1, "player");
    const char* b = luaL_optstring(L, 2, nullptr);
    std::string ua(a);
    toLowerInPlace(ua);
    if (!b) return resolveUnitGuid(gh, ua);
    std::string ub(b);
    toLowerInPlace(ub);
    const uint64_t player = gh->getPlayerGuid();
    const uint64_t ga = resolveUnitGuid(gh, ua);
    const uint64_t gb = resolveUnitGuid(gh, ub);
    if (ga == player) return gb;
    if (gb == player) return ga;
    return gb;
}

static int lua_UnitIsFriend(lua_State* L) {
    auto* gh = getGameHandler(L);
    auto* unit = unitAskedAbout(L);
    if (gh && unit) {
        lua_pushboolean(L, gh->playerIsFriendOf(*unit));
        return 1;
    }
    const uint64_t guid = resolveUnitGuidAskedAbout(L, gh);
    lua_pushboolean(L, gh && guid != 0 &&
                       (guid == gh->getPlayerGuid() || findPartyMember(gh, guid) != nullptr));
    return 1;
}

/// UnitIsEnemy(unit1, unit2) - is unit2 hostile to unit1. The same shape as
/// UnitIsFriend above, and it was wrong the same way: asked about the player it
/// answered false for every enemy.
static int lua_UnitIsEnemy(lua_State* L) {
    auto* unit = unitAskedAbout(L);
    lua_pushboolean(L, unit && unit->isHostile());
    return 1;
}

static int lua_UnitCreatureType(lua_State* L) {
    auto* gh = getGameHandler(L);
    // No unit answers nil on native (no target: "T=[nil]").
    if (!gh) return luaReturnNil(L);
    const char* uid = luaL_optstring(L, 1, "target");
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) return luaReturnNil(L);
    auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity) return luaReturnNil(L);
    // Player units are always "Humanoid"
    if (entity->getType() == game::ObjectType::PLAYER) {
        lua_pushstring(L, "Humanoid");
        return 1;
    }
    auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
    if (!unit) return luaReturnNil(L);
    // CreatureType.dbc rows 1-13. A creature without a type (0: Furbolg,
    // Rankist) answers nil on native.
    uint32_t ct = gh->getCreatureType(unit->getEntry());
    static constexpr const char* kTypes[] = {
        nullptr, "Beast", "Dragonkin", "Demon", "Elemental",
        "Giant", "Undead", "Humanoid", "Critter", "Mechanical",
        "Not specified", "Totem", "Non-combat Pet", "Gas Cloud"
    };
    if (ct >= std::size(kTypes)) {
        LOG_ERROR("UnitCreatureType: creature ", unit->getEntry(), " has type ", ct, " outside CreatureType.dbc");
        return luaReturnNil(L);
    }
    if (!kTypes[ct]) return luaReturnNil(L);
    lua_pushstring(L, kTypes[ct]);
    return 1;
}

// GetPlayerInfoByGUID(guid) → localizedClass, englishClass, localizedRace, englishRace, sex, name, realm
static int lua_GetPlayerInfoByGUID(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* guidStr = luaL_checkstring(L, 1);
    if (!gh || !guidStr) {
        for (int i = 0; i < 7; i++) lua_pushnil(L);
        return 7;
    }
    // Parse hex GUID string "0x0000000000000001"
    uint64_t guid = 0;
    if (guidStr[0] == '0' && (guidStr[1] == 'x' || guidStr[1] == 'X'))
        guid = strtoull(guidStr + 2, nullptr, 16);
    else
        guid = strtoull(guidStr, nullptr, 16);

    if (guid == 0) { for (int i = 0; i < 7; i++) lua_pushnil(L); return 7; }

    // Look up entity name
    std::string name = gh->lookupName(guid);
    if (name.empty() && guid == gh->getPlayerGuid()) {
        const auto& chars = gh->getCharacters();
        for (const auto& c : chars)
            if (c.guid == guid) { name = c.name; break; }
    }

    // For player GUID, return class/race if it's the local player
    const char* className = "Unknown";
    const char* raceName = "Unknown";
    if (guid == gh->getPlayerGuid()) {
        uint8_t cid = gh->getPlayerClass();
        uint8_t rid = gh->getPlayerRace();
        if (cid < 12) className = kLuaClasses[cid];
        if (rid < 12) raceName = kLuaRaces[rid];
    }

    lua_pushstring(L, className);  // 1: localizedClass
    lua_pushstring(L, className);  // 2: englishClass
    lua_pushstring(L, raceName);   // 3: localizedRace
    lua_pushstring(L, raceName);   // 4: englishRace
    lua_pushnumber(L, 0);          // 5: sex (0=unknown)
    lua_pushstring(L, name.c_str()); // 6: name
    lua_pushstring(L, "");         // 7: realm
    return 7;
}


static int lua_UnitClassification(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushstring(L, "normal"); return 1; }
    const char* uid = luaL_optstring(L, 1, "target");
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { lua_pushstring(L, "normal"); return 1; }
    auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity || entity->getType() == game::ObjectType::PLAYER) {
        lua_pushstring(L, "normal");
        return 1;
    }
    auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
    if (!unit) { lua_pushstring(L, "normal"); return 1; }
    int rank = gh->getCreatureRank(unit->getEntry());
    switch (rank) {
        case 1:  lua_pushstring(L, "elite"); break;
        case 2:  lua_pushstring(L, "rareelite"); break;
        case 3:  lua_pushstring(L, "worldboss"); break;
        case 4:  lua_pushstring(L, "rare"); break;
        default: lua_pushstring(L, "normal"); break;
    }
    return 1;
}

// GetComboPoints("player"|"vehicle", "target") → number
static int lua_GetComboPoints(lua_State* L) {
    auto* gh = getGameHandler(L);
    // TBC 2.4.3 only reports combo points for Rogues (4) and Druids (11)
    // (across all Druid forms: Cat, Caster, Bear). Warriors also receive
    // SMSG_UPDATE_COMBO_POINTS(target, 1) on target dodge for Overpower
    // usability, but GetComboPoints() returns 0 so ComboFrame shows no dot.
    constexpr uint8_t kClassRogue = 4;
    constexpr uint8_t kClassDruid = 11;
    const uint8_t cls = gh ? gh->getPlayerClass() : 0;
    const bool comboClass = (cls == kClassRogue || cls == kClassDruid);
    // TBC's no-argument API reports points on the selected target only.
    lua_pushnumber(L, gh && comboClass && gh->getTargetGuid() == gh->getComboTarget()
        ? gh->getComboPoints() : 0);
    return 1;
}

// UnitReaction(unit, otherUnit) → 1-8 (hostile to exalted)
static int lua_UnitReaction(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    std::string u1(luaL_checkstring(L, 1));
    toLowerInPlace(u1);
    std::string u2(luaL_checkstring(L, 2));
    toLowerInPlace(u2);
    const uint64_t g1 = resolveUnitGuid(gh, u1);
    const uint64_t g2 = resolveUnitGuid(gh, u2);
    if (g1 != 0 && g1 == g2) {
        lua_pushnumber(L, 5); // same unit = friendly
        return 1;
    }
    if (!resolveUnit(L, u2.c_str())) {
        const bool g1Group = (g1 == gh->getPlayerGuid() || findPartyMember(gh, g1) != nullptr);
        const bool g2Group = (g2 == gh->getPlayerGuid() || findPartyMember(gh, g2) != nullptr);
        if (g1 != 0 && g2 != 0 && g1Group && g2Group) {
            lua_pushnumber(L, 5);
            return 1;
        }
        return luaReturnNil(L);
    }
    // How the unit regards the player, which is the question the tooltip and
    // the name colours ask - UnitReaction(unit, "player"), in either order and
    // for players as well as creatures. For a faction with a standing that is
    // the standing: answered hostile-or-friendly, the Kurenai read as friendly
    // to an Alliance player at Unfriendly, who could not then find out why
    // Telaar would not speak to them.
    auto* unit = unitAskedAbout(L);
    if (!unit) { return luaReturnNil(L); }
    lua_pushnumber(L, gh->unitReactionToPlayer(*unit));
    return 1;
}

/// Which side the battlefield scoreboard is showing: 1 Alliance, 0 Horde,
/// -1 both. Set by the frame's tabs through SetBattlefieldScoreFaction.
static int& battlefieldScoreFaction() {
    static int faction = -1;
    return faction;
}

/// Which column the scoreboard is sorted by, and which way.
///
/// The direction lives here because the interface does not keep it: clicking a
/// column hands the same name over again and expects the order to reverse,
/// which only works if something remembers what it was.
static std::string& battlefieldSortColumn() {
    static std::string column;
    return column;
}
static bool& battlefieldSortDescending() {
    static bool descending = true;
    return descending;
}

/// The scoreboard rows that pass the current filter, in the current order.
///
/// Pointers into the scoreboard rather than copies: this is rebuilt on every
/// GetBattlefieldScore call, once per row per redraw, and a battleground holds
/// forty players.
static std::vector<const game::BgPlayerScore*>
filteredBgScores(const game::BgScoreboardData& sb) {
    std::vector<const game::BgPlayerScore*> rows;
    rows.reserve(sb.players.size());
    const int want = battlefieldScoreFaction();
    for (const auto& p : sb.players) {
        // A row with no team on the wire cannot be filtered out of a faction
        // tab - a battleground sends none, so every row shows on both tabs
        // rather than all of them landing on Horde because zero is Horde.
        if (want < 0 || !p.hasTeam || static_cast<int>(p.team) == want)
            rows.push_back(&p);
    }

    const std::string& column = battlefieldSortColumn();
    if (column.empty()) return rows;

    // Only the columns this client has the numbers for. "class" is not one of
    // them - the scoreboard packet carries no class.
    //
    // Damage and healing were excluded here for the same reason, back when the
    // parser skipped their eight bytes and every row read zero; sorting by
    // them would have rearranged nothing while looking like it worked. The
    // parser reads them now and GetBattlefieldScore hands them to the frame,
    // so the two columns show real numbers - and were the only two whose
    // header did nothing when clicked.
    auto key = [&column](const game::BgPlayerScore* p) -> double {
        if (column == "kills")   return p->killingBlows;
        if (column == "deaths")  return p->deaths;
        if (column == "hk")      return p->honorableKills;
        if (column == "cp")      return p->bonusHonor;
        if (column == "team")    return p->team;
        if (column == "damage")  return p->damageDone;
        if (column == "healing") return p->healingDone;
        return 0.0;
    };
    const bool byName = (column == "name");
    const bool descending = battlefieldSortDescending();
    std::stable_sort(rows.begin(), rows.end(),
                     [&](const game::BgPlayerScore* a, const game::BgPlayerScore* b) {
                         if (byName) {
                             return descending ? a->name > b->name : a->name < b->name;
                         }
                         return descending ? key(a) > key(b) : key(a) < key(b);
                     });
    return rows;
}

// UnitIsConnected(unit) → boolean
static int lua_UnitIsConnected(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnFalse(L); }
    const char* uid = luaL_optstring(L, 1, "player");
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    uint64_t guid = resolveUnitGuid(gh, uidStr);
    if (guid == 0) { return luaReturnFalse(L); }
    // Player is always connected
    if (guid == gh->getPlayerGuid()) { lua_pushboolean(L, 1); return 1; }
    // Check party/raid member online status
    const auto& pd = gh->getPartyData();
    for (const auto& m : pd.members) {
        if (m.guid == guid) {
            lua_pushboolean(L, m.isOnline ? 1 : 0);
            return 1;
        }
    }
    // Non-party entities that exist are considered connected
    auto entity = gh->getEntityManager().getEntity(guid);
    lua_pushboolean(L, entity ? 1 : 0);
    return 1;
}

// HasAction(slot) → boolean (1-indexed slot)

void registerUnitLuaAPI(lua_State* L) {
    static const struct { const char* name; lua_CFunction func; } api[] = {
                {"UnitName",      lua_UnitName},
                {"UnitFullName",  lua_UnitName},
                {"GetUnitName",   lua_UnitName},
                {"UnitHealth",    lua_UnitHealth},
                {"UnitHealthMax", lua_UnitHealthMax},
                {"UnitPower",     lua_UnitPower},
                {"UnitPowerMax",  lua_UnitPowerMax},
                {"UnitMana",      lua_UnitPower},
                {"UnitManaMax",   lua_UnitPowerMax},
                {"UnitRage",      lua_UnitPower},
                {"UnitEnergy",    lua_UnitPower},
                {"UnitFocus",     lua_UnitPower},
                {"UnitRunicPower", lua_UnitPower},
                {"UnitLevel",     lua_UnitLevel},
                {"UnitExists",    lua_UnitExists},
                {"UnitIsDead",    lua_UnitIsDead},
                // UnitUsingVehicle(unit) - in a vehicle, or moving between its
                // seats. This client models the vehicle a player is in and not
                // its seats, so the second half never happens and the first is
                // exactly isInVehicle.
                //
                // Only the player: a vehicle another unit is riding is not
                // something this client is told about, and answering false for
                // one is the truth as far as it knows rather than a guess.
                {"UnitUsingVehicle", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::string uid(luaL_optstring(L, 1, "player"));
            toLowerInPlace(uid);
            lua_pushboolean(L, (gh && uid == "player" && gh->isInVehicle()) ? 1 : 0);
            return 1;
        }},
                // UnitVehicleSeatInfo(unit, seat) → controlType, occupantName,
                // serverName, ejectable, canSwitchSeats.
                //
                // Seats are not modelled: SMSG_PLAYER_VEHICLE_DATA carries the
                // vehicle a player is in and nothing about who else is aboard.
                // Nothing rather than an invented seat - the caller shows an
                // occupant's name from it, and a made-up one would be a name.
                {"UnitVehicleSeatInfo", [](lua_State* L) -> int {
            for (int i = 0; i < 5; ++i) lua_pushnil(L);
            return 5;
        }},
                {"UnitIsGhost",   lua_UnitIsGhost},
                {"UnitIsDeadOrGhost", lua_UnitIsDeadOrGhost},
                {"UnitIsAFK",     lua_UnitIsAFK},
                {"UnitIsDND",     lua_UnitIsDND},
                {"UnitPlayerControlled", lua_UnitPlayerControlled},
                {"UnitIsTapped",        lua_UnitIsTapped},
                {"UnitIsTappedByPlayer", lua_UnitIsTappedByPlayer},
                {"UnitIsTappedByAllThreatList", lua_UnitIsTappedByAllThreatList},
                {"UnitIsVisible",       lua_UnitIsVisible},
                {"UnitGroupRolesAssigned", lua_UnitGroupRolesAssigned},
                {"UnitCanAttack",       lua_UnitCanAttack},
                {"UnitCanCooperate",    lua_UnitCanCooperate},
                {"UnitCreatureFamily",  lua_UnitCreatureFamily},
                {"UnitOnTaxi",          lua_UnitOnTaxi},
                {"UnitThreatSituation", lua_UnitThreatSituation},
                {"UnitDetailedThreatSituation", lua_UnitDetailedThreatSituation},
                {"UnitSex",       lua_UnitSex},
                {"UnitClass",     lua_UnitClass},
                {"UnitArmor",     [](lua_State* L) -> int {
            // base, effective, armor, posBuff, negBuff from school 0 of the
            // resistance fields, as UnitResistance reads them. Native 2.4.3
            // paladin under Devotion Aura: 154, 1359, 1359, 1205, 0 - the
            // paper doll draws 1359 in green. The pet sheet passes "Pet".
            std::string who(luaL_optstring(L, 1, "player"));
            toLowerInPlace(who);
            auto* unit = resolveUnit(L, who.c_str());
            int32_t effective = 0, positive = 0, negative = 0;
            if (unit) {
                const auto base = game::fieldIndex(game::UF::UNIT_FIELD_RESISTANCES);
                const auto pos = game::fieldIndex(game::UF::UNIT_FIELD_RESISTANCEBUFFMODSPOSITIVE);
                const auto neg = game::fieldIndex(game::UF::UNIT_FIELD_RESISTANCEBUFFMODSNEGATIVE);
                if (base != 0xFFFF) effective = static_cast<int32_t>(unit->getField(base));
                if (pos != 0xFFFF) positive = static_cast<int32_t>(unit->getField(pos));
                if (neg != 0xFFFF) negative = static_cast<int32_t>(unit->getField(neg));
            }
            lua_pushnumber(L, effective - positive - negative); // base
            lua_pushnumber(L, effective);                       // effective
            lua_pushnumber(L, effective);                       // armor
            lua_pushnumber(L, positive);                        // posBuff
            lua_pushnumber(L, negative);                        // negBuff
            return 5;
        }},
                {"UnitResistance", [](lua_State* L) -> int {
            const int school = static_cast<int>(luaL_checkinteger(L, 2));
            auto* unit = resolveUnit(L, luaL_checkstring(L, 1));
            int32_t effective = 0, positive = 0, negative = 0;
            if (unit && school >= 0 && school <= 6) {
                const auto base = game::fieldIndex(game::UF::UNIT_FIELD_RESISTANCES);
                const auto pos = game::fieldIndex(game::UF::UNIT_FIELD_RESISTANCEBUFFMODSPOSITIVE);
                const auto neg = game::fieldIndex(game::UF::UNIT_FIELD_RESISTANCEBUFFMODSNEGATIVE);
                if (base != 0xFFFF) effective = static_cast<int32_t>(unit->getField(base + school));
                if (pos != 0xFFFF) positive = static_cast<int32_t>(unit->getField(pos + school));
                if (neg != 0xFFFF) negative = static_cast<int32_t>(unit->getField(neg + school));
            }
            lua_pushinteger(L, effective - positive - negative);
            lua_pushinteger(L, effective);
            lua_pushinteger(L, positive);
            lua_pushinteger(L, negative);
            return 4;
        }},
                {"UnitStat",      lua_UnitStat},
                {"GetDodgeChance",    lua_GetDodgeChance},
                {"GetParryChance",    lua_GetParryChance},
                {"GetBlockChance",    lua_GetBlockChance},
                {"GetCritChance",     lua_GetCritChance},
                {"GetRangedCritChance", lua_GetRangedCritChance},
                {"GetSpellCritChance",  lua_GetSpellCritChance},
                {"GetCombatRating",     lua_GetCombatRating},
                {"GetSpellBonusDamage", lua_GetSpellBonusDamage},
                {"GetSpellBonusHealing", lua_GetSpellBonusHealing},
                {"GetAttackPowerForStat", lua_GetAttackPowerForStat},
                {"GetRangedAttackPower",  lua_UnitRangedAttackPower},
                {"IsInGroup",     lua_IsInGroup},
                {"IsInRaid",      lua_IsInRaid},
                {"GetShapeshiftFormInfo", [](lua_State* L) -> int {
            // GetShapeshiftFormInfo(index) → icon, name, isActive, isCastable
            auto* gh = getGameHandler(L);
            int index = static_cast<int>(luaL_checknumber(L, 1));
            if (!gh || index < 1) { return luaReturnNil(L); }
            // The one list CastShapeshiftForm and GetNumShapeshiftForms
            // also read. The bar walks 1..GetNumShapeshiftForms() and asks
            // about each index, so all three have to be looking at the same
            // list in the same order. Native 2.4.3 in Stealth:
            // Spell_Nature_Invisibilty (the active icon), "Stealth", 1, 1;
            // out of it Ability_Stealth, "Stealth", nil, 1.
            const auto forms = game::playerShapeshiftForms(*gh);
            if (static_cast<size_t>(index) > forms.size()) { return luaReturnNil(L); }
            const auto& fi = forms[static_cast<size_t>(index) - 1];
            lua_pushstring(L, game::actionSpellIcon(*gh, fi.spellId).c_str());
            lua_pushstring(L, gh->getSpellName(fi.spellId).c_str());
            if (game::stanceBarFormActive(*gh, fi)) lua_pushnumber(L, 1); else lua_pushnil(L);
            if (game::spellUsability(*gh, fi.spellId).usable) lua_pushnumber(L, 1); else lua_pushnil(L);
            return 4;
        }},
                {"UnitIsPVP", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* uid = luaL_optstring(L, 1, "player");
            if (!gh) { return luaReturnFalse(L); }
            uint64_t guid = resolveUnitGuid(gh, std::string(uid));
            if (guid == 0) { return luaReturnFalse(L); }
            auto entity = gh->getEntityManager().getEntity(guid);
            if (!entity) {
                const auto* pm = findPartyMember(gh, guid);
                lua_pushboolean(L, pm && (pm->onlineStatus & 0x0002u) != 0 ? 1 : 0);
                return 1;
            }
            // UNIT_FLAG_PVP = 0x00001000 (including charmed/possessed creature's
            // charming player via UNIT_FIELD_CHARMEDBY in TBC 2.4.3).
            lua_pushboolean(L, game::unitOrCharmerIsPvpFlagged(gh->getEntityManager(), guid) ? 1 : 0);
            return 1;
        }},
                {"UnitIsPVPFreeForAll", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* uid = luaL_optstring(L, 1, "player");
            if (!gh) { return luaReturnFalse(L); }
            uint64_t guid = resolveUnitGuid(gh, std::string(uid));
            if (guid == 0) { return luaReturnFalse(L); }
            auto entity = gh->getEntityManager().getEntity(guid);
            if (!entity) {
                const auto* pm = findPartyMember(gh, guid);
                lua_pushboolean(L, pm && (pm->onlineStatus & 0x0010u) != 0 ? 1 : 0);
                return 1;
            }
            // FFA PvP is PLAYER_FLAGS bit 0x80 on the unit or its controlling
            // player (including player-controlled pets/charmed units).
            if (entity->isUnit()) {
                lua_pushboolean(L, gh->isUnitPvpFreeForAll(*static_cast<const game::Unit*>(entity.get())) ? 1 : 0);
                return 1;
            }
            uint32_t pf = entity->getField(game::fieldIndex(game::UF::PLAYER_FLAGS));
            lua_pushboolean(L, (pf & 0x00000080) ? 1 : 0);
            return 1;
        }},
                // The honour panel prints "(Rank N)" from the second return
                // and concatenates it unguarded, so a missing one takes the
                // panel's whole update with it. Rank zero is what an
                // unranked character has.
                // Whether the off hand holds a weapon rather than a shield or
                // a held item. DurabilityFrame_SetAlerts branches on it to
                // decide which of its two off-hand icons to show.
                {"OffhandHasWeapon", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushboolean(L, 0); return 1; }
            const auto& slot = gh->getInventory().getEquipSlot(game::EquipSlot::OFF_HAND);
            if (slot.empty()) { lua_pushboolean(L, 0); return 1; }
            const auto* info = gh->getItemInfo(slot.item.itemId);
            const uint8_t t = info ? info->inventoryType : 0;
            // A weapon, not a shield or a held book: OFF_HAND in this table
            // is the held-in-off-hand class, which is not one.
            lua_pushboolean(L, (t == game::InvType::ONE_HAND ||
                                t == game::InvType::TWO_HAND) ? 1 : 0);
            return 1;
        }},
                // The colour a unit's name is drawn in: red for hostile, orange
                // for unfriendly, yellow for neutral, green for friendly. Unit
                // frames read all four components straight into SetTextColor.
                {"UnitSelectionColor", [](lua_State* L) -> int {
            const char* uid = luaL_optstring(L, 1, "player");
            auto* unit = resolveUnit(L, uid);
            float r = 0.0f, g = 1.0f, b = 0.0f;
            auto* gh = getGameHandler(L);
            if (unit && gh && unit->getType() == game::ObjectType::UNIT) {
                // A creature by how it regards the player, standing and all.
                const int reaction = gh->unitReactionToPlayer(*unit);
                if (reaction <= 2)      { r = 1.0f; g = 0.0f; }
                else if (reaction == 3) { r = 1.0f; g = 0.5f; }
                else if (reaction == 4) { r = 1.0f; g = 1.0f; }
            } else if (unit && unit->isHostile()) { r = 1.0f; g = 0.0f; b = 0.0f; }
            lua_pushnumber(L, r);
            lua_pushnumber(L, g);
            lua_pushnumber(L, b);
            lua_pushnumber(L, 1.0);
            return 4;
        }},
                {"UnitIsPartyLeader", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* uid = luaL_optstring(L, 1, "player");
            std::string uidStr(uid);
            toLowerInPlace(uidStr);
            const uint64_t guid = gh ? resolveUnitGuid(gh, uidStr) : 0;
            lua_pushboolean(L, (gh && guid != 0 &&
                                gh->getPartyData().leaderGuid == guid) ? 1 : 0);
            return 1;
        }},
                // Whether the token names a CORPSE object. Build 8606 resolves
                // the token and looks the guid up with TYPEMASK_CORPSE (0x80)
                // only, so a dead creature or player is not a corpse here:
                // TargetFrame_CheckLevel shows a dead creature's level and
                // keeps the skull for real corpse objects.
                {"UnitIsCorpse", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::string uid = luaL_optstring(L, 1, "player");
            toLowerInPlace(uid);
            const uint64_t guid = gh ? resolveUnitGuid(gh, uid) : 0;
            const auto entity = guid ? gh->getEntityManager().getEntity(guid) : nullptr;
            lua_pushboolean(L, entity && entity->getType() == game::ObjectType::CORPSE);
            return 1;
        }},
                // Whether the first unit may help the second - only a friendly
                // one, never neutral wildlife.
                {"UnitCanAssist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            auto* other = resolveUnit(L, luaL_optstring(L, 2, "target"));
            lua_pushboolean(L, (gh && other && isFriendlyUnit(gh, *other)) ? 1 : 0);
            return 1;
        }},
                {"GetPVPRankInfo", [](lua_State* L) -> int {
            const int rank = static_cast<int>(luaL_optnumber(L, 1, 0));
            lua_pushstring(L, "");          // rank name
            lua_pushnumber(L, rank > 0 ? rank : 0);
            return 2;
        }},
                // Honour and arena totals, in the shapes their panels expect.
                // Zeroes rather than nothing: every one of these is read
                // straight into arithmetic or a format string.
                {"GetPVPLifetimeStats", [](lua_State* L) -> int {
            lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 0);
            return 3;
        }},
                {"GetPVPSessionStats", [](lua_State* L) -> int {
            lua_pushnumber(L, 0); lua_pushnumber(L, 0);
            return 2;
        }},
                {"GetPVPYesterdayStats", [](lua_State* L) -> int {
            lua_pushnumber(L, 0); lua_pushnumber(L, 0);
            return 2;
        }},
                // Seven returns, as the battleground panel reads them:
                // status, map, instance, level range, team size, registered.
                // Stopping at three left teamSize nil and the panel formatted
                // a number from nothing.
                // GetBattlefieldStatus(queue) → status, map, instance, the level
                // range, the arena team size and whether it is a rated match.
                //
                // "none" for every queue, while SMSG_BATTLEFIELD_STATUS has been
                // parsed into three slots carrying exactly this. So the PVP
                // frame showed nothing queued however long the player had been
                // waiting, and battlefieldframe.lua's own test -
                // `queueStatus ~= "none"` - never passed.
                //
                // The status tokens are the four the interface compares against
                // and the ids are AzerothCore's BattlegroundStatus: 1 waiting in
                // the queue, 2 invited and waiting to accept, 3 in progress, 4
                // ending. Four reads as active because the battleground is
                // still the one the player is standing in.
                {"GetBattlefieldStatus", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            const char* status = "none";
            std::string mapName;
            uint32_t minLevel = 0, maxLevel = 0, instanceId = 0;
            uint8_t teamSize = 0;
            bool isRated = false;
            if (gh && idx >= 1 && idx <= 3) {
                const auto& q = gh->getBgQueues()[static_cast<size_t>(idx) - 1];
                switch (q.statusId) {
                    case 1: status = "queued";  break;
                    case 2: status = "confirm"; break;
                    case 3: case 4: status = "active"; break;
                    default: break;
                }
                if (q.statusId != 0) {
                    mapName = q.bgName;
                    teamSize = q.arenaType;
                    instanceId = q.instanceId;
                    isRated = q.isRated;
                    // The range arrives with the status itself. It used to be
                    // looked up in the available-battleground list, which only
                    // turns up at a battlemaster - so a queue joined anywhere
                    // else answered a range of zero to zero for as long as it
                    // lasted. The list is still the fallback, for a queue
                    // carried over from a login where the status came first.
                    minLevel = q.minLevel;
                    maxLevel = q.maxLevel;
                    if (minLevel == 0 && maxLevel == 0) {
                        for (const auto& bg : gh->getAvailableBgs()) {
                            if (bg.bgTypeId != q.bgTypeId) continue;
                            minLevel = bg.minLevel;
                            maxLevel = bg.maxLevel;
                            break;
                        }
                    }
                    if (minLevel == 0 && maxLevel == 0) {
                        if (const auto* bm = gh->getBattlemasterInfo(q.bgTypeId)) {
                            minLevel = bm->minLevel;
                            maxLevel = bm->maxLevel;
                        }
                    }
                }
            }
            // An empty queue answers a nil map name, which is what the real
            // client does and what battlefieldframe.lua's `if ( mapName )` is
            // written for. Its own path rather than a conditional push, so the
            // seven values read in order on both - the return-order sweep reads
            // the sequence of pushes, and a branch in the middle of one is a
            // sequence it cannot follow.
            if (mapName.empty()) {
                lua_pushstring(L, status);
                lua_pushnil(L);
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
                lua_pushboolean(L, 0);
                return 7;
            }
            lua_pushstring(L, status);
            lua_pushstring(L, mapName.c_str());
            // Both were answered as a flat zero with a comment saying the wire
            // does not carry them. It carries both - they sit between the map
            // type and the status, in the stretch this used to read two bytes
            // short of. The interface uses them: battlefieldframe.lua appends a
            // non-zero instance to the name, which is what makes a queue read
            // "Warsong Gulch 2".
            lua_pushnumber(L, instanceId);
            lua_pushnumber(L, minLevel);
            lua_pushnumber(L, maxLevel);
            lua_pushnumber(L, teamSize);
            // A boolean, not a number. The real binding answers true or false
            // and the interface asks `if ( registeredMatch )` - and zero is
            // true in Lua, so answering 0 for "not rated" labelled every arena
            // queue a rated match.
            lua_pushboolean(L, isRated ? 1 : 0);
            return 7;
        }},
                // The money a quest asks for, which the tracker compares
                // against the player's before calling an objective complete.
                // SetBattlefieldScoreFaction(faction) - show one side only.
                //
                // The scoreboard's tabs are a filter, not a sort: 1 is
                // Alliance, 0 is Horde, and nil is both. It has to reach the
                // two functions below, because the rows the frame draws are
                // the rows they hand back - the frame does no filtering of its
                // own and would otherwise show everyone under either tab.
                {"SetBattlefieldScoreFaction", [](lua_State* L) -> int {
            if (lua_isnoneornil(L, 1)) battlefieldScoreFaction() = -1;
            else battlefieldScoreFaction() = static_cast<int>(lua_tonumber(L, 1));
            return 0;
        }},
                // SortBattlefieldScoreData(column) - order the rows.
                //
                // The same column twice reverses, which is the real client's
                // behaviour and has to be remembered here: the interface hands
                // over only the column name and keeps no direction of its own.
                //
                // A name is sensible ascending and a score is not, so a fresh
                // column starts descending for everything but the name.
                {"SortBattlefieldScoreData", [](lua_State* L) -> int {
            std::string column(luaL_optstring(L, 1, ""));
            if (column.empty()) return 0;
            if (column == battlefieldSortColumn()) {
                battlefieldSortDescending() = !battlefieldSortDescending();
            } else {
                battlefieldSortColumn() = column;
                battlefieldSortDescending() = (column != "name");
            }
            return 0;
        }},
                {"GetNumBattlefieldScores", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            lua_pushnumber(L, sb ? static_cast<double>(filteredBgScores(*sb).size()) : 0.0);
            return 1;
        }},
                {"GetBattlefieldScore", [](lua_State* L) -> int {
            // GetBattlefieldScore(index) → name, killingBlows, honorableKills, deaths, honorGained, faction, rank, race, class, classToken, damageDone, healingDone
            auto* gh = getGameHandler(L);
            int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            if (!sb) return luaReturnNil(L);
            const auto rows = filteredBgScores(*sb);
            if (index < 1 || index > static_cast<int>(rows.size())) {
                return luaReturnNil(L);
            }
            const auto& p = *rows[static_cast<size_t>(index - 1)];
            lua_pushstring(L, p.name.c_str());     // name
            lua_pushnumber(L, p.killingBlows);      // killingBlows
            lua_pushnumber(L, p.honorableKills);    // honorableKills
            lua_pushnumber(L, p.deaths);            // deaths
            lua_pushnumber(L, p.bonusHonor);        // honorGained
            lua_pushnumber(L, p.team);              // faction (0=Horde,1=Alliance)
            lua_pushnumber(L, 0);                   // rank
            const char* raceName = (p.raceId > 0 && p.raceId < 12) ? kLuaRaces[p.raceId] : "";
            const char* className = (p.classId > 0 && p.classId < 12) ? kLuaClasses[p.classId] : "";
            lua_pushstring(L, raceName);            // race
            lua_pushstring(L, className);           // class
            luaPushClassToken(L, p.classId);        // classToken (nil when unknown)
            lua_pushnumber(L, p.damageDone);        // damageDone
            lua_pushnumber(L, p.healingDone);       // healingDone
            return 12;
        }},
                // ---- The scoreboard's per-battleground columns ----
                //
                // WorldStateUI.dbc Type == 2 rows supply each battleground's
                // custom scoreboard columns (label, column icon prefix, tooltip)
                // in DBC file order, matching MSG_PVP_LOG_DATA's stat array.
                {"GetNumBattlefieldStats", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            size_t columns = 0;
            if (sb) for (const auto& p : sb->players) columns = std::max(columns, p.bgStats.size());
            lua_pushnumber(L, static_cast<double>(columns));
            return 1;
        }},
                // GetBattlefieldStatInfo(index) → text, icon, tooltip
                {"GetBattlefieldStatInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            if (!sb || index < 1) return luaReturnNil(L);
            if (auto* am = gh->services().assetManager) {
                const auto* layouts = pipeline::getActiveDBCLayout();
                const auto* l = layouts ? layouts->getLayout("WorldStateUI") : nullptr;
                const auto dbc = am->loadDBC("WorldStateUI.dbc");
                if (l && dbc && dbc->isLoaded()) {
                    std::vector<game::WorldStateUIRow> rows;
                    rows.reserve(dbc->getRecordCount());
                    for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                        game::WorldStateUIRow row;
                        row.mapId = dbc->getUInt32(r, l->field("MapID"));
                        row.type = dbc->getUInt32(r, l->field("Type"));
                        if (row.type != 2 || row.mapId != gh->getCurrentMapId()) continue;
                        row.icon = dbc->getString(r, l->field("Icon"));
                        row.text = dbc->getString(r, l->field("String"));
                        row.tooltip = dbc->getString(r, l->field("Tooltip"));
                        rows.push_back(std::move(row));
                    }
                    const auto stats = game::worldStateBattlefieldStats(rows, gh->getCurrentMapId());
                    if (static_cast<size_t>(index) <= stats.size()) {
                        const auto& s = stats[static_cast<size_t>(index - 1)];
                        lua_pushstring(L, s.text.c_str());
                        lua_pushstring(L, s.icon.c_str());
                        lua_pushstring(L, s.tooltip.c_str());
                        return 3;
                    }
                }
            }
            const char* label = game::bgObjectiveLabel(
                gh->getCurrentMapId(), static_cast<size_t>(index - 1));
            if (!label) return luaReturnNil(L);
            lua_pushstring(L, label);
            lua_pushstring(L, "");
            lua_pushstring(L, label);
            return 3;
        }},
                // GetBattlefieldStatData(playerIndex, statIndex) → the value.
                //
                // Always a number. Indexes the filtered/sorted scoreboard rows
                // to match GetBattlefieldScore(playerIndex).
                {"GetBattlefieldStatData", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int playerIndex = static_cast<int>(luaL_checknumber(L, 1));
            const int statIndex   = static_cast<int>(luaL_checknumber(L, 2));
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            double value = 0.0;
            if (sb) {
                const auto rows = filteredBgScores(*sb);
                if (playerIndex >= 1 && playerIndex <= static_cast<int>(rows.size())) {
                    const auto& stats = rows[static_cast<size_t>(playerIndex - 1)]->bgStats;
                    if (statIndex >= 1 && statIndex <= static_cast<int>(stats.size()))
                        value = static_cast<double>(stats[static_cast<size_t>(statIndex - 1)].second);
                }
            }
            lua_pushnumber(L, value);
            return 1;
        }},
                // GetBattlefieldTeamInfo(faction) → name, rating, newRating, skill
                //
                // Arena only. The frame subtracts the two ratings to show the
                // change, so the old one is derived from the new one and the
                // change the server sent - which makes the subtraction come out
                // as that change whichever way round the server means it.
                //
                // The matchmaker rating is not parsed, and nil is the right
                // answer for it: the frame prints "-------" for a rating it was
                // not given, where a zero would read as a real one.
                {"GetBattlefieldTeamInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int faction = static_cast<int>(luaL_checknumber(L, 1));
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            if (!sb || !sb->isArena || faction < 0 || faction > 1) return luaReturnNil(L);
            const auto& team = sb->arenaTeams[faction];
            lua_pushstring(L, team.teamName.c_str());
            lua_pushnumber(L, static_cast<double>(team.oldRating));
            lua_pushnumber(L, static_cast<double>(team.newRating));
            lua_pushnil(L);
            return 4;
        }},
                // ReportPlayerIsPVPAFK(name) - flag someone as not taking part.
                //
                // Named rather than targeted: the scoreboard row knows who it
                // is showing but not their guid, so the name is matched against
                // the scoreboard this client already holds. A name that is not
                // on it cannot be reported, which is also true in the real
                // client - the report is only offered from a row.
                {"ReportPlayerIsPVPAFK", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = lua_isstring(L, 1) ? lua_tostring(L, 1) : nullptr;
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            if (!gh || !sb || !name || !*name) return 0;
            for (const auto& p : sb->players) {
                if (p.name == name) { gh->reportPvpAfk(p.guid); return 0; }
            }
            return 0;
        }},
                {"GetBattlefieldWinner", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto* sb = gh ? gh->getBgScoreboard() : nullptr;
            if (sb && sb->hasWinner) lua_pushnumber(L, sb->winner);
            else lua_pushnil(L);
            return 1;
        }},
                {"RequestBattlefieldScoreData", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->requestPvpLog();
            return 0;
        }},
                {"AcceptBattlefieldPort", [](lua_State* L) -> int {
            // AcceptBattlefieldPort(queue, accept): the queue counts from one,
            // and a refusal is also how a queue still waiting is left. The
            // queue used to be dropped, which sent every answer to whichever
            // slot held an invitation - so Leave Queue on a queue that had not
            // popped found none and did nothing.
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            const uint32_t slot = (idx >= 1 && idx <= 3) ? static_cast<uint32_t>(idx - 1)
                                                         : 0xFFFFFFFFu;
            int accept = lua_toboolean(L, 2);
            if (gh) {
                if (accept) gh->acceptBattlefield(slot);
                else gh->declineBattlefield(slot);
            }
            return 0;
        }},
                {"UnitRace",          lua_UnitRace},
                {"UnitPowerType",     lua_UnitPowerType},
                {"GetNumGroupMembers", lua_GetNumGroupMembers},
                {"UnitGUID",          lua_UnitGUID},
                {"UnitIsPlayer",      lua_UnitIsPlayer},
                {"UnitPVPName",       lua_UnitPVPName},
                {"InCombatLockdown",  lua_InCombatLockdown},
                {"UnitIsFeignDeath",  lua_UnitIsFeignDeath},
                {"UnitDistanceSquared", lua_UnitDistanceSquared},
                {"CheckInteractDistance", lua_CheckInteractDistance},
                {"UnitInRange",           lua_UnitInRange},
                {"IsRaidLeader",          lua_IsRaidLeader},
                // 2.4.3 FrameXML (lfgframe.lua:325) calls it every frame; outside a
                // battleground it answers as IsRaidLeader.
                {"IsRealRaidLeader",      lua_IsRaidLeader},
                // The class token without the localised name beside it, which
                // is all UnitClassBase is: the same second return UnitClass
                // already computes.
                {"UnitClassBase",         [](lua_State* L) -> int {
            lua_getglobal(L, "UnitClass");
            lua_pushvalue(L, 1);
            if (lua_pcall(L, 1, 3, 0) != 0) { lua_pop(L, 1); lua_pushnil(L); return 1; }
            // UnitClass answers name, token, id; the token is what is wanted.
            lua_remove(L, -3);
            lua_pop(L, 1);
            return 1;
        }},
                {"IsMounted",         lua_IsMounted},
                {"IsFlying",          lua_IsFlying},
                {"IsSwimming",        lua_IsSwimming},
                {"IsResting",         lua_IsResting},
                {"IsFalling",         lua_IsFalling},
                {"IsStealthed",       lua_IsStealthed},
                {"GetUnitSpeed",      lua_GetUnitSpeed},
                {"UnitAffectingCombat", lua_UnitAffectingCombat},
                {"GetNumRaidMembers",   lua_GetNumRaidMembers},
                {"GetNumPartyMembers",  lua_GetNumPartyMembers},
                {"GetPartyMember",      lua_GetPartyMember},
                // The counts before the dungeon finder inflates them. There is
                // no dungeon finder here, so they are the same number - and
                // UIParent does arithmetic on them, where absent is an error
                // rather than a zero.
                {"GetRealNumRaidMembers",  lua_GetNumRaidMembers},
                {"GetRealNumPartyMembers", lua_GetNumPartyMembers},
                {"HasFullControl",      lua_HasFullControl},
                {"GetPetSpellBonusDamage", lua_GetPetSpellBonusDamage},
                {"RetrieveCorpse",      lua_RetrieveCorpse},
                {"Dismount",            lua_Dismount},
                {"StartAttack",         lua_StartAttack},
                {"AttackTarget",        lua_AttackTarget},
                {"StopAttack",          lua_StopAttack},
                {"UnitInParty",         lua_UnitInParty},
                {"UnitInRaid",          lua_UnitInRaid},
                {"UnitHasVehicleUI",    lua_UnitHasVehicleUI},
                // Which vehicle art a unit's frame should wear. Reached only
                // behind UnitHasVehicleUI, which answers false here because no
                // vehicle is modelled - so this is unreachable today and nil
                // is the honest answer for a unit that is not in one. It is
                // bound because leaving it out is the difference between the
                // party frames calling nothing this client lacks and calling
                // one thing it does.
                {"UnitVehicleSkin",     [](lua_State* L) -> int { return luaReturnNil(L); }},
                {"UnitInVehicle",       lua_UnitInVehicle},
                {"UnitControllingVehicle", lua_UnitControllingVehicle},
                {"UnitIsPossessed",     lua_UnitIsPossessed},
                {"UnitIsCharmed",       lua_UnitIsCharmed},
                {"UnitIsPVPSanctuary",  lua_UnitIsPVPSanctuary},
                {"UnitIsTalking",       lua_UnitIsTalking},
                {"UnitInBattleground",  lua_UnitInBattleground},
                {"UnitPlayerOrPetInParty", lua_UnitPlayerOrPetInParty},
                {"UnitPlayerOrPetInRaid",  lua_UnitPlayerOrPetInRaid},
                {"UnitCharacterPoints", lua_UnitCharacterPoints},
                {"PetHasActionBar",     lua_PetHasActionBar},
                {"PetCanBeDismissed",   lua_PetCanBeDismissed},
                {"PetCanBeAbandoned",   lua_PetCanBeAbandoned},
                {"GetRaidRosterInfo",   lua_GetRaidRosterInfo},
                {"GetThreatStatusColor", lua_GetThreatStatusColor},
                {"GetReadyCheckStatus", lua_GetReadyCheckStatus},
                {"RegisterUnitWatch",   lua_RegisterUnitWatch},
                {"UnregisterUnitWatch", lua_UnregisterUnitWatch},
                {"UnitIsUnit",          lua_UnitIsUnit},
                {"UnitIsFriend",        lua_UnitIsFriend},
                {"UnitIsEnemy",         lua_UnitIsEnemy},
                {"UnitCreatureType",    lua_UnitCreatureType},
                {"UnitClassification",  lua_UnitClassification},
                {"UnitReaction",        lua_UnitReaction},
                {"UnitIsConnected",     lua_UnitIsConnected},
                {"GetComboPoints",      lua_GetComboPoints},
                {"GetPlayerInfoByGUID",  lua_GetPlayerInfoByGUID},
                {"UnitXP",                  lua_UnitXP},
                {"UnitXPMax",               lua_UnitXPMax},
                {"GetXPExhaustion",         lua_GetXPExhaustion},
                {"GetTimeToWellRested",     lua_GetTimeToWellRested},
                {"UnitAttackPower",         lua_UnitAttackPower},
                {"UnitRangedAttackPower",   lua_UnitRangedAttackPower},
                {"UnitDefense",             lua_UnitDefense},
                {"UnitAttackSpeed",         lua_UnitAttackSpeed},
                {"UnitDamage",              lua_UnitDamage},
                {"UnitRangedDamage",        lua_UnitRangedDamage},
                {"UnitRangedAttack",        lua_UnitRangedAttack},
                {"UnitAttackBothHands",     lua_UnitAttackBothHands},
                {"GetManaRegen",            lua_GetManaRegen},
                {"GetMaxCombatRatingBonus", lua_GetMaxCombatRatingBonus},
                {"GetUnitMaxHealthModifier", lua_GetUnitMaxHealthModifier},
                {"GetInventoryItemCooldown", lua_GetInventoryItemCooldown},
                {"SetPortraitTexture",         lua_SetPortraitTexture},
                {"GetHairCustomization",       lua_GetHairCustomization},
                {"GetFacialHairCustomization", lua_GetFacialHairCustomization},
                {"CanAlterSkin",               lua_CanAlterSkin},
                {"GetBarberShopStyleInfo",     lua_GetBarberShopStyleInfo},
                {"SetNextBarberShopStyle",     lua_SetNextBarberShopStyle},
                {"GetBarberShopTotalCost",     lua_GetBarberShopTotalCost},
                {"BarberShopReset",            lua_BarberShopReset},
                {"CancelBarberShop",           lua_CancelBarberShop},
                // The Okay button, named as an OnClick attribute rather than
                // called from a script body - which is exactly why the
                // readiness report called this element finished while its one
                // committing action raised.
                {"ApplyBarberShopStyle", [](lua_State* L) -> int {
            if (auto* svc = getLuaServices(L); svc && svc->barberApply) svc->barberApply();
            return 0;
        }},
                // HasWandEquipped() - a wand in the ranged slot, which the
                // character sheet needs because a wand's damage is read
                // differently from a bow's: PaperDollFrame_SetRangedDamage
                // takes the plain average and skips the attack-power bonus a
                // physical ranged weapon gets. Answering no meant a wand user's
                // ranged damage was computed as though the wand were a bow.
                //
                // Weapon class 2, subclass 19, off the same table the client's
                // own subclass names come from.
                {"HasWandEquipped",         [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushboolean(L, 0); return 1; }
            const auto& sl = gh->getInventory().getEquipSlot(game::EquipSlot::RANGED);
            bool wand = false;
            if (!sl.empty()) {
                if (const auto* info = gh->getItemInfo(sl.item.itemId); info && info->valid) {
                    wand = (info->itemClass == 2 && info->subClass == 19);
                }
            }
            lua_pushboolean(L, wand);
            return 1;
        }},
                // UnitHasRelicSlot(unit) - the four classes whose ranged slot
                // holds a relic instead of a weapon: paladin librams, death
                // knight sigils, shaman totems and druid idols. Answering no
                // for all of them made the paperdoll label that slot "Ranged"
                // and read its stats as a ranged weapon's.
                {"UnitHasRelicSlot",        [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* uid = luaL_optstring(L, 1, "player");
            // Only the player's class is known well enough to answer this.
            if (!gh || std::string(uid) != "player") { lua_pushboolean(L, 0); return 1; }
            const uint8_t c = gh->getPlayerClass();
            lua_pushboolean(L, c == 2 || c == 6 || c == 7 || c == 11);
            return 1;
        }},
                // Whether the repair cursor is up. A flat false meant the
                // merchant's repair button re-armed on every click instead of
                // toggling, and neither the bag nor the paperdoll tooltip ever
                // showed an item's repair cost.
                {"InRepairMode", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const bool active = repairCursorUp() && gh && gh->isVendorWindowOpen();
            lua_pushboolean(L, active ? 1 : 0);
            return 1;
        }},
                // IsInventoryItemLocked(slot) - that slot's item is on the
                // cursor, so the paperdoll greys it while it is in the air.
                // Answering no meant a picked-up item stayed drawn in the slot
                // it had already left.
                //
                // It does show, despite SetDesaturated being a no-op here:
                // SetItemButtonDesaturated reads the return value as
                // "shaderSupported" and greys with SetVertexColor(0.5) when it
                // is falsy, which is the branch a no-op takes.
                {"IsInventoryItemLocked",   [](lua_State* L) -> int {
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0));
            lua_pushboolean(L, slot > 0 && cursorEquipSlot() == slot);
            return 1;
        }},
                // GetInventoryItemBroken(unit, slot) - worn out, so the
                // paperdoll draws that slot's icon red. The durability is
                // already tracked and already answered by
                // GetInventoryItemDurability; only this was left saying no.
                {"GetInventoryItemBroken",  [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int slotId = static_cast<int>(luaL_optnumber(L, 2, 0));
            if (!gh || slotId < 1 || slotId > 19) { lua_pushboolean(L, 0); return 1; }
            const auto& sl = gh->getInventory().getEquipSlot(
                static_cast<game::EquipSlot>(slotId - 1));
            lua_pushboolean(L, !sl.empty() && sl.item.maxDurability > 0 &&
                               sl.item.curDurability == 0);
            return 1;
        }},
                // CursorCanGoInSlot(slot) - whether what the cursor is holding
                // could be worn in that paperdoll slot, which is what makes the
                // slot light up while an item is being dragged. Answering no
                // for everything meant nothing ever lit up.
                //
                // Which slot of a pair, this does not decide: both rings and
                // both trinkets light up, as they do in WoW. That is a
                // different question from the one InventoryScreen answers when
                // it picks a slot to equip into, so this does not go looking
                // for that logic.
                {"CursorCanGoInSlot",       [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, -1));
            const uint32_t held = cursorItemId();
            if (!gh || slot < 0 || held == 0) { lua_pushboolean(L, 0); return 1; }
            const auto* info = gh->getItemInfo(held);
            if (!info || !info->valid) { lua_pushboolean(L, 0); return 1; }
            // Paperdoll slot ids are the EquipSlot enum plus one; 0 is CharacterAmmoSlot.
            using namespace game::InvType;
            bool fits = false;
            switch (info->inventoryType) {
                case AMMO:       fits = (slot == 0);  break;
                case HEAD:       fits = (slot == 1);  break;
                case NECK:       fits = (slot == 2);  break;
                case SHOULDERS:  fits = (slot == 3);  break;
                case SHIRT:      fits = (slot == 4);  break;
                case CHEST: case ROBE: fits = (slot == 5); break;
                case WAIST:      fits = (slot == 6);  break;
                case LEGS:       fits = (slot == 7);  break;
                case FEET:       fits = (slot == 8);  break;
                case WRISTS:     fits = (slot == 9);  break;
                case HANDS:      fits = (slot == 10); break;
                case FINGER:     fits = (slot == 11 || slot == 12); break;
                case TRINKET:    fits = (slot == 13 || slot == 14); break;
                case BACK:       fits = (slot == 15); break;
                // A one-hander goes in either hand; a main-hand-only weapon and
                // a two-hander only in the first.
                case ONE_HAND:   fits = (slot == 16 || slot == 17); break;
                case MAIN_HAND: case TWO_HAND: fits = (slot == 16); break;
                case SHIELD: case OFF_HAND: case HOLDABLE: fits = (slot == 17); break;
                case RANGED_BOW: case RANGED_GUN: case THROWN: fits = (slot == 18); break;
                case TABARD:     fits = (slot == 19); break;
                default:         fits = false; break;
            }
            lua_pushboolean(L, fits);
            return 1;
        }},
                // Zero rather than false: paperdollframe.lua asks
                // `IsTitleKnown(i) ~= 0`, and `false ~= 0` compares two
                // different types and is therefore true - so every title would
                // have counted as known. This matters live, not just in
                // theory: GetNumTitles answers 192, so the 1..GetNumTitles
                // loop does run and reads this on every title.
                // IsTitleKnown(bit) - the client tracks these already, as a
                // set of bits off the player's known-titles mask. Answering a
                // constant zero meant the paperdoll's title dropdown listed
                // nothing however many the character had earned.
                //
                // A number rather than a boolean, because paperdollframe.lua
                // asks `IsTitleKnown(i) ~= 0` and false compares unequal to
                // zero - which is the trap that made this a zero rather than a
                // false in the first place.
                // The pet tab of the character sheet, which is handed over -
                // PetPaperDollFrame_SetStats and PetExpBar_Update run whenever
                // it is shown, so with a pet out these raised on opening it.
                //
                // The two modifiers are multipliers, so one is the neutral
                // answer; zero would have read as a pet with no health at all.
                {"GetUnitHealthModifier",   [](lua_State* L) -> int {
            lua_pushnumber(L, 1.0); return 1; }},
                {"GetUnitPowerModifier",    [](lua_State* L) -> int {
            lua_pushnumber(L, 1.0); return 1; }},
                {"GetPetExperience", [](lua_State* L) -> int {
            // currXP, nextXP - off the pet unit's own fields, read where they
            // are kept. The copy the update path made missed the values the
            // pet's create block carried (it arrives before SMSG_PET_SPELLS
            // names the pet), so a called pet read 0, 0; native 2.4.3: 421,
            // 153600 for a level 62 wolf.
            lua_pushnumber(L, unitFieldWord(L, "pet", game::UF::UNIT_FIELD_PETEXPERIENCE).value_or(0));
            lua_pushnumber(L, unitFieldWord(L, "pet", game::UF::UNIT_FIELD_PETNEXTLEVELEXP).value_or(0));
            return 2;
        }},
                // GetCompanionCooldown(mode, index) → start, duration, enabled.
                //
                // A companion's cooldown is its summon spell's, the same
                // relationship GetTradeSkillCooldown reads for a recipe. The
                // comment that used to sit here said this client does not
                // enumerate companions, which stopped being true when
                // rebuildCompanions was written - GetCompanionInfo has listed
                // them, and CallCompanion below has summoned them, ever since.
                //
                // (start, duration), not (now, remaining): the cooldown frame
                // draws a sweep of `duration` beginning at `start`, so the
                // start is wound back by however much has already run.
                {"GetCompanionCooldown", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* kind = luaL_optstring(L, 1, "");
            const int index = static_cast<int>(luaL_optnumber(L, 2, 0));
            if (!gh || index < 1) {
                lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 1);
                return 3;
            }
            const auto& list = gh->getCompanions(std::string(kind) == "MOUNT");
            float left = 0.0f, total = 0.0f;
            if (index <= static_cast<int>(list.size())) {
                const uint32_t spellId = list[static_cast<size_t>(index) - 1].spellId;
                left = gh->getSpellCooldown(spellId);
                total = gh->getSpellCooldownTotal(spellId);
                if (total < left) total = left;
            }
            if (left <= 0.01f) {
                lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 1);
                return 3;
            }
            lua_pushnumber(L, luaGetTimeNow() - (total - left));
            lua_pushnumber(L, total);
            lua_pushnumber(L, 1);
            return 3;
        }},
                // Summoning a mount or a critter is casting its spell - there
                // is no separate companion message on the wire in 3.3.5.
                {"CallCompanion", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* kind = luaL_optstring(L, 1, "");
            const int index = static_cast<int>(luaL_optnumber(L, 2, 0));
            if (!gh || index < 1) return 0;
            const auto& list = gh->getCompanions(std::string(kind) == "MOUNT");
            if (index <= static_cast<int>(list.size())) {
                gh->castSpell(list[static_cast<size_t>(index) - 1].spellId, 0);
            }
            return 0;
        }},
                // Putting one away is cancelling its aura, which is the same
                // thing right-clicking the buff does.
                {"DismissCompanion", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* kind = luaL_optstring(L, 1, "");
            if (!gh) return 0;
            const auto& list = gh->getCompanions(std::string(kind) == "MOUNT");
            for (const auto& c : list) {
                for (const auto& a : gh->getPlayerAuras()) {
                    if (a.spellId != c.spellId) continue;
                    gh->cancelAura(c.spellId);
                    return 0;
                }
            }
            return 0;
        }},
                {"IsTitleKnown",            [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int bit = static_cast<int>(luaL_optnumber(L, 1, -1));
            const bool known = gh && bit >= 0 &&
                               gh->getKnownTitleBits().count(static_cast<uint32_t>(bit)) > 0;
            lua_pushnumber(L, known ? 1 : 0);
            return 1; }},
                {"GetCombatRatingBonus",    lua_GetCombatRatingBonus},
                {"GetCritChanceFromAgility", lua_GetCritChanceFromAgility},
                {"GetSpellCritChanceFromIntellect", lua_GetSpellCritChanceFromIntellect},
                // Three values - main hand, off hand, ranged - because the
                // character sheet reads the second and concatenates it. One
                // value left it nil, and the line that prints "expertise /
                // off-hand expertise" raised rather than printing.
                // GetExpertise() → expertise points, main hand and off hand.
                //
                // Two values, not three: the character sheet destructures
                // `local expertise, offhandExpertise = GetExpertise()` and
                // prints them either side of a slash when an off hand is being
                // swung. The third was never read, and both of the first two
                // were zero for everyone - the server sends them, in points,
                // and nothing here was reading the fields.
                {"GetExpertise", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getExpertise() : 0);
            lua_pushnumber(L, gh ? gh->getOffhandExpertise() : 0);
            return 2;
        }},
                // Two, for the same reason and under the same guard, four
                // lines below the call above: the character sheet formats the
                // off-hand percentage whenever an off-hand is equipped, and
                // format("%.2f", nil) raises. Fixing GetExpertise alone left
                // every dual-wielder's stat panel broken on the next line.
                // A point of expertise is a quarter of a percent off the
                // chance to be dodged or parried, which is the arithmetic the
                // sheet's tooltip line does not do for itself - it formats
                // whatever it is given with two decimal places and a % sign.
                {"GetExpertisePercent", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, (gh ? gh->getExpertise() : 0) * 0.25);
            lua_pushnumber(L, (gh ? gh->getOffhandExpertise() : 0) * 0.25);
            return 2;
        }},
                {"GetArmorPenetration",     lua_GetArmorPenetration},
                // Spell penetration and shield block value are summed from equipped-item
                // stat mods (ITEM_MOD_SPELL_PENETRATION, the shield's block value), not
                // any player field the server sends - the inventory does not yet total
                // item stat mods, so these stay a genuine zero rather than a stale stub.
                {"GetSpellPenetration", [](lua_State* L) -> int {
            // PLAYER_FIELD_MOD_TARGET_RESISTANCE, negated: 10 for a mage with
            // Arcane Subtlety, as native 2.4.3 answers.
            const auto field = game::fieldIndex(game::UF::PLAYER_FIELD_MOD_TARGET_RESISTANCE);
            auto* unit = resolveUnit(L, "player");
            const int32_t value = unit && field != 0xFFFF ? static_cast<int32_t>(unit->getField(field)) : 0;
            lua_pushnumber(L, -value);
            return 1;
        }},
                {"GetShieldBlock",          lua_GetShieldBlock},
                {"GetUnitHealthRegenRateFromSpirit", lua_GetUnitHealthRegenRateFromSpirit},
                {"GetUnitManaRegenRateFromSpirit",   lua_GetUnitManaRegenRateFromSpirit},
                {"GetWatchedFactionInfo",   lua_GetWatchedFactionInfo},
                {"GetNumBagSlots",          lua_GetNumBagSlots},
                {"GetMirrorTimerProgress",  lua_GetMirrorTimerProgress},
                {"GetRestState",            lua_GetRestState},
                {"HasFocus", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->hasFocus() ? 1 : 0);
            return 1;
        }},
    };
    for (const auto& [name, func] : api) {
        lua_pushcfunction(L, func);
        lua_setglobal(L, name);
    }
}

} // namespace wowee::addons
