// Native TBC 2.4.3 plays client-side EMOTE_TALK (anim 60) on the local player
// whenever initiating an interaction with an in-range, interactable NPC unit
// (QuestGiver, Gossip, Vendor, Trainer, Banker, FlightMaster, Innkeeper,
// Auctioneer, GuildMaster, Battlemaster), without broadcasting SMSG_EMOTE to
// remote observers. It does not play for GameObject questgivers (Wanted
// Posters), out-of-range NPCs, non-interactable creatures, or follow-up panel
// option clicks.
#include <catch_amalgamated.hpp>

#include "game_replay.hpp"

#include <vector>

using replay::Session;
using replay::UpdateObject;
using wowee::game::ObjectType;
using wowee::game::Opcode;
using UF = wowee::game::UF;

namespace {

void spawnPlayer(Session& s, uint32_t hp = 100) {
    s.receive(UpdateObject().tbc().create(
        Session::kPlayerGuid, ObjectType::PLAYER,
        {{UF::UNIT_FIELD_HEALTH, hp}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, true));
}

void spawnNpc(Session& s, uint64_t guid, uint32_t npcFlags) {
    s.receive(UpdateObject().tbc().create(
        guid, ObjectType::UNIT,
        {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
         {UF::UNIT_NPC_FLAGS, npcFlags}}));
}

} // namespace

TEST_CASE("local player plays talk emote when interacting with any service NPC in range",
          "[replay][npc-talk]") {
    Session s("tbc");
    spawnPlayer(s);
    auto& gh = s.handler();
    gh.setPosition(2.0f, 0.0f, 0.0f);

    std::vector<uint64_t> talkedTo;
    gh.setLocalNpcInteractTalkCallback([&](uint64_t guid) { talkedTo.push_back(guid); });

    struct Case {
        uint64_t guid;
        uint32_t npcFlags;
    };
    const Case npcs[] = {
        {0xF1300000F0000001ull, 1u},        // Gossip (Stormwind Guard)
        {0xF1300000F1000002ull, 2u},        // QuestGiver (Remy "Two Times")
        {0xF1300000F0000003ull, 3u},        // Gossip + QuestGiver (Marshal Dughan)
        {0xF130000042000004ull, 128u},      // Vendor (Tharynn Bouden)
        {0xF130000202000005ull, 16u},       // Trainer (Smith Argus)
        {0xF130000997000006ull, 131072u},   // Banker (Olivia Burnside)
        {0xF130000160000007ull, 8192u},     // FlightMaster (Dungar Longdrink)
        {0xF130000127000008ull, 65536u},    // Innkeeper (Innkeeper Farley)
        {0xF130003D2B000009ull, 2097152u},  // Auctioneer (Auctioneer Jaxon)
        {0xF13000050E00000Aull, 4096u},     // GuildMaster (Aldric Moore)
        {0xF130001CF200000Bull, 1048576u},  // Battlemaster (Thelman Slatefist)
    };

    for (const auto& c : npcs) {
        spawnNpc(s, c.guid, c.npcFlags);
        gh.interactWithNpc(c.guid);
    }

    REQUIRE(talkedTo.size() == 11);
    for (size_t i = 0; i < talkedTo.size(); ++i) {
        CHECK(talkedTo[i] == npcs[i].guid);
    }
    // 10 CMSG_GOSSIP_HELLO + 1 CMSG_BATTLEMASTER_HELLO; no CMSG_EMOTE sent.
    CHECK(s.sent().of(Opcode::CMSG_GOSSIP_HELLO).size() == 10);
    CHECK(s.sent().of(Opcode::CMSG_BATTLEMASTER_HELLO).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_EMOTE).empty());
    CHECK(s.sent().of(Opcode::CMSG_TEXT_EMOTE).empty());
}

