// Which skin-atlas regions a worn item paints.
//
// Cowl of Nature's Breath (28803, ItemDisplayInfo 44896) names a black leather
// chest, sleeves and bracers in its texture columns - leftover mannequin art.
// Painting every column put that outfit on the dressing-room figure in place
// of the tunic it was wearing. Native 2.4.3 paints only the regions the item's
// slot owns; the per-slot sets were measured on pair 17
// (_experiments/20261127T232340Z.helmet_preview_wrong/probe_pair17_v2/).
#include "tbc_data_test_util.hpp"
#include <catch_amalgamated.hpp>
#include "pipeline/dbc_loader.hpp"
#include "pipeline/item_textures.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using wowee::pipeline::itemPaintsRegion;
using wowee::pipeline::itemTextureRegionMask;
using wowee::pipeline::npcEquipSlotInventoryType;

namespace {

enum Region { ArmUpper, ArmLower, Hand, TorsoUpper, TorsoLower, LegUpper, LegLower, Foot };

std::vector<int> paintedRegions(uint8_t invType) {
    std::vector<int> out;
    for (int r = 0; r < 8; ++r) {
        if (itemPaintsRegion(invType, r)) out.push_back(r);
    }
    return out;
}

std::vector<uint8_t> readBinaryFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return {std::istreambuf_iterator<char>(in), {}};
}

} // namespace

TEST_CASE("per-slot texture regions match native 2.4.3", "[item-textures][tbc]") {
    // Head, neck, shoulders, cloak, rings, trinkets, weapons, ranged, bags.
    for (uint8_t t : {0, 1, 2, 3, 11, 12, 13, 14, 15, 16, 17, 18, 21, 22, 23, 24, 25, 26, 28}) {
        INFO("invType " << int(t));
        CHECK(itemTextureRegionMask(t) == 0);
    }
    CHECK(paintedRegions(4) == std::vector<int>{ArmUpper, ArmLower, TorsoUpper, TorsoLower});
    CHECK(paintedRegions(5) == std::vector<int>{ArmUpper, ArmLower, TorsoUpper, TorsoLower,
                                                LegUpper, LegLower});
    CHECK(itemTextureRegionMask(20) == itemTextureRegionMask(5));
    CHECK(paintedRegions(6) == std::vector<int>{LegUpper});
    CHECK(paintedRegions(7) == std::vector<int>{LegUpper, LegLower});
    CHECK(paintedRegions(8) == std::vector<int>{LegLower, Foot});
    CHECK(paintedRegions(9) == std::vector<int>{ArmLower});
    CHECK(paintedRegions(10) == std::vector<int>{ArmLower, Hand});
    CHECK(paintedRegions(19) == std::vector<int>{TorsoUpper, TorsoLower});

    SECTION("out-of-range regions are never painted") {
        CHECK_FALSE(itemPaintsRegion(5, -1));
        CHECK_FALSE(itemPaintsRegion(5, 8));
    }
}

TEST_CASE("NPC equipment columns map to the slot's InventoryType", "[item-textures]") {
    CHECK(npcEquipSlotInventoryType(0) == 1);    // helm
    CHECK(npcEquipSlotInventoryType(1) == 3);    // shoulder
    CHECK(npcEquipSlotInventoryType(2) == 4);    // shirt
    CHECK(npcEquipSlotInventoryType(3) == 5);    // cuirass
    CHECK(npcEquipSlotInventoryType(4) == 6);    // belt
    CHECK(npcEquipSlotInventoryType(5) == 7);    // legs
    CHECK(npcEquipSlotInventoryType(6) == 8);    // boots
    CHECK(npcEquipSlotInventoryType(7) == 9);    // wrist
    CHECK(npcEquipSlotInventoryType(8) == 10);   // gloves
    CHECK(npcEquipSlotInventoryType(9) == 19);   // tabard
    CHECK(npcEquipSlotInventoryType(10) == 16);  // cape
    CHECK(npcEquipSlotInventoryType(11) == 0);
    CHECK(npcEquipSlotInventoryType(-1) == 0);
}

