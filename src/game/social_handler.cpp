#include "game/cast_result_text.hpp"
#include "game/reputation_standing.hpp"
#include <strings.h>
#include "game/group_defines.hpp"
#include "core/local_time.hpp"
#include "game/item_text.hpp"
#include "game/social_handler.hpp"
#include "addons/lua_api_registrations.hpp"
#include "ui/framexml_takeover.hpp"
#include "game/game_handler.hpp"
#include "game/chat_handler.hpp"
#include "game/game_utils.hpp"
#include "game/entity.hpp"
#include "game/packet_parsers.hpp"
#include "game/update_field_table.hpp"
#include "game/opcode_table.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/ui_sound_manager.hpp"
#include "network/world_socket.hpp"
#include "rendering/renderer.hpp"
#include "core/logger.hpp"
#include "core/application.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>
#include <vector>

namespace {
const std::pair<uint32_t, const char*> kBgNames[] = {
    {1,"Alterac Valley"},{2,"Warsong Gulch"},{3,"Arathi Basin"},
    {4,"Nagrand Arena"},{5,"Blade's Edge Arena"},{6,"All Arenas"},
    {7,"Eye of the Storm"},{8,"Ruins of Lordaeron"},{9,"Strand of the Ancients"},
    {10,"Dalaran Sewers"},{11,"Ring of Valor"},{30,"Isle of Conquest"},{32,"Random Battleground"},
};
}  // namespace

namespace wowee {
namespace game {

namespace {

std::filesystem::path guildNameCachePath() {
#ifdef _WIN32
    if (const char* appData = std::getenv("APPDATA")) {
        return std::filesystem::path(appData) / "wowee" / "guild_names.tsv";
    }
#else
    if (const char* home = std::getenv("HOME")) {
        return std::filesystem::path(home) / ".wowee" / "guild_names.tsv";
    }
#endif
    return std::filesystem::path("guild_names.tsv");
}

} // namespace




// LFG join result codes from LFGJoinResult enum (WotLK 3.3.5a).
// Case 0 = success (no error message needed), returns nullptr so the caller
// knows not to display an error string.
// A uint32 on the wire, so a uint32 here - narrowing it to a byte would
// wrap a large value into a case that means something else.
static const char* lfgJoinResultString(uint32_t result) {
    switch (result) {
        case 0:  return nullptr;  // LFG_JOIN_OK
        case 1:  return "Role check failed.";
        case 2:  return "No LFG slots available for your group.";
        case 3:  return "No LFG object found.";
        case 4:  return "No slots available (player).";
        case 5:  return "No slots available (party).";
        case 6:  return "Dungeon requirements not met by all members.";
        case 7:  return "Party members are from different realms.";
        case 8:  return "Not all members are present.";
        case 9:  return "Get info timeout.";
        case 10: return "Invalid dungeon slot.";
        case 11: return "You are marked as a deserter.";
        case 12: return "A party member is marked as a deserter.";
        case 13: return "You are on a random dungeon cooldown.";
        case 14: return "A party member is on a random dungeon cooldown.";
        case 15: return "Cannot join dungeon finder.";  // LFG_JOIN_INTERNAL_ERROR
        case 16: return "No spec/role available.";
        default: return "Cannot join dungeon finder.";
    }
}


static const char* lfgTeleportDeniedString(uint32_t reason) {
    switch (reason) {
        case 0:  return "You are not in a LFG group.";
        case 1:  return "You are not in the dungeon.";
        case 2:  return "You have a summon pending.";
        case 3:  return "You are dead.";
        case 4:  return "You have Deserter.";
        case 5:  return "You do not meet the requirements.";
        default: return "Teleport to dungeon denied.";
    }
}

static bool parseInspectEquipmentPayload(network::Packet& packet,
                                         uint64_t& outGuid,
                                         std::array<uint32_t, 19>& outItems,
                                         std::array<uint16_t, 19>& outEnchants) {
    const size_t start = packet.getReadPos();
    constexpr size_t kGearBytes = 19 * sizeof(uint32_t);
    constexpr uint32_t kEquipmentSlotMask = (1u << 19) - 1u;

    auto reset = [&]() {
        packet.setReadPos(start);
        outGuid = 0;
        outItems.fill(0);
        outEnchants.fill(0);
    };

    auto countSlots = [](uint32_t mask) {
        int count = 0;
        for (int slot = 0; slot < 19; ++slot) {
            if (mask & (1u << slot)) ++count;
        }
        return count;
    };

    auto parseMaskedItems = [&](const char* guidEncoding) -> bool {
        if (!packet.hasRemaining(sizeof(uint32_t))) return false;
        const uint32_t slotMask = packet.readUInt32();
        if ((slotMask & ~kEquipmentSlotMask) != 0) return false;

        const int slotCount = countSlots(slotMask);
        if (slotCount <= 0) return false;

        const size_t remaining = packet.getRemainingSize();
        const size_t candidateRecordSizes[] = {24, 20, 16, 12, 8, 4};
        size_t recordSize = 0;
        for (size_t candidate : candidateRecordSizes) {
            if (remaining == static_cast<size_t>(slotCount) * candidate) {
                recordSize = candidate;
                break;
            }
        }
        if (recordSize == 0) {
            // Some cores append a tiny trailer. Prefer the largest plausible
            // record that fits cleanly, but do not consume packets that are
            // clearly not the masked inspect format.
            for (size_t candidate : candidateRecordSizes) {
                const size_t needed = static_cast<size_t>(slotCount) * candidate;
                if (remaining >= needed && remaining - needed <= 8) {
                    recordSize = candidate;
                    break;
                }
            }
        }
        if (recordSize < sizeof(uint32_t)) return false;

        int nonZero = 0;
        for (int slot = 0; slot < 19; ++slot) {
            if ((slotMask & (1u << slot)) == 0) continue;
            if (!packet.hasRemaining(recordSize)) return false;

            const size_t recordStart = packet.getReadPos();
            const uint32_t itemEntry = packet.readUInt32();
            uint16_t enchantId = 0;
            if (recordSize >= sizeof(uint32_t) + sizeof(uint16_t) &&
                packet.hasRemaining(sizeof(uint16_t))) {
                enchantId = packet.readUInt16();
            }
            packet.setReadPos(recordStart + recordSize);

            outItems[slot] = itemEntry;
            outEnchants[slot] = enchantId;
            if (itemEntry != 0) ++nonZero;
        }

        if (nonZero == 0) return false;
        LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE masked gear: guidEncoding=", guidEncoding,
                 " mask=0x", std::hex, slotMask, std::dec,
                 " slots=", slotCount, " recordSize=", recordSize,
                 " nonZero=", nonZero);
        return true;
    };

    auto readItems = [&]() -> bool {
        for (uint32_t& item : outItems) {
            if (!packet.hasRemaining(sizeof(uint32_t))) return false;
            item = packet.readUInt32();
        }
        return true;
    };

    reset();
    if (packet.hasRemaining(sizeof(uint64_t))) {
        outGuid = packet.readUInt64();
        if (outGuid != 0 && parseMaskedItems("uint64")) {
            return true;
        }
    }

    reset();
    if (packet.hasFullPackedGuid()) {
        outGuid = packet.readPackedGuid();
        if (outGuid != 0 && parseMaskedItems("packed")) {
            return true;
        }
    }

    reset();
    if (packet.getRemainingSize() >= sizeof(uint64_t) + kGearBytes) {
        outGuid = packet.readUInt64();
        if (outGuid != 0 && readItems()) {
            LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE flat gear: guidEncoding=uint64 slots=19");
            return true;
        }
    }

    reset();
    if (packet.hasFullPackedGuid()) {
        outGuid = packet.readPackedGuid();
        if (outGuid != 0 && packet.getRemainingSize() >= kGearBytes && readItems()) {
            LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE flat gear: guidEncoding=packed slots=19");
            return true;
        }
    }

    reset();
    return false;
}

static bool isTbcInspectTalentBitSet(const std::vector<uint8_t>& bitfield, uint32_t bitIndex) {
    const uint32_t slot = bitIndex / 7u;
    const uint32_t offset = bitIndex % 7u;
    return slot < bitfield.size() && (bitfield[slot] & (1u << offset)) != 0;
}

static bool decodeTbcInspectTalentBitfield(GameHandler& owner,
                                           uint8_t classId,
                                           const std::vector<uint8_t>& bitfield,
                                           std::array<uint32_t, 3>& outTreePoints,
                                           uint32_t& outSpentTalents) {
    outTreePoints.fill(0);
    outSpentTalents = 0;
    if (classId == 0 || bitfield.empty()) return false;

    owner.loadTalentDbc();

    const uint32_t classMask = 1u << (classId - 1u);
    std::vector<const TalentTabEntry*> classTabs;
    for (const auto& [tabId, tab] : owner.getAllTalentTabs()) {
        if (tab.classMask & classMask) {
            classTabs.push_back(&tab);
        }
    }
    std::sort(classTabs.begin(), classTabs.end(),
              [](const auto* a, const auto* b) { return a->orderIndex < b->orderIndex; });
    if (classTabs.empty()) return false;

    uint32_t tabBitStart = 0;
    for (size_t tabIndex = 0; tabIndex < classTabs.size() && tabIndex < outTreePoints.size(); ++tabIndex) {
        std::vector<const TalentEntry*> talents;
        for (const auto& [talentId, talent] : owner.getAllTalents()) {
            if (talent.tabId == classTabs[tabIndex]->tabId && talent.maxRank > 0) {
                talents.push_back(&talent);
            }
        }
        std::sort(talents.begin(), talents.end(), [](const auto* a, const auto* b) {
            if (a->row != b->row) return a->row < b->row;
            if (a->column != b->column) return a->column < b->column;
            return a->talentId < b->talentId;
        });

        uint32_t tabBits = 0;
        for (const auto* talent : talents) {
            uint8_t rank = 0;
            for (uint8_t r = 1; r <= talent->maxRank; ++r) {
                if (isTbcInspectTalentBitSet(bitfield, tabBitStart + tabBits + (r - 1u))) {
                    rank = r;
                }
            }
            outTreePoints[tabIndex] += rank;
            outSpentTalents += rank;
            tabBits += talent->maxRank;
        }
        tabBitStart += tabBits;
    }

    return true;
}

static bool parseTbcInspectTalentPayload(network::Packet& packet,
                                         GameHandler& owner,
                                         uint8_t classId,
                                         uint32_t& outUnspentTalents,
                                         uint32_t& outSpentTalents,
                                         std::array<uint32_t, 3>& outTreePoints,
                                         bool& outHasTreePoints) {
    const size_t start = packet.getReadPos();
    outUnspentTalents = 0;
    outSpentTalents = 0;
    outTreePoints.fill(0);
    outHasTreePoints = false;

    const size_t payloadSize = packet.getRemainingSize();
    if (payloadSize < sizeof(uint32_t)) {
        packet.setReadPos(start);
        return false;
    }

    auto parseTalentRecords = [](network::Packet& p, size_t count) {
        uint32_t spent = 0;
        for (size_t i = 0; i < count; ++i) {
            const uint32_t talentId = p.readUInt32();
            const uint8_t rank = p.readUInt8();
            if (talentId == 0) continue;
            spent += static_cast<uint32_t>(rank) + 1u;
        }
        return spent;
    };

    const uint32_t firstValue = packet.readUInt32();

    // TBC/CMaNGOS sends SMSG_INSPECT_TALENT as:
    //   uint32 byteCount, byte[byteCount] compact talent bitfield.
    // Older attempts treated byteCount (0x3d) as talent points; keep the
    // fallback list-style parser below for other 2.x cores, but prefer this
    // server-authored bitfield when the size lines up exactly.
    if (firstValue > 0 && firstValue <= 256 && packet.getRemainingSize() == firstValue) {
        std::vector<uint8_t> bitfield;
        bitfield.reserve(firstValue);
        for (uint32_t i = 0; i < firstValue; ++i) {
            bitfield.push_back(packet.readUInt8());
        }

        outHasTreePoints = decodeTbcInspectTalentBitfield(owner, classId, bitfield, outTreePoints, outSpentTalents);
        if (!outHasTreePoints) {
            outSpentTalents = 0;
        }
        LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed cmangos bitfield bytes=", firstValue,
                 " spent=", outSpentTalents,
                 " trees=", outTreePoints[0], "/", outTreePoints[1], "/", outTreePoints[2],
                 " class=", static_cast<int>(classId),
                 " decoded=", (outHasTreePoints ? "yes" : "no"),
                 " trailingBytes=", packet.getRemainingSize());
        return true;
    }

    // The regular talents-info packet uses uint32 unspent + uint8 count.
    // Accept that shape too so different 2.x cores still render something useful.
    if (packet.hasRemaining(1)) {
        const uint8_t nextByte = packet.readUInt8();
        const size_t afterHeaderBytes = packet.getRemainingSize();

        if (afterHeaderBytes > 0 && (afterHeaderBytes % 5u) == 0u) {
            const size_t recordCount = afterHeaderBytes / 5u;
            const uint32_t rankSpent = parseTalentRecords(packet, recordCount);
            outUnspentTalents = 0;
            outSpentTalents = firstValue != 0 ? firstValue : rankSpent;
            LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed cmangos talents records=", recordCount,
                     " spent=", outSpentTalents, " rankSpent=", rankSpent,
                     " unk=", static_cast<int>(nextByte),
                     " trailingBytes=", packet.getRemainingSize());
            return true;
        }

        const uint8_t talentCount = nextByte;
        if (packet.hasRemaining(static_cast<size_t>(talentCount) * 5u)) {
            const uint32_t spentTalents = parseTalentRecords(packet, talentCount);
            outUnspentTalents = firstValue;
            outSpentTalents = spentTalents;
            LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed talents count=", static_cast<int>(talentCount),
                     " spent=", spentTalents, " unspent=", firstValue,
                     " trailingBytes=", packet.getRemainingSize());
            return true;
        }
    }

    if ((payloadSize % 5u) == 0u) {
        packet.setReadPos(start);
        const size_t recordCount = payloadSize / 5u;
        outSpentTalents = parseTalentRecords(packet, recordCount);
        LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed bare talents records=", recordCount,
                 " spent=", outSpentTalents,
                 " trailingBytes=", packet.getRemainingSize());
        return true;
    }

    packet.setReadPos(start);
    return false;
}

static const std::string kEmptyString;

SocialHandler::SocialHandler(GameHandler& owner)
    : owner_(owner) {
    loadGuildNameCache();
}

void SocialHandler::loadGuildNameCache() {
    std::ifstream in(guildNameCachePath());
    if (!in.is_open()) return;

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto separator = line.find('\t');
        if (separator == std::string::npos) continue;

        try {
            const uint32_t guildId = static_cast<uint32_t>(std::stoul(line.substr(0, separator)));
            std::string guildName = line.substr(separator + 1);
            if (guildId != 0 && !guildName.empty()) {
                guildNameCache_[guildId] = std::move(guildName);
            }
        } catch (...) {
            // Ignore stale or hand-edited cache lines.
        }
    }
}

void SocialHandler::saveGuildNameCache() const {
    const std::filesystem::path path = guildNameCachePath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    std::ofstream out(path);
    if (!out.is_open()) {
        LOG_WARNING("Could not save guild name cache to ", path.string());
        return;
    }

    for (const auto& [guildId, guildName] : guildNameCache_) {
        if (guildId != 0 && !guildName.empty()) {
            out << guildId << '\t' << guildName << '\n';
        }
    }
}

void SocialHandler::rememberGuildName(uint32_t guildId, const std::string& guildName) {
    if (guildId == 0 || guildName.empty()) return;

    auto it = guildNameCache_.find(guildId);
    if (it != guildNameCache_.end() && it->second == guildName) return;

    guildNameCache_[guildId] = guildName;
    saveGuildNameCache();
}

// ============================================================
// registerOpcodes
// ============================================================

void SocialHandler::registerOpcodes(DispatchTable& table) {
    // ---- Player info queries / social ----
    table[Opcode::SMSG_QUERY_TIME_RESPONSE] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleQueryTimeResponse(packet);
    };
    table[Opcode::SMSG_PLAYED_TIME] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handlePlayedTime(packet);
    };
    table[Opcode::SMSG_WHO] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleWho(packet);
    };
    table[Opcode::SMSG_WHOIS] = [this](network::Packet& packet) {
        if (packet.getReadPos() < packet.getSize()) {
            std::string whoisText = packet.readString();
            if (!whoisText.empty()) {
                std::string line;
                for (char c : whoisText) {
                    if (c == '\n') { if (!line.empty()) owner_.addSystemChatMessage("[Whois] " + line); line.clear(); }
                    else line += c;
                }
                if (!line.empty()) owner_.addSystemChatMessage("[Whois] " + line);
                LOG_INFO("SMSG_WHOIS: ", whoisText);
            }
        }
    };
    table[Opcode::SMSG_FRIEND_STATUS] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleFriendStatus(packet);
    };
    table[Opcode::SMSG_CONTACT_LIST] = [this](network::Packet& packet) { handleContactList(packet); };
    table[Opcode::SMSG_FRIEND_LIST] = [this](network::Packet& packet) { handleFriendList(packet); };
    table[Opcode::SMSG_IGNORE_LIST] = [this](network::Packet& packet) {
        // Format: uint8 count + count × uint64 guid (no name strings in packet).
        // Names are resolved via SMSG_NAME_QUERY_RESPONSE after the list arrives.
        if (!packet.hasRemaining(1)) return;
        uint8_t ignCount = packet.readUInt8();
        owner_.ignoreListGuidsRef().clear();
        for (uint8_t i = 0; i < ignCount; ++i) {
            if (!packet.hasRemaining(8)) break;
            uint64_t ignGuid = packet.readUInt64();
            if (ignGuid != 0) {
                owner_.ignoreListGuidsRef().insert(ignGuid);
                // Query name so UI can display it later
                owner_.queryPlayerName(ignGuid);
            }
        }
        LOG_DEBUG("SMSG_IGNORE_LIST: loaded ", (int)ignCount, " ignored players");
    };
    table[Opcode::MSG_RANDOM_ROLL] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleRandomRoll(packet);
    };

    // ---- Logout ----
    table[Opcode::SMSG_LOGOUT_RESPONSE] = [this](network::Packet& packet) { handleLogoutResponse(packet); };
    table[Opcode::SMSG_LOGOUT_COMPLETE] = [this](network::Packet& packet) { handleLogoutComplete(packet); };

    // ---- Inspect ----
    table[Opcode::SMSG_INSPECT_TALENT] = [this](network::Packet& packet) { handleInspectResults(packet); };
    // The honour tab's own answer, on the same opcode it was asked with.
    // AzerothCore replies with the target's guid, the honour byte, the packed
    // kill counter and three totals - MiscHandler.cpp, HandleInspectHonorStats.
    table[Opcode::MSG_INSPECT_HONOR_STATS] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8 + 1 + 16)) return;
        const uint64_t guid = packet.readUInt64();
        // Only for whoever is being inspected. The window reads one result and
        // a stale answer for someone else would be attributed to them.
        if (inspectResult_.guid != 0 && guid != inspectResult_.guid) return;
        inspectResult_.honorRank = packet.readUInt8();
        // One field holds both days: PAIR32_LOPART is today and the high half
        // is yesterday, which is how the server rolls the counter over -
        // MAKE_PAIR32(0, kills_today) at midnight.
        const uint32_t kills = packet.readUInt32();
        inspectResult_.honorTodayKills     = kills & 0xFFFFu;
        inspectResult_.honorYesterdayKills = kills >> 16;
        inspectResult_.honorTodayContribution     = packet.readUInt32();
        inspectResult_.honorYesterdayContribution = packet.readUInt32();
        inspectResult_.honorLifetimeKills         = packet.readUInt32();
        inspectResult_.hasHonorData = true;
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("INSPECT_HONOR_UPDATE", {});
    };
    table[Opcode::SMSG_INSPECT_RESULTS_UPDATE] = [this](network::Packet& packet) { handleInspectResults(packet); };

    // ---- Group ----
    table[Opcode::SMSG_GROUP_INVITE] = [this](network::Packet& packet) { handleGroupInvite(packet); };
    table[Opcode::SMSG_GROUP_DECLINE] = [this](network::Packet& packet) { handleGroupDecline(packet); };
    table[Opcode::SMSG_GROUP_LIST] = [this](network::Packet& packet) { handleGroupList(packet); };
    table[Opcode::SMSG_GROUP_DESTROYED] = [this](network::Packet& /*packet*/) {
        partyData.members.clear();
        partyData.memberCount = 0;
        partyData.leaderGuid = 0;
        owner_.systemGlobal("ERR_GROUP_DISBANDED");
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("GROUP_ROSTER_UPDATE", {});
            owner_.addonEventCallbackRef()("PARTY_MEMBERS_CHANGED", {});
        }
    };
    // No line: TBC's GlobalStrings has none for a withdrawn invitation.
    table[Opcode::SMSG_GROUP_CANCEL] = [this](network::Packet& /*packet*/) {
        pendingGroupInvite = false;
    };
    table[Opcode::SMSG_GROUP_UNINVITE] = [this](network::Packet& packet) { handleGroupUninvite(packet); };
    table[Opcode::SMSG_PARTY_COMMAND_RESULT] = [this](network::Packet& packet) { handlePartyCommandResult(packet); };
    table[Opcode::SMSG_PARTY_MEMBER_STATS] = [this](network::Packet& packet) { handlePartyMemberStats(packet, false); };
    table[Opcode::SMSG_PARTY_MEMBER_STATS_FULL] = [this](network::Packet& packet) { handlePartyMemberStats(packet, true); };

    // ---- Ready check ----
    // As 2.4.3 runs it (pair 5, _experiments/20261119T094500Z.readycheck_audit):
    // CMaNGOS broadcasts the asker's guid to the whole group, relays answers
    // to the leader and assistants only, and relays MSG_RAID_READY_CHECK_FINISHED
    // from the asker. The leader and assistants keep a status per member - the
    // asker "ready", everyone else "waiting" - and stop the check when nobody
    // is waiting or thirty seconds are up. Only the asker prints the result
    // and sends the finish; members print nothing after the opening line.
    table[Opcode::MSG_RAID_READY_CHECK] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8)) {
            LOG_WARNING("MSG_RAID_READY_CHECK without the asker's guid, ", packet.getSize(), " bytes");
            packet.skipAll();
            return;
        }
        const uint64_t initiator = packet.readUInt64();
        const uint64_t self = owner_.getPlayerGuid();
        readyCheckInitiator_ = initiator;
        readyCheckDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        readyCheckRunning_ = true;
        readyCheckStatuses_.clear();
        constexpr uint8_t kMemberFlagAssistant = 0x01;
        const bool keepsAnswers = partyData.leaderGuid == self ||
            (groupIsRaid(partyData.groupType) && (partyData.flags & kMemberFlagAssistant));
        if (keepsAnswers) {
            auto initial = [&](uint64_t guid) {
                return guid == initiator ? ReadyCheckStatus::Ready : ReadyCheckStatus::Waiting;
            };
            for (const auto& m : partyData.members)
                if (m.guid != self) readyCheckStatuses_.emplace_back(m.guid, initial(m.guid));
            readyCheckStatuses_.emplace_back(self, initial(self));
        }
        const std::string name = groupMemberName(initiator);
        if (name.empty()) LOG_WARNING("Ready check asker ", initiator, " is not in the group roster");
        if (initiator == self) owner_.systemGlobal("READY_CHECK_START");
        else owner_.systemGlobal("ERR_RAID_LEADER_READY_CHECK_START_S", {name});
        owner_.fireAddonEvent("READY_CHECK", {name, std::to_string(readyCheckTimeLeft())});
    };
    table[Opcode::MSG_RAID_READY_CHECK_CONFIRM] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(9)) {
            LOG_WARNING("MSG_RAID_READY_CHECK_CONFIRM of ", packet.getSize(), " bytes");
            packet.skipAll();
            return;
        }
        const uint64_t guid = packet.readUInt64();
        const bool ready = packet.readUInt8() != 0;
        const uint64_t self = owner_.getPlayerGuid();
        const bool mine = readyCheckInitiator_ == self && !readyCheckStatuses_.empty();
        for (auto& [member, status] : readyCheckStatuses_)
            if (member == guid) status = ready ? ReadyCheckStatus::Ready : ReadyCheckStatus::NotReady;
        // Before the event, as native prints it.
        if (mine && !ready) owner_.systemGlobal("RAID_MEMBER_NOT_READY", {groupMemberName(guid)});
        // The member's number in the raid (raidN), or in the party (partyN).
        int index = 0;
        if (groupIsRaid(partyData.groupType)) {
            index = raidRosterIndex(partyData, self, guid);
        } else {
            int n = 0;
            for (const auto& m : partyData.members) {
                if (m.guid == self) continue;
                ++n;
                if (m.guid == guid) { index = n; break; }
            }
        }
        owner_.fireAddonEvent("READY_CHECK_CONFIRM", {std::to_string(index), ready ? "1" : "0"});
        if (readyCheckStatuses_.empty()) return;
        const bool waiting = std::any_of(readyCheckStatuses_.begin(), readyCheckStatuses_.end(),
            [](const auto& entry) { return entry.second == ReadyCheckStatus::Waiting; });
        if (waiting) return;
        if (mine) {
            const bool allReady = std::all_of(readyCheckStatuses_.begin(), readyCheckStatuses_.end(),
                [](const auto& entry) { return entry.second == ReadyCheckStatus::Ready; });
            owner_.systemGlobal(allReady ? "READY_CHECK_ALL_READY" : "READY_CHECK_FINISHED");
            if (owner_.getSocket()) owner_.getSocket()->send(network::Packet(wireOpcode(Opcode::MSG_RAID_READY_CHECK_FINISHED)));
        }
        resetReadyCheck();
    };
    table[Opcode::MSG_RAID_READY_CHECK_FINISHED] = [this](network::Packet& /*packet*/) {
        // A member's timer goes on running to its end (native GetReadyCheckTimeLeft).
        if (!readyCheckStatuses_.empty()) resetReadyCheck();
        owner_.fireAddonEvent("READY_CHECK_FINISHED", {});
    };
    table[Opcode::SMSG_RAID_INSTANCE_INFO] = [this](network::Packet& packet) { handleRaidInstanceInfo(packet); };

    // ---- Duels ----
    table[Opcode::SMSG_DUEL_REQUESTED] = [this](network::Packet& packet) { handleDuelRequested(packet); };
    table[Opcode::SMSG_DUEL_COMPLETE] = [this](network::Packet& packet) { handleDuelComplete(packet); };
    table[Opcode::SMSG_DUEL_WINNER] = [this](network::Packet& packet) { handleDuelWinner(packet); };
    table[Opcode::SMSG_DUEL_OUTOFBOUNDS] = [this](network::Packet& /*packet*/) {
        // No line of its own: UIParent shows the DUEL_OUTOFBOUNDS countdown
        // popup. The interface runs the ten-second countdown to a forfeit off this
        // pair; the message alone says it once and never counts.
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_OUTOFBOUNDS", {});
    };
    table[Opcode::SMSG_DUEL_INBOUNDS] = [this](network::Packet& /*packet*/) {
        // Stops that countdown. Handled as a no-op before, so a duellist who
        // stepped back inside kept a timer that was no longer true.
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_INBOUNDS", {});
    };
    table[Opcode::SMSG_DUEL_COUNTDOWN] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t ms = packet.readUInt32();
            if (ms == 0 || ms > 30000) ms = 3000;
            if (owner_.addonEventCallbackRef()) {
                owner_.addonEventCallbackRef()("WOWEE_DUEL_COUNTDOWN", {std::to_string(ms)});
            }
        }
    };
    table[Opcode::SMSG_PARTYKILLLOG] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(16)) return;
        uint64_t killerGuid = packet.readUInt64();
        uint64_t victimGuid = packet.readUInt64();
        auto nameFor = [this](uint64_t g) -> std::string {
            auto nit = owner_.getPlayerNameCache().find(g);
            if (nit != owner_.getPlayerNameCache().end()) return nit->second;
            auto ent = owner_.getEntityManager().getEntity(g);
            if (ent && (ent->getType() == game::ObjectType::UNIT ||
                        ent->getType() == game::ObjectType::PLAYER))
                return std::static_pointer_cast<game::Unit>(ent)->getName();
            return {};
        };
        // Combat log material, never a system chat line: TBC GlobalStrings
        // has no "%s killed %s." line.
        LOG_DEBUG("SMSG_PARTYKILLLOG: ", nameFor(killerGuid), " killed ", nameFor(victimGuid));
    };

    // ---- Guild ----
    table[Opcode::SMSG_GUILD_INFO] = [this](network::Packet& packet) { handleGuildInfo(packet); };
    table[Opcode::SMSG_GUILD_ROSTER] = [this](network::Packet& packet) { handleGuildRoster(packet); };
    table[Opcode::SMSG_GUILD_QUERY_RESPONSE] = [this](network::Packet& packet) { handleGuildQueryResponse(packet); };
    table[Opcode::SMSG_GUILD_EVENT] = [this](network::Packet& packet) { handleGuildEvent(packet); };
    table[Opcode::SMSG_GUILD_INVITE] = [this](network::Packet& packet) { handleGuildInvite(packet); };
    table[Opcode::SMSG_GUILD_COMMAND_RESULT] = [this](network::Packet& packet) { handleGuildCommandResult(packet); };
    table[Opcode::SMSG_PETITION_SHOWLIST] = [this](network::Packet& packet) { handlePetitionShowlist(packet); };
    table[Opcode::SMSG_TURN_IN_PETITION_RESULTS] = [this](network::Packet& packet) { handleTurnInPetitionResults(packet); };
    table[Opcode::SMSG_OFFER_PETITION_ERROR] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t err = packet.readUInt32();
            if (err == 1) owner_.addSystemChatMessage("Player is already in a guild.");
            else if (err == 2) owner_.addSystemChatMessage("Player already has a petition.");
            else owner_.raiseUiError("Cannot offer petition to that player.");
        }
    };
    table[Opcode::MSG_GUILD_EVENT_LOG_QUERY] = [this](network::Packet& packet) { handleGuildEventLog(packet); };
    table[Opcode::MSG_GUILD_BANK_LOG_QUERY] = [this](network::Packet& packet) { handleGuildBankLog(packet); };
    table[Opcode::SMSG_PETITION_QUERY_RESPONSE] = [this](network::Packet& packet) { handlePetitionQueryResponse(packet); };
    table[Opcode::SMSG_PETITION_SHOW_SIGNATURES] = [this](network::Packet& packet) { handlePetitionShowSignatures(packet); };
    table[Opcode::SMSG_PETITION_SIGN_RESULTS] = [this](network::Packet& packet) { handlePetitionSignResults(packet); };
    table[Opcode::MSG_PETITION_DECLINE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8)) {
            LOG_ERROR("Truncated MSG_PETITION_DECLINE");
            return;
        }
        const uint64_t declinerGuid = packet.readUInt64();
        const std::string& who = owner_.lookupName(declinerGuid);
        if (!who.empty()) {
            owner_.systemGlobal("ERR_PETITION_DECLINED_S", {who});
        } else {
            owner_.queryPlayerName(declinerGuid);
            owner_.systemGlobal("ERR_PETITION_DECLINED_S", {"Unknown"});
        }
    };
    table[Opcode::MSG_TABARDVENDOR_ACTIVATE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8)) {
            LOG_ERROR("Truncated MSG_TABARDVENDOR_ACTIVATE");
            return;
        }
        tabardVendorGuid_ = packet.readUInt64();
        tabardDesignerOpen_ = true;
        tabardSavePending_ = false;
        if (owner_.isGossipWindowOpen()) {
            owner_.closeGossip();
        }
        LOG_INFO("MSG_TABARDVENDOR_ACTIVATE: vendor=0x", std::hex, tabardVendorGuid_, std::dec);
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("OPEN_TABARD_FRAME", {});
        }
    };
    table[Opcode::MSG_SAVE_GUILD_EMBLEM] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) {
            LOG_ERROR("Truncated MSG_SAVE_GUILD_EMBLEM");
            return;
        }
        const uint32_t result = packet.readUInt32();
        tabardSavePending_ = false;
        switch (result) {
            case 0:
                owner_.systemGlobal("ERR_GUILDEMBLEM_SUCCESS");
                closeTabardCreation();
                break;
            case 1: owner_.errorGlobal("ERR_GUILDEMBLEM_INVALID_TABARD_COLORS"); break;
            case 2: owner_.errorGlobal("ERR_GUILDEMBLEM_NOGUILD"); break;
            case 3: owner_.errorGlobal("ERR_GUILDEMBLEM_NOTGUILDMASTER"); break;
            case 4: owner_.errorGlobal("ERR_GUILDEMBLEM_NOTENOUGHMONEY"); break;
            case 5: owner_.errorGlobal("ERR_GUILDEMBLEM_INVALIDVENDOR"); break;
            default: LOG_WARNING("MSG_SAVE_GUILD_EMBLEM: unknown result ", result); break;
        }
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("TABARD_CANSAVE_CHANGED", {});
        }
    };
    table[Opcode::MSG_PETITION_RENAME] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(9)) {
            LOG_ERROR("Truncated MSG_PETITION_RENAME");
            return;
        }
        const uint64_t guid = packet.readUInt64();
        const std::string name = packet.readString();
        auto& item = petitionItems_[static_cast<uint32_t>(guid)];
        item.petitionGuid = guid;
        item.guildName = name;
        if (petitionInfo_.petitionGuid == guid) {
            petitionInfo_.guildName = name;
            if (petitionInfo_.showUI && owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("PETITION_SHOW", {});
        }
    };

    // ---- Battlefield / BG ----
    table[Opcode::SMSG_BATTLEFIELD_STATUS] = [this](network::Packet& packet) { handleBattlefieldStatus(packet); };
    table[Opcode::SMSG_BATTLEFIELD_LIST] = [this](network::Packet& packet) { handleBattlefieldList(packet); };
    table[Opcode::SMSG_BATTLEFIELD_PORT_DENIED] = [this](network::Packet& /*packet*/) {
        // No GlobalStrings line in TBC; CMaNGOS TBC never sends it.
        LOG_WARNING("SMSG_BATTLEFIELD_PORT_DENIED");
    };
    table[Opcode::MSG_BATTLEGROUND_PLAYER_POSITIONS] = [this](network::Packet& packet) {
        bgPlayerPositions_.clear();
        for (int grp = 0; grp < 2; ++grp) {
            if (!packet.hasRemaining(4)) break;
            uint32_t count = packet.readUInt32();
            for (uint32_t i = 0; i < count && packet.getRemainingSize() >= 16; ++i) {
                BgPlayerPosition pos;
                pos.guid = packet.readUInt64();
                pos.wowX = packet.readFloat();
                pos.wowY = packet.readFloat();
                pos.group = grp;
                bgPlayerPositions_.push_back(pos);
            }
        }
    };
    table[Opcode::SMSG_REMOVED_FROM_PVP_QUEUE] = [this](network::Packet& /*packet*/) {
        LOG_WARNING("SMSG_REMOVED_FROM_PVP_QUEUE");  // no TBC GlobalStrings line
    };
    // The answer to a join, and most often a refusal. A positive value is the
    // battleground joined; the negative ones are the reasons a queue was
    // refused. It was read as "joined" whatever it said, so a Deserter or a
    // third queue was reported as success and nothing appeared on the minimap.
    table[Opcode::SMSG_GROUP_JOINED_BATTLEGROUND] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        const int32_t result = static_cast<int32_t>(packet.readUInt32());
        // TBC: CMaNGOS BattleGroundGroupJoinStatus, each its GlobalStrings
        // line (not observed natively); success carries the bg type.
        if (isActiveExpansion("tbc")) {
            const char* line = nullptr;
            switch (result) {
                case -1: line = "ERR_GROUP_JOIN_BATTLEGROUND_FAIL"; break;
                case -2: line = "ERR_GROUP_JOIN_BATTLEGROUND_DESERTERS"; break;
                case -3: line = "ERR_BATTLEGROUND_NOT_IN_TEAM"; break;
                case -4: line = "ERR_BATTLEGROUND_TOO_MANY_QUEUES"; break;
                case -5: line = "ERR_BATTLEGROUND_CANNOT_QUEUE_FOR_RATED"; break;
                case -6: line = "ERR_BATTLEDGROUND_QUEUED_FOR_RATED"; break;
                case -7: line = "ERR_BATTLEGROUND_TEAM_LEFT_QUEUE"; break;
                default: break;
            }
            if (line) { owner_.systemGlobal(line); return; }
            if (result > 0) {
                for (const auto& kv : kBgNames)
                    if (kv.first == static_cast<uint32_t>(result)) {
                        owner_.systemGlobal("ERR_GROUP_JOIN_BATTLEGROUND_S", {kv.second});
                        return;
                    }
            }
            LOG_WARNING("SMSG_GROUP_JOINED_BATTLEGROUND: unknown result ", result);
            return;
        }
        std::string msg;
        switch (result) {
            case -1: return;  // nothing to say
            case 0:   msg = "Your group has joined a battleground queue, but you are not eligible"; break;
            case -2:  msg = "You cannot join the battleground yet because you or one of your party members is flagged as a Deserter."; break;
            case -3:  msg = "Incorrect party size for this arena."; break;
            case -4:  msg = "You can only be queued for 2 battles at once"; break;
            case -5:  msg = "You cannot queue for a rated match while queued for other battles"; break;
            case -6:  msg = "You cannot queue for another battle while queued for a rated arena match"; break;
            case -7:  msg = "Your team has left the arena queue"; break;
            case -8:  msg = "You can't do that in a battleground."; break;
            case -10: msg = "Cannot join the queue unless all members of your party are in the same battleground level range."; break;
            case -11: {
                std::string who = "A party member";
                if (packet.hasRemaining(8)) {
                    auto it = owner_.getPlayerNameCache().find(packet.readUInt64());
                    if (it != owner_.getPlayerNameCache().end() && !it->second.empty()) who = it->second;
                }
                msg = who + " was unavailable to join the queue.";
                break;
            }
            case -12: msg = "Join as a group failed"; break;
            case -13: msg = "You cannot queue for a battleground or arena while using the dungeon system."; break;
            case -14: msg = "Can't do that while in a Random Battleground queue."; break;
            case -15: msg = "Can't queue for Random Battleground while in another Battleground queue."; break;
            default:
                if (result > 0) {
                    std::string bgName = "a battleground";
                    for (const auto& kv : kBgNames)
                        if (kv.first == static_cast<uint32_t>(result)) { bgName = kv.second; break; }
                    owner_.addSystemChatMessage("Your group has joined the queue for " + bgName);
                    return;
                }
                msg = "Could not join the battleground queue (" + std::to_string(result) + ").";
                break;
        }
        LOG_WARNING("Battleground join refused: ", result, " - ", msg);
        owner_.addUIError(msg);
        owner_.addSystemChatMessage(msg);
    };
    table[Opcode::SMSG_JOINED_BATTLEGROUND_QUEUE] = [this](network::Packet& /*packet*/) {
        LOG_INFO("SMSG_JOINED_BATTLEGROUND_QUEUE");  // no TBC GlobalStrings line
    };
    table[Opcode::SMSG_BATTLEGROUND_PLAYER_JOINED] = [this](network::Packet& packet) {
        if (packet.hasRemaining(8)) {
            uint64_t guid = packet.readUInt64();
            auto it = owner_.getPlayerNameCache().find(guid);
            if (it != owner_.getPlayerNameCache().end() && !it->second.empty())
                owner_.systemGlobal("ERR_BG_PLAYER_JOINED_SS", {it->second, it->second});
        }
    };
    table[Opcode::SMSG_BATTLEGROUND_PLAYER_LEFT] = [this](network::Packet& packet) {
        if (packet.hasRemaining(8)) {
            uint64_t guid = packet.readUInt64();
            auto it = owner_.getPlayerNameCache().find(guid);
            if (it != owner_.getPlayerNameCache().end() && !it->second.empty())
                owner_.systemGlobal("ERR_BG_PLAYER_LEFT_S", {it->second});
        }
    };

    // ---- Instance ----
    table[Opcode::SMSG_INSTANCE_DIFFICULTY] = [this](network::Packet& packet) { handleInstanceDifficulty(packet); };
    table[Opcode::MSG_SET_DUNGEON_DIFFICULTY] = [this](network::Packet& packet) { handleDungeonDifficulty(packet); };

    // ---- Guild / RAF / PvP AFK (moved from GameHandler) ----
    table[Opcode::SMSG_GUILD_DECLINE] = [this](network::Packet& packet) {
        if (packet.hasData()) {
            std::string name = packet.readString();
            owner_.systemGlobal("ERR_GUILD_DECLINE_S", {name});
        }
    };
    table[Opcode::SMSG_REFER_A_FRIEND_EXPIRED] = [this](network::Packet& packet) {
        owner_.addSystemChatMessage("Your Recruit-A-Friend link has expired.");
        packet.skipAll();
    };
    table[Opcode::SMSG_REFER_A_FRIEND_FAILURE] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t reason = packet.readUInt32();
            static const char* kRafErrors[] = {
                "Not eligible",            // 0
                "Target not eligible",     // 1
                "Too many referrals",      // 2
                "Wrong faction",           // 3
                "Not a recruit",           // 4
                "Recruit requirements not met", // 5
                "Level above requirement", // 6
                "Friend needs account upgrade", // 7
            };
            const char* msg = (reason < 8) ? kRafErrors[reason]
                                           : "Recruit-A-Friend failed.";
            owner_.addSystemChatMessage(std::string("Recruit-A-Friend: ") + msg);
        }
        packet.skipAll();
    };
    table[Opcode::SMSG_REPORT_PVP_AFK_RESULT] = [this](network::Packet& packet) {
        if (packet.hasRemaining(1)) {
            uint8_t result = packet.readUInt8();
            // No TBC GlobalStrings line for either answer.
            LOG_INFO("SMSG_REPORT_PVP_AFK_RESULT ", int(result));
        }
        packet.skipAll();
    };
    table[Opcode::SMSG_INSTANCE_SAVE_CREATED] = [this](network::Packet& /*packet*/) {
        owner_.systemGlobal("INSTANCE_SAVED");
    };
    table[Opcode::SMSG_RAID_INSTANCE_MESSAGE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(12)) return;
        uint32_t msgType = packet.readUInt32();
        uint32_t mapId   = packet.readUInt32();
        // TBC: type, map, seconds left (CMaNGOS Player::SendRaidInstanceMessage,
        // RaidInstanceMessage 1-4). The welcome is FrameXML's own line, from
        // RAID_INSTANCE_WELCOME; the warnings are GlobalStrings
        // RAID_INSTANCE_WARNING_* (not observed natively).
        if (isActiveExpansion("tbc")) {
            const uint32_t seconds = packet.readUInt32();
            const std::string map = owner_.getMapName(mapId);
            if (map.empty()) { LOG_ERROR("SMSG_RAID_INSTANCE_MESSAGE: no name for map ", mapId); return; }
            switch (msgType) {
                case 1: owner_.systemGlobal("RAID_INSTANCE_WARNING_HOURS", {map, std::to_string((seconds + 3599) / 3600)}); break;
                case 2: owner_.systemGlobal("RAID_INSTANCE_WARNING_MIN", {map, std::to_string((seconds + 59) / 60)}); break;
                case 3: owner_.systemGlobal("RAID_INSTANCE_WARNING_MIN_SOON", {map, std::to_string((seconds + 59) / 60)}); break;
                case 4: owner_.fireAddonEvent("RAID_INSTANCE_WELCOME", {map, std::to_string(seconds)}); break;
                default: LOG_WARNING("SMSG_RAID_INSTANCE_MESSAGE: type ", msgType); break;
            }
            return;
        }
        packet.readUInt32(); // diff
        std::string mapLabel = owner_.getMapName(mapId);
        if (mapLabel.empty()) mapLabel = "instance #" + std::to_string(mapId);
        if (msgType == 1 && packet.hasRemaining(4)) {
            uint32_t timeLeft = packet.readUInt32();
            owner_.addSystemChatMessage(mapLabel + " will reset in " + std::to_string(timeLeft / 60) + " minute(s).");
        } else if (msgType == 2) {
            owner_.addSystemChatMessage("You have been saved to " + mapLabel + ".");
        } else if (msgType == 3) {
            owner_.addSystemChatMessage("Welcome to " + mapLabel + ".");
        }
    };
    table[Opcode::SMSG_INSTANCE_RESET] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        uint32_t mapId = packet.readUInt32();
        auto it = std::remove_if(instanceLockouts_.begin(), instanceLockouts_.end(),
            [mapId](const InstanceLockout& lo){ return lo.mapId == mapId; });
        instanceLockouts_.erase(it, instanceLockouts_.end());
        std::string mapLabel = owner_.getMapName(mapId);
        if (mapLabel.empty()) mapLabel = "instance #" + std::to_string(mapId);
        owner_.systemGlobal("INSTANCE_RESET_SUCCESS", {mapLabel});
    };
    table[Opcode::SMSG_INSTANCE_RESET_FAILED] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8)) return;
        // Reason first, then the map (CMaNGOS Player::SendResetInstanceFailed:
        // 0 players inside, 1 offline, 2 zoning in); it was read map first.
        const uint32_t reason = packet.readUInt32();
        const uint32_t mapId  = packet.readUInt32();
        const std::string mapLabel = owner_.getMapName(mapId);
        static constexpr const char* kLines[] = {"INSTANCE_RESET_FAILED", "INSTANCE_RESET_FAILED_OFFLINE",
                                                 "INSTANCE_RESET_FAILED_ZONING"};
        if (reason < 3 && !mapLabel.empty()) owner_.systemGlobal(kLines[reason], {mapLabel});
        else LOG_WARNING("SMSG_INSTANCE_RESET_FAILED: reason ", reason, " map ", mapId);
    };
    table[Opcode::SMSG_INSTANCE_LOCK_WARNING_QUERY] = [this](network::Packet& packet) {
        // Nine bytes: a countdown in milliseconds, the mask of encounters
        // already completed in this instance, and whether the player was
        // previously saved to it.
        //
        // What was here read a map id, a difficulty, a time and a flag across
        // seventeen bytes, so the guard alone kept the handler from ever
        // running against the nine the server sends. It also answered on the
        // player's behalf - always accept - which is the one thing this packet
        // is asking them.
        if (!packet.hasRemaining(9)) { packet.skipAll(); return; }
        const uint32_t timerMs = packet.readUInt32();
        const uint32_t completedMask = packet.readUInt32();
        const uint8_t previouslySaved = packet.readUInt8();

        instanceLock_.active = true;
        instanceLock_.secondsLeft = static_cast<float>(timerMs) / 1000.0f;
        instanceLock_.previouslySaved = (previouslySaved != 0);
        instanceLock_.completedEncounterMask = completedMask;

        LOG_INFO("SMSG_INSTANCE_LOCK_WARNING_QUERY: ", timerMs / 1000,
                 "s to decide, completed mask 0x", std::hex, completedMask, std::dec,
                 previouslySaved ? ", previously saved" : "");

        owner_.fireAddonEvent("INSTANCE_LOCK_START", {});
    };

    // ---- LFG ----
    table[Opcode::SMSG_LFG_JOIN_RESULT] = [this](network::Packet& packet) { handleLfgJoinResult(packet); };
    table[Opcode::SMSG_LFG_QUEUE_STATUS] = [this](network::Packet& packet) { handleLfgQueueStatus(packet); };
    table[Opcode::SMSG_LFG_PROPOSAL_UPDATE] = [this](network::Packet& packet) { handleLfgProposalUpdate(packet); };
    table[Opcode::SMSG_LFG_ROLE_CHECK_UPDATE] = [this](network::Packet& packet) { handleLfgRoleCheckUpdate(packet); };
    // Two opcodes, two bodies. They were sharing a handler, and the party one
    // carries a join flag and three more bytes of padding the player one does
    // not - so every party update read the wrong byte as the queue flag.
    table[Opcode::SMSG_LFG_UPDATE_PLAYER] = [this](network::Packet& packet) { handleLfgUpdatePlayer(packet); };
    table[Opcode::SMSG_LFG_UPDATE_PARTY]  = [this](network::Packet& packet) { handleLfgUpdateParty(packet); };
    table[Opcode::SMSG_LFG_PLAYER_REWARD] = [this](network::Packet& packet) { handleLfgPlayerReward(packet); };
    table[Opcode::SMSG_LFG_BOOT_PROPOSAL_UPDATE] = [this](network::Packet& packet) { handleLfgBootProposalUpdate(packet); };
    table[Opcode::SMSG_LFG_TELEPORT_DENIED] = [this](network::Packet& packet) { handleLfgTeleportDenied(packet); };
    table[Opcode::SMSG_LFG_DISABLED] = [this](network::Packet& /*packet*/) {
        owner_.addSystemChatMessage("The Dungeon Finder is currently disabled.");
    };
    table[Opcode::SMSG_LFG_OFFER_CONTINUE] = [this](network::Packet& packet) {
        // uint32 dungeon entry, which the handler used to skip entirely - and
        // then fired the event with nothing. lfgframe.lua opens with
        // NORMAL_FONT_COLOR_CODE..displayName.."|r", and concatenating nil
        // raises, so the offer took its own handler down every time.
        //
        // The entry packs both halves the way LFGDungeonData::Entry builds it:
        // id in the low twenty-four bits, type in the top eight.
        uint32_t dungeonId = 0, typeId = 0;
        if (packet.hasRemaining(4)) {
            const uint32_t entry = packet.readUInt32();
            dungeonId = entry & 0x00FFFFFFu;
            typeId    = (entry >> 24) & 0xFFu;
        }
        std::string name = owner_.getLfgDungeonName(dungeonId);
        if (name.empty()) name = "your dungeon";
        owner_.addSystemChatMessage("Dungeon Finder: You may continue " + name + ".");
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("LFG_OFFER_CONTINUE",
                                           {name, std::to_string(dungeonId),
                                            std::to_string(typeId)});
        }
    };
    table[Opcode::SMSG_LFG_ROLE_CHOSEN] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(13)) { packet.skipAll(); return; }
        uint64_t roleGuid = packet.readUInt64();
        uint8_t  ready    = packet.readUInt8();
        uint32_t roles    = packet.readUInt32();
        std::string roleName;
        if (roles & 0x02) roleName += "Tank ";
        if (roles & 0x04) roleName += "Healer ";
        if (roles & 0x08) roleName += "DPS ";
        if (roleName.empty()) roleName = "None";
        std::string pName = "A player";
        if (auto e = owner_.getEntityManager().getEntity(roleGuid))
            if (auto u = std::dynamic_pointer_cast<Unit>(e))
                pName = u->getName();
        if (ready) owner_.addSystemChatMessage(pName + " has chosen: " + roleName);
        // Announced as well as written to chat. The role-check window lists
        // who has picked what as they pick it, and it learns that from this
        // event alone - parsed here since the chat line needed the same three
        // bits, and never fired, so the list stayed blank while the chat
        // filled up beside it.
        //
        // Booleans through eventBool: "0" is a number and true in Lua, so a
        // false argument in front of a true one cannot be spelled as text.
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("LFG_ROLE_CHECK_ROLE_CHOSEN", {
                pName,
                eventBool((roles & 0x02) != 0),
                eventBool((roles & 0x04) != 0),
                eventBool((roles & 0x08) != 0)
            });
        }
        packet.skipAll();
    };
    // The one that carries the locks. Skipped wholesale until now, which is
    // why the dungeon finder listed every dungeon as queueable and left the
    // server to refuse.
    table[Opcode::SMSG_LFG_PLAYER_INFO] = [this](network::Packet& packet) {
        handleLfgPlayerInfo(packet);
    };
    for (auto op : { Opcode::SMSG_LFG_UPDATE_SEARCH, Opcode::SMSG_UPDATE_LFG_LIST,
                     Opcode::SMSG_LFG_PARTY_INFO }) {
        table[op] = [](network::Packet& packet) { packet.skipAll(); };
    }
    table[Opcode::SMSG_OPEN_LFG_DUNGEON_FINDER] = [this](network::Packet& packet) {
        packet.skipAll();
        if (owner_.openLfgCallbackRef()) owner_.openLfgCallbackRef()();
    };

    // ---- Arena ----
    table[Opcode::SMSG_ARENA_TEAM_COMMAND_RESULT] = [this](network::Packet& packet) { handleArenaTeamCommandResult(packet); };
    table[Opcode::SMSG_ARENA_TEAM_QUERY_RESPONSE] = [this](network::Packet& packet) { handleArenaTeamQueryResponse(packet); };
    table[Opcode::SMSG_ARENA_TEAM_ROSTER] = [this](network::Packet& packet) { handleArenaTeamRoster(packet); };
    table[Opcode::SMSG_ARENA_TEAM_INVITE] = [this](network::Packet& packet) { handleArenaTeamInvite(packet); };
    table[Opcode::SMSG_ARENA_TEAM_EVENT] = [this](network::Packet& packet) { handleArenaTeamEvent(packet); };
    table[Opcode::SMSG_ARENA_TEAM_STATS] = [this](network::Packet& packet) { handleArenaTeamStats(packet); };
    table[Opcode::SMSG_ARENA_ERROR] = [this](network::Packet& packet) { handleArenaError(packet); };
    table[Opcode::MSG_PVP_LOG_DATA] = [this](network::Packet& packet) { handlePvpLogData(packet); };

    // ---- Factions / group leader ----
    table[Opcode::SMSG_INITIALIZE_FACTIONS] = [this](network::Packet& p) { handleInitializeFactions(p); };
    table[Opcode::SMSG_SET_FACTION_STANDING] = [this](network::Packet& p) { handleSetFactionStanding(p); };
    table[Opcode::SMSG_SET_FACTION_ATWAR] = [this](network::Packet& p) { handleSetFactionAtWar(p); };
    table[Opcode::SMSG_SET_FACTION_VISIBLE] = [this](network::Packet& p) { handleSetFactionVisible(p); };
    table[Opcode::SMSG_GROUP_SET_LEADER] = [this](network::Packet& p) { handleGroupSetLeader(p); };
}

