// How many of an item the bags hold.
//
// Counted in five places with two different rules. The Lua bindings treated a
// slot holding an item with a stack count of zero as one item; the client's
// own counters added the zero. So FrameXML would say a reagent was in the bags
// and the crafting check, reading the other counter, would say it was not -
// "you cannot make this" with the reagents sitting in the bag.
//
// A stack count of zero on an occupied slot is what several of the item paths
// produce for something that does not stack, so this is not a hypothetical
// row. The rule the tests below pin is the one the slot itself states: a slot
// that is not empty holds at least one of what is in it.
#include "catch_amalgamated.hpp"

#include "game/inventory.hpp"
#include "game/inventory_slots.hpp"

using namespace wowee::game;

namespace {

ItemDef item(uint32_t id, uint32_t stack, uint32_t itemClass = 0, uint32_t subClass = 0) {
    ItemDef def;
    def.itemId = id;
    def.stackCount = stack;
    def.itemClass = itemClass;
    def.subClass = subClass;
    return def;
}

}  // namespace

TEST_CASE("an occupied slot holds at least one", "[inventory-count]") {
    // The rule the two conventions disagreed on.
    Inventory inv;
    inv.setBackpackSlot(0, item(4306, 0));
    CHECK(inv.countItem(4306) == 1);
}

TEST_CASE("stacks add up across the backpack", "[inventory-count]") {
    Inventory inv;
    inv.setBackpackSlot(0, item(4306, 12));
    inv.setBackpackSlot(1, item(4306, 8));
    inv.setBackpackSlot(2, item(2589, 20));
    CHECK(inv.countItem(4306) == 20);
    CHECK(inv.countItem(2589) == 20);
}

TEST_CASE("the equip bags count too", "[inventory-count]") {
    // A reagent in a bag is as usable as one in the backpack, and a counter
    // that stopped at the backpack would refuse a craft for no visible reason.
    Inventory inv;
    inv.setBagSize(0, 16);
    inv.setBackpackSlot(0, item(4306, 5));
    inv.setBagSlot(0, 3, item(4306, 7));
    CHECK(inv.countItem(4306) == 12);
}

TEST_CASE("an item nowhere in the bags is none of it", "[inventory-count]") {
    Inventory inv;
    inv.setBackpackSlot(0, item(4306, 5));
    CHECK(inv.countItem(2589) == 0);
    CHECK(inv.countItem(0) == 0);
}

TEST_CASE("empty slots hold nothing", "[inventory-count]") {
    // The guard that keeps an empty slot's leftover id from being counted.
    Inventory inv;
    CHECK(inv.countItem(4306) == 0);
    inv.setBackpackSlot(0, item(4306, 3));
    inv.clearBackpackSlot(0);
    CHECK(inv.countItem(4306) == 0);
}

TEST_CASE("zero-stack slots each count once", "[inventory-count]") {
    // Two non-stacking items of the same kind are two, not zero and not one.
    Inventory inv;
    inv.setBagSize(0, 16);
    inv.setBackpackSlot(0, item(7005, 0));
    inv.setBagSlot(0, 0, item(7005, 0));
    CHECK(inv.countItem(7005) == 2);
}

TEST_CASE("equipped normal and specialty bags report count 0", "[inventory-count]") {
    // Native TBC 2.4.3 GetInventoryItemCount("player", 20..23) returns 0 for
    // occupied containers (itemClass 1) so SetItemButtonCount does not draw "1"
    // on CharacterBag0Slot..CharacterBag3Slot (where button.isBag is set).
    Inventory inv;
    // Empty equipment and worn bag slots return 1 in native 2.4.3.
    CHECK(inv.inventorySlotItemCount(1) == 1);
    CHECK(inv.inventorySlotItemCount(20) == 1);
    CHECK(inv.inventorySlotItemCount(21) == 1);

    // Traveler's Backpack (class 1, subclass 0) in slot 20 (BAG1)
    inv.setEquipSlot(EquipSlot::BAG1, item(4500, 1, 1, 0));
    inv.setBagSize(0, 16);
    inv.setBagSlot(0, 0, item(2070, 5));
    CHECK(inv.inventorySlotItemCount(20) == 0);

    // Herb Pouch (class 1, subclass 2) in slot 21 (BAG2) with herbs inside
    inv.setEquipSlot(EquipSlot::BAG2, item(22250, 1, 1, 2));
    inv.setBagSize(1, 12);
    inv.setBagSlot(1, 0, item(2447, 5));
    CHECK(inv.inventorySlotItemCount(21) == 0);

    // Small Soul Pouch (class 1, subclass 1) in slot 22 (BAG3)
    inv.setEquipSlot(EquipSlot::BAG3, item(22243, 1, 1, 1));
    inv.setBagSize(2, 12);
    inv.setBagSlot(2, 0, item(6265, 1));
    CHECK(inv.inventorySlotItemCount(22) == 0);
}

TEST_CASE("equipped quiver counts held ammo", "[inventory-count]") {
    Inventory inv;
    inv.setEquipSlot(EquipSlot::BAG4, item(2101, 1, 11, 2));
    inv.setBagSize(3, 6);
    CHECK(inv.inventorySlotItemCount(23) == 0);

    inv.setBagSlot(3, 0, item(2512, 200));
    inv.setBagSlot(3, 1, item(2512, 50));
    CHECK(inv.inventorySlotItemCount(23) == 250);
}

TEST_CASE("bank bag slots and general bank slots follow native counts", "[inventory-count]") {
    slots::setBankLayout(slots::bankLayoutFor(false));
    Inventory inv;
    const int firstBankGeneral = slots::toInventorySlot(slots::bankGeneralWireSlot(0));
    const int firstBankBag = slots::firstBankBagInventorySlot();

    // Empty general bank slot -> 0; empty bank bag slot -> 1.
    CHECK(inv.inventorySlotItemCount(firstBankGeneral) == 0);
    CHECK(inv.inventorySlotItemCount(firstBankBag) == 1);

    // Unequipped bag sitting in a general bank slot is a regular stored item -> 1.
    inv.setBankSlot(0, item(4500, 1, 1, 0));
    CHECK(inv.inventorySlotItemCount(firstBankGeneral) == 1);

    // Equipped container in a bank bag slot -> 0 (prevents "1" on BankFrameBag1).
    inv.setBankBagItem(0, item(4500, 1, 1, 0));
    CHECK(inv.inventorySlotItemCount(firstBankBag) == 0);

    // Equipped quiver in a bank bag slot counts its ammo.
    const int secondBankBag = slots::toInventorySlot(slots::bankBagWireSlot(1));
    inv.setBankBagItem(1, item(2101, 1, 11, 2));
    inv.setBankBagSize(1, 6);
    inv.setBankBagSlot(1, 0, item(2512, 75));
    CHECK(inv.inventorySlotItemCount(secondBankBag) == 75);

    // Equipped thrown stack in ranged slot (18) returns its stack count.
    inv.setEquipSlot(EquipSlot::RANGED, item(25861, 140, 2, 16));
    CHECK(inv.inventorySlotItemCount(18) == 140);
}