TEST_CASE("local player does not play talk emote for non-interactable, out-of-range, or GameObject questgivers",
          "[replay][npc-talk]") {
    Session s("tbc");
    spawnPlayer(s);
    auto& gh = s.handler();

    std::vector<uint64_t> talkedTo;
    gh.setLocalNpcInteractTalkCallback([&](uint64_t guid) { talkedTo.push_back(guid); });

    constexpr uint64_t kCritter = 0xF13000151E000001ull;
    constexpr uint64_t kDughan = 0xF1300000F0000002ull;
    constexpr uint64_t kWantedPoster = 0xF11000002F000003ull;

    spawnNpc(s, kCritter, 0u);  // NpcFlags == 0 (Palomino / Rabbit)
    spawnNpc(s, kDughan, 3u);   // QuestGiver + Gossip
    s.receive(UpdateObject().tbc().create(
        kWantedPoster, ObjectType::GAMEOBJECT,
        {{UF::GAMEOBJECT_DISPLAYID, 129}}));

    // Non-interactable creature in range: no talk.
    gh.setPosition(2.0f, 0.0f, 0.0f);
    gh.interactWithNpc(kCritter);
    CHECK(talkedTo.empty());

    // Interactable NPC out of interaction reach (> 5.55 yd): no talk.
    gh.setPosition(10.0f, 0.0f, 0.0f);
    gh.interactWithNpc(kDughan);
    CHECK(talkedTo.empty());

    // GameObject questgiver (Wanted Poster) in range: no talk.
    gh.setPosition(2.0f, 0.0f, 0.0f);
    gh.interactWithGameObject(kWantedPoster);
    gh.interactWithNpc(kWantedPoster);
    CHECK(talkedTo.empty());

    // Now interact with Dughan in range: talks once.
    gh.interactWithNpc(kDughan);
    REQUIRE(talkedTo.size() == 1);
    CHECK(talkedTo[0] == kDughan);

    // Follow-up panel clicks (selecting a quest/option) do not re-trigger talk.
    gh.selectGossipQuest(62);
    gh.selectGossipOption(0);
    CHECK(talkedTo.size() == 1);
}

TEST_CASE("corpse does not talk to NPCs while ghost talking to spirit healer does",
          "[replay][npc-talk]") {
    Session s("tbc");
    spawnPlayer(s, 0);
    auto& gh = s.handler();
    gh.setPosition(2.0f, 0.0f, 0.0f);

    std::vector<uint64_t> talkedTo;
    gh.setLocalNpcInteractTalkCallback([&](uint64_t guid) { talkedTo.push_back(guid); });

    constexpr uint64_t kSpiritHealer = 0xF13000195B000001ull;
    spawnNpc(s, kSpiritHealer, 0x00004000u);  // NPC_FLAG_SPIRIT_HEALER

    // Corpse (dead, not ghost): no talk animation.
    gh.interactWithNpc(kSpiritHealer);
    CHECK(talkedTo.empty());

    // Ghost (dead + PLAYER_FLAGS_GHOST): can talk to Spirit Healer.
    s.receive(UpdateObject().tbc().values(
        Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x00000010u}}));
    gh.interactWithNpc(kSpiritHealer);
    REQUIRE(talkedTo.size() == 1);
    CHECK(talkedTo[0] == kSpiritHealer);
}