// ============================================================
// Non-inline accessors requiring GameHandler
// ============================================================

std::string SocialHandler::getWhoAreaName(uint32_t zoneId) const {
    return owner_.getAreaName(zoneId);
}

std::string SocialHandler::getCurrentLfgDungeonName() const {
    return owner_.getLfgDungeonName(lfgDungeonId_);
}

uint32_t SocialHandler::ownGuildId() const {
    // The player's own field first: it is what the server keeps current, and
    // the character list's copy was taken at login - before any guild joined
    // or left since. Once the player entity is in world, a 0 field is
    // authoritative (the character left, was kicked, or the guild disbanded)
    // and must not fall back to the stale login record.
    auto entity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (entity && entity->getType() == ObjectType::PLAYER) {
        const uint16_t ufUnitEnd = fieldIndex(UF::UNIT_END);
        if (ufUnitEnd != 0xFFFF) {
            return entity->getField(ufUnitEnd + 3);
        }
    }
    const Character* ch = owner_.getActiveCharacter();
    return ch ? ch->guildId : 0;
}

// 2.4.3 back out of a guild (pair 15, "guild delete"): "Joined Channel: [3.
// GuildRecruitment - City]" with guildRecruitmentChannel on, as at login.
void SocialHandler::onGuildLeft() {
    inGuild_ = false;
    if (addons::storedCVarValue("guildRecruitmentChannel", "1") == "0") return;
    if (auto* chat = owner_.getChatHandler()) chat->joinBuiltinChannels(ChatHandler::kChannelNoGuild);
}

void SocialHandler::onPlayerGuildIdUpdated(uint32_t newGuildId) {
    if (newGuildId == 0) {
        if (inGuild_ || !guildName_.empty() || hasGuildRoster_) {
            onGuildLeft();
            joinedGuildName_.clear();
            guildName_.clear();
            guildRankNames_.clear();
            guildRoster_ = GuildRosterData{};
            hasGuildRoster_ = false;
            guildQueryData_ = GuildQueryResponseData{};
            if (owner_.addonEventCallbackRef()) {
                owner_.addonEventCallbackRef()("PLAYER_GUILD_UPDATE", {});
                owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {eventBool(false)});
            }
        }
    } else if (!inGuild_) {
        queryGuildInfo(newGuildId);
        requestGuildRoster();
    }
}

bool SocialHandler::isInGuild() const {
    // Three records, and the newest wins: a guild joined this session is in
    // none of the others until the next login.
    if (inGuild_) return true;
    if (!guildName_.empty()) return true;
    return ownGuildId() != 0;
}

uint32_t SocialHandler::getEntityGuildId(uint64_t guid) const {
    auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != ObjectType::PLAYER) return 0;
    uint16_t uf = fieldIndex(UF::PLAYER_GUILDID);
    if (uf == 0xFFFF) {
        const uint16_t ufUnitEnd = fieldIndex(UF::UNIT_END);
        if (ufUnitEnd == 0xFFFF) return 0;
        uf = static_cast<uint16_t>(ufUnitEnd + 3);
    }
    return entity->getField(uf);
}

uint32_t SocialHandler::getEntityGuildRank(uint64_t guid) const {
    auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != ObjectType::PLAYER) return 0;
    uint16_t uf = fieldIndex(UF::PLAYER_GUILDRANK);
    if (uf == 0xFFFF) {
        const uint16_t ufUnitEnd = fieldIndex(UF::UNIT_END);
        if (ufUnitEnd == 0xFFFF) return 0;
        uf = static_cast<uint16_t>(ufUnitEnd + 4);
    }
    return entity->getField(uf);
}

const GuildQueryResponseData* SocialHandler::getGuildQueryData(uint32_t guildId) const {
    if (guildId == 0) return nullptr;
    if (auto it = guildQueryCache_.find(guildId); it != guildQueryCache_.end()) {
        return &it->second;
    }
    if (guildQueryData_.guildId == guildId) return &guildQueryData_;
    return nullptr;
}

const std::string& SocialHandler::lookupGuildName(uint32_t guildId) {
    if (guildId == 0) return kEmptyString;
    auto it = guildNameCache_.find(guildId);
    if (it != guildNameCache_.end()) return it->second;

    const auto now = std::chrono::steady_clock::now();
    auto pendingIt = pendingGuildNameQueries_.find(guildId);
    const bool shouldQuery =
        pendingIt == pendingGuildNameQueries_.end() ||
        std::chrono::duration_cast<std::chrono::seconds>(now - pendingIt->second).count() >= 2;
    if (shouldQuery) {
        pendingGuildNameQueries_[guildId] = now;
        queryGuildInfo(guildId);
    }
    return kEmptyString;
}

// ============================================================
// Inspection
// ============================================================

void SocialHandler::inspectTarget() { inspectUnit(owner_.getTargetGuid()); }

// Any player, not only the targeted one: FrameXML's unit menus name the unit
// the menu was opened on, and on a party frame that is not the target.
void SocialHandler::requestInspectHonorData(uint64_t guid) {
    if (guid == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const uint32_t wire = wireOpcode(Opcode::MSG_INSPECT_HONOR_STATS);
    if (wire != 0xFFFF) {
        network::Packet pkt(static_cast<uint16_t>(wire));
        pkt.writeUInt64(guid);
        owner_.getSocket()->send(pkt);
    }
    if (!isClassicLikeExpansion() && inspectResult_.arenaTeams.empty()) {
        const uint32_t arenaWire = wireOpcode(Opcode::MSG_INSPECT_ARENA_TEAMS);
        if (arenaWire != 0xFFFF) {
            network::Packet arenaPkt(static_cast<uint16_t>(arenaWire));
            arenaPkt.writeUInt64(guid);
            owner_.getSocket()->send(arenaPkt);
        }
    }
}

void SocialHandler::inspectUnit(uint64_t guid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) {
        LOG_WARNING("Cannot inspect: not in world or not connected");
        return;
    }
    if (guid == 0) {
        owner_.errorGlobal("ERR_GENERIC_NO_TARGET");
        return;
    }
    auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != ObjectType::PLAYER) {
        owner_.addSystemChatMessage("You can only inspect players.");
        return;
    }
    if (inspectResult_.guid != guid) {
        inspectResult_ = InspectResult{};
        inspectResult_.guid = guid;
    } else {
        inspectResult_.arenaTeams.clear();
    }
    auto packet = InspectPacket::build(guid);
    owner_.getSocket()->send(packet);
    if (!isClassicLikeExpansion()) {
        const uint32_t arenaWire = wireOpcode(Opcode::MSG_INSPECT_ARENA_TEAMS);
        if (arenaWire != 0xFFFF) {
            network::Packet arenaPkt(static_cast<uint16_t>(arenaWire));
            arenaPkt.writeUInt64(guid);
            owner_.getSocket()->send(arenaPkt);
        }
    }
    if (isActiveExpansion("wotlk")) {
        auto achPkt = QueryInspectAchievementsPacket::build(guid);
        owner_.getSocket()->send(achPkt);
    }
    auto player = std::static_pointer_cast<Player>(entity);
    std::string name = player->getName().empty() ? "Target" : player->getName();
    LOG_INFO("Sent inspect request for player: ", name, " (GUID: 0x", std::hex, guid, std::dec, ")");
}

void SocialHandler::handleInspectResults(network::Packet& packet) {
    if (isActiveExpansion("tbc") && packet.getOpcode() == wireOpcode(Opcode::SMSG_INSPECT_RESULTS_UPDATE)) {
        uint64_t guid = 0;
        std::array<uint32_t, 19> items{};
        std::array<uint16_t, 19> enchantIds{};
        if (parseInspectEquipmentPayload(packet, guid, items, enchantIds)) {
            owner_.cacheInspectedPlayerEquipment(guid, items);

            auto entity = owner_.getEntityManager().getEntity(guid);
            std::string playerName = "Target";
            if (entity) {
                auto player = std::dynamic_pointer_cast<Player>(entity);
                if (player && !player->getName().empty()) playerName = player->getName();
            }

            // TBC servers send inspected gear separately from talent data. Make the
            // gear-only response visible to the Inspect window immediately while
            // preserving talents if a matching talent response already arrived.
            if (inspectResult_.guid != guid) {
                inspectResult_ = InspectResult{};
                inspectResult_.guid = guid;
            }
            inspectResult_.playerName = playerName;
            inspectResult_.itemEntries = items;
            inspectResult_.enchantIds = enchantIds;

            LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE (TBC gear): ", playerName, " has gear in ",
                     std::count_if(items.begin(), items.end(),
                                   [](uint32_t e) { return e != 0; }), "/19 slots");
            if (owner_.addonEventCallbackRef()) {
                char guidBuf[32];
                snprintf(guidBuf, sizeof(guidBuf), "0x%016llX", (unsigned long long)guid);
                owner_.addonEventCallbackRef()("INSPECT_READY", {guidBuf});
                // INSPECT_READY is a later expansion's name and nothing in this
                // interface listens for it. The inspect paperdoll refreshes on
                // UNIT_INVENTORY_CHANGED for the unit it is showing, so the gear
                // arrived and the window was never told - it kept whatever it had
                // when it opened. Fired for the unit token this guid answers to,
                // and only when it answers to one: an inspected player who is not
                // the target has no token for the interface to match against.
                const std::string inspectUnit = owner_.guidToUnitId(guid);
                if (!inspectUnit.empty()) {
                    owner_.addonEventCallbackRef()("UNIT_INVENTORY_CHANGED", {inspectUnit});
                }
            }
            return;
        }
        LOG_DEBUG("SMSG_INSPECT_RESULTS_UPDATE (TBC gear): unrecognized payload size=",
                  packet.getSize());
    }

    if (isActiveExpansion("tbc") &&
        packet.getOpcode() == wireOpcode(Opcode::SMSG_INSPECT_TALENT)) {
        if (!packet.hasFullPackedGuid()) return;
        uint64_t guid = packet.readPackedGuid();
        if (guid == 0) return;

        auto entity = owner_.getEntityManager().getEntity(guid);
        std::string playerName = "Target";
        if (entity) {
            auto player = std::dynamic_pointer_cast<Player>(entity);
            if (player && !player->getName().empty()) playerName = player->getName();
        }

        if (inspectResult_.guid != guid) {
            inspectResult_ = InspectResult{};
            inspectResult_.guid = guid;
        }
        inspectResult_.playerName = playerName;

        uint32_t unspentTalents = 0;
        uint32_t spentTalents = 0;
        std::array<uint32_t, 3> treePoints{};
        bool hasTreePoints = false;
        const uint8_t classId = owner_.lookupPlayerClass(guid);
        const size_t talentPayloadStart = packet.getReadPos();
        if (parseTbcInspectTalentPayload(packet, owner_, classId, unspentTalents, spentTalents,
                                         treePoints, hasTreePoints)) {
            inspectResult_.totalTalents = spentTalents;
            inspectResult_.unspentTalents = unspentTalents;
            inspectResult_.hasTalentData = true;
            inspectResult_.hasTalentTreePoints = hasTreePoints;
            inspectResult_.talentTreePoints = treePoints;
            inspectResult_.talentGroups = 1;
            inspectResult_.activeTalentGroup = 0;
        } else {
            packet.setReadPos(talentPayloadStart);
            LOG_INFO("SMSG_INSPECT_TALENT (TBC): ", playerName,
                     " unparsed payload bytes=", packet.getRemainingSize());
        }

        auto gearIt = owner_.inspectedPlayerItemEntriesRef().find(guid);
        if (gearIt != owner_.inspectedPlayerItemEntriesRef().end()) {
            inspectResult_.itemEntries = gearIt->second;
        }

        LOG_INFO("SMSG_INSPECT_TALENT (TBC): ", playerName,
                 " gearCached=", (gearIt != owner_.inspectedPlayerItemEntriesRef().end() ? "yes" : "no"),
                 " payload bytes remaining=", packet.getRemainingSize());
        if (owner_.addonEventCallbackRef()) {
            char guidBuf[32];
            snprintf(guidBuf, sizeof(guidBuf), "0x%016llX", (unsigned long long)guid);
            owner_.addonEventCallbackRef()("INSPECT_READY", {guidBuf});
            const std::string inspectUnit = owner_.guidToUnitId(guid);
            if (!inspectUnit.empty()) {
                owner_.addonEventCallbackRef()("UNIT_INVENTORY_CHANGED", {inspectUnit});
            }
        }
        return;
    }

    // SMSG_INSPECT_TALENT (WotLK) is a packed guid, then
    // BuildPlayerTalentsInfoData and BuildEnchantmentsInfoData. There is no
    // leading discriminator, and reading one ate the packed guid's mask byte
    // and put everything after it a byte out.
    //
    // The branch that used to sit behind that byte re-parsed the player's own
    // talents into a second set of members on GameHandler. Nothing read them -
    // SpellHandler keeps the ones the talent frame draws from - and this
    // opcode never carries them anyway.
    const bool talentTbc = isPreWotlk();
    if (packet.getRemainingSize() < (talentTbc ? 8u : 2u)) return;
    uint64_t guid = talentTbc
        ? packet.readUInt64() : packet.readPackedGuid();
    if (guid == 0) return;

    size_t bytesLeft = packet.getRemainingSize();
    if (bytesLeft < 6) {
        // Before WotLK the guid is the whole answer - a 1.12 realm sends eight
        // bytes and nothing after them, which is the shape and not a
        // truncation. Reported as one, every inspect on turtle wrote a warning
        // into a log that is read for faults.
        if (talentTbc) {
            LOG_INFO("Inspect: this realm answers with the guid alone, so there "
                     "are no talents to show");
        } else {
            LOG_WARNING("SMSG_TALENTS_INFO: too short after guid, ", bytesLeft, " bytes");
        }
        auto entity = owner_.getEntityManager().getEntity(guid);
        std::string name = "Target";
        if (entity) {
            auto player = std::dynamic_pointer_cast<Player>(entity);
            if (player && !player->getName().empty()) name = player->getName();
        }
        owner_.addSystemChatMessage("Inspecting " + name + " (no talent data available).");
        return;
    }

    uint32_t unspentTalents = packet.readUInt32();
    uint8_t talentGroupCount = packet.readUInt8();
    uint8_t activeTalentGroup = packet.readUInt8();

    auto entity = owner_.getEntityManager().getEntity(guid);
    std::string playerName = "Target";
    if (entity) {
        auto player = std::dynamic_pointer_cast<Player>(entity);
        if (player && !player->getName().empty()) playerName = player->getName();
    }

    // Every spec is sent. Counting all of them reported a dual-spec character
    // as having spent roughly twice what they have.
    uint32_t totalTalents = 0;
    std::unordered_map<uint32_t, uint8_t> inspectTalents;
    for (uint8_t g = 0; g < talentGroupCount && g < 2; ++g) {
        bytesLeft = packet.getRemainingSize();
        if (bytesLeft < 1) break;
        uint8_t talentCount = packet.readUInt8();
        for (uint8_t t = 0; t < talentCount; ++t) {
            bytesLeft = packet.getRemainingSize();
            if (bytesLeft < 5) break;
            const uint32_t talentId = packet.readUInt32();
            const uint8_t rank = packet.readUInt8();
            if (g == activeTalentGroup) {
                // Rank is zero-based on the wire, as it is for the player's own
                // talents. The inspect talent tab was counting these and
                // throwing them away, so it drew the viewer's own tree with the
                // target's name over it.
                inspectTalents[talentId] = static_cast<uint8_t>(rank + 1u);
                totalTalents++;
            }
        }
        bytesLeft = packet.getRemainingSize();
        if (bytesLeft < 1) break;
        uint8_t glyphCount = packet.readUInt8();
        for (uint8_t gl = 0; gl < glyphCount; ++gl) {
            bytesLeft = packet.getRemainingSize();
            if (bytesLeft < 2) break;
            packet.readUInt16();
        }
    }

    // BuildEnchantmentsInfoData: a mask of which of the nineteen equipment
    // slots are filled, then per filled slot the item's entry, a mask of which
    // of its twelve enchantment slots are used, and an id per set bit.
    //
    // What was here read the slot mask and then one bare uint16 per set bit,
    // so it took the low half of the first item's entry as that slot's enchant
    // and drifted further out of step with every item after it.
    constexpr int kEquipmentSlots = 19;
    constexpr int kEnchantmentSlots = 12;
    std::array<uint32_t, 19> itemEntries{};
    std::array<uint16_t, 19> enchantIds{};
    bool sawGear = false;
    if (packet.hasRemaining(4)) {
        const uint32_t slotMask = packet.readUInt32();
        for (int slot = 0; slot < kEquipmentSlots; ++slot) {
            if (!(slotMask & (1u << slot))) continue;
            if (!packet.hasRemaining(6)) break;
            itemEntries[slot] = packet.readUInt32();
            sawGear = true;
            const uint16_t enchantMask = packet.readUInt16();
            for (int e = 0; e < kEnchantmentSlots; ++e) {
                if (!(enchantMask & (1u << e))) continue;
                if (!packet.hasRemaining(2)) break;
                const uint16_t enchId = packet.readUInt16();
                // Slot zero is the permanent enchant, which is the one the
                // paperdoll names.
                if (e == 0) enchantIds[slot] = enchId;
            }
        }
    }

    // A different player means the honour figures in hand are somebody else's.
    // The fields here are assigned one at a time rather than as a whole struct,
    // so anything not named survives - and the honour tab reads
    // HasInspectHonorData to decide whether to ask, so a stale true would show
    // the last player's kills against this one's name and never correct itself.
    if (inspectResult_.guid != guid) {
        inspectResult_.hasHonorData = false;
        inspectResult_.honorTodayKills = 0;
        inspectResult_.honorYesterdayKills = 0;
        inspectResult_.honorTodayContribution = 0;
        inspectResult_.honorYesterdayContribution = 0;
        inspectResult_.honorLifetimeKills = 0;
        inspectResult_.honorRank = 0;
    }
    inspectResult_.guid              = guid;
    inspectResult_.playerName        = playerName;
    inspectResult_.totalTalents      = totalTalents;
    inspectResult_.unspentTalents    = unspentTalents;
    inspectResult_.hasTalentData     = true;
    inspectResult_.hasTalentTreePoints = false;
    inspectResult_.talentTreePoints  = {};
    inspectResult_.talentGroups      = talentGroupCount;
    inspectResult_.activeTalentGroup = activeTalentGroup;
    inspectResult_.enchantIds        = enchantIds;
    inspectResult_.talentRanks       = std::move(inspectTalents);
    inspectResult_.classId           = owner_.lookupPlayerClass(guid);

    // The gear is in this packet. It used to be looked up from the cache that
    // Classic's SMSG_INSPECT and TBC's SMSG_INSPECT_RESULTS_UPDATE fill, and
    // nothing filled it on WotLK, so inspecting anyone showed an empty
    // paperdoll however well equipped they were.
    if (sawGear) {
        inspectResult_.itemEntries = itemEntries;
        owner_.cacheInspectedPlayerEquipment(guid, itemEntries);
    } else {
        auto gearIt = owner_.inspectedPlayerItemEntriesRef().find(guid);
        inspectResult_.itemEntries =
            (gearIt != owner_.inspectedPlayerItemEntriesRef().end()) ? gearIt->second
                                                                     : std::array<uint32_t, 19>{};
    }

    LOG_INFO("Inspect results for ", playerName, ": ", totalTalents, " talents, ",
             unspentTalents, " unspent, ", (int)talentGroupCount, " specs");
    if (owner_.addonEventCallbackRef()) {
        char guidBuf[32];
        snprintf(guidBuf, sizeof(guidBuf), "0x%016llX", (unsigned long long)guid);
        owner_.addonEventCallbackRef()("INSPECT_READY", {guidBuf});
        // The same packet carries the talents, and the talent tab of the
        // inspect window redraws on this event alone. Only INSPECT_READY was
        // fired, which is what the gear tab listens for - so inspecting anyone
        // filled the paperdoll and left the talent tab blank, however
        // completely the ranks above had been parsed.
        owner_.addonEventCallbackRef()("INSPECT_TALENT_READY", {});
        const std::string inspectUnit = owner_.guidToUnitId(guid);
        if (!inspectUnit.empty()) {
            owner_.addonEventCallbackRef()("UNIT_INVENTORY_CHANGED", {inspectUnit});
        }
    }
}

// ============================================================
// Server Info / Who / Social
// ============================================================