TEST_CASE("shipped TBC ItemDisplayInfo leftover mannequin columns are not painted",
          "[item-textures][tbc-assets]") {
    const std::filesystem::path idiPath(
        wowee::test::tbcAssetPath("dbfilesclient/itemdisplayinfo.dbc"));
    if (!std::filesystem::exists(idiPath)) {
        SKIP("Shipped TBC extracted assets not present at " + idiPath.string());
    }
    const auto bytes = readBinaryFile(idiPath);
    REQUIRE_FALSE(bytes.empty());
    wowee::pipeline::DBCFile idi;
    REQUIRE(idi.load(bytes));
    uint32_t fields[8];
    wowee::pipeline::getItemDisplayInfoTextureFields(idi, nullptr, fields);

    // Texture column names an item's display carries, and which of them a
    // wearer of that slot gets painted.
    const auto columns = [&](uint32_t displayId) {
        const int32_t rec = idi.findRecordById(displayId);
        REQUIRE(rec >= 0);
        std::vector<std::string> names(8);
        for (int r = 0; r < 8; ++r) names[r] = idi.getString(static_cast<uint32_t>(rec), fields[r]);
        return names;
    };
    const auto painted = [&](uint32_t displayId, uint8_t invType) {
        const auto names = columns(displayId);
        std::vector<int> out;
        for (int r = 0; r < 8; ++r) {
            if (!names[r].empty() && itemPaintsRegion(invType, r)) out.push_back(r);
        }
        return out;
    };

    SECTION("Cowl of Nature's Breath (28803) paints nothing on the body") {
        const auto names = columns(44896);
        CHECK(names[ArmUpper] == "Leather_B_01Black_Sleeve_AU");
        CHECK(names[ArmLower] == "Leather_B_01Black_Bracer_AL");
        CHECK(names[TorsoUpper] == "Leather_B_01Black_Chest_TU");
        CHECK(names[TorsoLower] == "Leather_B_01Black_Chest_TL");
        CHECK(painted(44896, 1).empty());
    }

    SECTION("Dreadnaught Gauntlets (22421) paint only forearm and hand") {
        CHECK(painted(35050, 10) == std::vector<int>{ArmLower, Hand});
    }
    SECTION("Dreadnaught Bracers (22423) paint only the forearm") {
        CHECK(painted(35044, 9) == std::vector<int>{ArmLower});
    }
    SECTION("Dreadnaught Waistguard (22422) paints only its belt band") {
        CHECK(columns(35058)[TorsoLower] == "Plate_A_01Black_Chest_TL");
        CHECK(painted(35058, 6) == std::vector<int>{LegUpper});
    }
    SECTION("Conqueror's Greaves (21333) paint only shin and foot") {
        CHECK(painted(33714, 8) == std::vector<int>{LegLower, Foot});
    }
    SECTION("Imperial Plate Leggings (12429) paint only the legs") {
        CHECK(painted(24506, 7) == std::vector<int>{LegUpper, LegLower});
    }
    SECTION("Primalstrike Vest (29525) keeps its shin, native draws it") {
        CHECK(painted(45057, 5) == std::vector<int>{ArmUpper, TorsoUpper, TorsoLower, LegLower});
    }
    SECTION("Ebon Netherscale Breastplate (29515) drops glove hand and boot foot") {
        CHECK(painted(43455, 5) == std::vector<int>{ArmUpper, TorsoUpper, TorsoLower});
    }
    SECTION("Robe of Undead Cleansing (23085) drops glove hand and boot foot") {
        CHECK(painted(35544, 20) == std::vector<int>{ArmUpper, ArmLower, TorsoUpper, TorsoLower,
                                                     LegUpper, LegLower});
    }
    SECTION("Martin Fury (2248) as a shirt drops its pants") {
        CHECK(painted(1184, 4) == std::vector<int>{ArmUpper, ArmLower, TorsoUpper, TorsoLower});
    }
    SECTION("Golden Mantle of the Dawn (19058) shoulders paint nothing") {
        CHECK(painted(31566, 3).empty());
    }
}