TEST_CASE("hostile, unfriendly, and at-war NPCs are not interactable even with gossip or service flags",
          "[replay][npc-talk]") {
    Session s("tbc");
    spawnPlayer(s);
    auto& gh = s.handler();
    gh.setPosition(2.0f, 0.0f, 0.0f);

    // Faction templates:
    //  1642 -> repListId 0: Peace-forced Hostile (Silverwing Emissary vs Horde, standing -4200, rank 2)
    //  1722 -> repListId 1: Peace-forced Unfriendly (Kurenai Caregiver Isel vs Horde, standing -1200, rank 3)
    //  1818 -> repListId 2: Neutral when peaceful (standing 0, rank 4)
    //  1819 -> repListId 3: Neutral standing (0) with FACTION_FLAG_AT_WAR (0x02) -> hostile
    //  1641 -> repListId 4: Friendly (Warsong Emissary vs Horde, standing 6000, rank 6)
    gh.setFactionHostileMap({{1642, false}, {1722, false}, {1818, false}, {1819, false}, {1641, false}});
    gh.setFactionFriendlyMap({{1642, false}, {1722, false}, {1818, false}, {1819, false}, {1641, true}});
    gh.setFactionTemplateRepList({{1642, 0}, {1722, 1}, {1818, 2}, {1819, 3}, {1641, 4}});
    wowee::game::GameHandlerTestAccess::setFaction(gh, 890, 0, "Silverwing Sentinels");
    wowee::game::GameHandlerTestAccess::setFaction(gh, 978, 1, "Kurenai");
    wowee::game::GameHandlerTestAccess::setFaction(gh, 1011, 2, "Lower City");
    wowee::game::GameHandlerTestAccess::setFaction(gh, 21, 3, "Booty Bay");
    wowee::game::GameHandlerTestAccess::setFaction(gh, 889, 4, "Warsong Outriders");

    wowee::network::Packet initFactions(wowee::game::wireOpcode(Opcode::SMSG_INITIALIZE_FACTIONS));
    initFactions.writeUInt32(5);
    // 0: Hostile (-4200), visible (0x01), not At War (peace-forced)
    initFactions.writeUInt8(0x01);
    initFactions.writeUInt32(static_cast<uint32_t>(static_cast<int32_t>(-4200)));
    // 1: Unfriendly (-1200), visible (0x01), not At War
    initFactions.writeUInt8(0x01);
    initFactions.writeUInt32(static_cast<uint32_t>(static_cast<int32_t>(-1200)));
    // 2: Neutral (0), visible (0x01), peaceful
    initFactions.writeUInt8(0x01);
    initFactions.writeUInt32(0u);
    // 3: Neutral (0), visible + At War (0x01 | 0x02)
    initFactions.writeUInt8(0x03);
    initFactions.writeUInt32(0u);
    // 4: Honored (+6000), visible (0x01), peaceful
    initFactions.writeUInt8(0x01);
    initFactions.writeUInt32(6000u);
    s.receive(std::move(initFactions));

    std::vector<uint64_t> talkedTo;
    gh.setLocalNpcInteractTalkCallback([&](uint64_t guid) { talkedTo.push_back(guid); });

    auto spawnFactionNpc = [&](uint64_t guid, uint32_t npcFlags, uint32_t factionTemplate,
                               uint32_t unitFlags = 0u) {
        s.receive(UpdateObject().tbc().create(
            guid, ObjectType::UNIT,
            {{UF::UNIT_FIELD_HEALTH, 100},
             {UF::UNIT_FIELD_MAXHEALTH, 100},
             {UF::UNIT_NPC_FLAGS, npcFlags},
             {UF::UNIT_FIELD_FACTIONTEMPLATE, factionTemplate},
             {UF::UNIT_FIELD_FLAGS, unitFlags}}));
    };

    constexpr uint64_t kRedEmissary      = 0xF130003AFE000001ull; // Silverwing Emissary (Gossip + Battlemaster, ImmuneToPC)
    constexpr uint64_t kRedBattlemaster  = 0xF130003AFE000002ull; // Pure Battlemaster
    constexpr uint64_t kOrangeInnkeeper  = 0xF130004CD6000003ull; // Caregiver Isel (Gossip + Vendor + Innkeeper)
    constexpr uint64_t kAtWarNeutral     = 0xF130004CD7000004ull; // Neutral standing, At War
    constexpr uint64_t kPeacefulNeutral  = 0xF130004CD8000005ull; // Ernie Packwell (Neutral Vendor + Gossip)
    constexpr uint64_t kFriendlyEmissary = 0xF130003AFD000006ull; // Friendly pure Battlemaster

    spawnFactionNpc(kRedEmissary, 0x00100001u, 1642u, 0x00008100u);
    spawnFactionNpc(kRedBattlemaster, 0x00100000u, 1642u, 0x00008100u);
    spawnFactionNpc(kOrangeInnkeeper, 0x00010081u, 1722u);
    spawnFactionNpc(kAtWarNeutral, 0x00000081u, 1819u);
    spawnFactionNpc(kPeacefulNeutral, 0x00000081u, 1818u);
    spawnFactionNpc(kFriendlyEmissary, 0x00100000u, 1641u, 0x00008100u);

    const auto* redUnit = static_cast<const wowee::game::Unit*>(gh.getEntityManager().getEntity(kRedEmissary).get());
    const auto* orangeUnit = static_cast<const wowee::game::Unit*>(gh.getEntityManager().getEntity(kOrangeInnkeeper).get());
    const auto* atWarUnit = static_cast<const wowee::game::Unit*>(gh.getEntityManager().getEntity(kAtWarNeutral).get());
    const auto* neutralUnit = static_cast<const wowee::game::Unit*>(gh.getEntityManager().getEntity(kPeacefulNeutral).get());
    const auto* friendlyUnit = static_cast<const wowee::game::Unit*>(gh.getEntityManager().getEntity(kFriendlyEmissary).get());
    REQUIRE(redUnit != nullptr);
    REQUIRE(orangeUnit != nullptr);
    REQUIRE(atWarUnit != nullptr);
    REQUIRE(neutralUnit != nullptr);
    REQUIRE(friendlyUnit != nullptr);

    // Peace-forced Hostile (reaction 2, not hostile flag): non-interactable.
    CHECK_FALSE(redUnit->isHostile());
    CHECK(gh.unitReactionToPlayer(*redUnit) == 2);
    CHECK_FALSE(gh.canInteractWithNpc(*redUnit));
    gh.interactWithNpc(kRedEmissary);
    gh.interactWithNpc(kRedBattlemaster);

    // Peace-forced Unfriendly (reaction 3): non-interactable.
    CHECK_FALSE(orangeUnit->isHostile());
    CHECK(gh.unitReactionToPlayer(*orangeUnit) == 3);
    CHECK_FALSE(gh.canInteractWithNpc(*orangeUnit));
    gh.interactWithNpc(kOrangeInnkeeper);

    // Neutral standing with At War (hostile == true, reaction 4): non-interactable.
    CHECK(atWarUnit->isHostile());
    CHECK(gh.unitReactionToPlayer(*atWarUnit) == 4);
    CHECK_FALSE(gh.canInteractWithNpc(*atWarUnit));
    gh.interactWithNpc(kAtWarNeutral);

    CHECK(talkedTo.empty());
    CHECK(s.sent().of(Opcode::CMSG_GOSSIP_HELLO).empty());
    CHECK(s.sent().of(Opcode::CMSG_BATTLEMASTER_HELLO).empty());

    // Peaceful Neutral (reaction 4) and Friendly (reaction >= 5): interactable.
    CHECK(gh.unitReactionToPlayer(*neutralUnit) == 4);
    CHECK(gh.canInteractWithNpc(*neutralUnit));
    gh.interactWithNpc(kPeacefulNeutral);

    CHECK(gh.unitReactionToPlayer(*friendlyUnit) >= 5);
    CHECK(gh.canInteractWithNpc(*friendlyUnit));
    gh.interactWithNpc(kFriendlyEmissary);

    REQUIRE(talkedTo.size() == 2);
    CHECK(talkedTo[0] == kPeacefulNeutral);
    CHECK(talkedTo[1] == kFriendlyEmissary);
    CHECK(s.sent().of(Opcode::CMSG_GOSSIP_HELLO).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_BATTLEMASTER_HELLO).size() == 1);

    // Ghost player cannot interact with opposite-faction hostile Spirit Guide, only friendly/neutral Spirit Healers/Guides.
    constexpr uint64_t kHostileSpiritGuide  = 0xF130003337000007ull;
    constexpr uint64_t kFriendlySpiritGuide = 0xF130003338000008ull;
    spawnFactionNpc(kHostileSpiritGuide, 0x00008000u, 1642u);  // NPC_FLAG_SPIRIT_GUIDE, Hostile
    spawnFactionNpc(kFriendlySpiritGuide, 0x00008000u, 1641u); // NPC_FLAG_SPIRIT_GUIDE, Friendly
    s.receive(UpdateObject().tbc().values(
        Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 0u}, {UF::PLAYER_FLAGS, 0x00000010u}}));

    const auto* hostileGuide = static_cast<const wowee::game::Unit*>(gh.getEntityManager().getEntity(kHostileSpiritGuide).get());
    const auto* friendlyGuide = static_cast<const wowee::game::Unit*>(gh.getEntityManager().getEntity(kFriendlySpiritGuide).get());
    REQUIRE(hostileGuide != nullptr);
    REQUIRE(friendlyGuide != nullptr);
    CHECK_FALSE(gh.canInteractWithNpc(*hostileGuide));
    CHECK(gh.canInteractWithNpc(*friendlyGuide));

    gh.interactWithNpc(kHostileSpiritGuide);
    CHECK(s.sent().of(Opcode::CMSG_AREA_SPIRIT_HEALER_QUERY).empty());
    gh.interactWithNpc(kFriendlySpiritGuide);
    CHECK(s.sent().of(Opcode::CMSG_AREA_SPIRIT_HEALER_QUERY).size() == 1);
}