void SocialHandler::queryServerTime(bool announce) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    announceServerTime_ = announce;
    auto packet = QueryTimePacket::build();
    owner_.getSocket()->send(packet);
    LOG_INFO("Requested server time");
}

void SocialHandler::requestPlayedTime() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = RequestPlayedTimePacket::build(true);
    owner_.getSocket()->send(packet);
    LOG_INFO("Requested played time");
}

void SocialHandler::queryWho(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Every level: the server drops anyone above the maximum asked for.
    auto packet = WhoPacket::build(0, 100, playerName);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent WHO query", playerName.empty() ? "" : " for: " + playerName);
}

void SocialHandler::addFriend(const std::string& playerName, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    lastSocialRequestName_ = playerName;
    auto packet = AddFriendPacket::build(playerName, note);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent friend request to: ", playerName);
}

void SocialHandler::removeFriend(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    lastSocialRequestName_ = playerName;
    auto it = owner_.friendsCacheRef().find(playerName);
    // A name not on the list is refused here, in chat: "/friend Nobodyxyz"
    // is answered by nothing at all (the realm's lookup finds no row and
    // stays silent) and "/removefriend Nobodyxyz" by "Player not found."
    // (pair 6).
    if (it == owner_.friendsCacheRef().end()) {
        owner_.systemGlobal("ERR_FRIEND_NOT_FOUND");
        return;
    }
    auto packet = DelFriendPacket::build(it->second);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent remove friend request for: ", playerName);
}

void SocialHandler::setFriendNote(const std::string& playerName, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    auto it = owner_.friendsCacheRef().find(playerName);
    if (it == owner_.friendsCacheRef().end()) {
        return;
    }
    auto packet = SetContactNotesPacket::build(it->second, note);
    owner_.getSocket()->send(packet);
    LOG_INFO("Set friend note for: ", playerName);
    // The realm stores the note and answers nothing (CMaNGOS
    // HandleSetContactNotesOpcode); 2.4.3 shows it at once and fires
    // FRIENDLIST_UPDATE (pair 11), where this kept the old note until the
    // list was next requested.
    for (auto& contact : owner_.contactsRef())
        if (contact.guid == it->second) contact.note = note;
    owner_.fireAddonEvent("FRIENDLIST_UPDATE", {});
}

void SocialHandler::addIgnore(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    lastSocialRequestName_ = playerName;
    auto packet = AddIgnorePacket::build(playerName);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent ignore request for: ", playerName);
}

void SocialHandler::removeIgnore(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    lastSocialRequestName_ = playerName;
    auto it = owner_.ignoreCacheRef().find(playerName);
    if (it == owner_.ignoreCacheRef().end()) {
        owner_.systemGlobal("ERR_IGNORE_NOT_FOUND");
        return;
    }
    auto packet = DelIgnorePacket::build(it->second);
    owner_.getSocket()->send(packet);
    // Don't erase from ignoreCache here - wait for the server's SMSG_IGNORE_LIST
    // response to confirm. Erasing optimistically desyncs the cache if the server
    // rejects the request. (Compare with removeFriend which also waits for
    // SMSG_FRIEND_STATUS before updating its cache.)
    owner_.ignoreListGuidsRef().erase(it->second);
    LOG_INFO("Sent remove ignore request for: ", playerName);
}

void SocialHandler::randomRoll(uint32_t minRoll, uint32_t maxRoll) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (minRoll > maxRoll) std::swap(minRoll, maxRoll);
    if (maxRoll > 10000) maxRoll = 10000;
    auto packet = RandomRollPacket::build(minRoll, maxRoll);
    owner_.getSocket()->send(packet);
    LOG_INFO("Rolled ", minRoll, "-", maxRoll);
}

// ============================================================
// Logout
// ============================================================

void SocialHandler::requestLogout(bool exitAfterLogout) {
    // Exit Game has to close the program. Everything below is about leaving the
    // world tidily first, which is worth doing and is not worth being trapped
    // by: each way the request cannot be made is answered by going anyway.
    //
    // With no connection there is nobody to ask. At the login screen, or after
    // a disconnect, the button did nothing whatsoever.
    if (!owner_.getSocket()) {
        if (exitAfterLogout && owner_.logoutCompleteCallbackRef()) {
            owner_.logoutCompleteCallbackRef()(true);
        }
        return;
    }
    if (loggingOut_) {
        // Asked a second time while a logout is already running. For Exit that
        // is the player saying they would rather not wait, which is exactly
        // what ForceQuit is described as doing and what the countdown popup's
        // own button is for.
        if (exitAfterLogout) {
            LOG_WARNING("Exit Game asked for during a logout - closing now");
            if (owner_.logoutCompleteCallbackRef()) owner_.logoutCompleteCallbackRef()(true);
            return;
        }
        return;
    }
    auto packet = LogoutRequestPacket::build();
    owner_.getSocket()->send(packet);
    loggingOut_ = true;
    exitAfterLogout_ = exitAfterLogout;
    LOG_WARNING("Sent logout request (exitAfterLogout=", exitAfterLogout ? "yes" : "no", ")");  // temporary
}

void SocialHandler::cancelLogout() {
    if (!owner_.getSocket()) return;
    if (!loggingOut_) return;
    auto packet = LogoutCancelPacket::build();
    owner_.getSocket()->send(packet);
    loggingOut_ = false;
    exitAfterLogout_ = false;
    logoutCountdown_ = 0.0f;
    LOG_INFO("Cancelled logout");
}

// ============================================================
// Guild
// ============================================================

void SocialHandler::requestGuildInfo() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    guildInfoRequested_ = true;
    auto packet = GuildInfoPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::requestGuildRoster() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildRosterPacket::build();
    owner_.getSocket()->send(packet);
    // Said in the log, not to the player. This is asked for far more often
    // than a person would ask for it: eight places here request a roster after
    // a guild change, and the interface asks whenever the mail frame or the
    // friends frame opens with an empty one. Every one of those put a line in
    // chat that the real client never writes.
    LOG_DEBUG("Requested guild roster");
}

// The longer "guild information" text, which is a different field from the
// message of the day and has its own opcode.
void SocialHandler::setGuildInfoText(const std::string& text) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_INFO_TEXT));
    packet.writeString(text);
    owner_.getSocket()->send(packet);
    requestGuildRoster();
}

// Turn a letter into a readable item, which is what "take" does to a mail whose
// body is the thing being kept.
void SocialHandler::takeInboxTextItem(uint32_t mailId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_MAIL_CREATE_TEXT_ITEM));
    packet.writeUInt64(0);            // mailbox guid - the server uses the open one
    packet.writeUInt32(mailId);
    owner_.getSocket()->send(packet);
}

void SocialHandler::setGuildMotd(const std::string& motd) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildMotdPacket::build(motd);
    owner_.getSocket()->send(packet);
}

void SocialHandler::promoteGuildMember(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    auto packet = GuildPromotePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::demoteGuildMember(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    auto packet = GuildDemotePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::leaveGuild() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildLeavePacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::inviteToGuild(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    auto packet = GuildInvitePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::kickGuildMember(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildRemovePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::disbandGuild() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildDisbandPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::setGuildLeader(const std::string& name) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildLeaderPacket::build(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::setGuildPublicNote(const std::string& name, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildSetPublicNotePacket::build(name, note);
    owner_.getSocket()->send(packet);
}

void SocialHandler::setGuildOfficerNote(const std::string& name, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildSetOfficerNotePacket::build(name, note);
    owner_.getSocket()->send(packet);
}

void SocialHandler::acceptGuildInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingGuildInvite_ = false;
    // What the invite called it, until the guild names itself: the roster that
    // confirms the join does not carry a name, and the query that does needs
    // an id the player only has once the server has moved them.
    joinedGuildName_ = pendingGuildInviteGuildName_;
    auto packet = GuildAcceptPacket::build();
    owner_.getSocket()->send(packet);
    // ...and the roster, which is what fills the social window's guild tab.
    // The server sends the join event to the guild rather than a roster to the
    // joiner, so nothing arrived unless something asked.
    requestGuildRoster();
}

void SocialHandler::declineGuildInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingGuildInvite_ = false;
    auto packet = GuildDeclineInvitationPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::queryGuildInfo(uint32_t guildId) {
    // Allow guild queries at the character screen too - the socket is
    // connected and the server accepts CMSG_GUILD_QUERY before login.
    if (!owner_.getSocket()) return;
    auto packet = GuildQueryPacket::build(guildId);
    owner_.getSocket()->send(packet);
}

void SocialHandler::createGuild(const std::string& guildName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildCreatePacket::build(guildName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::addGuildRank(const std::string& rankName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildAddRankPacket::build(rankName);
    owner_.getSocket()->send(packet);
    requestGuildRoster();
}

void SocialHandler::deleteGuildRank() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildDelRankPacket::build();
    owner_.getSocket()->send(packet);
    requestGuildRoster();
}

void SocialHandler::requestPetitionShowlist(uint64_t npcGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = PetitionShowlistPacket::build(npcGuid);
    owner_.getSocket()->send(packet);
}

void SocialHandler::buyPetition(uint64_t npcGuid, const std::string& guildName,
                                uint32_t clientIndex) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = PetitionBuyPacket::build(npcGuid, guildName, clientIndex,
                                           isActiveExpansion("wotlk"));
    owner_.getSocket()->send(packet);
}

void SocialHandler::signPetition(uint64_t petitionGuid) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PETITION_SIGN));
    pkt.writeUInt64(petitionGuid);
    pkt.writeUInt8(0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::declinePetition(uint64_t petitionGuid) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD || petitionGuid == 0) return;
    auto pkt = PetitionDeclinePacket::build(petitionGuid);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::clearPetitionSignaturesUI() {
    if (!petitionInfo_.showUI) return;
    const uint64_t petGuid = petitionInfo_.petitionGuid;
    const bool shouldDecline =
        petGuid != 0 &&
        petitionInfo_.ownerGuid != 0 &&
        petitionInfo_.ownerGuid != owner_.getPlayerGuid() &&
        !petitionSignedByMe_;
    petitionInfo_.showUI = false;
    petitionSignedByMe_ = false;
    if (shouldDecline) {
        declinePetition(petGuid);
    }
}

void SocialHandler::closePetitionSignaturesUI() {
    if (!petitionInfo_.showUI) return;
    clearPetitionSignaturesUI();
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("PETITION_CLOSED", {});
    }
}

void SocialHandler::closeTabardCreation() {
    if (!tabardDesignerOpen_) return;
    tabardDesignerOpen_ = false;
    tabardVendorGuid_ = 0;
    tabardSavePending_ = false;
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("CLOSE_TABARD_FRAME", {});
    }
}

void SocialHandler::saveGuildEmblem(uint32_t emblemStyle, uint32_t emblemColor,
                                    uint32_t borderStyle, uint32_t borderColor,
                                    uint32_t backgroundColor) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    if (tabardVendorGuid_ == 0 || tabardSavePending_) return;
    auto pkt = SaveGuildEmblemPacket::build(tabardVendorGuid_, emblemStyle, emblemColor,
                                            borderStyle, borderColor, backgroundColor);
    owner_.getSocket()->send(pkt);
    tabardSavePending_ = true;
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("TABARD_SAVE_PENDING", {});
    }
}

void SocialHandler::turnInPetition(uint64_t petitionGuid) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_TURN_IN_PETITION));
    pkt.writeUInt64(petitionGuid);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::turnInArenaPetition(uint64_t petitionGuid,
                                        uint32_t backgroundColor,
                                        uint32_t iconStyle,
                                        uint32_t iconColor,
                                        uint32_t borderStyle,
                                        uint32_t borderColor) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    if (petitionGuid == 0) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_TURN_IN_PETITION));
    pkt.writeUInt64(petitionGuid);
    pkt.writeUInt32(backgroundColor);
    pkt.writeUInt32(iconStyle);
    pkt.writeUInt32(iconColor);
    pkt.writeUInt32(borderStyle);
    pkt.writeUInt32(borderColor);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::offerPetition(uint64_t petitionGuid, uint64_t targetGuid) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    if (petitionGuid == 0 || targetGuid == 0) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_OFFER_PETITION));
    // The leading dword is not the petition type despite where it sits - the
    // server reads it and throws it away. Every expansion this client speaks
    // has it, so it is written unconditionally rather than gated.
    pkt.writeUInt32(0);
    pkt.writeUInt64(petitionGuid);
    pkt.writeUInt64(targetGuid);
    owner_.getSocket()->send(pkt);
}

// ============================================================
// Ready Check
// ============================================================

void SocialHandler::initiateReadyCheck() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (readyCheckTimeLeft() > 0) { owner_.errorGlobal("ERR_READY_CHECK_IN_PROGRESS"); return; }
    auto packet = ReadyCheckPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::respondToReadyCheck(bool ready) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = ReadyCheckConfirmPacket::build(ready);
    owner_.getSocket()->send(packet);
}

int SocialHandler::readyCheckTimeLeft() const {
    if (!readyCheckRunning_) return 0;
    const auto left = std::chrono::duration_cast<std::chrono::seconds>(
        readyCheckDeadline_ - std::chrono::steady_clock::now()).count();
    return left > 0 ? static_cast<int>(left) : 0;
}

std::optional<ReadyCheckStatus> SocialHandler::readyCheckStatus(uint64_t guid) const {
    for (const auto& [member, status] : readyCheckStatuses_)
        if (member == guid) return status;
    return std::nullopt;
}

void SocialHandler::resetReadyCheck() {
    readyCheckRunning_ = false;
    readyCheckStatuses_.clear();
}

std::string SocialHandler::groupMemberName(uint64_t guid) const {
    if (guid == owner_.getPlayerGuid()) {
        const auto* character = owner_.getActiveCharacter();
        return character ? character->name : std::string{};
    }
    for (const auto& m : partyData.members)
        if (m.guid == guid && !m.name.empty()) return m.name;
    const auto& names = owner_.getPlayerNameCache();
    const auto found = names.find(guid);
    return found != names.end() ? found->second : std::string{};
}

// ============================================================
// Duel
// ============================================================

void SocialHandler::acceptDuel() {
    if (!pendingDuelRequest_ || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingDuelRequest_ = false;
    auto pkt = DuelAcceptPacket::build(duelArbiterGuid_);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::forfeitDuel() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingDuelRequest_ = false;
    auto packet = DuelCancelPacket::build(duelArbiterGuid_);
    owner_.getSocket()->send(packet);
}

void SocialHandler::proposeDuel(uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (targetGuid == 0) { owner_.raiseUiError("You must target a player to challenge to a duel."); return; }
    auto* parsers = owner_.getPacketParsers();
    assert(parsers && "Duel requests require the active expansion packet parsers");
    auto packet = parsers->buildCastSpell(7266, targetGuid, 1);
    owner_.getSocket()->send(packet);
}

void SocialHandler::reportPlayer(uint64_t targetGuid, const std::string& reason) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (targetGuid == 0) {
        owner_.raiseUiError("You must target a player to report.");
        return;
    }
    auto packet = ComplainPacket::build(targetGuid, reason);
    owner_.getSocket()->send(packet);
    LOG_INFO("Reported player: 0x", std::hex, targetGuid, std::dec, " reason=", reason);
}

void SocialHandler::handleDuelRequested(network::Packet& packet) {
    if (!packet.hasRemaining(16)) { packet.skipAll(); return; }
    // The flag first, then the challenger. Read the other way round, the
    // challenger was the flag - a game object no name lookup could find, so
    // the challenge came from a hex number - and the flag, which the accept
    // and the refusal both have to name, was thrown away.
    duelArbiterGuid_ = packet.readUInt64();
    duelChallengerGuid_ = packet.readUInt64();
    // The server sends this to both players. The one who issued the challenge
    // keeps the flag, to be able to call it off, and is not asked to accept it.
    // "You have requested a duel." is the challenger's line (pair 6).
    if (duelChallengerGuid_ == owner_.getPlayerGuid()) {
        pendingDuelRequest_ = false;
        owner_.systemGlobal("ERR_DUEL_REQUESTED");
        return;
    }
    duelChallengerName_.clear();
    auto entity = owner_.getEntityManager().getEntity(duelChallengerGuid_);
    if (auto* unit = dynamic_cast<Unit*>(entity.get()))
        duelChallengerName_ = unit->getName();
    if (duelChallengerName_.empty()) {
        auto nit = owner_.getPlayerNameCache().find(duelChallengerGuid_);
        if (nit != owner_.getPlayerNameCache().end()) duelChallengerName_ = nit->second;
    }
    if (duelChallengerName_.empty()) {
        char tmp[32];
        std::snprintf(tmp, sizeof(tmp), "0x%llX", static_cast<unsigned long long>(duelChallengerGuid_));
        duelChallengerName_ = tmp;
    }
    pendingDuelRequest_ = true;
    if (auto* ac = owner_.services().audioCoordinator)
        if (auto* sfx = ac->getUiSoundManager()) sfx->playTargetSelect();
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_REQUESTED", {duelChallengerName_});
}

void SocialHandler::handleDuelComplete(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    uint8_t started = packet.readUInt8();
    pendingDuelRequest_ = false;
    // Declined or withdrawn: "Duel cancelled." on the yellow info line, for
    // both duellists (pair 6).
    if (!started) owner_.infoGlobal("ERR_DUEL_CANCELLED");
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_FINISHED", {});
}

void SocialHandler::handleDuelWinner(network::Packet& packet) {
    if (!packet.hasRemaining(3)) return;
    uint8_t duelType = packet.readUInt8();
    std::string winner = packet.readString();
    std::string loser  = packet.readString();
    // "Edricf has defeated Edrikf in a duel" (pair 6); %1$s winner, %2$s loser.
    owner_.systemGlobal(duelType == 1 ? "DUEL_WINNER_RETREAT" : "DUEL_WINNER_KNOCKOUT", {winner, loser});
}

// ============================================================
// Party / Raid
// ============================================================

void SocialHandler::inviteToGroup(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Refused before sending, on the error line only (pair 6).
    if (const auto* self = owner_.getActiveCharacter();
        self && strcasecmp(self->name.c_str(), playerName.c_str()) == 0) {
        owner_.errorGlobal("ERR_INVITE_SELF");
        return;
    }
    LOG_WARNING(">>> Sending CMSG_GROUP_INVITE to '", playerName, "'");
    auto packet = GroupInvitePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::acceptGroupInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    LOG_WARNING(">>> Sending CMSG_GROUP_ACCEPT");
    pendingGroupInvite = false;
    acceptedGroupInvite_ = true;
    auto packet = GroupAcceptPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::declineGroupInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingGroupInvite = false;
    auto packet = GroupDeclinePacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::acceptArenaTeamInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_ACCEPT));
    owner_.getSocket()->send(packet);
}

void SocialHandler::declineArenaTeamInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_DECLINE));
    owner_.getSocket()->send(packet);
}

// The four arena team commands that had no sender. Every one is the team id
// and, for three of them, a player name - the shape AzerothCore reads in
// ArenaTeamHandler.cpp: `recvData >> arenaTeamId >> name`. Disband and the two
// invite answers below were already built; these four were named by the
// interface's own popups and slash commands and reached bindings with nothing
// behind them, so the buttons closed and nothing happened.
void SocialHandler::arenaTeamInvite(uint32_t teamId, const std::string& name) {
    if (teamId == 0 || name.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_INVITE));
    packet.writeUInt32(teamId);
    packet.writeString(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::arenaTeamLeave(uint32_t teamId) {
    if (teamId == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_LEAVE));
    packet.writeUInt32(teamId);
    owner_.getSocket()->send(packet);
}

void SocialHandler::arenaTeamRemove(uint32_t teamId, const std::string& name) {
    if (teamId == 0 || name.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_REMOVE));
    packet.writeUInt32(teamId);
    packet.writeString(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::arenaTeamSetLeader(uint32_t teamId, const std::string& name) {
    if (teamId == 0 || name.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_LEADER));
    packet.writeUInt32(teamId);
    packet.writeString(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::disbandArenaTeam(uint32_t teamId) {
    if (teamId == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_DISBAND));
    packet.writeUInt32(teamId);
    owner_.getSocket()->send(packet);
}

void SocialHandler::reportMailSpam(uint64_t senderGuid, uint32_t mailId) {
    if (senderGuid == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_COMPLAIN));
    packet.writeUInt8(0);              // 0 = mail, 1 = chat
    packet.writeUInt64(senderGuid);
    packet.writeUInt32(0);
    packet.writeUInt32(mailId);
    packet.writeUInt32(0);
    owner_.getSocket()->send(packet);
}

void SocialHandler::leaveGroup() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GroupDisbandPacket::build();
    owner_.getSocket()->send(packet);
    leftGroupByRequest_ = isInGroup();
    // A raid is left when the server's empty roster arrives; handleGroupList
    // fires what native fires then (measured as the leaver).
    if (groupIsRaid(partyData.groupType)) return;
    partyData = GroupListData{};
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("GROUP_ROSTER_UPDATE", {});
        owner_.addonEventCallbackRef()("PARTY_MEMBERS_CHANGED", {});
    }
}

void SocialHandler::convertToRaid() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Refused without a word, as 2.4.3 does when ungrouped, not the leader,
    // or already a raid (pair 6).
    if (!isInGroup() || partyData.leaderGuid != owner_.getPlayerGuid() ||
        groupIsRaid(partyData.groupType)) {
        return;
    }
    auto packet = GroupRaidConvertPacket::build();
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent CMSG_GROUP_RAID_CONVERT");
}

void SocialHandler::sendSetLootMethod(uint32_t method, uint32_t threshold, uint64_t masterLooterGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = SetLootMethodPacket::build(method, threshold, masterLooterGuid);
    owner_.getSocket()->send(packet);
    LOG_INFO("sendSetLootMethod: method=", method, " threshold=", threshold);
}

// The server checks that this player leads the group and that the target is in
// it, so there is nothing to validate here beyond having a guid to send.
void SocialHandler::setGuildBankTabText(uint8_t tab, const std::string& text) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildBankSetTabTextPacket::build(tab, text);
    owner_.getSocket()->send(packet);
}

void SocialHandler::channelModeration(Opcode op, const std::string& channelName,
                                     const std::string& targetName,
                                     bool allowEmptyTarget) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // An empty second string is meaningless for the moderation commands - there
    // is no player called nothing - but it is how a channel password is
    // cleared, so that one caller says it means it.
    if (channelName.empty() || (targetName.empty() && !allowEmptyTarget)) return;
    auto packet = ChannelModerationPacket::build(op, channelName, targetName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::promoteToLeader(uint64_t guid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (guid == 0) return;
    auto packet = GroupSetLeaderPacket::build(guid);
    owner_.getSocket()->send(packet);
}

void SocialHandler::uninvitePlayer(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty()) return;
    auto packet = GroupUninvitePacket::build(playerName);
    owner_.getSocket()->send(packet);
    // The roster that follows prints "X leaves the party.".
}

// CMSG_LOOT_METHOD carries all three settings together, so changing one means
// resending the other two as they stand. The master looter is only meaningful
// for method 2 and is sent as an empty guid otherwise.
// Removes the lowest rank, which is what the server does with this - it takes
// no index, so there is nothing to get wrong about which one goes.
void SocialHandler::delGuildRank() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildDelRankPacket::build();
    owner_.getSocket()->send(packet);
    requestGuildRoster();
}

void SocialHandler::setLootMethod(uint8_t method, uint64_t masterGuid, uint8_t threshold) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_LOOT_METHOD));
    packet.writeUInt32(method);
    packet.writeUInt64(method == 2 ? masterGuid : 0);
    packet.writeUInt32(threshold);
    owner_.getSocket()->send(packet);
}

// MSG_PARTY_ASSIGNMENT: which assignment (0 main tank, 1 main assist), whether
// it is being given or taken away, and who.
void SocialHandler::setPartyAssignment(uint8_t assignment, uint64_t guid, bool apply) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (guid == 0) return;
    network::Packet packet(wireOpcode(Opcode::MSG_PARTY_ASSIGNMENT));
    packet.writeUInt8(assignment);
    packet.writeUInt8(apply ? 1 : 0);
    packet.writeUInt64(guid);
    owner_.getSocket()->send(packet);
}

// Move a raid member into a different group of eight. The server takes the
// player's name and the destination group as a zero-based index, while the raid
// UI counts its groups from one.
void SocialHandler::setRaidSubgroup(const std::string& playerName, uint8_t group) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty() || group < 1 || group > 8) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_CHANGE_SUB_GROUP));
    packet.writeString(playerName);
    packet.writeUInt8(static_cast<uint8_t>(group - 1));
    owner_.getSocket()->send(packet);
}

// Exchange two raid members' places. Used when the destination group is already
// full, which is why it is a separate packet rather than two moves.
void SocialHandler::swapRaidSubgroup(const std::string& firstName, const std::string& secondName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (firstName.empty() || secondName.empty()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_SWAP_SUB_GROUP));
    packet.writeString(firstName);
    packet.writeString(secondName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::leaveParty() {
    // Delegates to leaveGroup which handles both the packet send AND local
    // state cleanup (clearing partyData, firing addon events). Previously
    // this method only sent the packet, leaving the client thinking it was
    // still in a group until the server pushed a group list update.
    leaveGroup();
}

void SocialHandler::setMainTank(uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (targetGuid == 0) { owner_.raiseUiError("You must have a target selected."); return; }
    setPartyAssignment(0, targetGuid, true);
}

void SocialHandler::setMainAssist(uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (targetGuid == 0) { owner_.raiseUiError("You must have a target selected."); return; }
    setPartyAssignment(1, targetGuid, true);
}

void SocialHandler::clearMainTank() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    uint64_t guid = owner_.getTargetGuid();
    if (guid == 0) {
        for (const auto& m : partyData.members) {
            if (m.flags & 0x02u) { guid = m.guid; break; }
        }
    }
    if (guid == 0 && (partyData.flags & 0x02u)) guid = owner_.getPlayerGuid();
    if (guid != 0) setPartyAssignment(0, guid, false);
}

void SocialHandler::clearMainAssist() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    uint64_t guid = owner_.getTargetGuid();
    if (guid == 0) {
        for (const auto& m : partyData.members) {
            if (m.flags & 0x04u) { guid = m.guid; break; }
        }
    }
    if (guid == 0 && (partyData.flags & 0x04u)) guid = owner_.getPlayerGuid();
    if (guid != 0) setPartyAssignment(1, guid, false);
}

void SocialHandler::setRaidMarkLocally(uint64_t guid, uint8_t icon) {
    // Mirrors what the server does for a group: an icon is unique, and a unit
    // carries at most one mark, so placing one clears any previous holder.
    if (icon == 0xFF) {
        for (uint32_t i = 0; i < kRaidMarkCount; ++i) {
            if (raidTargetGuids_[i] == guid) raidTargetGuids_[i] = 0;
        }
    } else if (icon < kRaidMarkCount) {
        for (uint32_t i = 0; i < kRaidMarkCount; ++i) {
            if (raidTargetGuids_[i] == guid) raidTargetGuids_[i] = 0;
        }
        raidTargetGuids_[icon] = guid;
    } else {
        return;
    }
    owner_.fireAddonEvent("RAID_TARGET_UPDATE", {});
}

void SocialHandler::setRaidMark(uint64_t guid, uint8_t icon) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Raid marks are group state on the server: it drops MSG_RAID_TARGET_UPDATE
    // from an ungrouped player and broadcasts nothing back, so a solo mark used
    // to do nothing at all. Apply it locally instead - a deliberate divergence
    // from Blizzlike behaviour, since a solo player marking their own targets
    // harms nobody and the alternative is a feature that cannot be used, or
    // tested, without a second player. Joining a group later is safe: the
    // server's full list is authoritative and replaces these marks wholesale.
    if (!isInGroup()) {
        setRaidMarkLocally(guid, icon);
        return;
    }
    if (icon == 0xFF) {
        for (int i = 0; i < 8; ++i) {
            if (raidTargetGuids_[i] == guid) {
                auto packet = RaidTargetUpdatePacket::build(static_cast<uint8_t>(i), 0);
                owner_.getSocket()->send(packet);
                break;
            }
        }
    } else if (icon < 8) {
        auto packet = RaidTargetUpdatePacket::build(icon, guid);
        owner_.getSocket()->send(packet);
    }
}

void SocialHandler::setSavedInstanceExtend(uint32_t mapId, uint32_t difficulty, bool extend) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // uint32 mapId, uint32 difficulty, uint8 toggle - HandleSetSavedInstanceExtend.
    // The server ignores it unless the bind is permanent and the flag actually
    // changes, so there is nothing to check here that it does not check better.
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_SAVED_INSTANCE_EXTEND));
    packet.writeUInt32(mapId);
    packet.writeUInt32(difficulty);
    packet.writeUInt8(extend ? 1 : 0);
    owner_.getSocket()->send(packet);
}

void SocialHandler::requestRaidInfo() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = RequestRaidInfoPacket::build();
    owner_.getSocket()->send(packet);
    // Not said in chat. The interface asks for this at every login - it is what
    // fills the Raid Info panel - so the line was three words of noise in the
    // first frame of every session, describing a request nobody made. The
    // player-facing answer belongs to whoever asked: /raidinfo prints what came
    // back, and the panel draws it.
    LOG_INFO("CMSG_REQUEST_RAID_INFO: asked for saved instance lockouts");
}

// ============================================================
// Group Handlers
// ============================================================

void SocialHandler::handleGroupInvite(network::Packet& packet) {
    GroupInviteResponseData data;
    const bool hasCanAccept = !isPreWotlk();
    if (!GroupInviteResponseParser::parse(packet, data, hasCanAccept)) return;

    // The leading byte is not decoration: AzerothCore sends this same opcode
    // with a zero in it to say "you were invited and it could not be offered,
    // because you are already in a group" - its own comment beside the write,
    // and the interface carries Blizzard's sentence for exactly that case
    // (ERR_INVITED_ALREADY_IN_GROUP_SS).
    //
    // It was read off the wire and then ignored, so that refusal raised the
    // accept/decline popup, played the invitation sound and left an invite
    // pending that the server would never honour. Answering it is a refusal,
    // not an offer.
    if (!data.canAccept) {
        owner_.systemGlobal("ERR_INVITED_ALREADY_IN_GROUP_SS", {data.inviterName, data.inviterName});
        return;
    }

    pendingGroupInvite = true;
    pendingInviterName = data.inviterName;
    // "[Edricf] has invited you to join a group." in chat, nothing on the
    // error line (pair 6).
    owner_.systemGlobal("ERR_INVITED_TO_GROUP_SS", {data.inviterName, data.inviterName});
    if (auto* ac = owner_.services().audioCoordinator)
        if (auto* sfx = ac->getUiSoundManager()) sfx->playQuestActivate();
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("PARTY_INVITE_REQUEST", {data.inviterName});
}

void SocialHandler::handleGroupDecline(network::Packet& packet) {
    GroupDeclineData data;
    if (!GroupDeclineResponseParser::parse(packet, data)) return;
    owner_.systemGlobal("ERR_DECLINE_GROUP_S", {data.playerName});
}

void SocialHandler::requestPartyMemberStats(uint64_t memberGuid) {
    if (memberGuid == 0 || memberGuid == owner_.getPlayerGuid() || !owner_.getSocket()) return;
    const bool inGroup = std::any_of(partyData.members.begin(), partyData.members.end(),
        [memberGuid](const auto& m) { return m.guid == memberGuid; });
    if (!inGroup) return;
    network::Packet request(wireOpcode(Opcode::CMSG_REQUEST_PARTY_MEMBER_STATS));
    request.writeUInt64(memberGuid);
    owner_.getSocket()->send(request);
}

void SocialHandler::requestAllPartyMemberStats() {
    if (!owner_.getSocket()) return;
    for (const auto& m : partyData.members) {
        if (m.guid == 0 || m.guid == owner_.getPlayerGuid()) continue;
        network::Packet request(wireOpcode(Opcode::CMSG_REQUEST_PARTY_MEMBER_STATS));
        request.writeUInt64(m.guid);
        owner_.getSocket()->send(request);
    }
}

void SocialHandler::handleGroupList(network::Packet& packet) {
    const bool hasRoles = isActiveExpansion("wotlk");
    const bool hasBattleGroupFlag = isActiveExpansion("tbc");
    const uint8_t prevLootMethod = partyData.lootMethod;
    const uint8_t prevLootThreshold = partyData.lootThreshold;
    const uint64_t prevLooter = partyData.looterGuid;
    const uint64_t previousLeader = partyData.leaderGuid;
    const bool wasInGroup = !partyData.isEmpty();
    const bool wasRaid = wasInGroup && groupIsRaid(partyData.groupType);
    GroupListData next;
    if (!GroupListParser::parse(packet, next, hasRoles, hasBattleGroupFlag)) return;
    const auto previousMembers = partyData.members;
    for (auto& member : next.members) {
        const auto previous = std::find_if(partyData.members.begin(), partyData.members.end(),
            [&](const auto& old) { return old.guid == member.guid; });
        if (previous == partyData.members.end()) continue;
        // Roster packets replace identity/status, not the independently updated
        // health and position snapshot. Keep that snapshot through roster churn.
        auto retained = *previous;
        retained.name = member.name;
        retained.isOnline = member.isOnline;
        retained.subGroup = member.subGroup;
        retained.flags = member.flags;
        retained.roles = member.roles;
        retained.onlineStatus = (retained.onlineStatus & ~0x0001u) | (member.isOnline ? 1u : 0u);
        member = std::move(retained);
    }
    partyData = std::move(next);

    // The roster carries online state in isOnline; the per-member stat updates
    // carry it in the onlineStatus bitmask. Seed the bitmask from the roster so
    // both readers agree until the first SMSG_PARTY_MEMBER_STATS arrives -
    // partyData was just reset, so every onlineStatus is otherwise zero and
    // every member would read as offline.
    for (auto& m : partyData.members) {
        if (m.isOnline) m.onlineStatus |= 0x0001;
    }
    // The roster has no health/power fields. Seed the party cache even
    // when a member is outside object visibility or changing maps.
    requestAllPartyMemberStats();

    const bool nowInGroup = !partyData.isEmpty();
    const bool nowRaid = nowInGroup && groupIsRaid(partyData.groupType);
    // Arrivals and departures as 2.4.3 prints them from the roster (pair 6,
    // _experiments/20261118T074332Z.chatlines_native):
    //   inviter: "Edricf joins the party." when the invitee accepts; the one
    //     who accepted prints no joins line.
    //   the one left behind - the other left, or was removed, or removed us
    //     from a group of two (the realm disbands it with an empty roster):
    //     "Edricf leaves the party."
    //   the one who left prints "You leave the group." from the party result
    //     (handlePartyCommandResult) and no line per member.
    //   party -> raid: "You have joined a raid group."; leaving a raid: "You
    //     have left the raid group." after "You leave the group."
    // In a raid a member arriving or going is ERR_RAID_MEMBER_ADDED_S /
    // ERR_RAID_MEMBER_REMOVED_S (not observed: two characters only).
    const bool quietDepartures = leftGroupByRequest_ || (!nowInGroup && removedFromGroup_);
    if (wasInGroup) {
        for (const auto& old : previousMembers) {
            if (old.guid == owner_.getPlayerGuid() || old.name.empty()) continue;
            const bool stays = std::any_of(partyData.members.begin(), partyData.members.end(),
                [&](const auto& m) { return m.guid == old.guid; });
            if (!stays && !quietDepartures)
                owner_.systemGlobal(wasRaid ? "ERR_RAID_MEMBER_REMOVED_S" : "ERR_LEFT_GROUP_S", {old.name});
        }
    }
    if (nowInGroup && !(acceptedGroupInvite_ && !wasInGroup)) {
        for (const auto& m : partyData.members) {
            if (m.guid == owner_.getPlayerGuid() || m.name.empty()) continue;
            const bool known = std::any_of(previousMembers.begin(), previousMembers.end(),
                [&](const auto& old) { return old.guid == m.guid; });
            if (!known)
                owner_.systemGlobal(nowRaid ? "ERR_RAID_MEMBER_ADDED_S" : "ERR_JOINED_GROUP_S", {m.name});
        }
    }
    if (nowInGroup || !wasInGroup) acceptedGroupInvite_ = false;
    if (!nowInGroup) {
        leftGroupByRequest_ = false;
        removedFromGroup_ = false;
        // Out of the group the check is gone, for the one who left and the
        // one left behind alike, without a line or an event (pair 5).
        resetReadyCheck();
    }
    owner_.refreshUnitHostility();
    if (!nowInGroup && wasInGroup) {
        LOG_INFO("Left group");
    } else if (nowInGroup && !wasInGroup) {
        LOG_INFO("Joined group with ", partyData.memberCount, " members");
        // The roster does not carry existing raid targets. Request the
        // authoritative icon list on join/reconnect before rendering marks.
        if (owner_.getSocket()) {
            network::Packet request(wireOpcode(Opcode::MSG_RAID_TARGET_UPDATE));
            request.writeUInt8(0xFF);
            owner_.getSocket()->send(request);
        }
    }
    if (nowInGroup) {
        // The original prints the loot rules whenever they change, and on
        // joining a group as well - both the inviter and the one who
        // accepted see "Looting changed to Group Loot." and "Loot threshold
        // set to Uncommon." (pair 6, _experiments/20261117T181500Z.
        // loot_method_money). GlobalStrings ERR_SET_LOOT_*, ITEM_QUALITYn_DESC.
        const bool joined = !wasInGroup;
        const bool methodChanged = joined || partyData.lootMethod != prevLootMethod;
        const bool thresholdChanged = joined || partyData.lootThreshold != prevLootThreshold;
        const bool masterChanged = partyData.lootMethod == 2 &&
            (methodChanged || partyData.looterGuid != prevLooter);
        if (methodChanged) {
            // LootMethod 0..4: free for all, round robin, master, group, need
            // before greed.
            static constexpr const char* kMethodLines[] = {"ERR_SET_LOOT_FREEFORALL", "ERR_SET_LOOT_ROUNDROBIN",
                "ERR_SET_LOOT_MASTER", "ERR_SET_LOOT_GROUP", "ERR_SET_LOOT_NBG"};
            if (partyData.lootMethod < 5) owner_.systemGlobal(kMethodLines[partyData.lootMethod]);
            else LOG_WARNING("Invalid loot method: ", unsigned(partyData.lootMethod));
        }
        if (masterChanged) {
            std::string name;
            if (partyData.looterGuid == owner_.getPlayerGuid()) {
                if (const auto* character = owner_.getActiveCharacter()) name = character->name;
            } else {
                for (const auto& member : partyData.members)
                    if (member.guid == partyData.looterGuid) name = member.name;
            }
            if (name.empty()) LOG_WARNING("Loot master name missing for GUID ", partyData.looterGuid);
            else owner_.systemGlobal("ERR_NEW_LOOT_MASTER_S", {name});
        }
        if (thresholdChanged) {
            if (partyData.lootThreshold < 7)
                owner_.systemGlobal("ERR_SET_LOOT_THRESHOLD_S",
                    {GameHandler::globalArg("ITEM_QUALITY" + std::to_string(partyData.lootThreshold) + "_DESC")});
            else LOG_WARNING("Invalid loot threshold: ", unsigned(partyData.lootThreshold));
        }
        if (methodChanged || thresholdChanged || masterChanged)
            owner_.fireAddonEvent("PARTY_LOOT_METHOD_CHANGED", {});
    }
    // After the loot rules: a login inside a raid printed "Looting changed to
    // Group Loot.", "Loot threshold set to Uncommon.", "You have joined a raid
    // group." in that order (pair 6).
    if (nowRaid && !wasRaid) owner_.systemGlobal("ERR_RAID_YOU_JOINED");
    if (wasRaid && !nowRaid) owner_.systemGlobal("ERR_RAID_YOU_LEFT");
    // GetRaidRosterInfo answers class and fileName for members out of sight
    // from the name cache, as native does for a member it has never seen
    // (the name query response is the only packet carrying a class).
    for (const auto& m : partyData.members)
        if (m.guid != owner_.getPlayerGuid()) owner_.queryPlayerName(m.guid);
    if (owner_.addonEventCallbackRef() && wasRaid && !nowInGroup) {
        // Leaving a raid, whether the player left or the raid disbanded
        // around them: native fires RAID_ROSTER_UPDATE, RAID_TARGET_UPDATE,
        // PARTY_MEMBERS_CHANGED and no leader event, both as the one who
        // left and as the one left behind. The marks belonged to the group.
        owner_.addonEventCallbackRef()("RAID_ROSTER_UPDATE", {});
        raidTargetGuids_.fill(0);
        owner_.addonEventCallbackRef()("RAID_TARGET_UPDATE", {});
        raidMembersChangedPending_ = true;
        owner_.addonEventCallbackRef()("GROUP_ROSTER_UPDATE", {});
    } else if (owner_.addonEventCallbackRef() && groupIsRaid(partyData.groupType)) {
        // Native, for every raid roster (convert, join, leave, subgroup move,
        // assist, leader change, a member coming online): RAID_ROSTER_UPDATE,
        // then PARTY_LEADER_CHANGED and PARTY_MEMBERS_CHANGED, the leader
        // event even when the leader is unchanged. A swap (two rosters) gave
        // RAID_ROSTER_UPDATE twice and the other two once, and a promotion
        // (SMSG_GROUP_SET_LEADER then a roster) gave one leader event, so the
        // two party events are fired once per frame from
        // flushDeferredRaidEvents
        // (_experiments/20261118T000639Z.raid_roster/measurements.log).
        owner_.addonEventCallbackRef()("RAID_ROSTER_UPDATE", {});
        raidLeaderChangedPending_ = true;
        raidMembersChangedPending_ = true;
        owner_.addonEventCallbackRef()("GROUP_ROSTER_UPDATE", {});
        owner_.addonEventCallbackRef()("PLAYER_ROLES_ASSIGNED", {});
    } else if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("GROUP_ROSTER_UPDATE", {});
        owner_.addonEventCallbackRef()("PARTY_MEMBERS_CHANGED", {});
        if (partyData.leaderGuid != previousLeader)
            owner_.addonEventCallbackRef()("PARTY_LEADER_CHANGED", {});
        // The roles came with this roster and UnitGroupRolesAssigned reads them
        // straight out of it. The player frame draws its tank or healer badge
        // on this event and nothing else, so the roles were parsed, readable,
        // and never shown.
        owner_.addonEventCallbackRef()("PLAYER_ROLES_ASSIGNED", {});
    }
}

void SocialHandler::handleGroupUninvite(network::Packet& packet) {
    (void)packet;
    partyData = GroupListData{};
    resetReadyCheck();
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("GROUP_ROSTER_UPDATE", {});
        owner_.addonEventCallbackRef()("PARTY_MEMBERS_CHANGED", {});
        owner_.addonEventCallbackRef()("RAID_ROSTER_UPDATE", {});
    }
    // The empty roster follows; it names nobody as leaving.
    removedFromGroup_ = true;
    owner_.systemGlobal("ERR_UNINVITE_YOU");
}

// The realm's PartyResult values are the GlobalStrings names of the lines
// 2.4.3 prints, all in chat (pair 6: "Cannot find player 'Nobodyxyz'.",
// "You aren't in a party.", "Edricf is not in your instance."). Success
// prints for an invitation that went out ("You have invited Edricf to join
// your group.") and for leaving ("You leave the group.": the realm names the
// leaver); the empty-named success that answers a raid conversion prints
// nothing.
void SocialHandler::handlePartyCommandResult(network::Packet& packet) {
    PartyCommandResultData data;
    if (!PartyCommandResultParser::parse(packet, data)) return;
    if (data.result == PartyResult::OK) {
        if (data.name.empty()) return;
        if (data.command == PartyCommand::INVITE) owner_.systemGlobal("ERR_INVITE_PLAYER_S", {data.name});
        else if (data.command == PartyCommand::LEAVE) owner_.systemGlobal("ERR_LEFT_GROUP_YOU");
        return;
    }
    const char* name = nullptr;
    switch (data.result) {
        case PartyResult::BAD_PLAYER_NAME:        name = "ERR_BAD_PLAYER_NAME_S"; break;
        case PartyResult::TARGET_NOT_IN_GROUP:    name = "ERR_TARGET_NOT_IN_GROUP_S"; break;
        case PartyResult::TARGET_NOT_IN_INSTANCE: name = "ERR_TARGET_NOT_IN_INSTANCE_S"; break;
        case PartyResult::GROUP_FULL:             name = "ERR_GROUP_FULL"; break;
        case PartyResult::ALREADY_IN_GROUP:       name = "ERR_ALREADY_IN_GROUP_S"; break;
        case PartyResult::NOT_IN_GROUP:           name = "ERR_NOT_IN_GROUP"; break;
        case PartyResult::NOT_LEADER:             name = "ERR_NOT_LEADER"; break;
        case PartyResult::PLAYER_WRONG_FACTION:   name = "ERR_PLAYER_WRONG_FACTION"; break;
        case PartyResult::IGNORING_YOU:           name = "ERR_IGNORING_YOU_S"; break;
        case PartyResult::LFG_PENDING:            name = "ERR_LFG_PENDING"; break;
        case PartyResult::INVITE_RESTRICTED:      name = "ERR_INVITE_RESTRICTED"; break;
        default: break;
    }
    if (!name) {
        LOG_ERROR("SMSG_PARTY_COMMAND_RESULT: unknown result ", static_cast<uint32_t>(data.result));
        return;
    }
    const std::string pattern = owner_.globalString(name);
    owner_.systemGlobal(name, globalStringHasConversions(pattern) ? std::vector<std::string>{data.name}
                                                                  : std::vector<std::string>{});
}

void SocialHandler::handlePartyMemberStats(network::Packet& packet, bool isFull) {
    auto remaining = [&]() { return packet.getRemainingSize(); };
    const bool isWotLK = isActiveExpansion("wotlk");

    // TBC full and incremental updates both begin with a packed GUID.
    // Only Wrath's full update carries the leading arena byte.
    if (isFull && isWotLK) { if (remaining() < 1) return; packet.readUInt8(); }

    if (remaining() < 1) return;
    uint64_t memberGuid = packet.readPackedGuid();
    if (remaining() < 4) return;
    uint32_t updateFlags = packet.readUInt32();

    game::GroupMember* member = nullptr;
    for (auto& m : partyData.members) {
        if (m.guid == memberGuid) { member = &m; break; }
    }
    if (!member) { packet.skipAll(); return; }

    // Track the online transition so it can be announced once the packet is
    // fully read. isOnline is what the Lua bindings read; onlineStatus is what
    // this client's own panels read. Both describe the same fact, so keep them
    // in step here - otherwise UnitIsConnected answers with the stale roster
    // snapshot for as long as the group lasts.
    const bool wasOnline = (member->onlineStatus & 0x0001) != 0;
    bool onlineChanged = false;
    // What the unit events compare against: 2.4.3 announces a value that
    // moved, not a flag that was sent. A member's relog sends every flag and
    // native fired only UNIT_MANA for the mana that changed (pair 13).
    const auto before = *member;
    if (updateFlags & 0x0001) {
        if (remaining() >= 2) {
            member->onlineStatus = packet.readUInt16();
            const bool nowOnline = (member->onlineStatus & 0x0001) != 0;
            member->isOnline = nowOnline ? 1 : 0;
            onlineChanged = (nowOnline != wasOnline);
        }
    }
    bool needFullRefresh = false;
    if (updateFlags & 0x0002) {
        if (isWotLK) { if (remaining() >= 4) member->curHealth = packet.readUInt32(); }
        else {
            if (remaining() >= 2) {
                member->curHealth = packet.readUInt16();
                // Pre-WotLK party stats encode health as uint16. If a delta CUR_HP
                // arrives without MAX_HP while maxHealth still holds a 32-bit value
                // mirrored from an in-view entity (e.g. > 65535 HP), keep maxHealth
                // in the same 16-bit wire domain and request a full snapshot.
                if (!(updateFlags & 0x0004) && member->maxHealth > 0xFFFFu) {
                    member->maxHealth = static_cast<uint16_t>(member->maxHealth);
                    if (!isFull) needFullRefresh = true;
                }
            }
        }
    }
    if (updateFlags & 0x0004) {
        if (isWotLK) { if (remaining() >= 4) member->maxHealth = packet.readUInt32(); }
        else { if (remaining() >= 2) member->maxHealth = packet.readUInt16(); }
    }
    if (updateFlags & 0x0008) { if (remaining() >= 1) member->powerType = packet.readUInt8(); }
    if (updateFlags & 0x0010) { if (remaining() >= 2) member->curPower = packet.readUInt16(); }
    if (updateFlags & 0x0020) { if (remaining() >= 2) member->maxPower = packet.readUInt16(); }
    if (updateFlags & 0x0040) { if (remaining() >= 2) member->level = packet.readUInt16(); }
    if (updateFlags & 0x0080) { if (remaining() >= 2) member->zoneId = packet.readUInt16(); }
    if (updateFlags & 0x0100) {
        if (remaining() >= 4) {
            member->posX = static_cast<int16_t>(packet.readUInt16());
            member->posY = static_cast<int16_t>(packet.readUInt16());
        }
    }
    if (updateFlags & 0x0200) {
        if (remaining() >= 8) {
            uint64_t auraMask = packet.readUInt64();
            const bool tbc = isActiveExpansion("tbc");
            // Into the cache UnitBuff/UnitDebuff read (SpellHandler's). These
            // were written to a GameHandler map nothing reads, so a party
            // member out of view showed no auras from this packet at all, and
            // one who had been in view kept whatever the update fields last
            // said - the debuffs of a fight stayed on the party frame.
            const bool cacheable = memberGuid != 0 && memberGuid != owner_.getPlayerGuid() &&
                                   owner_.getSpellHandler() != nullptr;
            if (isWotLK) {
                std::vector<AuraSlot> newAuras;
                for (int i = 0; i < 64; ++i) {
                    if (!(auraMask & (uint64_t(1) << i))) continue;
                    if (remaining() < 5) break;
                    AuraSlot a;
                    a.level = static_cast<uint8_t>(i);
                    a.spellId = packet.readUInt32();
                    a.flags   = packet.readUInt8();
                    if (a.spellId != 0) newAuras.push_back(a);
                }
                if (cacheable) owner_.getSpellHandler()->mirrorAurasByGuid(memberGuid, newAuras);
            } else {
                // CMaNGOS BuildPartyMemberStatsChangedPacket: the mask names
                // the slots that changed since the last update, each followed
                // by its UNIT_FIELD_AURA spell (uint16, 0 = the aura is gone)
                // and, in TBC, its UNIT_FIELD_AURAFLAGS byte. Only the _FULL
                // packet lists every aura. Reading it as a replacement list
                // and without the TBC flag byte dropped the other auras on
                // each change, misread every slot after the first, and could
                // not express a removal at all - a party member's debuffs
                // stayed on the frame after the fight.
                uint32_t memberBytes2 = 0;
                if (const uint16_t ufBytes2 = fieldIndex(UF::UNIT_FIELD_BYTES_2); ufBytes2 != 0xFFFF) {
                    if (auto ent = owner_.getEntityManager().getEntity(memberGuid)) {
                        memberBytes2 = ent->getField(ufBytes2);
                    }
                }
                const int positiveSlots = preWotlkPositiveAuraSlots(tbc, memberBytes2);
                std::vector<AuraSlot> slots;
                if (!isFull) {
                    if (const auto* known = owner_.getUnitAuras(memberGuid)) slots = *known;
                }
                slots.resize(64);
                for (int i = 0; i < 64; ++i) {
                    if (!(auraMask & (uint64_t(1) << i))) continue;
                    if (remaining() < (tbc ? 3u : 2u)) break;
                    const uint32_t spellId = packet.readUInt16();
                    const uint8_t auraFlags = tbc ? packet.readUInt8() : 0;
                    AuraSlot& slot = slots[static_cast<size_t>(i)];
                    if (spellId == 0) { slot = AuraSlot{}; continue; }
                    if (slot.spellId != spellId) slot = AuraSlot{};
                    slot.spellId = spellId;
                    slot.level = static_cast<uint8_t>(i);
                    slot.flags = static_cast<uint8_t>((auraFlags & ~0x80u) | (i >= positiveSlots ? 0x80u : 0u));
                }
                if (cacheable) owner_.getSpellHandler()->mirrorAurasByGuid(memberGuid, slots);
            }
        }
    }
    if (updateFlags & 0x0400) {
        if (remaining() >= 8) {
            member->petGuid = packet.readUInt64();
            if (member->petGuid == 0) {
                if (before.petGuid != 0 && owner_.getSpellHandler()) {
                    owner_.getSpellHandler()->mirrorAurasByGuid(before.petGuid, {});
                }
                member->petName.clear();
                member->petDisplayId = 0;
                member->petCurHealth = 0;
                member->petMaxHealth = 0;
                member->petPowerType = 0;
                member->petCurPower = 0;
                member->petMaxPower = 0;
            }
        }
    }
    if (updateFlags & 0x0800) { if (remaining() > 0) member->petName = packet.readString(); }
    if (updateFlags & 0x1000) { if (remaining() >= 2) member->petDisplayId = packet.readUInt16(); }
    if (updateFlags & 0x2000) {
        if (isWotLK) { if (remaining() >= 4) member->petCurHealth = packet.readUInt32(); }
        else { if (remaining() >= 2) member->petCurHealth = packet.readUInt16(); }
    }
    if (updateFlags & 0x4000) {
        if (isWotLK) { if (remaining() >= 4) member->petMaxHealth = packet.readUInt32(); }
        else { if (remaining() >= 2) member->petMaxHealth = packet.readUInt16(); }
    }
    if (updateFlags & 0x8000) { if (remaining() >= 1) member->petPowerType = packet.readUInt8(); }
    if (updateFlags & 0x10000) { if (remaining() >= 2) member->petCurPower = packet.readUInt16(); }
    if (updateFlags & 0x20000) { if (remaining() >= 2) member->petMaxPower = packet.readUInt16(); }
    if (updateFlags & 0x40000) {
        if (remaining() >= 8) {
            uint64_t petAuraMask = packet.readUInt64();
            const bool tbc = isActiveExpansion("tbc");
            const bool petCacheable = member->petGuid != 0 && owner_.getSpellHandler() != nullptr;
            if (isWotLK) {
                std::vector<AuraSlot> petAuras;
                for (int i = 0; i < 64; ++i) {
                    if (!(petAuraMask & (uint64_t(1) << i))) continue;
                    if (remaining() < 5) break;
                    AuraSlot a;
                    a.level = static_cast<uint8_t>(i);
                    a.spellId = packet.readUInt32();
                    a.flags = packet.readUInt8();
                    if (a.spellId != 0) petAuras.push_back(a);
                }
                if (petCacheable) owner_.getSpellHandler()->mirrorAurasByGuid(member->petGuid, petAuras);
            } else {
                uint32_t petBytes2 = 0;
                if (const uint16_t ufBytes2 = fieldIndex(UF::UNIT_FIELD_BYTES_2);
                    ufBytes2 != 0xFFFF && member->petGuid != 0) {
                    if (auto ent = owner_.getEntityManager().getEntity(member->petGuid)) {
                        petBytes2 = ent->getField(ufBytes2);
                    }
                }
                const int positiveSlots = preWotlkPositiveAuraSlots(tbc, petBytes2);
                std::vector<AuraSlot> petSlots;
                if (!isFull && member->petGuid == before.petGuid) {
                    if (const auto* known = owner_.getUnitAuras(member->petGuid)) petSlots = *known;
                }
                petSlots.resize(64);
                for (int i = 0; i < 64; ++i) {
                    if (!(petAuraMask & (uint64_t(1) << i))) continue;
                    if (remaining() < (tbc ? 3u : 2u)) break;
                    const uint32_t spellId = packet.readUInt16();
                    const uint8_t auraFlags = tbc ? packet.readUInt8() : 0;
                    AuraSlot& slot = petSlots[static_cast<size_t>(i)];
                    if (spellId == 0) { slot = AuraSlot{}; continue; }
                    if (slot.spellId != spellId) slot = AuraSlot{};
                    slot.spellId = spellId;
                    slot.level = static_cast<uint8_t>(i);
                    slot.flags = static_cast<uint8_t>((auraFlags & ~0x80u) | (i >= positiveSlots ? 0x80u : 0u));
                }
                if (petCacheable) owner_.getSpellHandler()->mirrorAurasByGuid(member->petGuid, petSlots);
            }
        }
    }
    if (isWotLK && (updateFlags & 0x80000)) { if (remaining() >= 4) packet.readUInt32(); }

    member->hasPartyStats = true;
    LOG_DEBUG("Party stats guid=", memberGuid, " online=", static_cast<unsigned>(member->isOnline),
              " zone=", member->zoneId, " serverXY=", member->posX, ",", member->posY,
              " flags=", updateFlags);
    if (needFullRefresh) requestPartyMemberStats(memberGuid);

    if (owner_.addonEventCallbackRef()) {
        // The per-power names, as for a unit in view (entity_controller.cpp):
        // the party frame's mana bar registers UNIT_MANA, UNIT_RAGE and
        // UNIT_ENERGY. UNIT_POWER is Cataclysm's; sent here, a member out of
        // sight had a mana bar that never moved while UnitMana("party1") rose
        // every five seconds.
        static constexpr const char* kPowerEvents[5] = {
            "UNIT_MANA", "UNIT_RAGE", "UNIT_FOCUS", "UNIT_ENERGY", "UNIT_HAPPINESS"};
        static constexpr const char* kMaxPowerEvents[5] = {
            "UNIT_MAXMANA", "UNIT_MAXRAGE", "UNIT_MAXFOCUS", "UNIT_MAXENERGY", "UNIT_MAXHAPPINESS"};
        const bool healthMoved = onlineChanged || member->curHealth != before.curHealth ||
                                 member->maxHealth != before.maxHealth;
        const bool pvpChanged = ((member->onlineStatus ^ before.onlineStatus) & (0x0002u | 0x0010u)) != 0;
        const bool petChanged = member->petGuid != before.petGuid;
        const bool powerKnown = member->powerType < 5;
        // In 2.4.3's order (pair 13): a member's level-up is UNIT_LEVEL,
        // UNIT_HEALTH, UNIT_MAXHEALTH; a shift into Cat Form UNIT_DISPLAYPOWER,
        // UNIT_ENERGY, UNIT_MAXENERGY.
        for (const auto& unitId : groupUnitTokens(partyData, owner_.getPlayerGuid(), memberGuid)) {
            if (member->level != before.level) owner_.addonEventCallbackRef()("UNIT_LEVEL", {unitId});
            if (healthMoved) owner_.addonEventCallbackRef()("UNIT_HEALTH", {unitId});
            if (member->maxHealth != before.maxHealth) owner_.addonEventCallbackRef()("UNIT_MAXHEALTH", {unitId});
            if (member->powerType != before.powerType) owner_.addonEventCallbackRef()("UNIT_DISPLAYPOWER", {unitId});
            if (powerKnown && member->curPower != before.curPower)
                owner_.addonEventCallbackRef()(kPowerEvents[member->powerType], {unitId});
            if (powerKnown && member->maxPower != before.maxPower)
                owner_.addonEventCallbackRef()(kMaxPowerEvents[member->powerType], {unitId});
            if (updateFlags & 0x0200) owner_.addonEventCallbackRef()("UNIT_AURA", {unitId});
            if (pvpChanged) owner_.addonEventCallbackRef()("UNIT_FACTION", {unitId});
            if (petChanged) owner_.addonEventCallbackRef()("UNIT_PET", {unitId});
        }
        if (member->petGuid != 0) {
            const bool petPowerKnown = member->petPowerType < 5;
            for (const auto& petUnitId : groupPetUnitTokens(partyData, owner_.getPlayerGuid(), memberGuid)) {
                if (petChanged || member->petName != before.petName)
                    owner_.addonEventCallbackRef()("UNIT_NAME_UPDATE", {petUnitId});
                if (petChanged || member->petCurHealth != before.petCurHealth ||
                    member->petMaxHealth != before.petMaxHealth)
                    owner_.addonEventCallbackRef()("UNIT_HEALTH", {petUnitId});
                if (petChanged || member->petMaxHealth != before.petMaxHealth)
                    owner_.addonEventCallbackRef()("UNIT_MAXHEALTH", {petUnitId});
                if (petChanged || member->petPowerType != before.petPowerType)
                    owner_.addonEventCallbackRef()("UNIT_DISPLAYPOWER", {petUnitId});
                if (petPowerKnown && (petChanged || member->petCurPower != before.petCurPower))
                    owner_.addonEventCallbackRef()(kPowerEvents[member->petPowerType], {petUnitId});
                if (petPowerKnown && (petChanged || member->petMaxPower != before.petMaxPower))
                    owner_.addonEventCallbackRef()(kMaxPowerEvents[member->petPowerType], {petUnitId});
                if (updateFlags & 0x40000) owner_.addonEventCallbackRef()("UNIT_AURA", {petUnitId});
            }
        }
        // Fired without arguments, as the retail client does - the interface
        // re-reads the whole roster rather than acting on one member. Not
        // gated on unitId: the player's own stats resolve to no unit token,
        // and a member dropping is worth announcing either way.
        if (onlineChanged) {
            owner_.addonEventCallbackRef()(
                member->isOnline ? "PARTY_MEMBER_ENABLE" : "PARTY_MEMBER_DISABLE", {});
        }
    }
}

// ============================================================
// Guild Handlers
// ============================================================

void SocialHandler::handleGuildInfo(network::Packet& packet) {
    GuildInfoData data;
    if (!GuildInfoParser::parse(packet, data)) return;
    if (!data.guildName.empty()) {
        if (const uint32_t gid = ownGuildId(); gid != 0) {
            rememberGuildName(gid, data.guildName);
            if (guildName_.empty()) guildName_ = data.guildName;
        }
    }
    guildInfoData_ = data;
    // /ginfo (CMSG_GUILD_INFO) prints two system chat lines in 2.4.3:
    //   GUILD_NAME_TEMPLATE ("Guild: %s")
    //   GUILD_INFO_TEMPLATE ("Guild created %d-%d-%d, %d players, %d accounts")
    if (guildInfoRequested_) {
        guildInfoRequested_ = false;
        if (!data.guildName.empty()) {
            owner_.systemGlobal("GUILD_NAME_TEMPLATE", {data.guildName});
        }
        owner_.systemGlobal("GUILD_INFO_TEMPLATE", {
            std::to_string(data.createdMonth),
            std::to_string(data.createdDay),
            std::to_string(data.createdYear),
            std::to_string(data.numMembers),
            std::to_string(data.numAccounts),
        });
    }
}

void SocialHandler::handleGuildRoster(network::Packet& packet) {
    GuildRosterData data;
    if (!owner_.getPacketParsers()->parseGuildRoster(packet, data)) return;
    guildRoster_ = std::move(data);
    hasGuildRoster_ = true;

    // A roster is only sent to a member, so this is the server saying so.
    //
    // Joining mid-session left every record of membership untouched: the
    // character list's guild id was taken at login and the guild name is only
    // written for a character that already had one. So the social window's
    // guild tab stayed empty for a player who had just accepted an invite, and
    // stayed empty until the next login.
    const bool newlyIn = !inGuild_;
    inGuild_ = true;
    if (guildName_.empty() && !joinedGuildName_.empty()) {
        guildName_ = joinedGuildName_;
    }
    if (guildName_.empty()) {
        // The name comes from the guild's own query, which needs the id - and
        // the id is on the player now that the server has moved them.
        if (const uint32_t id = ownGuildId()) queryGuildInfo(id);
    }
    // A guild member is not in GuildRecruitment: 2.4.3 left it the moment
    // its character joined a guild ("Left Channel: [4. GuildRecruitment -
    // City]", pair 11).
    if (newlyIn) {
        if (auto* chat = owner_.getChatHandler()) chat->leaveBuiltinChannels(ChatHandler::kChannelNoGuild);
    }
    if (newlyIn && owner_.addonEventCallbackRef()) {
        // What the social window listens for to rebuild its guild tab. Without
        // it the frame has a roster and no idea it is meant to draw one.
        owner_.addonEventCallbackRef()("PLAYER_GUILD_UPDATE", {});
    }
    // False: the roster in hand is the fresh one, so nothing should ask again.
    // The argument is "you may request a roster", and every reader answers it
    // with `if arg1 then GuildRoster() end` - friendsframe, the guild bank and
    // the calendar all do exactly that. Sending true here would have each of
    // them request a roster, whose reply would fire this again, forever.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {eventBool(false)});
}

// CMSG_GUILD_RANK rewrites the rank whole: id, rights, name, gold per day, then
// six pairs of bank tab rights and slots. Everything it carries has to be sent,
// which is why the caller stages from the rank's current values rather than
// from nothing - a field left at zero here is not "unchanged", it is revoked.
void SocialHandler::saveGuildRank(uint32_t rankId, uint32_t rights, const std::string& rankName,
                                  uint32_t goldLimit, const uint32_t* tabRights,
                                  const uint32_t* tabSlots) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildRankPacket::build(rankId, rights, rankName, goldLimit, tabRights, tabSlots);
    owner_.getSocket()->send(packet);
    requestGuildRoster();
}

uint32_t SocialHandler::getPlayerGuildRankIndex() const {
    if (!hasGuildRoster_) return 0xFFFFFFFFu;
    const uint64_t me = owner_.getPlayerGuid();
    for (const auto& m : guildRoster_.members)
        if (m.guid == me) return m.rankIndex;
    return 0xFFFFFFFFu;
}

uint32_t SocialHandler::getPlayerGuildRankRights() const {
    const uint32_t idx = getPlayerGuildRankIndex();
    if (idx >= guildRoster_.ranks.size()) return 0;
    return guildRoster_.ranks[idx].rights;
}

void SocialHandler::handleGuildQueryResponse(network::Packet& packet) {
    GuildQueryResponseData data;
    if (!owner_.getPacketParsers()->parseGuildQueryResponse(packet, data)) return;
    bool emblemChanged = false;
    if (data.guildId != 0) {
        pendingGuildNameQueries_.erase(data.guildId);
        if (!data.guildName.empty()) {
            rememberGuildName(data.guildId, data.guildName);
        }
        auto prevIt = guildQueryCache_.find(data.guildId);
        emblemChanged = (prevIt == guildQueryCache_.end()) ||
                        prevIt->second.emblemStyle != data.emblemStyle ||
                        prevIt->second.emblemColor != data.emblemColor ||
                        prevIt->second.borderStyle != data.borderStyle ||
                        prevIt->second.borderColor != data.borderColor ||
                        prevIt->second.backgroundColor != data.backgroundColor;
        guildQueryCache_[data.guildId] = data;
    }
    // Ours when it names the guild this character is actually in - which is
    // the player's own field once they have joined one, not the character
    // list's copy from login.
    const bool isLocalGuild = (ownGuildId() != 0 && ownGuildId() == data.guildId);
    if (isLocalGuild) {
        const bool wasUnknown = guildName_.empty();
        guildName_ = data.guildName;
        guildQueryData_ = data;
        guildRankNames_.clear();
        for (const auto& rankName : data.rankNames) guildRankNames_.push_back(rankName);
        if (wasUnknown && !guildName_.empty()) {
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PLAYER_GUILD_UPDATE", {});
        }
        if (emblemChanged && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("GUILDTABARD_UPDATE", {});
        }
    }
    if (data.guildId != 0 && emblemChanged) {
        ++guildEmblemGeneration_;
        owner_.notifyGuildEmblemChanged(data.guildId);
    }
}

// Returns true only when the member's cached online state actually changes (and updates
// it), so callers announce genuine online/offline transitions and silently drop the
// redundant SIGNED_ON flood the server emits at login for already-online members.
bool SocialHandler::guildMemberOnlineTransition(const std::string& name, bool nowOnline) {
    for (auto& m : guildRoster_.members) {
        if (m.name == name) {
            if (m.online == nowOnline) return false;
            m.online = nowOnline;
            return true;
        }
    }
    return true;  // not in the cached roster yet - announce rather than swallow
}

void SocialHandler::handleGuildEvent(network::Packet& packet) {
    GuildEventData data;
    if (!GuildEventParser::parse(packet, data)) return;

    // What the game prints for each, in its own words (ERR_GUILD_* and the
    // friend list's online and offline lines) and as a system line. These went
    // out as guild chat with no sender, and the interface puts the player's own
    // name on a local line without one: "[Guild] [You]: [Guild] Coggs has come
    // online."
    std::string msg;
    bool guildLine = false;  // the MOTD, which is the one that is guild chat
    bool selfRemoved = false;
    switch (data.eventType) {
        case GuildEvent::PROMOTION:
            if (data.numStrings >= 3)
                owner_.systemGlobal("ERR_GUILD_PROMOTE_SSS", {data.strings[0], data.strings[1], data.strings[2]});
            break;
        case GuildEvent::DEMOTION:
            if (data.numStrings >= 3)
                owner_.systemGlobal("ERR_GUILD_DEMOTE_SSS", {data.strings[0], data.strings[1], data.strings[2]});
            break;
        case GuildEvent::MOTD:
            // The interface writes this one itself, from the GUILD_MOTD event
            // fired further down: chatframe.lua formats GUILD_MOTD_TEMPLATE
            // and adds it. Only the client's own window needs a line here.
            if (data.numStrings >= 1 && !ui::frameXmlOwns(ui::UiElement::Chat)) {
                msg = "Guild Message of the Day: " + data.strings[0];
                guildLine = true;
            }
            break;
        case GuildEvent::JOINED:
            if (data.numStrings >= 1)
                owner_.systemGlobal("ERR_GUILD_JOIN_S", {data.strings[0]});
            break;
        case GuildEvent::LEFT:
            if (data.numStrings >= 1)
                owner_.systemGlobal("ERR_GUILD_LEAVE_S", {data.strings[0]});
            break;
        case GuildEvent::REMOVED:
            // The member removed, then who removed them - the order the server
            // sends and ERR_GUILD_REMOVE_SS reads them in.
            if (data.numStrings >= 2)
                owner_.systemGlobal("ERR_GUILD_REMOVE_SS", {data.strings[0], data.strings[1]});
            if (const Character* ch = owner_.getActiveCharacter();
                ch && data.numStrings >= 1 && data.strings[0] == ch->name) {
                selfRemoved = true;
                onGuildLeft();
                joinedGuildName_.clear();
                guildName_.clear();
                guildRankNames_.clear();
                guildRoster_ = GuildRosterData{};
                hasGuildRoster_ = false;
                guildQueryData_ = GuildQueryResponseData{};
                if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PLAYER_GUILD_UPDATE", {});
            }
            break;
        case GuildEvent::LEADER_IS:
            if (data.numStrings >= 1)
                owner_.systemGlobal("ERR_GUILD_LEADER_IS_S", {data.strings[0]});
            break;
        case GuildEvent::LEADER_CHANGED:
            if (data.numStrings >= 2)
                owner_.systemGlobal("ERR_GUILD_LEADER_CHANGED_SS", {data.strings[0], data.strings[1]});
            break;
        case GuildEvent::DISBANDED:
            owner_.systemGlobal("ERR_GUILD_DISBANDED", {});
            onGuildLeft();
            joinedGuildName_.clear();
            guildName_.clear();
            guildRankNames_.clear();
            guildRoster_ = GuildRosterData{};
            hasGuildRoster_ = false;
            guildQueryData_ = GuildQueryResponseData{};
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PLAYER_GUILD_UPDATE", {});
            break;
        case GuildEvent::SIGNED_ON:
            // Only announce a real offline→online transition. On login the server floods
            // SIGNED_ON for members the roster already lists as online; suppressing those
            // (state unchanged) matches the real client and stops the guild-chat spam.
            //
            // ...and only when the player wants to hear about it at all. Guild
            // Member Notify is offered by the panel and was read by nothing, so
            // a large guild announced every arrival and departure whatever it
            // said. The transition is still tracked when the message is
            // suppressed - the roster's idea of who is online is not the
            // player's idea of what is worth reading.
            if (data.numStrings >= 1 && guildMemberOnlineTransition(data.strings[0], true) &&
                addons::storedCVarValue("guildMemberNotify", addons::guildMemberNotifyDefault(isActiveExpansion("tbc"))) != "0")
                msg = "|Hplayer:" + data.strings[0] + "|h[" + data.strings[0] + "]|h has come online.";
            break;
        case GuildEvent::SIGNED_OFF:
            if (data.numStrings >= 1 && guildMemberOnlineTransition(data.strings[0], false) &&
                addons::storedCVarValue("guildMemberNotify", addons::guildMemberNotifyDefault(isActiveExpansion("tbc"))) != "0")
                msg = data.strings[0] + " has gone offline.";
            break;
        // The bank's half of the event list. The server broadcasts these to
        // every member whenever anyone touches the bank, so they are frequent,
        // and not one of them is a chat line - they carry the figures the bank
        // panel reads back through its own API. Unhandled, a guild with an
        // active bank filled guild chat with "Guild event 17: 000000000051451B".
        case GuildEvent::BANK_MONEY_SET:
        case GuildEvent::BANK_TAB_AND_MONEY:
            if (data.numStrings >= 1)
                owner_.setGuildBankMoney(guildEventMoney(data.strings[0]));
            break;
        case GuildEvent::BANK_BAG_SLOTS_CHANGED:
        case GuildEvent::BANK_TAB_PURCHASED:
        case GuildEvent::BANK_TAB_UPDATED:
        case GuildEvent::BANK_TEXT_CHANGED:
        case GuildEvent::TABARD_CHANGED:
        case GuildEvent::RANK_UPDATED:
        case GuildEvent::RANK_DELETED:
            // Silent here; the interface events they mean are fired below.
            break;
        default: {
            // Not a chat line either: an event this client does not know is a
            // gap in this switch, and guild chat is not where that belongs.
            // Once per type - these arrive as often as the bank ones do, and a
            // log that repeats itself answers nothing a single line does not.
            static bool warned[256] = {};
            if (!warned[data.eventType]) {
                warned[data.eventType] = true;
                LOG_WARNING("SMSG_GUILD_EVENT: unhandled type ", static_cast<int>(data.eventType),
                            " strings=", static_cast<int>(data.numStrings),
                            data.numStrings >= 1 ? (" first=" + data.strings[0]) : std::string());
            }
            break;
        }
    }

    if (!msg.empty()) {
        MessageChatData chatMsg;
        chatMsg.type = guildLine ? ChatType::GUILD : ChatType::SYSTEM;
        chatMsg.language = ChatLanguage::UNIVERSAL;
        chatMsg.message = msg;
        owner_.addLocalChatMessage(chatMsg);
    }

    // Whether this client is about to ask for a fresh roster itself, which is
    // the switch at the end of this function. The event's argument is the
    // negation: "nobody has asked, so you may". Working it out once and using
    // it in both places is the point - FrameXML requesting when the client
    // already has costs a second roster for a large guild, and FrameXML not
    // requesting when the client has not leaves every guild panel drawing from
    // a copy that no longer says who is online.
    const bool clientWillRequest = !selfRemoved && hasGuildRoster_ && (
        data.eventType == GuildEvent::PROMOTION ||
        data.eventType == GuildEvent::DEMOTION ||
        data.eventType == GuildEvent::JOINED ||
        data.eventType == GuildEvent::LEFT ||
        data.eventType == GuildEvent::REMOVED ||
        data.eventType == GuildEvent::LEADER_CHANGED ||
        // A rank added, renamed or deleted only reaches the client in the
        // roster: SMSG_GUILD_ROSTER is what carries the rank list, and every
        // panel that names a rank reads it from there.
        data.eventType == GuildEvent::RANK_UPDATED ||
        data.eventType == GuildEvent::RANK_DELETED);

    if (owner_.addonEventCallbackRef()) {
        switch (data.eventType) {
            case GuildEvent::MOTD:
                owner_.addonEventCallbackRef()("GUILD_MOTD", {data.numStrings >= 1 ? data.strings[0] : ""});
                break;
            case GuildEvent::SIGNED_ON: case GuildEvent::SIGNED_OFF:
            case GuildEvent::PROMOTION: case GuildEvent::DEMOTION:
            case GuildEvent::JOINED: case GuildEvent::LEFT:
            case GuildEvent::REMOVED: case GuildEvent::LEADER_CHANGED:
            case GuildEvent::DISBANDED:
            case GuildEvent::RANK_UPDATED: case GuildEvent::RANK_DELETED:
                // Somebody joined, left, was promoted or signed on, and the
                // roster this client holds no longer says so. The server sends
                // the event and not a new roster, so the request has to come
                // from somewhere. Signing on and off is the case nothing
                // covered: the switch below does not request for those, so a
                // member who had just come online stayed grey until something
                // else asked.
                owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE",
                                               {eventBool(!clientWillRequest)});
                break;
            // The bank panel's own events, which are what these types mean.
            // GuildBankFrame_OnEvent returns early unless the frame is
            // visible, so firing them while it is shut costs nothing.
            case GuildEvent::TABARD_CHANGED:
                owner_.addonEventCallbackRef()("GUILDTABARD_UPDATE", {});
                break;
            case GuildEvent::BANK_BAG_SLOTS_CHANGED:
                owner_.addonEventCallbackRef()("GUILDBANKBAGSLOTS_CHANGED", {});
                break;
            case GuildEvent::BANK_TAB_PURCHASED:
            case GuildEvent::BANK_TAB_UPDATED:
            case GuildEvent::BANK_TAB_AND_MONEY:
                // The money half of 18 went through setGuildBankMoney above,
                // which fires GUILDBANK_UPDATE_MONEY when the figure moved.
                owner_.addonEventCallbackRef()("GUILDBANK_UPDATE_TABS", {});
                break;
            case GuildEvent::BANK_TEXT_CHANGED:
                // The tab, as the server counts them from zero and the panel
                // counts them from one. It answers by querying the new text.
                if (data.numStrings >= 1)
                    owner_.addonEventCallbackRef()(
                        "GUILDBANK_TEXT_CHANGED",
                        {std::to_string(std::strtol(data.strings[0].c_str(), nullptr, 10) + 1)});
                break;
            default: break;
        }
    }

    // A new tabard is in the guild query, not the roster, so it is the query
    // that has to be asked again for the emblem to change.
    if (data.eventType == GuildEvent::TABARD_CHANGED) {
        if (const uint32_t id = ownGuildId()) queryGuildInfo(id);
    }
    // Refresh tab headers/contents live when another member buys or edits a
    // tab while the guild bank vault is already open.
    if (owner_.isGuildBankOpen() &&
        (data.eventType == GuildEvent::BANK_TAB_PURCHASED ||
         data.eventType == GuildEvent::BANK_TAB_UPDATED ||
         data.eventType == GuildEvent::BANK_TAB_AND_MONEY)) {
        owner_.queryGuildBankTab(owner_.getGuildBankActiveTab());
    }

    if (clientWillRequest) requestGuildRoster();
}

void SocialHandler::handleGuildInvite(network::Packet& packet) {
    GuildInviteResponseData data;
    if (!GuildInviteResponseParser::parse(packet, data)) return;
    pendingGuildInvite_ = true;
    pendingGuildInviterName_ = data.inviterName;
    pendingGuildInviteGuildName_ = data.guildName;
    // The party invitation's guild twin, ERR_INVITED_TO_GUILD_SSS, in chat
    // beside UIParent's popup (not observed natively).
    owner_.systemGlobal("ERR_INVITED_TO_GUILD_SSS", {data.inviterName, data.inviterName, data.guildName});
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("GUILD_INVITE_REQUEST", {data.inviterName, data.guildName});
}

void SocialHandler::handleGuildCommandResult(network::Packet& packet) {
    GuildCommandResultData data;
    if (!GuildCommandResultParser::parse(packet, data)) return;
    if (data.errorCode == 0) {
        // Whether the player's own membership changed, which is a different
        // question from whether the command worked: inviting someone succeeds
        // without altering anything the panels read.
        bool membershipChanged = false;
        switch (data.command) {
            // Typecommand (CMaNGOS Guild.h): GUILD_CREATE_S 0, GUILD_INVITE_S 1,
            // GUILD_QUIT_S 3 - each its GlobalStrings line with the name.
            case 0:
                owner_.systemGlobal("ERR_GUILD_CREATE_S", {data.name});
                membershipChanged = true;
                break;
            case 1:
                owner_.systemGlobal("ERR_GUILD_INVITE_S", {data.name});
                break;
            case 3:
                owner_.systemGlobal("ERR_GUILD_QUIT_S", {data.name});
                onGuildLeft();
                joinedGuildName_.clear();
                guildName_.clear(); guildRankNames_.clear();
                guildRoster_ = GuildRosterData{}; hasGuildRoster_ = false;
                guildQueryData_ = GuildQueryResponseData{};
                membershipChanged = true;
                break;
            case 0x0E:
                owner_.systemGlobal("ERR_GUILD_FOUNDER_S", {data.name});
                membershipChanged = true;
                break;
            default: break;
        }
        // Leaving a guild emptied the name, the ranks and the whole roster and
        // told nobody, so the interface's guild tab kept showing the guild the
        // player had just left - every row of it, until something else
        // happened to fire a roster update. PLAYER_GUILD_UPDATE is what
        // friendsframe and the paperdoll re-check IsInGuild on.
        //
        // The roster event carries false, which is the established contract
        // here: every reader answers a true with `if arg1 then GuildRoster()
        // end`, and the reply to that would fire this again without end.
        if (membershipChanged && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("PLAYER_GUILD_UPDATE", {});
            owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {eventBool(false)});
        }
        return;
    }
    // CommandErrors (CMaNGOS Guild.h) are named for their GlobalStrings
    // lines; the _S ones take the name the result carries.
    const char* name = nullptr;
    switch (data.errorCode) {
        case 0x01: name = "ERR_GUILD_INTERNAL"; break;
        case 0x02: name = "ERR_ALREADY_IN_GUILD"; break;
        case 0x03: name = "ERR_ALREADY_IN_GUILD_S"; break;
        case 0x04: name = "ERR_INVITED_TO_GUILD"; break;
        case 0x05: name = "ERR_ALREADY_INVITED_TO_GUILD_S"; break;
        case 0x06: name = "ERR_GUILD_NAME_INVALID"; break;
        case 0x07: name = "ERR_GUILD_NAME_EXISTS_S"; break;
        case 0x08:
            // Both ERR_GUILD_LEADER_LEAVE and ERR_GUILD_PERMISSIONS share 0x08;
            // CMaNGOS distinguishes them by Typecommand (GUILD_QUIT_S = 3).
            name = (data.command == 3) ? "ERR_GUILD_LEADER_LEAVE" : "ERR_GUILD_PERMISSIONS";
            break;
        case 0x09: name = "ERR_GUILD_PLAYER_NOT_IN_GUILD"; break;
        case 0x0A: name = "ERR_GUILD_PLAYER_NOT_IN_GUILD_S"; break;
        case 0x0B: name = "ERR_GUILD_PLAYER_NOT_FOUND_S"; break;
        case 0x0C: name = "ERR_GUILD_NOT_ALLIED"; break;
        case 0x0D: name = "ERR_GUILD_RANK_TOO_HIGH_S"; break;
        case 0x0E: name = "ERR_GUILD_RANK_TOO_LOW_S"; break;
        case 0x11: name = "ERR_GUILD_RANKS_LOCKED"; break;
        case 0x12: name = "ERR_GUILD_RANK_IN_USE"; break;
        case 0x13: name = "ERR_IGNORING_YOU_S"; break;
        case 0x18: name = "ERR_GUILD_WITHDRAW_LIMIT"; break;
        case 0x19: name = "ERR_GUILD_NOT_ENOUGH_MONEY"; break;
        case 0x1B: name = "ERR_GUILD_BANK_FULL"; break;
        case 0x1C: name = "ERR_ITEM_NOT_FOUND"; break;
        default: break;
    }
    if (!name) {
        LOG_WARNING("SMSG_GUILD_COMMAND_RESULT: no line for error ", data.errorCode, " (", data.name, ")");
        return;
    }
    const std::string pattern = owner_.globalString(name);
    owner_.systemGlobal(name, globalStringHasConversions(pattern) ? std::vector<std::string>{data.name}
                                                                  : std::vector<std::string>{});
}

void SocialHandler::handlePetitionShowlist(network::Packet& packet) {
    PetitionShowlistData data;
    if (!PetitionShowlistParser::parse(packet, data)) return;
    petitionNpcGuid_ = data.npcGuid;
    petitionCost_ = data.cost;
    // The whole offer, not just the first charter's price. An arena registrar
    // offers three and the panel prices whichever tab is open.
    petitionCharters_ = data.charters;
    showPetitionDialog_ = true;
    petitionIsGuildCharter_ = data.isGuildCharter();
    if (owner_.isGossipWindowOpen()) {
        owner_.closeGossip();
    }
    // The vendor panel opens on this. showPetitionDialog_ is what this
    // client's own dialog reads, and the interface's version was told
    // nothing, so walking up to a guild master or an arena registrar opened
    // one of the two windows and never the other.
    //
    // Two panels, one opcode: the guild registrar and the arena registrar are
    // told apart by which charter is on offer, not by what was sent. Firing
    // the arena event at a tabard designer put the wrong window on screen.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()(
            petitionIsGuildCharter_ ? "GUILD_REGISTRAR_SHOW" : "PETITION_VENDOR_SHOW", {});
        if (!petitionIsGuildCharter_) {
            for (const auto& c : petitionCharters_) {
                if (c.itemId != 0) owner_.ensureItemInfo(c.itemId);
            }
            owner_.addonEventCallbackRef()("PETITION_VENDOR_UPDATE", {});
        }
    }
}

void SocialHandler::closePetitionVendor() {
    if (!showPetitionDialog_) return;
    showPetitionDialog_ = false;
    petitionNpcGuid_ = 0;
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()(
            petitionIsGuildCharter_ ? "GUILD_REGISTRAR_CLOSED" : "PETITION_VENDOR_CLOSED", {});
    }
}

const PetitionInfo* SocialHandler::queryPetitionItem(uint64_t itemGuid) {
    const uint32_t id = static_cast<uint32_t>(itemGuid);
    if (const auto it = petitionItems_.find(id); it != petitionItems_.end())
        return it->second.guildName.empty() ? nullptr : &it->second;
    if (!owner_.getSocket() || itemGuid == 0) return nullptr;
    petitionItems_[id].petitionGuid = itemGuid;
    auto packet = PetitionQueryPacket::build(id, itemGuid);
    owner_.getSocket()->send(packet);
    return nullptr;
}

void SocialHandler::handlePetitionQueryResponse(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 12) return;
    const uint32_t petitionId = packet.readUInt32();
    const uint64_t ownerGuid = packet.readUInt64();
    std::string guildName = packet.readString();
    /*std::string body =*/ packet.readString();

    // Three words the reply carries that used to be skipped along with the
    // rest of it. The first is how many signatures the charter needs - nothing
    // else on the wire says, so signaturesRequired sat at its default of nine
    // for every charter, and the counter under the signature list read "x / 9"
    // whatever the realm was configured for. CanSignPetition compares against
    // the same number, so the Sign button stayed live past the real
    // requirement.
    //
    // The third tells a guild charter from an arena one: AzerothCore writes
    // zero for a guild and the team size otherwise. GetPetitionInfo answered
    // "guild" for everything, which is the wrong heading and the wrong
    // confirmation on all three arena charters.
    uint32_t needed = 0, arenaType = 0;
    if (rem() >= 12) {
        needed = packet.readUInt32();
        /*uint32_t neededAgain =*/ packet.readUInt32();
        arenaType = packet.readUInt32();
    }
    packet.skipAll();

    auto& item = petitionItems_[petitionId];
    item.ownerGuid = ownerGuid;
    item.guildName = guildName;
    item.signaturesRequired = needed;
    item.isArena = arenaType != 0;
    if (static_cast<uint32_t>(petitionInfo_.petitionGuid) != petitionId) return;
    petitionInfo_.ownerGuid = ownerGuid;
    petitionInfo_.guildName = guildName;
    if (needed > 0) petitionInfo_.signaturesRequired = needed;
    petitionInfo_.isArena = arenaType != 0;

    // Said again, because the frame was drawn when the signatures arrived and
    // everything above lands after it. Without this the charter keeps the
    // blank name and the placeholder count it opened with - the shape that
    // reads as "only right after reopening it".
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PETITION_SHOW", {});
}

void SocialHandler::handlePetitionShowSignatures(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 21) return;
    petitionInfo_ = PetitionInfo{};
    petitionSignedByMe_ = false;
    petitionInfo_.petitionGuid = packet.readUInt64();
    petitionInfo_.ownerGuid    = packet.readUInt64();
    const uint32_t petEntry    = packet.readUInt32();
    uint8_t sigCount           = packet.readUInt8();
    petitionInfo_.signatureCount = sigCount;
    petitionInfo_.signatures.reserve(sigCount);
    if (petitionInfo_.ownerGuid != 0 && owner_.lookupName(petitionInfo_.ownerGuid).empty()) {
        owner_.queryPlayerName(petitionInfo_.ownerGuid);
    }
    for (uint8_t i = 0; i < sigCount; ++i) {
        if (rem() < 12) break;
        PetitionSignature sig;
        sig.playerGuid = packet.readUInt64();
        /*uint32_t unk =*/ packet.readUInt32();
        if (sig.playerGuid != 0 && owner_.lookupName(sig.playerGuid).empty()) {
            owner_.queryPlayerName(sig.playerGuid);
        }
        if (sig.playerGuid == owner_.getPlayerGuid()) {
            petitionSignedByMe_ = true;
        }
        petitionInfo_.signatures.push_back(sig);
    }
    petitionInfo_.showUI = true;

    // Ask what this charter actually is. Everything the frame needs beyond the
    // signatures - the name, the number of signatures required, and whether it
    // is a guild or an arena charter - comes only from the query reply, and
    // this client never sent the query. The opcode was in the table and the
    // reply had a handler waiting for it; nothing ever asked, so the handler
    // never ran and the frame opened on a nameless charter needing nine
    // signatures whatever it was.
    if (owner_.getSocket()) {
        auto query = PetitionQueryPacket::build(petEntry, petitionInfo_.petitionGuid);
        owner_.getSocket()->send(query);
    }

    // The signature list frame opens on this. The petition is parsed and
    // stored above - showUI is what this client's own window reads - and the
    // interface's version was never told, so a charter could not be signed
    // through it.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PETITION_SHOW", {});
}

void SocialHandler::handlePetitionSignResults(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 20) return;
    uint64_t petGuid    = packet.readUInt64();
    uint64_t playerGuid = packet.readUInt64();
    uint32_t result     = packet.readUInt32();
    const bool isMe = (playerGuid == owner_.getPlayerGuid());
    switch (result) {
        // PetitionSigns (CMaNGOS Guild.h) -> ERR_PETITION_* lines.
        case 0:
            if (isMe) {
                owner_.systemGlobal("ERR_PETITION_SIGNED");
            } else if (const std::string& who = owner_.lookupName(playerGuid); !who.empty()) {
                owner_.systemGlobal("ERR_PETITION_SIGNED_S", {who});
            } else {
                owner_.queryPlayerName(playerGuid);
            }
            if (petitionInfo_.petitionGuid == petGuid) {
                bool alreadyPresent = false;
                for (const auto& s : petitionInfo_.signatures) {
                    if (s.playerGuid == playerGuid) { alreadyPresent = true; break; }
                }
                if (!alreadyPresent) {
                    petitionInfo_.signatureCount++;
                    PetitionSignature sig;
                    sig.playerGuid = playerGuid;
                    petitionInfo_.signatures.push_back(sig);
                }
                if (isMe) {
                    petitionSignedByMe_ = true;
                    petitionInfo_.showUI = false;
                    if (owner_.addonEventCallbackRef()) {
                        owner_.addonEventCallbackRef()("PETITION_CLOSED", {});
                    }
                } else if (petitionInfo_.showUI && owner_.addonEventCallbackRef()) {
                    owner_.addonEventCallbackRef()("PETITION_SHOW", {});
                }
            }
            break;
        case 1:
            owner_.systemGlobal("ERR_PETITION_ALREADY_SIGNED");
            if (isMe && petitionInfo_.petitionGuid == petGuid) {
                petitionSignedByMe_ = true;
                petitionInfo_.showUI = false;
                if (owner_.addonEventCallbackRef()) {
                    owner_.addonEventCallbackRef()("PETITION_CLOSED", {});
                }
            }
            break;
        case 2: owner_.systemGlobal("ERR_PETITION_IN_GUILD"); break;
        case 3: owner_.systemGlobal("ERR_PETITION_CREATOR"); break;
        case 4: owner_.systemGlobal("ERR_PETITION_NOT_SAME_SERVER"); break;
        default: LOG_WARNING("SMSG_PETITION_SIGN_RESULTS: unknown result ", result); break;
    }
}

void SocialHandler::handleTurnInPetitionResults(network::Packet& packet) {
    uint32_t result = 0;
    if (!TurnInPetitionResultsParser::parse(packet, result)) return;
    switch (result) {
        // PetitionTurns (CMaNGOS Guild.h). Success prints nothing here: the
        // guild's own creation result names it.
        case 0: break;
        case 2: owner_.systemGlobal("ERR_PETITION_IN_GUILD"); break;
        case 4: owner_.systemGlobal("ERR_PETITION_NOT_ENOUGH_SIGNATURES"); break;
        default: LOG_WARNING("SMSG_TURN_IN_PETITION_RESULTS: unknown result ", result); break;
    }
}

// ============================================================
// Server Info Handlers
// ============================================================

void SocialHandler::handleQueryTimeResponse(network::Packet& packet) {
    QueryTimeResponseData data;
    if (!QueryTimeResponseParser::parse(packet, data)) return;

    // The second word is how long until the daily quests reset -
    // GetNextDailyQuestsResetTime() minus now, in AzerothCore's own terms. It
    // was parsed and dropped, and GetQuestResetTime answered the time until
    // local midnight instead, with a comment saying this was a realm setting
    // nothing sends. It is sent, in the reply to a packet this client already
    // knew how to ask for.
    dailyResetOffset_ = data.timeOffset;
    dailyResetReceivedAt_ = time(nullptr);
    owner_.alignGameClockSeconds(data.serverTime);

    // Only /time says it out loud. The login-time ask is for the reset figure
    // and would otherwise greet every player with the clock.
    if (!announceServerTime_) return;
    announceServerTime_ = false;
    time_t serverTime = static_cast<time_t>(data.serverTime);
    const std::tm timeInfo = core::localTime(serverTime);
    char timeStr[64];
    strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeInfo);
    owner_.addSystemChatMessage("Server time: " + std::string(timeStr));
}

uint32_t SocialHandler::getSecondsUntilDailyReset() const {
    if (dailyResetOffset_ == 0 || dailyResetReceivedAt_ == 0) return 0;
    const auto elapsed = static_cast<int64_t>(time(nullptr) - dailyResetReceivedAt_);
    const int64_t left = static_cast<int64_t>(dailyResetOffset_) - elapsed;
    // Past the reset the answer is stale rather than negative; the next login
    // asks again. Zero reads as "not known", which is the honest answer.
    return left > 0 ? static_cast<uint32_t>(left) : 0;
}

void SocialHandler::handlePlayedTime(network::Packet& packet) {
    PlayedTimeData data;
    if (!PlayedTimeParser::parse(packet, data)) return;
    totalTimePlayed_ = data.totalTimePlayed;
    levelTimePlayed_ = data.levelTimePlayed;
    if (data.triggerMessage) {
        // TIME_PLAYED_MSG(totalTime, levelTime), in seconds, which is what
        // ChatFrame_SystemEventHandler dispatches to ChatFrame_DisplayTimePlayed
        // - the real client's own answer to /played, down to the localised
        // "days, hours, minutes, seconds" string. The server also sends played
        // time unasked at login, and triggerMessage is what tells the two
        // apart, so this stays inside it.
        owner_.fireAddonEvent("TIME_PLAYED_MSG",
                              {std::to_string(data.totalTimePlayed),
                               std::to_string(data.levelTimePlayed)});
        // ...and the hand-built lines below are what this client says when it
        // is drawing its own chat. With FrameXML drawing it they would be a
        // second, differently worded copy printed beside the real one - the
        // same shape as the gossip binder in quest_handler, where doing the
        // work here as well as letting the interface do it asked twice.
        if (ui::frameXmlOwns(ui::UiElement::Chat)) return;

        uint32_t totalDays = data.totalTimePlayed / 86400;
        uint32_t totalHours = (data.totalTimePlayed % 86400) / 3600;
        uint32_t totalMinutes = (data.totalTimePlayed % 3600) / 60;
        uint32_t levelDays = data.levelTimePlayed / 86400;
        uint32_t levelHours = (data.levelTimePlayed % 86400) / 3600;
        uint32_t levelMinutes = (data.levelTimePlayed % 3600) / 60;
        std::string totalMsg = "Total time played: ";
        if (totalDays > 0) totalMsg += std::to_string(totalDays) + " days, ";
        if (totalHours > 0 || totalDays > 0) totalMsg += std::to_string(totalHours) + " hours, ";
        totalMsg += std::to_string(totalMinutes) + " minutes";
        std::string levelMsg = "Time played this level: ";
        if (levelDays > 0) levelMsg += std::to_string(levelDays) + " days, ";
        if (levelHours > 0 || levelDays > 0) levelMsg += std::to_string(levelHours) + " hours, ";
        levelMsg += std::to_string(levelMinutes) + " minutes";
        owner_.addSystemChatMessage(totalMsg);
        owner_.addSystemChatMessage(levelMsg);
    }
}

void SocialHandler::handleWho(network::Packet& packet) {
    // TBC writes the gender byte too (CMaNGOS MiscHandler: race, gender,
    // zone); read without it the zone was the gender plus three bytes and
    // named no area, so the chat line ended in " - ".
    const bool hasGender = isActiveExpansion("wotlk") || isActiveExpansion("tbc");
    uint32_t displayCount = packet.readUInt32();
    uint32_t onlineCount = packet.readUInt32();
    whoResults_.clear();
    whoOnlineCount_ = onlineCount;
    for (uint32_t i = 0; i < displayCount; ++i) {
        if (packet.getReadPos() >= packet.getSize()) break;
        std::string playerName = packet.readString();
        std::string guildName = packet.readString();
        if (!packet.hasRemaining(12)) break;
        uint32_t level   = packet.readUInt32();
        uint32_t classId = packet.readUInt32();
        uint32_t raceId  = packet.readUInt32();
        if (hasGender && packet.hasRemaining(1)) packet.readUInt8();
        uint32_t zoneId = 0;
        if (packet.hasRemaining(4)) zoneId = packet.readUInt32();
        WhoEntry entry;
        entry.name = playerName; entry.guildName = guildName;
        entry.level = level; entry.classId = classId;
        entry.raceId = raceId; entry.zoneId = zoneId;
        whoResults_.push_back(std::move(entry));
    }
    // To the chat when nobody is showing a panel, which is what a stock client
    // does and what SetWhoToUI is for. FriendsFrame turns that on while its Who
    // tab is up and off again on the way out, so a /who typed into chat with
    // the panel closed printed nothing at all here: the rows were parsed,
    // stored, and kept.
    //
    // The formats are WoW's own, from globalstrings - and they are the
    // client's to print rather than the interface's, which is why no FrameXML
    // file formats them. The count line carries a |4 escape, which resolves on
    // the way to the screen.
    // "[Edrikf]: Level 70 Human Rogue - Blackwing Lair" per row, then "1
    // player total"; no match prints "0 players total" (pair 6).
    if (!whoToUI_) {
        for (const auto& e : whoResults_) {
            const std::string race = getRaceName(static_cast<Race>(e.raceId));
            const std::string cls = getClassName(static_cast<Class>(e.classId));
            const std::string zone = owner_.getWhoAreaName(e.zoneId);
            const std::string level = std::to_string(e.level);
            if (e.guildName.empty())
                owner_.systemGlobal("WHO_LIST_FORMAT", {e.name, e.name, level, race, cls, zone});
            else
                owner_.systemGlobal("WHO_LIST_GUILD_FORMAT", {e.name, e.name, level, race, cls, e.guildName, zone});
        }
        owner_.systemGlobal("WHO_NUM_RESULTS", {std::to_string(whoOnlineCount_)});
        // Printed answers do not reach the panel: FrameXML's WhoList_Update
        // ends in ShowUIPanel(FriendsFrame), so WHO_LIST_UPDATE here opened
        // the who list over every /who typed in chat, which 2.4.3 does not
        // (pair 6: "/who Edrikf" printed two lines and opened nothing).
        return;
    }

    // The who panel asked for this and redraws its rows on the answer coming
    // back. Every row was parsed and stored and only this client's own window
    // ever read them, so a /who through the interface filled a list nobody was
    // told about and the panel kept showing the previous search.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("WHO_LIST_UPDATE", {});
}

// ============================================================
// Social (Friend/Ignore/Random Roll) Handlers
// ============================================================

void SocialHandler::handleFriendList(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 1) return;
    uint8_t count = packet.readUInt8();
    owner_.contactsRef().erase(std::remove_if(owner_.contactsRef().begin(), owner_.contactsRef().end(),
        [](const ContactEntry& e){ return e.isFriend(); }), owner_.contactsRef().end());
    for (uint8_t i = 0; i < count && rem() >= 9; ++i) {
        uint64_t guid   = packet.readUInt64();
        uint8_t  status = packet.readUInt8();
        uint32_t area = 0, level = 0, classId = 0;
        if (status != 0 && rem() >= 12) {
            area    = packet.readUInt32();
            level   = packet.readUInt32();
            classId = packet.readUInt32();
        }
        owner_.friendGuidsRef().insert(guid);
        auto nit = owner_.getPlayerNameCache().find(guid);
        std::string name;
        if (nit != owner_.getPlayerNameCache().end()) {
            name = nit->second;
            owner_.friendsCacheRef()[name] = guid;
        } else {
            owner_.queryPlayerName(guid);
        }
        ContactEntry entry;
        entry.guid = guid; entry.name = name; entry.flags = 0x1;
        entry.status = status; entry.areaId = area; entry.level = level; entry.classId = classId;
        owner_.contactsRef().push_back(std::move(entry));
    }
    // The full list arrives in reply to this client asking for it, so it is the
    // "show" case as well as the "changed" case. SHOW additionally re-selects
    // the tab; UPDATE only refreshes the rows. A single friend going online
    // sends the status packet instead, and fires UPDATE alone.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("FRIENDLIST_UPDATE", {});
        owner_.addonEventCallbackRef()("FRIENDLIST_SHOW", {});
    }
}

void SocialHandler::handleContactList(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 8) { packet.skipAll(); return; }
    owner_.lastContactListMaskRef()  = packet.readUInt32();
    owner_.lastContactListCountRef() = packet.readUInt32();
    owner_.contactsRef().clear();
    for (uint32_t i = 0; i < owner_.lastContactListCountRef() && rem() >= 8; ++i) {
        uint64_t guid  = packet.readUInt64();
        if (rem() < 4) break;
        uint32_t flags = packet.readUInt32();
        std::string note = packet.readString();
        uint8_t status = 0; uint32_t areaId = 0, level = 0, classId = 0;
        if (flags & 0x1) {
            if (rem() < 1) break;
            status = packet.readUInt8();
            if (status != 0 && rem() >= 12) {
                areaId = packet.readUInt32(); level = packet.readUInt32(); classId = packet.readUInt32();
            }
            owner_.friendGuidsRef().insert(guid);
            auto nit = owner_.getPlayerNameCache().find(guid);
            if (nit != owner_.getPlayerNameCache().end()) owner_.friendsCacheRef()[nit->second] = guid;
            else owner_.queryPlayerName(guid);
        }
        ContactEntry entry;
        entry.guid = guid; entry.flags = flags; entry.note = std::move(note);
        entry.status = status; entry.areaId = areaId; entry.level = level; entry.classId = classId;
        // Ignored and muted players need their names as much as friends do:
        // the packet carries guids only, and the ignore list showed a row of
        // blanks (pair 11: native lists "Gearugsy", this listed "").
        if (flags & 0x2) owner_.ignoreListGuidsRef().insert(guid);
        auto nit = owner_.getPlayerNameCache().find(guid);
        if (nit != owner_.getPlayerNameCache().end()) {
            entry.name = nit->second;
            if (flags & 0x2) owner_.ignoreCacheRef()[entry.name] = guid;
        } else {
            owner_.queryPlayerName(guid);
        }
        owner_.contactsRef().push_back(std::move(entry));
    }
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("FRIENDLIST_UPDATE", {});
        owner_.addonEventCallbackRef()("FRIENDLIST_SHOW", {});
        if (owner_.lastContactListMaskRef() & 0x2) owner_.addonEventCallbackRef()("IGNORELIST_UPDATE", {});
        if (owner_.lastContactListMaskRef() & 0x4) owner_.addonEventCallbackRef()("MUTELIST_UPDATE", {});
    }
}

void SocialHandler::handleFriendStatus(network::Packet& packet) {
    FriendStatusData data;
    if (!FriendStatusParser::parse(packet, data)) return;

    // Single lookup - reuse iterator for name resolution and update/erase below
    auto cit = std::find_if(owner_.contactsRef().begin(), owner_.contactsRef().end(),
        [&](const ContactEntry& e){ return e.guid == data.guid; });

    // Look up player name: contacts_ (populated by SMSG_FRIEND_LIST) > playerNameCache
    std::string playerName;
    if (cit != owner_.contactsRef().end() && !cit->name.empty()) {
        playerName = cit->name;
    } else {
        auto it = owner_.getPlayerNameCache().find(data.guid);
        if (it != owner_.getPlayerNameCache().end()) playerName = it->second;
    }

    enum : uint8_t {
        kDbError = 0, kListFull = 1, kOnline = 2, kOffline = 3, kNotFound = 4,
        kRemoved = 5, kAddedOnline = 6, kAddedOffline = 7, kAlready = 8,
        kSelf = 9, kEnemy = 10, kIgnoreAdded = 0x0F, kIgnoreRemoved = 0x10,
        kMuteFull = 0x12, kMuteSelf = 0x13, kMuteNotFound = 0x14,
        kMuteAlready = 0x15, kMuteAdded = 0x16, kMuteRemoved = 0x17,
        kMuteAmbiguous = 0x18,
    };

    // Adding someone answers with their guid alone; until the name query comes
    // back, the name is the one this client asked for. The entry is created
    // below and kept the empty name it was given otherwise, and the friends
    // list drew a nameless offline row (pair 11).
    const bool adding = data.status == kAddedOnline || data.status == kAddedOffline ||
                        data.status == kIgnoreAdded || data.status == kMuteAdded;
    if (playerName.empty() && adding) {
        playerName = lastSocialRequestName_;
        owner_.queryPlayerName(data.guid);
    }

    // Only update friendsCache when we have a resolved name - inserting an empty
    // key creates a phantom entry that masks the real one when the name arrives.
    if (!playerName.empty()) {
        if (data.status == kOnline || data.status == kOffline ||
            data.status == kAddedOnline || data.status == kAddedOffline) {
            owner_.friendsCacheRef()[playerName] = data.guid;
        } else if (data.status == kRemoved) {
            owner_.friendsCacheRef().erase(playerName);
        }
    }

    // Which list changed, for the event 2.4.3 fires before its chat line
    // (pair 11: FRIENDLIST_UPDATE or IGNORELIST_UPDATE, then CHAT_MSG_SYSTEM).
    const char* listEvent = "FRIENDLIST_UPDATE";
    if (data.status == kRemoved) {
        owner_.friendGuidsRef().erase(data.guid);
        if (cit != owner_.contactsRef().end()) {
            cit->flags &= ~0x1u;
            if (cit->flags == 0) owner_.contactsRef().erase(cit);
        }
    } else if (data.status == kIgnoreAdded) {
        listEvent = "IGNORELIST_UPDATE";
        owner_.ignoreListGuidsRef().insert(data.guid);
        if (!playerName.empty()) owner_.ignoreCacheRef()[playerName] = data.guid;
        if (cit != owner_.contactsRef().end()) {
            cit->flags |= 0x2;
        } else {
            ContactEntry entry;
            entry.guid = data.guid; entry.name = playerName; entry.flags = 0x2;
            owner_.contactsRef().push_back(std::move(entry));
        }
    } else if (data.status == kIgnoreRemoved) {
        listEvent = "IGNORELIST_UPDATE";
        owner_.ignoreListGuidsRef().erase(data.guid);
        if (!playerName.empty()) owner_.ignoreCacheRef().erase(playerName);
        if (cit != owner_.contactsRef().end()) {
            cit->flags &= ~0x2u;
            if (cit->flags == 0) owner_.contactsRef().erase(cit);
        }
    } else if (data.status == kMuteAdded) {
        listEvent = "MUTELIST_UPDATE";
        if (cit != owner_.contactsRef().end()) {
            if (!playerName.empty() && playerName != "Unknown") cit->name = playerName;
            cit->flags |= 0x4;
        } else {
            ContactEntry entry;
            entry.guid = data.guid; entry.name = playerName; entry.flags = 0x4;
            owner_.contactsRef().push_back(std::move(entry));
        }
    } else if (data.status == kMuteRemoved) {
        listEvent = "MUTELIST_UPDATE";
        if (cit != owner_.contactsRef().end()) {
            cit->flags &= ~0x4u;
            if (cit->flags == 0) owner_.contactsRef().erase(cit);
        }
    } else if (data.status >= kMuteFull && data.status <= kMuteAmbiguous) {
        listEvent = "MUTELIST_UPDATE";
    } else if (data.status == kOnline || data.status == kOffline ||
               data.status == kAddedOnline || data.status == kAddedOffline) {
        owner_.friendGuidsRef().insert(data.guid);
        const bool nowOnline =
            (data.status == kOnline || data.status == kAddedOnline);
        // chatFlag is the FriendStatus bitmask the packet carries, and it is
        // what the friends list reads for away and busy. Offline results carry
        // no body, so the flags are cleared rather than left as they were.
        const uint8_t flags = nowOnline ? data.chatFlag : 0;
        if (cit != owner_.contactsRef().end()) {
            if (!playerName.empty() && playerName != "Unknown") cit->name = playerName;
            cit->flags |= 0x1;
            cit->status = flags;
            if (nowOnline) {
                cit->areaId = data.areaId;
                cit->level = data.level;
                cit->classId = data.classId;
            }
            if (!data.note.empty()) cit->note = data.note;
        } else {
            ContactEntry entry;
            entry.guid = data.guid; entry.name = playerName; entry.flags = 0x1;
            entry.status = flags;
            entry.note = data.note;
            entry.areaId = data.areaId; entry.level = data.level;
            entry.classId = data.classId;
            owner_.contactsRef().push_back(std::move(entry));
        }
    }
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()(listEvent, {});
    // SocialMgr's FriendsResult, each the GlobalStrings line 2.4.3 prints in
    // chat (pair 6: "Player not found.", "You can't put yourself on your
    // friend list.", "You can't ignore yourself."). The name for an answer
    // about someone not yet known is the one this client asked about.
    if (playerName.empty()) playerName = lastSocialRequestName_;
    const char* line = nullptr;
    bool named = false;
    bool twice = false;
    switch (data.status) {
        case kDbError:      line = "ERR_FRIEND_DB_ERROR"; break;
        case kListFull:     line = "ERR_FRIEND_LIST_FULL"; break;
        case kOnline:       line = "ERR_FRIEND_ONLINE_SS"; named = twice = true; break;
        case kOffline:      line = "ERR_FRIEND_OFFLINE_S"; named = true; break;
        case kNotFound:     line = "ERR_FRIEND_NOT_FOUND"; break;
        case kRemoved:      line = "ERR_FRIEND_REMOVED_S"; named = true; break;
        case kAddedOnline:
        case kAddedOffline: line = "ERR_FRIEND_ADDED_S"; named = true; break;
        case kAlready:      line = "ERR_FRIEND_ALREADY_S"; named = true; break;
        case kSelf:         line = "ERR_FRIEND_SELF"; break;
        case kEnemy:        line = "ERR_FRIEND_WRONG_FACTION"; break;
        case 0x0B:          line = "ERR_IGNORE_FULL"; break;
        case 0x0C:          line = "ERR_IGNORE_SELF"; break;
        case 0x0D:          line = "ERR_IGNORE_NOT_FOUND"; break;
        case 0x0E:          line = "ERR_IGNORE_ALREADY_S"; named = true; break;
        case 0x0F:          line = "ERR_IGNORE_ADDED_S"; named = true; break;
        case 0x10:          line = "ERR_IGNORE_REMOVED_S"; named = true; break;
        case 0x11:          line = "ERR_IGNORE_AMBIGUOUS"; break;
        case kMuteFull:     line = "ERR_VOICE_IGNORE_FULL"; break;
        case kMuteSelf:     line = "ERR_VOICE_IGNORE_SELF"; break;
        case kMuteNotFound: line = "ERR_VOICE_IGNORE_NOT_FOUND"; break;
        case kMuteAlready:  line = "ERR_VOICE_IGNORE_ALREADY_S"; named = true; break;
        case kMuteAdded:    line = "ERR_VOICE_IGNORE_ADDED_S"; named = true; break;
        case kMuteRemoved:  line = "ERR_VOICE_IGNORE_REMOVED_S"; named = true; break;
        case kMuteAmbiguous: line = "ERR_VOICE_IGNORE_AMBIGUOUS"; break;
        default:
            LOG_WARNING("SMSG_FRIEND_STATUS: no line for result ", static_cast<int>(data.status));
            break;
    }
    if (line && named && playerName.empty()) {
        LOG_ERROR("SMSG_FRIEND_STATUS ", static_cast<int>(data.status), ": no name for guid ", data.guid);
    } else if (line) {
        owner_.systemGlobal(line, !named ? std::vector<std::string>{}
                                  : twice ? std::vector<std::string>{playerName, playerName}
                                          : std::vector<std::string>{playerName});
    }
}

void SocialHandler::handleRandomRoll(network::Packet& packet) {
    RandomRollData data;
    if (!RandomRollParser::parse(packet, data)) return;
    // RANDOM_ROLL_RESULT, "Edrikf rolls 42 (1-100)", with the roller's own
    // name for the player too.
    std::string rollerName;
    if (data.rollerGuid == owner_.getPlayerGuid()) {
        if (const auto* self = owner_.getActiveCharacter()) rollerName = self->name;
    } else if (auto it = owner_.getPlayerNameCache().find(data.rollerGuid);
               it != owner_.getPlayerNameCache().end()) {
        rollerName = it->second;
    }
    if (rollerName.empty()) {
        LOG_ERROR("MSG_RANDOM_ROLL: no name for roller ", data.rollerGuid);
        return;
    }
    owner_.systemGlobal("RANDOM_ROLL_RESULT", {rollerName, std::to_string(data.result),
                                               std::to_string(data.minRoll), std::to_string(data.maxRoll)});
}

// ============================================================
// Logout Handlers
// ============================================================

void SocialHandler::handleLogoutResponse(network::Packet& packet) {
    LogoutResponseData data;
    if (!LogoutResponseParser::parse(packet, data)) return;
    if (data.result == 0) {
        // No chat line: the CAMP popup counts down (PLAYER_CAMPING below).
        logoutCountdown_ = data.instant ? 0.0f : 20.0f;
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("PLAYER_LOGOUT", {});
            // The timer the server just imposed, announced so the interface can
            // show it. UIParent answers PLAYER_CAMPING with the CAMP popup and
            // PLAYER_QUITING with QUIT, both of which count down and offer to
            // cancel - and it already answers LOGOUT_CANCEL by hiding them, so
            // half of this conversation was wired and the half that starts it
            // was not. Nothing could show the twenty seconds but a line of chat.
            //
            // Which of the two is the difference between /logout and /quit,
            // which this handler already keeps in exitAfterLogout_.
            if (!data.instant) {
                owner_.addonEventCallbackRef()(
                    exitAfterLogout_ ? "PLAYER_QUITING" : "PLAYER_CAMPING", {});
            }
        }
    } else {
        // The server said no, and what that means depends on what was asked.
        //
        // For /logout it is the whole answer: the player stays in the world and
        // is told why. For Exit Game it is not. That button asks the program to
        // close, and a refusal governs whether the character leaves the world
        // tidily rather than whether this process keeps running - so printing
        // the error and staying put left a quit button that says no, which is
        // the one thing a quit button must never do.
        const bool exiting = exitAfterLogout_;
        loggingOut_ = false; exitAfterLogout_ = false; logoutCountdown_ = 0.0f;
        if (exiting) {
            LOG_WARNING("Logout refused, but Exit Game was asked for - closing anyway");
            if (owner_.logoutCompleteCallbackRef()) owner_.logoutCompleteCallbackRef()(true);
        } else {
            owner_.errorGlobal("ERR_LOGOUT_FAILED");
        }
    }
}

void SocialHandler::handleLogoutComplete(network::Packet& /*packet*/) {
    // The countdown finishing is not the end of it: the server says when the
    // character is actually out of the world, and only then can the client leave -
    // to character select, or out of the game entirely for /quit and /exit.
    const bool exiting = exitAfterLogout_;
    loggingOut_ = false; exitAfterLogout_ = false; logoutCountdown_ = 0.0f;
    LOG_WARNING("Logout complete (exiting=", exiting ? "yes" : "no", ")");  // temporary: visible at default log level
    if (owner_.logoutCompleteCallbackRef()) owner_.logoutCompleteCallbackRef()(exiting);
}

// ============================================================
// Battleground Handlers
// ============================================================

void SocialHandler::handleBattlefieldStatus(network::Packet& packet) {
    BattlefieldStatusData status;
    if (!BattlefieldStatusPacket::parse(packet, status, isClassicLikeExpansion(),
                                        !isPreWotlk())) {
        LOG_ERROR("Malformed SMSG_BATTLEFIELD_STATUS for current expansion");
        return;
    }
    const uint32_t queueSlot = status.queueSlot;
    const uint8_t arenaType = status.arenaType;
    const uint32_t bgTypeId = status.bgTypeId;
    const uint32_t statusId = status.statusId;

    std::string bgName = "Battleground";
    for (const auto& kv : kBgNames) { if (kv.first == bgTypeId) { bgName = kv.second; break; } }
    if (bgName == "Battleground") bgName = "Battleground #" + std::to_string(bgTypeId);
    if (arenaType > 0) {
        bgName = std::to_string(arenaType) + "v" + std::to_string(arenaType) + " Arena";
        for (const auto& kv : kBgNames) { if (kv.first == bgTypeId) { bgName += " (" + std::string(kv.second) + ")"; break; } }
    }

    // An invitation with no timeout in it still has to count down from
    // something, and eighty seconds is what the server gives one.
    const uint32_t inviteTimeout =
        status.inviteTimeoutMs ? status.inviteTimeoutMs / 1000 : 80;
    const uint32_t avgWaitSec = status.avgWaitMs / 1000;
    const uint32_t timeInQueueSec = status.timeInQueueMs / 1000;

    // Server pushes SMSG_BATTLEFIELD_STATUS periodically (~30s ticks while queued)
    // and also for each queue slot at zone change / login. Only emit a chat line
    // when the slot's statusId actually transitions; otherwise the same "Queued
    // for X." or "Entered X." spams chat every tick.
    uint32_t effectiveSlot = queueSlot;
    if (effectiveSlot >= bgQueues_.size() && arenaType > 0) {
        // CMaNGOS TBC Skirmish invites can arrive with queueSlot == 3 when the
        // server omits arenaType on the queue entry; remap onto the existing
        // arena slot matching arenaType so the invite is not dropped.
        for (uint32_t i = 0; i < bgQueues_.size(); ++i) {
            if (bgQueues_[i].arenaType == arenaType && bgQueues_[i].statusId != 0) {
                effectiveSlot = i;
                break;
            }
        }
        if (effectiveSlot >= bgQueues_.size()) {
            for (uint32_t i = 0; i < bgQueues_.size(); ++i) {
                if (bgQueues_[i].statusId == 0) {
                    effectiveSlot = i;
                    break;
                }
            }
        }
    }
    bool statusChanged = false;
    if (effectiveSlot < bgQueues_.size()) {
        uint32_t prevStatus = bgQueues_[effectiveSlot].statusId;
        bool wasInvite = (prevStatus == 2);
        statusChanged = (prevStatus != statusId) || (bgQueues_[effectiveSlot].bgTypeId != bgTypeId);
        bgQueues_[effectiveSlot].queueSlot = effectiveSlot;
        bgQueues_[effectiveSlot].bgTypeId = bgTypeId;
        bgQueues_[effectiveSlot].arenaType = arenaType;
        bgQueues_[effectiveSlot].statusId = statusId;
        bgQueues_[effectiveSlot].bgName = bgName;
        bgQueues_[effectiveSlot].minLevel = status.minLevel;
        bgQueues_[effectiveSlot].maxLevel = status.maxLevel;
        bgQueues_[effectiveSlot].instanceId = status.instanceId;
        bgQueues_[effectiveSlot].isRated = status.isRated;
        if (statusId == 1) {
            bgQueues_[effectiveSlot].avgWaitTimeSec = avgWaitSec;
            bgQueues_[effectiveSlot].timeInQueueSec = timeInQueueSec;
            bgQueues_[effectiveSlot].queueTimeReceivedAt = std::chrono::steady_clock::now();
        }
        // Only TBC's status carries the two times (see BattlefieldStatusData).
        if (statusId == 3 && isPreWotlk() && !isClassicLikeExpansion()) {
            if (arenaType != 0) owner_.playerArenaFactionRef() = status.arenaTeam;
            bgQueues_[effectiveSlot].autoLeaveMs = status.autoLeaveMs;
            bgQueues_[effectiveSlot].runTimeMs = status.runTimeMs;
            bgQueues_[effectiveSlot].inProgressReceivedAt = std::chrono::steady_clock::now();
        }
        if (statusId == 2 && !wasInvite) { bgQueues_[effectiveSlot].inviteTimeout = inviteTimeout; bgQueues_[effectiveSlot].inviteReceivedTime = std::chrono::steady_clock::now(); }
    } else {
        statusChanged = true;
    }

    if (statusChanged) {
        LOG_WARNING("Battleground queue ", effectiveSlot + 1, ": status ", statusId,
                    " for type ", bgTypeId, " (", bgName, "), average wait ",
                    avgWaitSec, " s, waited ", timeInQueueSec, " s");
        // No chat line: the minimap queue icon and BattlefieldFrame's
        // prompt show these states (TBC GlobalStrings has no queued/ready
        // line).
    }
    // The argument is which queue changed, counted from one, not what it
    // changed to. battlefieldframe.lua takes it as the index and raises the
    // "enter battleground" prompt only for the queue it names - handed the
    // status, an invitation (2) to the first queue named the second, and the
    // prompt never came up however long the player had waited for it.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("UPDATE_BATTLEFIELD_STATUS", {std::to_string(effectiveSlot + 1)});
}

void SocialHandler::handleBattlefieldList(network::Packet& packet) {
    AvailableBgInfo info;
    const bool isWotlk = isActiveExpansion("wotlk");
    const bool isTbc = isActiveExpansion("tbc");
    if (!packet.hasRemaining(isTbc ? 17 : 5)) {
        LOG_ERROR("Truncated SMSG_BATTLEFIELD_LIST header");
        return;
    }
    if (isTbc) info.battlemasterGuid = packet.readUInt64();
    info.bgTypeId = packet.readUInt32();
    const uint8_t listFlags = packet.readUInt8();
    if (!isTbc) info.isRegistered = listFlags != 0;
    if (isWotlk) { if (!packet.hasRemaining(1)) return; info.isHoliday = packet.readUInt8() != 0; }
    if (isWotlk) { if (!packet.hasRemaining(8)) return; info.minLevel = packet.readUInt32(); info.maxLevel = packet.readUInt32(); }
    if (!packet.hasRemaining(4)) return;
    const uint32_t count = packet.readUInt32();
    if (count > packet.getRemainingSize() / sizeof(uint32_t)) {
        LOG_ERROR("Truncated SMSG_BATTLEFIELD_LIST instances: ", count);
        return;
    }
    info.instanceIds.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!packet.hasRemaining(4)) break;
        info.instanceIds.push_back(packet.readUInt32());
    }
    // Lua's battlemaster panel reads the most recently received offering.
    const uint64_t battlemasterGuid = info.battlemasterGuid;
    std::erase_if(availableBgs_, [&](const auto& existing) { return existing.bgTypeId == info.bgTypeId; });
    availableBgs_.push_back(std::move(info));
    if (isTbc) {
        if (owner_.isGossipWindowOpen()) {
            owner_.closeGossip();
        }
        battlefieldWindowOpen_ = true;
        activeBattlemasterGuid_ =
            (battlemasterGuid != 0 && battlemasterGuid != owner_.getPlayerGuid())
                ? battlemasterGuid
                : 0;
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("BATTLEFIELDS_SHOW", {});
        }
    }
}

void SocialHandler::closeBattlefieldWindow(bool announce) {
    if (!battlefieldWindowOpen_) return;
    battlefieldWindowOpen_ = false;
    activeBattlemasterGuid_ = 0;
    if (announce && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("BATTLEFIELDS_CLOSED", {});
    }
}

bool SocialHandler::hasPendingBgInvite() const {
    for (const auto& slot : bgQueues_) { if (slot.statusId == 2) return true; }
    return false;
}

void SocialHandler::acceptBattlefield(uint32_t queueSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const BgQueueSlot* slot = nullptr;
    if (queueSlot == 0xFFFFFFFF) { for (const auto& s : bgQueues_) { if (s.statusId == 2) { slot = &s; break; } } }
    else if (queueSlot < bgQueues_.size() && bgQueues_[queueSlot].statusId == 2) slot = &bgQueues_[queueSlot];
    if (!slot) { LOG_WARNING("No battleground invitation pending"); return; }
    // Never send CMSG_BATTLEFIELD_PORT(action=1) with virtual BATTLEGROUND_AA (6)
    // "All Arenas"; the server expects a concrete arena bgTypeId (4/5/8).
    if (slot->bgTypeId == 6u) {
        LOG_WARNING("Refusing battlefield port with virtual BATTLEGROUND_AA (bgTypeId=6)");
        return;
    }
    network::Packet pkt(wireOpcode(Opcode::CMSG_BATTLEFIELD_PORT));
    pkt.writeUInt8(slot->arenaType); pkt.writeUInt8(0x00); pkt.writeUInt32(slot->bgTypeId);
    pkt.writeUInt16(0x0000); pkt.writeUInt8(1);
    owner_.getSocket()->send(pkt);
    uint32_t clearSlot = slot->queueSlot;
    if (clearSlot < bgQueues_.size()) bgQueues_[clearSlot].statusId = 3;
}

// Leave the battleground the player is standing in, which is a different thing
// from declining an invitation to one - that is CMSG_BATTLEFIELD_PORT with a
// refusal, this is the player walking out of a match already joined.
// CMSG_BATTLEMASTER_JOIN: which battlemaster is being spoken to, which
// battleground, which instance of it, and whether the whole group is coming.
// An instance of zero means "first available", which is what the top row of
// the battlefield list is.
void SocialHandler::joinBattlefield(uint64_t battlemasterGuid, uint32_t bgTypeId,
                                    uint32_t instanceId, bool asGroup) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_BATTLEMASTER_JOIN));
    packet.writeUInt64(battlemasterGuid);
    packet.writeUInt32(bgTypeId);
    packet.writeUInt32(instanceId);
    packet.writeUInt8(asGroup ? 1 : 0);
    owner_.getSocket()->send(packet);
}

void SocialHandler::joinArena(uint64_t battlemasterGuid, uint8_t arenaSlot,
                              bool asGroup, bool isRated) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet =
        BattlemasterJoinArenaPacket::build(battlemasterGuid, arenaSlot, asGroup, isRated);
    owner_.getSocket()->send(packet);
}

// CMSG_BATTLEFIELD_LIST: ask which instances of one battleground are running.
// The reply is SMSG_BATTLEFIELD_LIST, which this client already handles - it
// just had no way to ask, because nothing reached the frame that asks.
void SocialHandler::requestBattlefieldList(uint32_t bgTypeId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_BATTLEFIELD_LIST));
    packet.writeUInt32(bgTypeId);
    // WotLK added two bytes: where the request came from, and whether the
    // player wants experience from it. Classic and TBC read the type id alone,
    // and trailing bytes there would be read as the next packet.
    if (!isPreWotlk()) {
        packet.writeUInt8(0);  // fromWhere: 0 = the battlemaster list frame
        packet.writeUInt8(1);  // canGainXP
    }
    owner_.getSocket()->send(packet);
}

// CMSG_REPORT_PVP_AFK: this player is not participating. The reply,
// SMSG_REPORT_PVP_AFK_RESULT, was already handled - the request was the half
// that had no way to be sent.
void SocialHandler::reportPvpAfk(uint64_t playerGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerGuid == 0) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_REPORT_PVP_AFK));
    pkt.writeUInt64(playerGuid);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::leaveBattlefield() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    uint8_t arenaType = 0;
    uint32_t bgTypeId = 0;
    for (const auto& s : bgQueues_) {
        if (s.statusId == 3 || s.statusId == 4) {
            arenaType = s.arenaType;
            bgTypeId = s.bgTypeId;
            break;
        }
    }
    network::Packet pkt = BattlefieldStatusPacket::buildLeave(
        wireOpcode(Opcode::CMSG_LEAVE_BATTLEFIELD), arenaType, bgTypeId,
        isClassicLikeExpansion());
    owner_.getSocket()->send(pkt);
}

void SocialHandler::declineBattlefield(uint32_t queueSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const BgQueueSlot* slot = nullptr;
    if (queueSlot == 0xFFFFFFFF) { for (const auto& s : bgQueues_) { if (s.statusId == 2) { slot = &s; break; } } }
    // A named queue is left whether it has popped or is still waiting: the
    // server takes the same refusal for both.
    else if (queueSlot < bgQueues_.size() &&
             (bgQueues_[queueSlot].statusId == 1 || bgQueues_[queueSlot].statusId == 2))
        slot = &bgQueues_[queueSlot];
    if (!slot) { LOG_WARNING("No battleground invitation pending"); return; }
    const bool wasInvite = slot->statusId == 2;
    const std::string bgName = slot->bgName;
    network::Packet pkt(wireOpcode(Opcode::CMSG_BATTLEFIELD_PORT));
    pkt.writeUInt8(slot->arenaType); pkt.writeUInt8(0x00); pkt.writeUInt32(slot->bgTypeId);
    pkt.writeUInt16(0x0000); pkt.writeUInt8(0);
    owner_.getSocket()->send(pkt);
    uint32_t clearSlot = slot->queueSlot;
    if (clearSlot < bgQueues_.size()) bgQueues_[clearSlot] = BgQueueSlot{};
    LOG_INFO(wasInvite ? "Battleground invitation declined" : "Left the queue for ", bgName);
    // The minimap icon and the panel read the queues on this event; without
    // it they kept showing the queue until the server's next word.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("UPDATE_BATTLEFIELD_STATUS", {std::to_string(clearSlot + 1)});
}

void SocialHandler::requestPvpLog() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::MSG_PVP_LOG_DATA));
    owner_.getSocket()->send(pkt);
}

// ============================================================
// Instance Handlers
// ============================================================

void SocialHandler::handleRaidInstanceInfo(network::Packet& packet) {
    const bool isTbc = isActiveExpansion("tbc");
    const bool isClassic = isClassicLikeExpansion();
    const bool useTbcFormat = isTbc || isClassic;
    if (!packet.hasRemaining(4)) return;
    uint32_t count = packet.readUInt32();
    instanceLockouts_.clear();
    instanceLockouts_.reserve(count);
    // TBC: map, seconds until reset, instance id, position - sixteen bytes
    // (CMaNGOS-TBC Player::SendRaidInfo). The earlier reading of a
    // difficulty, an absolute reset time and a lock byte took thirteen, so
    // every lockout after the first was read from the wrong offset.
    const size_t kEntrySize = isTbc ? 16 : (useTbcFormat ? 13 : 18);
    const uint64_t now = static_cast<uint64_t>(time(nullptr));
    for (uint32_t i = 0; i < count; ++i) {
        if (packet.getRemainingSize() < kEntrySize) break;
        InstanceLockout lo;
        lo.mapId = packet.readUInt32();
        if (isTbc) {
            lo.resetTime = now + packet.readUInt32();
            lo.instanceId = packet.readUInt32();
            packet.readUInt32();   // its position in the list
            lo.locked = true;
            instanceLockouts_.push_back(lo);
            continue;
        }
        lo.difficulty = packet.readUInt32();
        if (useTbcFormat) { lo.resetTime = packet.readUInt32(); lo.locked = packet.readUInt8() != 0; lo.extended = false; }
        else { lo.resetTime = packet.readUInt64(); lo.locked = packet.readUInt8() != 0; lo.extended = packet.readUInt8() != 0; }
        instanceLockouts_.push_back(lo);
    }
    // The Raid tab's Raid Info button and list redraw on this and nothing
    // else (RaidFrame_OnEvent), and the answer to RequestRaidInfo is the
    // second one it counts: native's button is disabled with no saves, this
    // client's stayed enabled because the event never came (pair 11).
    owner_.fireAddonEvent("UPDATE_INSTANCE_INFO", {});
}

void SocialHandler::handleInstanceDifficulty(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 4) return;
    uint32_t prevDifficulty = instanceDifficulty_;
    instanceDifficulty_ = packet.readUInt32();
    if (rem() >= 4) {
        uint32_t secondField = packet.readUInt32();
        if (rem() >= 4) instanceIsHeroic_ = (instanceDifficulty_ == 1);
        else instanceIsHeroic_ = (secondField != 0);
    } else {
        instanceIsHeroic_ = (instanceDifficulty_ == 1);
    }
    inInstance_ = true;
    // The difficulty of the map just entered, sent on every world port - in
    // the open world as 0. It is not the player's dungeon difficulty and 2.4.3
    // says nothing in chat for it: entering a heroic Magisters' Terrace and
    // porting back out to Hellfire printed no line natively, where this said
    // "Dungeon difficulty set to Heroic" and then "... Normal" while the
    // player was still set to heroic
    // (_experiments/20261119T143842.heroic_portal_difficulty).
    if (instanceDifficulty_ != prevDifficulty) {
        // The minimap hangs a difficulty banner off its own corner and rereads
        // GetInstanceInfo on this, which answers from the value just stored.
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("UPDATE_INSTANCE_INFO", {});
        }
    }
}

void SocialHandler::handleDungeonDifficulty(network::Packet& packet) {
    // MSG_SET_DUNGEON_DIFFICULTY: uint32 difficulty, uint32 1, uint32 in group
    // (CMaNGOS Player::SendDungeonDifficulty). Sent at login and when a group
    // sets the difficulty of its members - also to a member standing inside
    // an instance of the other difficulty.
    assert(packet.getRemainingSize() >= 4);
    setDungeonDifficulty(packet.readUInt32());
}

void SocialHandler::setDungeonDifficulty(uint32_t difficulty) {
    const bool known = dungeonDifficultyKnown_;
    const uint32_t previous = dungeonDifficulty_;
    dungeonDifficulty_ = difficulty;
    dungeonDifficultyKnown_ = true;
    LOG_INFO("Dungeon difficulty: ", previous, " -> ", difficulty, known ? "" : " (first)");
    if (!known || previous == difficulty) return;
    // Natively on its own request (the server answers that with nothing but
    // SMSG_INSTANCE_RESET) and on a group's MSG_SET_DUNGEON_DIFFICULTY:
    // "Dungeon Difficulty set to Normal. (All saved instances have been reset)".
    const char* name = difficulty == 0 ? "\x01" "DUNGEON_DIFFICULTY1"
                                       : "\x01" "DUNGEON_DIFFICULTY2";
    owner_.systemGlobal("ERR_DUNGEON_DIFFICULTY_CHANGED_S", {name});
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("PLAYER_DIFFICULTY_CHANGED", {});
    }
}

// ============================================================
// LFG Handlers
// ============================================================

void SocialHandler::handleLfgJoinResult(network::Packet& packet) {
    // Two uint32s, not two bytes. Reading a byte each left the result right by
    // accident - every value in that enum fits in one - and the state wrong
    // always: it came from the second byte of the result, which is zero. So a
    // queue joined successfully set the state to None, and the dungeon finder
    // never knew it was in a queue.
    if (!packet.hasRemaining(8)) return;
    const uint32_t result = packet.readUInt32();
    const uint32_t state  = packet.readUInt32();
    if (result == 0) {
        lfgState_ = static_cast<LfgState>(state);
        std::string dName = owner_.getLfgDungeonName(lfgDungeonId_);
        if (!dName.empty()) owner_.addSystemChatMessage("Dungeon Finder: Joined the queue for " + dName + ".");
        else owner_.addSystemChatMessage("Dungeon Finder: Joined the queue.");
    } else {
        const char* msg = lfgJoinResultString(result);
        std::string errMsg = std::string("Dungeon Finder: ") + (msg ? msg : "Join failed.");
        owner_.addUIError(errMsg);
        owner_.addSystemChatMessage(errMsg);
    }
    // The queue state moved, either into a queue or back out of the attempt,
    // and LFG_UPDATE is how the panel is told to re-read it - the same event
    // handleLfgUpdate fires for the same reason two handlers down. Without it
    // the state was right in this client and stale in the interface until some
    // other LFG packet happened along.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LFG_UPDATE", {});
}

// SMSG_LFG_PLAYER_INFO - what the random dungeons pay out, and what this
// character is not allowed to queue for.
//
// The reward block has to be walked even though none of it is kept, because
// the locks are behind it and its length depends on how many items each
// random dungeon rewards. Skipping to the end was not an option; the whole
// packet was being skipped instead.
void SocialHandler::handleLfgPlayerInfo(network::Packet& packet) {
    if (!packet.hasRemaining(1)) { packet.skipAll(); return; }
    const uint8_t randomCount = packet.readUInt8();
    lfgRewards_.clear();
    for (uint8_t i = 0; i < randomCount; ++i) {
        if (!packet.hasRemaining(4 + 1 + 4 * 4 + 1)) { packet.skipAll(); return; }
        LfgReward r;
        r.dungeonId  = packet.readUInt32() & 0x00FFFFFFu;
        r.done       = packet.readUInt8() != 0;
        r.money      = packet.readUInt32();
        r.experience = packet.readUInt32();
        packet.readUInt32();          // the variable parts, which the server
        packet.readUInt32();          // sends as zero
        const uint8_t items = packet.readUInt8();
        for (uint8_t j = 0; j < items; ++j) {
            if (!packet.hasRemaining(12)) { packet.skipAll(); return; }
            LfgRewardItem item;
            item.itemId        = packet.readUInt32();
            item.displayInfoId = packet.readUInt32();
            item.count         = packet.readUInt32();
            r.items.push_back(item);
        }
        lfgRewards_.push_back(std::move(r));
    }

    if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
    const uint32_t lockCount = packet.readUInt32();
    lfgLocks_.clear();
    for (uint32_t i = 0; i < lockCount && packet.hasRemaining(8); ++i) {
        // The entry packs the dungeon and its type; the list is keyed by the
        // dungeon alone, which is what the interface asks with.
        const uint32_t entry = packet.readUInt32();
        const uint32_t status = packet.readUInt32();
        lfgLocks_[entry & 0x00FFFFFFu] = status;
    }
    packet.skipAll();

    LOG_INFO("SMSG_LFG_PLAYER_INFO: ", randomCount, " random dungeons, ",
             lfgLocks_.size(), " locked");
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("LFG_LOCK_INFO_RECEIVED", {});
        owner_.addonEventCallbackRef()("LFG_UPDATE_RANDOM_INFO", {});
    }
}

void SocialHandler::handleLfgQueueStatus(network::Packet& packet) {
    // Thirty-one bytes, not thirty-three: dungeon, five wait times, three
    // one-byte "needed" counts, and the time queued. The old length check was
    // longer than the packet the server sends, so this returned before reading
    // anything and the queue status never updated at all - no wait times, no
    // time in queue.
    if (!packet.hasRemaining(31)) return;
    lfgDungeonId_ = packet.readUInt32();
    // Two different numbers, and the panel shows them in two different places:
    // the average across everyone queued for this dungeon, and the estimate for
    // this player in the role they picked. They were being collapsed into one.
    lfgAvgWaitSec_ = static_cast<int32_t>(packet.readUInt32());
    lfgMyWaitSec_  = static_cast<int32_t>(packet.readUInt32());
    lfgWaitTank_   = static_cast<int32_t>(packet.readUInt32());
    lfgWaitHealer_ = static_cast<int32_t>(packet.readUInt32());
    lfgWaitDps_    = static_cast<int32_t>(packet.readUInt32());
    // Three of these, one per role, and only one was being read - so the time
    // in queue came from two bytes of the needed-counts and two of its own.
    lfgNeedTank_   = packet.readUInt8();
    lfgNeedHealer_ = packet.readUInt8();
    lfgNeedDps_    = packet.readUInt8();
    // Seconds, not milliseconds. Every time on this packet is a difference of
    // two time_t values on the server, and all three were being divided by a
    // thousand on the way in - so the queue timer read 0:00 for the whole wait
    // and the average wait time came out as zero, which the interface prints
    // through SecondsToTime as an empty string. A wait estimate that is missing
    // rather than wrong is this division.
    //
    // -1 is the server saying it does not know yet, and it is kept: the panel
    // tests for it and says so, where a zero claims the group is instant.
    lfgQueuedSeconds_ = packet.readUInt32();
    lfgState_ = LfgState::Queued;
    // Read and then kept to itself. The wait time is what the queue window
    // counts up, and LFDSearchStatus_Update is reached from this event and no
    // other - so the numbers above changed every few seconds and the display
    // built on them never moved.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("LFG_QUEUE_STATUS_UPDATE", {});
        // The queue state is set two lines above, and LFG_QUEUE_STATUS_UPDATE
        // is not the event that re-reads it: the minimap's dungeon eye is shown
        // by MiniMapLFG_UpdateIsShown, which asks GetLFGMode - which asks
        // GetLFGInfoServer - and is reached from LFG_UPDATE and nowhere else.
        //
        // SMSG_LFG_UPDATE_PLAYER usually arrives alongside this and does fire
        // it, which is why the eye appears at all. The case that has nothing
        // else behind it is a login or a reconnect already in the queue, where
        // this packet is what says so: the state was right and the eye was
        // never shown.
        owner_.addonEventCallbackRef()("LFG_UPDATE", {});
    }
}

namespace {

// 3.3.5 LfgProposalState. Nought is the proposal arriving, not the proposal
// failing: the three were read one place along, so the packet that offers the
// group announced "Group proposal failed" and closed the dialog before it was
// ever shown, and the one that says everyone accepted announced the offer.
// Reported as a group found and then a proposal failed, which is those two
// lines in the order the server sends them.
enum : uint32_t {
    kProposalInitiating = 0,
    kProposalFailed     = 1,
    kProposalSuccess    = 2,
};

}  // namespace

void SocialHandler::handleLfgProposalUpdate(network::Packet& packet) {
    // The header is fifteen bytes, and the state is ONE of them.
    //
    // This read three uint32s where the server writes dungeon(4), state(1),
    // id(4), encounters(4), silent(1), size(1) - so the proposal id came out of
    // the state byte plus three bytes of the id, and the state itself out of
    // the id's last byte plus three of the encounter count. Every branch below
    // was taken on a number assembled from the wrong bytes, which is why the
    // pop never behaved: it was not that the state was unhandled, it was never
    // read.
    if (!packet.hasRemaining(15)) return;
    const uint32_t dungeonEntry = packet.readUInt32();
    const uint32_t proposalState = packet.readUInt8();
    const uint32_t proposalId = packet.readUInt32();
    const uint32_t encountersDone = packet.readUInt32();
    // "silent" means do NOT raise the window - the player is already in the
    // group being proposed to, so there is nothing to accept.
    const bool silent = packet.readUInt8() != 0;
    const uint8_t groupSize = packet.hasRemaining(1) ? packet.readUInt8() : 0;
    (void)encountersDone;

    // The entry packs the dungeon and its type, the same way
    // LFGDungeonData::Entry builds it.
    const uint32_t dungeonId = dungeonEntry & 0x00FFFFFFu;

    lfgProposalMembers_.clear();
    for (uint8_t i = 0; i < groupSize && packet.hasRemaining(9); ++i) {
        LfgProposalMember m;
        m.role      = packet.readUInt32();
        m.isSelf    = packet.readUInt8() != 0;
        m.inDungeon = packet.readUInt8() != 0;
        m.sameGroup = packet.readUInt8() != 0;
        m.answered  = packet.readUInt8() != 0;
        m.accepted  = packet.readUInt8() != 0;
        lfgProposalMembers_.push_back(m);
    }

    lfgDungeonId_ = dungeonId; lfgProposalId_ = proposalId;
    switch (proposalState) {
        case kProposalInitiating: {
            lfgState_ = LfgState::Proposal;
            std::string dName = owner_.getLfgDungeonName(dungeonId);
            owner_.addSystemChatMessage(dName.empty()
                ? "Dungeon Finder: A group has been found. Accept or decline."
                : "Dungeon Finder: A group has been found for " + dName +
                  ". Accept or decline.");
            break;
        }
        case kProposalFailed:
            lfgState_ = LfgState::Queued; lfgProposalId_ = 0;
            owner_.addUIError("Dungeon Finder: Group proposal failed.");
            owner_.addSystemChatMessage("Dungeon Finder: Group proposal failed.");
            break;
        case kProposalSuccess: {
            lfgState_ = LfgState::InDungeon; lfgProposalId_ = 0;
            std::string dName = owner_.getLfgDungeonName(dungeonId);
            owner_.addSystemChatMessage(dName.empty()
                ? "Dungeon Finder: Group found! Entering dungeon..."
                : "Dungeon Finder: Group found for " + dName +
                  "! Entering dungeon...");
            break;
        }
        default: break;
    }
    // The proposal dialog is built from GetLFGProposal, which already answers
    // from this - it just had no way to know a proposal had arrived.
    if (!owner_.addonEventCallbackRef()) return;
    auto fire = owner_.addonEventCallbackRef();
    fire("LFG_PROPOSAL_UPDATE", {});

    // UPDATE alone only refreshes a dialog already on screen.
    // LFDFrame_OnEvent opens it on SHOW - that branch is the one calling
    // StaticPopupSpecial_Show - and closes it on SUCCEEDED or FAILED. None of
    // the three was fired, so a pop arrived as a line of chat and nothing else,
    // with no way to accept it.
    //
    // SHOW once per proposal rather than on every update: the server resends
    // this as each member answers, and showing again would reset the dialog's
    // countdown and its per-member ticks every time.
    switch (proposalState) {
        case kProposalInitiating:
            // Not when the server says silent: that means the player is
            // already in the group being proposed to and has nothing to answer.
            if (!silent && shownProposalId_ != proposalId) {
                shownProposalId_ = proposalId;
                fire("LFG_PROPOSAL_SHOW", {});
            }
            break;
        case kProposalFailed:
            shownProposalId_ = 0;
            fire("LFG_PROPOSAL_FAILED", {});
            break;
        case kProposalSuccess:
            shownProposalId_ = 0;
            fire("LFG_PROPOSAL_SUCCEEDED", {});
            break;
        default:
            break;
    }
}

void SocialHandler::handleLfgRoleCheckUpdate(network::Packet& packet) {
    // state is the uint32; the uint8 after it says whether the check is only
    // starting. This read the state and threw it away, then took the starting
    // flag for the state - so the branches below ran on 0 or 1 and never saw
    // the values they test for.
    if (!packet.hasRemaining(6)) return;
    const uint32_t roleCheckState = packet.readUInt32();
    packet.readUInt8();   // initiating

    // The dungeons being checked for, and how many are in the group. Both were
    // stopped at: the count was read and the list behind it left on the wire.
    //
    // That is not merely a blank. GetLFGRoleUpdate answered nil for the slot
    // count, and the popup's own tooltip opens with `if ( slots <= 1 )` -
    // comparing nil to a number, which raises. Hovering the role-check popup
    // took the file down.
    //
    // Each dungeon arrives as its LFGDungeons entry, which packs the type into
    // the top byte the same way the queue list does above.
    lfgRoleCheckDungeons_.clear();
    const uint8_t dungeonCount = packet.readUInt8();
    for (uint8_t i = 0; i < dungeonCount && packet.hasRemaining(4); ++i) {
        const uint32_t entry = packet.readUInt32();
        lfgRoleCheckDungeons_.push_back({.dungeonId = entry & 0x00FFFFFFu,
                                         .typeId = static_cast<uint8_t>((entry >> 24) & 0xFFu)});
    }
    lfgRoleCheckMembers_ = packet.hasRemaining(1) ? packet.readUInt8() : 0;

    if (roleCheckState == 1) lfgState_ = LfgState::Queued;
    else if (roleCheckState == 3) { lfgState_ = LfgState::None; owner_.addUIError("Dungeon Finder: Role check failed - missing required role."); owner_.addSystemChatMessage("Dungeon Finder: Role check failed - missing required role."); }
    else if (roleCheckState == 2) { lfgState_ = LfgState::RoleCheck; owner_.addSystemChatMessage("Dungeon Finder: Performing role check..."); }
    // Likewise GetLFGRoleUpdate, which reports the check in progress.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("LFG_ROLE_CHECK_UPDATE", {});
        // The role-check popup shows on one event and hides on another, and
        // neither was ever fired - so the interface's own popup could not
        // appear at all, whichever side is drawing it.
        //
        // State 2 is LFG_ROLECHECK_INITIALITING, where the check begins.
        // Everything else is an ending: finished, missing a role, the wrong
        // roles between them, aborted, or someone picking none.
        constexpr uint32_t kRoleCheckBeginning = 2;
        owner_.addonEventCallbackRef()(
            roleCheckState == kRoleCheckBeginning ? "LFG_ROLE_CHECK_SHOW"
                                                  : "LFG_ROLE_CHECK_HIDE", {});
    }
}

/// SMSG_LFG_UPDATE_PLAYER and SMSG_LFG_UPDATE_PARTY.
///
/// Both open with the update type and a flag saying whether the rest of the
/// packet is there. Neither was being read: the flag was *inferred* from the
/// update type by a list of the types thought not to carry a body, and the
/// body itself - which is where the server says whether you are queued - was
/// skipped three bytes at a time.
///
/// The numbers were a version out too. Under 3.3.5's LfgUpdateType, 15 is
/// UPDATE_STATUS, the refresh the server sends whenever the queue state is
/// restated; this read it as "left the queue", set the state to none and said
/// so in chat. So a player queued for a dungeon was thrown out of the queue by
/// the packet whose whole job is to confirm they are still in it - locally,
/// while the server kept them queued, which is what made it look like being
/// dropped for no reason.
///
/// Reading the flags instead of the type is what stops that returning: the
/// server states the queue in the packet, and the update type only decides
/// what to say about it.
namespace {

// 3.3.5 LfgUpdateType, as the server writes it.
enum : uint8_t {
    kLfgDefault             = 0,
    kLfgLeaderUnk1          = 1,
    kLfgRoleCheckAborted    = 4,
    // Five, observed: it arrives the moment a queue is joined, carrying a body
    // that says queued. The listings of this enum disagree about whether the
    // join is 5 or 6, so both are treated as one - the flags in the body decide
    // the state either way, and this only decides the wording.
    kLfgJoinQueue           = 5,
    kLfgJoinQueueAlt        = 6,
    kLfgRoleCheckFailed     = 7,
    kLfgRemovedFromQueue    = 8,
    kLfgProposalFailed      = 9,
    kLfgProposalDeclined    = 10,
    kLfgGroupFound          = 11,
    kLfgAddedToQueue        = 13,
    kLfgProposalBegin       = 14,
    kLfgUpdateStatus        = 15,
    kLfgGroupMemberOffline  = 16,
    kLfgGroupDisband        = 17,
};

/// What to say about an update, or nullptr for the ones that are not news.
///
/// Said only when the state actually moves, because the server restates the
/// same state on a schedule and every line here would otherwise arrive again
/// with it.
const char* lfgUpdateMessage(uint8_t updateType) {
    switch (updateType) {
        case kLfgJoinQueue:
        case kLfgJoinQueueAlt:     return "Dungeon Finder: You have joined the queue.";
        case kLfgAddedToQueue:     return "Dungeon Finder: Added to the queue.";
        case kLfgRemovedFromQueue: return "Dungeon Finder: Removed from the queue.";
        case kLfgRoleCheckFailed:  return "Dungeon Finder: The role check failed.";
        case kLfgRoleCheckAborted: return "Dungeon Finder: The role check was cancelled.";
        case kLfgProposalFailed:   return "Dungeon Finder: The group did not form - back in the queue.";
        case kLfgProposalDeclined: return "Dungeon Finder: Someone declined - back in the queue.";
        case kLfgGroupFound:       return "Dungeon Finder: A group has been found!";
        case kLfgGroupDisband:     return "Dungeon Finder: Your group disbanded.";
        default:                   return nullptr;
    }
}

}  // namespace

void SocialHandler::handleLfgUpdatePlayer(network::Packet& packet) {
    //   uint8  updateType
    //   uint8  extraInfo
    //   if extraInfo:
    //     uint8  queued
    //     uint8  0
    //     uint8  0
    //     uint8  dungeonCount
    //     uint32 dungeon x dungeonCount
    //     cstring comment
    if (!packet.hasRemaining(2)) return;
    const uint8_t updateType = packet.readUInt8();
    const bool extraInfo = packet.readUInt8() != 0;
    bool queued = false;
    if (extraInfo && packet.hasRemaining(4)) {
        queued = packet.readUInt8() != 0;
        packet.readUInt8();
        packet.readUInt8();
        readLfgDungeonList(packet);
    }
    applyLfgUpdate(updateType, extraInfo, queued, /*inDungeon=*/false);
}

void SocialHandler::handleLfgUpdateParty(network::Packet& packet) {
    // The same opening, and then a body of its own - a join flag ahead of the
    // queued one and three more bytes before the count. Routed to the player
    // handler before this existed, which read the join flag as "queued" and
    // the dungeon count out of the middle of the padding.
    //
    //   uint8  updateType
    //   uint8  extraInfo
    //   if extraInfo:
    //     uint8  joined
    //     uint8  queued
    //     uint8  0
    //     uint8  0
    //     uint8  0 x3
    //     uint8  dungeonCount
    //     uint32 dungeon x dungeonCount
    //     cstring comment
    if (!packet.hasRemaining(2)) return;
    const uint8_t updateType = packet.readUInt8();
    const bool extraInfo = packet.readUInt8() != 0;
    bool queued = false;
    bool joined = false;
    if (extraInfo && packet.hasRemaining(8)) {
        joined = packet.readUInt8() != 0;
        queued = packet.readUInt8() != 0;
        for (int i = 0; i < 5; ++i) packet.readUInt8();
        readLfgDungeonList(packet);
    }
    // The party's join flag covers being in the dungeon as well as being in the
    // queue, so it only means "in a dungeon" when the queue flag is off.
    applyLfgUpdate(updateType, extraInfo, queued, joined && !queued);
}

/// The dungeons the update is about. The first is the one the queue window
/// names; the comment after them is the group's listing text, which this
/// client does not offer a way to set.
void SocialHandler::readLfgDungeonList(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    const uint8_t count = packet.readUInt8();
    for (uint8_t i = 0; i < count && packet.hasRemaining(4); ++i) {
        const uint32_t dungeonEntry = packet.readUInt32();
        if (i == 0) lfgDungeonId_ = dungeonEntry & 0x00FFFFFFu;
    }
}

/// The state the packet describes, and a word about it if it moved.
void SocialHandler::applyLfgUpdate(uint8_t updateType, bool extraInfo,
                                   bool queued, bool inDungeon) {
    const LfgState previous = lfgState_;

    // A proposal is the one state the flags do not distinguish: the server
    // sends it with the queue flag still set, because a proposal is a queue
    // that has found something.
    if (updateType == kLfgGroupFound || updateType == kLfgProposalBegin) {
        lfgState_ = LfgState::Proposal;
    } else if (!extraInfo) {
        // No body means no state, which is the server's way of saying none -
        // and for the types that never carry one it is not a statement about
        // the queue at all, so those are left alone.
        switch (updateType) {
            case kLfgDefault:
            case kLfgLeaderUnk1:
            case kLfgGroupMemberOffline:
                break;
            default:
                lfgState_ = LfgState::None;
                break;
        }
    } else if (queued) {
        lfgState_ = LfgState::Queued;
    } else if (inDungeon) {
        lfgState_ = LfgState::InDungeon;
    }

    if (const char* message = lfgUpdateMessage(updateType)) {
        // Only on a move. UPDATE_STATUS says nothing of its own and the rest
        // repeat: the server restates the queue every few seconds, and each
        // restatement used to arrive as a line of chat.
        if (lfgState_ != previous) owner_.addSystemChatMessage(message);
    } else if (updateType != kLfgUpdateStatus && updateType != kLfgDefault) {
        // An update type this client has no name for. Said once so it can be
        // added, rather than silently deciding the queue is over.
        static std::set<uint8_t> said;
        if (said.insert(updateType).second) {
            LOG_WARNING("SMSG_LFG_UPDATE: unhandled update type ",
                        static_cast<int>(updateType), " (extraInfo=", extraInfo,
                        ", queued=", queued, ") - the queue state is left as it was");
        }
    }

    // Queue state changed - GetLFGInfoServer answers the new one.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LFG_UPDATE", {});
}

void SocialHandler::handleLfgPlayerReward(network::Packet& packet) {
    // SMSG_LFG_PLAYER_REWARD, against WorldSession::SendLfgPlayerReward:
    //
    //   uint32 rdungeonEntry   the random entry queued for
    //   uint32 sdungeonEntry   the dungeon actually finished
    //   uint8  done
    //   uint32 1               a constant the server writes and nothing reads
    //   uint32 money           GetRewOrReqMoney(level), in copper
    //   uint32 xp              XPValue(level)
    //   uint32 0
    //   uint32 0
    //   uint8  itemNum
    //   itemNum x { uint32 itemId, uint32 displayId, uint32 count }
    //
    // This read the constant as the money, the money as the XP and the XP as
    // the item count - so the line it printed was always "1c" followed by the
    // real money labelled XP, and then it looped tens of thousands of times
    // over whatever came next looking for items.
    //
    // packet_layout_check does cover this opcode and did not catch it, for a
    // reason worth keeping: it compares field *widths*, and every field misread
    // here is four bytes wide. Delete one of them and it reports the shape
    // change immediately; shift the meaning of five fields that are all uint32
    // and the two readings line up byte for byte. A same-width misalignment is
    // the one shape that sweep cannot see.
    if (!packet.hasRemaining(4 + 4 + 1 + 4 + 4 + 4 + 4 + 4 + 1)) return;
    LfgCompletionReward reward;
    reward.randomDungeonId = packet.readUInt32();
    reward.dungeonId       = packet.readUInt32();
    reward.done            = packet.readUInt8() != 0;
    packet.readUInt32();   // the constant 1
    reward.money           = packet.readUInt32();
    reward.xp              = packet.readUInt32();
    packet.readUInt32();
    packet.readUInt32();
    const uint8_t itemNum = packet.readUInt8();
    for (uint8_t i = 0; i < itemNum && packet.hasRemaining(12); ++i) {
        LfgCompletionReward::Item item;
        item.itemId    = packet.readUInt32();
        item.displayId = packet.readUInt32();
        item.count     = packet.readUInt32();
        reward.items.push_back(item);
    }
    reward.valid = true;
    lfgCompletionReward_ = reward;

    const uint32_t money = reward.money;
    const uint32_t xp = reward.xp;
    const std::string moneyBuf = game::formatCopperPrice(money);
    std::string rewardMsg = std::string("Dungeon Finder reward: ") + moneyBuf + ", " + std::to_string(xp) + " XP";
    if (!reward.items.empty()) {
        const auto& first = reward.items.front();
        std::string itemLabel = "item #" + std::to_string(first.itemId);
        uint32_t lfgItemQuality = 1;
        if (const ItemQueryResponseData* info = owner_.getItemInfo(first.itemId)) {
            if (!info->name.empty()) itemLabel = info->name;
            lfgItemQuality = info->quality;
        }
        rewardMsg += ", " + buildItemLink(first.itemId, lfgItemQuality, itemLabel);
        if (first.count > 1) rewardMsg += " x" + std::to_string(first.count);
    }
    lfgState_ = LfgState::FinishedDungeon;

    // The reward toast. It carries no arguments - the frame reads the nine
    // values back through GetLFGCompletionReward - so the store above has to
    // be written before this fires.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LFG_COMPLETION_REWARD", {});

    // No hand-built chat line: FrameXML announces the reward its own way, in
    // a toast rather than a line, and printing both is two announcements of
    // one reward.
}

void SocialHandler::handleLfgBootProposalUpdate(network::Packet& packet) {
    // The victim's GUID sits between the three flags and the counts, and was
    // not being read - so every number after it came from eight bytes earlier
    // than it should have.
    if (!packet.hasRemaining(27)) return;
    bool inProgress = packet.readUInt8() != 0;
    // Both were read and dropped. The vote dialog needs them: didVote decides
    // whether it shows the buttons or the tally, and myVote which of the two
    // is lit.
    lfgBootDidVote_ = packet.readUInt8() != 0;
    lfgBootMyVote_  = packet.readUInt8() != 0;
    lfgBootInProgress_ = inProgress;
    lfgBootVictimGuid_ = packet.readUInt64();
    uint32_t totalVotes = packet.readUInt32();
    uint32_t bootVotes = packet.readUInt32();
    uint32_t timeLeft = packet.readUInt32();
    uint32_t votesNeeded = packet.readUInt32();
    lfgBootVotes_ = bootVotes; lfgBootTotal_ = totalVotes;
    lfgBootTimeLeft_ = timeLeft; lfgBootNeeded_ = votesNeeded;
    if (packet.getReadPos() < packet.getSize()) lfgBootReason_ = packet.readString();
    // The packet carries one string and it is the reason. The victim is the
    // guid above - AzerothCore writes `data << boot.victim` and then the
    // reason, and nothing else - so a second string was being looked for that
    // is never there, and the name it was meant to fill stayed empty. Resolved
    // from the guid instead, which is how every other name here is found.
    lfgBootTargetName_ = owner_.lookupName(lfgBootVictimGuid_);
    if (lfgBootTargetName_.empty() && lfgBootVictimGuid_ != 0) {
        owner_.queryPlayerName(lfgBootVictimGuid_);
    }
    if (inProgress) { lfgState_ = LfgState::Boot; }
    else {
        const bool bootPassed = (bootVotes >= votesNeeded);
        lfgBootVotes_ = lfgBootTotal_ = lfgBootTimeLeft_ = lfgBootNeeded_ = 0;
        lfgBootTargetName_.clear(); lfgBootReason_.clear();
        lfgBootDidVote_ = lfgBootMyVote_ = lfgBootInProgress_ = false;
        lfgBootVictimGuid_ = 0;
        lfgState_ = LfgState::InDungeon;
        owner_.addSystemChatMessage(bootPassed ? "Dungeon Finder: Vote kick passed - member removed." : "Dungeon Finder: Vote kick failed.");
    }
    // The vote-to-kick dialog, whose countdown starts on this.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LFG_BOOT_PROPOSAL_UPDATE", {});
}

void SocialHandler::handleLfgTeleportDenied(network::Packet& packet) {
    // A uint32, read as a byte. Little-endian kept it working - every reason
    // is a small number - but the read was the wrong width and the next edit
    // to this handler would have inherited it.
    if (!packet.hasRemaining(4)) return;
    const uint32_t reason = packet.readUInt32();
    owner_.addSystemChatMessage(std::string("Dungeon Finder: ") + lfgTeleportDeniedString(reason));
}

// ============================================================
// LFG Outgoing Packets
// ============================================================

void SocialHandler::lfgJoin(const std::vector<uint32_t>& dungeonIds, uint8_t roles) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (dungeonIds.empty()) return;   // the server drops a join with no slots
    // The dungeon finder is Wrath's. Classic and TBC have no CMSG_LFG_JOIN at
    // all - TBC's 0x35C is CMSG_LFG_SET_AUTOJOIN, an unrelated packet - so the
    // logical opcode is unmapped there and wireOpcode answers 0xFFFF. Sending
    // that would put a packet the server has no handler for on the wire.
    if (wireOpcode(Opcode::CMSG_LFG_JOIN) == 0xFFFF) return;
    owner_.getSocket()->send(LfgJoinPacket::build(dungeonIds, roles));
}

void SocialHandler::lfgLeave() {
    if (!owner_.getSocket()) return;
    lfgState_ = LfgState::None;
    const uint16_t wire = wireOpcode(Opcode::CMSG_LFG_LEAVE);
    if (wire == 0xFFFF) return;   // no dungeon finder before Wrath
    network::Packet pkt(wire);
    pkt.writeUInt32(0); pkt.writeUInt32(0); pkt.writeUInt32(0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::lfgSetRoles(uint8_t roles) {
    lfgOfferedRoles_ = roles;
    // Three frames draw the same three role checkboxes - the dungeon queue, the
    // raid browser queue and the role-check popup - and every one of them ticks
    // from GetLFGRoles when this event arrives. Setting the roles without
    // firing it left whichever frame was clicked correct and the other two
    // showing what they were last drawn with, which is the shape that reads as
    // "it only takes after a relog".
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("LFG_ROLE_UPDATE", {});
    }
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const uint32_t wire = wireOpcode(Opcode::CMSG_LFG_SET_ROLES);
    if (wire == 0xFFFF) return;
    network::Packet pkt(static_cast<uint16_t>(wire));
    pkt.writeUInt8(roles);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::lfgAcceptProposal(uint32_t proposalId, bool accept) {
    if (!owner_.getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_LFG_PROPOSAL_RESULT);
    if (wire == 0xFFFF) return;   // no dungeon finder before Wrath
    network::Packet pkt(wire);
    pkt.writeUInt32(proposalId); pkt.writeUInt8(accept ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::lfgTeleport(bool toLfgDungeon) {
    if (!owner_.getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_LFG_TELEPORT);
    if (wire == 0xFFFF) return;   // no dungeon finder before Wrath
    network::Packet pkt(wire);
    pkt.writeUInt8(toLfgDungeon ? 0 : 1);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::lfgSetBootVote(bool vote) {
    if (!owner_.getSocket()) return;
    uint16_t wireOp = wireOpcode(Opcode::CMSG_LFG_SET_BOOT_VOTE);
    if (wireOp == 0xFFFF) return;
    network::Packet pkt(wireOp);
    pkt.writeUInt8(vote ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

// ============================================================
// Arena Handlers
// ============================================================

// command(4) + team name + player name + error(4).
//
// The player name was never read, so the error came out of the first four
// bytes of it - a name, so never zero, and every command result read as a
// failure however well it had gone. Where the server sends no player name the
// error slid one byte instead, which is the same fault with a different value.
// Both strings are needed anyway: the server names the team and the player
// separately because most of these results are about one acting on the other.
void SocialHandler::handleArenaTeamCommandResult(network::Packet& packet) {
    if (!packet.hasRemaining(10)) return;
    const uint32_t command = packet.readUInt32();
    const std::string teamName = packet.readString();
    const std::string playerName = packet.readString();
    if (!packet.hasRemaining(4)) return;
    const uint32_t error = packet.readUInt32();

    // ArenaTeamCommandTypes 0 create, 1 invite, 3 quit; success prints the
    // command's line, a failure ArenaTeamCommandErrors (CMaNGOS ArenaTeam.h),
    // each named for its GlobalStrings line (not observed natively).
    if (error == 0) {
        switch (command) {
            case 0x00: owner_.systemGlobal("ERR_ARENA_TEAM_CREATE_S", {teamName}); break;
            case 0x01: owner_.systemGlobal("ERR_ARENA_TEAM_INVITE_SS", {playerName, teamName}); break;
            case 0x03: owner_.systemGlobal("ERR_ARENA_TEAM_QUIT_S", {teamName}); break;
            default: LOG_INFO("SMSG_ARENA_TEAM_COMMAND_RESULT: command ", command, " ok"); break;
        }
        return;
    }
    const char* name = nullptr;
    std::vector<std::string> args;
    switch (error) {
        case 0x01: name = "ERR_ARENA_TEAM_INTERNAL"; break;
        case 0x02: name = "ERR_ALREADY_IN_ARENA_TEAM"; break;
        case 0x03: name = "ERR_ALREADY_IN_ARENA_TEAM_S"; args = {playerName}; break;
        case 0x04: name = "ERR_INVITED_TO_ARENA_TEAM"; break;
        case 0x05: name = "ERR_ALREADY_INVITED_TO_ARENA_TEAM_S"; args = {playerName}; break;
        case 0x06: name = "ERR_ARENA_TEAM_NAME_INVALID"; break;
        case 0x07: name = "ERR_ARENA_TEAM_NAME_EXISTS_S"; args = {teamName}; break;
        case 0x08: name = "ERR_ARENA_TEAM_PERMISSIONS"; break;
        case 0x09: name = "ERR_ARENA_TEAM_PLAYER_NOT_IN_TEAM"; break;
        case 0x0A: name = "ERR_ARENA_TEAM_PLAYER_NOT_IN_TEAM_SS"; args = {playerName, teamName}; break;
        case 0x0B: name = "ERR_ARENA_TEAM_PLAYER_NOT_FOUND_S"; args = {playerName}; break;
        case 0x0C: name = "ERR_ARENA_TEAM_NOT_ALLIED"; break;
        case 0x13: name = "ERR_IGNORING_YOU_S"; args = {playerName}; break;
        case 0x15: name = "ERR_ARENA_TEAM_TARGET_TOO_LOW_S"; args = {playerName}; break;
        case 0x16: name = "ERR_ARENA_TEAM_TOO_MANY_MEMBERS_S"; args = {teamName}; break;
        default: break;
    }
    if (name) owner_.systemGlobal(name, args);
    else LOG_WARNING("SMSG_ARENA_TEAM_COMMAND_RESULT: error ", error, " (", teamName, "/", playerName, ")");
}

void SocialHandler::queryArenaTeam(uint32_t teamId, bool force) {
    if (teamId == 0 || !owner_.getSocket()) return;
    if (!force && !queriedArenaTeamIds_.insert(teamId).second) return;
    const uint32_t wire = wireOpcode(Opcode::CMSG_ARENA_TEAM_QUERY);
    if (wire == 0xFFFF) return;
    network::Packet pkt(static_cast<uint16_t>(wire));
    pkt.writeUInt32(teamId);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::syncPlayerArenaTeamsFromFields(const FlatFieldMap& fields) {
    if (isClassicLikeExpansion()) return;
    const uint16_t base = fieldIndex(UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1);
    if (base == 0xFFFF) return;
    const uint16_t stride = isActiveExpansion("wotlk") ? 7u : 6u;
    static constexpr uint32_t kSlotTypes[3] = {2u, 3u, 5u};
    bool changed = false;
    for (uint16_t slot = 0; slot < 3; ++slot) {
        const uint16_t teamField = static_cast<uint16_t>(base + slot * stride);
        auto it = fields.find(teamField);
        if (it == fields.end()) continue;
        const uint32_t teamId = it->second;
        if (teamId == 0) continue;
        bool exists = false;
        for (auto& s : arenaTeamStats_) {
            if (s.teamId == teamId) {
                if (s.teamType == 0) s.teamType = kSlotTypes[slot];
                exists = true;
                break;
            }
        }
        if (!exists) {
            ArenaTeamStats stub;
            stub.teamId = teamId;
            stub.teamType = kSlotTypes[slot];
            arenaTeamStats_.push_back(std::move(stub));
            changed = true;
        }
        queryArenaTeam(teamId);
    }
    if (changed && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ARENA_TEAM_UPDATE", {});
    }
}

void SocialHandler::setArenaTeamRosterSelection(uint32_t teamId, uint32_t memberIndex) {
    for (auto& r : arenaTeamRosters_) {
        if (r.teamId == teamId) {
            r.selectedMember = memberIndex;
            return;
        }
    }
}

uint32_t SocialHandler::getArenaTeamRosterSelection(uint32_t teamId) const {
    if (const auto* r = getArenaTeamRoster(teamId)) return r->selectedMember;
    return 0;
}

void SocialHandler::handleArenaTeamQueryResponse(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t teamId = packet.readUInt32();
    std::string teamName = packet.readString();
    uint32_t teamType = 0;
    if (packet.hasRemaining(4)) teamType = packet.readUInt32();
    bool hasEmblem = false;
    uint32_t backgroundColor = 0;
    uint32_t emblemStyle = 0xFFFFFFFFu;
    uint32_t emblemColor = 0;
    uint32_t borderStyle = 0xFFFFFFFFu;
    uint32_t borderColor = 0;
    if (packet.hasRemaining(20)) {
        backgroundColor = packet.readUInt32();
        emblemStyle     = packet.readUInt32();
        emblemColor     = packet.readUInt32();
        borderStyle     = packet.readUInt32();
        borderColor     = packet.readUInt32();
        hasEmblem       = true;
    }
    queriedArenaTeamIds_.insert(teamId);
    bool known = false;
    for (auto& s : arenaTeamStats_) {
        if (s.teamId == teamId) {
            s.teamName = teamName;
            if (teamType != 0) s.teamType = teamType;
            if (hasEmblem) {
                s.hasEmblem       = true;
                s.backgroundColor = backgroundColor;
                s.emblemStyle     = emblemStyle;
                s.emblemColor     = emblemColor;
                s.borderStyle     = borderStyle;
                s.borderColor     = borderColor;
            }
            known = true;
            break;
        }
    }
    if (!known) {
        ArenaTeamStats stub;
        stub.teamId = teamId;
        stub.teamName = teamName;
        stub.teamType = teamType;
        if (hasEmblem) {
            stub.hasEmblem       = true;
            stub.backgroundColor = backgroundColor;
            stub.emblemStyle     = emblemStyle;
            stub.emblemColor     = emblemColor;
            stub.borderStyle     = borderStyle;
            stub.borderColor     = borderColor;
        }
        arenaTeamStats_.push_back(std::move(stub));
    }
    bool updatedInspect = false;
    for (auto& insp : inspectResult_.arenaTeams) {
        if (insp.teamId == teamId) {
            insp.name = teamName;
            if (teamType != 0) insp.type = static_cast<uint8_t>(teamType);
            if (hasEmblem) {
                insp.hasEmblem       = true;
                insp.backgroundColor = backgroundColor;
                insp.emblemStyle     = emblemStyle;
                insp.emblemColor     = emblemColor;
                insp.borderStyle     = borderStyle;
                insp.borderColor     = borderColor;
            }
            updatedInspect = true;
        }
    }
    // A team's name arriving is what the PvP panel redraws on. Without this the
    // arena tabs kept whatever they were built with, so a team queried after
    // the panel opened stayed nameless until it was closed and opened again.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ARENA_TEAM_UPDATE", {});
        if (updatedInspect) {
            owner_.addonEventCallbackRef()("INSPECT_HONOR_UPDATE", {});
        }
    }
}

void SocialHandler::handleArenaTeamRoster(network::Packet& packet) {
    // TBC 2.4.3 (CMaNGOS ArenaTeam::Roster):
    //   teamId(4) + memberCount(4) + teamType(4) + members
    // WotLK 3.0.8+:
    //   teamId(4) + unk308(1) + memberCount(4) + teamType(4) + members (+ 2 floats if unk308 != 0)
    const bool isWotlk = !isPreWotlk();
    if (!packet.hasRemaining(isWotlk ? 13 : 12)) return;
    const uint32_t teamId = packet.readUInt32();
    const bool hasTrailingFloats = isWotlk && (packet.readUInt8() != 0);
    const uint32_t memberCount = std::min(packet.readUInt32(), 100u);
    const uint32_t teamType = packet.readUInt32();
    ArenaTeamRoster roster;
    roster.teamId = teamId;
    roster.teamType = teamType;
    roster.members.reserve(memberCount);
    for (uint32_t i = 0; i < memberCount; ++i) {
        if (!packet.hasRemaining(10)) break;
        ArenaTeamMember m;
        m.guid = packet.readUInt64();
        m.online = (packet.readUInt8() != 0);
        m.name = packet.readString();
        if (!packet.hasRemaining(6)) break;
        // CMaNGOS ArenaTeam.cpp:362 writes uint32(guid == GetCaptainGuid() ? 1 : 0).
        m.isCaptain = (packet.readUInt32() != 0);
        m.level     = packet.readUInt8();
        m.classId   = packet.readUInt8();
        if (!packet.hasRemaining(20)) break;
        m.weekGames = packet.readUInt32(); m.weekWins = packet.readUInt32();
        m.seasonGames = packet.readUInt32(); m.seasonWins = packet.readUInt32(); m.personalRating = packet.readUInt32();
        if (hasTrailingFloats) {
            if (!packet.hasRemaining(8)) break;
            packet.readFloat(); packet.readFloat();
        }
        roster.members.push_back(std::move(m));
    }
    bool replaced = false;
    for (auto& r : arenaTeamRosters_) {
        if (r.teamId == teamId) {
            roster.selectedMember = r.selectedMember;
            r = std::move(roster);
            replaced = true;
            break;
        }
    }
    if (!replaced) arenaTeamRosters_.push_back(std::move(roster));

    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ARENA_TEAM_ROSTER_UPDATE", {});
    }
}

void SocialHandler::handleArenaTeamInvite(network::Packet& packet) {
    std::string playerName = packet.readString();
    std::string teamName = packet.readString();
    // UIParent answers this with the ARENA_TEAM_INVITATION popup; no line.
    owner_.fireAddonEvent("ARENA_TEAM_INVITE_REQUEST", {playerName, teamName});
}

// ArenaTeamEvents (CMaNGOS ArenaTeam.h) are the GlobalStrings names, the
// strings in their order. Join and leave events also append an 8-byte ObjectGuid.
void SocialHandler::handleArenaTeamEvent(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    const uint8_t event = packet.readUInt8();
    uint8_t strCount = packet.hasRemaining(1) ? packet.readUInt8() : 0;
    std::vector<std::string> strings;
    for (uint8_t i = 0; i < strCount && packet.getSize() > packet.getReadPos(); ++i)
        strings.push_back(packet.readString());
    if (packet.hasRemaining(8)) {
        lastArenaTeamEventGuid_ = packet.readUInt64();
    } else {
        lastArenaTeamEventGuid_ = 0;
    }
    const char* name = nullptr;
    switch (event) {
        case 3: name = "ERR_ARENA_TEAM_JOIN_SS"; break;
        case 4: name = "ERR_ARENA_TEAM_LEAVE_SS"; break;
        case 5: name = "ERR_ARENA_TEAM_REMOVE_SSS"; break;
        case 6: name = "ERR_ARENA_TEAM_LEADER_IS_SS"; break;
        case 7: name = "ERR_ARENA_TEAM_LEADER_CHANGED_SSS"; break;
        case 8: name = "ERR_ARENA_TEAM_DISBANDED_S"; break;
        default: break;
    }
    if (name) owner_.systemGlobal(name, strings);
    else LOG_WARNING("SMSG_ARENA_TEAM_EVENT ", int(event), " with ", strings.size(), " string(s)");
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ARENA_TEAM_UPDATE", {});
        if (event >= 3 && event <= 7) {
            owner_.addonEventCallbackRef()("ARENA_TEAM_ROSTER_UPDATE", {"1"});
        }
    }
}

void SocialHandler::handleArenaTeamStats(network::Packet& packet) {
    if (!packet.hasRemaining(28)) return;
    ArenaTeamStats stats;
    stats.teamId = packet.readUInt32(); stats.rating = packet.readUInt32();
    stats.weekGames = packet.readUInt32(); stats.weekWins = packet.readUInt32();
    stats.seasonGames = packet.readUInt32(); stats.seasonWins = packet.readUInt32();
    stats.rank = packet.readUInt32();
    for (auto& s : arenaTeamStats_) {
        if (s.teamId == stats.teamId) {
            stats.teamName        = std::move(s.teamName);
            stats.teamType        = s.teamType;
            stats.hasEmblem       = s.hasEmblem;
            stats.backgroundColor = s.backgroundColor;
            stats.emblemStyle     = s.emblemStyle;
            stats.emblemColor     = s.emblemColor;
            stats.borderStyle     = s.borderStyle;
            stats.borderColor     = s.borderColor;
            s = std::move(stats);
            if (s.teamName.empty() || !s.hasEmblem) queryArenaTeam(s.teamId);
            if (owner_.addonEventCallbackRef()) {
                owner_.addonEventCallbackRef()("ARENA_TEAM_UPDATE", {});
            }
            return;
        }
    }
    const uint32_t newTeamId = stats.teamId;
    arenaTeamStats_.push_back(std::move(stats));
    queryArenaTeam(newTeamId);
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ARENA_TEAM_UPDATE", {});
    }
}

void SocialHandler::requestArenaTeamRoster(uint32_t teamId) {
    if (!owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_ARENA_TEAM_ROSTER));
    pkt.writeUInt32(teamId);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::handleArenaError(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    const uint32_t error = packet.readUInt32();
    // CMaNGOS TBC ArenaTeamHandler.cpp:353-361 sends uint32 unk (0 = ERR_ARENA_NO_TEAM_II)
    // followed by conditional uint8 arenaType (2, 3, or 5) when unk == 0.
    if (error == 0) {
        const uint8_t arenaType = packet.hasRemaining(1) ? packet.readUInt8() : 0;
        const std::string sz = std::to_string(arenaType);
        if (!owner_.globalString("ERR_ARENA_NO_TEAM_II").empty()) {
            owner_.systemGlobal("ERR_ARENA_NO_TEAM_II", {sz, sz});
        } else {
            owner_.addSystemChatMessage("You are not in a " + sz + "v" + sz + " arena team.");
        }
        return;
    }
    if (error == 1 && isPreWotlk()) {
        if (!owner_.globalString("ERR_ARENA_EXPIRED_CAIS").empty()) {
            owner_.systemGlobal("ERR_ARENA_EXPIRED_CAIS");
        } else {
            owner_.addSystemChatMessage(
                "You may not queue while one or more of your team members is under the effect of restricted play.");
        }
        return;
    }
    std::string msg;
    switch (error) {
        case 1: msg = "The other team is not big enough."; break;
        case 2: msg = "That team is full."; break;
        case 3: msg = "Not enough members to start."; break;
        case 4: msg = "Too many members."; break;
        default: msg = "Arena error (code " + std::to_string(error) + ")"; break;
    }
    owner_.addSystemChatMessage(msg);
}

void SocialHandler::handlePvpLogData(network::Packet& packet) {
    if (!PvpLogDataPacket::parse(packet, bgScoreboard_, !isPreWotlk())) return;

    for (auto& ps : bgScoreboard_.players) {
        // Resolve player name, race, class, and (for non-arena BGs) faction from
        // local player, visible entity, or name-query cache; query server if absent.
        if (ps.guid == owner_.getPlayerGuid()) {
            ps.name = owner_.lookupName(ps.guid);
            if (ps.name.empty()) {
                if (const auto* ch = owner_.getActiveCharacter()) ps.name = ch->name;
            }
            ps.raceId = owner_.getPlayerRace();
            ps.classId = owner_.getPlayerClass();
        } else {
            if (auto ent = owner_.getEntityManager().getEntity(ps.guid)) {
                if (ent->getType() == game::ObjectType::PLAYER || ent->getType() == game::ObjectType::UNIT) {
                    auto u = std::static_pointer_cast<game::Unit>(ent);
                    if (!u->getName().empty()) ps.name = u->getName();
                    const uint32_t bytes0 = u->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0));
                    if (bytes0 != 0) {
                        ps.raceId = static_cast<uint8_t>(bytes0 & 0xFF);
                        ps.classId = static_cast<uint8_t>((bytes0 >> 8) & 0xFF);
                    }
                }
            }
            if (ps.name.empty()) {
                ps.name = owner_.lookupName(ps.guid);
            }
            if (ps.raceId == 0) {
                ps.raceId = owner_.lookupPlayerRace(ps.guid);
            }
            if (ps.classId == 0) {
                ps.classId = owner_.lookupPlayerClass(ps.guid);
            }
            if (ps.name.empty() || ps.raceId == 0 || ps.classId == 0) {
                owner_.queryPlayerName(ps.guid);
            }
        }
        if (!bgScoreboard_.isArena) {
            const int faction = bgFactionFromRace(ps.raceId);
            if (faction >= 0) {
                ps.team = static_cast<uint8_t>(faction);
                ps.hasTeam = true;
            }
        }
    }
    // The scoreboard is drawn from this and asked for it by name -
    // RequestBattlefieldScoreData sends the query, UPDATE_BATTLEFIELD_SCORE is
    // the answer arriving. Every row, every column and the winner were parsed
    // and stored, and the frame that displays them was never told.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("UPDATE_BATTLEFIELD_SCORE", {});
}

void SocialHandler::onPlayerNameResolved(uint64_t guid, const std::string& name,
                                         uint8_t raceId, uint8_t classId) {
    bool updated = false;
    for (auto& ps : bgScoreboard_.players) {
        if (ps.guid != guid) continue;
        if (!name.empty() && ps.name != name) { ps.name = name; updated = true; }
        if (raceId != 0 && ps.raceId != raceId) {
            ps.raceId = raceId;
            updated = true;
            if (!bgScoreboard_.isArena) {
                const int faction = bgFactionFromRace(raceId);
                if (faction >= 0) {
                    ps.team = static_cast<uint8_t>(faction);
                    ps.hasTeam = true;
                }
            }
        }
        if (classId != 0 && ps.classId != classId) { ps.classId = classId; updated = true; }
    }
    if (updated && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("UPDATE_BATTLEFIELD_SCORE", {});
    }
    if (petitionInfo_.showUI && !name.empty() && owner_.addonEventCallbackRef()) {
        bool petitionMatch = (petitionInfo_.ownerGuid == guid);
        if (!petitionMatch) {
            for (const auto& sig : petitionInfo_.signatures) {
                if (sig.playerGuid == guid) { petitionMatch = true; break; }
            }
        }
        if (petitionMatch) {
            owner_.addonEventCallbackRef()("PETITION_SHOW", {});
        }
    }
}

void SocialHandler::updateLogoutCountdown(float deltaTime) {
    if (loggingOut_ && logoutCountdown_ > 0.0f) {
        logoutCountdown_ -= deltaTime;
        if (logoutCountdown_ < 0.0f) logoutCountdown_ = 0.0f;
    }
    // The bind prompt expires on its own; the server stops asking and the
    // pending bind lapses, so the dialog has to stop offering an answer.
    if (instanceLock_.active) {
        instanceLock_.secondsLeft -= deltaTime;
        if (instanceLock_.secondsLeft <= 0.0f) {
            instanceLock_.secondsLeft = 0.0f;
            instanceLock_.active = false;
            owner_.fireAddonEvent("INSTANCE_LOCK_STOP", {});
        }
    }
}

void SocialHandler::respondInstanceLock(bool accept) {
    // Accepting saves the player to the instance; declining sends them to the
    // graveyard. The server acts on whichever arrives and clears the pending
    // bind, so sending twice is worse than not sending at all.
    if (!instanceLock_.active || !owner_.getSocket()) return;
    instanceLock_.active = false;

    network::Packet resp(wireOpcode(Opcode::CMSG_INSTANCE_LOCK_RESPONSE));
    resp.writeUInt8(accept ? 1 : 0);
    owner_.getSocket()->send(resp);

    LOG_INFO("CMSG_INSTANCE_LOCK_RESPONSE: ", accept ? "accepted" : "declined");
    owner_.fireAddonEvent("INSTANCE_LOCK_STOP", {});
}

void SocialHandler::resetTransferState() {
    closeBattlefieldWindow(true);
    instanceLock_ = InstanceLockPrompt{};
    encounterUnitGuids_.fill(0);
    raidTargetGuids_.fill(0);
}

// ============================================================
// Moved opcode handlers (from GameHandler::registerOpcodeHandlers)
// ============================================================

void SocialHandler::handleInitializeFactions(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t count = packet.readUInt32();
    size_t needed = static_cast<size_t>(count) * 5;
    if (!packet.hasRemaining(needed)) { packet.skipAll(); return; }
    owner_.initialFactionsRef().clear();
    owner_.initialFactionsRef().reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        GameHandler::FactionStandingInit fs{};
        fs.flags = packet.readUInt8();
        fs.standing = static_cast<int32_t>(packet.readUInt32());
        owner_.initialFactionsRef().push_back(fs);
    }
    // Also keyed by faction, which is how everything that draws a standing
    // asks for one. This packet is indexed by ReputationListID and the map is
    // indexed by faction id, and only SMSG_SET_FACTION_STANDING wrote to the
    // map - so a standing was known from login and unreadable until it next
    // moved. The reputation tab drew every bar empty at Neutral however much
    // the character had earned, and so did this client's own panel and the
    // watched-faction bar, all three reading the same empty map.
    //
    // And each made whole: the packet carries what has been earned, and the
    // standing is that on top of where the faction starts for this race and
    // class. See factionBaseReputation.
    owner_.loadFactionNameCache();
    for (size_t repListId = 0; repListId < owner_.initialFactionsRef().size(); ++repListId) {
        const uint32_t factionId =
            owner_.getFactionIdByRepListId(static_cast<uint32_t>(repListId));
        if (factionId == 0) continue;
        auto& standing = owner_.initialFactionsRef()[repListId].standing;
        standing += owner_.factionBaseReputation(factionId);
        owner_.factionStandingsRef()[factionId] = standing;
    }
    LOG_INFO("Reputation: ", owner_.initialFactionsRef().size(),
             " factions initialised, ", owner_.factionStandingsRef().size(),
             " resolved to a faction id");
    // Whether each faction with a standing is hostile is the at-war flag this
    // packet carries, so units judged before it arrived are judged again.
    owner_.refreshUnitHostility();
    if (owner_.getWatchedFactionId() != 0) {
        owner_.fireAddonEvent("UPDATE_FACTION", {});
    }
}

void SocialHandler::handleSetFactionStanding(network::Packet& packet) {
    // Expansion wire layouts differ before the shared count + entries payload:
    //   Classic: count
    //   TBC:     RAF bonus (float), count
    //   WotLK:   RAF bonus (float), showVisual (uint8), count
    // Treating WotLK's first float byte as showVisual shifted the entire packet,
    // producing bogus counts, faction names, standings, and chat messages.
    bool showVisual = true;
    if (isActiveExpansion("wotlk")) {
        if (!packet.hasRemaining(9)) return;
        /*float rafBonus =*/ packet.readFloat();
        showVisual = (packet.readUInt8() != 0);
    } else if (isActiveExpansion("tbc")) {
        if (!packet.hasRemaining(8)) return;
        /*float rafBonus =*/ packet.readFloat();
    } else if (!packet.hasRemaining(4)) {
        return;
    }

    uint32_t count = packet.readUInt32();
    count = std::min(count, 128u);
    owner_.loadFactionNameCache();
    bool anyChanged = false;
    bool anyRankIncreased = false;
    for (uint32_t i = 0; i < count && packet.hasRemaining(8); ++i) {
        // The packet carries Faction.dbc ReputationListID, not the faction ID.
        uint32_t repListId = packet.readUInt32();
        int32_t  standing  = static_cast<int32_t>(packet.readUInt32());

        uint32_t factionId = owner_.getFactionIdByRepListId(repListId);
        if (factionId == 0) {
            LOG_WARNING("SMSG_SET_FACTION_STANDING: unknown repListId=", repListId,
                        " standing=", standing);
            continue;
        }
        // Earned only, as at login: the whole is this on top of the start.
        standing += owner_.factionBaseReputation(factionId);

        int32_t  oldStanding = 0;
        // SMSG_INITIALIZE_FACTIONS is indexed by ReputationListID and supplies the
        // standing before incremental updates. Without using it, the first message
        // reports the character's entire accumulated reputation as the gained amount.
        if (repListId < owner_.initialFactionsRef().size()) {
            oldStanding = owner_.initialFactionsRef()[repListId].standing;
            owner_.initialFactionsRef()[repListId].standing = standing;
        } else {
            auto it = owner_.factionStandingsRef().find(factionId);
            if (it != owner_.factionStandingsRef().end()) oldStanding = it->second;
        }
        owner_.factionStandingsRef()[factionId] = standing;
        const int32_t delta = standing - oldStanding;
        if (delta == 0) continue;
        anyChanged = true;
        // 2.4.3 (pair 6, ".modify rep"): the packet's first entry is the
        // faction that moved and gets FACTION_STANDING_INCREASED/DECREASED as
        // CHAT_MSG_COMBAT_FACTION_CHANGE; the spillover entries after it print
        // no amount. Any entry whose standing crosses a rank prints
        // FACTION_STANDING_CHANGED in chat ("You are now Honored with
        // Stormwind."). One UPDATE_FACTION per packet, after the lines.
        // WoWee printed every entry twice (a system line and the combat one).
        const std::string name = owner_.getFactionName(factionId);
        if (i == 0) {
            const std::string line = owner_.globalLine(
                delta > 0 ? "FACTION_STANDING_INCREASED" : "FACTION_STANDING_DECREASED",
                {name, std::to_string(std::abs(delta))});
            owner_.addLocalChatLine(ChatType::COMBAT_FACTION_CHANGE, line);
            if (!name.empty())
                owner_.fireAddonEvent("COMBAT_TEXT_UPDATE", {"FACTION", name, std::to_string(delta)});
        }
        const auto& before = reputationStandingFor(oldStanding);
        const auto& after = reputationStandingFor(standing);
        if (before.id != after.id) {
            const std::string label = owner_.globalString(("FACTION_STANDING_LABEL" + std::to_string(after.id)).c_str());
            owner_.systemGlobal("FACTION_STANDING_CHANGED", {label, name});
            if (after.id > before.id) {
                anyRankIncreased = true;
            }
        }
    }
    if (anyChanged) owner_.fireAddonEvent("UPDATE_FACTION", {});
    if (anyRankIncreased && showVisual) owner_.notifyReputationLevelUp();
}

void SocialHandler::handleSetFactionAtWar(network::Packet& packet) {
    if (!packet.hasRemaining(5)) { packet.skipAll(); return; }
    uint32_t repListId = packet.readUInt32();
    uint8_t  setAtWar  = packet.readUInt8();
    if (repListId < owner_.getInitialFactions().size()) {
        if (setAtWar)
            owner_.initialFactionsRef()[repListId].flags |=  GameHandler::FACTION_FLAG_AT_WAR;
        else
            owner_.initialFactionsRef()[repListId].flags &= ~GameHandler::FACTION_FLAG_AT_WAR;
        owner_.refreshUnitHostility();
        owner_.fireAddonEvent("UPDATE_FACTION", {});
    }
}

void SocialHandler::handleSetFactionVisible(network::Packet& packet) {
    // CMaNGOS-TBC ReputationMgr::SendVisible writes only uint32 repListId (4 bytes).
    if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
    const uint32_t repListId = packet.readUInt32();
    if (repListId >= owner_.getInitialFactions().size()) { packet.skipAll(); return; }

    auto& fs = owner_.initialFactionsRef()[repListId];
    const bool wasVisible = (fs.flags & GameHandler::FACTION_FLAG_VISIBLE) != 0;
    fs.flags |= GameHandler::FACTION_FLAG_VISIBLE;

    if (!wasVisible) {
        owner_.loadFactionNameCache();
        const uint32_t factionId = owner_.getFactionIdByRepListId(repListId);
        if (factionId != 0) {
            const auto& standing = reputationStandingFor(fs.standing);
            const std::string label = owner_.globalString(
                ("FACTION_STANDING_LABEL" + std::to_string(standing.id)).c_str());
            const std::string name = owner_.getFactionName(factionId);
            owner_.systemGlobal("FACTION_STANDING_CHANGED", {label, name});
        }
        owner_.fireAddonEvent("UPDATE_FACTION", {});
    }
}

void SocialHandler::handleGroupSetLeader(network::Packet& packet) {
    if (!packet.hasData()) return;
    std::string leaderName = packet.readString();
    // A new leader ends a running ready check on every client, silently: no
    // line, no READY_CHECK_FINISHED; ReadyCheckFrame closes on
    // GetReadyCheckTimeLeft() == 0 (pair 5, both sides of a promotion).
    resetReadyCheck();
    auto& pd = mutablePartyData();
    // The server's member list excludes this player. Resolve self before
    // notifying FrameXML, otherwise its party crown reads the previous leader.
    const auto* character = owner_.getActiveCharacter();
    if (character && character->name == leaderName) {
        pd.leaderGuid = owner_.getPlayerGuid();
    } else {
        for (const auto& m : pd.members) {
            if (m.name == leaderName) { pd.leaderGuid = m.guid; break; }
        }
    }
    if (!leaderName.empty()) {
        if (character && character->name == leaderName) owner_.systemGlobal("ERR_NEW_LEADER_YOU");
        else owner_.systemGlobal("ERR_NEW_LEADER_S", {leaderName});
    }
    // In a raid the roster that follows carries the change; native fires one
    // PARTY_LEADER_CHANGED for both (see handleGroupList).
    if (groupIsRaid(pd.groupType)) raidLeaderChangedPending_ = true;
    else owner_.fireAddonEvent("PARTY_LEADER_CHANGED", {});
    owner_.fireAddonEvent("GROUP_ROSTER_UPDATE", {});
}

// Thirty seconds after MSG_RAID_READY_CHECK the leader and assistants stop
// keeping answers; the asker names everyone still waiting and sends
// MSG_RAID_READY_CHECK_FINISHED, which the realm relays to the group. A
// member's timer just runs out (GetReadyCheckTimeLeft 0, which closes
// ReadyCheckFrame).
void SocialHandler::updateReadyCheck() {
    if (!readyCheckRunning_ || std::chrono::steady_clock::now() < readyCheckDeadline_) return;
    if (readyCheckInitiator_ == owner_.getPlayerGuid() && !readyCheckStatuses_.empty()) {
        std::string afk;
        for (const auto& [member, status] : readyCheckStatuses_) {
            if (status != ReadyCheckStatus::Waiting) continue;
            if (!afk.empty()) afk += owner_.globalString("PLAYER_LIST_DELIMITER");
            afk += groupMemberName(member);
        }
        if (!afk.empty()) owner_.systemGlobal("RAID_MEMBERS_AFK", {afk});
        if (owner_.getSocket()) owner_.getSocket()->send(network::Packet(wireOpcode(Opcode::MSG_RAID_READY_CHECK_FINISHED)));
    }
    resetReadyCheck();
}

void SocialHandler::flushDeferredRaidEvents() {
    if (raidLeaderChangedPending_) owner_.fireAddonEvent("PARTY_LEADER_CHANGED", {});
    if (raidMembersChangedPending_) owner_.fireAddonEvent("PARTY_MEMBERS_CHANGED", {});
    raidLeaderChangedPending_ = false;
    raidMembersChangedPending_ = false;
}

// ============================================================
// Minimap Ping
// ============================================================

void SocialHandler::sendMinimapPing(float wowX, float wowY) {
    if (owner_.getState() != WorldState::IN_WORLD) return;

    // MSG_MINIMAP_PING (CMSG direction): float posX + float posY
    // Server convention: posX = east/west axis = canonical Y (west)
    //                    posY = north/south axis = canonical X (north)
    const float serverX = wowY;  // canonical Y (west) → server posX
    const float serverY = wowX;  // canonical X (north) → server posY

    network::Packet pkt(wireOpcode(Opcode::MSG_MINIMAP_PING));
    pkt.writeFloat(serverX);
    pkt.writeFloat(serverY);
    owner_.getSocket()->send(pkt);

    // Add ping locally so the sender sees their own ping immediately
    GameHandler::MinimapPing localPing;
    localPing.senderGuid = owner_.activeCharacterGuidRef();
    localPing.wowX       = wowX;
    localPing.wowY       = wowY;
    localPing.age        = 0.0f;
    owner_.minimapPingsRef().push_back(localPing);
}

// ============================================================
// Summon Request
// ============================================================

void SocialHandler::handleSummonRequest(network::Packet& packet) {
    if (!packet.hasRemaining(16)) return;

    owner_.summonerGuidRef()        = packet.readUInt64();
    uint32_t zoneId             = packet.readUInt32();
    uint32_t timeoutMs          = packet.readUInt32();
    owner_.summonTimeoutSecRef()    = timeoutMs / 1000.0f;
    owner_.pendingSummonRequestRef()= true;

    owner_.summonerNameRef().clear();
    if (auto* unit = owner_.getUnitByGuid(owner_.summonerGuidRef())) {
        owner_.summonerNameRef() = unit->getName();
    }
    if (owner_.summonerNameRef().empty()) {
        owner_.summonerNameRef() = owner_.lookupName(owner_.summonerGuidRef());
    }
    if (owner_.summonerNameRef().empty()) {
        char tmp[32];
        std::snprintf(tmp, sizeof(tmp), "0x%llX",
                      static_cast<unsigned long long>(owner_.summonerGuidRef()));
        owner_.summonerNameRef() = tmp;
    }

    std::string msg = owner_.summonerNameRef() + " is summoning you";
    std::string zoneName = owner_.getAreaName(zoneId);
    owner_.summonAreaNameRef() = zoneName;
    if (!zoneName.empty())
        msg += " to " + zoneName;
    msg += '.';
    owner_.addSystemChatMessage(msg);
    LOG_INFO("SMSG_SUMMON_REQUEST: summoner=", owner_.summonerNameRef(),
             " zoneId=", zoneId, " timeout=", owner_.summonTimeoutSecRef(), "s");
    owner_.fireAddonEvent("CONFIRM_SUMMON", {});
}

/// Both answers to a summon: who summoned, then yes or no.
///
/// HandleSummonResponseOpcode reads `ObjectGuid summoner_guid` and then a bool,
/// nine bytes. Both answers were a single byte, so the server had one byte
/// where it wanted eight, ran off the end of the buffer and dropped the packet
/// - accepting a summon has never once reached it, and neither has declining
/// one. The same mistake as the battlefield answers below, made next door.
///
/// The guid is the one SMSG_SUMMON_REQUEST arrived with, which is already kept
/// so the message can name whoever cast it.
void SocialHandler::sendSummonResponse(bool accept) {
    if (!owner_.getSocket()) return;
    owner_.pendingSummonRequestRef() = false;
    network::Packet pkt(wireOpcode(Opcode::CMSG_SUMMON_RESPONSE));
    pkt.writeUInt64(owner_.summonerGuidRef());
    pkt.writeUInt8(accept ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::acceptSummon() {
    if (!owner_.pendingSummonRequestRef()) return;
    sendSummonResponse(true);
    LOG_INFO("Accepted summon from ", owner_.summonerNameRef());
}

void SocialHandler::declineSummon() {
    sendSummonResponse(false);
}

// ============================================================
// Battlefield Manager
// ============================================================

/// All three battlefield answers carry the battle id first.
///
/// HandleBfEntryInviteResponse reads `uint32 BattleId >> uint8 Accepted` and
/// the exit request reads a battle id alone. Both answers used to be a single
/// byte, so the server read the accept flag as the low byte of a battle id,
/// ran out of buffer and dropped the packet - accepting a Wintergrasp
/// invitation had never once reached it.
void SocialHandler::sendBfMgrResponse(Opcode op, uint32_t battleId, bool accept,
                                      bool withFlag) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(op));
    pkt.writeUInt32(battleId);
    if (withFlag) pkt.writeUInt8(accept ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::acceptBfMgrInvite() {
    if (!owner_.bfMgrInvitePendingRef()) return;
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_ENTRY_INVITE_RESPONSE,
                      owner_.getBfMgrBattleId(), true, true);
    owner_.bfMgrInvitePendingRef() = false;
    LOG_INFO("acceptBfMgrInvite: battle ", owner_.getBfMgrBattleId());
}

void SocialHandler::declineBfMgrInvite() {
    if (!owner_.bfMgrInvitePendingRef()) return;
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_ENTRY_INVITE_RESPONSE,
                      owner_.getBfMgrBattleId(), false, true);
    owner_.bfMgrInvitePendingRef() = false;
    LOG_INFO("declineBfMgrInvite: battle ", owner_.getBfMgrBattleId());
}

void SocialHandler::respondBfMgrQueueInvite(uint32_t battleId, bool accept) {
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_QUEUE_INVITE_RESPONSE,
                      battleId, accept, true);
    owner_.bfMgrInvitePendingRef() = false;
    LOG_INFO("respondBfMgrQueueInvite: battle ", battleId,
             accept ? " accepted" : " declined");
}

void SocialHandler::requestBfMgrExit(uint32_t battleId) {
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_EXIT_REQUEST,
                      battleId, false, false);
    LOG_INFO("requestBfMgrExit: battle ", battleId);
}

// ============================================================
// Calendar
// ============================================================

void SocialHandler::inviteToCalendarEvent(uint64_t eventId, uint64_t inviteId,
                                          const std::string& name,
                                          bool isPreInvite, bool isGuildEvent) {
    if (!owner_.isInWorld()) return;
    // eventId, inviteId, name, isPreInvite, isGuildEvent - CalendarHandler.cpp:515.
    // The two flags are ByteBuffer bools, which are one byte each on the wire.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_INVITE));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeString(name);
    pkt.writeUInt8(isPreInvite ? 1 : 0);
    pkt.writeUInt8(isGuildEvent ? 1 : 0);
    owner_.getSocket()->send(pkt);
    LOG_INFO("inviteToCalendarEvent: '", name, "' to event ", eventId,
             isPreInvite ? " (before it is created)" : "");
}

void SocialHandler::massInviteGuildToCalendarEvent(uint32_t minLevel,
                                                   uint32_t maxLevel,
                                                   uint32_t minRank) {
    if (!owner_.isInWorld()) return;
    // Its own opcode, not an invite with the name left out: the server picks
    // the members itself from these three bounds and never sees a name
    // (CalendarHandler.cpp:198, and Guild::MassInviteToEvent behind it).
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_GUILD_FILTER));
    pkt.writeUInt32(minLevel);
    pkt.writeUInt32(maxLevel);
    pkt.writeUInt32(minRank);
    owner_.getSocket()->send(pkt);
    LOG_INFO("massInviteGuildToCalendarEvent: levels ", minLevel, "-", maxLevel,
             ", rank ", minRank, " and above");
}

void SocialHandler::updateCalendarEvent(uint64_t eventId, uint64_t inviteId,
                                        const CalendarEventDraft& draft) {
    if (!owner_.isInWorld()) return;
    // The same body as adding, with the event and invite ids in front of it
    // (CalendarHandler.cpp:360). Written out rather than shared with
    // createCalendarEvent: the two are the same shape today and are two
    // different opcodes, and folding them together would make the next change
    // to one silently change the other.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_UPDATE_EVENT));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeString(draft.title);
    pkt.writeString(draft.description);
    pkt.writeUInt8(draft.type);
    pkt.writeUInt8(draft.repeatOption);
    pkt.writeUInt32(draft.maxInvites);
    pkt.writeUInt32(static_cast<uint32_t>(draft.dungeonId));
    pkt.writeUInt32(packWowPackedTime(draft.eventTime));
    pkt.writeUInt32(packWowPackedTime(draft.eventTime));
    pkt.writeUInt32(draft.flags);
    owner_.getSocket()->send(pkt);
    LOG_INFO("updateCalendarEvent: ", eventId, " '", draft.title, "'");
}

void SocialHandler::removeCalendarEvent(uint64_t eventId, uint64_t inviteId) {
    if (!owner_.isInWorld()) return;
    // The server reads the id and discards the rest, but the rest is still
    // written: it calls rfinish() rather than stopping, so a short packet is
    // a short read on its side rather than a tidy one.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_REMOVE_EVENT));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt32(0);   // flags
    owner_.getSocket()->send(pkt);
    LOG_INFO("removeCalendarEvent: ", eventId);
}

void SocialHandler::setCalendarInviteStatus(uint64_t inviteeGuid,
                                            uint64_t eventId, uint64_t inviteId,
                                            uint8_t status) {
    if (!owner_.isInWorld()) return;
    // packedGuid invitee, eventId, inviteId, ownerInviteId, status
    // (CalendarHandler.cpp:695). Setting someone *else's* status, which is what
    // an event's owner does to confirm or bench them - the player's own answer
    // is CMSG_CALENDAR_EVENT_RSVP and a different packet entirely.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_STATUS));
    pkt.writePackedGuid(inviteeGuid);
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt64(0);   // ownerInviteId
    pkt.writeUInt8(status);
    owner_.getSocket()->send(pkt);
    LOG_INFO("setCalendarInviteStatus: invitee ", inviteeGuid, " status ", status);
}

void SocialHandler::setCalendarInviteModerator(uint64_t inviteeGuid,
                                               uint64_t eventId,
                                               uint64_t inviteId, uint8_t rank) {
    if (!owner_.isInWorld()) return;
    // The same shape with a rank in place of the status
    // (CalendarHandler.cpp:727).
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_MODERATOR_STATUS));
    pkt.writePackedGuid(inviteeGuid);
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt64(0);   // ownerInviteId
    pkt.writeUInt8(rank);
    owner_.getSocket()->send(pkt);
    LOG_INFO("setCalendarInviteModerator: invitee ", inviteeGuid, " rank ", rank);
}

void SocialHandler::requestCalendarEvent(uint64_t eventId) {
    if (!owner_.isInWorld()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_GET_EVENT));
    pkt.writeUInt64(eventId);
    owner_.getSocket()->send(pkt);
    LOG_INFO("requestCalendarEvent: ", eventId);
}

void SocialHandler::createCalendarEvent(const CalendarEventDraft& draft) {
    if (!owner_.isInWorld()) return;
    // title, description, type, repeatable, maxInvites, dungeonId, then two
    // packed times and the flags - CalendarHandler.cpp:228.
    //
    // The second time is unused by the server (it is stored and never read),
    // but it is read off the wire, so leaving it out shifts the flags into it
    // and the flags off the end.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_ADD_EVENT));
    pkt.writeString(draft.title);
    pkt.writeString(draft.description);
    pkt.writeUInt8(draft.type);
    pkt.writeUInt8(draft.repeatOption);
    pkt.writeUInt32(draft.maxInvites);
    pkt.writeUInt32(static_cast<uint32_t>(draft.dungeonId));
    pkt.writeUInt32(packWowPackedTime(draft.eventTime));
    pkt.writeUInt32(packWowPackedTime(draft.eventTime));
    pkt.writeUInt32(draft.flags);
    owner_.getSocket()->send(pkt);
    LOG_INFO("createCalendarEvent: '", draft.title, "' type ", draft.type,
             " on ", draft.eventTime.day, "/", draft.eventTime.month, "/",
             draft.eventTime.fullYear());
}

void SocialHandler::respondToCalendarInvite(uint64_t eventId, uint64_t inviteId,
                                            uint32_t status) {
    if (!owner_.isInWorld()) return;
    // uint64 eventId, uint64 inviteId, uint32 status - CalendarHandler.cpp:630.
    // The status is a CalendarInviteStatus: 1 accepted, 2 declined, 8
    // tentative, 9 removed. The server answers with an event-status alert and
    // clears the pending action, so nothing is assumed here.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_RSVP));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt32(status);
    owner_.getSocket()->send(pkt);
    LOG_INFO("respondToCalendarInvite: event ", eventId, " invite ", inviteId,
             " status ", status);
}

void SocialHandler::requestCalendar() {
    if (!owner_.isInWorld()) return;
    // CMSG_CALENDAR_GET_CALENDAR has no payload
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_GET_CALENDAR));
    owner_.getSocket()->send(pkt);
    LOG_INFO("requestCalendar: sent CMSG_CALENDAR_GET_CALENDAR");
    // Also request pending invite count
    network::Packet numPkt(wireOpcode(Opcode::CMSG_CALENDAR_GET_NUM_PENDING));
    owner_.getSocket()->send(numPkt);
}

// ============================================================
// Methods moved from GameHandler
// ============================================================

void SocialHandler::sendSetDifficulty(uint32_t difficulty, bool raid) {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot change difficulty: not in world");
        return;
    }

    // MSG_SET_DUNGEON_DIFFICULTY, not CMSG_CHANGEPLAYER_DIFFICULTY. The latter
    // is a real opcode number and the server registers it with Handle_NULL and
    // STATUS_NEVER - it is read off the wire and discarded - so every
    // difficulty change ever sent from here went nowhere. Both of the real ones
    // carry a single uint32 mode.
    const Opcode op = raid ? Opcode::MSG_SET_RAID_DIFFICULTY
                           : Opcode::MSG_SET_DUNGEON_DIFFICULTY;
    network::Packet packet(wireOpcode(op));
    packet.writeUInt32(difficulty);
    owner_.getSocket()->send(packet);
    LOG_INFO(raid ? "MSG_SET_RAID_DIFFICULTY sent: difficulty="
                  : "MSG_SET_DUNGEON_DIFFICULTY sent: difficulty=", difficulty);
    // 2.4.3 takes its own request as the new setting: the server answers a
    // player outside a group with SMSG_INSTANCE_RESET only, and the native
    // client switched the entrance portals to heroic at once
    // (_experiments/20261119T143842.heroic_portal_difficulty, qd_outside_heroic).
    if (!raid) setDungeonDifficulty(difficulty);
}

void SocialHandler::toggleHelm() {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot toggle helm: not in world or not connected");
        return;
    }

    owner_.helmVisibleRef() = !owner_.helmVisibleRef();
    auto packet = ShowingHelmPacket::build(owner_.helmVisibleRef());
    owner_.getSocket()->send(packet);
    // The flag alone changed nothing on screen: it was set, sent to the server
    // and never read. Mark equipment dirty so the helm model and the hair under
    // it are both rebuilt from it.
    owner_.markOnlineEquipmentDirty();
    LOG_INFO("Helm visibility toggled: ", owner_.helmVisibleRef());
}

void SocialHandler::toggleCloak() {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot toggle cloak: not in world or not connected");
        return;
    }

    owner_.cloakVisibleRef() = !owner_.cloakVisibleRef();
    auto packet = ShowingCloakPacket::build(owner_.cloakVisibleRef());
    owner_.getSocket()->send(packet);
    LOG_INFO("Cloak visibility toggled: ", owner_.cloakVisibleRef());
}

void SocialHandler::setStandState(uint8_t standState) {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot change stand state: not in world or not connected");
        return;
    }

    auto packet = StandStateChangePacket::build(standState);
    owner_.getSocket()->send(packet);
    LOG_INFO("Changed stand state to: ", static_cast<int>(standState));
}

void SocialHandler::sendAlterAppearance(uint32_t hairStyleEntry, uint32_t hairColor,
                                        uint32_t facialHairEntry, uint32_t skinColorEntry) {
    if (!owner_.isInWorld()) return;
    auto pkt = AlterAppearancePacket::build(hairStyleEntry, hairColor,
                                            facialHairEntry, skinColorEntry);
    owner_.getSocket()->send(pkt);
    LOG_INFO("sendAlterAppearance: hairEntry=", hairStyleEntry,
             " color=", hairColor, " facialEntry=", facialHairEntry,
             " skinEntry=", skinColorEntry);
}

void SocialHandler::deleteGmTicket() {
    if (!owner_.isInWorld()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_GMTICKET_DELETETICKET));
    owner_.getSocket()->send(pkt);
    owner_.gmTicketActiveRef() = false;
    owner_.gmTicketTextRef().clear();
    LOG_INFO("Deleting GM ticket");
}

void SocialHandler::setGroupAssistant(uint64_t guid, bool apply) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (guid == 0) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_ASSISTANT_LEADER));
    packet.writeUInt64(guid);
    packet.writeUInt8(apply ? 1 : 0);
    owner_.getSocket()->send(packet);
}

void SocialHandler::requestContactList() {
    if (!owner_.isInWorld() || !owner_.getSocket()) return;
    // Once a second. FriendsFrame_Update calls ShowFriends every time it
    // redraws, and it redraws on every friend status line - so an unthrottled
    // send answers each one with a request for the whole list again.
    const auto now = std::chrono::steady_clock::now();
    if (now - lastContactListRequest_ < std::chrono::seconds(1)) return;
    lastContactListRequest_ = now;
    // Two names for one request. Vanilla calls it CMSG_FRIEND_LIST and sends
    // it empty; TBC renamed it CMSG_CONTACT_LIST and gave it a flags word.
    // Checked against the opcode maps: classic names only the first, TBC and
    // WotLK only the second.
    if (isClassicLikeExpansion()) {
        const uint32_t wire = wireOpcode(Opcode::CMSG_FRIEND_LIST);
        if (wire == 0xFFFF) return;
        network::Packet pkt(static_cast<uint16_t>(wire));
        owner_.getSocket()->send(pkt);
        return;
    }
    const uint32_t wire = wireOpcode(Opcode::CMSG_CONTACT_LIST);
    if (wire == 0xFFFF) return;
    network::Packet pkt(static_cast<uint16_t>(wire));
    // Which lists to send back. AzerothCore reads one uint32 and hands it
    // straight to SendSocialList; SOCIAL_FLAG_ALL is friend, ignored and muted
    // together, which is what the panel shows across its three tabs.
    constexpr uint32_t kSocialFlagAll = 0x07;
    pkt.writeUInt32(kSocialFlagAll);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::requestBattlefieldPositions() {
    if (!owner_.isInWorld() || !owner_.getSocket()) return;
    // Only in one. AzerothCore drops the request outright when the player has
    // no battleground, so asking anywhere else is bytes for nothing.
    if (!owner_.isBattlegroundMap(owner_.getCurrentMapId())) return;
    // Once a second. The interface asks from WorldMapFrame_OnUpdate, so an
    // unthrottled send is one packet per frame for as long as the map is open.
    const auto now = std::chrono::steady_clock::now();
    if (now - lastBgPositionRequest_ < std::chrono::seconds(1)) return;
    lastBgPositionRequest_ = now;
    network::Packet pkt(wireOpcode(Opcode::MSG_BATTLEGROUND_PLAYER_POSITIONS));
    owner_.getSocket()->send(pkt);
}

// MSG_GUILD_EVENT_LOG_QUERY: ask, with no payload. The reply is the same
// opcode and is parsed below.
void SocialHandler::requestGuildBankLog(uint8_t tab) {
    if (!owner_.isInWorld() || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::MSG_GUILD_BANK_LOG_QUERY));
    pkt.writeUInt8(tab);
    owner_.getSocket()->send(pkt);
    LOG_INFO("MSG_GUILD_BANK_LOG_QUERY: tab ", static_cast<int>(tab));
}

// The reply, which shares its opcode with the request.
//
//   uint8 tab
//   uint8 count
//   per entry:
//     int8   type
//     uint64 playerGuid
//     the payload the type calls for - an item and a count, those plus a
//     destination tab for a move, or a sum of money for everything else
//     uint32 secondsAgo
//
// Nothing sent the query, so nothing ever arrived to parse: the guild bank's
// log tab counted zero transactions and drew an empty page over a log the
// server keeps.
void SocialHandler::handleGuildBankLog(network::Packet& packet) {
    uint8_t tab = 0;
    std::vector<GuildBankLogEntry> entries;
    const bool isTbc = isActiveExpansion("tbc");
    if (!GuildBankLogParser::parse(packet, tab, entries, isTbc)) {
        packet.skipAll();
        return;
    }
    packet.skipAll();
    if (tab >= guildBankLogs_.size()) return;

    for (const auto& e : entries) {
        if (e.itemId) owner_.ensureItemInfo(e.itemId);
        if (e.playerGuid && owner_.lookupName(e.playerGuid).empty()) {
            owner_.queryPlayerName(e.playerGuid);
        }
    }
    guildBankLogs_[tab] = std::move(entries);
    LOG_INFO("MSG_GUILD_BANK_LOG_QUERY reply: tab ", static_cast<int>(tab),
             ", ", guildBankLogs_[tab].size(), " entries");
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("GUILDBANKLOG_UPDATE", {});
    }
}

void SocialHandler::requestGuildEventLog() {
    if (!owner_.isInWorld()) return;
    network::Packet pkt(wireOpcode(Opcode::MSG_GUILD_EVENT_LOG_QUERY));
    owner_.getSocket()->send(pkt);
}

// The reply. Two of the five fields are conditional, which is the whole
// difficulty: a reader that always takes the second guid loses eight bytes on
// every join and leave, and those are most of a guild log.
//
// Types, from AzerothCore's GuildEventLogTypes: 1 invite, 2 join, 3 promote,
// 4 demote, 5 remove, 6 leave.
void SocialHandler::handleGuildEventLog(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 1) return;
    const uint8_t count = packet.readUInt8();
    guildEventLog_.clear();
    guildEventLog_.reserve(count);
    for (uint8_t i = 0; i < count; ++i) {
        if (rem() < 9) break;                 // type + one guid at minimum
        GuildEventLogEntry e;
        e.type = packet.readUInt8();
        e.playerGuid = packet.readUInt64();
        // Everything but join (2) and leave (6) names a second player.
        if (e.type != 2 && e.type != 6) {
            if (rem() < 8) break;
            e.otherGuid = packet.readUInt64();
        }
        // Promote (3) and demote (4) carry the new rank.
        if (e.type == 3 || e.type == 4) {
            if (rem() < 1) break;
            e.newRank = packet.readUInt8();
        }
        if (rem() < 4) break;
        e.secondsAgo = packet.readUInt32();
        guildEventLog_.push_back(e);
    }
    LOG_INFO("Guild event log: ", guildEventLog_.size(), " entries");
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("GUILD_EVENT_LOG_UPDATE", {});
}

// CMSG_GMTICKET_SYSTEMSTATUS: is the ticket queue open at all. The reply,
// SMSG_GMTICKET_SYSTEMSTATUS, was already parsed - asking was the missing half,
// and the help frame asks every time it is shown.
void SocialHandler::requestGmSystemStatus() {
    if (!owner_.isInWorld()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_GMTICKET_SYSTEMSTATUS));
    owner_.getSocket()->send(pkt);
}

void SocialHandler::requestGmTicket() {
    if (!owner_.isInWorld()) return;
    // CMSG_GMTICKET_GETTICKET has no payload - server responds with SMSG_GMTICKET_GETTICKET
    network::Packet pkt(wireOpcode(Opcode::CMSG_GMTICKET_GETTICKET));
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("Sent CMSG_GMTICKET_GETTICKET - querying open ticket status");
}

} // namespace game
} // namespace wowee
