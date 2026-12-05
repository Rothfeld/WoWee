#include "core/agent_link.hpp"
#include "game/spell_handler.hpp"
#include "game/spell_chain_targets.hpp"
#include "game/cast_result_text.hpp"
#include "game/spell_prerequisites.hpp"
#include "game/shapeshift_auto_unshift.hpp"
#include "game/shapeshift_forms.hpp"
#include "addons/lua_api_registrations.hpp"
#include "game/protocol_constants.hpp"
#include "game/current_action.hpp"
#include "game/gather_spells.hpp"
#include "game/game_object_lock.hpp"
#include "game/spell_classification.hpp"
#include "game/pet_action.hpp"
#include "game/game_handler.hpp"
#include "game/combat_handler.hpp"
#include "game/game_utils.hpp"
#include "game/packet_parsers.hpp"
#include "game/entity.hpp"
#include "rendering/renderer.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/animation/spell_cast_anim_policy.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/spell_visual_kit_policy.hpp"
#include "rendering/spell_visual_system.hpp"
#include "game/world_packets.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/sound_entries.hpp"
#include "audio/spell_sound_manager.hpp"
#include "audio/combat_sound_manager.hpp"
#include "core/application.hpp"
#include "core/app_clock.hpp"
#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "network/world_socket.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "audio/ui_sound_manager.hpp"
#include "audio/player_voice_manager.hpp"
#include <algorithm>
#include <cctype>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <sstream>

namespace wowee {
namespace game {

// Merge incoming cooldown with local remaining time - keeps local timer when
// a stale/duplicate packet arrives after local countdown has progressed.
static float mergeCooldownSeconds(float current, float incoming) {
    constexpr float kEpsilon = 0.05f;
    if (incoming <= 0.0f) return 0.0f;
    if (current <= 0.0f) return incoming;
    if (incoming > current + kEpsilon) return current;
    return incoming;
}

namespace {
// Spell.dbc AttributesEx bit 28: the aura shows no buff icon (warrior
// stances, tracking). Native 2.4.3 never sends CMSG_CANCEL_AURA for one.
constexpr uint32_t kAttrExNoAuraIcon = 0x10000000u;
// Spell.dbc Attributes bit 15: only usable outdoors (mounts, Picnic).
constexpr uint32_t kAttrOnlyOutdoors = 0x00008000u;
// EffectApplyAuraName 78: SPELL_AURA_MOUNTED.
constexpr uint32_t kAuraMounted = 78;
constexpr uint8_t kSpellFailedNotReady = 67;
constexpr uint8_t kSpellFailedAlreadyOpen = 8;
constexpr uint8_t kSpellFailedChestInUse = 25;
constexpr uint8_t kSpellFailedTryAgain = 132;

// A string column of the DBC row whose id (column 0) is `id`; empty, with an
// error logged, when the file or the row is missing.
std::string dbcStringById(GameHandler& owner, const char* file, uint32_t id, uint32_t column) {
    auto* am = owner.services().assetManager;
    assert(am && am->isInitialized());
    auto dbc = am->loadDBC(file);
    if (!dbc || !dbc->isLoaded()) {
        LOG_ERROR("Cast failure text: ", file, " is not loaded");
        return {};
    }
    const int32_t row = dbc->findRecordById(id);
    if (row < 0) {
        LOG_ERROR("Cast failure text: ", file, " has no row ", id);
        return {};
    }
    return dbc->getString(static_cast<uint32_t>(row), column);
}

// The item's name from the item cache. An item the cache has not seen yet is
// requested; the failure in hand then has no name to show.
std::string castFailureItemName(GameHandler& owner, uint32_t itemId) {
    if (const auto* info = owner.getItemInfo(itemId); info && info->valid) return info->name;
    owner.ensureItemInfo(itemId);
    LOG_ERROR("Cast failure text: item ", itemId, " is not in the item cache yet");
    return {};
}

// Every item the player carries: equipped, backpack, bags and keyring - the
// places CMaNGOS Player::HasItemCount / HasItemTotemCategory search.
template <class Match>
bool carriesItem(const Inventory& inventory, Match&& match) {
    for (int slot = 0; slot < static_cast<int>(EquipSlot::NUM_SLOTS); ++slot) {
        const auto& s = inventory.getEquipSlot(static_cast<EquipSlot>(slot));
        if (!s.empty() && match(s.item.itemId)) return true;
    }
    for (int i = 0; i < inventory.getBackpackSize(); ++i) {
        const auto& s = inventory.getBackpackSlot(i);
        if (!s.empty() && match(s.item.itemId)) return true;
    }
    for (int bag = 0; bag < Inventory::NUM_BAG_SLOTS; ++bag) {
        for (int i = 0; i < inventory.getBagSize(bag); ++i) {
            const auto& s = inventory.getBagSlot(bag, i);
            if (!s.empty() && match(s.item.itemId)) return true;
        }
    }
    for (int i = 0; i < inventory.getKeyringSize(); ++i) {
        const auto& s = inventory.getKeyringSlot(i);
        if (!s.empty() && match(s.item.itemId)) return true;
    }
    return false;
}

// Whether a carried item serves as the tool category `required`: the same
// TotemCategory.dbc type and every bit of the required mask (CMaNGOS
// IsTotemCategoryCompatiableWith; runed rods of a higher grade serve lower).
// nullopt: no match among the items known, and a carried item whose query
// response has not arrived yet could still be one.
std::optional<bool> carriesTotemCategory(GameHandler& owner, uint32_t required) {
    auto* am = owner.services().assetManager;
    assert(am && am->isInitialized());
    auto dbc = am->loadDBC("TotemCategory.dbc");
    assert(dbc && dbc->isLoaded());
    // ID, name locstring (16 + flags), type at 18, mask at 19 (TBC and WotLK).
    assert(dbc->getFieldCount() == 20);
    const int32_t requiredRow = dbc->findRecordById(required);
    assert(requiredRow >= 0);
    const uint32_t type = dbc->getUInt32(static_cast<uint32_t>(requiredRow), 18);
    const uint32_t mask = dbc->getUInt32(static_cast<uint32_t>(requiredRow), 19);
    bool unknown = false;
    const bool found = carriesItem(owner.getInventory(), [&](uint32_t itemId) {
        const auto* info = owner.getItemInfo(itemId);
        if (!info || !info->valid) { unknown = true; return false; }
        if (info->totemCategory == 0) return false;
        const int32_t row = dbc->findRecordById(info->totemCategory);
        if (row < 0) return false;
        return dbc->getUInt32(static_cast<uint32_t>(row), 18) == type &&
               (dbc->getUInt32(static_cast<uint32_t>(row), 19) & mask) == mask;
    });
    if (found) return true;
    if (unknown) return std::nullopt;
    return false;
}

std::optional<bool> carriesTool(GameHandler& owner, uint8_t result, uint32_t id) {
    if (result == kCastResultTotems)
        return carriesItem(owner.getInventory(), [id](uint32_t itemId) { return itemId == id; });
    return carriesTotemCategory(owner, id);
}

// The %s of SPELL_FAILED_EQUIPPED_ITEM_CLASS*: ItemSubClassMask.dbc's name for
// exactly that class and mask ("Melee Weapon" for 0x2a5f3), else, for a single
// subclass, ItemSubClass.dbc's display name ("Dagger", "Thrown"). Original
// 2.4.3: Sinister Strike unarmed "Must have a Melee Weapon equipped in the main
// hand", Backstab "Must have a Dagger equipped in the main hand", Throw "Must
// have a Thrown equipped".
std::string equippedItemClassName(GameHandler& owner, uint32_t itemClass, uint32_t subClassMask) {
    auto* am = owner.services().assetManager;
    assert(am && am->isInitialized());
    const auto* maskLayout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemSubClassMask") : nullptr;
    assert(maskLayout && "dbc_layouts.json lacks ItemSubClassMask; deploy current expansion metadata");
    const uint32_t maskClassField = maskLayout->field("ClassID");
    const uint32_t maskField = maskLayout->field("Mask");
    const uint32_t maskNameField = maskLayout->field("Name");
    assert(maskClassField != 0xFFFFFFFF && maskField != 0xFFFFFFFF && maskNameField != 0xFFFFFFFF);
    auto masks = am->loadDBC("ItemSubClassMask.dbc");
    assert(masks && masks->isLoaded());
    for (uint32_t row = 0; row < masks->getRecordCount(); ++row) {
        if (masks->getUInt32(row, maskClassField) == itemClass && masks->getUInt32(row, maskField) == subClassMask)
            return masks->getString(row, maskNameField);
    }
    if (subClassMask == 0 || (subClassMask & (subClassMask - 1)) != 0) {
        LOG_ERROR("Cast failure text: no ItemSubClassMask name for class ", itemClass,
                  " mask 0x", std::hex, subClassMask, std::dec);
        return {};
    }
    uint32_t subClass = 0;
    while (!(subClassMask & (1u << subClass))) ++subClass;
    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemSubClass") : nullptr;
    assert(layout);
    const uint32_t classField = layout->field("ClassID");
    const uint32_t subClassField = layout->field("SubClassID");
    const uint32_t nameField = layout->field("DisplayName");
    assert(classField != 0xFFFFFFFF && subClassField != 0xFFFFFFFF && nameField != 0xFFFFFFFF);
    auto subClasses = am->loadDBC("ItemSubClass.dbc");
    assert(subClasses && subClasses->isLoaded());
    for (uint32_t row = 0; row < subClasses->getRecordCount(); ++row) {
        if (subClasses->getUInt32(row, classField) == itemClass &&
            subClasses->getUInt32(row, subClassField) == subClass)
            return subClasses->getString(row, nameField);
    }
    LOG_ERROR("Cast failure text: ItemSubClass.dbc has no class ", itemClass, " subclass ", subClass);
    return {};
}

// The %s of SPELL_FAILED_ONLY_SHAPESHIFT: the one form of the spell's Spell.dbc
// Stances mask (bit n-1 for form n), named by SpellShapeshiftForm.dbc. Original
// 2.4.3, Cheap Shot out of stealth: "Must be in Stealth".
std::string requiredFormName(GameHandler& owner, uint32_t spellId) {
    auto* am = owner.services().assetManager;
    assert(am && am->isInitialized());
    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;
    assert(layout);
    const uint32_t stancesField = layout->field("Stances");
    if (stancesField == 0xFFFFFFFF) {
        LOG_ERROR("Cast failure text: the installed Spell layout has no Stances field");
        return {};
    }
    auto spells = am->loadDBC("Spell.dbc");
    assert(spells && spells->isLoaded());
    const int32_t row = spells->findRecordById(spellId);
    if (row < 0) {
        LOG_ERROR("Cast failure text: Spell.dbc has no spell ", spellId);
        return {};
    }
    const uint32_t stances = spells->getUInt32(static_cast<uint32_t>(row), stancesField);
    if (stances == 0 || (stances & (stances - 1)) != 0) {
        LOG_ERROR("Cast failure text: spell ", spellId, " stance mask 0x", std::hex, stances, std::dec,
                  " does not name one form; how the original lists several is not established");
        return {};
    }
    uint32_t form = 1;
    while (!(stances & (1u << (form - 1)))) ++form;
    const auto* formLayout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellShapeshiftForm") : nullptr;
    assert(formLayout && "dbc_layouts.json lacks SpellShapeshiftForm; deploy current expansion metadata");
    const uint32_t formNameField = formLayout->field("Name");
    assert(formNameField != 0xFFFFFFFF);
    return dbcStringById(owner, "SpellShapeshiftForm.dbc", form, formNameField);
}

} // namespace

std::optional<bool> GameHandler::carriesSpellTool(bool category, uint32_t id) {
    return carriesTool(*this, category ? kCastResultTotemCategory : kCastResultTotems, id);
}

std::optional<uint8_t> missingEquipment(GameHandler& owner, uint32_t spellId) {
    auto* am = owner.services().assetManager;
    // No game data loaded (packet replay tests): nothing to check against.
    if (!am || !am->isInitialized()) return std::nullopt;
    owner.loadSpellNameCache();
    const auto found = owner.spellNameCacheRef().find(spellId);
    if (found == owner.spellNameCacheRef().end()) return std::nullopt;
    const int32_t itemClass = found->second.equippedItemClass;
    const uint32_t subClassMask = found->second.equippedItemSubClassMask;
    if (itemClass < 0) return std::nullopt;
    // From the cache: IsUsableAction asks this for every bar slot every frame.
    const uint32_t attrEx3 = found->second.attrEx3;

    const auto& inventory = owner.getInventory();
    bool unknown = false;
    // The item in a slot, if its query response is in; marks unknown otherwise.
    const auto equipped = [&](EquipSlot slot) -> const ItemQueryResponseData* {
        const auto& s = inventory.getEquipSlot(slot);
        if (s.empty()) return nullptr;
        // Broken equipment (durability 0 of a nonzero maximum) does not satisfy
        // weapon/armor spell requirements (CMaNGOS GetWeaponForAttack nonbroken=true).
        if (s.item.maxDurability > 0 && s.item.curDurability == 0) return nullptr;
        const auto* info = owner.getItemInfo(s.item.itemId);
        if (!info || !info->valid) { unknown = true; return nullptr; }
        return info;
    };
    constexpr uint32_t kItemClassWeapon = 2;
    constexpr uint32_t kItemClassArmor = 4;
    // CMaNGOS Player::HasItemFitToSpellReqirements, in its order.
    constexpr uint32_t kAttrEx3RequiresMainHand = 0x00000400;
    constexpr uint32_t kAttrEx3RequiresOffHand = 0x01000000;
    const auto weaponIn = [&](EquipSlot slot) {
        const auto* info = equipped(slot);
        return info && info->itemClass == kItemClassWeapon;
    };
    if ((attrEx3 & kAttrEx3RequiresMainHand) && !weaponIn(EquipSlot::MAIN_HAND))
        return unknown ? std::nullopt : std::optional<uint8_t>(kCastResultEquippedItemClassMainhand);
    if ((attrEx3 & kAttrEx3RequiresOffHand) && !weaponIn(EquipSlot::OFF_HAND))
        return unknown ? std::nullopt : std::optional<uint8_t>(kCastResultEquippedItemClassOffhand);
    const auto fits = [&](EquipSlot slot) {
        const auto* info = equipped(slot);
        return info && static_cast<int32_t>(info->itemClass) == itemClass &&
               (subClassMask == 0 || (subClassMask & (1u << info->subClass)) != 0);
    };
    if (static_cast<uint32_t>(itemClass) == kItemClassWeapon) {
        for (EquipSlot slot : {EquipSlot::MAIN_HAND, EquipSlot::OFF_HAND, EquipSlot::RANGED})
            if (fits(slot)) return std::nullopt;
    } else if (static_cast<uint32_t>(itemClass) == kItemClassArmor) {
        for (int slot = 0; slot <= static_cast<int>(EquipSlot::RANGED); ++slot)
            if (fits(static_cast<EquipSlot>(slot))) return std::nullopt;
    } else {
        return std::nullopt;  // the server logs these as unhandled, and so not here
    }
    if (unknown) return std::nullopt;
    return kCastResultEquippedItemClass;
}

std::optional<std::pair<uint8_t, uint32_t>> firstMissingTool(GameHandler& owner, uint32_t spellId) {
    auto* am = owner.services().assetManager;
    // No game data loaded (packet replay tests): nothing to check against.
    if (!am || !am->isInitialized()) return std::nullopt;
    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;
    assert(layout);
    auto spells = am->loadDBC("Spell.dbc");
    assert(spells && spells->isLoaded());
    const int32_t row = spells->findRecordById(spellId);
    if (row < 0) return std::nullopt;
    // Items first, then categories, two of each; classic has no categories.
    for (const auto& [result, prefix] : {std::pair<uint8_t, const char*>{kCastResultTotems, "Totem"},
                                         std::pair<uint8_t, const char*>{kCastResultTotemCategory, "TotemCategory"}}) {
        for (int i = 0; i < 2; ++i) {
            const uint32_t field = layout->field(std::string(prefix) + std::to_string(i));
            if (field == 0xFFFFFFFF) {
                if (result == kCastResultTotems)
                    LOG_ERROR("Tool check: dbc_layouts.json lacks Spell.", prefix, i,
                              "; deploy current expansion metadata");
                continue;
            }
            const uint32_t id = spells->getUInt32(static_cast<uint32_t>(row), field);
            if (id == 0) continue;
            const auto carried = carriesTool(owner, result, id);
            if (!carried) {
                LOG_WARNING("Tool check: spell ", spellId, " tool ", id,
                            " undecided while carried items are still being queried; the server decides");
                return std::nullopt;
            }
            if (!*carried) return std::pair<uint8_t, uint32_t>{result, id};
        }
    }
    return std::nullopt;
}

std::optional<uint32_t> firstMissingReagent(GameHandler& owner, uint32_t spellId) {
    auto* am = owner.services().assetManager;
    if (!am || !am->isInitialized()) return std::nullopt;
    const auto* entry = owner.getSpellNameEntry(spellId);
    if (!entry) return std::nullopt;
    for (const auto& reagent : entry->reagents) {
        if (reagent.itemId == 0 || reagent.count == 0) continue;
        if (owner.getInventory().countItem(reagent.itemId) >= reagent.count) continue;
        const auto* info = owner.getItemInfo(reagent.itemId);
        if (!info || !info->valid) {
            owner.ensureItemInfo(reagent.itemId);
            return std::nullopt;
        }
        return reagent.itemId;
    }
    return std::nullopt;
}

std::string castFailureText(GameHandler& owner, uint32_t spellId, uint8_t result,
                            uint32_t arg1, uint32_t arg2) {
    const bool tbc = isPreWotlk() && !isClassicLikeExpansion();
    const char* name = result == kCastResultNoPower
        ? noPowerGlobalName(owner.getSpellData(spellId).powerType)
        : castResultGlobalName(result, tbc);
    if (!name) {
        if (!isSilentCastResult(result, tbc))
            LOG_ERROR("Cast failure text: no GlobalStrings name for result ", static_cast<int>(result),
                      " of spell ", spellId);
        return {};
    }
    if (!owner.hasGlobalStrings()) {
        LOG_DEBUG("Cast failure text: skipping ", name, " (spell ", spellId, ") before GlobalStrings loaded");
        return {};
    }
    const std::string pattern = owner.globalString(name);
    if (pattern.empty()) {
        LOG_ERROR("Cast failure text: GlobalStrings has no ", name, " (spell ", spellId, ")");
        return {};
    }
    if (!globalStringHasConversions(pattern)) return pattern;

    std::vector<std::string> args;
    switch (result) {
        case 4: { // SPELL_FAILED_ALREADY_AT_FULL_POWER (TBC: ERR_SPELL_FAILED_ALREADY_AT_FULL_POWER_S)
            if (const char* powerKey = powerTypeGlobalName(owner.getSpellData(spellId).powerType)) {
                const std::string powerLabel = owner.globalString(powerKey);
                if (!powerLabel.empty()) args = {powerLabel};
            }
            break;
        }
        case kCastResultRequiresSpellFocus:
            // SpellFocusObject.dbc: ID, Name locstring. "Requires Forge".
            args = {dbcStringById(owner, "SpellFocusObject.dbc", arg1, 1)};
            break;
        case kCastResultRequiresArea:
            args = {owner.getAreaName(arg1)};
            break;
        case kCastResultReagents:
            // "Missing reagent: Copper Ore" - the server names the first missing one.
            args = {castFailureItemName(owner, arg1)};
            break;
        case kCastResultTotems:
        case kCastResultTotemCategory: {
            // The server lists every tool the spell takes; the original names the
            // first the player does not carry. Copper Modulator (Blacksmith
            // Hammer, Arclight Spanner) with neither: "Requires Blacksmith
            // Hammer"; with the hammer: "Requires Arclight Spanner".
            uint32_t missing = 0;
            for (uint32_t id : {arg1, arg2}) {
                if (id == 0) continue;
                if (carriesTool(owner, result, id) != true) { missing = id; break; }
            }
            if (missing == 0) {
                LOG_ERROR("Cast failure text: ", name, " for spell ", spellId, " but tools ", arg1, ", ", arg2,
                          " are all carried");
                return {};
            }
            args = {result == kCastResultTotems ? castFailureItemName(owner, missing)
                                                : owner.getTotemCategoryName(missing)};
            break;
        }
        case kCastResultEquippedItemClass:
        case kCastResultEquippedItemClassMainhand:
        case kCastResultEquippedItemClassOffhand:
            args = {equippedItemClassName(owner, arg1, arg2)};
            break;
        case kCastResultOnlyShapeshift:
            args = {requiredFormName(owner, spellId)};
            break;
        case kCastResultPreventedByMechanic:
            // SpellMechanic.dbc: ID, state name locstring ("stunned", "frozen").
            args = {dbcStringById(owner, "SpellMechanic.dbc", arg1, 1)};
            break;
        case kCastResultNeedMoreItems:
            // "Requires %d %s.": the shortfall, then the item.
            args = {std::to_string(arg2), castFailureItemName(owner, arg1)};
            break;
        default:
            break;
    }
    // A half-filled pattern is not what the original shows either.
    const bool resolved = !args.empty() &&
        std::none_of(args.begin(), args.end(), [](const std::string& a) { return a.empty(); });
    const std::string text = resolved ? formatGlobalString(pattern, args) : std::string{};
    if (text.empty()) {
        LOG_ERROR("Cast failure text: could not fill ", name, " \"", pattern, "\" for spell ", spellId,
                  " (args ", arg1, ", ", arg2, ")");
        return {};
    }
    return text;
}

namespace {

// "Sinister Strike (Rank 9)", or "Pick Lock" for a spell without a rank: how
// 2.4.3 names a spell in its learned and unlearned lines.
std::string spellNameWithRank(GameHandler& owner, uint32_t spellId) {
    const std::string& name = owner.getSpellName(spellId);
    const std::string& rank = owner.getSpellRank(spellId);
    return rank.empty() ? name : name + " (" + rank + ")";
}

// Fills a one-%s GlobalStrings line with the spell's name; empty and logged
// when the line or the name is missing.
std::string spellGlobalStringLine(GameHandler& owner, const char* global, uint32_t spellId) {
    const std::string pattern = owner.globalString(global);
    const std::string name = spellNameWithRank(owner, spellId);
    if (pattern.empty() || owner.getSpellName(spellId).empty()) {
        LOG_ERROR("No ", global, " line for spell ", spellId, ": pattern \"", pattern, "\", name \"", name, "\"");
        return {};
    }
    return formatGlobalString(pattern, {name});
}

} // namespace

// ERR_LEARN_ABILITY_S for a spell with attribute 0x10, ERR_LEARN_SPELL_S
// otherwise, as 2.4.3 chose for Sinister Strike, Counterattack, Pick Lock
// (ability) and Fireball, Raptor Strike, Life Tap (spell): neither the school
// nor the power type decides it.
//
// A tradeskill recipe (attribute 0x20, also with 0x10) is ERR_LEARN_RECIPE_S
// with the bare name: "You have learned how to create a new item: Crippling
// Poison." for Crippling Poison (Rank 1), Charred Wolf Meat, Smelt Silver
// (_experiments/20261117T203052Z.trainer_skill_headers).
std::string learnedSpellText(GameHandler& owner, uint32_t spellId) {
    const auto& cache = owner.spellNameCacheRef();
    const auto it = cache.find(spellId);
    if (it != cache.end() && (it->second.attr & 0x20u)) {
        const std::string pattern = owner.globalString("ERR_LEARN_RECIPE_S");
        const std::string& name = it->second.name;
        if (pattern.empty() || name.empty()) {
            LOG_ERROR("No ERR_LEARN_RECIPE_S line for spell ", spellId, ": pattern \"", pattern, "\", name \"", name, "\"");
            return {};
        }
        return formatGlobalString(pattern, {name});
    }
    const bool ability = it != cache.end() && (it->second.attr & 0x10u);
    return spellGlobalStringLine(owner, ability ? "ERR_LEARN_ABILITY_S" : "ERR_LEARN_SPELL_S", spellId);
}

namespace {

// A refusal the client decides itself, in the interface's GlobalStrings words.
void raiseGlobalStringError(GameHandler& owner, const char* name) {
    const std::string text = owner.globalString(name);
    if (text.empty()) {
        LOG_ERROR("GlobalStrings has no ", name);
    } else {
        owner.addUIError(text, /*playUiErrorSound=*/false);
    }
    owner.playGameErrorSpeech(name);
}

bool isGatherSpellId(uint32_t spellId) {
    return isGatherRank(spellId);
}

bool shouldDespawnGatherTarget(uint8_t result) {
    return result == kSpellFailedAlreadyOpen || result == kSpellFailedChestInUse;
}

// The game object text an OPEN_LOCK cast at an object carries to the cast
// bar (game/cast_bar_text.hpp decides whether it is shown). The server sends
// it in the object's query response; CMaNGOS TBC documents the opening text as
// used "when lock specifies action 0 or 1" and the closing text "when lock
// specifies action 2" (QueryHandler.cpp). The lock case is the one the spell
// opens: LOCK_KEY_SKILL whose index is the spell's OPEN_LOCK misc value, else
// the key-item case.
//
// Original 2.4.3, Opening (6477) at three objects with the same lock 93:
// Scarlet Monastery Torch (97701) and Rizzle's Unguarded Plans (20805), both
// with empty opening text, show an empty bar; Rizzle's Guarded Plans (179888)
// show "Examining". UnitCastingInfo returned name "Opening", text "" and
// "Examining" (_experiments/20261117T171500Z.pair0_go_ghost_pet/).
//
// Only a spell hidden from the interface (Attributes 0x80, DO_NOT_DISPLAY:
// the Opening and Closing spells) gives the bar over to the object; one the
// player casts by name keeps it. Original 2.4.3 (pair 22): Pick Lock at a
// Practice Lockbox (empty opening text) shows "Pick Lock"; Herb Gathering at
// Peacebloom (pair 0) "Herb Gathering".
//
// nullopt: not an OPEN_LOCK cast at a locked object, a spell that names
// itself, or vanilla, whose query response carries no such text. An empty
// caption or nullopt leaves the bar to castBarText (game/cast_bar_text.hpp):
// the spell name unless NO_CASTING_BAR_TEXT.
std::optional<std::string> openLockCastBarCaption(pipeline::AssetManager* assets,
                                                  const GameObjectQueryResponseData& info,
                                                  uint32_t spellId) {
    const uint32_t lockId = gameObjectLockId(&info);
    if (lockId == 0 || info.extraStrings.empty()) return std::nullopt;
    assert(info.extraStrings.size() == 3 && "TBC and WotLK send three strings before data[]");
    assert(assets);
    const auto* spellL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;
    assert(spellL);
    const uint32_t effect0Field = spellL->field("Effect0");
    const uint32_t misc0Field = spellL->field("EffectMiscValue0");
    assert(effect0Field != 0xFFFFFFFF && misc0Field != 0xFFFFFFFF);
    auto spellDbc = assets->loadDBC("Spell.dbc");
    auto lockDbc = assets->loadDBC("Lock.dbc");
    assert(spellDbc && spellDbc->isLoaded() && lockDbc && lockDbc->isLoaded());
    assert(lockDbc->getFieldCount() >= 33);

    const int32_t spellRow = spellDbc->findRecordById(spellId);
    if (spellRow < 0) return std::nullopt;
    const uint32_t attributesField = spellL->field("Attributes");
    assert(attributesField != 0xFFFFFFFF);
    constexpr uint32_t kAttrDoNotDisplay = 0x80;
    if ((spellDbc->getUInt32(spellRow, attributesField) & kAttrDoNotDisplay) == 0) return std::nullopt;
    constexpr uint32_t kSpellEffectOpenLock = 33;
    std::optional<uint32_t> lockType;
    for (uint32_t effect = 0; effect < 3 && !lockType; ++effect) {
        if (spellDbc->getUInt32(spellRow, effect0Field + effect) == kSpellEffectOpenLock)
            lockType = spellDbc->getUInt32(spellRow, misc0Field + effect);
    }
    if (!lockType) return std::nullopt;

    const int32_t lockRow = lockDbc->findRecordById(lockId);
    if (lockRow < 0) {
        LOG_WARNING("Cast bar caption: lock ", lockId, " of object ", info.entry,
                    " is not in Lock.dbc; showing the spell name");
        return std::nullopt;
    }
    // Lock.dbc: Type[8] at 1, Index[8] at 9, Skill[8] at 17, Action[8] at 25.
    constexpr uint32_t kLockKeyItem = 1;
    constexpr uint32_t kLockKeySkill = 2;
    std::optional<uint32_t> action;
    for (uint32_t slot = 0; slot < 8 && !action; ++slot) {
        if (lockDbc->getUInt32(lockRow, 1 + slot) == kLockKeySkill &&
            lockDbc->getUInt32(lockRow, 9 + slot) == *lockType)
            action = lockDbc->getUInt32(lockRow, 25 + slot);
    }
    for (uint32_t slot = 0; slot < 8 && !action; ++slot) {
        if (lockDbc->getUInt32(lockRow, 1 + slot) == kLockKeyItem)
            action = lockDbc->getUInt32(lockRow, 25 + slot);
    }
    if (!action) return std::nullopt;
    // WotLK sends a single castBarCaption, then an unknown string.
    if (!isPreWotlk()) return info.extraStrings[1];
    if (*action == 0 || *action == 1) return info.extraStrings[1];
    if (*action == 2) return info.extraStrings[2];
    LOG_WARNING("Cast bar caption: lock ", lockId, " action ", *action,
                " has no documented text; showing the spell name");
    return std::nullopt;
}

// Map a (WotLK-normalized) SpellCastResult to a character speech response.
// Matches TBC 2.4.3 Wow.exe (build 8606) SMSG_CAST_FAILED (0x6f6d70, switch
// 0x6f6dff..0x6f7218): only SPELL_FAILED_NOT_READY (67) and SPELL_FAILED_NO_POWER
// (85) dispatch to DisplayError entries with a VocalUISounds.dbc enum. All other
// server SMSG_CAST_FAILED results (including SPELL_FAILED_BAD_TARGETS) route to
// ERR_SPELL_FAILED_S (vocal=0x44 = none) and play only school SpellFizzle*.
std::optional<audio::PlayerErrorSpeech> errorSpeechForCastResult(
        uint32_t spellId, uint8_t result, int powerType, bool isAbility = false) {
    using audio::PlayerErrorSpeech;
    switch (result) {
        case 67:  // Not ready (TBC 0x3F -> ERR_ABILITY_COOLDOWN vs ERR_SPELL_COOLDOWN)
            // Abilities (Spell.dbc Attributes & 0x10: Stealth, Sprint, Feign Death, Auto Shot)
            // and Rage/Energy spells use ABILITY_COOLDOWN (VocalUIEnum 50); mana spells
            // without SPELL_ATTR_ABILITY use SPELL_COOLDOWN (VocalUIEnum 12).
            return (isAbility || spellclass::isRangedWeaponAutoAttack(spellId) ||
                    powerType == 1 || powerType == 3)
                ? PlayerErrorSpeech::ABILITY_COOLDOWN
                : PlayerErrorSpeech::SPELL_COOLDOWN;
        case 85:  // Not enough power (TBC 0x50 -> DisplayError 0x8d3e5c[power])
            switch (powerType) {
                case 1:  return PlayerErrorSpeech::NO_RAGE;
                case 3:  return PlayerErrorSpeech::NO_ENERGY;
                case 2: case 6: return std::nullopt; // no focus/runic power voice lines
                default: return PlayerErrorSpeech::NO_MANA;
            }
        default:
            return std::nullopt;
    }
}
} // namespace

static CombatTextEntry::Type combatTextTypeFromSpellMissInfo(uint8_t missInfo) {
    switch (missInfo) {
        case SpellMissInfo::MISS:    return CombatTextEntry::MISS;
        case SpellMissInfo::DODGE:   return CombatTextEntry::DODGE;
        case SpellMissInfo::PARRY:   return CombatTextEntry::PARRY;
        case SpellMissInfo::BLOCK:   return CombatTextEntry::BLOCK;
        case SpellMissInfo::EVADE:   return CombatTextEntry::EVADE;
        case SpellMissInfo::IMMUNE:  return CombatTextEntry::IMMUNE;
        case SpellMissInfo::DEFLECT: return CombatTextEntry::DEFLECT;
        case SpellMissInfo::ABSORB:  return CombatTextEntry::ABSORB;
        case SpellMissInfo::RESIST:  return CombatTextEntry::RESIST;
        case SpellMissInfo::IMMUNE2: return CombatTextEntry::IMMUNE;
        case SpellMissInfo::REFLECT: return CombatTextEntry::REFLECT;
        default: return CombatTextEntry::MISS;
    }
}

// ---- Spell visual effect helpers ----

uint32_t SpellHandler::resolveSpellVisualId(uint32_t spellId) {
    owner_.loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.spellVisualId : 0;
}

float SpellHandler::resolveSpellMissileSpeed(uint32_t spellId) {
    owner_.loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.missileSpeed : 0.0f;
}

bool SpellHandler::spellMissShowsResistEffect(uint8_t missType) {
    switch (missType) {
        case SpellMissInfo::MISS:
        case SpellMissInfo::RESIST:
        case SpellMissInfo::EVADE:
        case SpellMissInfo::IMMUNE:
        case SpellMissInfo::IMMUNE2:
        case SpellMissInfo::DEFLECT:
            return true;
        default:
            return false;
    }
}

std::optional<GameHandler::HitReaction> GameHandler::spellMissHitReaction(
    uint8_t missType, bool hasMissile) {
    switch (missType) {
        case SpellMissInfo::DODGE:
            return GameHandler::HitReaction::DODGE;
        case SpellMissInfo::PARRY:
            return GameHandler::HitReaction::PARRY;
        case SpellMissInfo::BLOCK:
            return GameHandler::HitReaction::SHIELD_BLOCK;
        case SpellMissInfo::MISS:
        case SpellMissInfo::RESIST:
        case SpellMissInfo::EVADE:
        case SpellMissInfo::IMMUNE:
        case SpellMissInfo::IMMUNE2:
        case SpellMissInfo::DEFLECT:
        case SpellMissInfo::REFLECT:
            return hasMissile ? std::optional{GameHandler::HitReaction::DODGE} : std::nullopt;
        default:
            return std::nullopt;
    }
}

bool SpellHandler::launchSpellMissile(uint32_t spellId, uint32_t visualId, uint64_t casterGuid,
                                      uint64_t targetGuid, bool impactAtEnd,
                                      bool resistEffectAtEnd,
                                      std::function<void()> onArrive,
                                      bool skipReleaseDelay) {
    if (targetGuid == 0 || targetGuid == casterGuid) return false;
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!svs || !svs->hasSpellMissile(visualId)) return false;
    const float speed = resolveSpellMissileSpeed(spellId);
    if (!rendering::isValidSpellMissileSpeed(speed)) return false;

    glm::vec3 start, end;
    if (!resolveUnitPosition(casterGuid, start) || !resolveUnitPosition(targetGuid, end))
        return false;
    const auto attachments = svs->missileAttachments(visualId);
    const int32_t missileAttachment = attachments ? attachments->launch : -1;
    const uint32_t destAttach = attachments
        ? rendering::missileDestinationAttachmentToM2Id(attachments->destination)
        : rendering::kAttachChestBloodFrontId;
    if (attachments && (attachments->launch < -1 || attachments->launch > 8 || attachments->destination > 8)) {
        LOG_WARNING("SpellVisual: missile visual ", visualId, " launch attachment ", attachments->launch,
                    " destination ", attachments->destination,
                    " out of range; using fallback m2 attachment ", destAttach);
    }
    const uint32_t casterInstance = owner_.resolveUnitRenderInstance(casterGuid);
    const uint32_t targetInstance = owner_.resolveUnitRenderInstance(targetGuid);
    auto* characters = renderer->getCharacterRenderer();
    const auto* casterModel = (characters && casterInstance) ? characters->getInstanceModelData(casterInstance) : nullptr;
    const uint32_t castAnim = svs->castAnimation(visualId);
    rendering::SpellLaunchOrigin launchOrigin =
        rendering::resolveSpellLaunchOrigin(casterModel, castAnim, missileAttachment, skipReleaseDelay);
    if (!skipReleaseDelay &&
        launchOrigin.source == rendering::SpellLaunchOrigin::Source::Attachment &&
        missileAttachment == -1) {
        owner_.loadSpellNameCache();
        if (const auto spIt = owner_.spellNameCacheRef().find(spellId);
            spIt != owner_.spellNameCacheRef().end() &&
            rendering::isCreatureRangedWeaponSpell(
                spIt->second.attr,
                spIt->second.equippedItemClass,
                spIt->second.equippedItemSubClassMask,
                svs->precastAnimation(visualId),
                castAnim,
                rendering::SpellVisualSystem::kNoAnimation)) {
            uint32_t shootAnim = rendering::anim::ATTACK_BOW;
            if (casterGuid == owner_.getPlayerGuid()) {
                const auto& rng = owner_.getInventory().getEquipSlot(EquipSlot::RANGED);
                if (!rng.empty() &&
                    isWeaponSubclass(rng.item.itemClass, rng.item.subClass, WEAPON_SUBCLASS_GUN)) {
                    shootAnim = rendering::anim::ATTACK_RIFLE;
                }
            }
            launchOrigin.source = rendering::SpellLaunchOrigin::Source::RangedWeaponShot;
            launchOrigin.shootAnimationId = shootAnim;
            launchOrigin.attachmentId = rendering::kAttachLaunchHandFallback;
            launchOrigin.preferWeaponMuzzle = true;
            launchOrigin.launchDelaySeconds = 0.0f;
        }
    }
    const float launchDelay = launchOrigin.launchDelaySeconds;

    if (!skipReleaseDelay &&
        missileAttachment == -1 &&
        launchOrigin.source != rendering::SpellLaunchOrigin::Source::EventBone &&
        launchOrigin.source != rendering::SpellLaunchOrigin::Source::RangedWeaponShot) {
        static std::unordered_set<uint64_t> said;
        const uint64_t key = (static_cast<uint64_t>(visualId) << 32) | (casterModel ? casterModel->sequences.size() : 0u);
        if (said.size() < 128 && said.insert(key).second)
            LOG_WARNING("SpellVisual: no spell release event for missile visual ", visualId, " cast animation ",
                        castAnim, " on caster 0x", std::hex, casterGuid, std::dec,
                        casterModel ? "" : " (no caster model)", "; missile leaves at SPELL_GO");
    }

    auto resolveAttachmentWithFallback = [](rendering::CharacterRenderer* chars, uint32_t inst,
                                            uint32_t primaryAtt, glm::mat4& outTransform) -> bool {
        const auto candidates = rendering::beamAttachmentFallbacks(primaryAtt);
        for (size_t i = 0; i < candidates.count; ++i) {
            if (chars->getAttachmentTransform(inst, candidates.ids[i], outTransform)) {
                return true;
            }
        }
        return false;
    };

    if (characters) {
        glm::mat4 transform(1.0f);
        if (casterInstance != 0) {
            bool placed = false;
            if (launchOrigin.source == rendering::SpellLaunchOrigin::Source::EventBone) {
                placed = characters->getBonePointTransform(casterInstance, launchOrigin.bone,
                                                           launchOrigin.localOffset, transform);
            } else if (launchOrigin.source == rendering::SpellLaunchOrigin::Source::RangedWeaponShot) {
                placed = characters->getRangedShotLaunchTransform(
                    casterInstance, launchOrigin.shootAnimationId,
                    launchOrigin.attachmentId, launchOrigin.preferWeaponMuzzle, transform);
            } else if (launchOrigin.source == rendering::SpellLaunchOrigin::Source::Attachment) {
                placed = resolveAttachmentWithFallback(characters, casterInstance, launchOrigin.attachmentId, transform);
            }
            if (placed) {
                start = glm::vec3(transform[3]);
            } else {
                LOG_WARNING("SpellVisual: missile launch origin missing on 0x", std::hex, casterGuid,
                            std::dec, "; using the unit position");
            }
        }
        if (targetInstance != 0 && resolveAttachmentWithFallback(characters, targetInstance, destAttach, transform)) {
            end = glm::vec3(transform[3]);
        } else if (destAttach != rendering::kAttachBaseId) {
            LOG_WARNING("SpellVisual: missile attachment ", destAttach, " missing on 0x", std::hex, targetGuid,
                        std::dec, "; using the unit position");
        }
    }
    auto makeTargetResolver = [this, resolveAttachmentWithFallback](uint64_t guid, uint32_t attachment)
        -> rendering::SpellVisualSystem::MissileTargetResolver {
        return [this, guid, attachment, resolveAttachmentWithFallback]() -> std::optional<rendering::MissileTargetSample> {
            glm::vec3 pos;
            if (!resolveUnitPosition(guid, pos)) return std::nullopt;
            uint32_t instance = 0;
            if (auto* r = owner_.services().renderer) {
                if (auto* chars = r->getCharacterRenderer()) {
                    instance = owner_.resolveUnitRenderInstance(guid);
                    glm::mat4 transform(1.0f);
                    if (instance != 0 && resolveAttachmentWithFallback(chars, instance, attachment, transform))
                        pos = glm::vec3(transform[3]);
                }
            }
            return rendering::MissileTargetSample{pos, instance};
        };
    };
    return svs->playSpellMissile(visualId, start, end, speed, launchDelay, impactAtEnd,
                                 /*areaImpactAtEnd=*/false, resistEffectAtEnd, std::move(onArrive),
                                 casterInstance, launchOrigin, targetInstance, destAttach,
                                 makeTargetResolver(targetGuid, destAttach));
}

void SpellHandler::launchAmmoProjectile(const SpellGoData& data) {
    auto* renderer = owner_.services().renderer;
    auto* assets = owner_.services().assetManager;
    auto* visuals = renderer ? renderer->getSpellVisualSystem() : nullptr;
    auto* characters = renderer ? renderer->getCharacterRenderer() : nullptr;
    if (!visuals || !characters || !assets) return;
    const float speed = resolveSpellMissileSpeed(data.spellId);
    if (!std::isfinite(speed) || speed < 1.0f) {
        LOG_WARNING("Ammo projectile: spell ", data.spellId, " has no Speed; not drawn");
        return;
    }
    auto displays = assets->loadDBC("ItemDisplayInfo.dbc");
    const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
    assert(displays && displays->isLoaded() && layout);
    const int32_t row = displays->findRecordById(data.ammoDisplayId);
    if (row < 0) {
        LOG_WARNING("Ammo projectile: display ", data.ammoDisplayId, " missing from ItemDisplayInfo");
        return;
    }
    // CMaNGOS Spell::WriteAmmoToPacket: arrows 5996 / bullets 5998 for a
    // creature's bow/crossbow/gun (ammo, inventory type 24) - their flight
    // model (ArrowFlight_01, BulletFlight_01) is the right model under Ammo;
    // a thrown weapon (25) flies as its own weapon model, spinning.
    constexpr uint32_t kInvTypeThrown = 25;
    const bool thrown = data.ammoInventoryType == kInvTypeThrown;
    const std::string directory = thrown ? "Item\\ObjectComponents\\Weapon\\" : "Item\\ObjectComponents\\Ammo\\";
    std::string model = displays->getString(static_cast<uint32_t>(row), (*layout)[thrown ? "LeftModel" : "RightModel"]);
    const std::string texture = displays->getString(static_cast<uint32_t>(row),
                                                    (*layout)[thrown ? "LeftModelTexture" : "RightModelTexture"]);
    if (model.empty()) {
        LOG_WARNING("Ammo projectile: display ", data.ammoDisplayId, " has no model");
        return;
    }
    model = model.substr(0, model.rfind('.')) + ".m2";
    std::vector<std::pair<uint64_t, bool>> targets;
    for (const uint64_t hit : data.hitTargets) targets.emplace_back(hit, true);
    for (const auto& miss : data.missTargets) targets.emplace_back(miss.targetGuid, false);
    if (targets.empty() && data.targetGuid != 0) targets.emplace_back(data.targetGuid, true);
    static constexpr uint32_t kAttachRightHand = 1, kAttachLeftHand = 2, kAttachChestFront = 15;
    const std::string fullModelPath = directory + model;
    const std::string fullTexturePath = texture.empty() ? "" : directory + texture + ".blp";
    bool isBulletOrGun = (model.rfind("Bullet", 0) == 0 || model.rfind("bullet", 0) == 0);
    if (!thrown && !isBulletOrGun && data.casterUnit == owner_.getPlayerGuid()) {
        const auto& rng = owner_.getInventory().getEquipSlot(EquipSlot::RANGED);
        if (!rng.empty() && isWeaponSubclass(rng.item.itemClass, rng.item.subClass, WEAPON_SUBCLASS_GUN)) {
            isBulletOrGun = true;
        }
    }
    const uint32_t shootAnimId = thrown
        ? rendering::anim::ATTACK_THROWN
        : (isBulletOrGun ? rendering::anim::ATTACK_RIFLE : rendering::anim::ATTACK_BOW);
    const uint32_t launchHandId = thrown ? kAttachRightHand : kAttachLeftHand;
    const bool preferMuzzle = !thrown;
    for (const auto& [target, isHit] : targets) {
        glm::vec3 start, end;
        if (target == data.casterUnit || !resolveUnitPosition(data.casterUnit, start) ||
            !resolveUnitPosition(target, end)) continue;
        glm::mat4 transform(1.0f);
        const uint32_t casterInstance = owner_.resolveUnitRenderInstance(data.casterUnit);
        if (casterInstance &&
            characters->getRangedShotLaunchTransform(casterInstance, shootAnimId,
                                                     launchHandId, preferMuzzle, transform))
            start = glm::vec3(transform[3]);
        const uint32_t targetInstance = owner_.resolveUnitRenderInstance(target);
        if (targetInstance && characters->getAttachmentTransform(targetInstance, kAttachChestFront, transform))
            end = glm::vec3(transform[3]);
        LOG_DEBUG("Ammo projectile: spell ", data.spellId, " ", fullModelPath, " speed ", speed);
        auto targetResolver = [this, target]() -> std::optional<rendering::MissileTargetSample> {
            glm::vec3 pos;
            if (!resolveUnitPosition(target, pos)) return std::nullopt;
            uint32_t instance = 0;
            if (auto* r = owner_.services().renderer) {
                if (auto* chars = r->getCharacterRenderer()) {
                    instance = owner_.resolveUnitRenderInstance(target);
                    glm::mat4 xform(1.0f);
                    if (instance != 0 && chars->getAttachmentTransform(instance, kAttachChestFront, xform))
                        pos = glm::vec3(xform[3]);
                }
            }
            return rendering::MissileTargetSample{pos, instance};
        };
        const bool stickOnHit = rendering::shouldStickPhysicalProjectile(fullModelPath, thrown, isHit);
        const uint32_t rawVis = resolveSpellVisualId(data.spellId);
        const uint32_t ammoVisualId = visuals->hasSpellMissile(rawVis) ? 0u : rawVis;
        visuals->playPhysicalProjectile(fullModelPath, fullTexturePath,
                                        start, end, glm::length(end - start) / speed, thrown,
                                        std::move(targetResolver), speed, stickOnHit, ammoVisualId);
    }
}

bool SpellHandler::resolveUnitPosition(uint64_t guid, glm::vec3& outPos) {
    auto* renderer = owner_.services().renderer;
    if (!renderer) return false;
    if (guid == owner_.getPlayerGuid()) {
        outPos = renderer->getCharacterPosition();
        return true;
    }
    if (auto* chars = renderer->getCharacterRenderer()) {
        const uint32_t inst = owner_.resolveUnitRenderInstance(guid);
        if (inst != 0 && chars->getInstancePosition(inst, outPos)) {
            return true;
        }
    }
    auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity) return false;
    glm::vec3 canonical(entity->getLatestX(), entity->getLatestY(), entity->getLatestZ());
    outPos = core::coords::canonicalToRender(canonical);
    return true;
}

void SpellHandler::playSpellFizzle(uint32_t spellId) {
    const uint32_t fizzleId = spellFizzleSoundId(owner_.getSpellSchoolMask(spellId));
    if (fizzleId == 0) return;
    auto* am = owner_.services().assetManager;
    if (!am) return;
    float sfxScale = 1.0f;
    if (auto* ac = owner_.services().audioCoordinator) sfxScale = ac->getSfxVolumeScale();
    glm::vec3 pos(0.0f);
    resolveUnitPosition(owner_.getPlayerGuid(), pos);
    audio::SoundEntryTable::instance().play3D(
        am, fizzleId, pos + glm::vec3(0.0f, 0.0f, 2.0f), sfxScale);
}

void SpellHandler::playSpellActivateSound(uint32_t spellId) {
    auto* am = owner_.services().assetManager;
    if (!am) return;
    owner_.loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const bool isAbility = (it != owner_.spellNameCacheRef().end()) &&
                           ((it->second.attr & 0x10u) != 0u);
    float sfxScale = 1.0f;
    if (auto* ac = owner_.services().audioCoordinator) sfxScale = ac->getSfxVolumeScale();
    audio::SoundEntryTable::instance().play2D(am, isAbility ? 905u : 906u, sfxScale);
}

void SpellHandler::triggerCastVisual(uint32_t spellId, uint64_t casterGuid, uint32_t castTimeMs) {
    LOG_INFO("SpellVisual: triggerCastVisual spellId=", spellId, " casterGuid=0x", std::hex, casterGuid, std::dec);
    auto* renderer = owner_.services().renderer;
    if (!renderer) { LOG_WARNING("SpellVisual: triggerCastVisual - no renderer"); return; }
    auto* svs = renderer->getSpellVisualSystem();
    if (!svs) { LOG_WARNING("SpellVisual: triggerCastVisual - no SpellVisualSystem"); return; }
    uint32_t visualId = resolveSpellVisualId(spellId);
    if (visualId == 0) { LOG_WARNING("SpellVisual: triggerCastVisual - visualId=0 for spellId=", spellId); return; }
    glm::vec3 casterPos;
    if (!resolveUnitPosition(casterGuid, casterPos)) { LOG_DEBUG("SpellVisual: triggerCastVisual - cannot resolve caster position for guid=0x", std::hex, casterGuid, std::dec); return; }
    LOG_INFO("SpellVisual: triggerCastVisual visualId=", visualId, " pos=(", casterPos.x, ",", casterPos.y, ",", casterPos.z, ") castTimeMs=", castTimeMs);
    svs->playSpellVisualPrecast(visualId, casterPos, castTimeMs,
                                owner_.resolveUnitRenderInstance(casterGuid), spellId);
}

void SpellHandler::triggerImpactVisual(uint32_t spellId, uint64_t targetGuid) {
    LOG_INFO("SpellVisual: triggerImpactVisual spellId=", spellId, " targetGuid=0x", std::hex, targetGuid, std::dec);
    auto* renderer = owner_.services().renderer;
    if (!renderer) return;
    auto* svs = renderer->getSpellVisualSystem();
    if (!svs) return;
    uint32_t visualId = resolveSpellVisualId(spellId);
    if (visualId == 0) { LOG_WARNING("SpellVisual: triggerImpactVisual - visualId=0 for spellId=", spellId); return; }
    glm::vec3 targetPos;
    if (!resolveUnitPosition(targetGuid, targetPos)) return;
    LOG_INFO("SpellVisual: triggerImpactVisual visualId=", visualId, " pos=(", targetPos.x, ",", targetPos.y, ",", targetPos.z, ")");
    // Impact kit slots (Chest, Head, ...) attach to the target.
    owner_.loadSpellNameCache();
    const auto spellIt = owner_.spellNameCacheRef().find(spellId);
    const bool deathPersistent =
        spellIt != owner_.spellNameCacheRef().end() &&
        (spellIt->second.attrEx3 & 0x00100000u) != 0u;
    svs->playSpellVisual(visualId, targetPos, /*useImpactKit=*/true,
                         owner_.resolveUnitRenderInstance(targetGuid), deathPersistent);
}

bool SpellHandler::spellHasTargetImpactVisual(uint32_t spellId) {
    if (spellId == 0) return false;
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!svs) return true;
    const uint32_t visualId = resolveSpellVisualId(spellId);
    return visualId != 0 && svs->hasTargetImpactKit(visualId);
}

void SpellHandler::showPersistentArea(uint64_t guid, uint32_t spellId, const glm::vec3& canonicalPosition,
                                      float wireRadius) {
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!svs) return;
    const uint32_t visualId = resolveSpellVisualId(spellId);
    if (visualId == 0) {
        LOG_WARNING("SpellVisual: DynamicObject 0x", std::hex, guid, std::dec, " spell ", spellId, " has no visual");
        return;
    }
    // Prefer DYNAMICOBJECT_RADIUS from the object's update block (includes
    // server-side SPELLMOD_RADIUS talents); fall back to SpellRadius.dbc only
    // when the expansion profile does not declare DYNAMICOBJECT_RADIUS.
    float radius = 0.0f;
    if (std::isfinite(wireRadius) && wireRadius >= 0.0f) {
        radius = wireRadius;
    } else {
        auto* am = owner_.services().assetManager;
        assert(am && am->isInitialized());
        const auto* layout = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;
        assert(layout && layout->field("Effect0") != 0xFFFFFFFF &&
               layout->field("EffectRadiusIndex0") != 0xFFFFFFFF);
        const auto spells = am->loadDBC("Spell.dbc");
        const auto radii = am->loadDBC("SpellRadius.dbc");
        assert(spells && spells->isLoaded() && radii && radii->isLoaded());
        const int32_t row = spells->findRecordById(spellId);
        assert(row >= 0);
        constexpr uint32_t kEffectPersistentAreaAura = 27;
        for (int e = 0; e < 3; ++e) {
            const auto k = std::to_string(e);
            if (spells->getUInt32(row, layout->field("Effect" + k)) != kEffectPersistentAreaAura) continue;
            const int32_t radiusRow = radii->findRecordById(spells->getUInt32(row, layout->field("EffectRadiusIndex" + k)));
            if (radiusRow >= 0) radius = radii->getFloat(radiusRow, 1);
            break;
        }
    }
    svs->playPersistentArea(guid, visualId, core::coords::canonicalToRender(canonicalPosition), radius);
}

void SpellHandler::hidePersistentArea(uint64_t guid) {
    auto* renderer = owner_.services().renderer;
    if (auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr) svs->stopPersistentArea(guid);
}

void SpellHandler::launchRangedWeaponProjectile(uint32_t spellId, uint64_t targetGuid) {
    if (targetGuid == 0) targetGuid = owner_.getTargetGuid();
    auto* renderer = owner_.services().renderer;
    auto* assets = owner_.services().assetManager;
    if (!renderer || !assets || targetGuid == 0) return;
    auto* visuals = renderer->getSpellVisualSystem();
    auto* characters = renderer->getCharacterRenderer();
    if (!visuals || !characters) return;

    glm::vec3 start = renderer->getCharacterPosition() + glm::vec3(0.0f, 0.0f, 1.0f);

    glm::vec3 end;
    if (!resolveUnitPosition(targetGuid, end)) return;
    end.z += 1.0f;

    const auto& ranged = owner_.getInventory().getEquipSlot(EquipSlot::RANGED);
    std::string modelPath;
    std::string texturePath;
    bool spin = false;
    uint32_t shootAnimId = rendering::anim::ATTACK_BOW;
    uint32_t launchHandId = 2u;
    bool preferMuzzle = true;

    if (spellId == 2764 || (!ranged.empty() && ranged.item.inventoryType == InvType::THROWN)) {
        spin = true;
        shootAnimId = rendering::anim::ATTACK_THROWN;
        launchHandId = 1u;
        preferMuzzle = false;
        if (!ranged.empty() && ranged.item.displayInfoId != 0) {
            auto displayDbc = assets->loadDBC("ItemDisplayInfo.dbc");
            if (displayDbc && displayDbc->isLoaded()) {
                const int32_t row = displayDbc->findRecordById(ranged.item.displayInfoId);
                if (row >= 0) {
                    const auto* layout = pipeline::getActiveDBCLayout()
                        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
                    std::string model = displayDbc->getString(
                        static_cast<uint32_t>(row), layout ? (*layout)["LeftModel"] : 1);
                    std::string texture = displayDbc->getString(
                        static_cast<uint32_t>(row), layout ? (*layout)["LeftModelTexture"] : 3);
                    if (!model.empty()) {
                        const size_t dot = model.rfind('.');
                        if (dot != std::string::npos) model = model.substr(0, dot);
                        modelPath = "Item\\ObjectComponents\\Weapon\\" + model + ".m2";
                    }
                    if (!texture.empty())
                        texturePath = "Item\\ObjectComponents\\Weapon\\" + texture + ".blp";
                }
            }
        }
        if (modelPath.empty())
            modelPath = "Item\\ObjectComponents\\Weapon\\Thrown_1H_Dagger_A_01.m2";
    } else if (spellId == 5019) {
        shootAnimId = rendering::anim::SPELL_CAST_DIRECTED;
        launchHandId = 1u;
        preferMuzzle = false;
        modelPath = "Item\\ObjectComponents\\Ammo\\BulletFlight_01.m2";
    } else if (!ranged.empty() &&
               (ranged.item.inventoryType == InvType::RANGED_BOW ||
                isWeaponSubclass(ranged.item.itemClass, ranged.item.subClass, WEAPON_SUBCLASS_BOW) ||
                isWeaponSubclass(ranged.item.itemClass, ranged.item.subClass, WEAPON_SUBCLASS_CROSSBOW))) {
        shootAnimId = rendering::anim::ATTACK_BOW;
        launchHandId = 2u;
        preferMuzzle = true;
        modelPath = "Item\\ObjectComponents\\Ammo\\ArrowFlight_01.m2";
        texturePath = "Item\\ObjectComponents\\Ammo\\Arrow_A_01Brown.blp";
    } else if (!ranged.empty() &&
               isWeaponSubclass(ranged.item.itemClass, ranged.item.subClass, WEAPON_SUBCLASS_GUN)) {
        shootAnimId = rendering::anim::ATTACK_RIFLE;
        launchHandId = 2u;
        preferMuzzle = true;
        modelPath = "Item\\ObjectComponents\\Ammo\\BulletFlight_01.m2";
    } else if (spellId == 75) {
        modelPath = "Item\\ObjectComponents\\Ammo\\ArrowFlight_01.m2";
        texturePath = "Item\\ObjectComponents\\Ammo\\Arrow_A_01Brown.blp";
    } else {
        shootAnimId = rendering::anim::ATTACK_RIFLE;
        modelPath = "Item\\ObjectComponents\\Ammo\\BulletFlight_01.m2";
    }

    glm::mat4 handTransform(1.0f);
    if (characters->getRangedShotLaunchTransform(renderer->getCharacterInstanceId(),
                                                 shootAnimId, launchHandId, preferMuzzle, handTransform)) {
        start = glm::vec3(handTransform[3]);
    }

    const float dbcSpeed = resolveSpellMissileSpeed(spellId);
    const float speed = (std::isfinite(dbcSpeed) && dbcSpeed >= 1.0f && dbcSpeed <= 200.0f) ? dbcSpeed : 35.0f;
    const float distance = glm::length(end - start);
    const float duration = std::clamp(distance / speed, 0.12f, 0.8f);
    auto targetResolver = [this, targetGuid]() -> std::optional<rendering::MissileTargetSample> {
        glm::vec3 pos;
        if (!resolveUnitPosition(targetGuid, pos)) return std::nullopt;
        uint32_t instance = 0;
        if (auto* r = owner_.services().renderer) {
            if (auto* chars = r->getCharacterRenderer()) {
                instance = owner_.resolveUnitRenderInstance(targetGuid);
                glm::mat4 xform(1.0f);
                if (instance != 0 && chars->getAttachmentTransform(instance, 15, xform)) {
                    return rendering::MissileTargetSample{glm::vec3(xform[3]), instance};
                }
            }
        }
        pos.z += 1.0f;
        return rendering::MissileTargetSample{pos, instance};
    };
    const bool stickOnHit = rendering::shouldStickPhysicalProjectile(modelPath, spin, /*hitTarget=*/true);
    const uint32_t rawVis = resolveSpellVisualId(spellId);
    const uint32_t rangedVisualId = visuals->hasSpellMissile(rawVis) ? 0u : rawVis;
    visuals->playPhysicalProjectile(modelPath, texturePath, start, end, duration, spin,
                                    std::move(targetResolver), speed, stickOnHit, rangedVisualId);
}


static std::string displaySpellName(GameHandler& handler, uint32_t spellId) {
    if (spellId == 0) return {};
    const std::string& name = handler.getSpellName(spellId);
    if (!name.empty()) return name;
    return "spell " + std::to_string(spellId);
}

static std::string formatSpellNameList(GameHandler& handler,
                                       const std::vector<uint32_t>& spellIds,
                                       size_t maxShown = 3) {
    if (spellIds.empty()) return {};

    const size_t shownCount = std::min(spellIds.size(), maxShown);
    std::ostringstream oss;
    for (size_t i = 0; i < shownCount; ++i) {
        if (i > 0) {
            if (shownCount == 2) {
                oss << " and ";
            } else if (i == shownCount - 1) {
                oss << ", and ";
            } else {
                oss << ", ";
            }
        }
        oss << displaySpellName(handler, spellIds[i]);
    }

    if (spellIds.size() > shownCount) {
        oss << ", and " << (spellIds.size() - shownCount) << " more";
    }

    return oss.str();
}

SpellHandler::SpellHandler(GameHandler& owner)
    : owner_(owner) {}

// The five values FrameXML unpacks from any UNIT_SPELLCAST_* event:
//   unit, spell name, rank, cast id, spell id
//
// Every one of these was fired as the unit and the spell id alone, which put
// the id where the name belongs and left the cast id absent. Two things went
// wrong with that.
//
// The cast bar takes its own cast id from UnitCastingInfo - which answers the
// spell id for it - and then, on STOP, compares `select(4, ...)` against it
// before finishing the bar. That argument was nil, so the comparison was false
// every time and the branch that flashes the bar, fills it and clears
// self.casting never ran. UNIT_SPELLCAST_FAILED and _INTERRUPTED check the
// same argument the same way.
//
// And CastRandomManager_OnEvent reads `local unit, name, rank = ...` then calls
// strlower on both, so a /castsequence or /castrandom macro raised on a nil
// rank the first time any spell of the player's succeeded.
//
// The cast id is the spell id here, which is what UnitCastingInfo reports, so
// the two agree. It is not what the server calls a cast id - this client does
// not keep the counter - but nothing compares it to anything else.
std::vector<std::string> SpellHandler::spellcastArgs(const std::string& unitId,
                                                     uint32_t spellId) const {
    const std::string& name = owner_.getSpellName(spellId);
    const std::string& rank = owner_.getSpellRank(spellId);
    // A name that is not cached yet would be empty, and an empty string is a
    // string - which is what the readers want. Nil would raise in strlower.
    // 2.4.3 stops at the rank: UNIT_SPELLCAST_SUCCEEDED "player", "Sprint",
    // "Rank 3", arg4 nil (pair 2).
    if (isActiveExpansion("tbc")) return {unitId, name, rank};
    return {unitId, name, rank, std::to_string(spellId), std::to_string(spellId)};
}

// The number is the pet's UNIT_FIELD_PETNUMBER, not a request counter:
// CMaNGOS SendPetNameQuery answers an empty name when it differs from the
// field. A counter here left the imp "Imp" where the original shows the name
// its owner's pet carries, "Gragup".
void SpellHandler::requestPetName(uint64_t petGuid, uint32_t petNumber) {
    assert(petGuid != 0 && petNumber != 0);
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    pendingPetNameQueries_[petNumber] = petGuid;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_NAME_QUERY));
    pkt.writeUInt32(petNumber);
    pkt.writeUInt64(petGuid);
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("CMSG_PET_NAME_QUERY: number=", petNumber, " guid=0x", std::hex, petGuid, std::dec);
}

void SpellHandler::registerOpcodes(DispatchTable& table) {
    // The reply, which was read to the end and thrown away - a skip handler
    // for a message nothing had asked for, since nothing sent the request.
    //
    // Shape from AzerothCore's SendPetNameQuery: the key back, the name, and
    // the timestamp the name was set. A pet it could not find answers a zero
    // byte where the name would be, which is the empty string and means "keep
    // what you have" rather than "the pet has no name".
    table[Opcode::SMSG_PET_NAME_QUERY_RESPONSE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
        const uint32_t key = packet.readUInt32();
        const std::string name = packet.readString();
        packet.skipAll();

        auto it = pendingPetNameQueries_.find(key);
        if (it == pendingPetNameQueries_.end()) return;
        const uint64_t guid = it->second;
        pendingPetNameQueries_.erase(it);
        if (name.empty()) {
            LOG_WARNING("Pet name: server has no name for number ", key,
                        " guid=0x", std::hex, guid, std::dec);
            return;
        }
        petNamesByNumber_[key] = name;

        auto entity = owner_.getEntityManager().getEntity(guid);
        if (!entity) return;
        auto unit = std::dynamic_pointer_cast<Unit>(entity);
        if (!unit) return;
        unit->setPetName(name);
        LOG_INFO("Pet name: 0x", std::hex, guid, std::dec, " is '", name, "'");
        // Both, because the two frames listen for different ones: the pet
        // frame redraws its name from UNIT_NAME_UPDATE, and the pet bar and
        // anything else keyed on the pet rebuild from PET_UI_UPDATE.
        if (guid == owner_.petGuidRef()) {
            owner_.fireAddonEvent("UNIT_NAME_UPDATE", {"pet"});
            owner_.fireAddonEvent("PET_UI_UPDATE", {});
        }
        if (guid == owner_.getTargetGuid()) {
            owner_.fireAddonEvent("UNIT_NAME_UPDATE", {"target"});
        }
        if (guid == owner_.getFocusGuid()) {
            owner_.fireAddonEvent("UNIT_NAME_UPDATE", {"focus"});
        }
    };

    table[Opcode::SMSG_INITIAL_SPELLS] = [this](network::Packet& packet) { handleInitialSpells(packet); };
    table[Opcode::SMSG_CAST_FAILED] = [this](network::Packet& packet) { handleCastFailed(packet); };
    table[Opcode::SMSG_SPELL_START] = [this](network::Packet& packet) { handleSpellStart(packet); };
    table[Opcode::SMSG_SPELL_GO] = [this](network::Packet& packet) { handleSpellGo(packet); };
    table[Opcode::SMSG_SPELL_UPDATE_CHAIN_TARGETS] = [this](network::Packet& packet) {
        handleSpellUpdateChainTargets(packet);
    };
    table[Opcode::SMSG_SPELL_COOLDOWN] = [this](network::Packet& packet) { handleSpellCooldown(packet); };
    table[Opcode::SMSG_COOLDOWN_EVENT] = [this](network::Packet& packet) { handleCooldownEvent(packet); };
    table[Opcode::SMSG_AURA_UPDATE] = [this](network::Packet& packet) {
        handleAuraUpdate(packet, false);
    };
    table[Opcode::SMSG_AURA_UPDATE_ALL] = [this](network::Packet& packet) {
        handleAuraUpdate(packet, true);
    };
    table[Opcode::SMSG_LEARNED_SPELL] = [this](network::Packet& packet) { handleLearnedSpell(packet); };
    table[Opcode::SMSG_SUPERCEDED_SPELL] = [this](network::Packet& packet) { handleSupercededSpell(packet); };
    table[Opcode::SMSG_REMOVED_SPELL] = [this](network::Packet& packet) { handleRemovedSpell(packet); };
    table[Opcode::SMSG_SEND_UNLEARN_SPELLS] = [this](network::Packet& packet) { handleUnlearnSpells(packet); };
    table[Opcode::SMSG_TALENTS_INFO] = [this](network::Packet& packet) { handleTalentsInfo(packet); };
    // Server asks the player to confirm a talent reset (guid + gold cost).
    // Must be handled here: this handler owns the pending-wipe state that the
    // confirm dialog reads.
    table[Opcode::MSG_TALENT_WIPE_CONFIRM] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(12)) { packet.skipAll(); return; }
        talentWipeNpcGuid_ = packet.readUInt64();
        talentWipeCost_    = packet.readUInt32();
        talentWipePending_ = true;
        LOG_INFO("MSG_TALENT_WIPE_CONFIRM: npc=0x", std::hex, talentWipeNpcGuid_, std::dec,
                 " cost=", talentWipeCost_);
        owner_.fireAddonEvent("CONFIRM_TALENT_WIPE", {std::to_string(talentWipeCost_)});
    };
    // SMSG_PET_UNLEARN_CONFIRM: uint64 petGuid + uint32 cost (copper). Handled
    // here for the same reason - this handler owns the pending-unlearn state.
    // The other pet opcodes have different formats and must NOT set unlearn state.
    table[Opcode::SMSG_PET_UNLEARN_CONFIRM] = [this](network::Packet& packet) {
        if (packet.hasRemaining(12)) {
            packet.readUInt64();   // the pet's guid; the cost is what is asked for
            petUnlearnCost_ = packet.readUInt32();
            const uint64_t activeGossipNpc = owner_.getCurrentGossip().npcGuid;
            petUnlearnNpcGuid_ = activeGossipNpc != 0 ? activeGossipNpc
                                                      : owner_.getLastClosedGossipNpcGuid();
            petUnlearnPending_ = true;
            owner_.fireAddonEvent("CONFIRM_PET_UNLEARN", {std::to_string(petUnlearnCost_)});
        }
        packet.skipAll();
    };
    table[Opcode::SMSG_ACHIEVEMENT_EARNED] = [this](network::Packet& packet) {
        handleAchievementEarned(packet);
    };
    // SMSG_EQUIPMENT_SET_LIST - owned by InventoryHandler::registerOpcodes

    // ---- Cast result / spell visuals / cooldowns / modifiers ----
    table[Opcode::SMSG_CAST_RESULT] = [this](network::Packet& p) { handleCastResult(p); };
    table[Opcode::SMSG_SPELL_FAILED_OTHER] = [this](network::Packet& p) { handleSpellFailedOther(p); };
    table[Opcode::SMSG_CLEAR_COOLDOWN] = [this](network::Packet& p) { handleClearCooldown(p); };
    table[Opcode::SMSG_MODIFY_COOLDOWN] = [this](network::Packet& p) { handleModifyCooldown(p); };
    table[Opcode::SMSG_PLAY_SPELL_VISUAL] = [this](network::Packet& p) { handlePlaySpellVisual(p); };
    table[Opcode::SMSG_SET_FLAT_SPELL_MODIFIER] = [this](network::Packet& p) { handleSpellModifier(p, true); };
    table[Opcode::SMSG_SET_PCT_SPELL_MODIFIER]  = [this](network::Packet& p) { handleSpellModifier(p, false); };
    table[Opcode::SMSG_SPELL_DELAYED] = [this](network::Packet& p) { handleSpellDelayed(p); };

    // ---- Spell log / aura / dispel / totem / channel handlers ----
    table[Opcode::SMSG_SPELLLOGMISS] = [this](network::Packet& p) { handleSpellLogMiss(p); };
    table[Opcode::SMSG_SPELL_FAILURE] = [this](network::Packet& p) { handleSpellFailure(p); };
    table[Opcode::SMSG_ITEM_COOLDOWN] = [this](network::Packet& p) { handleItemCooldown(p); };
    table[Opcode::SMSG_DISPEL_FAILED] = [this](network::Packet& p) { handleDispelFailed(p); };
    table[Opcode::SMSG_TOTEM_CREATED] = [this](network::Packet& p) { handleTotemCreated(p); };
    table[Opcode::SMSG_PERIODICAURALOG] = [this](network::Packet& p) { handlePeriodicAuraLog(p); };
    table[Opcode::SMSG_SPELLENERGIZELOG] = [this](network::Packet& p) { handleSpellEnergizeLog(p); };
    table[Opcode::SMSG_INIT_EXTRA_AURA_INFO_OBSOLETE] = [this](network::Packet& p) { handleExtraAuraInfo(p, true, false); };
    table[Opcode::SMSG_SET_EXTRA_AURA_INFO_OBSOLETE] = [this](network::Packet& p) { handleExtraAuraInfo(p, false, false); };
    table[Opcode::SMSG_SET_EXTRA_AURA_INFO_NEED_UPDATE] = [this](network::Packet& p) { handleExtraAuraInfo(p, false, true); };
    table[Opcode::SMSG_SET_EXTRA_AURA_INFO_NEED_UPDATE_OBSOLETE] = [this](network::Packet& p) { handleExtraAuraInfo(p, false, true); };
    table[Opcode::SMSG_SPELLDISPELLOG] = [this](network::Packet& p) { handleSpellDispelLog(p); };
    table[Opcode::SMSG_SPELLSTEALLOG] = [this](network::Packet& p) { handleSpellStealLog(p); };
    table[Opcode::SMSG_SPELL_CHANCE_PROC_LOG] = [this](network::Packet& p) { handleSpellChanceProcLog(p); };
    table[Opcode::SMSG_SPELLINSTAKILLLOG] = [this](network::Packet& p) { handleSpellInstaKillLog(p); };
    table[Opcode::SMSG_SPELLLOGEXECUTE] = [this](network::Packet& p) { handleSpellLogExecute(p); };
    table[Opcode::SMSG_SPELLBREAKLOG] = [this](network::Packet& p) { handleSpellBreakLog(p); };
    table[Opcode::SMSG_CLEAR_EXTRA_AURA_INFO] = [this](network::Packet& p) { handleClearExtraAuraInfo(p); };
    table[Opcode::SMSG_CLEAR_EXTRA_AURA_INFO_OBSOLETE] = [this](network::Packet& p) { handleClearExtraAuraInfo(p); };
    table[Opcode::SMSG_ITEM_ENCHANT_TIME_UPDATE] = [this](network::Packet& p) { handleItemEnchantTimeUpdate(p); };
    table[Opcode::SMSG_RESUME_CAST_BAR] = [this](network::Packet& p) { handleResumeCastBar(p); };
    table[Opcode::MSG_CHANNEL_START] = [this](network::Packet& p) { handleChannelStart(p); };
    table[Opcode::MSG_CHANNEL_UPDATE] = [this](network::Packet& p) { handleChannelUpdate(p); };
}

// ============================================================
// Public API
// ============================================================

bool SpellHandler::isGameObjectInteractionCasting() const {
    return casting_ && currentCastSpellId_ == 0 && owner_.pendingGameObjectInteractGuidRef() != 0;
}

bool SpellHandler::isTargetCasting() const {
    return getUnitCastState(owner_.getTargetGuid()) != nullptr;
}

uint32_t SpellHandler::getTargetCastSpellId() const {
    auto* s = getUnitCastState(owner_.getTargetGuid());
    return s ? s->spellId : 0;
}

float SpellHandler::getTargetCastProgress() const {
    auto* s = getUnitCastState(owner_.getTargetGuid());
    return (s && s->timeTotal > 0.0f)
        ? (s->timeTotal - s->timeRemaining) / s->timeTotal : 0.0f;
}

float SpellHandler::getTargetCastTimeRemaining() const {
    auto* s = getUnitCastState(owner_.getTargetGuid());
    return s ? s->timeRemaining : 0.0f;
}

bool SpellHandler::isTargetCastInterruptible() const {
    auto* s = getUnitCastState(owner_.getTargetGuid());
    return s ? s->interruptible : true;
}

namespace {
// SpellShapeshiftForm.dbc Flags of a form, read once per form. Bit 0: the form
// counts as no form for spell requirements - Stealth (30) has it, which is why
// Vanish (not while shapeshifted) stays usable in stealth; Cat Form (1) not.
uint32_t shapeshiftFormFlags(GameHandler& owner, uint8_t form) {
    auto& cache = owner.shapeshiftFormFlagsRef();
    if (const auto it = cache.find(form); it != cache.end()) return it->second;
    auto* am = owner.services().assetManager;
    assert(am && am->isInitialized());
    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellShapeshiftForm") : nullptr;
    assert(layout && "dbc_layouts.json lacks SpellShapeshiftForm; deploy current expansion metadata");
    const uint32_t flagsField = layout->field("Flags");
    assert(flagsField != 0xFFFFFFFF && "dbc_layouts.json lacks SpellShapeshiftForm.Flags; deploy current expansion metadata");
    auto dbc = am->loadDBC("SpellShapeshiftForm.dbc");
    assert(dbc && dbc->isLoaded());
    const int32_t row = dbc->findRecordById(form);
    if (row < 0) LOG_ERROR("SpellShapeshiftForm.dbc has no form ", static_cast<int>(form));
    const uint32_t flags = row < 0 ? 0u : dbc->getUInt32(static_cast<uint32_t>(row), flagsField);
    cache[form] = flags;
    return flags;
}

bool formAuraIsCancellable(GameHandler& owner, uint8_t form) {
    if (form == 0) return false;
    bool foundMatchingAura = false;
    for (const auto& aura : owner.getPlayerAuras()) {
        if (aura.isEmpty()) continue;
        const auto* entry = owner.getSpellNameEntry(aura.spellId);
        if (!entry || entry->shapeshiftForm != form) continue;
        foundMatchingAura = true;
        // Debuff (0x80) or no-aura-icon (kAttrExNoAuraIcon, e.g. Warrior stances) cannot be cancelled.
        if ((aura.flags & 0x80u) == 0 && (entry->attrEx & kAttrExNoAuraIcon) == 0)
            return true;
    }
    // If playerAuras has no record for this form (e.g. lightweight tests setting
    // shapeshiftFormIdRef directly), rely on SpellShapeshiftForm.dbc flags.
    return !foundMatchingAura;
}

ShapeshiftCastResult shapeshiftCastResult(GameHandler& owner, const GameHandler::SpellNameEntry& entry) {
    const uint8_t form = owner.getShapeshiftFormId();
    const uint32_t flags = form != 0 ? shapeshiftFormFlags(owner, form) : 0u;
    const bool autoUnshift = addons::storedCVarValue("autoUnshift", "1") != "0";
    return evaluateShapeshiftCast({
        .form = form,
        .formFlags = flags,
        .formAuraCancellable = formAuraIsCancellable(owner, form),
        .autoUnshiftEnabled = autoUnshift,
        .spellAttr = entry.attr,
        .spellAttrEx2 = entry.attrEx2,
        .spellStances = entry.stances,
        .spellStancesNot = entry.stancesNot,
    });
}

bool autoUnshiftFor(GameHandler& owner, const GameHandler::SpellNameEntry& entry) {
    return shapeshiftCastResult(owner, entry) == ShapeshiftCastResult::AutoUnshiftAndCast;
}

bool formAllows(GameHandler& owner, const GameHandler::SpellNameEntry& entry) {
    const auto r = shapeshiftCastResult(owner, entry);
    return r == ShapeshiftCastResult::AllowedInForm || r == ShapeshiftCastResult::AutoUnshiftAndCast;
}
} // namespace

SpellPrerequisite spellPrerequisite(GameHandler& owner, uint32_t spellId, uint64_t target) {
    owner.getSpellName(spellId);
    const auto found = owner.spellNameCacheRef().find(spellId);
    if (found == owner.spellNameCacheRef().end()) return SpellPrerequisite::Unknown;
    const auto& entry = found->second;
    if (entry.attr & 0x40u) return SpellPrerequisite::Passive;
    if (owner.isPlayerDead() && !(entry.attr & 0x800000u)) return SpellPrerequisite::Dead;
    if ((entry.attr & 0x10000000u) && owner.isInCombat()) return SpellPrerequisite::Combat;
    if (shapeshiftCastResult(owner, entry) == ShapeshiftCastResult::RefusedNotShapeshift)
        return SpellPrerequisite::FormRefused;
    if (entry.attr & 0x20000u) {
        bool stealthed = false;
        for (const auto& aura : owner.getPlayerAuras()) {
            if (aura.isEmpty()) continue;
            owner.getSpellName(aura.spellId);
            const auto spell = owner.spellNameCacheRef().find(aura.spellId);
            if (spell != owner.spellNameCacheRef().end()) {
                for (auto effect : spell->second.effectAuraIds) stealthed |= effect == 16;
            }
        }
        if (!stealthed) return SpellPrerequisite::Stealth;
    }
    if (spellclass::requiresComboPointsPrerequisite(entry.attrEx) &&
        (owner.getComboPoints() == 0 || owner.getComboTarget() != target))
        return SpellPrerequisite::NoComboPoints;
    const auto data = owner.getSpellData(spellId);
    const auto player = owner.getEntityManager().getEntity(owner.getPlayerGuid());
    if (player && player->isUnit() && data.manaCost > 0) {
        const auto* unit = static_cast<const Unit*>(player.get());
        const uint32_t have = data.powerType == kPowerHealth
            ? unit->getHealth()
            : unit->getPowerByType(data.powerType);
        if (have < data.manaCost)
            return SpellPrerequisite::NoPower;
    }
    return SpellPrerequisite::Ready;
}

namespace {

// UNIT_FIELD_AURASTATE keeps state n in bit n-1. Riposte needs state 1 (the
// parry window); Stealth and Vanish refuse state 12 (Faerie Fire).
// TargetAuraState is the same test on the current target: Execute (state 2,
// below 20% health) is unusable in native 2.4.3 with no target or a healthy
// one, and lights up as the target drops under a fifth.
bool auraStateAllows(GameHandler& owner, const GameHandler::SpellNameEntry& entry) {
    const auto statesOf = [&owner](uint64_t guid) {
        const auto unit = guid ? owner.getEntityManager().getEntity(guid) : nullptr;
        return unit && unit->isUnit() ? static_cast<const Unit*>(unit.get())->getAuraState() : 0u;
    };
    const auto has = [](uint32_t states, uint32_t state) {
        return state != 0 && (states & (1u << (state - 1)));
    };
    if (entry.targetAuraState != 0 || entry.targetAuraStateNot != 0) {
        const uint32_t targetStates = statesOf(owner.getTargetGuid());
        if (entry.targetAuraState != 0 && !has(targetStates, entry.targetAuraState))
            return false;
        if (entry.targetAuraStateNot != 0 && has(targetStates, entry.targetAuraStateNot))
            return false;
    }
    if (entry.casterAuraState == 0 && entry.casterAuraStateNot == 0) return true;
    const uint32_t states = statesOf(owner.getPlayerGuid());
    if (entry.casterAuraState != 0 && !has(states, entry.casterAuraState)) return false;
    return !has(states, entry.casterAuraStateNot);
}

// Totem0/1 items and TotemCategory0/1 kinds, from the cache. Undecided while
// a carried item's query response is still out counts as carried; the
// answer changes, and the bar with it, when the response arrives.
bool toolsCarried(GameHandler& owner, const GameHandler::SpellNameEntry& entry) {
    for (const uint32_t item : entry.totems)
        if (item != 0 && !carriesTool(owner, kCastResultTotems, item).value_or(true)) return false;
    for (const uint32_t category : entry.totemCategories)
        if (category != 0 && !carriesTool(owner, kCastResultTotemCategory, category).value_or(true)) return false;
    return true;
}

// Requirements other than being known; an item's use spell is not.
SpellUsability castableNow(GameHandler& owner, uint32_t spellId) {
    owner.loadSpellNameCache();
    const auto found = owner.spellNameCacheRef().find(spellId);
    if (found == owner.spellNameCacheRef().end()) return {};
    const auto& entry = found->second;
    if (entry.attr & 0x40u) return {};                                    // passive
    if (owner.isPlayerDead() && !(entry.attr & 0x800000u)) return {};
    // A spell whose cooldown waits for its aura to end (attribute 0x02000000)
    // is unusable while that aura is on the player. Native 2.4.3: Stealth
    // greys when stealth lands and returns as it ends; Cold Blood likewise.
    if (entry.attr & 0x02000000u) {
        for (const auto& aura : owner.getPlayerAuras())
            if (!aura.isEmpty() && aura.spellId == spellId) return {};
    }
    if ((entry.attr & 0x10000000u) && owner.isInCombat()) return {};
    if (!formAllows(owner, entry)) return {};
    if (!auraStateAllows(owner, entry)) return {};
    if (missingEquipment(owner, spellId)) return {};
    if (!toolsCarried(owner, entry)) return {};
    // Reagents: native 2.4.3 answers nil, nil for Slow Fall without a Light
    // Feather (pair 21).
    for (const auto& reagent : entry.reagents)
        if (reagent.itemId != 0 && reagent.count > 0 &&
            owner.getInventory().countItem(reagent.itemId) < reagent.count) return {};
    // Finishing moves (Eviscerate 0x100000, Slice and Dice 0x400000) and
    // Warrior Overpower (0x40100000, which uses SMSG_UPDATE_COMBO_POINTS on
    // target dodge to mark the dodged target as eligible).
    if (spellclass::usesComboPointsForUsability(entry.attrEx) &&
        (owner.getComboPoints() == 0 || owner.getComboTarget() != owner.getTargetGuid()))
        return {};
    const auto data = owner.getSpellData(spellId);
    const auto player = owner.getEntityManager().getEntity(owner.getPlayerGuid());
    if (player && player->isUnit() && data.manaCost > 0) {
        const auto* unit = static_cast<const Unit*>(player.get());
        const uint32_t have = data.powerType == kPowerHealth
            ? unit->getHealth()
            : unit->getPowerByType(data.powerType);
        if (have < data.manaCost)
            return {.usable = false, .noPower = true};
    }
    return {.usable = true, .noPower = false};
}
} // namespace

uint32_t actionItemCount(GameHandler& owner, uint32_t itemId) {
    const auto& inventory = owner.getInventory();
    uint32_t count = inventory.countItem(itemId);
    for (int slot = 0; slot < Inventory::NUM_EQUIP_SLOTS; ++slot) {
        const auto& s = inventory.getEquipSlot(static_cast<EquipSlot>(slot));
        if (!s.empty() && s.item.itemId == itemId) count += s.item.stackCount > 0 ? s.item.stackCount : 1;
    }
    return count;
}

bool onGlobalCooldown(GameHandler& owner, uint32_t spellId) {
    const auto* entry = owner.getSpellNameEntry(spellId);
    constexpr uint32_t kGlobalCooldownCategory = 133;
    return entry && entry->startRecoveryCategory == kGlobalCooldownCategory;
}

uint32_t spellReagentCount(GameHandler& owner, uint32_t spellId) {
    const auto* entry = owner.getSpellNameEntry(spellId);
    if (!entry) return 0;
    for (const auto& reagent : entry->reagents)
        if (reagent.itemId != 0) return owner.getInventory().countItem(reagent.itemId);
    return 0;
}

bool isConsumableAction(GameHandler& owner, const ActionBarSlot& slot) {
    if (slot.type == ActionBarSlot::SPELL) {
        const auto* entry = owner.getSpellNameEntry(slot.id);
        return entry && std::any_of(std::begin(entry->reagents), std::end(entry->reagents),
                                    [](const auto& reagent) { return reagent.itemId != 0; });
    }
    if (slot.type != ActionBarSlot::ITEM) return false;
    const auto* info = owner.getItemInfo(slot.id);
    if (!info || !info->valid) return false;
    constexpr uint32_t kInvTypeAmmo = 24, kInvTypeThrown = 25;
    if (info->inventoryType == kInvTypeAmmo || info->inventoryType == kInvTypeThrown) return true;
    return std::any_of(info->spells.begin(), info->spells.end(),
                       [](const auto& spell) { return spell.spellId != 0 && spell.charges < 0; });
}

SpellUsability spellUsability(GameHandler& owner, uint32_t spellId) {
    if (!owner.getKnownSpells().count(spellId)) return {};
    return castableNow(owner, spellId);
}

std::vector<ShapeshiftForm> playerShapeshiftForms(GameHandler& owner, bool withHidden) {
    std::vector<StanceBarSpell> known;
    for (const uint32_t spellId : owner.getKnownSpells()) {
        const auto* entry = owner.getSpellNameEntry(spellId);
        if (!entry) continue;
        known.push_back({.spellId = spellId, .attrEx2 = entry->attrEx2,
                         .shapeshiftForm = entry->shapeshiftForm, .stanceBarOrder = entry->stanceBarOrder});
    }
    return stanceBarForms(std::move(known), withHidden);
}

bool stanceBarFormActive(GameHandler& owner, const ShapeshiftForm& form) {
    if (form.formId != 0) return form.formId == owner.getShapeshiftFormId();
    return owner.playerCarriesAura(form.spellId);
}

int currentShapeshiftFormIndex(GameHandler& owner) {
    const auto forms = playerShapeshiftForms(owner, /*withHidden=*/true);
    for (size_t i = 0; i < forms.size(); ++i)
        if (stanceBarFormActive(owner, forms[i])) return static_cast<int>(i) + 1;
    return 0;
}

bool spellFormActive(GameHandler& owner, uint32_t spellId) {
    const auto* entry = owner.getSpellNameEntry(spellId);
    return entry && entry->shapeshiftForm != 0 && entry->shapeshiftForm == owner.getShapeshiftFormId();
}

std::string actionSpellIcon(GameHandler& owner, uint32_t spellId) {
    // Any spell with an ActiveIconID, form or not: native 2.4.3 shows
    // Spell_Nature_WispSplode on Shadowmeld, Aspect of the Hawk and Ghost
    // Wolf buttons while their aura is up, Spell_Nature_Invisibilty on Stealth.
    const auto* entry = owner.getSpellNameEntry(spellId);
    if (entry && entry->activeIconId != 0 && owner.playerCarriesAura(spellId))
        return owner.getIconPath(entry->activeIconId);
    return owner.getSpellIconPath(spellId);
}

const ActionBarSlot* shownAction(GameHandler& owner, int slot) {
    const auto& bar = owner.getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) return nullptr;
    const auto& action = bar[static_cast<size_t>(slot)];
    if (action.type == ActionBarSlot::SPELL && !owner.getKnownSpells().count(action.id)) return nullptr;
    return &action;
}

SpellUsability actionUsability(GameHandler& owner, const ActionBarSlot& slot) {
    switch (slot.type) {
        case ActionBarSlot::SPELL:
            return spellUsability(owner, slot.id);
        case ActionBarSlot::ITEM: {
            // Native 2.4.3 counts the equipped Worn Dagger and Light Throwing
            // Knife on the bar as one each, usable.
            if (actionItemCount(owner, slot.id) == 0) return {};
            const auto* info = owner.getItemInfo(slot.id);
            if (!info || !info->valid) return {.usable = true, .noPower = false};
            // Darnassian Bleu is unusable in combat: its use spell is.
            constexpr uint32_t kTriggerOnUse = 0;
            for (const auto& spell : info->spells)
                if (spell.spellId != 0 && spell.spellTrigger == kTriggerOnUse)
                    return castableNow(owner, spell.spellId);
            return {.usable = true, .noPower = false};
        }
        case ActionBarSlot::MACRO:
            return {.usable = true, .noPower = false};
        default:
            return {};
    }
}

void SpellHandler::castSpell(uint32_t spellId, uint64_t targetGuid, std::optional<glm::vec3> destination) {
    LOG_DEBUG("castSpell: spellId=", spellId, " target=0x", std::hex, targetGuid, std::dec,
              destination ? " at a destination" : "");
    if (spellId == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    spellId = resolveHighestKnownRank(spellId);

    // Using a spell that has an ActiveIconID while its own aura is on the
    // player ends that aura instead of casting it again. Native 2.4.3 sends
    // CMSG_CANCEL_AURA from the action bar, stance bar, spellbook and /cast
    // alike, ahead of its cooldown, power and usability refusals: Stealth,
    // Prowl, Shadowmeld, the druid forms, Shadowform, Ghost Wolf, paladin
    // auras, hunter aspects and summoned mounts all have one. Spells without
    // one cast again even with an endless aura up (Trueshot Aura, tracking)
    // or refuse as not ready (Cold Blood, Presence of Mind). An aura that has
    // no buff icon (AttributesEx 0x10000000, the warrior stances) cannot be
    // cancelled, and pressing its spell again sends nothing.
    if (const auto* entry = owner_.getSpellNameEntry(spellId);
        entry && entry->activeIconId != 0 && owner_.playerCarriesAura(spellId)) {
        if (entry->attrEx & kAttrExNoAuraIcon) {
            LOG_INFO("Spell ", spellId, " already active and its aura cannot be cancelled: nothing sent");
            return;
        }
        LOG_INFO("Spell ", spellId, " already active: cancelling its aura");
        cancelAura(spellId);
        return;
    }

    const auto prerequisite = spellPrerequisite(owner_, spellId,
        targetGuid != 0 ? targetGuid : owner_.getTargetGuid());
    const auto* spellEntry = owner_.getSpellNameEntry(spellId);
    const bool autoTargetsEnemy =
        spellId == SPELL_ID_ATTACK ||
        (spellEntry && spellclass::autoAcquiresHostileTarget(
            spellId, spellEntry->attr, spellEntry->attrEx, spellEntry->attrEx2));

    bool deferredNoPower = false;
    if (prerequisite == SpellPrerequisite::Unknown) {
        // No text: nothing the original would refuse with is known here.
        LOG_ERROR("Cast rejected: missing Spell.dbc entry ", spellId);
        return;
    }
    if (prerequisite == SpellPrerequisite::Passive) {
        LOG_DEBUG("Ignoring cast request for passive spell ", spellId);
        return;
    }
    if (prerequisite == SpellPrerequisite::Dead) {
        raiseGlobalStringError(owner_, "SPELL_FAILED_CASTER_DEAD");
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        if (owner_.spellCastFailedCallbackRef()) owner_.spellCastFailedCallbackRef()(spellId);
        return;
    }

    // Attack routes to auto-attack instead of cast (toggles off if already
    // swinging or auto-shooting, otherwise acquires the nearest enemy if needed and starts).
    if (spellId == SPELL_ID_ATTACK) {
        if (restorationActive_) cancelCast();
        if (owner_.hasAutoAttackIntent() || autoRepeatSpellId_ == 75u) {
            const auto now = std::chrono::steady_clock::now();
            const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - autoAttackToggledAt_).count();
            constexpr long kToggleGuardMs = 500;
            if (autoAttackToggledAt_.time_since_epoch().count() != 0 &&
                since < kToggleGuardMs &&
                addons::storedCVarValue("secureAbilityToggle", "1") != "0") {
                return;
            }
            owner_.stopAutoAttack();
            autoAttackToggledAt_ = now;
        } else {
            const uint64_t target = owner_.acquireAttackTarget(targetGuid);
            if (target != 0) {
                owner_.startAutoAttack(target);
                autoAttackToggledAt_ = std::chrono::steady_clock::now();
            }
        }
        return;
    }

    // Auto Shot (75) and wand Shoot (5019) toggle off via CMSG_CANCEL_AUTO_REPEAT_SPELL
    // when pressed again while already active, respecting the secureAbilityToggle guard.
    if ((spellId == 75 || spellId == 5019) && autoRepeatSpellId_ == spellId) {
        if (restorationActive_) cancelCast();
        const auto now = std::chrono::steady_clock::now();
        const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - autoRepeatToggledAt_).count();
        constexpr long kToggleGuardMs = 500;
        if (autoRepeatToggledAt_.time_since_epoch().count() != 0 &&
            since < kToggleGuardMs &&
            addons::storedCVarValue("secureAbilityToggle", "1") != "0") {
            return;
        }
        cancelAutoRepeatSpell();
        autoRepeatToggledAt_ = now;
        return;
    }

    // Client-side spell/ability cooldown refusal: Native TBC 2.4.3 refuses per-spell
    // and per-category cooldown presses here (from action bar clicks, keybinds, stance bar,
    // spellbook, and /cast alike) before power/combo/target checks, playing
    // ERR_ABILITY_COOLDOWN (Attributes & 0x10) or ERR_SPELL_COOLDOWN vocal speech +
    // school SpellFizzle*. Presses during the GCD alone still go out so latency-compensated
    // end-of-GCD presses reach the server (and early presses receive SMSG_CAST_FAILED).
    if (getSpellCooldown(spellId) > 0.0f || isCooldownEventPending(spellId)) {
        const bool isAbility = spellEntry && ((spellEntry->attr & 0x10u) != 0u);
        raiseGlobalStringError(owner_, isAbility ? "ERR_ABILITY_COOLDOWN" : "ERR_SPELL_COOLDOWN");
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        if (owner_.spellCastFailedCallbackRef()) owner_.spellCastFailedCallbackRef()(spellId);
        return;
    }

    switch (prerequisite) {
        case SpellPrerequisite::Ready: break;
        case SpellPrerequisite::FormRefused:
            raiseGlobalStringError(owner_, "SPELL_FAILED_NOT_SHAPESHIFT");
            playSpellFizzle(spellId);
            owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
            return;
        case SpellPrerequisite::Stealth:
            // Sent, and the server answers. Original 2.4.3, Cheap Shot out of
            // stealth: "Must be in Stealth" (SPELL_FAILED_ONLY_SHAPESHIFT with
            // the Stealth form), not ONLY_STEALTHED's "You must be in stealth
            // mode." that a local refusal would have shown.
            break;
        case SpellPrerequisite::NoPower:
            // Auto-target offensive spells (Sinister Strike, Heroic Strike,
            // Raptor Strike, Execute) acquire their enemy target BEFORE power
            // refusal on native 2.4.3 (selecting the enemy and then saying
            // "Not enough rage/mana/energy", or "There is nothing to attack."
            // if none is in front). Non-auto-target spells (Intercept, Fireball)
            // refuse power right here before form/target checks.
            if (autoTargetsEnemy && targetGuid == 0) {
                deferredNoPower = true;
                break;
            }
            [[fallthrough]];
        default: {
            // The client's own refusals, in the same GlobalStrings words the
            // server's would carry.
            const char* name = nullptr;
            switch (prerequisite) {
                case SpellPrerequisite::NoPower:
                    name = noPowerGlobalName(owner_.getSpellData(spellId).powerType); break;
                case SpellPrerequisite::NoComboPoints: name = "SPELL_FAILED_NO_COMBO_POINTS"; break;
                case SpellPrerequisite::Combat: name = "SPELL_FAILED_AFFECTING_COMBAT"; break;
                default: assert(false && "unhandled spell prerequisite"); break;
            }
            if (name)
                raiseGlobalStringError(owner_, name);
            else
                LOG_ERROR("Cast rejected for spell ", spellId, ": GlobalStrings has no line for its resource");
            playSpellFizzle(spellId);
            // A refused cast is a failed one to the interface: native 2.4.3,
            // /cast Intercept with no rage in Battle Stance, fires
            // UI_ERROR_MESSAGE "Not enough rage" then UNIT_SPELLCAST_FAILED.
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
            return;
        }
    }

    // Native 2.4.3 checks equipment requirements (e.g. Backstab dagger, Shoot
    // wand) BEFORE auto-acquiring a hostile target, and acquires the target
    // BEFORE power/form/range checks.
    if (autoTargetsEnemy && targetGuid == 0) {
        if (const auto result = missingEquipment(owner_, spellId)) {
            const auto& entry = owner_.spellNameCacheRef().at(spellId);
            const std::string text = castFailureText(owner_, spellId, *result,
                static_cast<uint32_t>(entry.equippedItemClass), entry.equippedItemSubClassMask);
            if (!text.empty()) owner_.addUIError(text, /*playUiErrorSound=*/false);
            playSpellFizzle(spellId);
            owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
            return;
        }
        if (owner_.acquireAttackTarget(0) == 0) {
            return;
        }
        if (deferredNoPower) {
            const char* name = noPowerGlobalName(owner_.getSpellData(spellId).powerType);
            if (name) raiseGlobalStringError(owner_, name);
            playSpellFizzle(spellId);
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
            return;
        }
    }
    // The form, after power and before the target: native 2.4.3, /cast
    // Intercept in Battle Stance with nothing selected, says "Not enough
    // rage" at 0 rage and "Must be in Berserker Stance" with rage, each with
    // UNIT_SPELLCAST_FAILED, never "You have no target.".
    if (const auto* entry = owner_.getSpellNameEntry(spellId); entry && !formAllows(owner_, *entry) &&
        prerequisite != SpellPrerequisite::Stealth) {
        const std::string text = castFailureText(owner_, spellId, kCastResultOnlyShapeshift, 0, 0);
        if (!text.empty()) owner_.addUIError(text, /*playUiErrorSound=*/false);
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        return;
    }
    // SPELL_ATTR_HELD_ITEM_ONLY (0x200): cast at the main-hand item, which the
    // client picks itself (the shaman weapon imbues). Native 2.4.3 with the
    // hand empty: "Your weapon hand is empty" before any equipment line, playing
    // GAMEABILITYACTIVATE / GAMESPELLACTIVATE (SE:905 / SE:906).
    uint64_t heldItemGuid = 0;
    if (const auto* held = owner_.getSpellNameEntry(spellId); held && (held->attr & 0x200u)) {
        heldItemGuid = owner_.getEquipSlotGuid(static_cast<int>(EquipSlot::MAIN_HAND));
        if (heldItemGuid == 0) {
            playSpellActivateSound(spellId);
            raiseGlobalStringError(owner_, "SPELL_FAILED_MAINHAND_EMPTY");
            owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
            return;
        }
    }
    // Equipment and then tools are refused here, before anything the server
    // would check first. See missingEquipment and firstMissingTool. Native
    // follows the error line with UNIT_SPELLCAST_FAILED ("Requires Earth
    // Totem", Strength of Earth Totem without the totem).
    if (const auto result = missingEquipment(owner_, spellId)) {
        const auto& entry = owner_.spellNameCacheRef().at(spellId);
        const std::string text = castFailureText(owner_, spellId, *result,
            static_cast<uint32_t>(entry.equippedItemClass), entry.equippedItemSubClassMask);
        if (!text.empty()) owner_.addUIError(text, /*playUiErrorSound=*/false);
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        return;
    }
    if (const auto missing = firstMissingTool(owner_, spellId)) {
        const std::string text = castFailureText(owner_, spellId, missing->first, missing->second, 0);
        if (!text.empty()) owner_.addUIError(text, /*playUiErrorSound=*/false);
        playSpellFizzle(spellId);
        // 2.4.3 Transmute: Arcanite without a Philosopher's Stone: the error,
        // then UNIT_SPELLCAST_FAILED, and nothing sent.
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        return;
    }
    if (const auto missingReagent = firstMissingReagent(owner_, spellId)) {
        const std::string text = castFailureText(owner_, spellId, kCastResultReagents, *missingReagent, 0);
        if (!text.empty()) owner_.addUIError(text, /*playUiErrorSound=*/false);
        playSpellFizzle(spellId);
        // Native 2.4.3 (pair 13): Prayer of Fortitude Rank 1 without a Holy
        // Candle refuses before arming SpellIsTargeting or sending the cast.
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        return;
    }

    // Food and water are server auras, but using any action interrupts them.
    // Cancel the aura and stand first, then allow the requested action to proceed.
    if (restorationActive_) cancelCast();

    // Action bars restored from the server can still hold a rank that a higher rank
    // has since superseded. The server drops casts of superseded ranks without
    // sending any error, so swap in the highest rank we actually know.
    spellId = resolveHighestKnownRank(spellId);

    // Fishing places a bobber in front of the caster using the facing the server has
    // on record. The client only sends MSG_MOVE_SET_FACING when the aim changes by >3°
    // (throttled to 10 Hz), so a small final aim adjustment before pressing cast may not
    // have reached the server - leaving it with a slightly stale facing that drops the
    // bobber off to the side or on land ("Face open water"). Push the exact current
    // facing right before the cast so the bobber lands where the player is aiming.
    if (spellclass::isFishingCast(spellId) && owner_.getSocket()) {
        // Snap the character to face where the camera is looking, then push that facing to
        // the server, so the bobber lands in front of the player's view. Standing still the
        // character yaw doesn't follow the free-look camera, so without this the bobber
        // dropped toward a stale heading (off to the side / on land → "Face open water").
        const float canonO = owner_.faceCameraDirection();
        owner_.setOrientation(canonO);
        owner_.sendMovement(Opcode::MSG_MOVE_SET_FACING);
    }

    // Profession spells (Cooking, First Aid, Alchemy, ...) open the crafting
    // window client-side instead of being sent as casts - matching the real
    // client, where these spells just open the tradeskill UI.
    if (uint32_t craftSkillLine = tradeskillOpenerSkillLine(spellId)) {
        // At warning, with the three refusals above it, so one press says which
        // of the four things happened.
        LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                    ") opens the trade skill window for skill line ", craftSkillLine);
        openCraftingWindow(craftSkillLine, spellId);
        return;
    }

    // Pressing the companion you already have out puts it away. A companion has
    // no aura, so there is nothing in the buff bar to right-click and this is
    // the only way to send one back - without it the button could only ever
    // summon, which is why pressing it again just produced the same critter.
    if (spellId != 0 && spellId == owner_.getActiveCritterSpellId() &&
        owner_.getActiveCritterGuid() != 0) {
        owner_.dismissCritter();
        return;
    }

    // Casting any spell while mounted → dismount first, then cast (retail
    // behavior: the mount is a cancellable aura that a cast removes). Exception:
    // while actively flying (airborne on a flying mount) retail blocks the cast
    // entirely rather than dropping the player out of the sky, so bail there.
    // dismount() clears the local mount state synchronously, so control falls
    // through and the cast is sent from the ground in the same action.
    if (owner_.isMounted()) {
        if (owner_.isPlayerFlying()) {
            // Auto Dismount in Flight, which the player is asked about and
            // which was decided for them: casting while airborne was always
            // refused, so the switch moved and nothing followed it.
            //
            // Refusing is the default and stays the default - it is the
            // sensible one, since the alternative is falling - but with the
            // setting on this dismounts and lets the cast go, which is what
            // the option is for and what the real client does with it.
            if (addons::storedCVarValue("autoDismountFlying", "0") == "0") {
                owner_.addUIError("You can't do that while flying.", /*playUiErrorSound=*/false);
                playSpellFizzle(spellId);
                return;
            }
            owner_.dismount();
        }
        // Pressing the mount you are already riding dismounts you and stops
        // there. Falling through to the cast would put the player straight back
        // on the same mount, so the button appeared to do nothing.
        //
        // Asked of the player's own auras as well as of mountAuraSpellId_. The
        // latter is what the client worked out when the mount appeared, and it
        // is only as good as what it had to go on: with no cast of the player's
        // own to point at - logging in already mounted, or an aura the server
        // applied - the scan behind it keeps whichever indefinite aura it saw
        // last, which is as easily a racial or a tracking buff. The mount you
        // are on is carrying its own aura, and no other mount's, so that is the
        // question with an answer.
        const bool ridingThisMount =
            spellId != 0 && (spellId == owner_.getMountAuraSpellId() ||
                             owner_.playerCarriesAura(spellId));
        owner_.dismount();
        if (ridingThisMount) {
            LOG_INFO("Dismount via mount action: spell=", spellId);
            return;
        }
    }

    if (casting_) {
        // Spell queue: if we're within 400ms of the cast completing (and not channeling),
        // store the spell so it fires automatically when the cast finishes.
        if (!castIsChannel_ && castTimeRemaining_ > 0.0f && castTimeRemaining_ <= 0.4f) {
            queuedSpellId_     = spellId;
            queuedSpellTarget_ = targetGuid != 0 ? targetGuid : owner_.getTargetGuid();
            LOG_INFO("Spell queue: queued spellId=", spellId, " (", castTimeRemaining_ * 1000.0f,
                     "ms remaining)");
        } else if (craftQueueSpellId_ == spellId) {
            // Outside that window the press is dropped, which for a craft is
            // the whole action gone with nothing said - and a bandage is a
            // three second cast, so this is the easy one to hit.
            LOG_WARNING("Craft: spell ", spellId, " not sent - a cast is already "
                        "running with ", castTimeRemaining_, "s left");
        }
        return;
    }

    // A spell with a cast time cannot be started while moving, and the answer
    // is to refuse it - not to stop the player.
    //
    // This used to clear the movement flags and send MSG_MOVE_STOP so the
    // server would accept the cast, on the reading that a server rejecting a
    // cast-time spell while moving was an obstacle. It is the rule: Spell::
    // CheckCast answers SPELL_FAILED_MOVING for a cast-time spell from a moving
    // player, and a mount aura carries AURA_INTERRUPT_FLAG_NOT_SEATED so it is
    // refused as well. Stopping the player first meant a mount key pressed at a
    // run halted them and mounted them, which no real client does - reported
    // from play as being able to mount while running.
    //
    // Instant spells are unaffected, which is what keeps casting on the move
    // working for everything that should.
    // Named rather than 0x0F, which is the same four bits and says nothing
    // about which.
    constexpr uint32_t kHorizontalMove =
        static_cast<uint32_t>(MovementFlags::FORWARD) |
        static_cast<uint32_t>(MovementFlags::BACKWARD) |
        static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
        static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT);
    const uint32_t moveFlags = owner_.movementInfoRef().flags;
    const bool isMoving = (moveFlags & kHorizontalMove) != 0;
    if (isMoving && owner_.getSpellData(spellId).castTimeMs > 0) {
        // Logged with the flags that decided it.
        //
        // The server answers SPELL_FAILED_MOVING in the same words, so a player
        // who is standing still and told they are moving cannot tell which of
        // the two said it. This line names the refusal as ours and prints the
        // bits behind it: a flag still set with no key held is a stop that was
        // never sent, and the log says which direction it was.
        LOG_WARNING("Cast refused as moving: spell ", spellId,
                    " castTime ", owner_.getSpellData(spellId).castTimeMs, "ms",
                    " flags=0x", std::hex, moveFlags, std::dec,
                    (moveFlags & static_cast<uint32_t>(MovementFlags::FORWARD)      ? " FORWARD" : ""),
                    (moveFlags & static_cast<uint32_t>(MovementFlags::BACKWARD)     ? " BACKWARD" : ""),
                    (moveFlags & static_cast<uint32_t>(MovementFlags::STRAFE_LEFT)  ? " STRAFE_LEFT" : ""),
                    (moveFlags & static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) ? " STRAFE_RIGHT" : ""));
        raiseGlobalStringError(owner_, "SPELL_FAILED_MOVING");
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        return;
    }

    // Outdoors only (Spell.dbc Attributes 0x8000) is refused here, after the
    // moving check, wherever IsIndoors() is 1. Native 2.4.3 in Black Temple's
    // Sanctuary of Shadows and Den of Mortal Delights: Brown Horse says "You
    // can't mount here." (SPELL_FAILED_NO_MOUNTS_ALLOWED: the spell applies
    // aura 78, Mounted), Fishing Chair and Picnic "Can only use outside"
    // (SPELL_FAILED_ONLY_OUTDOORS); running, the mount says "Can't do that
    // while moving" first. IsUsableSpell stays 1 indoors. The server let the
    // mount through there, so this is the only refusal there is.
    if (const auto* entry = owner_.getSpellNameEntry(spellId);
        entry && (entry->attr & kAttrOnlyOutdoors) && owner_.services().renderer &&
        owner_.services().renderer->isPlayerIndoorRules()) {
        const bool mounts = std::find(std::begin(entry->effectAuraIds), std::end(entry->effectAuraIds),
                                      kAuraMounted) != std::end(entry->effectAuraIds);
        LOG_INFO("Cast refused indoors: spell ", spellId, mounts ? " (mount)" : "");
        raiseGlobalStringError(owner_, mounts ? "SPELL_FAILED_NO_MOUNTS_ALLOWED" : "SPELL_FAILED_ONLY_OUTDOORS");
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        return;
    }

    // Remembered so that, if this cast turns out to be what mounted the player,
    // the mount aura can be identified exactly rather than guessed at.
    if (!owner_.isMounted()) lastGroundCastSpellId_ = spellId;

    const bool fishingCast = spellclass::isFishingCast(spellId);
    uint64_t target = targetGuid != 0 ? targetGuid : owner_.getTargetGuid();
    // A spell cast at a place carries the place and nothing else: native
    // 2.4.3 sends Blizzard with the Target Dummy selected as mask 0x40 alone
    // (the server's SMSG_SPELL_GO echoes flags 0x40, no unit).
    if (destination) target = 0;
    // Self-targeted spells (hearthstone, shouts, self-buffs) always land on the
    // caster, so they must not carry the current target along.
    const bool selfCast = (spellId == SPELL_ID_HEARTHSTONE) || isSelfCastSpell(spellId);
    if (selfCast || fishingCast) target = 0;

    // Spells cast at an item - Disenchant, Prospecting, Milling, the enchant
    // formulas - carry TARGET_FLAG_ITEM in Spell.dbc's Targets. Sending one with
    // no item in SpellCastTargets is what made the server answer "can't be
    // disenchanted": it evaluated the question against nothing. Arm the same
    // item-picking cursor an enchanting scroll uses and send the cast once the
    // player chooses.
    // A spell cast at a place (Spell.dbc Targets & TARGET_FLAG_DEST_LOCATION:
    // Blizzard, Flamestrike, Rain of Fire, Hurricane, Mass Dispel) arms the
    // ground target; the click casts it here again with the floor point.
    // Native 2.4.3 refuses Volley without a ranged weapon before arming
    // ("Must have a Ranged Weapon equipped", missingEquipment above); a
    // self-centred area such as Consecration (Targets 0) casts at once.
    constexpr uint32_t kSpellTargetFlagDestLocation = 0x40;
    if (!destination && heldItemGuid == 0 &&
        (getSpellTargetFlags(spellId) & kSpellTargetFlagDestLocation) != 0) {
        owner_.beginGroundTarget(spellId);
        return;
    }

    constexpr uint32_t kSpellTargetFlagItem = 0x10;
    if (heldItemGuid == 0 && (getSpellTargetFlags(spellId) & kSpellTargetFlagItem) != 0) {
        if (owner_.isAwaitingItemTarget()) {
            return;
        }
        owner_.beginSpellItemTargeting(spellId, getSpellName(spellId));
        return;
    }

    // A spell aimed at a game object (implicit target TARGET_GAMEOBJECT 23, or
    // TARGET_LOCKED 26: an object or a locked item), with no object named:
    // build 8606 arms the targeting cursor ("Cast" over a lock in reach,
    // "UnableCast" elsewhere) and casts at the object or bag item clicked
    // next; a click on the ground leaves it armed, Escape puts it down.
    // Original 2.4.3 (pair 22): /cast Pick Lock, click a Practice Lockbox,
    // cast bar "Pick Lock", loot. The cast went out here with no target and
    // the server answered "Invalid target".
    constexpr uint32_t kTargetGameObject = 23, kTargetLocked = 26;
    const uint32_t implicitA = getSpellImplicitTargetA(spellId);
    if (heldItemGuid == 0 && (implicitA == kTargetGameObject || implicitA == kTargetLocked)) {
        const auto named = targetGuid != 0 ? owner_.getEntityManager().getEntity(targetGuid) : nullptr;
        if (!named || named->getType() != ObjectType::GAMEOBJECT) {
            owner_.beginSpellLockTargeting(spellId, getSpellName(spellId));
            LOG_INFO("Spell ", spellId, " waits for a game object or item target");
            return;
        }
    }

    // A spell aimed at one unit goes to the unit named for it (the self-cast
    // modifier's "player", a unit frame's unit, [target=...], the unit picked
    // with the targeting cursor) when one is named, else to the current
    // target, if that unit can take it. A named unit that cannot is not
    // swapped for the target: Alt+Smite with the Defias Thug selected says
    // "Invalid target". Otherwise native 2.4.3 (pair 13, autoSelfCast "0",
    // its default):
    //   - an enemy spell says "You have no target." with nothing selected and
    //     "Invalid target" with a friend or the caster selected (Smite,
    //     Shadow Word: Pain, Shadowfiend), named unit or not;
    //   - anything else arms the targeting cursor (SpellIsTargeting): Arcane
    //     Intellect, Flash Heal, Power Word: Shield, Dispel Magic, Resurrection
    //     at nothing, at a hostile target, and Power Word: Shield / Greater
    //     Blessing of Might at a friendly player outside the party.
    //   - with autoSelfCast "1", when no unit was named and no friendly unit
    //     is selected, a spell the caster can take goes to the caster instead;
    //     when a friendly unit outside the party is selected, group-only
    //     spells (Power Word: Shield, Greater Blessing of Might) still arm the
    //     targeting cursor rather than self-casting.
    if (const auto aim = spellclass::unitAim(implicitA, getSpellTargetFlags(spellId));
        aim != spellclass::UnitAim::None && !selfCast && !fishingCast && !destination && heldItemGuid == 0) {
        const uint64_t current = owner_.getTargetGuid();
        const uint64_t asked = targetGuid != 0 ? targetGuid : current;
        uint64_t chosen = unitTakesAim(asked, aim) ? asked : 0;
        if (chosen == 0) {
            playSpellActivateSound(spellId);
        }
        if (chosen == 0 && aim == spellclass::UnitAim::Enemy) {
            if (owner_.pendingUnitTargetSpell() != 0) owner_.cancelUnitTargeting(false);
            raiseGlobalStringError(owner_, current == 0 ? "ERR_GENERIC_NO_TARGET" : "SPELL_FAILED_BAD_TARGETS");
            playSpellFizzle(spellId);
            owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
            LOG_INFO("Cast refused: spell ", spellId, " needs an enemy; target 0x", std::hex, current, std::dec);
            return;
        }
        const auto isFriendlyUnit = [&](uint64_t guid) {
            if (guid == 0) return false;
            if (guid == owner_.getPlayerGuid()) return true;
            const auto entity = owner_.getEntityManager().getEntity(guid);
            if (!entity || !entity->isUnit()) return false;
            const auto& u = static_cast<const Unit&>(*entity);
            return !u.isHostile() && owner_.unitReactionToPlayer(u) >= 5;
        };
        if (chosen == 0 && targetGuid == 0 && owner_.isAutoSelfCast() &&
            !isFriendlyUnit(current) && unitTakesAim(owner_.getPlayerGuid(), aim)) {
            chosen = owner_.getPlayerGuid();
        }
        if (chosen == 0) {
            owner_.beginSpellUnitTargeting(spellId, getSpellName(spellId));
            LOG_INFO("Spell ", spellId, " waits for a unit (targeting cursor)");
            return;
        }
        target = chosen;
    }
    if (owner_.pendingUnitTargetSpell() != 0) owner_.cancelUnitTargeting(false);

    // Track whether a spell-specific block already handled facing so the generic
    // facing block below doesn't send redundant SET_FACING packets.
    //
    // A spell that lands on you never turns you. Facing is worked out from the
    // vector between you and your target, and when the target is you that
    // vector is the gap between the position this client has moved you to and
    // the one the server last confirmed - which, while running, points
    // backwards along your own path. An instant self-cast on auto-run
    // therefore spun the character a half-turn and sent them back the way they
    // came. The gap clears the length check whenever you are moving at all,
    // which is why it only happened in motion.
    //
    // selfCast above catches the spells that are self-targeted by nature;
    // this catches aiming a friendly spell at yourself, where the target guid
    // is your own and every facing block below would otherwise use it.
    bool facingHandled = (target != 0 && target == owner_.getPlayerGuid());

    // The original refuses a cast at a unit out of the spell's range itself,
    // before sending anything: "Out of range." (Sinister Strike at a boar
    // 26.67 yards from its centre with Onyxia's reach, Blind at 36.14) or
    // "Target too close" (Throw inside melee reach), with UNIT_SPELLCAST_FAILED
    // and no UNIT_SPELLCAST_SENT. The range is IsSpellInRange's, which takes
    // both units' combat reach, so Sinister Strike reaches Onyxia from 26.23
    // yards. Equipment is refused first (Throw with a broken knife: "Must have
    // a Thrown equipped" at any distance).
    if (target != 0 && target != owner_.getPlayerGuid()) {
        const auto range = owner_.unitSpellRange(spellId, target);
        if (range && *range != spellclass::SpellRangeCheck::InRange) {
            raiseGlobalStringError(owner_, *range == spellclass::SpellRangeCheck::TooClose
                                               ? "SPELL_FAILED_TOO_CLOSE" : "ERR_SPELL_OUT_OF_RANGE");
            // On Native TBC 2.4.3, Auto Shot (75) and wand Shoot (5019) still send
            // CMSG_CAST_SPELL and arm auto-repeat when pressed outside firing range
            // (so the enemy selection circle pulses and walking into range shoots
            // automatically; CMaNGOS Spell.cpp:3297 "always cast autorepeat dummy").
            if (spellId != 75 && spellId != 5019) {
                playSpellFizzle(spellId);
                owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
                return;
            }
        }
    }

    owner_.loadSpellNameCache();
    const auto cachedSpell = owner_.spellNameCacheRef().find(spellId);
    constexpr uint32_t kSpellEffectCharge = 96u;
    constexpr uint32_t kSpellEffectChargeDest = 149u;
    bool isChargeSpell = (spellId == 100 || spellId == 6178 || spellId == 11578 ||
                          spellId == 20252 || spellId == 20616 || spellId == 20617 ||
                          spellId == 3411 || spellId == 16979);
    if (cachedSpell != owner_.spellNameCacheRef().end()) {
        for (uint32_t eff : cachedSpell->second.effectIds) {
            if (eff == kSpellEffectCharge || eff == kSpellEffectChargeDest) {
                isChargeSpell = true;
                break;
            }
        }
    }

    // Warrior Charge (ranks 1-3): opener combat + attackable unit validation.
    // Movement itself comes from the authoritative server SMSG_MONSTER_MOVE spline
    // once the cast succeeds, never a speculative pre-cast client dash.
    if (spellId == 100 || spellId == 6178 || spellId == 11578) {
        if (owner_.isInCombat()) {
            raiseGlobalStringError(owner_, "SPELL_FAILED_AFFECTING_COMBAT");
            return;
        }
        if (target == 0) {
            raiseGlobalStringError(owner_, "ERR_GENERIC_NO_TARGET");
            return;
        }
        auto entity = owner_.getEntityManager().getEntity(target);
        if (!entity) {
            raiseGlobalStringError(owner_, "ERR_GENERIC_NO_TARGET");
            return;
        }
        auto unit = std::dynamic_pointer_cast<Unit>(entity);
        const ObjectType targetType = entity->getType();
        if (!unit || (targetType != ObjectType::UNIT && targetType != ObjectType::PLAYER)) {
            raiseGlobalStringError(owner_, "ERR_INVALID_ATTACK_TARGET");
            return;
        }
        if (unit->getHealth() == 0) {
            raiseGlobalStringError(owner_, "ERR_INVALID_ATTACK_TARGET");
            return;
        }
        if (targetType == ObjectType::UNIT) {
            constexpr uint32_t kBlockedChargeFlags =
                UNIT_FLAG_NON_ATTACKABLE |
                UNIT_FLAG_IMMUNE_TO_PC |
                UNIT_FLAG_NOT_SELECTABLE;
            const bool hostileOrAggressive =
                unit->isHostile() || owner_.isAggressiveTowardPlayer(target);
            const bool clearlyFriendly = unit->isInteractable() && !hostileOrAggressive;
            if (clearlyFriendly || (unit->getUnitFlags() & kBlockedChargeFlags) != 0) {
                raiseGlobalStringError(owner_, "ERR_INVALID_ATTACK_TARGET");
                return;
            }
        }
    }

    // Instant melee abilities: facing. Melee is decided by the spell's own range,
    // not by its school: physical abilities cast at range - Steady Shot, Taunt,
    // Deadly Throw - carry a 30-35 yard range. Their range was checked above.
    if (!facingHandled) {
        const bool isMeleeAbility = spellclass::isMeleeRange(getSpellMaxRange(spellId));
        if (isMeleeAbility && target != 0) {
            auto entity = owner_.getEntityManager().getEntity(target);
            if (entity) {
                float dx = entity->getX() - owner_.movementInfoRef().x;
                float dy = entity->getY() - owner_.movementInfoRef().y;
                if (owner_.isAutoFaceTarget()) owner_.faceCanonicalYaw(std::atan2(-dy, dx));
                facingHandled = true;
            }
        }
    }

    // Face the target before casting any targeted spell (server checks facing arc).
    // Only send if a spell-specific block above didn't already handle facing,
    // to avoid redundant SET_FACING packets that waste bandwidth.
    //
    // Only with the Combat page's debug setting on, here and for melee above:
    // the original client never turns the player to cast, and a target behind
    // them is refused as not in front.
    if (!facingHandled && target != 0 && owner_.isAutoFaceTarget()) {
        auto entity = owner_.getEntityManager().getEntity(target);
        if (entity) {
            float dx = entity->getX() - owner_.movementInfoRef().x;
            float dy = entity->getY() - owner_.movementInfoRef().y;
            float lenSq = dx * dx + dy * dy;
            if (lenSq > 0.01f) {
                owner_.faceCanonicalYaw(std::atan2(-dy, dx));
            }
        }
    }
    // Heartbeat ensures the server has the updated orientation before the cast packet.
    // Native 2.4.3 sends no extra movement packet before Charge/Intercept casts;
    // emitting one while running stamps a conflicting FORWARD sample right as the
    // server starts its Charge spline.
    if ((target != 0 || fishingCast) && (!isChargeSpell || owner_.isAutoFaceTarget())) {
        owner_.sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }

    // A spell that needs an enemy, with nothing selected, is refused here - it
    // is not sent at whatever the packet would make of an empty target.
    //
    // An empty SpellCastTargets is TARGET_FLAG_SELF, and the server reads that
    // as "the caster is the target": it fills the unit target in with the
    // caster and casts the spell on them. So a hunter with no target who
    // pressed a shot shot themselves, and kept doing it until they died.
    //
    // selfCast and fishingCast clear the target deliberately and are the cases
    // TARGET_FLAG_SELF is actually for, so they are not caught by this; a
    // friendly spell has already fallen back to the caster above when the
    // player has auto self-cast on, and is left to the server when they do not.
    if (target == 0 && !selfCast && !fishingCast &&
        spellclass::requiresHostileTarget(getSpellImplicitTargetA(spellId))) {
        // Native 2.4.3 (Soul Fire): the line, then UNIT_SPELLCAST_FAILED.
        raiseGlobalStringError(owner_, "ERR_GENERIC_NO_TARGET");
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        LOG_WARNING("Cast refused: spell ", spellId,
                    " needs a hostile target and nothing is selected - sending it"
                    " with an empty target would have aimed it at the caster");
        return;
    }

    // A destination beyond the spell's reach. Native 2.4.3, Blizzard clicked
    // on the ground 40 yards away: UNIT_SPELLCAST_SENT, "Out of range."
    // (ERR_SPELL_OUT_OF_RANGE, with the full stop the server's
    // SPELL_FAILED_OUT_OF_RANGE line lacks), UNIT_SPELLCAST_FAILED, and the
    // ground target is put down.
    if (destination && !owner_.groundDestinationInRange(GameHandler::GroundTarget{spellId, false}, *destination)) {
        LOG_INFO("Ground cast refused: spell ", spellId, " destination out of range");
        owner_.fireAddonEvent("UNIT_SPELLCAST_SENT",
            {"player", owner_.getSpellName(spellId), owner_.getSpellRank(spellId), ""});
        raiseGlobalStringError(owner_, "ERR_SPELL_OUT_OF_RANGE");
        playSpellFizzle(spellId);
        owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", spellId));
        return;
    }

    // Auto-unshift (CVar "autoUnshift", default "1" in TBC 2.4.3): if the spell
    // cannot be cast in the current form (StancesNot or NOT_SHAPESHIFT) but can
    // be cast unshifted and the form is cancellable, cancel the form's aura
    // immediately before sending CMSG_CAST_SPELL (after target/range/moving checks
    // pass so arming a targeting cursor or failing range never drops form early).
    if (const auto* entry = owner_.getSpellNameEntry(spellId); entry && autoUnshiftFor(owner_, *entry)) {
        LOG_INFO("Spell ", spellId, " auto-unshifts form ", static_cast<int>(owner_.getShapeshiftFormId()), " before cast");
        cancelShapeshiftForm();
    }

    // Never 0: the server's own casts, such as each Auto Shot after the
    // first, are refused with castCount 0, and no press of ours may look like
    // one of them.
    if (++castCount_ == 0) ++castCount_;
    // TBC SpellCastTargets for a place: mask 0x40 and the server-order x, y, z
    // (CMaNGOS SpellCastTargets::read; no transport guid before WotLK).
    auto* parsers = owner_.getPacketParsers();
    auto packet = destination
        ? (assert(parsers),
           parsers->buildCastSpellAtDestination(spellId, castCount_,
                                                core::coords::canonicalToServer(*destination)))
        : heldItemGuid != 0
        ? (parsers ? parsers->buildCastSpellOnItem(spellId, heldItemGuid, castCount_)
                   : CastSpellPacket::buildItemTarget(spellId, heldItemGuid, castCount_))
        : parsers ? parsers->buildCastSpell(spellId, target, castCount_)
                  : CastSpellPacket::build(spellId, target, castCount_);
    LOG_DEBUG("CMSG_CAST_SPELL: spellId=", spellId, " target=0x", std::hex, target, std::dec,
              " castCount=", static_cast<int>(castCount_), " packetSize=", packet.getSize());
    owner_.getSocket()->send(packet);
    if (destination)
        LOG_INFO("Casting spell: ", spellId, " at canonical (", destination->x, ", ",
                 destination->y, ", ", destination->z, ")");
    else
        LOG_INFO("Casting spell: ", spellId, " on 0x", std::hex, target, std::dec);
    pendingCastSpellId_ = spellId;

    // Spell.dbc marks abilities that enable melee auto-attack immediately on cast
    // (SPELL_ATTR_EX_INITIATES_COMBAT_ENABLES_AUTO_ATTACK or ON_NEXT_SWING).
    // Spells with SPELL_ATTR_EX2_INITIATE_COMBAT_POST_CAST (Cheap Shot, Shiv,
    // Judgement, Ambush, Garrote, Backstab, Mutilate, Pounce, Ravage, Shred)
    // defer auto-attack start to handleSpellGo so a failed cast does not swing
    // or break Stealth. Harmful spells without these flags (or with
    // SPELL_ATTR_CANCELS_AUTO_ATTACK_COMBAT) must not start weapon swings.
    owner_.loadSpellNameCache();
    const auto attackSpell = owner_.spellNameCacheRef().find(spellId);
    if (attackSpell != owner_.spellNameCacheRef().end() &&
        spellclass::initiatesMeleeAutoAttackOnCast(
            attackSpell->second.attr, attackSpell->second.attrEx, attackSpell->second.attrEx2) &&
        target != 0 && target != owner_.getPlayerGuid() &&
        (!owner_.hasAutoAttackIntent() ||
         owner_.getCombatHandler()->getAutoAttackTargetGuid() != target)) {
        owner_.startAutoAttack(target);
    }

    // Auto Shot and the wand's Shoot keep going once started, and the action
    // button flashes for as long as they do. Only once the cast is sent: a
    // press refused above never reaches the server, so nothing would stop it.
    // Pressing the button again while active toggles it off above via
    // CMSG_CANCEL_AUTO_REPEAT_SPELL (unless guarded by secureAbilityToggle);
    // server-initiated stops arrive via SMSG_CANCEL_AUTO_REPEAT.
    constexpr uint32_t kAutoShot = 75, kShoot = 5019;
    if ((spellId == kAutoShot || spellId == kShoot) && autoRepeatSpellId_ != spellId) {
        autoRepeatSpellId_ = spellId;
        autoRepeatCastCount_ = castCount_;
        autoRepeatToggledAt_ = std::chrono::steady_clock::now();
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("START_AUTOREPEAT_SPELL", {});
        }
    }

    if (craftQueueAnnounce_ && spellId == craftQueueSpellId_) {
        craftQueueAnnounce_ = false;
        owner_.fireAddonEvent("UPDATE_TRADESKILL_RECAST", {});
    }
    // Fire UNIT_SPELLCAST_SENT for cast bar addons
    if (owner_.addonEventCallbackRef()) {
        std::string targetName;
        if (target != 0) targetName = owner_.lookupName(target);
        // 2.4.3: unit, spell name, rank, target name - "player", "Sprint",
        // "Rank 3", "" for a cast at no one (pair 2).
        if (isActiveExpansion("tbc"))
            owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SENT",
                {"player", owner_.getSpellName(spellId), owner_.getSpellRank(spellId), targetName});
        else
            owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SENT", {"player", targetName, std::to_string(spellId)});
    }

    // Optimistically start GCD immediately on cast. Nothing else announces this
    // GCD, so without these the buttons are not asked again and the sweep for
    // a spell with no cooldown of its own never draws.
    owner_.loadSpellNameCache();
    const auto spellInfo = owner_.spellNameCacheRef().find(spellId);
    const bool nextSwing = spellInfo != owner_.spellNameCacheRef().end() &&
                           isOnNextSwingSpell(spellInfo->second.attr);
    // Spell.dbc StartRecoveryCategory 133 is the global cooldown and
    // StartRecoveryTime its length: 1 s for rogue abilities, 1.5 s for
    // Fireball. Stealth, Vanish and Attack start none (native 2.4.3 sweeps
    // Sinister Strike's GCD over Eviscerate but not over Stealth or Vanish).
    constexpr uint32_t kGlobalCooldownCategory = 133;
    const bool startsGcd = spellInfo != owner_.spellNameCacheRef().end() &&
                           spellInfo->second.startRecoveryCategory == kGlobalCooldownCategory &&
                           spellInfo->second.startRecoveryMs > 0;
    if (!nextSwing && startsGcd && !isGCDActive()) {
        gcdTotal_ = spellInfo->second.startRecoveryMs / 1000.0f;
        gcdStartedAt_ = std::chrono::steady_clock::now();
        optimisticGcdSpellId_ = spellId;
        optimisticGcdCastCount_ = castCount_;
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
            owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
        }
    }
}

void SpellHandler::cancelCast() {
    if (restorationActive_) {
        const uint32_t auraSpell = restorationSpellId_;
        cancelAura(auraSpell);
        owner_.setStandState(0);
        stopRestorationPresentation();
        queuedSpellId_ = 0;
        queuedSpellTarget_ = 0;
        LOG_INFO("Cancelled restoration aura: spellId=", auraSpell);
        return;
    }
    clearPendingCast();
    if (!casting_) return;
    // GameObject interaction cast is client-side timing only.
    if (owner_.pendingGameObjectInteractGuidRef() == 0 &&
        owner_.getState() == WorldState::IN_WORLD && owner_.getSocket() &&
        currentCastSpellId_ != 0) {
        auto packet = castIsChannel_
            ? CancelChannellingPacket::build(currentCastSpellId_)
            : CancelCastPacket::build(currentCastSpellId_, castCount_);
        owner_.getSocket()->send(packet);
    }
    owner_.pendingGameObjectInteractGuidRef() = 0;
    owner_.lastInteractedGoGuidRef() = 0;
    const uint32_t cancelledSpellId = currentCastSpellId_;
    casting_ = false;
    castIsChannel_ = false;
    currentCastSpellId_ = 0;
    clearPendingCast();
    castTimeRemaining_ = 0.0f;
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
    queuedSpellId_ = 0;
    queuedSpellTarget_ = 0;
    // Original 2.4.3 (pair 8): a jump during Hearthstone fires
    // UNIT_SPELLCAST_STOP "player", "Hearthstone", "" at once.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("UNIT_SPELLCAST_STOP", spellcastArgs("player", cancelledSpellId));
    // Remove lingering precast visual effects
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem())
            svs->cancelPrecastVisuals(owner_.resolveUnitRenderInstance(owner_.getPlayerGuid()));
    }
}

void SpellHandler::startCraftQueue(uint32_t spellId, int count) {
    // castSpell() dismounts a ground mount and then casts, so crafting while
    // mounted just works. But while airborne on a flying mount it blocks the
    // cast - guard that here too so we don't populate the queue with a cast
    // that will never fire (which would freeze the crafting UI on
    // "Crafting... N remaining").
    //
    // The same setting as the cast itself: with Auto Dismount in Flight on the
    // cast does fire, so refusing to queue it here would leave crafting the one
    // thing still blocked in the air.
    if (owner_.isMounted() && owner_.isPlayerFlying() &&
        addons::storedCVarValue("autoDismountFlying", "0") == "0") {
        owner_.addUIError("You can't do that while flying.", /*playUiErrorSound=*/false);
        return;
    }
    craftQueueSpellId_ = spellId;
    craftQueueRemaining_ = count;
    // 2.4.3 announces the count as the first cast goes out:
    // UPDATE_TRADESKILL_RECAST, then UNIT_SPELLCAST_SENT. A cast refused on
    // the client (a missing Philosopher's Stone) announces nothing.
    craftQueueAnnounce_ = true;
    // castSpell has several silent refusals - already casting, a cast-time
    // spell while moving, a mount - and each of them leaves the queue set with
    // nothing sent, which reads as the Create button doing nothing.
    LOG_WARNING("Craft: queued spell ", spellId, " x", count, ", casting now");
    castSpell(spellId, 0);
    if (craftQueueAnnounce_) {
        craftQueueAnnounce_ = false;
        cancelCraftQueue();
    }
}

void SpellHandler::cancelCraftQueue() {
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
}

void SpellHandler::cancelAutoRepeatSpell() {
    autoRepeatStunTracker_.clear();
    if (autoRepeatSpellId_ == 0) return;
    const uint32_t stoppedSpell = autoRepeatSpellId_;
    autoRepeatSpellId_ = 0;
    if (owner_.isInWorld() && owner_.getSocket()) {
        owner_.getSocket()->send(CancelAutoRepeatSpellPacket::build());
    }
    if (owner_.spellCastAnimCallbackRef()) {
        owner_.spellCastAnimCallbackRef()(owner_.getPlayerGuid(), SpellAnimPhase::STOP, stoppedSpell);
    }
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("STOP_AUTOREPEAT_SPELL", {});
    }
}

uint32_t SpellHandler::getStunSuspendedAutoRepeatSpellId() const {
    return autoRepeatStunTracker_.activeSuspendedSpellId(owner_.getTargetGuid());
}

void SpellHandler::onServerCancelAutoRepeat(uint32_t stoppedSpell) {
    autoRepeatStunTracker_.onServerCancel(stoppedSpell, owner_.getTargetGuid());
}

void SpellHandler::onPlayerStunChanged(bool nowStunned) {
    uint64_t resumeTarget = 0;
    const uint32_t resumeSpell = autoRepeatStunTracker_.onStunChanged(
        nowStunned, owner_.getTargetGuid(), resumeTarget);
    if (resumeSpell != 0 && resumeTarget != 0 &&
        owner_.isInWorld() && !owner_.isPlayerDead() && !owner_.isPlayerGhost() &&
        !owner_.isMounted() && !casting_ && autoRepeatSpellId_ == 0) {
        auto target = owner_.getEntityManager().getEntity(resumeTarget);
        if (target && target->isUnit()) {
            const auto unit = std::static_pointer_cast<Unit>(target);
            const bool alive = !(unit->getHealth() == 0 && unit->getMaxHealth() > 0);
            if (alive && owner_.canPlayerAttackUnit(*unit)) {
                LOG_DEBUG("Resuming auto-repeat spell ", resumeSpell,
                          " after stun on target 0x", std::hex, resumeTarget, std::dec);
                castSpell(resumeSpell, resumeTarget);
            }
        }
    }
}

void SpellHandler::onTargetChanged(uint64_t newTargetGuid) {
    autoRepeatStunTracker_.onTargetChanged(newTargetGuid);
}

void SpellHandler::clearStunSuspendedAutoRepeat() {
    autoRepeatStunTracker_.clear();
}

void SpellHandler::cancelShapeshiftForm() {
    const uint8_t form = owner_.getShapeshiftFormId();
    if (form == 0) return;
    for (const auto& aura : owner_.getPlayerAuras()) {
        if (aura.isEmpty()) continue;
        const auto* entry = owner_.getSpellNameEntry(aura.spellId);
        if (!entry || entry->shapeshiftForm != form) continue;
        if (entry->attrEx & kAttrExNoAuraIcon) {
            LOG_INFO("Cancel form: form ", static_cast<int>(form), " aura ", aura.spellId,
                     " cannot be cancelled: nothing sent");
            return;
        }
        cancelAura(aura.spellId);
        return;
    }
    LOG_WARNING("Cancel form: no aura on the player holds form ", static_cast<int>(form));
}

void SpellHandler::cancelAura(uint32_t spellId) {
    if (spellId == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = CancelAuraPacket::build(spellId);
    owner_.getSocket()->send(packet);
    LOG_DEBUG("CMSG_CANCEL_AURA: spellId=", spellId);
}

float SpellHandler::getSpellCooldown(uint32_t spellId) const {
    const auto* entry = owner_.getSpellNameEntry(spellId);
    const uint32_t cat = entry ? entry->category : 0u;
    return cooldowns_.query(spellId, cat).first;
}

// The length the running cooldown began with. Falls back to whatever is left
// when nothing recorded a total, which is the old behaviour rather than a zero:
// a duration of zero reads as "no cooldown" to the interface and would clear a
// swirl that is still running.
float SpellHandler::getSpellCooldownTotal(uint32_t spellId) const {
    const auto* entry = owner_.getSpellNameEntry(spellId);
    const uint32_t cat = entry ? entry->category : 0u;
    return cooldowns_.query(spellId, cat).second;
}

float SpellHandler::getPetSpellCooldown(uint32_t spellId) const {
    const auto* entry = owner_.getSpellNameEntry(spellId);
    const uint32_t cat = entry ? entry->category : 0u;
    return petCooldowns_.query(spellId, cat).first;
}

float SpellHandler::getPetSpellCooldownTotal(uint32_t spellId) const {
    const auto* entry = owner_.getSpellNameEntry(spellId);
    const uint32_t cat = entry ? entry->category : 0u;
    return petCooldowns_.query(spellId, cat).second;
}

float SpellHandler::getPetGCDRemaining() const {
    if (petGcdTotal_ <= 0.0f) return 0.0f;
    const double elapsed = core::appTimeSeconds() - petGcdStartedAtSec_;
    if (elapsed <= 0.0) return petGcdTotal_;
    const float rem = petGcdTotal_ - static_cast<float>(elapsed);
    return rem > 0.0f ? rem : 0.0f;
}

bool SpellHandler::isControlledPetOrCharmGuid(uint64_t guid) const {
    if (guid == 0 || guid == owner_.getPlayerGuid()) return false;
    return (owner_.getPetGuid() != 0 && guid == owner_.getPetGuid()) ||
           (owner_.getPossessedGuid() != 0 && guid == owner_.getPossessedGuid());
}

bool SpellHandler::startPetGCDFromSpellInfo(uint32_t spellId) {
    if (spellId == 0) return false;
    owner_.loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    constexpr uint32_t kGlobalCooldownCategory = 133u;
    if (it->second.startRecoveryCategory != kGlobalCooldownCategory ||
        it->second.startRecoveryMs == 0) {
        return false;
    }
    petGcdTotal_ = it->second.startRecoveryMs / 1000.0f;
    petGcdStartedAtSec_ = core::appTimeSeconds();
    petGcdWasActive_ = true;
    return true;
}

void SpellHandler::notifyPetCooldownChanged(bool anyExpired) {
    if (!owner_.addonEventCallbackRef()) return;
    owner_.addonEventCallbackRef()("PET_BAR_UPDATE_COOLDOWN", {});
    owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
    owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
    if (anyExpired) {
        owner_.addonEventCallbackRef()("SPELL_UPDATE_USABLE", {});
    }
}

void SpellHandler::syncActionBarCooldowns(uint32_t spellId, uint32_t categoryId) {
    for (auto& slot : owner_.actionBarRef()) {
        if (slot.type != ActionBarSlot::SPELL || slot.id == 0) continue;
        bool match = (spellId != 0 && slot.id == spellId);
        if (!match && categoryId != 0) {
            const auto* se = owner_.getSpellNameEntry(slot.id);
            match = (se && se->category == categoryId);
        }
        if (!match) continue;
        const float rem = getSpellCooldown(slot.id);
        slot.cooldownRemaining = rem;
        slot.cooldownTotal = (rem > 0.0f) ? getSpellCooldownTotal(slot.id) : 0.0f;
    }
}

void SpellHandler::seedCooldownFromSpellInfo(uint32_t spellId, bool isPet) {
    if (spellId == 0) return;

    owner_.loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return;

    const auto& entry = it->second;
    uint32_t recMs = entry.recoveryMs;
    uint32_t catRecMs = (entry.category != 0) ? entry.categoryRecoveryMs : 0u;

    // Apply player SPELLMOD_COOLDOWN (flat + pct) the same way CMaNGOS Player::AddCooldown does.
    if (!isPet && (recMs > 0 || catRecMs > 0)) {
        const auto [flatMod, pctMod] = owner_.spellModifiersFor(spellId, GameHandler::SpellModOp::Cooldown);
        if (recMs > 0) {
            recMs = static_cast<uint32_t>(
                GameHandler::applySpellMod(static_cast<int32_t>(recMs), flatMod, pctMod));
        }
        if (catRecMs > 0) {
            catRecMs = static_cast<uint32_t>(
                GameHandler::applySpellMod(static_cast<int32_t>(catRecMs), flatMod, pctMod));
        }
    }

    auto& state = isPet ? petCooldowns_ : cooldowns_;
    bool seeded = false;
    if (recMs > 0) {
        seeded |= state.seedSpell(spellId, recMs / 1000.0f);
    }
    if (entry.category != 0 && catRecMs > 0) {
        seeded |= state.seedCategory(entry.category, catRecMs / 1000.0f);
    }
    const bool petGcdStarted = isPet && startPetGCDFromSpellInfo(spellId);
    if (!seeded && !petGcdStarted) return;

    if (!isPet) {
        syncActionBarCooldowns(spellId, entry.category);
    }

    LOG_DEBUG("Seeded cooldown from Spell.dbc: spell=", spellId,
              " cat=", entry.category, " recMs=", recMs, " catRecMs=", catRecMs,
              " petGcd=", petGcdStarted ? 1 : 0, " isPet=", isPet ? 1 : 0);
    if (isPet) {
        notifyPetCooldownChanged();
    } else if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
        owner_.addonEventCallbackRef()("BAG_UPDATE_COOLDOWN", {});
        owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
    }
}

void SpellHandler::learnTalent(uint32_t talentId, uint32_t requestedRank) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) {
        LOG_WARNING("learnTalent: Not in world or no socket connection");
        return;
    }

    LOG_INFO("Requesting to learn talent: id=", talentId, " rank=", requestedRank);

    auto packet = LearnTalentPacket::build(talentId, requestedRank);
    owner_.getSocket()->send(packet);
}

void SpellHandler::openCraftingWindow(uint32_t skillLine, uint32_t openerSpellId) {
    constexpr uint32_t kEffectTradeSkill = 47;
    int32_t kind = 0;
    if (const auto* entry = owner_.getSpellNameEntry(openerSpellId)) {
        for (int e = 0; e < 3; ++e)
            if (entry->effectIds[e] == kEffectTradeSkill) kind = entry->effectMiscValues[e];
    }
    const bool craft = kind != 0;
    // The cast succeeds on the client alone: 2.4.3 fires no
    // UNIT_SPELLCAST_SENT, and UNIT_SPELLCAST_SUCCEEDED comes after the
    // window's own events (Tailoring: TRADE_SKILL_UPDATE, TRADE_SKILL_SHOW,
    // UNIT_SPELLCAST_SUCCEEDED "player", "Tailoring", "Master"; Enchanting:
    // CRAFT_UPDATE, CRAFT_SHOW, ...). Cast again while its window is open,
    // it closes the window instead.
    if (craft && craftWindowOpen_ && craftSkillLine_ == skillLine) {
        closeCraftWindow();
    } else if (!craft && craftingWindowOpen_ && craftingSkillLine_ == skillLine) {
        closeCraftingWindow();
    } else if (craft) {
        craftWindowOpen_ = true;
        craftSkillLine_ = skillLine;
        craftKind_ = kind;
        owner_.fireAddonEvent("CRAFT_UPDATE", {});
        owner_.fireAddonEvent("CRAFT_SHOW", {});
    } else {
        craftingWindowOpen_ = true;
        craftingSkillLine_ = skillLine;
        owner_.fireAddonEvent("TRADE_SKILL_UPDATE", {});
        owner_.fireAddonEvent("TRADE_SKILL_SHOW", {});
    }
    owner_.fireAddonEvent("UNIT_SPELLCAST_SUCCEEDED", spellcastArgs("player", openerSpellId));
}

// The window counts as open while its TRADE_SKILL_CLOSE is handled: the
// panel hides itself there and its OnHide calls CloseTradeSkill, which closes
// it and fires a second TRADE_SKILL_CLOSE inside the first, as on 2.4.3.
void SpellHandler::closeCraftingWindow() {
    if (!craftingWindowOpen_ || craftingClosing_ > 1) return;
    ++craftingClosing_;
    owner_.fireAddonEvent("TRADE_SKILL_CLOSE", {});
    --craftingClosing_;
    craftingWindowOpen_ = false;
}

void SpellHandler::closeCraftWindow() {
    if (!craftWindowOpen_ || craftClosing_ > 1) return;
    ++craftClosing_;
    owner_.fireAddonEvent("CRAFT_CLOSE", {});
    --craftClosing_;
    craftWindowOpen_ = false;
}

void SpellHandler::closeProfessionWindowsForReload() {
    craftingWindowOpen_ = false;
    craftWindowOpen_ = false;
    owner_.fireAddonEvent("TRADE_SKILL_CLOSE", {});
    owner_.fireAddonEvent("CRAFT_CLOSE", {});
}

void SpellHandler::notifyProfessionWindows() {
    if (craftingWindowOpen_) owner_.fireAddonEvent("TRADE_SKILL_UPDATE", {});
    if (craftWindowOpen_) owner_.fireAddonEvent("CRAFT_UPDATE", {});
}

void SpellHandler::switchTalentSpec(uint8_t newSpec) {
    if (newSpec > 1) {
        LOG_WARNING("Invalid talent spec: ", (int)newSpec);
        return;
    }
    if (newSpec == activeTalentSpec_) {
        LOG_INFO("Already on spec ", (int)newSpec);
        return;
    }
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    // Switching spec is a spell cast, not a message. AzerothCore lists
    // CMSG_SET_ACTIVE_TALENT_GROUP_OBSOLETE as Handle_NULL - it reads the
    // packet and does nothing - and the effect that actually moves a player
    // between specs is SPELL_EFFECT_TALENT_SPEC_SELECT, cast at themselves.
    //
    // This sent that dead opcode and then set the active spec locally anyway.
    // So the client believed it was on the second spec while the server had
    // never left the first, and everything the talent frame reads came from
    // the second spec's slots - which the server never fills, because it keeps
    // reporting the first. That is both halves of what was seen: a spec that
    // switched itself, and a first spec that never received the points earned
    // by levelling.
    //
    // Named the way Spell.dbc names them, which is the opposite way round from
    // how the ids read: 63645 is the primary and 63644 is the secondary.
    constexpr uint32_t kActivatePrimarySpec = 63645;
    constexpr uint32_t kActivateSecondarySpec = 63644;
    const uint32_t spellId = (newSpec == 0) ? kActivatePrimarySpec
                                            : kActivateSecondarySpec;

    // Both are taught when dual specialisation is bought, so not knowing one
    // means the character has only the single spec.
    if (!knownSpells_.count(spellId)) {
        owner_.raiseUiError("You have not learned Dual Talent Specialization.");
        return;
    }

    castSpell(spellId, owner_.getPlayerGuid());
    LOG_INFO("Activating talent spec ", (int)newSpec, " by casting ", spellId);
    // Deliberately not set here. The server answers a successful switch with
    // SMSG_TALENTS_INFO naming the group it moved to, and that is the only
    // thing that should move this - a local guess is what caused the drift.
}

void SpellHandler::confirmTalentWipe() {
    if (!talentWipePending_) return;
    talentWipePending_ = false;

    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    network::Packet pkt(wireOpcode(Opcode::MSG_TALENT_WIPE_CONFIRM));
    pkt.writeUInt64(talentWipeNpcGuid_);
    owner_.getSocket()->send(pkt);

    LOG_INFO("confirmTalentWipe: sent confirm for npc=0x", std::hex, talentWipeNpcGuid_, std::dec);
    talentWipeNpcGuid_ = 0;
    talentWipeCost_ = 0;
}

void SpellHandler::confirmPetUnlearn() {
    if (!petUnlearnPending_) return;
    petUnlearnPending_ = false;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    // Sent, and this server throws it away: CMSG_PET_UNLEARN_TALENTS is
    // Handle_NULL in AzerothCore's opcode table, and pet talents are only ever
    // reset there through the AT_LOGIN_RESET_PET_TALENTS flag at the next
    // login. Kept rather than dropped, because the request is correct and a
    // server that implements it would act on it - but the line that followed
    // said "Pet talent reset confirmed", which is a claim about what happened
    // rather than about what was asked, and nothing was going to happen.
    //
    // The talent reset beside this one is the contrast worth keeping: it goes
    // out on MSG_TALENT_WIPE_CONFIRM, which the server does implement, and its
    // line already says the server will update the talents rather than that it
    // has.
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_UNLEARN_TALENTS));
    owner_.getSocket()->send(pkt);
    LOG_INFO("confirmPetUnlearn: sent CMSG_PET_UNLEARN_TALENTS");
    petUnlearnNpcGuid_ = 0;
    petUnlearnCost_ = 0;
}

bool SpellHandler::isListedInSpellbook(uint32_t spellId) {
    // Spell attribute 0x80: not displayed (talent passives, Riding).
    // Spell attribute 0x20: a tradeskill recipe, listed by its profession
    // window (Instant Poison, Smelt Copper). AttributesEx4 0x8000: not in the
    // spellbook (Mining, Herb Gathering). Talent ranks come and go with no
    // chat line and no SPELLS_CHANGED in 2.4.3: they are not in the book.
    loadSpellNameCache();
    const auto cached = owner_.spellNameCacheRef().find(spellId);
    if (cached != owner_.spellNameCacheRef().end() && (cached->second.attr & 0xA0u)) return false;
    const auto* layouts = pipeline::getActiveDBCLayout();
    const auto* spellLayout = layouts ? layouts->getLayout("Spell") : nullptr;
    const auto spellDbc = owner_.services().assetManager ? owner_.services().assetManager->loadDBC("Spell.dbc") : nullptr;
    if (!spellLayout || !spellDbc) {
        LOG_ERROR("Spellbook listing of spell ", spellId, ": Spell.dbc or its layout is missing");
        return true;
    }
    const auto field = spellLayout->field("AttributesEx4");
    const auto row = spellDbc->findRecordById(spellId);
    return !(row >= 0 && field < spellDbc->getFieldCount() && (spellDbc->getUInt32(row, field) & 0x8000u));
}

void SpellHandler::loadSkillRaceClassInfoDbc() {
    if (skillRaceClassInfoLoaded_) return;
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return;
    skillRaceClassInfoLoaded_ = true;
    const auto dbc = am->loadDBC("SkillRaceClassInfo.dbc");
    const auto* layouts = pipeline::getActiveDBCLayout();
    const auto* layout = layouts ? layouts->getLayout("SkillRaceClassInfo") : nullptr;
    if (!dbc || !dbc->isLoaded() || !layout) {
        LOG_ERROR("SkillRaceClassInfo.dbc or its layout is missing: spellbook class tabs cannot be decided");
        return;
    }
    const uint32_t skillField = (*layout)["SkillID"];
    const uint32_t raceField = (*layout)["RaceMask"];
    const uint32_t classField = (*layout)["ClassMask"];
    const uint32_t flagsField = (*layout)["Flags"];
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        skillRaceClassInfo_[dbc->getUInt32(i, skillField)].push_back(
            {.raceMask = dbc->getUInt32(i, raceField), .classMask = dbc->getUInt32(i, classField),
             .flags = dbc->getUInt32(i, flagsField)});
    }
    LOG_INFO("Loaded SkillRaceClassInfo for ", skillRaceClassInfo_.size(), " skill lines");
}

std::optional<uint32_t> SpellHandler::skillRaceClassFlags(uint32_t skillLine) {
    loadSkillRaceClassInfoDbc();
    const uint8_t race = owner_.getPlayerRace();
    const uint8_t cls = owner_.getPlayerClass();
    if (race == 0 || cls == 0) return std::nullopt;
    const auto it = skillRaceClassInfo_.find(skillLine);
    if (it == skillRaceClassInfo_.end()) return std::nullopt;
    for (const auto& row : it->second) {
        if ((row.raceMask & (1u << (race - 1))) && (row.classMask & (1u << (cls - 1)))) return row.flags;
    }
    return std::nullopt;
}

// The 2.4.3 spellbook, as the original answers GetSpellTabInfo and
// GetSpellName (_experiments/20261117T203719.037964Z.spellbook_tabs_pair2,
// human rogue):
//
// - General first, then one tab per class skill line - SkillLine.dbc category 7
//   whose SkillRaceClassInfo row for the player's race and class carries flag
//   0x400 - in name order. A rogue gets Assassination, Combat, Subtlety; the
//   Internal line (769, flag 0x400 for every class) earns a tab of its own once
//   Test Grow (18209) is known. Lockpicking and Poisons (category 7, flag 0x80),
//   Beast Training (category 7, flags 0x492: 0x400 with 0x80),
//   Mining, First Aid, racials and another class's lines (Fire, Arcane on a
//   rogue: no row for the rogue) all go to General, and so does Hearthstone,
//   which has no skill line at all.
// - Tab name and icon are the skill line's own (Assassination is
//   Ability_Rogue_Eviscerate from SkillLine.dbc; its talent tab's would be
//   Ability_Rogue_Garrote).
// - Every rank the client is told about is listed; superseded ranks are taken
//   away by the server with SMSG_SUPERCEDED_SPELL, not hidden here. Fireball
//   ranks 1-10 learned out of order list as Rank 1 ... Rank 10.
// - Within a tab, name order, then spell id. Equal name and rank (Intuition,
//   Envenom) come in an order that changed between native dumps.
// - Not listed: Spell attribute 0x80 (talent passives, Riding), AttributesEx4
//   0x8000 (Mining, Herb Gathering) and tradeskill recipes, attribute 0x20
//   (Instant Poison, Smelt Copper).
void SpellHandler::buildTbcSpellBookTabs() {
    static constexpr uint32_t kCategoryClass = 7;
    static constexpr uint32_t kSkillRaceClassTabFlag = 0x400;
    // 0x80 keeps a line in General even with 0x400: Beast Training (261,
    // flags 0x492 for hunters) has no tab on 2.4.3, its spell is in General.
    static constexpr uint32_t kSkillRaceClassGeneralFlag = 0x80;
    const uint8_t race = owner_.getPlayerRace();
    const uint8_t cls = owner_.getPlayerClass();
    assert(race > 0 && cls > 0);
    const uint32_t raceBit = 1u << (race - 1);
    const uint32_t classBit = 1u << (cls - 1);
    const auto isClassTabLine = [&](uint32_t skillLine) {
        const auto catIt = owner_.skillLineCategoriesRef().find(skillLine);
        if (catIt == owner_.skillLineCategoriesRef().end() || catIt->second != kCategoryClass) return false;
        const auto rowsIt = skillRaceClassInfo_.find(skillLine);
        if (rowsIt == skillRaceClassInfo_.end()) return false;
        return std::any_of(rowsIt->second.begin(), rowsIt->second.end(), [&](const SkillRaceClassRow& row) {
            return (row.raceMask & raceBit) && (row.classMask & classBit) && (row.flags & kSkillRaceClassTabFlag) &&
                   !(row.flags & kSkillRaceClassGeneralFlag);
        });
    };

    std::vector<uint32_t> general;
    std::map<uint32_t, std::vector<uint32_t>> byLine;
    for (uint32_t spellId : knownSpells_) {
        if (!isListedInSpellbook(spellId)) continue;
        const auto lineIt = owner_.spellToSkillLineRef().find(spellId);
        if (lineIt != owner_.spellToSkillLineRef().end() && isClassTabLine(lineIt->second))
            byLine[lineIt->second].push_back(spellId);
        else
            general.push_back(spellId);
    }

    // Name, then the number of its Rank text, then id. Native 2.4.3 lists
    // Consecration Rank 1 (26573) before Rank 2 (20116) and Holy Light
    // Rank 10 after Rank 9; the three Holy Shock Rank 1 spells by id.
    const auto rankNumber = [this](uint32_t id) {
        const std::string& rank = owner_.getSpellRank(id);
        const auto digit = std::find_if(rank.begin(), rank.end(), [](unsigned char c) { return std::isdigit(c); });
        int n = 0;
        for (auto it = digit; it != rank.end() && std::isdigit(static_cast<unsigned char>(*it)); ++it) n = n * 10 + (*it - '0');
        return n;
    };
    // Names compare without case: "Judgement of the Crusader" before
    // "Judgement of Vengeance".
    const auto byNameThenId = [this, &rankNumber](uint32_t a, uint32_t b) {
        const std::string& na = owner_.getSpellName(a);
        const std::string& nb = owner_.getSpellName(b);
        if (na != nb) {
            const auto lower = [](unsigned char c) { return std::tolower(c); };
            return std::lexicographical_compare(na.begin(), na.end(), nb.begin(), nb.end(),
                [&](char x, char y) { return lower(x) < lower(y); });
        }
        const int ra = rankNumber(a), rb = rankNumber(b);
        if (ra != rb) return ra < rb;
        return a < b;
    };
    if (!general.empty()) {
        std::sort(general.begin(), general.end(), byNameThenId);
        spellBookTabs_.push_back({.name = "General", .texture = "Interface\\Icons\\Ability_Kick",
                                  .spellIds = std::move(general)});
    }
    std::vector<SpellBookTab> lines;
    for (auto& [skillLine, spells] : byLine) {
        std::sort(spells.begin(), spells.end(), byNameThenId);
        std::string texture;
        if (const auto iconIt = owner_.skillLineIconsRef().find(skillLine); iconIt != owner_.skillLineIconsRef().end())
            texture = owner_.getIconPath(iconIt->second);
        if (texture.empty()) LOG_ERROR("Spellbook tab for skill line ", skillLine, " has no resolvable icon");
        lines.push_back({.name = owner_.skillLineNamesRef().at(skillLine), .texture = std::move(texture),
                         .spellIds = std::move(spells)});
    }
    std::sort(lines.begin(), lines.end(), [](const SpellBookTab& a, const SpellBookTab& b) { return a.name < b.name; });
    for (auto& tab : lines) spellBookTabs_.push_back(std::move(tab));
    if (owner_.services().assetManager && owner_.services().assetManager->isInitialized()) {
        for (uint32_t sid : knownSpells_) {
            if (const auto* entry = owner_.getSpellNameEntry(sid)) {
                for (const auto& reagent : entry->reagents)
                    if (reagent.itemId != 0) owner_.ensureItemInfo(reagent.itemId);
            }
        }
    }
}

const std::vector<SpellHandler::SpellBookTab>& SpellHandler::getSpellBookTabs() {
    // Rebuilt whenever the set of known spells changes, including a rank
    // replaced by SMSG_SUPERCEDED_SPELL, which leaves the count unchanged.
    // Instance state, not static: switching characters must not reuse tabs.
    const auto mix = [](uint64_t x) {
        x += 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31);
    };
    uint64_t signature = mix((uint64_t(owner_.getPlayerRace()) << 40) | (uint64_t(owner_.getPlayerClass()) << 32) |
                             knownSpells_.size());
    for (uint32_t id : knownSpells_) signature += mix(id);
    if (spellBookBuilt_ && signature == spellBookSignature_) return spellBookTabs_;
    spellBookTabs_.clear();
    loadSpellNameCache();
    loadSkillLineAbilityDbc();

    // Which SkillLine.dbc categories earn a tab of their own.
    //
    // Only the class one did, so everything else fell into General - and what
    // falls into General is not a handful of odds and ends but every recipe
    // the character knows. A miner's General tab listed Smelt Copper, Smelt
    // Tin, Smelt Silver and the rest beside Hearthstone, and a tailor's ran to
    // a hundred entries. The recipes belong under the skill that makes them.
    static constexpr uint32_t SKILLLINE_CATEGORY_CLASS     = 7;
    static constexpr uint32_t SKILLLINE_CATEGORY_SECONDARY = 9;   // Cooking, First Aid, Fishing
    static constexpr uint32_t SKILLLINE_CATEGORY_PROFESSION = 11; // Mining, Tailoring, ...
    // Category 9 is not only Cooking, First Aid and Fishing: it also holds
    // every racial and every riding skill - Dwarven Racial, Horse Riding, Kodo
    // Riding, twenty-four lines in all. Tabbing the category wholesale would
    // put a tab named "Kodo Riding" beside Mining. So a secondary line earns
    // one only when the character knows something in it that is actually made:
    // a spell with reagents or a created item. That is the same question the
    // General tab was answering wrongly, asked once here instead.
    const auto lineHasRecipe = [this](uint32_t skillLine) {
        for (uint32_t known : knownSpells_) {
            auto kslIt = owner_.spellToSkillLineRef().find(known);
            if (kslIt == owner_.spellToSkillLineRef().end() ||
                kslIt->second != skillLine) continue;
            auto cacheIt = owner_.spellNameCacheRef().find(known);
            if (cacheIt == owner_.spellNameCacheRef().end()) continue;
            if (cacheIt->second.createdItemId != 0) return true;
            for (const auto& reagent : cacheIt->second.reagents) {
                if (reagent.itemId != 0) return true;
            }
        }
        return false;
    };
    const auto earnsOwnTab = [&](uint32_t category, uint32_t skillLine) {
        if (category == SKILLLINE_CATEGORY_CLASS) return true;
        if (category == SKILLLINE_CATEGORY_PROFESSION) return true;
        if (category == SKILLLINE_CATEGORY_SECONDARY) return lineHasRecipe(skillLine);
        return false;
    };

    const auto* registry = owner_.services().expansionRegistry;
    const bool tbc = registry && registry->getActive() && registry->getActive()->id == "tbc";
    if (tbc) {
        owner_.loadSkillLineDbc();
        loadSkillRaceClassInfoDbc();
        // Not cached until everything the answer depends on is there: the
        // tables, and the race and class the class tabs are chosen by.
        if (!owner_.skillLineAbilityLoadedRef() || !owner_.skillLineDbcLoadedRef() || !skillRaceClassInfoLoaded_ ||
            owner_.getPlayerRace() == 0 || owner_.getPlayerClass() == 0)
            return spellBookTabs_;
        buildTbcSpellBookTabs();
        spellBookBuilt_ = true;
        spellBookSignature_ = signature;
        return spellBookTabs_;
    }
    spellBookBuilt_ = true;
    spellBookSignature_ = signature;
    std::map<uint32_t, std::vector<uint32_t>> bySkillLine;
    std::vector<uint32_t> general;

    for (uint32_t spellId : knownSpells_) {
        if (!isListedInSpellbook(spellId)) continue;
        auto slIt = owner_.spellToSkillLineRef().find(spellId);
        if (slIt != owner_.spellToSkillLineRef().end()) {
            uint32_t skillLineId = slIt->second;
            auto catIt = owner_.skillLineCategoriesRef().find(skillLineId);
            if (catIt != owner_.skillLineCategoriesRef().end() &&
                earnsOwnTab(catIt->second, skillLineId)) {
                bySkillLine[skillLineId].push_back(spellId);
                continue;
            }
        }
        general.push_back(spellId);
    }

    auto byName = [this](uint32_t a, uint32_t b) {
        return owner_.getSpellName(a) < owner_.getSpellName(b);
    };

    if (!general.empty()) {
        std::sort(general.begin(), general.end(), byName);
        spellBookTabs_.push_back({.name = "General", .texture = "Interface\\Icons\\INV_Misc_Book_09",
            .spellIds = std::move(general)});
    }

    // Each tab's own picture, from SkillLine.dbc's icon column. Every tab used
    // to carry the same book, so the row of tabs down the side of the
    // spellbook was a column of identical squares that said nothing about
    // which was which - the tooltip was the only way to tell them apart.
    //
    // The book stays as the fallback: a skill line with no icon, or an icon
    // this install cannot resolve, keeps what it had rather than going blank.
    static constexpr const char* kDefaultTabIcon = "Interface\\Icons\\INV_Misc_Book_09";
    auto tabIcon = [this](uint32_t skillLineId) -> std::string {
        auto it = owner_.skillLineIconsRef().find(skillLineId);
        if (it == owner_.skillLineIconsRef().end()) return kDefaultTabIcon;
        std::string path = owner_.getIconPath(it->second);
        return path.empty() ? kDefaultTabIcon : path;
    };

    // Down the side of the book in the order the kinds belong in, not in one
    // alphabetical run: General, then the class's own lines, then the crafting
    // ones. Sorting every tab by name alone dealt them together - Affliction,
    // Alchemy, Arms, Blacksmithing - so a warlock's specialisations and their
    // professions read as one undifferentiated column.
    //
    // Alphabetical within each kind, which is what the sort was right about.
    const auto tabRank = [&](uint32_t skillLineId) {
        auto catIt = owner_.skillLineCategoriesRef().find(skillLineId);
        if (catIt == owner_.skillLineCategoriesRef().end()) return 3;
        switch (catIt->second) {
            case SKILLLINE_CATEGORY_CLASS:      return 0;
            case SKILLLINE_CATEGORY_PROFESSION: return 1;
            case SKILLLINE_CATEGORY_SECONDARY:  return 2;
            default:                            return 3;
        }
    };

    struct NamedTab {
        int rank;
        std::string name;
        std::string icon;
        std::vector<uint32_t> spells;
    };
    std::vector<NamedTab> named;
    for (auto& [skillLineId, spells] : bySkillLine) {
        auto nameIt = owner_.skillLineNamesRef().find(skillLineId);
        std::string tabName = (nameIt != owner_.skillLineNamesRef().end()) ? nameIt->second : "Unknown";
        std::sort(spells.begin(), spells.end(), byName);
        named.push_back({.rank = tabRank(skillLineId), .name = std::move(tabName), .icon = tabIcon(skillLineId),
                         .spells = std::move(spells)});
    }
    std::sort(named.begin(), named.end(), [](const NamedTab& a, const NamedTab& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        return a.name < b.name;
    });

    for (auto& tab : named) {
        spellBookTabs_.push_back({.name = std::move(tab.name), .texture = std::move(tab.icon),
                                  .spellIds = std::move(tab.spells)});
    }

    return spellBookTabs_;
}

void SpellHandler::loadTalentDbc() {
    if (talentDbcLoaded_) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    talentDbcLoaded_ = true;

    // Load Talent.dbc
    auto talentDbc = am->loadDBC("Talent.dbc");
    if (talentDbc && talentDbc->isLoaded()) {
        const auto* talL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("Talent") : nullptr;
        const uint32_t tID = talL ? (*talL)["ID"] : 0;
        const uint32_t tTabID = talL ? (*talL)["TabID"] : 1;
        const uint32_t tRow = talL ? (*talL)["Row"] : 2;
        const uint32_t tCol = talL ? (*talL)["Column"] : 3;
        const uint32_t tRank0 = talL ? (*talL)["RankSpell0"] : 4;
        const uint32_t tPrereq0 = talL ? (*talL)["PrereqTalent0"] : 9;
        const uint32_t tPrereqR0 = talL ? (*talL)["PrereqRank0"] : 12;
        const uint32_t tDependsOnSpell = talL ? talL->tryField("DependsOnSpell") : 0xFFFFFFFFu;
        const uint32_t tFlags = talL ? talL->tryField("Flags") : 0xFFFFFFFFu;

        uint32_t count = talentDbc->getRecordCount();
        for (uint32_t i = 0; i < count; ++i) {
            TalentEntry entry;
            entry.talentId = talentDbc->getUInt32(i, tID);
            if (entry.talentId == 0) continue;

            entry.tabId = talentDbc->getUInt32(i, tTabID);
            entry.row = static_cast<uint8_t>(talentDbc->getUInt32(i, tRow));
            entry.column = static_cast<uint8_t>(talentDbc->getUInt32(i, tCol));

            for (int r = 0; r < 5; ++r) {
                entry.rankSpells[r] = talentDbc->getUInt32(i, tRank0 + r);
            }

            for (int p = 0; p < 3; ++p) {
                entry.prereqTalent[p] = talentDbc->getUInt32(i, tPrereq0 + p);
                entry.prereqRank[p] = static_cast<uint8_t>(talentDbc->getUInt32(i, tPrereqR0 + p));
            }

            if (tDependsOnSpell != 0xFFFFFFFFu)
                entry.dependsOnSpell = talentDbc->getUInt32(i, tDependsOnSpell);
            if (tFlags != 0xFFFFFFFFu) entry.flags = talentDbc->getUInt32(i, tFlags);

            entry.maxRank = 0;
            for (int r = 0; r < 5; ++r) {
                if (entry.rankSpells[r] != 0) {
                    entry.maxRank = r + 1;
                }
            }

            talentCache_[entry.talentId] = entry;
        }
        LOG_INFO("Loaded ", talentCache_.size(), " talents from Talent.dbc");
    } else {
        LOG_WARNING("Could not load Talent.dbc");
    }

    // Load TalentTab.dbc
    auto tabDbc = am->loadDBC("TalentTab.dbc");
    if (tabDbc && tabDbc->isLoaded()) {
        const auto* ttL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("TalentTab") : nullptr;
        // Cache field indices before the loop
        const uint32_t ttIdField    = ttL ? (*ttL)["ID"]             : 0;
        const uint32_t ttNameField  = ttL ? (*ttL)["Name"]           : 1;
        const uint32_t ttClassField = ttL ? (*ttL)["ClassMask"]      : 20;
        const uint32_t ttOrderField = ttL ? (*ttL)["OrderIndex"]     : 22;
        const uint32_t ttBgField    = ttL ? (*ttL)["BackgroundFile"] : 23;
        const uint32_t ttIconField  = ttL ? ttL->tryField("SpellIconID") : 0xFFFFFFFFu;

        uint32_t count = tabDbc->getRecordCount();
        for (uint32_t i = 0; i < count; ++i) {
            TalentTabEntry entry;
            entry.tabId = tabDbc->getUInt32(i, ttIdField);
            if (entry.tabId == 0) continue;

            entry.name = tabDbc->getString(i, ttNameField);
            entry.classMask = tabDbc->getUInt32(i, ttClassField);
            entry.orderIndex = static_cast<uint8_t>(tabDbc->getUInt32(i, ttOrderField));
            entry.backgroundFile = tabDbc->getString(i, ttBgField);
            if (ttIconField != 0xFFFFFFFFu) entry.spellIconId = tabDbc->getUInt32(i, ttIconField);

            talentTabCache_[entry.tabId] = entry;

            if (talentTabCache_.size() <= 10) {
                LOG_INFO("  Tab ", entry.tabId, ": ", entry.name, " (classMask=0x", std::hex, entry.classMask, std::dec, ")");
            }
        }
        LOG_INFO("Loaded ", talentTabCache_.size(), " talent tabs from TalentTab.dbc");
    } else {
        LOG_WARNING("Could not load TalentTab.dbc");
    }

    syncPreWotlkTalentsFromKnownSpells();
}

void SpellHandler::setCharacterPointsField(uint32_t points) {
    characterPointsField_ = points;
    syncPreWotlkTalentsFromKnownSpells();
}

void SpellHandler::syncPreWotlkTalentsFromKnownSpells() {
    if (!isPreWotlk() || talentCache_.empty()) return;

    loadSkillLineAbilityDbc();
    // A rank is learned while its spell or a later rank of it is known: the
    // server drops Mortal Strike rank 1 (the talent's spell) when rank 6 is
    // learned, and native 2.4.3 still shows the talent at 1/1.
    const auto knownOrSuperseded = [this](uint32_t spellId) {
        for (int step = 0; spellId != 0 && step < 32; ++step) {
            if (knownSpells_.count(spellId)) return true;
            const auto next = supersededBy_.find(spellId);
            spellId = next == supersededBy_.end() ? 0 : next->second;
        }
        return false;
    };
    std::unordered_map<uint32_t, uint8_t> derived;
    uint32_t spentPoints = 0;
    for (const auto& [talentId, talent] : talentCache_) {
        uint8_t rankKnown = 0;
        for (int rank = 0; rank < 5; ++rank) {
            uint32_t rankSpell = talent.rankSpells[rank];
            if (rankSpell != 0 && knownOrSuperseded(rankSpell)) {
                rankKnown = static_cast<uint8_t>(rank + 1);
            }
        }
        if (rankKnown > 0) {
            derived[talentId] = rankKnown;
            spentPoints += rankKnown;
        }
    }

    // Unspent points are the server's PLAYER_CHARACTER_POINTS1 field, which
    // Player::SetFreeTalentPoints writes after every level, learn and reset.
    // Native UnitCharacterPoints("player") answers it (level 40 rogue with no
    // talents: 31). It is not derived from the level: GM level changes and
    // server talent-rate settings make that count diverge.
    if (fieldIndex(UF::PLAYER_CHARACTER_POINTS1) == 0xFFFF) {
        LOG_ERROR("update_fields.json lacks PLAYER_CHARACTER_POINTS1; unspent talent points unknown");
    }
    const uint8_t unspent = static_cast<uint8_t>(std::min<uint32_t>(characterPointsField_, 255u));

    if (learnedTalents_[0] == derived && activeTalentSpec_ == 0 &&
        unspentTalentPoints_[0] == unspent) {
        return;
    }

    activeTalentSpec_ = 0;
    learnedTalents_[0] = std::move(derived);
    learnedTalents_[1].clear();
    learnedGlyphs_[0].fill(0);
    learnedGlyphs_[1].fill(0);
    unspentTalentPoints_[0] = unspent;
    unspentTalentPoints_[1] = 0;

    LOG_INFO("[pre-WotLK] Derived ", learnedTalents_[0].size(),
             " learned talent(s) from known spells; spent=", spentPoints,
             " unspent=", static_cast<int>(unspent));

    if (owner_.addonEventCallbackRef()) {
        // Two arguments, both zero: the interface reads the second as a count
        // of skill points just gained and compares it against zero, which is an
        // error against nothing. These fire on a full refresh rather than an
        // increment, so nothing was gained and nothing is announced.
        owner_.addonEventCallbackRef()("CHARACTER_POINTS_CHANGED", {"0", "0"});
        owner_.addonEventCallbackRef()("PLAYER_TALENT_UPDATE", {});
    }
}

void SpellHandler::updateTimers(float dt) {
    autoRepeatStunTracker_.tick(dt);
    // Tick down cast bar
    if (casting_ && castTimeRemaining_ > 0.0f) {
        castTimeRemaining_ -= dt;
        if (castTimeRemaining_ < 0.0f) castTimeRemaining_ = 0.0f;
    }
    // Eating/drinking munch-gulp repeats for the whole restoration aura,
    // matching the real client's looping consume sound.
    if (restorationActive_) {
        if (restorationTimeRemaining_ > 0.0f) {
            restorationTimeRemaining_ = std::max(0.0f, restorationTimeRemaining_ - dt);
        }
        restorationSoundTimer_ -= dt;
        if (restorationSoundTimer_ <= 0.0f) {
            restorationSoundTimer_ = 1.0f;
            if (auto* ac = owner_.services().audioCoordinator) {
                if (auto* sfx = ac->getUiSoundManager()) {
                    if (restorationIsFood_) sfx->playEating();
                    else                    sfx->playDrinking();
                }
            }
        }
    }
    // Tick down player and pet spell/category cooldowns
    const bool anyPlayerCooldownEnded = cooldowns_.tick(dt);
    const bool anyPetCooldownEnded = petCooldowns_.tick(dt);
    const bool petGcdEnded = petGcdWasActive_ && !isPetGCDActive();
    if (petGcdEnded) {
        petGcdWasActive_ = false;
        petGcdTotal_ = 0.0f;
    }
    // A cooldown running out is the one thing that makes a spell usable again
    // without the server saying anything, so nothing announced it and the
    // button stayed dimmed until the next time mana happened to change - the
    // only other place these two are fired from. Said once for the frame
    // however many ended in it.
    if (anyPlayerCooldownEnded && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
        owner_.addonEventCallbackRef()("SPELL_UPDATE_USABLE", {});
        owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
    }
    if ((anyPetCooldownEnded || petGcdEnded) && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("PET_BAR_UPDATE_COOLDOWN", {});
        if (!anyPlayerCooldownEnded) {
            owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
            if (anyPetCooldownEnded) {
                owner_.addonEventCallbackRef()("SPELL_UPDATE_USABLE", {});
            }
            owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
        }
    }
    // A cast starts, finishes, fails or is interrupted along a dozen paths, and
    // the swing toggles along its own; the buttons only redraw their checked
    // state on ACTIONBAR_UPDATE_STATE. Comparing here announces each change
    // once, within the frame, whichever path made it.
    const uint32_t castNow = getActiveActionSpellId();
    const bool swingNow = owner_.isAutoAttacking();
    if ((castNow != announcedCastSpellId_ || swingNow != announcedAutoAttack_ || actionBarStateDirty_) &&
        owner_.addonEventCallbackRef()) {
        const bool castChanged = (castNow != announcedCastSpellId_) || actionBarStateDirty_;
        announcedCastSpellId_ = castNow;
        announcedAutoAttack_ = swingNow;
        actionBarStateDirty_ = false;
        owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_STATE", {});
        if (castChanged) owner_.addonEventCallbackRef()("CURRENT_SPELL_CAST_CHANGED", {});
    }
    // A spell's button wears its ActiveIconID while the spell's aura is on
    // the player (actionSpellIcon). The texture is only read again by
    // ActionButton_Update, which ACTIONBAR_SLOT_CHANGED <slot> runs; native
    // fires it for the slot as the aura lands and as it goes.
    if (const auto& fire = owner_.addonEventCallbackRef()) {
        const auto& bar = owner_.getActionBar();
        announcedActiveIcons_.resize(bar.size(), false);
        for (size_t i = 0; i < bar.size(); ++i) {
            bool active = false;
            if (bar[i].type == ActionBarSlot::SPELL && bar[i].id != 0) {
                const auto* entry = owner_.getSpellNameEntry(bar[i].id);
                active = entry && entry->activeIconId != 0 && owner_.playerCarriesAura(bar[i].id);
            }
            if (active != announcedActiveIcons_[i]) {
                announcedActiveIcons_[i] = active;
                fire("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
            }
        }
    }
    // ACTIONBAR_UPDATE_USABLE when, and only when, some slot's IsUsableAction
    // answer changed. Native 2.4.3 fires it as energy crosses a cost, on
    // entering and leaving combat, on stealth and on a cooldown event, and not
    // for 100 -> 90 -> 80 energy, where nothing on the bar changes. The buttons
    // repaint on nothing else, so a missed change leaves them stale: Ambush
    // bright after stealth broke.
    if (owner_.getState() == WorldState::IN_WORLD && owner_.services().assetManager &&
        owner_.services().assetManager->isInitialized()) {
        const auto& bar = owner_.getActionBar();
        std::vector<SpellUsability> now(bar.size());
        for (size_t i = 0; i < bar.size(); ++i)
            if (!bar[i].isEmpty()) now[i] = actionUsability(owner_, bar[i]);
        if (now != announcedUsability_) {
            announcedUsability_ = std::move(now);
            owner_.fireAddonEvent("ACTIONBAR_UPDATE_USABLE", {});
        }
    }
    // Tick down unit cast states
    for (auto it = unitCastStates_.begin(); it != unitCastStates_.end(); ) {
        if (it->second.casting && it->second.timeRemaining > 0.0f) {
            it->second.timeRemaining -= dt;
            if (it->second.timeRemaining <= 0.0f) {
                it->second.timeRemaining = 0.0f;
                it->second.casting = false;
                it = unitCastStates_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

void SpellHandler::stopRestorationPresentation() {
    if (!restorationActive_) return;
    if (owner_.restorationPresentationCallbackRef())
        owner_.restorationPresentationCallbackRef()(false);
    restorationActive_ = false;
    restorationSpellId_ = 0;
    restorationTimeRemaining_ = 0.0f;
}

void SpellHandler::refreshRestorationFromPlayerAuras() {
    owner_.loadSpellNameCache();
    const uint64_t nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());

    const AuraSlot* restorationAura = nullptr;
    bool restorationIsFood = false;
    for (const auto& aura : playerAuras_) {
        if (aura.isEmpty()) continue;
        auto nameIt = owner_.spellNameCacheRef().find(aura.spellId);
        if (nameIt == owner_.spellNameCacheRef().end()) continue;
        const auto kind = spellclass::classifyRestChannel(nameIt->second.name);
        if (kind == spellclass::RestChannelKind::FOOD ||
            kind == spellclass::RestChannelKind::DRINK) {
            restorationAura = &aura;
            restorationIsFood = kind == spellclass::RestChannelKind::FOOD;
            break;
        }
    }

    if (!restorationAura) {
        stopRestorationPresentation();
        return;
    }

    const uint32_t spellId = restorationAura->spellId;
    const bool newlyActive = !restorationActive_ || restorationSpellId_ != spellId;
    if (restorationActive_ && restorationSpellId_ != spellId) {
        stopRestorationPresentation();
    }

    int32_t totalMs = restorationAura->maxDurationMs;
    if (totalMs <= 0) totalMs = restorationAura->durationMs;
    if (totalMs <= 0) {
        const float dbcSeconds = getSpellDuration(spellId);
        totalMs = dbcSeconds > 0.0f ? static_cast<int32_t>(dbcSeconds * 1000.0f) : 30000;
    }
    int32_t remainingMs = restorationAura->getRemainingMs(nowMs);
    if (remainingMs < 0) {
        remainingMs = (!newlyActive && restorationTimeRemaining_ > 0.0f)
            ? static_cast<int32_t>(restorationTimeRemaining_ * 1000.0f)
            : totalMs;
    }

    restorationActive_ = true;
    restorationSpellId_ = spellId;
    restorationIsFood_ = restorationIsFood;
    restorationTimeRemaining_ = static_cast<float>(remainingMs) / 1000.0f;

    if (newlyActive) {
        restorationSoundTimer_ = 0.0f;
        LOG_INFO("Restoration aura started: spellId=", spellId,
                 " durationMs=", totalMs);
        if (owner_.restorationPresentationCallbackRef())
            owner_.restorationPresentationCallbackRef()(true);
    }
}

// ============================================================
// Packet handlers
// ============================================================

void SpellHandler::handleInitialSpells(network::Packet& packet) {
    InitialSpellsData data;
    if (!owner_.getPacketParsers()->parseInitialSpells(packet, data)) return;

    knownSpells_ = {data.spellIds.begin(), data.spellIds.end()};
    supercededSpells_.clear();

    LOG_DEBUG("Initial spells include: 527=", knownSpells_.count(527u),
              " 988=", knownSpells_.count(988u), " 1180=", knownSpells_.count(1180u));

    // The server's list is the spellbook: native 2.4.3 shows no Hearthstone
    // spell for a character the server does not send 8690 for.
    if (isPreWotlk()) {
        loadTalentDbc();
        syncPreWotlkTalentsFromKnownSpells();
    }

    // Set initial cooldowns (both per-spell and per-category)
    owner_.loadSpellNameCache();
    for (const auto& cd : data.cooldowns) {
        if (cd.cooldownMs > 0) {
            cooldowns_.mergeSpell(cd.spellId, cd.cooldownMs / 1000.0f);
        }
        if (cd.categoryCooldownMs > 0) {
            uint32_t catId = cd.categoryId;
            if (catId == 0) {
                if (const auto* se = owner_.getSpellNameEntry(cd.spellId)) catId = se->category;
            }
            if (catId != 0) {
                cooldowns_.mergeCategory(catId, cd.categoryCooldownMs / 1000.0f);
            } else {
                cooldowns_.mergeSpell(cd.spellId, cd.categoryCooldownMs / 1000.0f);
            }
        }
    }

    owner_.loadCharacterConfig();

    // Sync login-time cooldowns into action bar slot overlays
    for (auto& slot : owner_.actionBarRef()) {
        if (slot.type == ActionBarSlot::SPELL && slot.id != 0) {
            const float rem = getSpellCooldown(slot.id);
            if (rem > 0.0f) {
                slot.cooldownTotal     = getSpellCooldownTotal(slot.id);
                slot.cooldownRemaining = rem;
            }
        } else if (slot.type == ActionBarSlot::ITEM && slot.id != 0) {
            const auto* qi = owner_.getItemInfo(slot.id);
            if (qi && qi->valid) {
                for (const auto& sp : qi->spells) {
                    if (sp.spellId == 0) continue;
                    const float rem = getSpellCooldown(sp.spellId);
                    if (rem > 0.0f) {
                        slot.cooldownTotal     = getSpellCooldownTotal(sp.spellId);
                        slot.cooldownRemaining = rem;
                        break;
                    }
                }
            }
        }
    }

    // Pre-load skill line DBCs
    owner_.loadSkillLineDbc();
    owner_.loadSkillLineAbilityDbc();

    LOG_INFO("Learned ", knownSpells_.size(), " spells");

    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
        // A crafting window's recipes are the spells that just changed, and
        // it refreshes on its own event rather than on that one.
        notifyProfessionWindows();
    }
}

// Whether a refusal answers the press sent with castCount. WotLK and TBC
// echo the press's castCount; Classic echoes nothing, so there a refusal is
// taken to answer the latest press.
bool SpellHandler::answersPress(const CastFailedData& data, uint8_t castCount) const {
    return isClassicLikeExpansion() ? castCount_ == castCount : data.castCount == castCount;
}

void SpellHandler::handleCastFailed(network::Packet& packet) {
    CastFailedData data;
    bool ok = owner_.getPacketParsers() ? owner_.getPacketParsers()->parseCastFailed(packet, data)
                                    : CastFailedParser::parse(packet, data);
    if (!ok) return;
    clearPendingCast();
    if (core::agentDiagnostics()) LOG_INFO("Own cast failed: spell=", data.spellId, " result=", static_cast<int>(data.result));

    if (spellclass::isFishingCast(data.spellId)) {
        const auto& movement = owner_.movementInfoRef();
        LOG_WARNING("Fishing cast failed: spell=", data.spellId,
                    " result=", static_cast<int>(data.result),
                    " pos=(", movement.x, ",", movement.y, ",", movement.z, ")",
                    " facing=", movement.orientation,
                    " selectedTarget=0x", std::hex, owner_.getTargetGuid(), std::dec);
    }

    const uint64_t gatherGoGuid = owner_.lastInteractedGoGuidRef();
    const bool gatherCast = gatherGoGuid != 0 && isGatherSpellId(data.spellId);
    // UNIT_SPELLCAST_STOP closes a UNIT_SPELLCAST_START: native 2.4.3 refuses
    // Ritual of Summoning without a target with FAILED alone.
    const bool started = casting_ && !castIsChannel_ && currentCastSpellId_ == data.spellId;

    casting_ = false;
    castIsChannel_ = false;
    currentCastSpellId_ = 0;
    clearPendingCast();
    // Only the refusal of the press that queued it: pressing it again while it
    // waits for the swing is refused, and the first is still queued.
    if (data.spellId == nextSwingSpellId_ && answersPress(data, nextSwingCastCount_)) nextSwingSpellId_ = 0;
    castTimeRemaining_ = 0.0f;
    // Refused before it ever repeated, so the start announced on the press
    // needs its stop: the server only cancels a repeat that was running. A
    // refused later press leaves the running one alone.
    const bool wasAutoShot = (data.spellId == 75u && autoRepeatSpellId_ == 75u);
    if (data.spellId != 0 && data.spellId == autoRepeatSpellId_ &&
        answersPress(data, autoRepeatCastCount_)) {
        autoRepeatSpellId_ = 0;
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("STOP_AUTOREPEAT_SPELL", {});
        }
    }
    // Server-side SPELL_FAILED_TOO_CLOSE (canonical 128, TBC 122) on Auto Shot (75):
    // when autoRangedCombat is enabled, switch directly to melee auto-attack even on
    // large raid bosses whose server-side deadzone exceeds standard client melee reach.
    constexpr uint8_t kSpellFailedTooClose = 128u;
    if (wasAutoShot && data.result == kSpellFailedTooClose &&
        owner_.getCombatHandler() && owner_.getCombatHandler()->canUseAutoRangedCombat()) {
        const uint64_t tgt = owner_.getTargetGuid();
        if (tgt != 0 && tgt != owner_.getPlayerGuid()) {
            owner_.getCombatHandler()->startAutoAttack(tgt, /*forceMelee=*/true);
        }
    }
    // The server cancels the GCD of a cast it refuses, so the guess goes too.
    // Not for a refused press during it: that press started no GCD.
    if (data.spellId == optimisticGcdSpellId_ && isGCDActive() &&
        answersPress(data, optimisticGcdCastCount_)) {
        gcdTotal_ = 0.0f;
        optimisticGcdSpellId_ = 0;
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
            owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
        }
    }
    owner_.lastInteractedGoGuidRef() = 0;
    owner_.pendingGameObjectInteractGuidRef() = 0;
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
    // Remove lingering precast visual effects and precast audio
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem())
            svs->cancelPrecastVisuals(owner_.resolveUnitRenderInstance(owner_.getPlayerGuid()));
    }
    queuedSpellId_ = 0;
    queuedSpellTarget_ = 0;

    // Show failure reason
    int powerType = -1;
    if (const auto sd = owner_.getSpellData(data.spellId);
        sd.powerType != 0 || sd.manaCost != 0 || sd.manaCostPct != 0 || sd.manaPerSecond != 0) {
        powerType = static_cast<int>(sd.powerType);
    } else if (auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        if (auto playerUnit = std::dynamic_pointer_cast<Unit>(playerEntity)) {
            powerType = playerUnit->getPowerType();
        }
    }
    if (data.result == kSpellFailedNotReady) {
        seedCooldownFromSpellInfo(data.spellId);
    }
    if (gatherCast && shouldDespawnGatherTarget(data.result)) {
        owner_.despawnGameObjectLocally(gatherGoGuid);
    }
    if (const std::string errMsg = castFailureText(owner_, data.spellId, data.result,
                                                      data.miscArg, data.miscArg2);
        !errMsg.empty()) {
        // Spell cast failures do not play Sound\Interface\Error.wav in TBC 2.4.3;
        // they play school SpellFizzle (SE:1424..1428) + vocal error speech.
        owner_.addUIError(errMsg, /*playUiErrorSound=*/false);
        if (data.spellId != 0) {
            if (auto* ch = owner_.getCombatHandler()) {
                ch->emitCombatLogCastFailed(owner_.getPlayerGuid(), data.spellId, errMsg);
            }
        }
    }

    // On screen and nowhere else. A cast failure went to the chat log as well
    // from here and from handleCastResult both, so the fix that took it out of
    // GameHandler::raiseUiError changed nothing that was being reported.
    playSpellFizzle(data.spellId);

    // Character speech response ("Not enough mana", "Not enough rage", "Spell is not ready yet", ...)
    // Overlap is gated by PlayerVoiceManager::isErrorSpeechPlaying() matching Wow.exe 0x7b8100.
    if (!gatherCast) {
        const auto* failedEntry = owner_.getSpellNameEntry(data.spellId);
        const bool isAbility = failedEntry && ((failedEntry->attr & 0x10u) != 0u);
        if (auto speech = errorSpeechForCastResult(data.spellId, data.result, powerType, isAbility))
            owner_.playErrorSpeech(*speech);
    }

    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("UNIT_SPELLCAST_FAILED", spellcastArgs("player", data.spellId));
        if (started) owner_.addonEventCallbackRef()("UNIT_SPELLCAST_STOP", spellcastArgs("player", data.spellId));
    }
    if (owner_.spellCastFailedCallbackRef()) owner_.spellCastFailedCallbackRef()(data.spellId);
}

void SpellHandler::handleSpellStart(network::Packet& packet) {
    SpellStartData data;
    if (!owner_.getPacketParsers()->parseSpellStart(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_SPELL_START, size=", packet.getSize());
        return;
    }
    LOG_DEBUG("SMSG_SPELL_START: caster=0x", std::hex, data.casterUnit, std::dec,
              " spell=", data.spellId, " castTime=", data.castTime,
              " target=0x", std::hex, data.targetGuid, std::dec);

    const bool rangedWeaponAttack = spellclass::isRangedWeaponAutoAttack(data.spellId);
    if (data.casterUnit == owner_.getPlayerGuid())
        clearPendingCast(data.spellId);

    if (data.casterUnit == owner_.getPlayerGuid() && owner_.rangedWeaponSwapCallbackRef()) {
        owner_.loadSpellNameCache();
        const auto it = owner_.spellNameCacheRef().find(data.spellId);
        const int32_t itemClass = (it != owner_.spellNameCacheRef().end()) ? it->second.equippedItemClass : -1;
        const uint32_t subClassMask = (it != owner_.spellNameCacheRef().end()) ? it->second.equippedItemSubClassMask : 0u;
        if (spellclass::drawsRangedWeaponOnCast(data.spellId, itemClass, subClassMask)) {
            owner_.rangedWeaponSwapCallbackRef()(true);
        }
    }

    // Track cast bar for any non-player caster
    if (data.casterUnit != owner_.getPlayerGuid() && data.castTime > 0 && !rangedWeaponAttack) {
        auto& s = unitCastStates_[data.casterUnit];
        s.casting        = true;
        s.isChannel      = false;
        s.spellId        = data.spellId;
        s.timeTotal      = data.castTime / 1000.0f;
        s.timeRemaining  = s.timeTotal;
        s.interruptible  = owner_.isSpellInterruptible(data.spellId);
        if (isControlledPetOrCharmGuid(data.casterUnit) && startPetGCDFromSpellInfo(data.spellId)) {
            notifyPetCooldownChanged();
        }
        if (owner_.spellCastAnimCallbackRef())
            owner_.spellCastAnimCallbackRef()(data.casterUnit, SpellAnimPhase::PRECAST, data.spellId);
    } else if (rangedWeaponAttack && owner_.spellCastAnimCallbackRef()) {
        // Auto Shot (75) sends SMSG_SPELL_START with castTime=0 ~500 ms before
        // SMSG_SPELL_GO while the caster draws and aims their ranged weapon.
        owner_.spellCastAnimCallbackRef()(data.casterUnit, SpellAnimPhase::PRECAST, data.spellId);
    }

    // Player's on-next-swing ability (Raptor Strike, Heroic Strike): a zero cast
    // time, then nothing until SMSG_SPELL_GO when the swing lands. Its button
    // stays lit for that wait.
    if (data.casterUnit == owner_.getPlayerGuid() && data.castTime == 0) {
        owner_.loadSpellNameCache();
        auto it = owner_.spellNameCacheRef().find(data.spellId);
        if (it != owner_.spellNameCacheRef().end() && isOnNextSwingSpell(it->second.attr)) {
            nextSwingSpellId_ = data.spellId;
            nextSwingCastCount_ = isClassicLikeExpansion() ? castCount_ : data.castCount;
        }
    }

    // Player's own cast
    if (data.casterUnit == owner_.getPlayerGuid() && data.castTime > 0 && !rangedWeaponAttack) {
        // Cancel pending GO retries
        owner_.pendingGameObjectLootRetriesRef().erase(
            std::remove_if(owner_.pendingGameObjectLootRetriesRef().begin(), owner_.pendingGameObjectLootRetriesRef().end(),
                [](const GameHandler::PendingLootRetry&) { return true; }),
            owner_.pendingGameObjectLootRetriesRef().end());

        casting_ = true;
        castIsChannel_ = false;
        currentCastSpellId_ = data.spellId;
        castTimeTotal_ = data.castTime / 1000.0f;
        castTimeRemaining_ = castTimeTotal_;
        castBarCaption_.reset();
        if (auto target = owner_.getEntityManager().getEntity(data.targetGuid);
            target && target->getType() == ObjectType::GAMEOBJECT) {
            const auto* info = owner_.getCachedGameObjectInfo(
                std::static_pointer_cast<GameObject>(target)->getEntry());
            if (info && info->hasData) {
                castBarCaption_ = openLockCastBarCaption(
                    owner_.services().assetManager, *info, data.spellId);
            }
        }
        castBarCaptionSpellId_ = data.spellId;

        if (owner_.spellCastAnimCallbackRef())
            owner_.spellCastAnimCallbackRef()(owner_.getPlayerGuid(), SpellAnimPhase::PRECAST, data.spellId);

        // Hearthstone: pre-load terrain at bind point
        const bool isHearthstone = (data.spellId == ITEM_ID_HEARTHSTONE ||
                                    data.spellId == SPELL_ID_HEARTHSTONE);
        if (isHearthstone && owner_.hasHomeBindRef() && owner_.hearthstonePreloadCallbackRef()) {
            owner_.hearthstonePreloadCallbackRef()(owner_.homeBindMapIdRef(), owner_.homeBindPosRef().x, owner_.homeBindPosRef().y, owner_.homeBindPosRef().z);
        }
    }

    // Fire UNIT_SPELLCAST_START, for a cast that takes time. Native 2.4.3 has
    // none for an instant spell: SENT, SUCCEEDED, STOP (Devotion Aura).
    if (owner_.addonEventCallbackRef() && !rangedWeaponAttack && data.castTime > 0) {
        std::string unitId = owner_.guidToUnitId(data.casterUnit);
        if (!unitId.empty()) {
            owner_.addonEventCallbackRef()("UNIT_SPELLCAST_START", spellcastArgs(unitId, data.spellId));
            // Whether the cast can be kicked, which the cast bar draws as a
            // shield around itself. This client already worked it out for the
            // cast it is tracking and kept it - so a boss casting something
            // uninterruptible looked exactly like one that could be stopped.
            //
            // After START, not before: the bar sets its shield up when the cast
            // begins and these only change the border, so arriving first would
            // be undone by the start it is describing.
            owner_.addonEventCallbackRef()(
                owner_.isSpellInterruptible(data.spellId)
                    ? "UNIT_SPELLCAST_INTERRUPTIBLE"
                    : "UNIT_SPELLCAST_NOT_INTERRUPTIBLE",
                {unitId});
        }
    }

    // Trigger cast visual effect (precast/cast kit M2) at the caster's position.
    // Every spell with a SpellVisual in Spell.dbc plays its authored PrecastKit.
    if (data.castTime > 0 && !rangedWeaponAttack) {
        triggerCastVisual(data.spellId, data.casterUnit, data.castTime);
    }
}

void SpellHandler::initiatePostCastCombat(const SpellGoData& data) {
    const auto cast = owner_.spellNameCacheRef().find(data.spellId);
    if (cast == owner_.spellNameCacheRef().end()) return;

    uint64_t target = data.targetGuid;
    if (target == 0 && !data.hitTargets.empty()) target = data.hitTargets.front();
    if (target == 0 && !data.missTargets.empty()) target = data.missTargets.front().targetGuid;
    if (target == 0 || target == owner_.getPlayerGuid()) return;

    // Spells with SPELL_ATTR_EX2_INITIATE_COMBAT_POST_CAST (Cheap Shot, Shiv,
    // Judgement, Ambush, Garrote, Backstab, Mutilate, Pounce, Ravage, Shred)
    // start melee auto-attack only after the server confirms SMSG_SPELL_GO.
    if (spellclass::initiatesMeleeAutoAttackPostCast(
            cast->second.attr, cast->second.attrEx, cast->second.attrEx2)) {
        if (!owner_.hasAutoAttackIntent() ||
            owner_.getCombatHandler()->getAutoAttackTargetGuid() != target) {
            owner_.startAutoAttack(target);
        }
    }

    // Ranged weapon abilities (SPELL_ATTR_USES_RANGED_SLOT without
    // SPELL_ATTR_CANCELS_AUTO_ATTACK_COMBAT: Arcane Shot, Aimed Shot, Steady Shot,
    // Multi-Shot, Stings, Concussive/Silencing/Distracting/Tranq Shot) automatically
    // initiate Auto Shot (75) on SMSG_SPELL_GO in native TBC 2.4.3.
    if (spellclass::initiatesRangedAutoShotPostCast(data.spellId, cast->second.attr) &&
        autoRepeatSpellId_ == 0 && hasKnownSpell(75u)) {
        castSpell(75u, target);
    }
}

void SpellHandler::handleSpellGo(network::Packet& packet) {
    SpellGoData data;
    if (!owner_.getPacketParsers()->parseSpellGo(packet, data)) return;
    const bool rangedWeaponAttack = spellclass::isRangedWeaponAutoAttack(data.spellId);

    bool casterFinishedTimedCast = false;
    if (data.casterUnit == owner_.getPlayerGuid()) {
        if (data.spellId == nextSwingSpellId_) nextSwingSpellId_ = 0;
        clearPendingCast(data.spellId);
        owner_.loadSpellNameCache();
        spellclass::RestChannelKind restKind = spellclass::RestChannelKind::NONE;
        auto spellNameIt = owner_.spellNameCacheRef().find(data.spellId);
        if (spellNameIt != owner_.spellNameCacheRef().end()) {
            // Successful tracking casts from any input path replace service tracking.
            const auto& auras = spellNameIt->second.effectAuraIds;
            if (std::any_of(std::begin(auras), std::end(auras),
                            [](uint32_t aura) { return aura == 44 || aura == 45; })) {
                addons::setStoredCVar("wowee_trackingservice", "0");
            }
            restKind = spellclass::classifyRestChannel(spellNameIt->second.name);
            if (spellclass::hasInebriateEffect(spellNameIt->second.effectIds, 3)) {
                restKind = spellclass::RestChannelKind::ALCOHOL;
            }
        }
        const bool restorationLoop = restKind == spellclass::RestChannelKind::FOOD ||
                                     restKind == spellclass::RestChannelKind::DRINK;
        // The real client sits itself when consuming food/water. Servers apply
        // the regen aura with AURA_INTERRUPT_FLAG_NOT_SEATED and remove it
        // immediately unless the client sends CMSG_STANDSTATECHANGE(SIT) -
        // without this the whole eat/drink presentation never starts.
        if (restorationLoop) {
            owner_.setStandState(1); // UNIT_STAND_STATE_SIT
        }
        // Start the cooldown the moment the cast lands, the way the real client
        // does. The server sends SMSG_SPELL_COOLDOWN only when it is correcting
        // a cooldown the client is expected to have worked out for itself, so
        // waiting for one meant most abilities showed no swirl at all - and the
        // hearthstone, whose thirty minutes live in its spell's category
        // recovery, showed none until you clicked it a second time and the
        // refusal seeded it.
        //
        // Anything at or under the global cooldown is ignored inside, and an
        // existing cooldown is left alone, so this cannot shorten one.
        //
        // Not for a spell whose cooldown waits for an event: Stealth's ten
        // seconds begin when stealth ends, at SMSG_COOLDOWN_EVENT.
        constexpr uint32_t kAttrCooldownOnEvent = 0x02000000;
        const auto cast = owner_.spellNameCacheRef().find(data.spellId);
        if (cast != owner_.spellNameCacheRef().end() && (cast->second.attr & kAttrCooldownOnEvent)) {
            cooldownEventPending_.insert(data.spellId);
        } else {
            seedCooldownFromSpellInfo(data.spellId);
        }

        // Ranged auto-attack spells (Auto Shot, Shoot, Throw) complete as timed
        // casts and are NOT classified as instant melee abilities, so trigger the
        // ranged shot animation explicitly here. Instant ranged weapon shots
        // (Arcane Shot, Serpent Sting, Concussive Shot, etc.) skip SMSG_SPELL_START
        // so draw the ranged weapon here as well.
        uint32_t sid = data.spellId;
        if (owner_.rangedWeaponSwapCallbackRef()) {
            const int32_t itemClass = (cast != owner_.spellNameCacheRef().end()) ? cast->second.equippedItemClass : -1;
            const uint32_t subClassMask = (cast != owner_.spellNameCacheRef().end()) ? cast->second.equippedItemSubClassMask : 0u;
            if (spellclass::drawsRangedWeaponOnCast(sid, itemClass, subClassMask)) {
                owner_.rangedWeaponSwapCallbackRef()(true);
            }
        }
        if (spellclass::isRangedWeaponAutoAttack(sid)) {
            if (owner_.meleeSwingCallbackRef()) owner_.meleeSwingCallbackRef()(sid, false);
            owner_.suppressNextMeleeSwingAnim();
            if (auto* ac = owner_.services().audioCoordinator) {
                if (auto* csm = ac->getCombatSoundManager()) {
                    uint32_t rangedSub = (sid == 5019u) ? 19u : ((sid == 2764u) ? 16u : 2u);
                    const auto& rngSlot = owner_.getInventory().getEquipSlot(EquipSlot::RANGED);
                    if (!rngSlot.empty()) {
                        if (const auto* info = owner_.getItemInfo(rngSlot.item.itemId); info && info->valid)
                            rangedSub = info->subClass;
                    }
                    csm->playRangedShot(rangedSub);
                }
            }
            if (data.ammoDisplayId == 0) {
                uint64_t projectileTarget = data.targetGuid;
                if (projectileTarget == 0 && !data.hitTargets.empty())
                    projectileTarget = data.hitTargets.front();
                if (projectileTarget == 0 && !data.missTargets.empty())
                    projectileTarget = data.missTargets.front().targetGuid;
                launchRangedWeaponProjectile(sid, projectileTarget);
            }
        }

        const bool wasInTimedCast = casting_ && (data.spellId == currentCastSpellId_);
        casterFinishedTimedCast = wasInTimedCast && !castIsChannel_;

        // The cast kit's animation plays once, timed and instant casts alike
        // (including melee special attacks, whose SpellVisualKit AnimID is
        // adapted to the equipped weapon in AnimationCallbackHandler). Ranged
        // auto-attacks animate through their own shot path; food/water sits
        // down instead (server kit packets schedule eating gestures).
        if (owner_.spellCastAnimCallbackRef()) {
            if (!rangedWeaponAttack && !restorationLoop)
                owner_.spellCastAnimCallbackRef()(owner_.getPlayerGuid(), SpellAnimPhase::CAST, data.spellId);
            else if (wasInTimedCast || rangedWeaponAttack)
                owner_.spellCastAnimCallbackRef()(owner_.getPlayerGuid(), SpellAnimPhase::STOP, data.spellId);
        }
        if (restKind == spellclass::RestChannelKind::POTION ||
            restKind == spellclass::RestChannelKind::ALCOHOL) {
            if (auto* audio = owner_.services().audioCoordinator) {
                if (auto* ui = audio->getUiSoundManager()) ui->playDrinking();
            }
        }

        LOG_DEBUG("[GO-DIAG] SPELL_GO: spellId=", data.spellId,
                    " casting=", casting_, " currentCast=", currentCastSpellId_,
                    " wasInTimedCast=", wasInTimedCast,
                    " lastGoGuid=0x", std::hex, owner_.lastInteractedGoGuidRef(),
                    " pendingGoGuid=0x", owner_.pendingGameObjectInteractGuidRef(), std::dec);

        casting_ = false;
        castIsChannel_ = false;
        currentCastSpellId_ = 0;
        castTimeRemaining_ = 0.0f;
        castTimeTotal_ = 0.0f;

        // Open-lock/gather spell effects open loot on the server. A second
        // CMSG_LOOT races that response and is rejected as already looting.
        // Clear the GO interaction guard so future cancelCast() calls work
        // normally. Without this, pendingGameObjectInteractGuid_ stays stale
        // and suppresses CMSG_CANCEL_CAST for ALL subsequent spell casts.
        owner_.pendingGameObjectInteractGuidRef() = 0;

        // The player's own cast reports success before the cast bar stops, and
        // a craft queue sends its next cast after both: 2.4.3 Linen Bandage x3
        // fires UNIT_SPELLCAST_SUCCEEDED, UNIT_SPELLCAST_STOP, the next
        // UNIT_SPELLCAST_SENT, then UPDATE_TRADESKILL_RECAST.
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SUCCEEDED", spellcastArgs("player", data.spellId));
        if (owner_.addonEventCallbackRef() && !rangedWeaponAttack)
            owner_.addonEventCallbackRef()("UNIT_SPELLCAST_STOP", spellcastArgs("player", data.spellId));

        initiatePostCastCombat(data);

        // Craft queue: re-cast if more crafts remaining
        if (craftQueueRemaining_ > 0 && craftQueueSpellId_ == data.spellId) {
            --craftQueueRemaining_;
            if (craftQueueRemaining_ > 0) {
                LOG_INFO("Craft queue: re-casting spell=", craftQueueSpellId_,
                         " remaining=", craftQueueRemaining_);
                castSpell(craftQueueSpellId_, 0);
                // The count changed, and the trade skill frame only reads it
                // when told to: UPDATE_TRADESKILL_RECAST is what makes its
                // quantity box count down. After the next cast is sent, and
                // not after the last craft (2.4.3, Linen Bandage x3).
                owner_.fireAddonEvent("UPDATE_TRADESKILL_RECAST", {});
            } else {
                craftQueueSpellId_ = 0;
            }
            // Then the cooldowns, every craft, before the loot line.
            owner_.fireAddonEvent("SPELL_UPDATE_COOLDOWN", {});
        }
        // Spell queue: fire the next queued spell
        else if (queuedSpellId_ != 0) {
            uint32_t nextSpell  = queuedSpellId_;
            uint64_t nextTarget = queuedSpellTarget_;
            queuedSpellId_     = 0;
            queuedSpellTarget_ = 0;
            LOG_INFO("Spell queue: firing queued spellId=", nextSpell);
            castSpell(nextSpell, nextTarget);
        }
    } else {
        // Pet and possessed casts also seed their own Spell.dbc recovery/category
        // cooldowns and Pet GCD on SMSG_SPELL_GO (e.g. Felhunter Devour Magic cat=12,
        // Voidwalker Suffering cat=84, Hunter pet Claw GCD).
        if (isControlledPetOrCharmGuid(data.casterUnit)) {
            owner_.loadSpellNameCache();
            constexpr uint32_t kAttrCooldownOnEvent = 0x02000000;
            const auto cast = owner_.spellNameCacheRef().find(data.spellId);
            if (cast != owner_.spellNameCacheRef().end() && (cast->second.attr & kAttrCooldownOnEvent)) {
                cooldownEventPending_.insert(data.spellId);
                if (startPetGCDFromSpellInfo(data.spellId)) {
                    notifyPetCooldownChanged();
                }
            } else {
                seedCooldownFromSpellInfo(data.spellId, /*isPet=*/true);
            }
        }
        // Other casters, timed or instant (including Auto Shot): the cast animation, once.
        if (owner_.spellCastAnimCallbackRef())
            owner_.spellCastAnimCallbackRef()(data.casterUnit, SpellAnimPhase::CAST, data.spellId);
    }

    // Launch physical ammo projectiles from SMSG_SPELL_GO CAST_FLAG_AMMO AFTER
    // the caster's ranged weapon swap and shot animation have been triggered so
    // the projectile leaves the unsheathed ranged weapon / release hand rather
    // than a stale pre-shot pose.
    if (data.ammoDisplayId != 0) launchAmmoProjectile(data);

    // Clear unit cast bar and retire any precast visuals for a timed cast
    // that just completed (local or remote), before CastKit spawns below.
    if (data.casterUnit != owner_.getPlayerGuid()) {
        if (const auto it = unitCastStates_.find(data.casterUnit);
            it != unitCastStates_.end() && it->second.casting && !it->second.isChannel &&
            it->second.spellId == data.spellId) {
            casterFinishedTimedCast = true;
        }
    }
    unitCastStates_.erase(data.casterUnit);
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem()) {
            const uint32_t casterInstance = owner_.resolveUnitRenderInstance(data.casterUnit);
            if (casterFinishedTimedCast) {
                svs->cancelPrecastVisuals(casterInstance);
            } else {
                // Remote unitCastStates_ expires at t == castTime while precast visuals
                // carry kPrecastGraceSec for network/server-tick jitter. If SMSG_SPELL_GO
                // arrives after the client timer hit 0, still retire the matching precast
                // immediately instead of letting it burn through the 2s grace window.
                svs->cancelPrecastVisuals(casterInstance, data.spellId);
            }
        }
    }

    // Miss combat text
    if (!data.missTargets.empty()) {
        const uint64_t spellCasterGuid = data.casterUnit != 0 ? data.casterUnit : data.casterGuid;
        const bool playerIsCaster = (spellCasterGuid == owner_.getPlayerGuid());

        for (const auto& m : data.missTargets) {
            const bool petIsCaster = owner_.getPetGuid() != 0 && spellCasterGuid == owner_.getPetGuid();
            if (!playerIsCaster && !petIsCaster && m.targetGuid != owner_.getPlayerGuid()) {
                continue;
            }
            CombatTextEntry::Type ct = combatTextTypeFromSpellMissInfo(m.missType);
            const uint32_t schoolMask = owner_.getSpellSchoolMask(data.spellId);
            const bool emitUnitCombat = (ct != CombatTextEntry::IMMUNE);
            owner_.addCombatText(ct, 0, data.spellId, playerIsCaster, 0, spellCasterGuid, m.targetGuid,
                                 schoolMask, false, emitUnitCombat);
        }
    }

    // Fire UNIT_SPELLCAST_SUCCEEDED (the player's own went out above)
    if (owner_.addonEventCallbackRef() && data.casterUnit != owner_.getPlayerGuid()) {
        std::string unitId = owner_.guidToUnitId(data.casterUnit);
        if (!unitId.empty())
            owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SUCCEEDED", spellcastArgs(unitId, data.spellId));
    }

    // Trigger spell visual effects: cast kit at caster + impact kit at each hit target.
    // Driven by Spell.dbc SpellVisualID for all non-ranged-auto spells (including racials).
    bool launchedGroundMissile = false;
    if (!rangedWeaponAttack) {
        uint32_t visualId = resolveSpellVisualId(data.spellId);
        if (visualId != 0) {
            // Cast-complete visual at caster (for instant spells that skip SPELL_START)
            glm::vec3 casterPos;
            if (resolveUnitPosition(data.casterUnit, casterPos)) {
                if (auto* renderer = owner_.services().renderer) {
                    if (auto* svs = renderer->getSpellVisualSystem()) {
                        // The cast kit's beam runs to every target the spell
                        // went to, hit or missed (Forked Lightning 38145 missed
                        // both players and drew to both), else to its
                        // destination (Wrath of the Astromancer 42784).
                        const uint32_t destAttach = svs->beamDestinationAttachment(visualId);
                        std::vector<rendering::SpellVisualSystem::ChainEnd> ends;
                        auto addEnd = [&](uint64_t guid) {
                            glm::vec3 position;
                            if (guid == 0 || guid == data.casterUnit || !resolveUnitPosition(guid, position)) {
                                LOG_DEBUG("SpellVisual: cast beam end 0x", std::hex, guid, std::dec,
                                          " skipped (caster, none or position unknown)");
                                return;
                            }
                            ends.push_back({owner_.resolveUnitRenderInstance(guid), position, destAttach});
                        };
                        for (const auto& tgt : data.hitTargets) addEnd(tgt);
                        for (const auto& miss : data.missTargets) addEnd(miss.targetGuid);
                        if (ends.empty() && data.destination)
                            ends.push_back({0, core::coords::canonicalToRender(
                                core::coords::serverToCanonical(*data.destination)), destAttach});
                        // A spell whose effect jumps between targets (EffectChainTarget
                        // above 1) runs its beam caster -> first target -> second ...
                        // in the packet's hit order, as native Mother Shahraz's
                        // Sinister Beam 40859 (chain targets 10); others fan out
                        // from the caster.
                        bool chained = false, channelled = false;
                        bool hasInstantAreaDest = true;
                        owner_.loadSpellNameCache();
                        if (const auto spell = owner_.spellNameCacheRef().find(data.spellId);
                            spell != owner_.spellNameCacheRef().end()) {
                            for (uint32_t jumps : spell->second.effectChainTargets) chained |= jumps > 1;
                            // SPELL_ATTR_EX_IS_CHANNELED (0x4) / IS_SELF_CHANNELED (0x40)
                            channelled = (spell->second.attrEx & 0x44u) != 0;
                            hasInstantAreaDest = rendering::spellHasInstantAreaDestination(
                                spell->second.targetFlags,
                                {spell->second.implicitTargetsA[0],
                                 spell->second.implicitTargetsA[1],
                                 spell->second.implicitTargetsA[2]},
                                {spell->second.implicitTargetsB[0],
                                 spell->second.implicitTargetsB[1],
                                 spell->second.implicitTargetsB[2]});
                        }
                        // A jumping channel's beam runs on through its other
                        // targets, hit or missed, in packet order: Jeklik's
                        // Mind Flay 23953 at two stunned Bloodwarder
                        // Vindicators (SMSG_SPELL_GO: 0 hits, 2 misses) ran
                        // on to the second natively.
                        if (chained && channelled) {
                            std::vector<uint64_t> targets = data.hitTargets;
                            for (const auto& miss : data.missTargets) targets.push_back(miss.targetGuid);
                            svs->setChannelTargets(data.casterUnit, data.spellId, std::move(targets));
                        }
                        svs->playCastKit(visualId, casterPos,
                                         owner_.resolveUnitRenderInstance(data.casterUnit), ends, chained,
                                         std::max(0.0f, getSpellDuration(data.spellId)));
                        // Only a spell that hit someone: Drums of Battle 35476
                        // cast by a game master hit nobody and showed no wolf
                        // head in the original; Drums of Restoration 35478
                        // hitting its caster and a party member did.
                        if (!data.hitTargets.empty())
                            svs->playCasterImpactKit(visualId, casterPos,
                                                     owner_.resolveUnitRenderInstance(data.casterUnit));
                        if (data.destination && hasInstantAreaDest)
                            svs->playInstantAreaKit(visualId, core::coords::canonicalToRender(
                                core::coords::serverToCanonical(*data.destination)));
                    }
                }
            }
            if (data.destination) {
                if (auto* renderer = owner_.services().renderer) {
                    if (auto* svs = renderer->getSpellVisualSystem()) {
                        const glm::vec3 destination = core::coords::canonicalToRender(
                            core::coords::serverToCanonical(*data.destination));
                        // A ground-destination missile (TARGET_FLAG_DEST_LOCATION) flies
                        // once to the destination point and plays ImpactAreaKit + per-hit
                        // impacts on landing: Telonicus Bomb 37036 (visual 148, destAtt 2,
                        // parabolic arc to feet), Rough Copper Bomb 4064 (visual 3819),
                        // Supremus Volcanic Geyser 40118 (visual 9466), and Hyjal Infernal
                        // 32148 (visual 7920).
                        const float speed = resolveSpellMissileSpeed(data.spellId);
                        glm::vec3 start;
                        const bool missile = svs->hasSpellMissile(visualId) &&
                            rendering::isValidSpellMissileSpeed(speed) &&
                            resolveUnitPosition(data.casterUnit, start);
                        if (!missile) {
                            svs->playImpactAreaKit(visualId, destination);
                        } else {
                            const uint32_t casterInst = owner_.resolveUnitRenderInstance(data.casterUnit);
                            auto* characters = renderer->getCharacterRenderer();
                            const auto* casterModel = (characters && casterInst)
                                ? characters->getInstanceModelData(casterInst) : nullptr;
                            const auto attachments = svs->missileAttachments(visualId);
                            const auto origin = rendering::resolveSpellLaunchOrigin(
                                casterModel, svs->castAnimation(visualId),
                                attachments ? attachments->launch : -1, /*skipReleaseDelay=*/false);
                            if (characters && casterInst != 0) {
                                glm::mat4 transform(1.0f);
                                if (origin.source == rendering::SpellLaunchOrigin::Source::EventBone &&
                                    characters->getBonePointTransform(casterInst, origin.bone, origin.localOffset, transform)) {
                                    start = glm::vec3(transform[3]);
                                } else if (origin.source == rendering::SpellLaunchOrigin::Source::Attachment) {
                                    const auto candidates = rendering::beamAttachmentFallbacks(origin.attachmentId);
                                    for (size_t i = 0; i < candidates.count; ++i) {
                                        if (characters->getAttachmentTransform(casterInst, candidates.ids[i], transform)) {
                                            start = glm::vec3(transform[3]);
                                            break;
                                        }
                                    }
                                }
                            }
                            std::function<void()> onArrive;
                            if (!data.hitTargets.empty()) {
                                const uint32_t spellIdCopy = data.spellId;
                                const auto hitCopy = data.hitTargets;
                                onArrive = [this, spellIdCopy, hitCopy]() {
                                    for (const auto& tgt : hitCopy) {
                                        if (tgt != 0) triggerImpactVisual(spellIdCopy, tgt);
                                    }
                                };
                            }
                            const uint32_t destAttach = attachments
                                ? rendering::missileDestinationAttachmentToM2Id(attachments->destination)
                                : rendering::kAttachBaseId;
                            launchedGroundMissile = svs->playSpellMissile(
                                visualId, start, destination, speed, origin.launchDelaySeconds,
                                /*impactAtEnd=*/false, /*areaImpactAtEnd=*/true,
                                /*resistEffectAtEnd=*/false, std::move(onArrive), casterInst, origin,
                                /*targetInstanceId=*/0, destAttach);
                            if (!launchedGroundMissile) {
                                svs->playImpactAreaKit(visualId, destination);
                            }
                        }
                    }
                }
            }
            // The missile, where the spell has one, and the impact at each hit
            // target - played by the missile when it lands, or straight away
            // for a spell that does not fly.
            if (!launchedGroundMissile) {
                for (const auto& tgt : data.hitTargets) {
                    if (tgt == 0) continue;
                    if (!launchSpellMissile(data.spellId, visualId, data.casterUnit, tgt,
                                            /*impactAtEnd=*/true)) {
                        triggerImpactVisual(data.spellId, tgt);
                    }
                }
            }
        }
    }

    // Missed/resisted/dodged/immune/reflected targets:
    // - Missile spells fly to the victim and, at arrival, play HARDCODED Resist
    //   Spell (3207, spells\resist_immune_effect.m2) facing the caster plus the
    //   victim's reaction animation (Dodge/Parry/ShieldBlock), or bounce the
    //   missile back to the caster on SPELL_MISS_REFLECT.
    // - Non-missile spells (instant magic, periodic aura pulses like Fire Shield
    //   11968, melee abilities, ranged ammo) play a victim animation only for
    //   explicit physical defensive outcomes (Dodge/Parry/Block); Resist, Immune,
    //   Miss, Evade, Deflect, Reflect, and Absorb leave the victim still.
    if (!data.missTargets.empty()) {
        const uint64_t casterGuid = data.casterUnit != 0 ? data.casterUnit : data.casterGuid;
        const uint32_t visualId = rangedWeaponAttack ? 0 : resolveSpellVisualId(data.spellId);
        for (const auto& miss : data.missTargets) {
            if (miss.targetGuid == 0) continue;
            bool missileLaunched = false;
            if (visualId != 0 && !launchedGroundMissile) {
                const bool resistFx = spellMissShowsResistEffect(miss.missType);
                const auto missileReaction = GameHandler::spellMissHitReaction(miss.missType, /*hasMissile=*/true);
                const uint32_t spellId = data.spellId;
                const uint64_t victimGuid = miss.targetGuid;
                const uint8_t missType = miss.missType;
                const uint8_t reflectResult = miss.reflectResult;
                std::function<void()> onArrive;
                if (missileReaction || missType == SpellMissInfo::REFLECT) {
                    onArrive = [this, casterGuid, victimGuid, spellId, visualId,
                                missType, reflectResult, missileReaction]() {
                        if (missileReaction && owner_.hitReactionCallbackRef())
                            owner_.hitReactionCallbackRef()(casterGuid, victimGuid, *missileReaction);
                        if (missType == SpellMissInfo::REFLECT &&
                            casterGuid != 0 && casterGuid != victimGuid) {
                            const bool reflectHit = (reflectResult == SpellMissInfo::NONE);
                            const bool reflectResistFx =
                                !reflectHit && spellMissShowsResistEffect(reflectResult);
                            const auto reflectReaction =
                                !reflectHit ? GameHandler::spellMissHitReaction(reflectResult, /*hasMissile=*/true)
                                            : std::nullopt;
                            std::function<void()> onReflectArrive;
                            if (reflectReaction) {
                                onReflectArrive = [this, victimGuid, casterGuid, reflectReaction]() {
                                    if (owner_.hitReactionCallbackRef())
                                        owner_.hitReactionCallbackRef()(victimGuid, casterGuid, *reflectReaction);
                                };
                            }
                            if (!launchSpellMissile(spellId, visualId, victimGuid, casterGuid,
                                                    /*impactAtEnd=*/reflectHit, reflectResistFx,
                                                    std::move(onReflectArrive),
                                                    /*skipReleaseDelay=*/true)) {
                                if (reflectHit) {
                                    triggerImpactVisual(spellId, casterGuid);
                                } else if (reflectReaction && owner_.hitReactionCallbackRef()) {
                                    owner_.hitReactionCallbackRef()(victimGuid, casterGuid, *reflectReaction);
                                }
                            }
                        }
                    };
                }
                missileLaunched = launchSpellMissile(
                    spellId, visualId, casterGuid, victimGuid,
                    /*impactAtEnd=*/false, resistFx, std::move(onArrive));
            }
            if (!missileLaunched) {
                if (const auto reaction = GameHandler::spellMissHitReaction(miss.missType, /*hasMissile=*/false);
                    reaction && owner_.hitReactionCallbackRef()) {
                    owner_.hitReactionCallbackRef()(casterGuid, miss.targetGuid, *reaction);
                }
                if (miss.missType == SpellMissInfo::REFLECT &&
                    miss.reflectResult == SpellMissInfo::NONE &&
                    visualId != 0 && casterGuid != 0 && casterGuid != miss.targetGuid) {
                    triggerImpactVisual(data.spellId, casterGuid);
                }
            }
        }
    }
}

void SpellHandler::handleSpellCooldown(network::Packet& packet) {
    const bool isClassicFormat = isClassicLikeExpansion();

    if (!packet.hasRemaining(8)) return;
    const uint64_t guid = packet.readUInt64();
    const bool isPet = isControlledPetOrCharmGuid(guid);

    uint8_t flags = 0;
    if (!isClassicFormat) {
        if (!packet.hasRemaining(1)) return;
        flags = packet.readUInt8();
    }

    auto& state = isPet ? petCooldowns_ : cooldowns_;
    owner_.loadSpellNameCache();

    const size_t entrySize = isClassicFormat ? 12u : 8u;
    while (packet.getRemainingSize() >= entrySize) {
        uint32_t spellId    = packet.readUInt32();
        uint32_t cdItemId   = 0;
        if (isClassicFormat) cdItemId = packet.readUInt32();
        uint32_t cooldownMs = packet.readUInt32();

        float seconds = cooldownMs / 1000.0f;

        // spellId=0 is the Global Cooldown marker
        if (spellId == 0 && cooldownMs > 0 && cooldownMs <= 2000) {
            if (isPet) {
                petGcdTotal_ = seconds;
                petGcdStartedAtSec_ = core::appTimeSeconds();
                petGcdWasActive_ = true;
            } else {
                gcdTotal_ = seconds;
                gcdStartedAt_ = std::chrono::steady_clock::now();
            }
            continue;
        }

        // CMaNGOS Creature::AddCooldown sends recTime=0 with FLAG_INCLUDE_GCD for
        // pet abilities whose cooldown lives in CategoryRecoveryTime (e.g. Devour Magic)
        // or whose only cooldown is the Pet GCD (e.g. Claw, Firebolt, Waterbolt).
        if (isPet && cooldownMs == 0 && (flags & 0x1u) != 0) {
            seedCooldownFromSpellInfo(spellId, /*isPet=*/true);
            continue;
        }
        if (isPet && (flags & 0x1u) != 0 && !isPetGCDActive()) {
            startPetGCDFromSpellInfo(spellId);
        }

        const auto* se = owner_.getSpellNameEntry(spellId);
        const uint32_t catId = se ? se->category : 0u;
        const float dbcSpellTotal = (se && se->recoveryMs > 0) ? (se->recoveryMs / 1000.0f) : 0.0f;
        const float dbcCatTotal = (se && se->categoryRecoveryMs > 0) ? (se->categoryRecoveryMs / 1000.0f) : 0.0f;
        state.mergeSpell(spellId, seconds, dbcSpellTotal);
        if (catId != 0 && se && se->categoryRecoveryMs > 0 && cooldownMs > 0) {
            // If this spell's cooldown is a category cooldown, propagate to category siblings.
            state.mergeCategory(catId, seconds, dbcCatTotal);
        }

        if (!isPet) {
            syncActionBarCooldowns(spellId, catId);
            if (cdItemId != 0) {
                for (auto& slot : owner_.actionBarRef()) {
                    if (slot.type != ActionBarSlot::ITEM || slot.id != cdItemId) continue;
                    float prevRemaining = slot.cooldownRemaining;
                    float merged = mergeCooldownSeconds(slot.cooldownRemaining, seconds);
                    slot.cooldownRemaining = merged;
                    if (slot.cooldownTotal <= 0.0f || prevRemaining <= 0.0f) {
                        slot.cooldownTotal = seconds;
                    } else {
                        slot.cooldownTotal = std::max(slot.cooldownTotal, merged);
                    }
                }
            }
        }
    }
    LOG_DEBUG("handleSpellCooldown: parsed for ",
              isClassicFormat ? "Classic" : "TBC/WotLK",
              isPet ? " (pet)" : " (player)");
    if (isPet) {
        notifyPetCooldownChanged();
    } else if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
        owner_.addonEventCallbackRef()("BAG_UPDATE_COOLDOWN", {});
        owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
    }
}

void SpellHandler::handleCooldownEvent(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t spellId = packet.readUInt32();
    uint64_t guid = 0;
    if (packet.hasRemaining(8))
        guid = packet.readUInt64();
    const bool isPet = isControlledPetOrCharmGuid(guid);
    // The event starts the cooldown the cast left waiting (CMaNGOS
    // Player::AddCooldown: "send cooldown event to start cd client side").
    // Native 2.4.3: Stealth shows its 10 s sweep from the moment stealth ends.
    cooldownEventPending_.erase(spellId);
    const auto* se = owner_.getSpellNameEntry(spellId);
    const uint32_t catId = se ? se->category : 0u;
    (isPet ? petCooldowns_ : cooldowns_).clear(spellId, catId);
    if (!isPet) {
        syncActionBarCooldowns(spellId, catId);
    }
    seedCooldownFromSpellInfo(spellId, isPet);
    if (isPet) {
        notifyPetCooldownChanged();
    } else if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
        owner_.addonEventCallbackRef()("BAG_UPDATE_COOLDOWN", {});
        owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
    }
}

/// Keep the by-guid copy of a unit's auras in step with the target view.
///
/// Every unit but the player is kept by guid as well, because that is the only
/// list a party or raid frame can reach: UnitBuff("party1", i) resolves a guid
/// and asks for it. Updates for a unit that happened to be the current target
/// went to the target's own list *instead* of that one, and the target's list
/// is emptied the moment the target changes.
///
/// So a healer watching a party member lost their buffs from the party frame as
/// soon as they clicked on them, and a buff cast on them while they were
/// targeted never appeared there at all - which reads exactly like the buff
/// being cancelled, or never landing.
void SpellHandler::restoreTargetAuras(uint64_t guid) {
    if (guid == owner_.getPlayerGuid()) targetAuras_ = playerAuras_;
    else if (const auto* cached = getUnitAuras(guid)) targetAuras_ = *cached;
    else clearTargetAuras();
}

void SpellHandler::mirrorAurasByGuid(uint64_t guid, const std::vector<AuraSlot>& auras) {
    if (guid == 0 || guid == owner_.getPlayerGuid()) return;
    auto& cached = unitAurasCache_[guid];
    if (&cached != &auras) cached = auras;
    if (guid == owner_.getTargetGuid()) targetAuras_ = cached;
}

void SpellHandler::handleAuraUpdate(network::Packet& packet, bool isAll) {
    AuraUpdateData data;
    if (!owner_.getPacketParsers()->parseAuraUpdate(packet, data, isAll)) return;

    std::vector<AuraSlot>* auraList = nullptr;
    if (data.guid == owner_.getPlayerGuid()) {
        auraList = &playerAuras_;
    } else if (data.guid == owner_.getTargetGuid()) {
        auraList = &targetAuras_;
    }
    if (data.guid != 0 && data.guid != owner_.getPlayerGuid() && data.guid != owner_.getTargetGuid()) {
        auraList = &unitAurasCache_[data.guid];
    }

    if (auraList) {
        if (isAll) {
            auraList->clear();
        }
        uint64_t nowMs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        // Grow once to fit the highest slot, instead of push_back-in-a-loop per update.
        if (!data.updates.empty()) {
            size_t maxSlot = 0;
            for (const auto& [slot, aura] : data.updates) {
                if (slot > maxSlot) maxSlot = slot;
            }
            if (auraList->size() <= maxSlot) {
                auraList->resize(maxSlot + 1);
            }
        }
        for (auto [slot, aura] : data.updates) {
            if (!isAll && !isClassicLikeExpansion()) {
                if (auto* ch = owner_.getCombatHandler()) {
                    const AuraSlot& oldA = (*auraList)[slot];
                    if (oldA.spellId != 0 && aura.spellId != oldA.spellId) {
                        ch->emitCombatLogAuraEvent(CombatLogSubevent::AuraRemoved,
                                                   oldA.casterGuid, data.guid,
                                                   oldA.spellId, (oldA.flags & 0x80u) != 0);
                    }
                    if (aura.spellId != 0 && aura.spellId != oldA.spellId) {
                        ch->emitCombatLogAuraEvent(CombatLogSubevent::AuraApplied,
                                                   aura.casterGuid, data.guid,
                                                   aura.spellId, (aura.flags & 0x80u) != 0);
                    } else if (aura.spellId != 0 && aura.spellId == oldA.spellId &&
                               aura.charges != oldA.charges) {
                        ch->emitCombatLogAuraEvent(aura.charges > oldA.charges
                                                       ? CombatLogSubevent::AuraAppliedDose
                                                       : CombatLogSubevent::AuraRemovedDose,
                                                   aura.casterGuid, data.guid,
                                                   aura.spellId, (aura.flags & 0x80u) != 0,
                                                   static_cast<int32_t>(aura.charges));
                    }
                }
            }
            if (aura.durationMs >= 0) {
                aura.receivedAtMs = nowMs;
            }
            (*auraList)[slot] = aura;
        }
        mirrorAurasByGuid(data.guid, *auraList);

        if (owner_.addonEventCallbackRef()) {
            std::string unitId;
            if (data.guid == owner_.getPlayerGuid()) unitId = "player";
            else if (data.guid == owner_.getTargetGuid()) unitId = "target";
            else if (data.guid == owner_.focusGuidRef()) unitId = "focus";
            else if (data.guid == owner_.petGuidRef()) unitId = "pet";
            if (!unitId.empty()) {
                owner_.addonEventCallbackRef()("UNIT_AURA", {unitId});
                // A 1.12 interface listens for this rather than for
                // UNIT_AURA, and it carries no unit: buffframe.lua
                // re-reads the player's whole list when it arrives.
                if (unitId == "player") {
                    owner_.addonEventCallbackRef()("PLAYER_AURAS_CHANGED", {});
                }
            }
            // Outside that, and indented to say so. It reads the same name and
            // tests it again, so the behaviour is unchanged - but it was
            // written as though the check above guarded it, which is the shape
            // that hid a call to a null callback elsewhere in this file.
            if (unitId == "player") owner_.announceCompanionChange();
        }

        // Mount aura detection
        if (data.guid == owner_.getPlayerGuid() && owner_.currentMountDisplayIdRef() != 0 && owner_.mountAuraSpellIdRef() == 0) {
            for (const auto& [slot, aura] : data.updates) {
                if (!aura.isEmpty() && aura.maxDurationMs < 0 && aura.casterGuid == owner_.getPlayerGuid()) {
                    owner_.mountAuraSpellIdRef() = aura.spellId;
                    LOG_INFO("Mount aura detected from aura update: spellId=", aura.spellId);
                }
            }
        }

        // Sprint aura detection - check if any sprint/dash speed buff is active
        if (data.guid == owner_.getPlayerGuid() && owner_.sprintAuraCallbackRef()) {
            static constexpr uint32_t sprintSpells[] = {
                2983, 8696, 11305,   // Rogue Sprint (ranks 1-3)
                1850, 9821, 33357,   // Druid Dash (ranks 1-3)
                36554,               // Shadowstep (speed component)
                68992, 68991,        // Darkflight (worgen racial)
                58984,               // Aspect of the Pack speed 
            };
            bool hasSprint = false;
            for (const auto& a : playerAuras_) {
                if (a.isEmpty()) continue;
                for (uint32_t sid : sprintSpells) {
                    if (a.spellId == sid) { hasSprint = true; break; }
                }
                if (hasSprint) break;
            }
            owner_.sprintAuraCallbackRef()(hasSprint);
        }

        if (data.guid == owner_.getPlayerGuid()) {
            refreshRestorationFromPlayerAuras();
        }
    }
}

void SpellHandler::handleLearnedSpell(network::Packet& packet) {
    const bool classicSpellId = isClassicLikeExpansion();
    const size_t minSz = classicSpellId ? 2u : 4u;
    if (packet.getRemainingSize() < minSz) return;
    uint32_t spellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();

    const bool alreadyKnown = knownSpells_.count(spellId) > 0;
    uint32_t upgradeFromSpellId = 0;
    if (!alreadyKnown) {
        loadSpellNameCache();
        const auto& cache = owner_.spellNameCacheRef();
        spellclass::SpellRankInfo scratch;
        upgradeFromSpellId = spellclass::findActionBarRankUpgradeSource(
            spellId, knownSpells_,
            [&cache, &scratch](uint32_t id) -> const spellclass::SpellRankInfo* {
                const auto it = cache.find(id);
                if (it == cache.end()) return nullptr;
                scratch.name = it->second.name;
                scratch.rank = it->second.rank;
                return &scratch;
            });
    }
    knownSpells_.insert(spellId);
    LOG_INFO("Learned spell: ", spellId, alreadyKnown ? " (already known, skipping chat)" : "");
    if (isPreWotlk()) {
        loadTalentDbc();
        syncPreWotlkTalentsFromKnownSpells();
    }
    // Native 2.4.3 upgrades action bar slots holding the previous highest known
    // rank to the newly learned higher rank, emitting ACTIONBAR_SLOT_CHANGED and
    // CMSG_SET_ACTION_BUTTON before the learned chat line and SPELLS_CHANGED.
    if (upgradeFromSpellId != 0) {
        upgradeActionBarSpell(upgradeFromSpellId, spellId);
    }

    // Check if this spell corresponds to a talent rank
    bool isTalentSpell = false;
    for (const auto& [talentId, talent] : talentCache_) {
        for (int rank = 0; rank < 5; ++rank) {
            if (talent.rankSpells[rank] == spellId) {
                uint8_t newRank = rank + 1;
                learnedTalents_[activeTalentSpec_][talentId] = newRank;
                LOG_INFO("Talent learned: id=", talentId, " rank=", (int)newRank,
                         " (spell ", spellId, ") in spec ", (int)activeTalentSpec_);
                isTalentSpell = true;
                if (owner_.addonEventCallbackRef()) {
                    owner_.addonEventCallbackRef()("CHARACTER_POINTS_CHANGED", {"0", "0"});
                    owner_.addonEventCallbackRef()("PLAYER_TALENT_UPDATE", {});
                }
                break;
            }
        }
        if (isTalentSpell) break;
    }

    // LEARNED_SPELL_IN_TAB carries the 1-based tab the spell went to (2.4.3:
    // Pick Lock 1, Sinister Strike 3 on a rogue), and neither it nor
    // SPELLS_CHANGED fires for a spell without a spellbook entry (a talent rank).
    // 2.4.3 order (_experiments/20261117T203052Z.trainer_skill_headers):
    // the learn line, SPELLS_CHANGED, LEARNED_SPELL_IN_TAB <tab>, then
    // TRAINER_UPDATE while a trainer is open - also for a rank whose line
    // SMSG_SUPERCEDED_SPELL already printed, so its next rank turns green.
    // Talents print nothing; a recipe has no spellbook entry and raises no
    // spellbook events.
    const auto& fire = owner_.addonEventCallbackRef();
    if (!alreadyKnown && !isTalentSpell) {
        if (const std::string text = learnedSpellText(owner_, spellId); !text.empty())
            owner_.addSystemChatMessage(text);
    }
    if (!alreadyKnown && fire) {
        if (isListedInSpellbook(spellId)) {
            fire("SPELLS_CHANGED", {});
            if (const int tab = spellBookTabIndexOf(spellId); tab > 0)
                fire("LEARNED_SPELL_IN_TAB", {std::to_string(tab)});
        }
        // Only a form (an APPLY_AURA 36 effect: Stealth, Bear Form, Battle
        // Stance) changes the stance bar; 2.4.3 raises this for Stealth and
        // not for Garrote, Parry or Fireball.
        const auto& cache = owner_.spellNameCacheRef();
        const auto entry = cache.find(spellId);
        if (entry != cache.end() &&
            std::find(std::begin(entry->second.effectAuraIds), std::end(entry->second.effectAuraIds), 36u) !=
                std::end(entry->second.effectAuraIds)) {
            fire("UPDATE_SHAPESHIFT_FORMS", {});
        }
        fire("COMPANION_LEARNED", {});
        notifyProfessionWindows();
    }
    if (fire && owner_.isTrainerWindowOpen()) fire("TRAINER_UPDATE", {});
}

void SpellHandler::handleRemovedSpell(network::Packet& packet) {
    // uint16 through 2.4.3 (CMaNGOS TBC Player::SendRemovedSpell writes
    // uint16(spellId), a 2-byte packet). Reading uint32 there dropped every
    // removal, so a talent reset left its rank spells known and the next
    // LearnTalent asked for rank 2 of an untrained talent.
    const bool classicSpellId = isPreWotlk();
    const size_t minSz = classicSpellId ? 2u : 4u;
    if (packet.getRemainingSize() < minSz) return;
    uint32_t spellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();
    knownSpells_.erase(spellId);
    supercededSpells_.erase(spellId);
    syncPreWotlkTalentsFromKnownSpells();
    LOG_INFO("Removed spell: ", spellId);
    // A spell with a spellbook entry is announced as 2.4.3 does - "You have
    // unlearned Raptor Strike (Rank 2)." - before SPELLS_CHANGED. A spell
    // without one, such as a talent rank replaced by the next, goes with no
    // line and no event (LearnTalent twice on Improved Gouge: native fires
    // only CHARACTER_POINTS_CHANGED).
    if (isListedInSpellbook(spellId)) {
        if (const std::string text = spellGlobalStringLine(owner_, "ERR_SPELL_UNLEARNED_S", spellId); !text.empty())
            owner_.addSystemChatMessage(text);
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
    }
    if (owner_.addonEventCallbackRef()) {
        // The mirror of COMPANION_LEARNED on the other side of this file. The
        // mounts and critters list is built from the spellbook, so losing a
        // spell can take one off it, and the pet tab refreshes on this and on
        // nothing else.
        owner_.addonEventCallbackRef()("COMPANION_UNLEARNED", {});
        // A crafting window's recipes are the spells that just changed, and
        // it refreshes on its own event rather than on that one.
        notifyProfessionWindows();
    }

    bool barChanged = false;
    for (auto& slot : owner_.actionBarRef()) {
        if (slot.type == ActionBarSlot::SPELL && slot.id == spellId) {
            slot = ActionBarSlot{};
            barChanged = true;
        }
    }
    if (barChanged) owner_.saveCharacterConfig();
}

void SpellHandler::upgradeActionBarSpell(uint32_t oldSpellId, uint32_t newSpellId) {
    if (oldSpellId == 0 || newSpellId == 0 || oldSpellId == newSpellId) return;

    const auto& fire = owner_.addonEventCallbackRef();
    bool barChanged = false;
    auto& bar = owner_.actionBarRef();
    for (size_t i = 0; i < bar.size(); ++i) {
        auto& slot = bar[i];
        if (slot.type == ActionBarSlot::SPELL && slot.id == oldSpellId) {
            slot.id = newSpellId;
            slot.cooldownRemaining = 0.0f;
            slot.cooldownTotal = 0.0f;
            barChanged = true;
            LOG_DEBUG("Action bar slot ", i + 1, " upgraded: spell ", oldSpellId, " -> ", newSpellId);
            if (fire) fire("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
            // The server keeps the button as it was told: native 2.4.3 sends
            // CMSG_SET_ACTION_BUTTON with the new rank (both for SMSG_SUPERCEDED_SPELL
            // and for SMSG_LEARNED_SPELL rank upgrades), so the button persists in
            // character_action across logout/relog.
            if (owner_.getSocket() && owner_.getState() == WorldState::IN_WORLD) {
                owner_.getSocket()->send(SetActionButtonPacket::build(static_cast<uint8_t>(i),
                    static_cast<uint8_t>(ActionBarSlot::SPELL), newSpellId, isClassicLikeExpansion()));
            }
        }
    }
    if (barChanged) owner_.saveCharacterConfig();
}

void SpellHandler::handleSupercededSpell(network::Packet& packet) {
    // Two uint16 through 2.4.3 (CMaNGOS TBC Player::SendSupercededSpell).
    const bool classicSpellId = isPreWotlk();
    const size_t minSz = classicSpellId ? 4u : 8u;
    if (packet.getRemainingSize() < minSz) return;
    uint32_t oldSpellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();
    uint32_t newSpellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();

    if (knownSpells_.erase(oldSpellId)) supercededSpells_.insert(oldSpellId);
    supercededSpells_.erase(newSpellId);

    const bool newSpellAlreadyKnown = knownSpells_.count(newSpellId) > 0;

    knownSpells_.insert(newSpellId);
    syncPreWotlkTalentsFromKnownSpells();

    LOG_INFO("Spell superceded: ", oldSpellId, " -> ", newSpellId);

    upgradeActionBarSpell(oldSpellId, newSpellId);

    const auto& fire = owner_.addonEventCallbackRef();

    // 2.4.3 announces the rank that took the old one's place, in the words of
    // SMSG_LEARNED_SPELL, and the SMSG_LEARNED_SPELL that follows a trained
    // rank adds no second line. Unlearning Sinister Strike Rank 10 (the server
    // sends 26862 -> 26861 alone) prints "You have learned a new ability:
    // Sinister Strike (Rank 9)."; relearning it prints Rank 10 once. Events:
    // ACTIONBAR_SLOT_CHANGED <slot>, SPELLS_CHANGED, the chat line,
    // SPELLS_CHANGED, LEARNED_SPELL_IN_TAB <tab>.
    if (newSpellAlreadyKnown || !isListedInSpellbook(newSpellId)) return;
    if (fire) fire("SPELLS_CHANGED", {});
    if (const std::string text = learnedSpellText(owner_, newSpellId); !text.empty())
        owner_.addSystemChatMessage(text);
    if (fire) {
        fire("SPELLS_CHANGED", {});
        if (const int tab = spellBookTabIndexOf(newSpellId); tab > 0)
            fire("LEARNED_SPELL_IN_TAB", {std::to_string(tab)});
    }
}

int SpellHandler::spellBookTabIndexOf(uint32_t spellId) {
    const auto& tabs = getSpellBookTabs();
    for (size_t i = 0; i < tabs.size(); ++i) {
        if (std::find(tabs[i].spellIds.begin(), tabs[i].spellIds.end(), spellId) != tabs[i].spellIds.end())
            return static_cast<int>(i + 1);
    }
    LOG_ERROR("Spell ", spellId, " is listed in the spellbook but in no tab");
    return 0;
}

void SpellHandler::handleUnlearnSpells(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t spellCount = packet.readUInt32();
    LOG_INFO("Unlearning ", spellCount, " spells");

    bool barChanged = false;
    for (uint32_t i = 0; i < spellCount && packet.getRemainingSize() >= 4; ++i) {
        uint32_t spellId = packet.readUInt32();
        knownSpells_.erase(spellId);
        LOG_INFO("  Unlearned spell: ", spellId);
        for (auto& slot : owner_.actionBarRef()) {
            if (slot.type == ActionBarSlot::SPELL && slot.id == spellId) {
                slot = ActionBarSlot{};
                barChanged = true;
            }
        }
    }
    if (barChanged) owner_.saveCharacterConfig();

}

void SpellHandler::handleTalentsInfo(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    uint8_t talentType = packet.readUInt8();
    if (talentType != 0) {
        return;
    }
    if (!packet.hasRemaining(6)) {
        LOG_WARNING("handleTalentsInfo: packet too short for header");
        return;
    }

    uint32_t unspentTalents    = packet.readUInt32();
    uint8_t  talentGroupCount  = packet.readUInt8();
    uint8_t  activeTalentGroup = packet.readUInt8();
    if (activeTalentGroup > 1) activeTalentGroup = 0;

    loadTalentDbc();

    activeTalentSpec_ = activeTalentGroup;

    for (uint8_t g = 0; g < talentGroupCount && g < 2; ++g) {
        if (!packet.hasRemaining(1)) break;
        uint8_t talentCount = packet.readUInt8();
        learnedTalents_[g].clear();
        for (uint8_t t = 0; t < talentCount; ++t) {
            if (!packet.hasRemaining(5)) break;
            uint32_t talentId = packet.readUInt32();
            uint8_t  rank     = packet.readUInt8();
            learnedTalents_[g][talentId] = rank + 1u;
        }
        learnedGlyphs_[g].fill(0);
        if (!packet.hasRemaining(1)) break;
        uint8_t glyphCount = packet.readUInt8();
        for (uint8_t gl = 0; gl < glyphCount; ++gl) {
            if (!packet.hasRemaining(2)) break;
            uint16_t glyphId = packet.readUInt16();
            if (gl < MAX_GLYPH_SLOTS) learnedGlyphs_[g][gl] = glyphId;
        }
    }

    unspentTalentPoints_[activeTalentGroup] =
        static_cast<uint8_t>(unspentTalents > 255 ? 255 : unspentTalents);

    LOG_INFO("handleTalentsInfo: unspent=", unspentTalents,
             " groups=", (int)talentGroupCount, " active=", (int)activeTalentGroup,
             " learned=", learnedTalents_[activeTalentGroup].size());

    if (owner_.addonEventCallbackRef()) {
        // Two arguments, both zero: the interface reads the second as a count
        // of skill points just gained and compares it against zero, which is an
        // error against nothing. These fire on a full refresh rather than an
        // increment, so nothing was gained and nothing is announced.
        owner_.addonEventCallbackRef()("CHARACTER_POINTS_CHANGED", {"0", "0"});
        owner_.addonEventCallbackRef()("ACTIVE_TALENT_GROUP_CHANGED", {});
        owner_.addonEventCallbackRef()("PLAYER_TALENT_UPDATE", {});
    }

    if (!talentsInitialized_) {
        talentsInitialized_ = true;
    }
}

void SpellHandler::handleAchievementEarned(network::Packet& packet) {
    // WotLK SMSG_ACHIEVEMENT_EARNED: packGUID player + uint32 achievementId + packedTime.
    // The player GUID is a PACKED guid, not a full uint64 - reading it as uint64 swallowed
    // 4 bytes of the achievement id (showing the raw guid + a garbage id), so decode the
    // packed guid and the fixed fields follow at the correct offset.
    if (!packet.hasFullPackedGuid()) return;
    uint64_t guid = packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;  // achievementId(4) + packedTime(4)
    uint32_t achievementId = packet.readUInt32();
    uint32_t earnDate      = packet.readUInt32();

    owner_.loadAchievementNameCache();
    auto nameIt = owner_.achievementNameCacheRef().find(achievementId);
    const std::string& achName = (nameIt != owner_.achievementNameCacheRef().end())
        ? nameIt->second : std::string();

    bool isSelf = (guid == owner_.getPlayerGuid());
    if (isSelf) {
        char buf[256];
        if (!achName.empty()) {
            std::snprintf(buf, sizeof(buf), "Achievement earned: %s", achName.c_str());
        } else {
            std::snprintf(buf, sizeof(buf), "Achievement earned! (ID %u)", achievementId);
        }
        owner_.addSystemChatMessage(buf);

        owner_.earnedAchievementsRef().insert(achievementId);
        owner_.achievementDatesRef()[achievementId] = earnDate;
        if (auto* ac = owner_.services().audioCoordinator) {
            if (auto* sfx = ac->getUiSoundManager())
                sfx->playAchievementAlert();
        }
        if (owner_.achievementEarnedCallbackRef()) {
            owner_.achievementEarnedCallbackRef()(achievementId, achName);
        }
        // Inside the branch, not after it. ACHIEVEMENT_EARNED is what raises
        // FrameXML's badge, and it is about the player who is reading it -
        // somebody else's is CHAT_MSG_ACHIEVEMENT, which the server sends
        // separately and this client already handles. Fired for everyone, a
        // stranger turning in a quest nearby put their achievement badge on
        // this player's screen.
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("ACHIEVEMENT_EARNED",
                                           {std::to_string(achievementId)});
    }
    // No line for somebody else's, because the server has already sent one.
    // AchievementMgr::SendAchievementEarned puts a CHAT_MSG_ACHIEVEMENT through
    // the say range and then sends this packet through the same range, so both
    // arrive together - and this client parses that chat type, substitutes the
    // achievement link into it, gives it a tab and fires CHAT_MSG_ACHIEVEMENT.
    // Writing one here as well was the third copy of the same news.

    LOG_INFO("SMSG_ACHIEVEMENT_EARNED: guid=0x", std::hex, guid, std::dec,
             " achievementId=", achievementId, " self=", isSelf,
             achName.empty() ? "" : " name=", achName);
}

// SMSG_EQUIPMENT_SET_LIST - moved to InventoryHandler

// ============================================================
// Pet spell methods (moved from GameHandler)
// ============================================================

void SpellHandler::handlePetSpells(network::Packet& packet) {
    const size_t remaining = packet.getRemainingSize();
    if (remaining < 8) {
        owner_.petGuidRef() = 0;
        owner_.petSpellListRef().clear();
        owner_.petAutocastSpellsRef().clear();
        memset(owner_.petActionSlotsRef(), 0, sizeof(owner_.petActionSlotsRef()));
        petCooldowns_.clearAll();
        petGcdTotal_ = 0.0f;
        petGcdWasActive_ = false;
        LOG_INFO("SMSG_PET_SPELLS: pet cleared");
        owner_.fireAddonEvent("UNIT_PET", {"player"});
        // The pet frame and the pet action bar both rebuild from this one;
        // UNIT_PET alone tells them the pet changed but not that its interface
        // should be redrawn.
        owner_.fireAddonEvent("PET_UI_UPDATE", {});
        owner_.fireAddonEvent("PET_BAR_UPDATE", {});
        owner_.fireAddonEvent("ACTIONBAR_UPDATE_STATE", {});
        owner_.fireAddonEvent("SPELLS_CHANGED", {});
        notifyPetCooldownChanged();
        return;
    }

    owner_.petGuidRef() = packet.readUInt64();
    // The pet's name is asked for when its UNIT_FIELD_PET_NAME_TIMESTAMP
    // arrives (EntityController), for this pet and every other one in view.
    if (owner_.petGuidRef() == 0) {
        owner_.petSpellListRef().clear();
        owner_.petAutocastSpellsRef().clear();
        memset(owner_.petActionSlotsRef(), 0, sizeof(owner_.petActionSlotsRef()));
        petCooldowns_.clearAll();
        petGcdTotal_ = 0.0f;
        petGcdWasActive_ = false;
        LOG_INFO("SMSG_PET_SPELLS: pet cleared (guid=0)");
        owner_.fireAddonEvent("UNIT_PET", {"player"});
        // The pet frame and the pet action bar both rebuild from this one;
        // UNIT_PET alone tells them the pet changed but not that its interface
        // should be redrawn.
        owner_.fireAddonEvent("PET_UI_UPDATE", {});
        owner_.fireAddonEvent("PET_BAR_UPDATE", {});
        owner_.fireAddonEvent("ACTIONBAR_UPDATE_STATE", {});
        owner_.fireAddonEvent("SPELLS_CHANGED", {});
        notifyPetCooldownChanged();
        return;
    }

    petCooldowns_.clearAll();
    petGcdTotal_ = 0.0f;
    petGcdWasActive_ = false;
    uint32_t parsedCooldownCount = 0;

    // Verified against AzerothCore's Player::PetSpellInitialize, which writes
    //   guid(8) family(2) duration(4) react(1) command(1) flags(2)
    // and then one uint32 per action-bar slot, a uint8 spell count, and one
    // packed uint32 per spell.
    //
    // This read the duration as a uint16 and never read the flags, so the
    // action bar started four bytes early: every slot held the one before it,
    // the first held the react and command bytes, and the last was lost. The
    // react and command themselves came out of the duration's upper half -
    // zero for a permanent pet, which is why they looked plausible.
    //
    // The family field is what a WotLK server sends for pet talents. Before
    // that the packet is the same one without it.
    do {
        if (!isPreWotlk()) {
            if (!packet.hasRemaining(2)) break;
            packet.readUInt16();  // creature family
        }
        if (!packet.hasRemaining(4)) break;
        packet.readUInt32();      // duration in ms; zero for a permanent pet

        if (!packet.hasRemaining(4)) break;
        owner_.petReactRef()   = packet.readUInt8();
        owner_.petCommandRef() = packet.readUInt8();
        packet.readUInt16();      // flags, unused by the server too

        if (!packet.hasRemaining(GameHandler::PET_ACTION_BAR_SLOTS * 4u)) break;
        for (int i = 0; i < GameHandler::PET_ACTION_BAR_SLOTS; ++i) {
            owner_.petActionSlotsRef()[i] = packet.readUInt32();
        }

        if (!packet.hasRemaining(1)) break;
        uint8_t spellCount = packet.readUInt8();
        owner_.petSpellListRef().clear();
        owner_.petAutocastSpellsRef().clear();
        for (uint8_t i = 0; i < spellCount; ++i) {
            // One uint32, not six bytes: MAKE_UNIT_ACTION_BUTTON puts the spell
            // in the low twenty-four bits and the state in the top byte, the
            // same packing the action-bar slots above use and that
            // GetPetActionInfo already masks for. Read as four plus two, the
            // spell id carried the state and the autocast flag was two bytes of
            // the next spell - and every spell after the first was misaligned.
            if (!packet.hasRemaining(4)) break;
            const uint32_t packed  = packet.readUInt32();
            const uint32_t spellId = packed & 0x00FFFFFFu;
            const uint8_t  state   = static_cast<uint8_t>(packed >> 24);
            if (spellId == 0) continue;
            owner_.petSpellListRef().push_back(spellId);
            // ACT_ENABLED is 0xC1 and ACT_DISABLED 0x81 - 0x40 is the autocast
            // bit. The old test was & 0x0001, which is ACT_PASSIVE's bit.
            if (state & 0x40) {
                owner_.petAutocastSpellsRef().insert(spellId);
            }
        }

        // Unit::CharmCooldownInitialize appends uint8 cdCount followed by
        // (uint16 spellId [uint32 in WotLK], uint16 category, uint32 spellCdMs, uint32 catCdMs).
        if (!packet.hasRemaining(1)) break;
        const uint8_t cdCount = packet.readUInt8();
        const size_t cdEntrySize = isPreWotlk() ? 12u : 14u;
        owner_.loadSpellNameCache();
        constexpr uint32_t kPermanentCooldownFlag = 0x80000000u;
        for (uint8_t i = 0; i < cdCount; ++i) {
            if (!packet.hasRemaining(cdEntrySize)) break;
            const uint32_t spellId = isPreWotlk() ? packet.readUInt16() : packet.readUInt32();
            uint32_t categoryId = packet.readUInt16();
            const uint32_t spellCdMs = packet.readUInt32();
            const uint32_t catCdMs = packet.readUInt32();
            const auto* se = owner_.getSpellNameEntry(spellId);
            if (categoryId == 0 && se) categoryId = se->category;
            if (spellCdMs > 0 && (spellCdMs & kPermanentCooldownFlag) == 0) {
                const float totalHint = (se && se->recoveryMs > 0) ? (se->recoveryMs / 1000.0f) : 0.0f;
                petCooldowns_.mergeSpell(spellId, spellCdMs / 1000.0f, totalHint);
                ++parsedCooldownCount;
            }
            if (catCdMs > 0 && (catCdMs & kPermanentCooldownFlag) == 0) {
                const float totalHint = (se && se->categoryRecoveryMs > 0) ? (se->categoryRecoveryMs / 1000.0f) : 0.0f;
                if (categoryId != 0) {
                    petCooldowns_.mergeCategory(categoryId, catCdMs / 1000.0f, totalHint);
                } else {
                    petCooldowns_.mergeSpell(spellId, catCdMs / 1000.0f, totalHint);
                }
                ++parsedCooldownCount;
            }
        }
    } while (false);

    LOG_INFO("SMSG_PET_SPELLS: petGuid=0x", std::hex, owner_.petGuidRef(), std::dec,
             " react=", static_cast<int>(owner_.petReactRef()), " command=", static_cast<int>(owner_.petCommandRef()),
             " spells=", owner_.petSpellListRef().size(),
             " cooldowns=", parsedCooldownCount);
    owner_.fireAddonEvent("UNIT_PET", {"player"});
    // The pet frame and the pet action bar both rebuild from this one;
    // UNIT_PET alone tells them the pet changed but not that its interface
    // should be redrawn.
    owner_.fireAddonEvent("PET_UI_UPDATE", {});
    owner_.fireAddonEvent("PET_BAR_UPDATE", {});
    owner_.fireAddonEvent("ACTIONBAR_UPDATE_STATE", {});
    owner_.fireAddonEvent("SPELLS_CHANGED", {});
    notifyPetCooldownChanged();
}

void SpellHandler::sendPetAction(uint32_t action, uint64_t targetGuid) {
    const uint64_t actorGuid = owner_.petGuidRef() != 0
        ? owner_.petGuidRef()
        : owner_.getPossessedGuid();
    if (actorGuid == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto pkt = PetActionPacket::build(actorGuid, action, targetGuid);
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("sendPetAction: petGuid=0x", std::hex, actorGuid,
              " action=0x", action, " target=0x", targetGuid, std::dec);

    // The server does not echo SMSG_PET_SPELLS or SMSG_PET_MODE after
    // CMSG_PET_ACTION for stance/command changes. Update local command/react
    // state immediately and fire PET_BAR_UPDATE + ACTIONBAR_UPDATE_STATE so
    // both PetActionBar_Update() and possess-bar ActionButton_UpdateState()
    // move the active checked border onto the chosen button.
    const auto type = pet::petActionType(action);
    const uint32_t id = pet::petActionId(action);
    if (type == pet::ActionType::Reaction && id <= pet::kAggressive) {
        owner_.petReactRef() = static_cast<uint8_t>(id);
        owner_.fireAddonEvent("PET_BAR_UPDATE", {});
        owner_.fireAddonEvent("ACTIONBAR_UPDATE_STATE", {});
    } else if (type == pet::ActionType::Command) {
        if (id == pet::kStay || id == pet::kFollow) {
            owner_.petCommandRef() = static_cast<uint8_t>(id);
        }
        owner_.fireAddonEvent("PET_BAR_UPDATE", {});
        owner_.fireAddonEvent("ACTIONBAR_UPDATE_STATE", {});
    }
}

void SpellHandler::castPetSpell(uint32_t spellId, uint64_t targetGuid) {
    const uint64_t casterGuid = owner_.getPossessedGuid() != 0
        ? owner_.getPossessedGuid()
        : owner_.getPetGuid();
    if (casterGuid == 0 || spellId == 0 ||
        owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) {
        return;
    }

    if (isSelfCastSpell(spellId)) {
        targetGuid = 0;
    } else if (const auto* entry = owner_.getSpellNameEntry(spellId);
               entry && !spellclass::takesUnitCastTarget(entry->implicitTargetA, entry->targetFlags)) {
        targetGuid = 0;
    }

    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_CAST_SPELL));
    pkt.writeUInt64(casterGuid);
    if (!isPreWotlk()) {
        pkt.writeUInt8(++castCount_);
    }
    pkt.writeUInt32(spellId);
    if (!isPreWotlk()) {
        pkt.writeUInt8(0); // castFlags
    }
    if (targetGuid != 0) {
        if (isClassicLikeExpansion()) {
            pkt.writeUInt16(0x02u); // TARGET_FLAG_UNIT
        } else {
            pkt.writeUInt32(0x02u); // TARGET_FLAG_UNIT
        }
        pkt.writePackedGuid(targetGuid);
    } else {
        if (isClassicLikeExpansion()) {
            pkt.writeUInt16(0x00u); // TARGET_FLAG_SELF
        } else {
            pkt.writeUInt32(0x00u); // TARGET_FLAG_SELF
        }
    }
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("castPetSpell: caster=0x", std::hex, casterGuid, std::dec,
              " spell=", spellId, " target=0x", std::hex, targetGuid, std::dec);
}

void SpellHandler::petStopAttack() {
    if (!owner_.hasPet() || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_STOP_ATTACK));
    pkt.writeUInt64(owner_.petGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("CMSG_PET_STOP_ATTACK: petGuid=0x", std::hex, owner_.petGuidRef(), std::dec);
    if (owner_.petCommandRef() == pet::kAttack) {
        owner_.petCommandRef() = pet::kFollow;
        owner_.fireAddonEvent("PET_ATTACK_STOP", {});
    }
    owner_.fireAddonEvent("PET_BAR_UPDATE", {});
}

void SpellHandler::petCancelAura(uint32_t spellId) {
    if (!owner_.hasPet() || spellId == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_CANCEL_AURA));
    pkt.writeUInt64(owner_.petGuidRef());
    pkt.writeUInt32(spellId);
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("CMSG_PET_CANCEL_AURA: petGuid=0x", std::hex, owner_.petGuidRef(), std::dec, " spellId=", spellId);
}

void SpellHandler::petSetAction(uint32_t pos0, uint32_t data0,
                                bool hasSecond, uint32_t pos1, uint32_t data1) {
    if (!owner_.hasPet() || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (pos0 >= GameHandler::PET_ACTION_BAR_SLOTS) return;
    if (hasSecond && pos1 >= GameHandler::PET_ACTION_BAR_SLOTS) return;

    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_SET_ACTION));
    pkt.writeUInt64(owner_.petGuidRef());
    pkt.writeUInt32(pos0);
    pkt.writeUInt32(data0);
    if (hasSecond) {
        pkt.writeUInt32(pos1);
        pkt.writeUInt32(data1);
    }
    owner_.getSocket()->send(pkt);

    owner_.petActionSlotsRef()[pos0] = data0;
    if (hasSecond) {
        owner_.petActionSlotsRef()[pos1] = data1;
    }
    LOG_DEBUG("CMSG_PET_SET_ACTION: pos0=", pos0, " data0=0x", std::hex, data0,
              " hasSecond=", std::dec, hasSecond, " pos1=", pos1, " data1=0x", std::hex, data1, std::dec);
    owner_.fireAddonEvent("PET_BAR_UPDATE", {});
}

void SpellHandler::dismissPet() {
    if (owner_.petGuidRef() == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Dismiss is COMMAND_ABANDON. Packing action 0 here sent COMMAND_STAY, so
    // the pet planted itself instead of leaving.
    auto packet = PetActionPacket::build(
        owner_.petGuidRef(), pet::packPetAction(pet::ActionType::Command, pet::kAbandon));
    owner_.getSocket()->send(packet);
}

void SpellHandler::togglePetSpellAutocast(uint32_t spellId) {
    if (owner_.petGuidRef() == 0 || spellId == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    bool currentlyOn = owner_.petAutocastSpellsRef().count(spellId) != 0;
    uint8_t newState = currentlyOn ? 0 : 1;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_SPELL_AUTOCAST));
    pkt.writeUInt64(owner_.petGuidRef());
    pkt.writeUInt32(spellId);
    pkt.writeUInt8(newState);
    owner_.getSocket()->send(pkt);
    if (newState)
        owner_.petAutocastSpellsRef().insert(spellId);
    else
        owner_.petAutocastSpellsRef().erase(spellId);
    // Keep packed pet action bar slots synchronized (ACT_ENABLED=0xC1 <-> ACT_DISABLED=0x81)
    // and notify both PetActionBarFrame and SpellBookFrame (BOOKTYPE_PET).
    for (int i = 0; i < GameHandler::PET_ACTION_BAR_SLOTS; ++i) {
        uint32_t packed = owner_.petActionSlotsRef()[i];
        if (pet::isPetSpellAction(packed) && pet::petActionId(packed) == spellId) {
            const auto t = pet::petActionType(packed);
            if (t == pet::ActionType::Enabled || t == pet::ActionType::Disabled) {
                owner_.petActionSlotsRef()[i] = pet::packPetAction(
                    newState ? pet::ActionType::Enabled : pet::ActionType::Disabled, spellId);
            }
        }
    }
    LOG_DEBUG("togglePetSpellAutocast: spellId=", spellId, " autocast=", static_cast<int>(newState));
    owner_.fireAddonEvent("PET_BAR_UPDATE", {});
    owner_.fireAddonEvent("SPELL_UPDATE_USABLE", {});
}

void SpellHandler::renamePet(const std::string& newName) {
    if (owner_.petGuidRef() == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (newName.empty() || newName.size() > 12) return;
    auto packet = PetRenamePacket::build(owner_.petGuidRef(), newName, 0);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent CMSG_PET_RENAME: petGuid=0x", std::hex, owner_.petGuidRef(), std::dec, " name='", newName, "'");
}

void SpellHandler::handleListStabledPets(network::Packet& packet) {
    constexpr size_t kMinHeader = 8 + 1 + 1;
    if (!packet.hasRemaining(kMinHeader)) {
        LOG_WARNING("MSG_LIST_STABLED_PETS: packet too short (", packet.getSize(), ")");
        return;
    }
    owner_.stableMasterGuidRef() = packet.readUInt64();
    uint8_t petCount  = packet.readUInt8();
    owner_.stableNumSlotsRef()   = packet.readUInt8();

    owner_.stabledPetsRef().clear();
    owner_.stabledPetsRef().reserve(petCount);

    const bool hasLoyalty = isPreWotlk();
    for (uint8_t i = 0; i < petCount; ++i) {
        // petNumber(4) + entry(4) + level(4) = 12 bytes before the name string
        if (!packet.hasRemaining(12)) break;
        GameHandler::StabledPet pet;
        pet.petNumber = packet.readUInt32();
        pet.entry     = packet.readUInt32();
        pet.level     = packet.readUInt32();
        pet.name      = packet.readString();
        // Classic 1.12 and TBC 2.4.3 write uint32 loyalty before uint8 slot
        // (mangos-tbc NPCHandler::SendStablePet); WotLK 3.3.5a removed loyalty
        // and writes only uint8 slot after the name.
        if (hasLoyalty) {
            if (!packet.hasRemaining(5)) break;
            pet.loyalty = packet.readUInt32();
        } else {
            if (!packet.hasRemaining(1)) break;
        }
        pet.slot     = packet.readUInt8();
        pet.isActive = (pet.slot == 1);
        owner_.stabledPetsRef().push_back(std::move(pet));
    }

    const bool wasOpen = owner_.stableWindowOpenRef();
    owner_.stableWindowOpenRef() = true;
    LOG_INFO("MSG_LIST_STABLED_PETS: stableMasterGuid=0x", std::hex, owner_.stableMasterGuidRef(), std::dec,
             " petCount=", static_cast<int>(petCount), " numSlots=", static_cast<int>(owner_.stableNumSlotsRef()));
    for (const auto& p : owner_.stabledPetsRef()) {
        LOG_DEBUG("  Pet: number=", p.petNumber, " entry=", p.entry,
                  " level=", p.level, " name='", p.name, "' loyalty=", p.loyalty,
                  " slot=", static_cast<int>(p.slot), " active=", p.isActive);
        // Pre-query creature templates so CreatureFamily (icon/family/diet)
        // and CreatureDisplayInfo (3D preview) populate immediately.
        if (p.entry != 0 && owner_.getCreatureInfoCache().find(p.entry) == owner_.getCreatureInfoCache().end()) {
            owner_.queryCreatureInfo(p.entry, 0);
        }
    }
    if (owner_.addonEventCallbackRef()) {
        if (!wasOpen) {
            owner_.addonEventCallbackRef()("PET_STABLE_SHOW", {});
        }
        owner_.addonEventCallbackRef()("PET_STABLE_UPDATE", {});
    }
}

// ============================================================
// Cast state methods (moved from GameHandler)
// ============================================================

void SpellHandler::stopCasting() {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot stop casting: not in world or not connected");
        return;
    }

    if (!casting_) {
        return;
    }

    if (owner_.pendingGameObjectInteractGuidRef() == 0 && currentCastSpellId_ != 0 && owner_.getSocket()) {
        auto packet = castIsChannel_
            ? CancelChannellingPacket::build(currentCastSpellId_)
            : CancelCastPacket::build(currentCastSpellId_, castCount_);
        owner_.getSocket()->send(packet);
    }

    casting_ = false;
    castIsChannel_ = false;
    currentCastSpellId_ = 0;
    clearPendingCast();
    castTimeRemaining_ = 0.0f;
    castTimeTotal_ = 0.0f;
    owner_.pendingGameObjectInteractGuidRef() = 0;
    owner_.lastInteractedGoGuidRef() = 0;
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
    queuedSpellId_ = 0;
    queuedSpellTarget_ = 0;

    LOG_INFO("Cancelled spell cast");
}

void SpellHandler::resetCastState() {
    restorationActive_ = false;
    restorationSpellId_ = 0;
    restorationTimeRemaining_ = 0.0f;
    casting_ = false;
    castIsChannel_ = false;
    currentCastSpellId_ = 0;
    clearPendingCast();
    castTimeRemaining_ = 0.0f;
    castTimeTotal_ = 0.0f;  // Must match castTimeRemaining_ to keep getCastProgress() == 0
    nextSwingSpellId_ = 0;
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
    queuedSpellId_ = 0;
    queuedSpellTarget_ = 0;
    owner_.pendingGameObjectInteractGuidRef() = 0;
    // lastInteractedGoGuid_ is intentionally NOT cleared here - it must survive
    // until the server delivers SMSG_LOOT_RESPONSE after the cast completes.
    // InventoryHandler::handleLootResponse() clears it once loot has opened
    // (src/game/inventory_handler.cpp). Previously it was cleared here, which
    // meant the client-side cast-timer fallback destroyed the guid before
    // SMSG_SPELL_GO arrived, preventing loot from opening on quest chests.
}

void SpellHandler::resetAllState() {
    autoRepeatSpellId_ = 0;
    autoRepeatStunTracker_.resetAll();
    knownSpells_.clear();
    supercededSpells_.clear();
    cooldowns_.clearAll();
    petCooldowns_.clearAll();
    petGcdTotal_ = 0.0f;
    petGcdStartedAtSec_ = 0.0;
    petGcdWasActive_ = false;
    playerAuras_.clear();
    lastFieldPlayerAuras_.clear();
    targetAuras_.clear();
    unitAurasCache_.clear();
    unitCastStates_.clear();
    resetCastState();
    resetTalentState();
}

void SpellHandler::resetTalentState() {
    talentsInitialized_ = false;
    learnedTalents_[0].clear();
    learnedTalents_[1].clear();
    learnedGlyphs_[0].fill(0);
    learnedGlyphs_[1].fill(0);
    unspentTalentPoints_[0] = 0;
    unspentTalentPoints_[1] = 0;
    characterPointsField_ = 0;
    activeTalentSpec_ = 0;
}

void SpellHandler::clearUnitCaches() {
    unitCastStates_.clear();
    unitAurasCache_.clear();
}

// ============================================================
// Aura duration update (moved from GameHandler)
// ============================================================

void SpellHandler::handleUpdateAuraDuration(uint8_t slot, uint32_t durationMs) {
    const int32_t duration = durationMs == 0 ? -1 : static_cast<int32_t>(durationMs);
    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    // Duration may arrive before the corresponding object-field update; see
    // pendingPlayerAuraDurations.
    pendingPlayerAuraDurations_[slot] = {duration, now};
    LOG_DEBUG("SMSG_UPDATE_AURA_DURATION slot=", static_cast<int>(slot), " ms=", durationMs,
              " held=", slot < playerAuras_.size() ? playerAuras_[slot].spellId : 0u);
    // An empty slot keeps nothing: the aura it is for arrives with the next
    // fields update and takes the pending duration then.
    if (slot >= playerAuras_.size() || playerAuras_[slot].isEmpty()) return;
    const int32_t prevDuration = playerAuras_[slot].durationMs;
    playerAuras_[slot].durationMs = duration;
    // The full length for a fresh application, not the larger of old and new:
    // a slot taken over by a new aura must not keep the old aura's maximum.
    playerAuras_[slot].maxDurationMs = duration;
    playerAuras_[slot].receivedAtMs = now;
    refreshRestorationFromPlayerAuras();
    // When SMSG_UPDATE_OBJECT populates an aura slot before SMSG_UPDATE_AURA_DURATION
    // arrives (e.g. Control Piece 30019), BuffFrame cached untilCancelled = 1 on
    // the initial PLAYER_AURAS_CHANGED and hides the countdown forever unless
    // notified once the timed duration arrives.
    if ((prevDuration <= 0) != (duration <= 0)) {
        owner_.fireAddonEvent("PLAYER_AURAS_CHANGED", {});
    }
}

// ============================================================
// Spell DBC / Cache methods (moved from GameHandler)
// ============================================================

static const std::string SPELL_EMPTY_STRING;

uint32_t SpellHandler::getLearnedProficiency(uint32_t itemClass) const {
    loadSpellNameCache();
    uint32_t mask = 0;
    for (const auto spellId : knownSpells_) {
        const auto& cache = owner_.spellNameCacheRef();
        const auto found = cache.find(spellId);
        if (found == cache.end()) continue;
        const auto& spell = found->second;
        if (spell.equippedItemClass == static_cast<int32_t>(itemClass) &&
            std::find(std::begin(spell.effectIds), std::end(spell.effectIds), 60u) !=
                std::end(spell.effectIds)) { // SPELL_EFFECT_PROFICIENCY
            mask |= spell.equippedItemSubClassMask;
        }
    }
    return mask;
}

void SpellHandler::loadSpellNameCache() const {
    if (owner_.spellNameCacheLoadedRef()) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    owner_.spellNameCacheLoadedRef() = true;

    auto dbc = am->loadDBC("Spell.dbc");
    if (!dbc || !dbc->isLoaded()) {
        LOG_WARNING("Trainer: Could not load Spell.dbc for spell names");
        return;
    }

    if (dbc->getFieldCount() < 148) {
        LOG_WARNING("Trainer: Spell.dbc has too few fields (", dbc->getFieldCount(), ")");
        return;
    }

    const auto* spellL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;

    uint32_t schoolMaskField = 0, schoolEnumField = 0;
    bool hasSchoolMask = false, hasSchoolEnum = false;
    if (spellL) {
        uint32_t f = spellL->field("SchoolMask");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { schoolMaskField = f; hasSchoolMask = true; }
        f = spellL->field("SchoolEnum");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { schoolEnumField = f; hasSchoolEnum = true; }
    }

    uint32_t dispelField = 0xFFFFFFFF;
    bool hasDispelField = false;
    if (spellL) {
        uint32_t f = spellL->field("DispelType");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { dispelField = f; hasDispelField = true; }
    }

    uint32_t attrExField = 0xFFFFFFFF;
    bool hasAttrExField = false;
    if (spellL) {
        uint32_t f = spellL->field("AttributesEx");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { attrExField = f; hasAttrExField = true; }
    }

    // The base attribute word, beside the Ex one that was already read. Bit 6
    // marks a passive, which is the only thing asked of it so far.
    uint32_t attrField = 0xFFFFFFFF;
    bool hasAttrField = false;
    if (spellL) {
        uint32_t f = spellL->field("Attributes");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { attrField = f; hasAttrField = true; }
    }

    uint32_t tooltipField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->field("Tooltip");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) tooltipField = f;
    }
    // The full effect Description (e.g. "Restores X health over Y sec. ...become well
    // fed...") is richer than the short Tooltip; prefer it and fall back to Tooltip.
    uint32_t descriptionField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->field("Description");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) descriptionField = f;
    }

    // Targets: SpellCastTargets mask the spell demands. Item-enhancement spells
    // (sharpening stones, weightstones, weapon oils) set TARGET_FLAG_ITEM here.
    uint32_t targetsField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->field("Targets");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) targetsField = f;
    }

    // Cache field indices before the loop to avoid repeated layout lookups
    const uint32_t idField   = spellL ? (*spellL)["ID"]   : 0;
    const uint32_t nameField = spellL ? (*spellL)["Name"] : 136;
    const uint32_t rankField = spellL ? (*spellL)["Rank"] : 153;
    const uint32_t fieldCount = dbc->getFieldCount();

    // Which row of SpellDescriptionVariables.dbc a spell's $<name> tokens are
    // defined in. Named in the layout where the layout knows it; the WotLK
    // column otherwise, and only for a file that really is WotLK's - an index
    // written out here is right for one file and wrong for every other, which
    // is what the reagent columns above were.
    uint32_t descVarField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->field("DescriptionVariables");
        if (f != 0xFFFFFFFF && f < fieldCount) descVarField = f;
    }
    if (descVarField == 0xFFFFFFFF && fieldCount == 234) descVarField = 232;

    // The declarations themselves, read once. Thirty rows in 3.3.5; absent in
    // Classic 1.12 and TBC 2.4.3 where Spell.dbc has no DescriptionVariables column.
    if (descVarField != 0xFFFFFFFF && owner_.spellDescriptionVariablesRef().empty()) {
        if (auto varDbc = am->loadDBC("SpellDescriptionVariables.dbc");
            varDbc && varDbc->isLoaded() && varDbc->getFieldCount() >= 2) {
            for (uint32_t i = 0; i < varDbc->getRecordCount(); ++i) {
                const uint32_t vid = varDbc->getUInt32(i, 0);
                std::string text = varDbc->getString(i, 1);
                if (vid != 0 && !text.empty()) {
                    owner_.spellDescriptionVariablesRef()[vid] = std::move(text);
                }
            }
            LOG_INFO("Loaded ", owner_.spellDescriptionVariablesRef().size(),
                     " spell description variable set(s)");
        }
    }
    // What a recipe makes and what it consumes, from the layout rather than
    // from three WotLK column numbers written out here.
    //
    // These were 71, 107, 52 and 60 - correct for the 234-field WotLK file and
    // for nothing else. TBC's effect block starts at 65 and vanilla's at 61,
    // because both carry an EffectBaseDice and an EffectDicePerLevel that
    // WotLK dropped, and the reagents sit six and ten columns earlier again.
    // The only guard was the file having *enough* fields, which every layout
    // passes, so on Classic and TBC the effect read was some neighbouring
    // column and never equalled CREATE_ITEM: no spell had a created item, no
    // spell had reagents, and getCraftingRecipes therefore filtered every
    // recipe out. The trade skill window came up empty - and since
    // tradeskillOpenerSkillLine will not open a window with nothing in it, it
    // did not come up at all. Smelting on Classic was the report; every
    // profession on Classic and TBC was the fault.
    //
    // A wrong column here is exactly the shape that cannot be seen by reading:
    // DBCFile answers zero for a column past the end and a plausible number
    // for one inside it, and both look like data.
    const uint32_t reagentField      = spellL ? spellL->field("Reagent0") : 0xFFFFFFFF;
    const uint32_t reagentCountField = spellL ? spellL->field("ReagentCount0") : 0xFFFFFFFF;
    const uint32_t itemTypeFields[3] = {
        spellL ? spellL->field("EffectItemType0") : 0xFFFFFFFF,
        spellL ? spellL->field("EffectItemType1") : 0xFFFFFFFF,
        spellL ? spellL->field("EffectItemType2") : 0xFFFFFFFF,
    };
    const uint32_t ebp0Field = spellL ? spellL->field("EffectBasePoints0") : 0xFFFFFFFF;
    uint32_t dieSidesFields[3], baseDiceFields[3];
    for (int e = 0; e < 3; ++e) {
        dieSidesFields[e] = spellL ? spellL->tryField("EffectDieSides" + std::to_string(e)) : 0xFFFFFFFF;
        baseDiceFields[e] = spellL ? spellL->tryField("EffectBaseDice" + std::to_string(e)) : 0xFFFFFFFF;
    }
    const uint32_t ebp1Field = spellL ? spellL->field("EffectBasePoints1") : 0xFFFFFFFF;
    const uint32_t ebp2Field = spellL ? spellL->field("EffectBasePoints2") : 0xFFFFFFFF;
    const uint32_t effect0Field = spellL ? spellL->field("Effect0") : 0xFFFFFFFF;
    const uint32_t effect1Field = spellL ? spellL->field("Effect1") : 0xFFFFFFFF;
    const uint32_t effect2Field = spellL ? spellL->field("Effect2") : 0xFFFFFFFF;
    const auto equippedClassField = spellL ? spellL->field("EquippedItemClass") : 0xFFFFFFFF;
    const auto equippedMaskField = spellL ? spellL->field("EquippedItemSubClassMask") : 0xFFFFFFFF;
    const auto familyFlags0Field = spellL ? spellL->tryField("SpellFamilyFlags0") : 0xFFFFFFFF;
    const auto familyFlags1Field = spellL ? spellL->tryField("SpellFamilyFlags1") : 0xFFFFFFFF;
    // Every column the recipe read needs, named and in range. Named and in
    // range is the whole question: the old test was that the file had enough
    // fields for the WotLK numbers, which says nothing about whether those are
    // the right columns for this file - and it passed on all three.
    const bool hasReagentFields =
        reagentField != 0xFFFFFFFF && reagentCountField != 0xFFFFFFFF &&
        reagentField + 8 <= fieldCount && reagentCountField + 8 <= fieldCount;
    const bool hasEffectFields =
        effect0Field != 0xFFFFFFFF && effect2Field < fieldCount &&
        itemTypeFields[0] != 0xFFFFFFFF && itemTypeFields[2] < fieldCount;
    // Say so, because the consequence is a feature quietly gone rather than
    // anything that looks like a fault. With either of these false no spell
    // gets a created item or a reagent, getCraftingRecipes filters every recipe
    // out, and tradeskillOpenerSkillLine will not open a window with nothing in
    // it - so no profession opens at all, for any character, with nothing said.
    //
    // Reported as "first aid window not opening". The layout in the installed
    // data directory is a copy taken when the assets were extracted, and it
    // predated the columns this reads: the repository had Reagent0 and
    // EffectItemType0 and the file the client actually loads did not. Names
    // still worked, because their fallback happens to be the right column for
    // WotLK, which is what made the cache look loaded.
    if (!hasReagentFields || !hasEffectFields) {
        LOG_WARNING("Spell.dbc layout is missing the columns recipes are read "
                    "from - Reagent0/ReagentCount0 ",
                    hasReagentFields ? "ok" : "MISSING",
                    ", Effect0-2/EffectItemType0-2 ",
                    hasEffectFields ? "ok" : "MISSING",
                    ". No recipe will be found and no profession window will "
                    "open. The layout is dbc_layouts.json in the data "
                    "directory, which is copied there when assets are "
                    "extracted and does not refresh itself.");
    }
    const uint32_t aura0Field = spellL ? spellL->field("EffectApplyAuraName0") : 0xFFFFFFFF;
    const uint32_t chainTargetFields[3] = {
        spellL ? spellL->field("EffectChainTarget0") : 0xFFFFFFFF,
        spellL ? spellL->field("EffectChainTarget1") : 0xFFFFFFFF,
        spellL ? spellL->field("EffectChainTarget2") : 0xFFFFFFFF};
    const uint32_t aura1Field = spellL ? spellL->field("EffectApplyAuraName1") : 0xFFFFFFFF;
    const uint32_t aura2Field = spellL ? spellL->field("EffectApplyAuraName2") : 0xFFFFFFFF;
    const uint32_t implicitTargetAField =
        spellL ? spellL->field("EffectImplicitTargetA") : 0xFFFFFFFF;
    const uint32_t durIdxField = spellL ? spellL->field("DurationIndex") : 0xFFFFFFFF;
    const uint32_t rangeIdxField = spellL ? spellL->field("RangeIndex") : 0xFFFFFFFF;
    const uint32_t targetAuraStateField = spellL ? spellL->field("TargetAuraState") : 0xFFFFFFFF;
    const uint32_t spellVisualIdField = spellL ? spellL->field("SpellVisualID") : 0xFFFFFFFF;
    const uint32_t speedField = spellL ? spellL->field("Speed") : 0xFFFFFFFF;
    // Usability and range columns; tryField leaves a column a layout lacks at
    // 0xFFFFFFFF, read below as "no requirement".
    const auto column = [&](const char* name) { return spellL ? spellL->tryField(name) : 0xFFFFFFFFu; };
    const uint32_t attrEx2Field = column("AttributesEx2");
    const uint32_t attrEx3Field = column("AttributesEx3");
    uint32_t attrEx5Field = column("AttributesEx5");
    if (attrEx5Field == 0xFFFFFFFFu && hasAttrField && fieldCount >= 216) {
        attrEx5Field = attrField + 5;
    }
    const uint32_t stancesField = column("Stances");
    const uint32_t stancesNotField = column("StancesNot");
    const uint32_t casterAuraStateField = column("CasterAuraState");
    const uint32_t casterAuraStateNotField = column("CasterAuraStateNot");
    const uint32_t targetAuraStateNotField = column("TargetAuraStateNot");
    const uint32_t targetCreatureTypeField = column("TargetCreatureType");
    const uint32_t startRecoveryCategoryField = column("StartRecoveryCategory");
    const uint32_t startRecoveryTimeField = column("StartRecoveryTime");
    const uint32_t totemFields[2] = {column("Totem0"), column("Totem1")};
    const uint32_t totemCategoryFields[2] = {column("TotemCategory0"), column("TotemCategory1")};
    const uint32_t activeIconField = column("ActiveIconID");
    const uint32_t stanceBarOrderField = column("StanceBarOrder");
    if (attrEx2Field == 0xFFFFFFFFu || stanceBarOrderField == 0xFFFFFFFFu)
        LOG_ERROR("dbc_layouts.json lacks Spell.AttributesEx2 or Spell.StanceBarOrder: the stance bar "
                  "shows forms only (no paladin auras), in spell id order.");
    const uint32_t spellFocusField = column("RequiresSpellFocus");
    const uint32_t invTypeMaskField = column("EquippedItemInventoryTypeMask");
    const uint32_t miscFields[3] = {column("EffectMiscValue0"), column("EffectMiscValue1"),
                                    column("EffectMiscValue2")};
    if (activeIconField == 0xFFFFFFFFu || miscFields[0] == 0xFFFFFFFFu)
        LOG_ERROR("dbc_layouts.json lacks Spell.ActiveIconID or EffectMiscValue0-2: "
                  "no shapeshift forms or active stance icons. Deploy the current "
                  "expansion metadata into the data directory.");
    const uint32_t targetAFields[3] = {implicitTargetAField, column("EffectImplicitTargetA1"),
                                       column("EffectImplicitTargetA2")};
    const uint32_t targetBFields[3] = {column("EffectImplicitTargetB0"), column("EffectImplicitTargetB1"),
                                       column("EffectImplicitTargetB2")};
    const auto read = [&](uint32_t row, uint32_t field) {
        return field < fieldCount ? dbc->getUInt32(row, field) : 0u;
    };
    // Read off the file's own shape. Only TBC's layout named these two, so on
    // WotLK, Classic and Turtle every cooldown this client worked out for itself
    // came back zero - which is most of them, since the server sends a cooldown
    // only when it is correcting one the client should already have.
    const auto timing = pipeline::detectSpellTimingFields(dbc.get(), spellL);
    const uint32_t recoveryField = timing.recoveryTime;
    const uint32_t categoryRecoveryField = timing.categoryRecoveryTime;
    const uint32_t categoryField = timing.category;

    uint32_t count = dbc->getRecordCount();
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id = dbc->getUInt32(i, idField);
        if (id == 0) continue;
        std::string name = dbc->getString(i, nameField);
        std::string rank = dbc->getString(i, rankField);
        if (!name.empty()) {
            GameHandler::SpellNameEntry entry;
            entry.name = std::move(name);
            entry.rank = std::move(rank);
            if (descriptionField != 0xFFFFFFFF) {
                entry.description = dbc->getString(i, descriptionField);
            }
            if (entry.description.empty() && tooltipField != 0xFFFFFFFF) {
                entry.description = dbc->getString(i, tooltipField);
            }
            if (descVarField != 0xFFFFFFFF) {
                entry.descriptionVariableId = dbc->getUInt32(i, descVarField);
            }
            if (hasSchoolMask) {
                entry.schoolMask = dbc->getUInt32(i, schoolMaskField);
            } else if (hasSchoolEnum) {
                static constexpr uint32_t enumToBitmask[] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40};
                uint32_t e = dbc->getUInt32(i, schoolEnumField);
                entry.schoolMask = (e < 7) ? enumToBitmask[e] : 0;
            }
            if (hasDispelField) {
                entry.dispelType = static_cast<uint8_t>(dbc->getUInt32(i, dispelField));
            }
            if (hasAttrExField) {
                entry.attrEx = dbc->getUInt32(i, attrExField);
            }
            if (hasAttrField) {
                entry.attr = dbc->getUInt32(i, attrField);
            }
            if (targetsField != 0xFFFFFFFF) {
                entry.targetFlags = dbc->getUInt32(i, targetsField);
            }
            if (targetAuraStateField != 0xFFFFFFFF && targetAuraStateField < fieldCount) {
                entry.targetAuraState = dbc->getUInt32(i, targetAuraStateField);
            }
            // Load effect base points for $s1/$s2/$s3 tooltip substitution
            if (ebp0Field != 0xFFFFFFFF) entry.effectBasePoints[0] = static_cast<int32_t>(dbc->getUInt32(i, ebp0Field));
            for (int e = 0; e < 3; ++e) {
                if (dieSidesFields[e] < fieldCount && baseDiceFields[e] < fieldCount) {
                    entry.effectDieSides[e] = static_cast<int32_t>(dbc->getUInt32(i, dieSidesFields[e]));
                    entry.effectBaseDice[e] = static_cast<int32_t>(dbc->getUInt32(i, baseDiceFields[e]));
                }
            }
            if (ebp1Field != 0xFFFFFFFF) entry.effectBasePoints[1] = static_cast<int32_t>(dbc->getUInt32(i, ebp1Field));
            if (ebp2Field != 0xFFFFFFFF) entry.effectBasePoints[2] = static_cast<int32_t>(dbc->getUInt32(i, ebp2Field));
            if (implicitTargetAField != 0xFFFFFFFF && implicitTargetAField < fieldCount) {
                entry.implicitTargetA = dbc->getUInt32(i, implicitTargetAField);
            }
            const uint32_t effectFields[3] = {effect0Field, effect1Field, effect2Field};
            if (familyFlags0Field < fieldCount && familyFlags1Field < fieldCount) {
                entry.familyFlags = dbc->getUInt32(i, familyFlags0Field) |
                    (static_cast<uint64_t>(dbc->getUInt32(i, familyFlags1Field)) << 32);
            }
            if (equippedClassField < fieldCount && equippedMaskField < fieldCount) {
                entry.equippedItemClass = static_cast<int32_t>(dbc->getUInt32(i, equippedClassField));
                entry.equippedItemSubClassMask = dbc->getUInt32(i, equippedMaskField);
            }
            const uint32_t auraFields[3]   = {aura0Field, aura1Field, aura2Field};
            for (size_t effect = 0; effect < 3; ++effect) {
                if (effectFields[effect] != 0xFFFFFFFF && effectFields[effect] < fieldCount) {
                    entry.effectIds[effect] = dbc->getUInt32(i, effectFields[effect]);
                }
                if (auraFields[effect] != 0xFFFFFFFF && auraFields[effect] < fieldCount) {
                    entry.effectAuraIds[effect] = dbc->getUInt32(i, auraFields[effect]);
                }
                if (chainTargetFields[effect] < fieldCount)
                    entry.effectChainTargets[effect] = dbc->getUInt32(i, chainTargetFields[effect]);
            }
            // Duration: read DurationIndex and resolve via SpellDuration.dbc later
            if (durIdxField != 0xFFFFFFFF)
                entry.durationSec = static_cast<float>(dbc->getUInt32(i, durIdxField)); // store index temporarily
            // Range: read RangeIndex and resolve via SpellRange.dbc later
            if (rangeIdxField != 0xFFFFFFFF)
                entry.maxRange = static_cast<float>(dbc->getUInt32(i, rangeIdxField)); // store index temporarily
            // SpellVisualID: references SpellVisual.dbc for cast/impact M2 effects
            if (spellVisualIdField != 0xFFFFFFFF && spellVisualIdField < dbc->getFieldCount())
                entry.spellVisualId = dbc->getUInt32(i, spellVisualIdField);
            if (speedField != 0xFFFFFFFF && speedField < fieldCount)
                entry.missileSpeed = dbc->getFloat(i, speedField);
            if (categoryField != 0 && categoryField < fieldCount)
                entry.category = dbc->getUInt32(i, categoryField);
            if (recoveryField != 0xFFFFFFFF && recoveryField < fieldCount)
                entry.recoveryMs = dbc->getUInt32(i, recoveryField);
            if (categoryRecoveryField != 0xFFFFFFFF && categoryRecoveryField < fieldCount)
                entry.categoryRecoveryMs = dbc->getUInt32(i, categoryRecoveryField);
            if (hasEffectFields) {
                entry.createdItemId = pipeline::spellCreatedItem(*dbc, i, effectFields, itemTypeFields);
            }
            entry.attrEx2 = read(i, attrEx2Field);
            entry.attrEx3 = read(i, attrEx3Field);
            entry.attrEx5 = read(i, attrEx5Field);
            entry.stances = read(i, stancesField);
            entry.stancesNot = read(i, stancesNotField);
            entry.casterAuraState = read(i, casterAuraStateField);
            entry.casterAuraStateNot = read(i, casterAuraStateNotField);
            entry.targetAuraStateNot = read(i, targetAuraStateNotField);
            entry.targetCreatureType = read(i, targetCreatureTypeField);
            entry.startRecoveryCategory = read(i, startRecoveryCategoryField);
            entry.startRecoveryMs = read(i, startRecoveryTimeField);
            for (int t = 0; t < 2; ++t) {
                entry.totems[t] = read(i, totemFields[t]);
                entry.totemCategories[t] = read(i, totemCategoryFields[t]);
            }
            entry.activeIconId = read(i, activeIconField);
            entry.stanceBarOrder = read(i, stanceBarOrderField);
            entry.requiresSpellFocus = read(i, spellFocusField);
            entry.equippedItemInventoryTypeMask = read(i, invTypeMaskField);
            constexpr uint32_t kAuraModShapeshift = 36;
            for (int e = 0; e < 3; ++e)
                entry.effectMiscValues[e] = static_cast<int32_t>(read(i, miscFields[e]));
            for (int e = 0; e < 3; ++e)
                if (entry.effectAuraIds[e] == kAuraModShapeshift)
                    entry.shapeshiftForm = static_cast<uint8_t>(read(i, miscFields[e]));
            for (int e = 0; e < 3; ++e) {
                entry.implicitTargetsA[e] = read(i, targetAFields[e]);
                entry.implicitTargetsB[e] = read(i, targetBFields[e]);
            }
            if (hasReagentFields) {
                for (int r = 0; r < 8; ++r) {
                    entry.reagents[r].itemId = dbc->getUInt32(i, reagentField + r);
                    entry.reagents[r].count  = dbc->getUInt32(i, reagentCountField + r);
                }
            }
            owner_.spellNameCacheRef()[id] = std::move(entry);
        }
    }
    auto durDbc = am->loadDBC("SpellDuration.dbc");
    if (durDbc && durDbc->isLoaded()) {
        std::unordered_map<uint32_t, float> durMap;
        for (uint32_t di = 0; di < durDbc->getRecordCount(); ++di) {
            uint32_t durId = durDbc->getUInt32(di, 0);
            int32_t baseMs = static_cast<int32_t>(durDbc->getUInt32(di, 1));
            if (baseMs > 0 && baseMs < 100000000)
                durMap[durId] = baseMs / 1000.0f;
        }
        for (auto& [sid, entry] : owner_.spellNameCacheRef()) {
            uint32_t durIdx = static_cast<uint32_t>(entry.durationSec);
            if (durIdx > 0) {
                auto it = durMap.find(durIdx);
                entry.durationSec = (it != durMap.end()) ? it->second : 0.0f;
            }
        }
    }
    // Resolve the stored RangeIndex into an actual max range. Entries that cannot
    // be resolved fall back to -1 (unknown) so callers keep their old behaviour
    // rather than mistaking a raw index for a distance in yards.
    const auto* rangeL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellRange") : nullptr;
    auto rangeDbc = am->loadDBC("SpellRange.dbc");
    std::unordered_map<uint32_t, float> rangeMap;
    if (rangeDbc && rangeDbc->isLoaded() && rangeL) {
        const uint32_t maxRangeField = rangeL->field("MaxRange");
        if (maxRangeField != 0xFFFFFFFF && maxRangeField < rangeDbc->getFieldCount()) {
            for (uint32_t ri = 0; ri < rangeDbc->getRecordCount(); ++ri) {
                rangeMap[rangeDbc->getUInt32(ri, 0)] = rangeDbc->getFloat(ri, maxRangeField);
            }
        }
    }
    for (auto& [sid, entry] : owner_.spellNameCacheRef()) {
        if (entry.maxRange < 0.0f) continue; // no RangeIndex field in this layout
        auto it = rangeMap.find(static_cast<uint32_t>(entry.maxRange));
        entry.maxRange = (it != rangeMap.end()) ? it->second : -1.0f;
    }
    LOG_INFO("Trainer: Loaded ", owner_.spellNameCacheRef().size(), " spell names from Spell.dbc");
}

void SpellHandler::loadSkillLineAbilityDbc() {
    if (owner_.skillLineAbilityLoadedRef()) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    owner_.skillLineAbilityLoadedRef() = true;

    auto slaDbc = am->loadDBC("SkillLineAbility.dbc");
    if (slaDbc && slaDbc->isLoaded()) {
        const auto* slaL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("SkillLineAbility") : nullptr;
        const uint32_t slaSkillField = slaL ? (*slaL)["SkillLineID"] : 1;
        const uint32_t slaSpellField = slaL ? (*slaL)["SpellID"]     : 2;
        const uint32_t slaFieldCount = slaDbc->getFieldCount();
        const uint32_t slaNextField = slaL ? slaL->tryField("SupercededBySpell") : 0xFFFFFFFFu;
        if (slaNextField >= slaFieldCount)
            LOG_ERROR("dbc_layouts.json lacks SkillLineAbility.SupercededBySpell; talents whose spell a later rank replaced read unlearned");
        const bool hasDiffFields = (slaFieldCount > 11);
        for (uint32_t i = 0; i < slaDbc->getRecordCount(); i++) {
            uint32_t skillLineId = slaDbc->getUInt32(i, slaSkillField);
            uint32_t spellId = slaDbc->getUInt32(i, slaSpellField);
            if (spellId > 0 && slaNextField < slaFieldCount) {
                if (const uint32_t next = slaDbc->getUInt32(i, slaNextField)) supersededBy_[spellId] = next;
            }
            if (spellId > 0 && skillLineId > 0) {
                owner_.spellToSkillLineRef()[spellId] = skillLineId;
                if (hasDiffFields) {
                    uint32_t trivHigh = slaDbc->getUInt32(i, 10);
                    uint32_t trivLow  = slaDbc->getUInt32(i, 11);
                    uint32_t minRank  = slaDbc->getUInt32(i, 7);
                    if (trivHigh > 0 || trivLow > 0) {
                        auto cit = owner_.spellNameCacheRef().find(spellId);
                        if (cit != owner_.spellNameCacheRef().end()) {
                            cit->second.trivialSkillHigh = trivHigh;
                            cit->second.trivialSkillLow  = trivLow;
                            cit->second.minSkillRank     = minRank;
                        }
                    }
                }
            }
        }
        LOG_INFO("Trainer: Loaded ", owner_.spellToSkillLineRef().size(), " skill line abilities");
    }
}

const std::string& SpellHandler::getSpellFocusName(uint32_t focusId) {
    static const std::string kEmpty;
    if (!spellFocusDbcLoaded_) {
        spellFocusDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            auto dbc = am->loadDBC("SpellFocusObject.dbc");
            // Layout is stable across expansions: ID(0) + Name locstring
            // whose English text sits at field 1.
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    uint32_t id = dbc->getUInt32(i, 0);
                    std::string name = dbc->getString(i, 1);
                    if (id != 0 && !name.empty())
                        spellFocusNames_[id] = std::move(name);
                }
                LOG_INFO("Loaded ", spellFocusNames_.size(), " spell focus object names");
            }
        }
    }
    auto it = spellFocusNames_.find(focusId);
    return it != spellFocusNames_.end() ? it->second : kEmpty;
}

const std::string& SpellHandler::getTotemCategoryName(uint32_t categoryId) {
    static const std::string kEmpty;
    if (!totemCategoryDbcLoaded_) {
        totemCategoryDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            // TBC/WotLK only - absent in Vanilla, where totem failures carry
            // item ids instead of category ids.
            auto dbc = am->loadDBC("TotemCategory.dbc");
            // ID(0) + Name locstring whose English text sits at field 1.
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    uint32_t id = dbc->getUInt32(i, 0);
                    std::string name = dbc->getString(i, 1);
                    if (id != 0 && !name.empty())
                        totemCategoryNames_[id] = std::move(name);
                }
                LOG_INFO("Loaded ", totemCategoryNames_.size(), " totem category names");
            }
        }
    }
    auto it = totemCategoryNames_.find(categoryId);
    return it != totemCategoryNames_.end() ? it->second : kEmpty;
}

uint32_t SpellHandler::tradeskillOpenerSkillLine(uint32_t spellId) {
    owner_.loadSpellNameCache();
    owner_.loadSkillLineDbc();
    owner_.loadSkillLineAbilityDbc();

    // What "this spell opens the trade skill window" is actually written as.
    static constexpr uint32_t SPELL_EFFECT_TRADE_SKILL = 47;

    // Silent until now, and this chain has four ways to answer no that look
    // identical from outside the client: the profession spell is cast, nothing
    // opens, nothing is said. It was reported that way for First Aid. The one
    // line it did have was at info, and the log a bug report arrives with is
    // warnings only - so the report came back with no line about it at all.
    //
    // Only for a spell that reached a profession skill line, which is a
    // handful of casts rather than every one.
    auto slIt = owner_.spellToSkillLineRef().find(spellId);
    if (slIt == owner_.spellToSkillLineRef().end()) return 0;
    const uint32_t skillLine = slIt->second;

    auto catIt = owner_.skillLineCategoriesRef().find(skillLine);
    if (catIt == owner_.skillLineCategoriesRef().end()) {
        LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                    ") is in skill line ", skillLine,
                    ", which SkillLine.dbc has no category for - not opening a window");
        return 0;
    }
    if (!spellclass::isProfessionSkillLine(skillLine, catIt->second)) return 0;

    // Spell.dbc says which spells open this window: effect 47, on eighty-one of
    // them, and on nothing else. That is the answer rather than a sign of it.
    //
    // The heuristic below it - the opener is named after its skill line - was
    // what decided this before, and it is right for Cooking and wrong for
    // everything whose window is not named after its skill: Smelting opens
    // Mining, and Weaponsmith, Gnomish Engineer, Shadoweave Tailoring and the
    // rest of the specialisations open their parent's. Smelting was carried by
    // a hardcoded 2656 and the others were simply missing.
    //
    // The name test is kept as the second answer rather than replaced by the
    // first. A private server's Spell.dbc is edited, and a profession whose
    // opener has lost its effect there would otherwise stop opening - where
    // before this change it worked, because its name still matched.
    bool opensWindow = false;
    auto cacheIt = owner_.spellNameCacheRef().find(spellId);
    if (cacheIt != owner_.spellNameCacheRef().end()) {
        for (uint32_t effect : cacheIt->second.effectIds) {
            if (effect == SPELL_EFFECT_TRADE_SKILL) { opensWindow = true; break; }
        }
    }
    if (!opensWindow) {
        const std::string& spellName = owner_.getSpellName(spellId);
        auto nameIt = owner_.skillLineNamesRef().find(skillLine);
        opensWindow = !spellName.empty() &&
                      nameIt != owner_.skillLineNamesRef().end() &&
                      spellName == nameIt->second;
    }
    if (!opensWindow) {
        LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                    ") is in skill line ", skillLine,
                    " but has no trade-skill effect and is not named after the line - "
                    "casting it normally");
        return 0;
    }

    // Only open a window that will actually list something: require at least
    // one known recipe (creates an item or consumes reagents) in this line.
    // This keeps Fishing falling through to a normal bobber cast.
    for (uint32_t known : knownSpells_) {
        if (known == spellId) continue;
        auto kslIt = owner_.spellToSkillLineRef().find(known);
        if (kslIt == owner_.spellToSkillLineRef().end() || kslIt->second != skillLine) continue;
        auto cacheIt = owner_.spellNameCacheRef().find(known);
        if (cacheIt == owner_.spellNameCacheRef().end()) continue;
        const auto& entry = cacheIt->second;
        bool hasReagents = false;
        for (const auto& reagent : entry.reagents) {
            if (reagent.itemId != 0) { hasReagents = true; break; }
        }
        if (entry.createdItemId != 0 || hasReagents) return skillLine;
    }
    // An opener with nothing behind it. Fishing reaches here every cast and is
    // meant to; a profession reaching it means the recipes are missing, which
    // is not the same fault and cannot be told apart from outside.
    LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                ") opens skill line ", skillLine,
                " but no known spell in that line creates an item or takes "
                "reagents - not opening an empty window");
    return 0;
}

// Trainer spell categorisation lives in InventoryHandler::categorizeTrainerSpells,
// which handleTrainerList calls and which reads InventoryHandler's own populated
// currentTrainerList_. A stale duplicate here read GameHandler's copy of that
// list - a copy nothing ever writes - so it always categorised an empty list;
// it had no caller and its output (GameHandler's trainerTabs_) no reader, the
// UI going through getTrainerTabs, which delegates to InventoryHandler. Removed
// with the dead GameHandler members it was the only user of, so no one later
// wires up the empty-copy version. See [[dead_duplicate_state]].

const int32_t* SpellHandler::getSpellEffectBasePoints(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.effectBasePoints : nullptr;
}

float SpellHandler::getSpellDuration(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.durationSec : 0.0f;
}

const std::string& SpellHandler::getSpellName(uint32_t spellId) const {
    // Lazy-load Spell.dbc so callers don't need to know about initialization order.
    // Every other DBC-backed getter (getSpellDescription, getSpellSchoolMask, etc.)
    // already does this; these two were missed.
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.name : SPELL_EMPTY_STRING;
}

const std::string& SpellHandler::getSpellRank(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.rank : SPELL_EMPTY_STRING;
}

const std::string& SpellHandler::getSpellDescription(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.description : SPELL_EMPTY_STRING;
}

std::string SpellHandler::getEnchantName(uint32_t enchantId) const {
    if (enchantId == 0) return {};
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return {};
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded()) return {};
    const auto* sieL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
    const uint32_t nameField = pipeline::detectEnchantmentNameField(dbc.get(), sieL);
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        if (dbc->getUInt32(i, 0) == enchantId) {
            return dbc->getString(i, nameField);
        }
    }
    return {};
}

uint32_t SpellHandler::getEnchantGemItem(uint32_t enchantId) const {
    if (enchantId == 0) return 0;
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return 0;
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded()) return 0;
    const auto* sieL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
    const uint32_t gemField = pipeline::detectEnchantmentGemItemField(dbc.get(), sieL);
    if (gemField == 0) return 0;
    const int32_t row = dbc->findRecordById(enchantId);
    if (row < 0) return 0;
    return dbc->getUInt32(static_cast<uint32_t>(row), gemField);
}

uint32_t SpellHandler::getEnchantCondition(uint32_t enchantId) const {
    if (enchantId == 0) return 0;
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return 0;
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded()) return 0;
    const auto* sieL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
    // EnchantmentCondition follows the gem item (CMaNGOS SpellItemEnchantmentEntry:
    // GemID, EnchantmentCondition): Relentless Earthstorm Diamond's 3154 names 67.
    const uint32_t gemField = pipeline::detectEnchantmentGemItemField(dbc.get(), sieL);
    if (gemField == 0 || gemField + 1 >= dbc->getFieldCount()) return 0;
    const int32_t row = dbc->findRecordById(enchantId);
    if (row < 0) return 0;
    return dbc->getUInt32(static_cast<uint32_t>(row), gemField + 1);
}

uint8_t SpellHandler::getSpellDispelType(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.dispelType : 0;
}

bool SpellHandler::isSpellInterruptible(uint32_t spellId) const {
    if (spellId == 0) return true;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return true;
    return (it->second.attrEx & 0x00000010u) == 0;
}

bool SpellHandler::isSpellPassive(uint32_t spellId) const {
    if (spellId == 0) return false;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    return (it->second.attr & 0x00000040u) != 0;   // SPELL_ATTR0_PASSIVE
}

uint32_t SpellHandler::getSpellSchoolMask(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.schoolMask : 0;
}

uint32_t SpellHandler::getSpellTargetFlags(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.targetFlags : 0;
}

uint32_t SpellHandler::resolveHighestKnownRank(uint32_t spellId) const {
    if (spellId == 0 || knownSpells_.count(spellId) > 0) return spellId;

    loadSpellNameCache();
    const auto& cache = owner_.spellNameCacheRef();

    // Adapt the spell name cache to the pure resolver in spell_classification.hpp.
    thread_local spellclass::SpellRankInfo scratch;
    auto lookup = [&cache](uint32_t id) -> const spellclass::SpellRankInfo* {
        auto it = cache.find(id);
        if (it == cache.end()) return nullptr;
        scratch.name = it->second.name;
        scratch.rank = it->second.rank;
        return &scratch;
    };

    const uint32_t best = spellclass::resolveHighestKnownRank(spellId, knownSpells_, lookup);
    if (best != spellId) {
        LOG_INFO("Superseded rank: casting ", best, " instead of ", spellId);
    }
    return best;
}

float SpellHandler::getSpellMaxRange(uint32_t spellId) const {
    if (spellId == 0) return -1.0f;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.maxRange : -1.0f;
}

bool SpellHandler::isSpellKnownToClient(uint32_t spellId) const {
    if (spellId == 0) return false;
    loadSpellNameCache();
    return owner_.spellNameCacheRef().count(spellId) != 0;
}

uint32_t SpellHandler::getSpellImplicitTargetA(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.implicitTargetA : 0;
}

uint32_t SpellHandler::getActiveActionSpellId() const {
    if (casting_) return currentCastSpellId_;
    if (pendingCastSpellId_) return pendingCastSpellId_;
    if (const uint32_t targeting = owner_.pendingUnitTargetSpell(); targeting != 0) return targeting;
    return restorationActive_ ? restorationSpellId_ : nextSwingSpellId_;
}

bool SpellHandler::unitTakesAim(uint64_t guid, spellclass::UnitAim aim) const {
    if (guid == 0) return false;
    if (guid == owner_.getPlayerGuid()) {
        return aim != spellclass::UnitAim::Enemy &&
               aim != spellclass::UnitAim::DeadFriend &&
               aim != spellclass::UnitAim::None;
    }
    const auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity || !entity->isUnit()) return false;
    const auto& unit = static_cast<const Unit&>(*entity);
    // Friendly as UnitCanAssist answers it: never merely neutral wildlife.
    const bool friendly = !unit.isHostile() && owner_.unitReactionToPlayer(unit) >= 5;
    switch (aim) {
        case spellclass::UnitAim::Enemy: return owner_.canPlayerAttackUnit(unit);
        case spellclass::UnitAim::Friend: return friendly;
        case spellclass::UnitAim::GroupMember: {
            if (!friendly || !owner_.isInGroup()) return false;
            const auto& members = owner_.getPartyData().members;
            return std::any_of(members.begin(), members.end(),
                               [guid](const GroupMember& m) { return m.guid == guid; });
        }
        case spellclass::UnitAim::Any: return true;
        case spellclass::UnitAim::DeadFriend: return friendly && unit.getHealth() == 0;
        case spellclass::UnitAim::None: return false;
    }
    return false;
}

bool SpellHandler::canSpellTargetUnit(uint32_t spellId, uint64_t guid) const {
    if (spellId == 0 || guid == 0) return false;
    const auto aim = spellclass::unitAim(getSpellImplicitTargetA(spellId), getSpellTargetFlags(spellId));
    return aim != spellclass::UnitAim::None && unitTakesAim(guid, aim);
}

bool SpellHandler::isSelfCastSpell(uint32_t spellId) const {
    if (spellId == 0) return false;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    // SpellRange "Self Only" has a max range of 0 - the spell cannot reach any
    // other unit, so it is cast on the caster no matter what is targeted.
    // A negative range means SpellRange.dbc was unavailable; assume not self-cast.
    return spellclass::isSelfCastRange(it->second.maxRange);
}

const std::string& SpellHandler::getSkillLineName(uint32_t skillLineId) const {
    // By skill line id, which is what every caller holds: the trade skill
    // window's own line and a trainer service's required skill. Reading the id
    // as a spell and following SkillLineAbility gave a real name for the wrong
    // skill - Tailoring is line 197, spell 197 is a Two-Handed Axes rank, so
    // the tailoring window was titled "Two-Handed Axes".
    owner_.loadSkillLineDbc();
    auto nameIt = owner_.skillLineNamesRef().find(skillLineId);
    return (nameIt != owner_.skillLineNamesRef().end()) ? nameIt->second : SPELL_EMPTY_STRING;
}

// ============================================================
// Skill DBC methods (moved from GameHandler)
// ============================================================

void SpellHandler::loadSkillLineDbc() {
    if (owner_.skillLineDbcLoadedRef()) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    owner_.skillLineDbcLoadedRef() = true;

    auto dbc = am->loadDBC("SkillLine.dbc");
    if (!dbc || !dbc->isLoaded()) {
        LOG_WARNING("GameHandler: Could not load SkillLine.dbc");
        return;
    }

    const auto* slL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("SkillLine") : nullptr;
    const uint32_t slIdField   = slL ? (*slL)["ID"]       : 0;
    const uint32_t slCatField  = slL ? (*slL)["Category"] : 1;
    const uint32_t slNameField = slL ? (*slL)["Name"]     : 3;
    // The icon column moved between expansions with the locale block in front
    // of it: 37 where there is a description and an alternate verb, 21 in the
    // vanilla-era file that has neither. Both were read off the files rather
    // than assumed, and the default is only reached with no layout at all.
    const uint32_t slIconField = slL ? (*slL)["SpellIcon"] : 37;
    // The description moves with the same locale block: 20 where the file
    // carries seventeen name columns, 12 where it carries nine. Read off the
    // files rather than assumed, like the icon beside it.
    const uint32_t slDescField = slL ? (*slL)["Description"] : 20;
    const uint32_t fieldCount  = dbc->getFieldCount();
    for (uint32_t i = 0; i < dbc->getRecordCount(); i++) {
        uint32_t id = dbc->getUInt32(i, slIdField);
        uint32_t category = dbc->getUInt32(i, slCatField);
        std::string name = dbc->getString(i, slNameField);
        if (id > 0 && !name.empty()) {
            owner_.skillLineNamesRef()[id] = name;
            owner_.skillLineCategoriesRef()[id] = category;
            // Guarded on the count, because a layout naming a column this file
            // does not have would otherwise read past the end of the row and
            // give every tab the same nonsense icon rather than none.
            if (slIconField < fieldCount) {
                if (uint32_t icon = dbc->getUInt32(i, slIconField); icon > 0) {
                    owner_.skillLineIconsRef()[id] = icon;
                }
            }
            if (slDescField < fieldCount) {
                std::string desc = dbc->getString(i, slDescField);
                if (!desc.empty()) owner_.skillLineDescriptionsRef()[id] = std::move(desc);
            }
        }
    }
    LOG_INFO("GameHandler: Loaded ", owner_.skillLineNamesRef().size(), " skill line names");

    // The eight headings the skills tab groups under, read from the file that
    // names them rather than written out here - and with the order the file
    // itself gives, which is the order the original tab draws them in:
    // Attributes, Class Skills, Professions, Secondary Skills, Weapon Skills,
    // Armor Proficiencies, Languages, Not Displayed.
    auto catDbc = am->loadDBC("SkillLineCategory.dbc");
    if (!catDbc || !catDbc->isLoaded()) {
        LOG_WARNING("GameHandler: Could not load SkillLineCategory.dbc");
        return;
    }
    // Nineteen fields: the id, seventeen locale columns, and the sort index
    // last. Taken from the end rather than by number so a shorter localised
    // build still finds it.
    const uint32_t catFields = catDbc->getFieldCount();
    for (uint32_t i = 0; i < catDbc->getRecordCount(); i++) {
        const uint32_t id = catDbc->getUInt32(i, 0);
        if (id == 0) continue;
        std::string name = catDbc->getString(i, 1);
        if (!name.empty()) owner_.skillCategoryNamesRef()[id] = std::move(name);
        if (catFields >= 2) {
            owner_.skillCategorySortRef()[id] = catDbc->getUInt32(i, catFields - 1);
        }
    }
    LOG_INFO("GameHandler: Loaded ", owner_.skillCategoryNamesRef().size(),
             " skill categories");
}

void SpellHandler::extractSkillFields(const FlatFieldMap& fields) {
    loadSkillLineDbc();

    const uint16_t PLAYER_SKILL_INFO_START = fieldIndex(UF::PLAYER_SKILL_INFO_START);
    static constexpr int MAX_SKILL_SLOTS = 128;

    std::unordered_map<uint32_t, PlayerSkill> newSkills;

    for (int slot = 0; slot < MAX_SKILL_SLOTS; slot++) {
        uint16_t baseField = PLAYER_SKILL_INFO_START + slot * 3;

        auto idIt = fields.find(baseField);
        if (idIt == fields.end()) continue;

        uint32_t raw0 = idIt->second;
        uint16_t skillId = raw0 & 0xFFFF;
        if (skillId == 0) continue;

        auto valIt = fields.find(baseField + 1);
        if (valIt == fields.end()) continue;

        uint32_t raw1 = valIt->second;
        uint16_t value = raw1 & 0xFFFF;
        uint16_t maxValue = (raw1 >> 16) & 0xFFFF;

        uint16_t bonusTemp = 0;
        uint16_t bonusPerm = 0;
        auto bonusIt = fields.find(static_cast<uint16_t>(baseField + 2));
        if (bonusIt != fields.end()) {
            bonusTemp = bonusIt->second & 0xFFFF;
            bonusPerm = (bonusIt->second >> 16) & 0xFFFF;
        }

        PlayerSkill skill;
        skill.skillId = skillId;
        skill.value = value;
        skill.maxValue = maxValue;
        skill.bonusTemp = bonusTemp;
        skill.bonusPerm = bonusPerm;
        newSkills[skillId] = skill;
    }

    const bool initialSkills = owner_.playerSkillsRef().empty();
    for (const auto& [skillId, skill] : newSkills) {
        if (skill.value == 0) continue;
        auto oldIt = owner_.playerSkillsRef().find(skillId);
        // A skill line that was not there: native 2.4.3 prints
        // ERR_SKILL_GAINED_S, "You have gained the Poisons skill.", when a
        // rogue learns Poisons. Not for the lines a login brings.
        if (oldIt == owner_.playerSkillsRef().end() && !initialSkills) {
            const auto catIt = owner_.skillLineCategoriesRef().find(skillId);
            const uint32_t category = catIt != owner_.skillLineCategoriesRef().end() ? catIt->second : 0;
            const std::string pattern = owner_.globalString("ERR_SKILL_GAINED_S");
            const std::string& name = owner_.getSkillName(skillId);
            if (category != 5 && category != 10 && category != 12 && !name.empty() && !pattern.empty()) {
                std::string text = pattern;
                if (const size_t at = text.find("%s"); at != std::string::npos) text.replace(at, 2, name);
                owner_.addLocalChatLine(ChatType::SKILL, text);
            }
            continue;
        }
        // Any change of the value, down as well: 2.4.3 printed "Your skill in
        // First Aid has increased to 1." when .setskill took it from 375 to 1.
        if (oldIt != owner_.playerSkillsRef().end() && skill.value != oldIt->second.value) {
            auto catIt = owner_.skillLineCategoriesRef().find(skillId);
            if (catIt != owner_.skillLineCategoriesRef().end()) {
                uint32_t category = catIt->second;
                if (category == 5 || category == 10 || category == 12) {
                    continue;
                }
            }

            const std::string& name = owner_.getSkillName(skillId);
            std::string skillName = name.empty() ? ("Skill #" + std::to_string(skillId)) : name;
            owner_.addLocalChatLine(ChatType::SKILL, "Your skill in " + skillName + " has increased to " + std::to_string(skill.value) + ".");
        }
    }

    bool skillsChanged = (newSkills.size() != owner_.playerSkillsRef().size());
    if (!skillsChanged) {
        for (const auto& [id, sk] : newSkills) {
            auto it = owner_.playerSkillsRef().find(id);
            if (it == owner_.playerSkillsRef().end() || it->second.value != sk.value) {
                skillsChanged = true;
                break;
            }
        }
    }
    owner_.playerSkillsRef() = std::move(newSkills);
    if (skillsChanged) {
        owner_.fireAddonEvent("SKILL_LINES_CHANGED", {});
        if (owner_.isTrainerWindowOpen()) owner_.fireAddonEvent("TRAINER_UPDATE", {});
    }
}

void SpellHandler::extractExploredZoneFields(const FlatFieldMap& fields) {
    const size_t zoneCount = owner_.getPacketParsers()
        ? static_cast<size_t>(owner_.getPacketParsers()->exploredZonesCount())
        : GameHandler::PLAYER_EXPLORED_ZONES_COUNT;

    if (owner_.playerExploredZonesRef().size() != GameHandler::PLAYER_EXPLORED_ZONES_COUNT) {
        owner_.playerExploredZonesRef().assign(GameHandler::PLAYER_EXPLORED_ZONES_COUNT, 0u);
    }

    const bool wasInitialized = owner_.hasPlayerExploredZonesRef();
    bool foundAny = false;
    bool changed = false;
    for (size_t i = 0; i < zoneCount; i++) {
        const uint16_t fieldIdx = static_cast<uint16_t>(fieldIndex(UF::PLAYER_EXPLORED_ZONES_START) + i);
        auto it = fields.find(fieldIdx);
        if (it == fields.end()) continue;
        if (owner_.playerExploredZonesRef()[i] != it->second) {
            owner_.playerExploredZonesRef()[i] = it->second;
            changed = true;
        }
        foundAny = true;
    }
    for (size_t i = zoneCount; i < GameHandler::PLAYER_EXPLORED_ZONES_COUNT; i++) {
        owner_.playerExploredZonesRef()[i] = 0u;
    }

    if (foundAny) {
        owner_.hasPlayerExploredZonesRef() = true;
        if (wasInitialized && changed) {
            owner_.fireAddonEvent("WORLD_MAP_UPDATE", {});
        }
    }
}

// ============================================================
// Moved opcode handlers (from GameHandler::registerOpcodeHandlers)
// ============================================================

void SpellHandler::handleCastResult(network::Packet& packet) {
    uint32_t castResultSpellId = 0;
    uint8_t  castResult        = 0;
    uint32_t castResultMiscArg = 0;
    uint32_t castResultMiscArg2 = 0;
    if (owner_.getPacketParsers()->parseCastResult(packet, castResultSpellId, castResult,
                                                   castResultMiscArg, castResultMiscArg2)) {
        LOG_DEBUG("SMSG_CAST_RESULT: spellId=", castResultSpellId, " result=", static_cast<int>(castResult));
        if (castResult != 0) {
            clearPendingCast();
            if (spellclass::isFishingCast(castResultSpellId)) {
                const auto& movement = owner_.movementInfoRef();
                LOG_WARNING("Fishing cast failed: spell=", castResultSpellId,
                            " result=", static_cast<int>(castResult),
                            " pos=(", movement.x, ",", movement.y, ",", movement.z, ")",
                            " facing=", movement.orientation,
                            " selectedTarget=0x", std::hex, owner_.getTargetGuid(), std::dec);
            }
            const uint64_t gatherGoGuid = owner_.lastInteractedGoGuidRef();
            const bool gatherCast = gatherGoGuid != 0 && isGatherSpellId(castResultSpellId);
            const bool started = casting_ && !castIsChannel_ && currentCastSpellId_ == castResultSpellId;
            casting_ = false; castIsChannel_ = false; currentCastSpellId_ = 0;
            clearPendingCast(); castTimeRemaining_ = 0.0f;
            if (auto* renderer = owner_.services().renderer) {
                if (auto* svs = renderer->getSpellVisualSystem())
                    svs->cancelPrecastVisuals(owner_.resolveUnitRenderInstance(owner_.getPlayerGuid()));
            }
            owner_.lastInteractedGoGuidRef() = 0;
            owner_.pendingGameObjectInteractGuidRef() = 0;
            craftQueueSpellId_ = 0; craftQueueRemaining_ = 0;
            queuedSpellId_ = 0; queuedSpellTarget_ = 0;
            if (castResult == kSpellFailedNotReady) {
                seedCooldownFromSpellInfo(castResultSpellId);
            }
            if (gatherCast && shouldDespawnGatherTarget(castResult)) {
                owner_.despawnGameObjectLocally(gatherGoGuid);
            }
            if (const std::string errMsg = castFailureText(owner_, castResultSpellId, castResult,
                                                              castResultMiscArg, castResultMiscArg2);
                !errMsg.empty()) {
                owner_.addUIError(errMsg, /*playUiErrorSound=*/false);
            }
            playSpellFizzle(castResultSpellId);
            if (!gatherCast) {
                int powerType = -1;
                if (auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
                    if (auto playerUnit = std::dynamic_pointer_cast<Unit>(playerEntity)) {
                        powerType = playerUnit->getPowerType();
                    }
                }
                const auto* failedEntry = owner_.getSpellNameEntry(castResultSpellId);
                const bool isAbility = failedEntry && ((failedEntry->attr & 0x10u) != 0u);
                if (auto speech = errorSpeechForCastResult(castResultSpellId, castResult, powerType, isAbility)) {
                    owner_.playErrorSpeech(*speech);
                }
            }
            if (owner_.spellCastFailedCallbackRef()) owner_.spellCastFailedCallbackRef()(castResultSpellId);
                owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs("player", castResultSpellId));
                if (started) owner_.fireAddonEvent("UNIT_SPELLCAST_STOP", spellcastArgs("player", castResultSpellId));
            // The second of the two chat writes. See handleCastFailed.
        }
    }
}

void SpellHandler::handleSpellFailedOther(network::Packet& packet) {
    // A whole guid on classic, packed on TBC and WotLK.
    uint64_t failOtherGuid = isClassicLikeExpansion()
        ? (packet.hasRemaining(8) ? packet.readUInt64() : 0)
        : packet.readPackedGuid();
    // Classic/TBC: uint32 spellId. WotLK: uint8 castCount + uint32 spellId + uint8 reason.
    uint32_t wireSpellId = 0;
    if (!isPreWotlk() && packet.hasRemaining(6)) {
        (void)packet.readUInt8();
        wireSpellId = packet.readUInt32();
        (void)packet.readUInt8();
    } else if (packet.hasRemaining(4)) {
        wireSpellId = packet.readUInt32();
    }
    if (failOtherGuid != 0 && failOtherGuid != owner_.getPlayerGuid()) {
        uint32_t failedSpellId = wireSpellId;
        if (failedSpellId == 0) {
            if (const auto* st = getUnitCastState(failOtherGuid)) failedSpellId = st->spellId;
        }
        unitCastStates_.erase(failOtherGuid);
        if (auto* renderer = owner_.services().renderer) {
            if (auto* svs = renderer->getSpellVisualSystem()) {
                svs->cancelPrecastVisuals(owner_.resolveUnitRenderInstance(failOtherGuid));
            }
        }
        if (owner_.spellCastAnimCallbackRef()) {
            owner_.spellCastAnimCallbackRef()(failOtherGuid, SpellAnimPhase::STOP, failedSpellId);
        }
        if (owner_.addonEventCallbackRef()) {
            std::string unitId;
            if (failOtherGuid == owner_.getTargetGuid())     unitId = "target";
            else if (failOtherGuid == owner_.focusGuidRef()) unitId = "focus";
            if (!unitId.empty()) {
                owner_.fireAddonEvent("UNIT_SPELLCAST_FAILED", spellcastArgs(unitId, failedSpellId));
                owner_.fireAddonEvent("UNIT_SPELLCAST_STOP",   spellcastArgs(unitId, failedSpellId));
            }
        }
    }
    packet.skipAll();
}

void SpellHandler::handleClearCooldown(network::Packet& packet) {
    if (packet.hasRemaining(4)) {
        const uint32_t spellId = packet.readUInt32();
        uint64_t guid = 0;
        if (packet.hasRemaining(8)) guid = packet.readUInt64();
        const bool isPet = isControlledPetOrCharmGuid(guid);
        const auto* se = owner_.getSpellNameEntry(spellId);
        const uint32_t catId = se ? se->category : 0u;
        (isPet ? petCooldowns_ : cooldowns_).clear(spellId, catId);
        if (!isPet) {
            syncActionBarCooldowns(spellId, catId);
        }
        if (isPet) {
            notifyPetCooldownChanged(/*anyExpired=*/true);
        } else if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
            owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
        }
    }
}

void SpellHandler::handleModifyCooldown(network::Packet& packet) {
    // uint32 spellId, uint64 playerGuid, int32 cooldownMod - the guid was not
    // read, so the change in milliseconds came from its low half and the
    // cooldown moved by whatever that happened to be.
    if (packet.hasRemaining(16)) {
        const uint32_t spellId = packet.readUInt32();
        const uint64_t guid    = packet.readUInt64();
        const int32_t  diffMs  = static_cast<int32_t>(packet.readUInt32());
        const float diffSec = diffMs / 1000.0f;
        const bool isPet = isControlledPetOrCharmGuid(guid);
        const auto* se = owner_.getSpellNameEntry(spellId);
        const uint32_t catId = se ? se->category : 0u;
        if ((isPet ? petCooldowns_ : cooldowns_).modify(spellId, catId, diffSec)) {
            if (!isPet) {
                syncActionBarCooldowns(spellId, catId);
            }
            if (isPet) {
                notifyPetCooldownChanged(/*anyExpired=*/diffSec < 0.0f && getPetSpellCooldown(spellId) <= 0.0f);
            } else if (owner_.addonEventCallbackRef()) {
                owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
                owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
            }
        }
    }
}

void SpellHandler::handlePlaySpellVisual(network::Packet& packet) {
    if (!packet.hasRemaining(12)) return;
    uint64_t casterGuid = packet.readUInt64();
    uint32_t visualId   = packet.readUInt32();
    if (visualId == 0) return;
    auto* renderer = owner_.services().renderer;
    if (!renderer) return;
    glm::vec3 spawnPos;
    if (casterGuid == owner_.getPlayerGuid()) {
        spawnPos = renderer->getCharacterPosition();
    } else {
        auto entity = owner_.getEntityManager().getEntity(casterGuid);
        if (!entity) return;
        glm::vec3 canonical(entity->getLatestX(), entity->getLatestY(), entity->getLatestZ());
        spawnPos = core::coords::canonicalToRender(canonical);
    }
    if (auto* sv = renderer->getSpellVisualSystem())
        sv->playSpellVisualKit(visualId, spawnPos,
                               owner_.resolveUnitRenderInstance(casterGuid));
}

void SpellHandler::handleSpellModifier(network::Packet& packet, bool isFlat) {
    auto& modMap = isFlat ? owner_.spellFlatModsRef() : owner_.spellPctModsRef();
    while (packet.hasRemaining(6)) {
        uint8_t groupIndex = packet.readUInt8();
        uint8_t modOpRaw   = packet.readUInt8();
        int32_t value      = static_cast<int32_t>(packet.readUInt32());
        // groupIndex is a SpellFamilyFlags bit, 0 to 63.
        if (groupIndex > 63 || modOpRaw >= GameHandler::SPELL_MOD_OP_COUNT) {
            LOG_WARNING("Spell modifier out of range: group ", static_cast<int>(groupIndex),
                        " op ", static_cast<int>(modOpRaw));
            continue;
        }
        GameHandler::SpellModKey key{ .op = static_cast<GameHandler::SpellModOp>(modOpRaw), .group = groupIndex };
        modMap[key] = value;
        LOG_INFO("Spell modifier (", isFlat ? "flat" : "pct", "): group ", static_cast<int>(groupIndex),
                 " op ", static_cast<int>(modOpRaw), " value ", value);
    }
    packet.skipAll();
}

void SpellHandler::handleSpellDelayed(network::Packet& packet) {
    // A whole guid on classic, packed on TBC and WotLK.
    const bool spellDelayFullGuid = isClassicLikeExpansion();
    if (!packet.hasRemaining(spellDelayFullGuid ? 8u : 1u) ) return;
    uint64_t caster = spellDelayFullGuid
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(4)) return;
    uint32_t delayMs = packet.readUInt32();
    if (delayMs == 0) return;
    float delaySec = delayMs / 1000.0f;
    bool castActive = false;
    if (caster == owner_.getPlayerGuid()) {
        if (casting_ && !castIsChannel_) {
            castTimeRemaining_ = std::min(castTimeTotal_, castTimeRemaining_ + delaySec);
            castActive = true;
        }
    } else {
        auto it = unitCastStates_.find(caster);
        if (it != unitCastStates_.end() && it->second.casting && !it->second.isChannel) {
            it->second.timeRemaining = std::min(it->second.timeTotal, it->second.timeRemaining + delaySec);
            castActive = true;
        }
    }
    // Extend precast hand/base visuals so melee pushback does not expire them
    // before SMSG_SPELL_GO arrives (both local and remote casters).
    if (castActive) {
        if (auto* renderer = owner_.services().renderer) {
            if (auto* svs = renderer->getSpellVisualSystem()) {
                svs->delayPrecastVisuals(owner_.resolveUnitRenderInstance(caster), delayMs);
            }
        }
    }
    // The cast bar redraws itself from this: it is already on screen and its
    // end moved, so without the event it counts down to the wrong moment.
    const std::string delayedUnit = owner_.guidToUnitId(caster);
    if (!delayedUnit.empty()) {
        owner_.fireAddonEvent("UNIT_SPELLCAST_DELAYED", {delayedUnit});
    }
}

// ============================================================
// Extracted opcode handlers (from registerOpcodeHandlers)
// ============================================================

void SpellHandler::handleSpellLogMiss(network::Packet& packet) {
    // spellId(4) + uint64 caster + uint8 unk + uint32 count
    //   + count × (uint64 victim + uint8 missInfo), guids whole in every
    // expansion (AzerothCore's WorldObject::SendSpellMiss, cmangos's
    // Unit::SendSpellMiss).
    if (!packet.hasRemaining(12)) { packet.skipAll(); return; }
    uint32_t spellId = packet.readUInt32();
    uint64_t casterGuid = packet.readUInt64();
    if (!packet.hasRemaining(5)) return;
    /*uint8_t unk =*/ packet.readUInt8();
    const uint32_t rawCount = packet.readUInt32();
    if (rawCount > 128) {
        LOG_WARNING("SMSG_SPELLLOGMISS: miss count capped (requested=", rawCount, ")");
    }
    const uint32_t storedLimit = std::min<uint32_t>(rawCount, 128u);

    struct SpellMissLogEntry {
        uint64_t victimGuid = 0;
        uint8_t missInfo = 0;
    };
    std::vector<SpellMissLogEntry> parsedMisses;
    parsedMisses.reserve(storedLimit);

    for (uint32_t i = 0; i < rawCount; ++i) {
        if (!packet.hasRemaining(9)) {
            packet.skipAll();
            return;
        }
        const uint64_t victimGuid = packet.readUInt64();
        const uint8_t missInfo = packet.readUInt8();
        if (i < storedLimit) {
            parsedMisses.push_back({.victimGuid = victimGuid, .missInfo = missInfo});
        }
    }

    const uint32_t schoolMask = owner_.getSpellSchoolMask(spellId);
    for (const auto& miss : parsedMisses) {
        const uint64_t victimGuid = miss.victimGuid;
        const CombatTextEntry::Type ct = combatTextTypeFromSpellMissInfo(miss.missInfo);
        const bool emitUnitCombat = (ct != CombatTextEntry::IMMUNE);
        const bool petCaster = owner_.getPetGuid() != 0 && casterGuid == owner_.getPetGuid();
        if (casterGuid == owner_.getPlayerGuid() || petCaster) {
            // missInfo: 1 miss, 2 resist, 3 dodge, 4 parry, 5 block, 6 evade, 7 immune.
            if (!petCaster && core::agentDiagnostics()) LOG_INFO("Own spell ", spellId, " missed 0x", std::hex, victimGuid, std::dec, " missInfo=", static_cast<int>(miss.missInfo));
            // We (or our pet) cast a spell and it missed the target
            owner_.addCombatText(ct, 0, spellId, !petCaster, 0, casterGuid, victimGuid, schoolMask, false, emitUnitCombat);
        } else if (victimGuid == owner_.getPlayerGuid()) {
            // Enemy spell missed us (we dodged/parried/blocked/resisted/etc.)
            owner_.addCombatText(ct, 0, spellId, false, 0, casterGuid, victimGuid, schoolMask, false, emitUnitCombat);
        }
    }
}

void SpellHandler::handleSpellFailure(network::Packet& packet) {
    // WotLK: packed_guid + uint8 castCount + uint32 spellId + uint8 failReason
    // TBC:   packed_guid + uint32 spellId + uint8 failReason  (NO castCount)
    // Classic: full uint64 + uint32 spellId + uint8 failReason  (NO castCount)
    const bool isClassic = isClassicLikeExpansion();
    const bool hasCastCount = !isPreWotlk();
    uint64_t failGuid = isClassic
        ? (packet.hasRemaining(8) ? packet.readUInt64() : 0)
        : packet.readPackedGuid();
    const size_t remainingFields = hasCastCount ? 6u : 5u;  // spellId(4)+reason(1) [+castCount(1)]
    uint32_t failSpellId = 0;
    if (packet.hasRemaining(remainingFields)) {
        if (hasCastCount) /*uint8_t castCount =*/ packet.readUInt8();
        failSpellId = packet.readUInt32();
        // The reason is not shown from here. The server follows an
        // interrupted cast's SPELL_FAILURE with a CAST_FAILED, which puts the
        // reason on the error line, and sends none for a channel (CMaNGOS
        // Spell::cancel: "channeled spells don't display interrupted
        // message"). Original 2.4.3: Hearthstone broken by a jump shows one
        // "Interrupted", no chat line; a bandage channel broken the same way
        // shows nothing.
        (void)packet.readUInt8();  // failReason
    }
    // Fire UNIT_SPELLCAST_INTERRUPTED for Lua addons
    if (owner_.addonEventCallbackRef()) {
        auto unitId = (failGuid == 0) ? std::string("player") : owner_.guidToUnitId(failGuid);
        if (!unitId.empty()) {
            // The packet names the spell. Original 2.4.3 (pair 8): Hearthstone
            // broken by a jump, UNIT_SPELLCAST_INTERRUPTED "player",
            // "Hearthstone", "".
            uint32_t spellId = failSpellId;
            if (const auto* st = getUnitCastState(failGuid); spellId == 0 && st) spellId = st->spellId;
            owner_.fireAddonEvent("UNIT_SPELLCAST_INTERRUPTED", spellcastArgs(unitId, spellId));
            owner_.fireAddonEvent("UNIT_SPELLCAST_STOP", spellcastArgs(unitId, spellId));
        }
    }
    // The caster's precast kit ends, whoever the caster is: a remote unit's
    // interrupted or killed cast (CMaNGOS Spell::cancel sends this packet,
    // also from the death's InterruptNonMeleeSpells) ends its precast too.
    const uint64_t effectiveCaster = (failGuid == 0) ? owner_.getPlayerGuid() : failGuid;
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem())
            svs->cancelPrecastVisuals(owner_.resolveUnitRenderInstance(effectiveCaster));
    }
    // Play 3D school SpellFizzle* (SE:1424..1428) at the caster's position.
    // Movement-cancelled channels (Blizzard, Rain of Fire) send MSG_CHANNEL_UPDATE(0)
    // + SMSG_SPELL_FAILURE without SMSG_CAST_FAILED; kSpellFizzle cap=1 deduplicates
    // when SMSG_CAST_FAILED also follows an interrupted non-channeled cast.
    uint32_t fizzleSpellId = failSpellId;
    if (fizzleSpellId == 0) {
        if (effectiveCaster == owner_.getPlayerGuid()) {
            fizzleSpellId = currentCastSpellId_;
        } else if (const auto* st = getUnitCastState(effectiveCaster)) {
            fizzleSpellId = st->spellId;
        }
    }
    if (const uint32_t fizzleId = spellFizzleSoundId(owner_.getSpellSchoolMask(fizzleSpellId));
        fizzleId != 0) {
        if (auto* am = owner_.services().assetManager) {
            float sfxScale = 1.0f;
            if (auto* ac = owner_.services().audioCoordinator) sfxScale = ac->getSfxVolumeScale();
            glm::vec3 pos(0.0f);
            resolveUnitPosition(effectiveCaster, pos);
            audio::SoundEntryTable::instance().play3D(
                am, fizzleId, pos + glm::vec3(0.0f, 0.0f, 2.0f), sfxScale);
        }
    }
    if (failGuid == owner_.getPlayerGuid() || failGuid == 0) {
        // Player's own cast failed - clear gather-node loot target so the
        // next timed cast doesn't try to loot a stale interrupted gather node.
        casting_ = false; castIsChannel_ = false; currentCastSpellId_ = 0;
        clearPendingCast();
        if (failSpellId == nextSwingSpellId_) nextSwingSpellId_ = 0;
        owner_.lastInteractedGoGuidRef() = 0;
        craftQueueSpellId_ = 0;
        craftQueueRemaining_ = 0;
        queuedSpellId_ = 0;
        queuedSpellTarget_ = 0;
        if (owner_.spellCastAnimCallbackRef())
            owner_.spellCastAnimCallbackRef()(owner_.getPlayerGuid(), SpellAnimPhase::STOP, failSpellId);
    } else {
        // Another unit's cast failed - clear their tracked cast bar
        unitCastStates_.erase(failGuid);
        if (owner_.spellCastAnimCallbackRef())
            owner_.spellCastAnimCallbackRef()(failGuid, SpellAnimPhase::STOP, failSpellId);
    }
}

void SpellHandler::handleItemCooldown(network::Packet& packet) {
    // uint64 itemGuid + uint32 spellId + uint32 cooldownMs
    size_t rem = packet.getRemainingSize();
    if (rem >= 16) {
        uint64_t itemGuid = packet.readUInt64();
        uint32_t spellId  = packet.readUInt32();
        uint32_t cdMs     = packet.readUInt32();
        float cdSec = cdMs / 1000.0f;
        if (cdSec > 0.0f) {
            if (spellId != 0) {
                cooldowns_.mergeSpell(spellId, cdSec);
                owner_.loadSpellNameCache();
                if (const auto* se = owner_.getSpellNameEntry(spellId);
                    se && se->category != 0 && se->categoryRecoveryMs > 0) {
                    cooldowns_.mergeCategory(se->category, cdSec);
                }
            }
            // Resolve itemId from the GUID so item-type slots are also updated
            uint32_t itemId = 0;
            auto iit = owner_.onlineItemsRef().find(itemGuid);
            if (iit != owner_.onlineItemsRef().end()) itemId = iit->second.entry;
            for (auto& slot : owner_.actionBarRef()) {
                bool match = (spellId != 0 && slot.type == ActionBarSlot::SPELL && slot.id == spellId)
                          || (itemId  != 0 && slot.type == ActionBarSlot::ITEM  && slot.id == itemId);
                if (match) {
                    float prevRemaining = slot.cooldownRemaining;
                    float merged = mergeCooldownSeconds(slot.cooldownRemaining, cdSec);
                    slot.cooldownRemaining = merged;
                    if (slot.cooldownTotal <= 0.0f || prevRemaining <= 0.0f) {
                        slot.cooldownTotal = cdSec;
                    } else {
                        slot.cooldownTotal = std::max(slot.cooldownTotal, merged);
                    }
                }
            }
            LOG_DEBUG("SMSG_ITEM_COOLDOWN: itemGuid=0x", std::hex, itemGuid, std::dec,
                      " spellId=", spellId, " itemId=", itemId, " cd=", cdSec, "s");
        }
    }
    // The bags redraw their cooldown swirls from this and nothing else, so a
    // potion or trinket put on cooldown showed none. This message is the item
    // cooldown, so it is the one place the event certainly belongs.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("BAG_UPDATE_COOLDOWN", {});
    }
}

void SpellHandler::handleDispelFailed(network::Packet& packet) {
    // uint64 caster + uint64 victim + uint32 dispelSpellId + count × uint32 failedSpellId
    // Classic/Turtle have no dispelSpellId.
    if (!packet.hasRemaining(16)) return;
    const uint64_t dispelCasterGuid = packet.readUInt64();
    const uint64_t dispelVictimGuid = packet.readUInt64();
    uint32_t dispelSpellId = 0;
    if (!isClassicLikeExpansion()) {
        if (!packet.hasRemaining(4)) return;
        dispelSpellId = packet.readUInt32();
    }
    std::vector<uint32_t> failedSpellIds;
    while (packet.hasRemaining(4)) {
        const uint32_t failedSpellId = packet.readUInt32();
        if (failedSpellId != 0) failedSpellIds.push_back(failedSpellId);
    }
    if (dispelCasterGuid == owner_.getPlayerGuid() || dispelVictimGuid == owner_.getPlayerGuid()) {
        const bool isPlayerCaster = (dispelCasterGuid == owner_.getPlayerGuid());
        if (!failedSpellIds.empty() && owner_.getCombatHandler()) {
            for (uint32_t failedId : failedSpellIds) {
                const uint32_t loggedSpellId = dispelSpellId != 0 ? dispelSpellId : failedId;
                owner_.getCombatHandler()->addCombatText(
                    CombatTextEntry::RESIST, 0, loggedSpellId,
                    isPlayerCaster, 0,
                    dispelCasterGuid, dispelVictimGuid, 0, false, false,
                    dispelSpellId != 0 ? failedId : 0u);
            }
        } else {
            const uint32_t loggedSpellId = dispelSpellId;
            owner_.addCombatText(CombatTextEntry::RESIST, 0, loggedSpellId,
                                 isPlayerCaster, 0,
                                 dispelCasterGuid, dispelVictimGuid, 0, false, false);
        }
    }
    if (dispelCasterGuid == owner_.getPlayerGuid()) {
        const auto& name = owner_.getSpellName(dispelSpellId);
        char buf[128];
        if (!name.empty())
            std::snprintf(buf, sizeof(buf), "%s failed to dispel.", name.c_str());
        else if (dispelSpellId != 0)
            std::snprintf(buf, sizeof(buf), "Dispel failed! (spell %u)", dispelSpellId);
        else
            std::snprintf(buf, sizeof(buf), "Dispel failed!");
        // Combat-log material, not a chat line in 2.4.3 (no GlobalStrings line).
        LOG_DEBUG("Not printed: ", buf);
    }
}

void SpellHandler::handleTotemCreated(network::Packet& packet) {
    // WotLK:       uint8 slot + packed_guid + uint32 duration + uint32 spellId
    // TBC/Classic: uint8 slot + uint64 guid  + uint32 duration + uint32 spellId
    const bool totemTbcLike = isPreWotlk();
    if (!packet.hasRemaining(totemTbcLike ? 17u : 9u) ) return;
    uint8_t slot = packet.readUInt8();
    const uint64_t totemGuid = totemTbcLike ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;
    uint32_t duration = packet.readUInt32();
    uint32_t spellId  = packet.readUInt32();
    LOG_DEBUG("SMSG_TOTEM_CREATED: guid=0x", std::hex, totemGuid, std::dec, " slot=", static_cast<int>(slot),
              " spellId=", spellId, " duration=", duration, "ms");
    if (slot < GameHandler::NUM_TOTEM_SLOTS) {
        owner_.activeTotemSlotsRef()[slot].spellId    = spellId;
        owner_.activeTotemSlotsRef()[slot].durationMs = duration;
        owner_.activeTotemSlotsRef()[slot].guid       = totemGuid;
        owner_.activeTotemSlotsRef()[slot].placedAt   = std::chrono::steady_clock::now();
        // The totem bar draws each slot from its start and duration, and
        // refreshes on this alone - without it a totem is placed and the bar
        // goes on showing whatever was there before.
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("PLAYER_TOTEM_UPDATE",
                                           {std::to_string(slot + 1)});
        }
    }
}

void SpellHandler::handlePeriodicAuraLog(network::Packet& packet) {
    // Classic, TBC, and WotLK all serialize victim and caster as packed GUIDs.
    if (!packet.hasFullPackedGuid()) return;
    uint64_t victimGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) return;
    uint64_t casterGuid = packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;
    uint32_t spellId = packet.readUInt32();
    uint32_t count   = packet.readUInt32();
    bool isPlayerVictim = (victimGuid == owner_.getPlayerGuid());
    bool isPlayerCaster = (casterGuid == owner_.getPlayerGuid());
    const bool isPetCaster = owner_.getPetGuid() != 0 && casterGuid == owner_.getPetGuid();
    if (!isPlayerVictim && !isPlayerCaster && !isPetCaster) {
        packet.skipAll();
        return;
    }
    // SpellPeriodicAuraLogInfo serializes AuraType as uint32 on the wire.
    // Reading one byte leaves three zero bytes in front of the amount and
    // turns ordinary poison ticks into corrupt multi-byte damage values.
    if (count > 64) {
        LOG_WARNING("SMSG_PERIODICAURALOG: unreasonable effect count ", count);
        return;
    }
    for (uint32_t i = 0; i < count && packet.hasRemaining(4); ++i) {
        uint32_t auraType = packet.readUInt32();
        if (auraType == 3 || auraType == 89) {
            // Classic/TBC: damage(4)+school(4)+absorbed(4)+resisted(4)  = 16 bytes
            // WotLK 3.3.5a: damage(4)+overkill(4)+school(4)+absorbed(4)+resisted(4)+isCrit(1) = 21 bytes
            const bool periodicWotlk = isActiveExpansion("wotlk");
            const size_t dotSz = periodicWotlk ? 21u : 16u;
            if (!packet.hasRemaining(dotSz)) break;
            uint32_t dmg      = packet.readUInt32();
            if (periodicWotlk) /*uint32_t overkill=*/ packet.readUInt32();
            const uint32_t school = packet.readUInt32();  // school mask
            uint32_t abs      = packet.readUInt32();
            uint32_t res      = packet.readUInt32();
            bool dotCrit = false;
            if (periodicWotlk) dotCrit = (packet.readUInt8() != 0);
            // Empirical 2.4.3 (Pair 12, Serrated Bite / Rend / SW:P / Immolate / PW:S):
            // periodic damage ticks and periodic absorbs/resists fire portrait UNIT_COMBAT("WOUND", ...)
            // and red COMBAT_TEXT_UPDATE("DAMAGE" / "ABSORB" / "RESIST"), whereas HoTs do not.
            if (dmg > 0)
                owner_.addCombatText(dotCrit ? CombatTextEntry::CRIT_DAMAGE : CombatTextEntry::PERIODIC_DAMAGE,
                              static_cast<int32_t>(dmg),
                              spellId, isPlayerCaster, 0, casterGuid, victimGuid, school, false, true, true);
            if (abs > 0)
                owner_.addCombatText(CombatTextEntry::ABSORB, static_cast<int32_t>(abs),
                              spellId, isPlayerCaster, 0, casterGuid, victimGuid, school, dmg > 0, true, true);
            if (res > 0 && (dmg > 0 || abs == 0))
                owner_.addCombatText(CombatTextEntry::RESIST, static_cast<int32_t>(res),
                              spellId, isPlayerCaster, 0, casterGuid, victimGuid, school, dmg > 0, true, true);
        } else if (auraType == 8 || auraType == 20) {
            // Classic/TBC: heal(4)
            // WotLK: heal(4)+overheal(4)+absorbed(4)+isCrit(1)
            const bool healWotlk = isActiveExpansion("wotlk");
            const size_t hotSz = healWotlk ? 13u : 4u;
            if (!packet.hasRemaining(hotSz)) break;
            uint32_t heal    = packet.readUInt32();
            uint32_t hotAbs  = 0;
            bool hotCrit = false;
            if (healWotlk) {
                /*uint32_t overheal=*/ packet.readUInt32();
                hotAbs = packet.readUInt32();
                hotCrit = (packet.readUInt8() != 0);
            }
            owner_.addCombatText(hotCrit ? CombatTextEntry::CRIT_HEAL : CombatTextEntry::PERIODIC_HEAL,
                          static_cast<int32_t>(heal),
                          spellId, isPlayerCaster, 0, casterGuid, victimGuid, 0, false, false);
            if (hotAbs > 0)
                owner_.addCombatText(CombatTextEntry::ABSORB, static_cast<int32_t>(hotAbs),
                              spellId, isPlayerCaster, 0, casterGuid, victimGuid, 0, heal > 0, false);
        } else if (auraType == 21 || auraType == 24) {
            // OBS_MOD_POWER / PERIODIC_ENERGIZE: miscValue(powerType) + amount
            // Common in WotLK: Replenishment, Mana Spring Totem, Divine Plea, etc.
            if (!packet.hasRemaining(8)) break;
            uint8_t periodicPowerType = static_cast<uint8_t>(packet.readUInt32());
            uint32_t rawAmount = packet.readUInt32();
            const int32_t amount = displayPowerAmount(periodicPowerType, static_cast<int32_t>(rawAmount));
            if ((isPlayerVictim || isPlayerCaster) && amount > 0)
                owner_.addCombatText(CombatTextEntry::PERIODIC_ENERGIZE, amount,
                              spellId, isPlayerCaster, periodicPowerType, casterGuid, victimGuid);
        } else if (auraType == 64) {
            // PERIODIC_MANA_LEECH: miscValue(powerType) + amount + float multiplier
            if (!packet.hasRemaining(12)) break;
            uint8_t powerType = static_cast<uint8_t>(packet.readUInt32());
            uint32_t rawAmount = packet.readUInt32();
            float multiplier = packet.readFloat();
            const int32_t drainedAmount = displayPowerAmount(powerType, static_cast<int32_t>(rawAmount));
            if (isPlayerVictim && drainedAmount > 0)
                owner_.addCombatText(CombatTextEntry::POWER_DRAIN, drainedAmount,
                              spellId, false, powerType, casterGuid, victimGuid);
            if (isPlayerCaster && rawAmount > 0 && multiplier > 0.0f && std::isfinite(multiplier)) {
                const uint32_t rawGained = static_cast<uint32_t>(
                    std::lround(static_cast<double>(rawAmount) * static_cast<double>(multiplier)));
                const int32_t gainedAmount = displayPowerAmount(powerType, static_cast<int32_t>(rawGained));
                if (gainedAmount > 0) {
                    owner_.addCombatText(CombatTextEntry::ENERGIZE, gainedAmount,
                                  spellId, true, powerType, casterGuid, casterGuid);
                }
            }
        } else {
            // Unknown/untracked aura type - stop parsing this event safely
            packet.skipAll();
            break;
        }
    }
    packet.skipAll();
}

void SpellHandler::handleSpellEnergizeLog(network::Packet& packet) {
    // packed_guid victim + packed_guid caster + uint32 spellId + uint32 powerType + int32 amount,
    // in every expansion.
    if (!packet.hasFullPackedGuid()) {
        packet.skipAll(); return;
    }
    uint64_t victimGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) {
        packet.skipAll(); return;
    }
    uint64_t casterGuid = packet.readPackedGuid();
    // spellId(4) + powerType(4) + amount(4) = 12. PowerType is a uint32 on the wire in
    // every expansion (Vanilla/TBC/WotLK); reading it as a uint8 left 3 bytes in front of
    // amount, turning a small power gain (e.g. 10 = 0x0000000A after powerType 0x00000001)
    // into 0x0A000000 = 167772160 floating combat text.
    if (!packet.hasRemaining(12)) {
        packet.skipAll(); return;
    }
    uint32_t spellId       = packet.readUInt32();
    uint8_t  energizePowerType = static_cast<uint8_t>(packet.readUInt32());
    int32_t  rawAmount     = static_cast<int32_t>(packet.readUInt32());
    const int32_t amount   = displayPowerAmount(energizePowerType, rawAmount);
    bool isPlayerVictim = (victimGuid == owner_.getPlayerGuid());
    bool isPlayerCaster = (casterGuid == owner_.getPlayerGuid());
    if ((isPlayerVictim || isPlayerCaster) && amount > 0)
        owner_.addCombatText(CombatTextEntry::ENERGIZE, amount, spellId, isPlayerCaster, energizePowerType, casterGuid, victimGuid);
    packet.skipAll();
}

void SpellHandler::handleExtraAuraInfo(network::Packet& packet, bool isInit, bool isNeedUpdate) {
    // CMaNGOS SpellAuraHolder::BuildAuraDurationToCaster and
    // Player::SendAurasForTarget: packed GUID, then 13-byte slot/spell/max/remaining
    // records. INIT has no count; SET has exactly one record.
    if (!packet.hasFullPackedGuid()) {
        LOG_ERROR("Truncated TBC extra-aura GUID");
        return;
    }
    const uint64_t auraTargetGuid = packet.readPackedGuid();
    const auto bytes = packet.getRemainingSize();
    if (bytes % 13 != 0 || (!isInit && bytes != 13)) {
        LOG_ERROR("Invalid TBC extra-aura payload length: ", bytes);
        return;
    }
    std::vector<AuraSlot>* auraList = nullptr;
    if (auraTargetGuid == owner_.getPlayerGuid()) auraList = &playerAuras_;
    else if (auraTargetGuid == owner_.getTargetGuid()) auraList = &targetAuras_;
    else if (auraTargetGuid != 0) auraList = &unitAurasCache_[auraTargetGuid];
    const auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    // TBC visible aura slots are 0..55 (Classic: 0..47), split between positive
    // and negative slots by UNIT_FIELD_BYTES_2 byte 1 (40 on players/pets, 16 on
    // creatures). CMaNGOS assigns non-visible/passive auras theoretical slots >=
    // MAX_AURAS (56..255) and still sends SMSG_SET_EXTRA_AURA_INFO for them; never
    // insert those into the visible aura table or BuffFrame/UnitBuff will display
    // racial/class passives.
    const bool tbc = isActiveExpansion("tbc");
    const uint8_t maxVisibleSlots = static_cast<uint8_t>(preWotlkVisibleAuraSlots(tbc));
    uint32_t targetBytes2 = 0;
    if (const uint16_t ufBytes2 = fieldIndex(UF::UNIT_FIELD_BYTES_2); ufBytes2 != 0xFFFF) {
        if (auto targetEntity = owner_.getEntityManager().getEntity(auraTargetGuid)) {
            targetBytes2 = targetEntity->getField(ufBytes2);
        }
    }
    const int positiveSlots = preWotlkPositiveAuraSlots(tbc, targetBytes2);
    bool updatedVisibleSlot = false;
    while (packet.hasRemaining(13)) {
        const uint8_t slot = packet.readUInt8();
        const uint32_t spellId = packet.readUInt32();
        const int32_t maximum = static_cast<int32_t>(packet.readUInt32());
        const uint32_t remaining = packet.readUInt32();
        if (slot >= maxVisibleSlots) continue;
        if (auraList) {
            if (auraList->size() <= slot) auraList->resize(slot + 1);
            auto& aura = (*auraList)[slot];
            const bool sameSlotSpell = !aura.isEmpty() && aura.spellId == spellId;
            const uint8_t lowFlags = sameSlotSpell ? static_cast<uint8_t>(aura.flags & 0x77u) : 0u;
            const uint8_t selfCastBit = (tbc && auraTargetGuid == owner_.getPlayerGuid()) ? 0x08u : 0u;
            const uint8_t harmfulBit = (slot >= positiveSlots) ? 0x80u : 0u;
            aura.spellId = spellId;
            aura.flags = static_cast<uint8_t>(harmfulBit | lowFlags | selfCastBit);
            aura.durationMs = maximum < 0 ? -1 : static_cast<int32_t>(remaining);
            aura.maxDurationMs = maximum;
            aura.receivedAtMs = nowMs;
            aura.playerCast = true;
            aura.casterGuid = owner_.getPlayerGuid();
            updatedVisibleSlot = true;
            if (!isInit && isNeedUpdate && spellId != 0 && !isClassicLikeExpansion()) {
                if (auto* ch = owner_.getCombatHandler()) {
                    ch->emitCombatLogAuraEvent(CombatLogSubevent::AuraRefresh,
                                               0, auraTargetGuid, spellId,
                                               slot >= positiveSlots);
                }
            }
        }
    }
    if (!updatedVisibleSlot) {
        packet.skipAll();
        return;
    }
    if (auraList) mirrorAurasByGuid(auraTargetGuid, *auraList);
    if (auraList && owner_.addonEventCallbackRef()) {
        std::string unitId;
        if (auraTargetGuid == owner_.getPlayerGuid()) unitId = "player";
        else if (auraTargetGuid == owner_.getTargetGuid()) unitId = "target";
        else if (auraTargetGuid == owner_.focusGuidRef()) unitId = "focus";
        else if (auraTargetGuid == owner_.petGuidRef()) unitId = "pet";
        if (!unitId.empty()) owner_.addonEventCallbackRef()("UNIT_AURA", {unitId});
        // The 1.12 name, which carries no unit. See the note at the
        // site that fires it with a comment in full.
        if (unitId == "player") owner_.addonEventCallbackRef()("PLAYER_AURAS_CHANGED", {});
        // Whether a companion is out is an aura on the player, so the tab's
        // "active" mark moves with one.
        if (unitId == "player") owner_.announceCompanionChange();
    }
    if (auraTargetGuid == owner_.getPlayerGuid()) {
        refreshRestorationFromPlayerAuras();
    }
    packet.skipAll();
}

void SpellHandler::handleSpellDispelLog(network::Packet& packet) {
    // Victim first, then caster, both packed, in every expansion. TBC and
    // WotLK then add the dispel spell and an unused byte, and a byte after
    // each dispelled spell id.
    const bool classicLayout = isClassicLikeExpansion();
    if (!packet.hasFullPackedGuid()) { packet.skipAll(); return; }
    uint64_t victimGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) { packet.skipAll(); return; }
    uint64_t casterGuid = packet.readPackedGuid();
    uint32_t dispelSpellId = 0;
    uint8_t isStolen = 0;
    if (!classicLayout) {
        if (!packet.hasRemaining(5)) { packet.skipAll(); return; }
        dispelSpellId = packet.readUInt32();
        isStolen = packet.readUInt8();
    }
    if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
    uint32_t count   = packet.readUInt32();
    // Preserve every dispelled aura in the combat log instead of collapsing
    // multi-aura packets down to the first entry only.
    const size_t dispelEntrySize = classicLayout ? 4u : 5u;
    std::vector<uint32_t> dispelledIds;
    dispelledIds.reserve(count);
    for (uint32_t i = 0; i < count && packet.hasRemaining(dispelEntrySize); ++i) {
        uint32_t dispelledId = packet.readUInt32();
        if (!classicLayout) {
            /*uint8_t cleansed =*/ packet.readUInt8();
        }
        if (dispelledId != 0) {
            dispelledIds.push_back(dispelledId);
        }
    }
    // Show system message if player was victim or caster
    if (victimGuid == owner_.getPlayerGuid() || casterGuid == owner_.getPlayerGuid()) {
        std::vector<uint32_t> loggedIds;
        if (isStolen) {
            loggedIds.reserve(dispelledIds.size());
            for (uint32_t dispelledId : dispelledIds) {
                if (owner_.shouldLogSpellstealAura(casterGuid, victimGuid, dispelledId))
                    loggedIds.push_back(dispelledId);
            }
        } else {
            loggedIds = dispelledIds;
        }

        const std::string displaySpellNames = formatSpellNameList(owner_, loggedIds);
        if (!displaySpellNames.empty()) {
            char buf[256];
            const char* passiveVerb = loggedIds.size() == 1 ? "was" : "were";
            if (isStolen) {
                if (victimGuid == owner_.getPlayerGuid() && casterGuid != owner_.getPlayerGuid())
                    std::snprintf(buf, sizeof(buf), "%s %s stolen.",
                                  displaySpellNames.c_str(), passiveVerb);
                else if (casterGuid == owner_.getPlayerGuid())
                    std::snprintf(buf, sizeof(buf), "You steal %s.", displaySpellNames.c_str());
                else
                    std::snprintf(buf, sizeof(buf), "%s %s stolen.",
                                  displaySpellNames.c_str(), passiveVerb);
            } else {
                if (victimGuid == owner_.getPlayerGuid() && casterGuid != owner_.getPlayerGuid())
                    std::snprintf(buf, sizeof(buf), "%s %s dispelled.",
                                  displaySpellNames.c_str(), passiveVerb);
                else if (casterGuid == owner_.getPlayerGuid())
                    std::snprintf(buf, sizeof(buf), "You dispel %s.", displaySpellNames.c_str());
                else
                    std::snprintf(buf, sizeof(buf), "%s %s dispelled.",
                                  displaySpellNames.c_str(), passiveVerb);
            }
            // Combat-log material, not a chat line in 2.4.3 (no GlobalStrings line).
            LOG_DEBUG("Not printed: ", buf);
        }
        // Preserve stolen auras as spellsteal events so the log wording stays accurate.
        if (!loggedIds.empty()) {
            bool isPlayerCaster = (casterGuid == owner_.getPlayerGuid());
            for (uint32_t dispelledId : loggedIds) {
                if (auto* ch = owner_.getCombatHandler()) {
                    ch->addCombatText(isStolen ? CombatTextEntry::STEAL : CombatTextEntry::DISPEL,
                                      0, dispelledId, isPlayerCaster, 0,
                                      casterGuid, victimGuid, 0, false, true, dispelSpellId);
                } else {
                    owner_.addCombatText(isStolen ? CombatTextEntry::STEAL : CombatTextEntry::DISPEL,
                                         0, dispelledId, isPlayerCaster, 0,
                                         casterGuid, victimGuid);
                }
            }
        }
    }
    packet.skipAll();
}

void SpellHandler::handleSpellStealLog(network::Packet& packet) {
    // Sent to the CASTER (Mage) when Spellsteal succeeds.
    // Wire format mirrors SPELLDISPELLOG:
    // packed victim + packed caster + uint32 spellId + uint8 unused + uint32 count
    //   + count × (uint32 stolenSpellId + uint8 transferred), in TBC and WotLK alike
    if (!packet.hasFullPackedGuid()) { packet.skipAll(); return; }
    uint64_t stealVictim = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) { packet.skipAll(); return; }
    uint64_t stealCaster = packet.readPackedGuid();
    if (!packet.hasRemaining(9)) {
        packet.skipAll(); return;
    }
    const uint32_t stealSpellId = packet.readUInt32();
    /*uint8_t  isStolen    =*/ packet.readUInt8();
    uint32_t stealCount   = packet.readUInt32();
    // Preserve every stolen aura in the combat log instead of only the first.
    std::vector<uint32_t> stolenIds;
    stolenIds.reserve(stealCount);
    for (uint32_t i = 0; i < stealCount && packet.hasRemaining(5); ++i) {
        uint32_t stolenId = packet.readUInt32();
        /*uint8_t transferred =*/ packet.readUInt8();
        if (stolenId != 0) {
            stolenIds.push_back(stolenId);
        }
    }
    if (stealCaster == owner_.getPlayerGuid() || stealVictim == owner_.getPlayerGuid()) {
        std::vector<uint32_t> loggedIds;
        loggedIds.reserve(stolenIds.size());
        for (uint32_t stolenId : stolenIds) {
            if (owner_.shouldLogSpellstealAura(stealCaster, stealVictim, stolenId))
                loggedIds.push_back(stolenId);
        }

        const std::string stealDisplayNames = formatSpellNameList(owner_, loggedIds);
        if (!stealDisplayNames.empty()) {
            char buf[256];
            if (stealCaster == owner_.getPlayerGuid())
                std::snprintf(buf, sizeof(buf), "You stole %s.", stealDisplayNames.c_str());
            else
                std::snprintf(buf, sizeof(buf), "%s %s stolen.", stealDisplayNames.c_str(),
                              loggedIds.size() == 1 ? "was" : "were");
            // Combat-log material, not a chat line in 2.4.3 (no GlobalStrings line).
            LOG_DEBUG("Not printed: ", buf);
        }
        // Some servers emit both SPELLDISPELLOG(isStolen=1) and SPELLSTEALLOG
        // for the same aura. Keep the first event and suppress the duplicate.
        if (!loggedIds.empty()) {
            bool isPlayerCaster = (stealCaster == owner_.getPlayerGuid());
            for (uint32_t stolenId : loggedIds) {
                if (auto* ch = owner_.getCombatHandler()) {
                    ch->addCombatText(CombatTextEntry::STEAL, 0, stolenId, isPlayerCaster, 0,
                                      stealCaster, stealVictim, 0, false, true, stealSpellId);
                } else {
                    owner_.addCombatText(CombatTextEntry::STEAL, 0, stolenId, isPlayerCaster, 0,
                                         stealCaster, stealVictim);
                }
            }
        }
    }
    packet.skipAll();
}

void SpellHandler::handleSpellChanceProcLog(network::Packet& packet) {
    // WotLK/Classic/Turtle: packed_guid target + packed_guid caster + uint32 spellId + ...
    // TBC:                  uint64 target + uint64 caster + uint32 spellId + ...
    const bool procChanceUsesFullGuid = isActiveExpansion("tbc");
    auto readProcChanceGuid = [&]() -> uint64_t {
        if (procChanceUsesFullGuid)
            return (packet.hasRemaining(8)) ? packet.readUInt64() : 0;
        return packet.readPackedGuid();
    };
    if (!packet.hasRemaining(procChanceUsesFullGuid ? 8u : 1u)
        || (!procChanceUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t procTargetGuid = readProcChanceGuid();
    if (!packet.hasRemaining(procChanceUsesFullGuid ? 8u : 1u)
        || (!procChanceUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t procCasterGuid = readProcChanceGuid();
    if (!packet.hasRemaining(4)) {
        packet.skipAll(); return;
    }
    uint32_t procSpellId = packet.readUInt32();
    // Show a "PROC!" floating text when the player triggers the proc
    if (procCasterGuid == owner_.getPlayerGuid() && procSpellId > 0)
        owner_.addCombatText(CombatTextEntry::PROC_TRIGGER, 0, procSpellId, true, 0,
                      procCasterGuid, procTargetGuid);
    packet.skipAll();
}

void SpellHandler::handleSpellInstaKillLog(network::Packet& packet) {
    // Sent when a unit is killed by a spell with SPELL_ATTR_EX2_INSTAKILL (e.g. Execute, Obliterate, etc.)
    // TBC/WotLK: uint64 caster + uint64 victim + uint32 spellId
    // Classic/Turtle: uint64 victim + uint32 spellId, with no caster
    const bool hasCaster = !isClassicLikeExpansion();
    if (!packet.hasRemaining(hasCaster ? 20u : 12u)) {
        packet.skipAll(); return;
    }
    uint64_t ikCaster = hasCaster ? packet.readUInt64() : 0;
    uint64_t ikVictim = packet.readUInt64();
    uint32_t ikSpell = packet.readUInt32();
    // Show kill/death feedback for the local player
    if (ikCaster == owner_.getPlayerGuid()) {
        owner_.addCombatText(CombatTextEntry::INSTAKILL, 0, ikSpell, true, 0, ikCaster, ikVictim);
    } else if (ikVictim == owner_.getPlayerGuid()) {
        owner_.addCombatText(CombatTextEntry::INSTAKILL, 0, ikSpell, false, 0, ikCaster, ikVictim);
    }
    LOG_DEBUG("SMSG_SPELLINSTAKILLLOG: caster=0x", std::hex, ikCaster,
              " victim=0x", ikVictim, std::dec, " spell=", ikSpell);
    packet.skipAll();
}

// ---- handleSpellLogExecute per-effect parsers (extracted to reduce nesting) ----

namespace {

/// The target guid an effect-log entry opens with: packed on TBC and WotLK,
/// whole on classic. False means the packet cannot honour it, and every
/// caller answers that the same way - abandon the rest of the packet, because
/// a target read short leaves every field after it misaligned.
bool readEffectLogTarget(network::Packet& packet, uint64_t& out) {
    if (isClassicLikeExpansion()) {
        if (!packet.hasRemaining(8)) return false;
        out = packet.readUInt64();
        return true;
    }
    if (!packet.hasFullPackedGuid()) return false;
    out = packet.readPackedGuid();
    return true;
}

}  // namespace

void SpellHandler::parseEffectPowerDrain(network::Packet& packet, uint32_t effectLogCount,
                                          uint64_t caster, uint32_t spellId,
                                          bool isPlayerCaster) {
    // SPELL_EFFECT_POWER_DRAIN: packed_guid target + uint32 amount + uint32 powerType + float multiplier
    const uint64_t playerGuid = owner_.getPlayerGuid();
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        uint64_t drainTarget = 0;
        if (!readEffectLogTarget(packet, drainTarget)) { packet.skipAll(); break; }
        if (!packet.hasRemaining(12)) { packet.skipAll(); break; }
        uint32_t drainAmount = packet.readUInt32();
        uint32_t drainPower  = packet.readUInt32(); // 0=mana,1=rage,3=energy,6=runic
        float    drainMult   = packet.readFloat();

        LOG_DEBUG("SMSG_SPELLLOGEXECUTE POWER_DRAIN: spell=", spellId,
                  " power=", drainPower, " amount=", drainAmount,
                  " multiplier=", drainMult);
        if (drainAmount == 0) continue;

        const auto powerByte = static_cast<uint8_t>(drainPower);
        const int32_t displayDrained = displayPowerAmount(powerByte, static_cast<int32_t>(drainAmount));
        if (displayDrained <= 0) continue;
        if (drainTarget == playerGuid)
            owner_.addCombatText(CombatTextEntry::POWER_DRAIN,
                                 displayDrained, spellId, false,
                                 powerByte, caster, drainTarget);
        if (!isPlayerCaster) continue;
        if (drainTarget != playerGuid)
            owner_.addCombatText(CombatTextEntry::POWER_DRAIN,
                                 displayDrained, spellId, true,
                                 powerByte, caster, drainTarget);
        if (drainMult <= 0.0f || !std::isfinite(drainMult)) continue;
        const uint32_t rawGained = static_cast<uint32_t>(
            std::lround(static_cast<double>(drainAmount) * static_cast<double>(drainMult)));
        const int32_t gained = displayPowerAmount(powerByte, static_cast<int32_t>(rawGained));
        if (gained > 0)
            owner_.addCombatText(CombatTextEntry::ENERGIZE,
                                 gained, spellId, true,
                                 powerByte, caster, caster);
    }
}

void SpellHandler::parseEffectHealthLeech(network::Packet& packet, uint32_t effectLogCount,
                                           uint64_t caster, uint32_t spellId,
                                           bool isPlayerCaster) {
    // SPELL_EFFECT_HEALTH_LEECH: packed_guid target + uint32 amount + float multiplier
    const uint64_t playerGuid = owner_.getPlayerGuid();
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        uint64_t leechTarget = 0;
        if (!readEffectLogTarget(packet, leechTarget)) { packet.skipAll(); break; }
        if (!packet.hasRemaining(8)) { packet.skipAll(); break; }
        uint32_t leechAmount = packet.readUInt32();
        float    leechMult   = packet.readFloat();

        LOG_DEBUG("SMSG_SPELLLOGEXECUTE HEALTH_LEECH: spell=", spellId,
                  " amount=", leechAmount, " multiplier=", leechMult);
        if (leechAmount == 0) continue;

        if (leechTarget == playerGuid) {
            owner_.addCombatText(CombatTextEntry::SPELL_DAMAGE,
                                 static_cast<int32_t>(leechAmount), spellId, false, 0,
                                 caster, leechTarget);
        } else if (isPlayerCaster) {
            owner_.addCombatText(CombatTextEntry::SPELL_DAMAGE,
                                 static_cast<int32_t>(leechAmount), spellId, true, 0,
                                 caster, leechTarget);
        }
        if (!isPlayerCaster || leechMult <= 0.0f || !std::isfinite(leechMult)) continue;
        const uint32_t gained = static_cast<uint32_t>(
            std::lround(static_cast<double>(leechAmount) * static_cast<double>(leechMult)));
        if (gained > 0)
            owner_.addCombatText(CombatTextEntry::HEAL,
                                 static_cast<int32_t>(gained), spellId, true, 0,
                                 caster, caster);
    }
}

void SpellHandler::parseEffectCreateItem(network::Packet& packet, uint32_t effectLogCount,
                                          uint64_t /*caster*/, uint32_t spellId,
                                          bool isPlayerCaster) {
    // SPELL_EFFECT_CREATE_ITEM / CREATE_ITEM2: uint32 itemEntry per log entry
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        if (!packet.hasRemaining(4)) break;
        uint32_t itemEntry = packet.readUInt32();
        if (!isPlayerCaster || itemEntry == 0) continue;

        owner_.ensureItemInfo(itemEntry);
        const ItemQueryResponseData* info = owner_.getItemInfo(itemEntry);
        // CHAT_MSG_TRADESKILLS TRADESKILL_LOG_FIRSTPERSON, the item by name:
        // 2.4.3 fires "You create Linen Bandage." after the loot line's
        // "You create: [Linen Bandage]." (the default chat frame does not
        // show this group).
        if (info && info->valid) {
            owner_.addLocalChatLine(ChatType::TRADESKILLS,
                                    owner_.globalLine("TRADESKILL_LOG_FIRSTPERSON", {info->name}));
        } else {
            LOG_WARNING("SMSG_SPELLLOGEXECUTE CREATE_ITEM: item ", itemEntry,
                        " not cached; no trade skill line");
        }
        LOG_DEBUG("SMSG_SPELLLOGEXECUTE CREATE_ITEM: spell=", spellId, " item=", itemEntry);
    }
}

void SpellHandler::parseEffectInterruptCast(network::Packet& packet, uint32_t effectLogCount,
                                             uint64_t caster, uint32_t spellId,
                                             bool isPlayerCaster) {
    // SPELL_EFFECT_INTERRUPT_CAST: packed_guid target + uint32 interrupted_spell_id
    const uint64_t playerGuid = owner_.getPlayerGuid();
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        uint64_t icTarget = 0;
        if (!readEffectLogTarget(packet, icTarget)) { packet.skipAll(); break; }
        if (!packet.hasRemaining(4)) { packet.skipAll(); break; }
        uint32_t icSpellId = packet.readUInt32();
        // Clear the interrupted unit's cast bar and precast visuals immediately
        unitCastStates_.erase(icTarget);
        if (auto* renderer = owner_.services().renderer) {
            if (auto* svs = renderer->getSpellVisualSystem()) {
                svs->cancelPrecastVisuals(owner_.resolveUnitRenderInstance(icTarget));
            }
        }
        // Record interrupt in combat log when player is involved
        if (isPlayerCaster || icTarget == playerGuid) {
            if (auto* ch = owner_.getCombatHandler()) {
                ch->addCombatText(CombatTextEntry::INTERRUPT, 0, icSpellId, isPlayerCaster, 0,
                                  caster, icTarget, 0, false, true, spellId);
            } else {
                owner_.addCombatText(CombatTextEntry::INTERRUPT, 0, icSpellId, isPlayerCaster, 0,
                                     caster, icTarget);
            }
        }
        LOG_DEBUG("SMSG_SPELLLOGEXECUTE INTERRUPT_CAST: spell=", spellId,
                  " interrupted=", icSpellId, " target=0x", std::hex, icTarget, std::dec);
    }
}

void SpellHandler::parseEffectFeedPet(network::Packet& packet, uint32_t effectLogCount,
                                       uint64_t /*caster*/, uint32_t /*spellId*/,
                                       bool isPlayerCaster) {
    // SPELL_EFFECT_FEED_PET: uint32 itemEntry per log entry
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        if (!packet.hasRemaining(4)) break;
        uint32_t feedItem = packet.readUInt32();
        if (!isPlayerCaster || feedItem == 0) continue;

        owner_.ensureItemInfo(feedItem);
        const ItemQueryResponseData* info = owner_.getItemInfo(feedItem);
        std::string itemName = (info && !info->name.empty())
            ? info->name : ("item #" + std::to_string(feedItem));
        uint32_t feedQuality = info ? info->quality : 1u;
        // No chat line: TBC GlobalStrings has none for feeding a pet.
        (void)feedQuality;
        LOG_DEBUG("SMSG_SPELLLOGEXECUTE FEED_PET: item=", feedItem, " name=", itemName);
    }
}

void SpellHandler::parseEffectExtraAttacks(network::Packet& packet, uint32_t effectLogCount,
                                           uint64_t caster, uint32_t spellId,
                                           bool isPlayerCaster) {
    // SPELL_EFFECT_ADD_EXTRA_ATTACKS: target + uint32 extraAttacks
    const uint64_t playerGuid = owner_.getPlayerGuid();
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        uint64_t target = 0;
        if (!readEffectLogTarget(packet, target)) { packet.skipAll(); break; }
        if (!packet.hasRemaining(4)) { packet.skipAll(); break; }
        const uint32_t extraAttacks = packet.readUInt32();
        LOG_DEBUG("SMSG_SPELLLOGEXECUTE ADD_EXTRA_ATTACKS: spell=", spellId,
                  " target=0x", std::hex, target, std::dec, " count=", extraAttacks);
        if (extraAttacks > 0 && (isPlayerCaster || target == playerGuid)) {
            owner_.addCombatText(CombatTextEntry::EXTRA_ATTACKS,
                                 static_cast<int32_t>(extraAttacks), spellId,
                                 isPlayerCaster, 0, caster, target, 0, false, false);
        }
    }
}

void SpellHandler::parseEffectSummon(network::Packet& packet, uint32_t effectLogCount,
                                     uint64_t caster, uint32_t spellId, bool isCreateObject) {
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        uint64_t target = 0;
        if (!readEffectLogTarget(packet, target)) { packet.skipAll(); break; }
        if (target == 0 || spellId == 0) continue;
        if (auto* ch = owner_.getCombatHandler()) {
            ch->emitCombatLogSpellSummon(caster, target, spellId, isCreateObject);
        }
    }
}

void SpellHandler::parseEffectTargetGuidOnly(network::Packet& packet, uint32_t effectLogCount) {
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        uint64_t target = 0;
        if (!readEffectLogTarget(packet, target)) { packet.skipAll(); break; }
    }
}

void SpellHandler::parseEffectDurabilityDamage(network::Packet& packet, uint32_t effectLogCount) {
    // SPELL_EFFECT_DURABILITY_DAMAGE: target + uint32 itemEntry + uint32 slotOrBlock
    for (uint32_t li = 0; li < effectLogCount; ++li) {
        uint64_t target = 0;
        if (!readEffectLogTarget(packet, target)) { packet.skipAll(); break; }
        if (!packet.hasRemaining(8)) { packet.skipAll(); break; }
        (void)packet.readUInt32();
        (void)packet.readUInt32();
    }
}

void SpellHandler::handleSpellLogExecute(network::Packet& packet) {
    // packed_guid caster + uint32 spellId + uint32 effectCount, in every expansion
    // Per-effect: uint32 effectType + uint32 effectLogCount + effect-specific data
    // A target is a packed guid on TBC and WotLK and a whole one on classic.
    // POWER_DRAIN, POWER_BURN: target + uint32 amount + uint32 powerType + float multiplier
    // CREATE_ITEM, CREATE_ITEM2, FEED_PET: uint32 itemEntry
    // INTERRUPT_CAST:          target + uint32 interrupted_spell_id
    // HEALTH_LEECH is read as target + uint32 amount + float multiplier, though
    // no server checked logs it.
    if (!packet.hasFullPackedGuid()) {
        packet.skipAll(); return;
    }
    uint64_t exeCaster = packet.readPackedGuid();
    if (!packet.hasRemaining(8)) {
        packet.skipAll(); return;
    }
    uint32_t exeSpellId = packet.readUInt32();
    uint32_t exeEffectCount = packet.readUInt32();
    exeEffectCount = std::min(exeEffectCount, 32u); // sanity

    const bool isPlayerCaster = (exeCaster == owner_.getPlayerGuid());
    for (uint32_t ei = 0; ei < exeEffectCount; ++ei) {
        if (!packet.hasRemaining(8)) break;
        uint32_t effectType     = packet.readUInt32();
        uint32_t effectLogCount = packet.readUInt32();
        effectLogCount = std::min(effectLogCount, 64u); // sanity

        if (effectType == SpellEffect::POWER_DRAIN || effectType == SpellEffect::POWER_BURN) {
            parseEffectPowerDrain(packet, effectLogCount, exeCaster, exeSpellId,
                                  isPlayerCaster);
        } else if (effectType == SpellEffect::HEALTH_LEECH) {
            parseEffectHealthLeech(packet, effectLogCount, exeCaster, exeSpellId,
                                   isPlayerCaster);
        } else if (effectType == SpellEffect::CREATE_ITEM || effectType == SpellEffect::CREATE_ITEM2) {
            parseEffectCreateItem(packet, effectLogCount, exeCaster, exeSpellId,
                                  isPlayerCaster);
        } else if (effectType == SpellEffect::INTERRUPT_CAST) {
            parseEffectInterruptCast(packet, effectLogCount, exeCaster, exeSpellId,
                                     isPlayerCaster);
        } else if (effectType == SpellEffect::FEED_PET) {
            parseEffectFeedPet(packet, effectLogCount, exeCaster, exeSpellId,
                               isPlayerCaster);
        } else if (effectType == SpellEffect::ADD_EXTRA_ATTACKS) {
            parseEffectExtraAttacks(packet, effectLogCount, exeCaster, exeSpellId,
                                    isPlayerCaster);
        } else if (effectType == SpellEffect::SUMMON ||
                   effectType == SpellEffect::SUMMON_PET) {
            parseEffectSummon(packet, effectLogCount, exeCaster, exeSpellId, /*isCreateObject=*/false);
        } else if (effectType == SpellEffect::SUMMON_OBJECT_WILD ||
                   effectType == SpellEffect::SUMMON_OBJECT_SLOT1 ||
                   effectType == SpellEffect::SUMMON_OBJECT_SLOT2 ||
                   effectType == SpellEffect::SUMMON_OBJECT_SLOT3 ||
                   effectType == SpellEffect::SUMMON_OBJECT_SLOT4 ||
                   effectType == SpellEffect::TRANS_DOOR) {
            parseEffectSummon(packet, effectLogCount, exeCaster, exeSpellId, /*isCreateObject=*/true);
        } else if (effectType == SpellEffect::OPEN_LOCK ||
                   effectType == SpellEffect::OPEN_LOCK_ITEM ||
                   effectType == SpellEffect::DUEL ||
                   effectType == SpellEffect::DISMISS_PET ||
                   effectType == SpellEffect::RESURRECT ||
                   effectType == SpellEffect::RESURRECT_NEW) {
            parseEffectTargetGuidOnly(packet, effectLogCount);
        } else if (effectType == SpellEffect::DURABILITY_DAMAGE) {
            parseEffectDurabilityDamage(packet, effectLogCount);
        } else {
            // Unknown effect type - stop parsing to avoid misalignment
            packet.skipAll();
            break;
        }
    }
    packet.skipAll();
}

void SpellHandler::handleSpellBreakLog(network::Packet& packet) {
    // CMaNGOS Unit::CleanupBeforeRemoveFromMap / ProcDamageAndSpell:
    //   PackedGuid(victim) + PackedGuid(dealer) + uint32(breakingSpellId) + uint8(0)
    //   + uint32(count) + count * (uint32(brokenAuraSpellId) + uint8(isDebuff))
    const bool classicLayout = isClassicLikeExpansion();
    auto readGuid = [&]() -> std::optional<uint64_t> {
        if (classicLayout) {
            if (!packet.hasRemaining(8)) return std::nullopt;
            return packet.readUInt64();
        }
        if (!packet.hasFullPackedGuid()) return std::nullopt;
        return packet.readPackedGuid();
    };
    const auto victimOpt = readGuid();
    if (!victimOpt) { packet.skipAll(); return; }
    const auto dealerOpt = readGuid();
    if (!dealerOpt) { packet.skipAll(); return; }
    if (!packet.hasRemaining(9)) { packet.skipAll(); return; }

    const uint64_t victimGuid = *victimOpt;
    const uint64_t dealerGuid = *dealerOpt;
    const uint32_t breakingSpellId = packet.readUInt32();
    (void)packet.readUInt8(); // unused
    const uint32_t count = std::min(packet.readUInt32(), 64u);

    const uint64_t playerGuid = owner_.getPlayerGuid();
    const uint64_t petGuid = owner_.getPetGuid();
    const bool involvesPlayer = (victimGuid == playerGuid || dealerGuid == playerGuid ||
                                 (petGuid != 0 && (victimGuid == petGuid || dealerGuid == petGuid)));
    const bool isPlayerSource = (dealerGuid == playerGuid);

    for (uint32_t i = 0; i < count && packet.hasRemaining(5); ++i) {
        const uint32_t brokenSpellId = packet.readUInt32();
        const uint8_t isDebuff = packet.readUInt8();
        if (brokenSpellId == 0 || !involvesPlayer) continue;
        if (auto* ch = owner_.getCombatHandler()) {
            ch->addCombatText(CombatTextEntry::AURA_BROKEN, 0, brokenSpellId,
                              isPlayerSource, isDebuff, dealerGuid, victimGuid,
                              0, false, false, breakingSpellId);
        }
    }
    LOG_DEBUG("SMSG_SPELLBREAKLOG: victim=0x", std::hex, victimGuid,
              " dealer=0x", dealerGuid, std::dec,
              " breakingSpell=", breakingSpellId, " count=", count);
    packet.skipAll();
}

void SpellHandler::handleClearExtraAuraInfo(network::Packet& packet) {
    // TBC 2.4.3 CMaNGOS SpellAuraHolder::ClearExtraAuraInfo:
    //   PackedGuid(target) + uint32(spellId)
    if (!packet.hasFullPackedGuid()) {
        packet.skipAll();
        return;
    }
    const uint64_t clearGuid = packet.readPackedGuid();
    if (!packet.hasRemaining(4)) {
        packet.skipAll();
        return;
    }
    const uint32_t clearSpellId = packet.readUInt32();
    if (clearGuid != 0 && clearSpellId != 0) {
        std::vector<AuraSlot>* auraList = nullptr;
        if (clearGuid == owner_.getPlayerGuid())       auraList = &playerAuras_;
        else if (clearGuid == owner_.getTargetGuid())   auraList = &targetAuras_;
        else                                             auraList = &unitAurasCache_[clearGuid];
        bool clearedAny = false;
        if (auraList) {
            // Prefer playerCast slot first; fall back to any matching spellId slot.
            size_t matchIdx = auraList->size();
            for (size_t i = 0; i < auraList->size(); ++i) {
                if ((*auraList)[i].spellId == clearSpellId) {
                    matchIdx = i;
                    if ((*auraList)[i].playerCast) break;
                }
            }
            if (matchIdx < auraList->size()) {
                // Do not emit COMBAT_TEXT_UPDATE SPELL_AURA_END here: CMaNGOS sends
                // SMSG_CLEAR_EXTRA_AURA_INFO on same-tick AURA_REMOVE_BY_STACK refreshes
                // (e.g. Hunter Rapid Killing) as well as caster handoffs; authoritative
                // aura fade combat text is emitted from UNIT_FIELD_AURAS VALUES updates.
                (*auraList)[matchIdx] = AuraSlot{};
                clearedAny = true;
            }
        }
        if (clearedAny) {
            mirrorAurasByGuid(clearGuid, *auraList);
            if (owner_.addonEventCallbackRef()) {
                std::string unitId;
                if (clearGuid == owner_.getPlayerGuid()) unitId = "player";
                else if (clearGuid == owner_.getTargetGuid()) unitId = "target";
                else if (clearGuid == owner_.focusGuidRef()) unitId = "focus";
                else if (clearGuid == owner_.petGuidRef()) unitId = "pet";
                if (!unitId.empty()) owner_.addonEventCallbackRef()("UNIT_AURA", {unitId});
                if (unitId == "player") owner_.addonEventCallbackRef()("PLAYER_AURAS_CHANGED", {});
            }
            if (clearGuid == owner_.getPlayerGuid()) {
                refreshRestorationFromPlayerAuras();
            }
        }
    }
    packet.skipAll();
}

void SpellHandler::handleItemEnchantTimeUpdate(network::Packet& packet) {
    // Format: uint64 itemGuid + uint32 enchantmentSlot + uint32 durationSec + uint64 playerGuid
    //
    // The slot here is the item's *enchantment* slot (TEMP_ENCHANTMENT_SLOT = 1),
    // not the equipment slot - reading it as one labels every temporary enchant
    // "Off Hand", even on a two-hander. The item GUID is what says where it sits.
    if (!packet.hasRemaining(24)) {
        packet.skipAll(); return;
    }
    uint64_t itemGuid    = packet.readUInt64();
    /*uint32_t enchantmentSlot =*/ packet.readUInt32();
    uint32_t durationSec = packet.readUInt32();
    /*uint64_t playerGuid =*/ packet.readUInt64();

    if (itemGuid == 0) return;

    // Map the enchanted item to the weapon slot it is equipped in.
    static constexpr EquipSlot kWeaponSlots[] = {
        EquipSlot::MAIN_HAND, EquipSlot::OFF_HAND, EquipSlot::RANGED
    };
    uint32_t enchSlot = 0xFFFFFFFF;
    for (uint32_t i = 0; i < 3; ++i) {
        if (owner_.getEquipSlotGuid(static_cast<int>(kWeaponSlots[i])) == itemGuid) {
            enchSlot = i;
            break;
        }
    }
    if (enchSlot > 2) return;  // enchanted item is not an equipped weapon

    uint64_t nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());

    if (durationSec == 0) {
        // Enchant expired / removed - erase the slot entry
        owner_.tempEnchantTimersRef().erase(
            std::remove_if(owner_.tempEnchantTimersRef().begin(), owner_.tempEnchantTimersRef().end(),
                           [enchSlot](const GameHandler::TempEnchantTimer& t) { return t.slot == enchSlot; }),
            owner_.tempEnchantTimersRef().end());
    } else {
        uint64_t expireMs = nowMs + static_cast<uint64_t>(durationSec) * 1000u;
        bool found = false;
        for (auto& t : owner_.tempEnchantTimersRef()) {
            if (t.slot == enchSlot) { t.expireMs = expireMs; found = true; break; }
        }
        if (!found) owner_.tempEnchantTimersRef().push_back({.slot = enchSlot, .expireMs = expireMs});

        // Warn at important thresholds
        if (durationSec <= 60 && durationSec > 55) {
            const char* slotName = (enchSlot < 3) ? owner_.kTempEnchantSlotNames[enchSlot] : "weapon";
            char buf[80];
            std::snprintf(buf, sizeof(buf), "Weapon enchant (%s) expires in 1 minute!", slotName);
            // Combat-log material, not a chat line in 2.4.3 (no GlobalStrings line).
            LOG_DEBUG("Not printed: ", buf);
        } else if (durationSec <= 300 && durationSec > 295) {
            const char* slotName = (enchSlot < 3) ? owner_.kTempEnchantSlotNames[enchSlot] : "weapon";
            char buf[80];
            std::snprintf(buf, sizeof(buf), "Weapon enchant (%s) expires in 5 minutes.", slotName);
            // Combat-log material, not a chat line in 2.4.3 (no GlobalStrings line).
            LOG_DEBUG("Not printed: ", buf);
        }
    }
    LOG_DEBUG("SMSG_ITEM_ENCHANT_TIME_UPDATE: slot=", enchSlot, " dur=", durationSec, "s");
}

void SpellHandler::handleResumeCastBar(network::Packet& packet) {
    // WotLK: packed_guid caster + packed_guid target + uint32 spellId + uint32 remainingMs + uint32 totalMs + uint8 schoolMask
    // TBC/Classic: uint64 caster + uint64 target + ...
    const bool rcbTbc = isPreWotlk();
    auto remaining = [&]() { return packet.getRemainingSize(); };
    if (remaining() < (rcbTbc ? 8u : 1u)) return;
    uint64_t caster = rcbTbc
        ? packet.readUInt64() : packet.readPackedGuid();
    if (remaining() < (rcbTbc ? 8u : 1u)) return;
    if (rcbTbc) packet.readUInt64(); // target (discard)
    else (void)packet.readPackedGuid(); // target
    if (remaining() < 12) return;
    uint32_t spellId   = packet.readUInt32();
    uint32_t remainMs  = packet.readUInt32();
    uint32_t totalMs   = packet.readUInt32();
    if (totalMs > 0) {
        if (caster == owner_.getPlayerGuid()) {
            casting_            = true;
            castIsChannel_      = false;
            currentCastSpellId_ = spellId;
            castTimeTotal_      = totalMs  / 1000.0f;
            castTimeRemaining_  = remainMs / 1000.0f;
        } else {
            auto& s = unitCastStates_[caster];
            s.casting       = true;
            s.spellId       = spellId;
            s.timeTotal     = totalMs  / 1000.0f;
            s.timeRemaining = remainMs / 1000.0f;
        }
        if (auto* renderer = owner_.services().renderer) {
            if (auto* svs = renderer->getSpellVisualSystem()) {
                svs->extendPrecastVisualsToRemaining(owner_.resolveUnitRenderInstance(caster), remainMs);
            }
        }
        LOG_DEBUG("SMSG_RESUME_CAST_BAR: caster=0x", std::hex, caster, std::dec,
                  " spell=", spellId, " remaining=", remainMs, "ms total=", totalMs, "ms");
    }
}

void SpellHandler::handleChannelStart(network::Packet& packet) {
    // casterGuid + uint32 spellId + uint32 totalDurationMs
    uint64_t chanCaster = packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;
    uint32_t chanSpellId = packet.readUInt32();
    uint32_t chanTotalMs = packet.readUInt32();
    if (chanTotalMs > 0 && chanCaster != 0) {
        if (chanCaster == owner_.getPlayerGuid()) {
            clearPendingCast(chanSpellId);
            casting_            = true;
            castIsChannel_      = true;
            currentCastSpellId_ = chanSpellId;
            castTimeTotal_      = chanTotalMs / 1000.0f;
            castTimeRemaining_  = castTimeTotal_;
        } else {
            auto& s = unitCastStates_[chanCaster];
            s.casting        = true;
            s.isChannel      = true;
            s.spellId        = chanSpellId;
            s.timeTotal      = chanTotalMs / 1000.0f;
            s.timeRemaining  = s.timeTotal;
            s.interruptible  = owner_.isSpellInterruptible(chanSpellId);
        }
        LOG_DEBUG("MSG_CHANNEL_START: caster=0x", std::hex, chanCaster, std::dec,
                  " spell=", chanSpellId, " total=", chanTotalMs, "ms");

        if (owner_.spellCastAnimCallbackRef())
            owner_.spellCastAnimCallbackRef()(chanCaster, SpellAnimPhase::CHANNEL, chanSpellId);
        if (auto* renderer = owner_.services().renderer) {
            if (auto* visuals = renderer->getSpellVisualSystem()) {
                glm::vec3 position;
                visuals->startChannel(chanCaster);
                if (resolveUnitPosition(chanCaster, position))
                    visuals->startChannelVisual(resolveSpellVisualId(chanSpellId), position,
                        chanTotalMs, owner_.resolveUnitRenderInstance(chanCaster));
            }
        }

        // Fire UNIT_SPELLCAST_CHANNEL_START for Lua addons
        if (owner_.addonEventCallbackRef()) {
            auto unitId = owner_.guidToUnitId(chanCaster);
            if (!unitId.empty())
                owner_.fireAddonEvent("UNIT_SPELLCAST_CHANNEL_START", spellcastArgs(unitId, chanSpellId));
        }
    }
}

void SpellHandler::handleChannelUpdate(network::Packet& packet) {
    // casterGuid + uint32 remainingMs
    uint64_t chanCaster2 = packet.readPackedGuid();
    if (!packet.hasRemaining(4)) return;
    uint32_t chanRemainMs = packet.readUInt32();
    if (auto* renderer = owner_.services().renderer) {
        if (auto* visuals = renderer->getSpellVisualSystem()) {
            visuals->updateChannelVisual(owner_.resolveUnitRenderInstance(chanCaster2), chanRemainMs);
            if (chanRemainMs == 0) visuals->endChannel(chanCaster2);
        }
    }
    // The channel's spell, for UNIT_SPELLCAST_CHANNEL_STOP: native 2.4.3
    // sends "player", "Evocation", "" when it ends.
    uint32_t endedSpellId = 0;
    if (chanCaster2 == owner_.getPlayerGuid()) {
        castTimeRemaining_ = chanRemainMs / 1000.0f;
        if (chanRemainMs == 0) {
            endedSpellId = currentCastSpellId_;
            casting_ = false;
            castIsChannel_ = false;
            currentCastSpellId_ = 0;
            clearPendingCast(endedSpellId);
            actionBarStateDirty_ = true;
        }
    } else if (chanCaster2 != 0) {
        auto it = unitCastStates_.find(chanCaster2);
        if (it != unitCastStates_.end()) {
            it->second.timeRemaining = chanRemainMs / 1000.0f;
            if (chanRemainMs == 0) {
                endedSpellId = it->second.spellId;
                unitCastStates_.erase(it);
            }
        }
    }
    LOG_DEBUG("MSG_CHANNEL_UPDATE: caster=0x", std::hex, chanCaster2, std::dec,
              " remaining=", chanRemainMs, "ms");
    // Every update but the last, which is the channel's end: a channel that
    // reticks or is pushed back moves its bar. Native 2.4.3 ends Evocation
    // with CHANNEL_STOP alone.
    if (const std::string chanUnit = owner_.guidToUnitId(chanCaster2); !chanUnit.empty() && chanRemainMs != 0) {
        owner_.fireAddonEvent("UNIT_SPELLCAST_CHANNEL_UPDATE", {chanUnit});
    }
    // Fire UNIT_SPELLCAST_CHANNEL_STOP when channel ends
    if (chanRemainMs == 0) {
        // Stop channeling animation - return to idle
        if (owner_.spellCastAnimCallbackRef())
            owner_.spellCastAnimCallbackRef()(chanCaster2, SpellAnimPhase::STOP, 0);
        auto unitId = owner_.guidToUnitId(chanCaster2);
        if (!unitId.empty())
            owner_.fireAddonEvent("UNIT_SPELLCAST_CHANNEL_STOP", spellcastArgs(unitId, endedSpellId));
    }
}

// ============================================================
// Pet Stable
// ============================================================

void SpellHandler::requestStabledPetList() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || owner_.stableMasterGuidRef() == 0) return;
    auto pkt = ListStabledPetsPacket::build(owner_.stableMasterGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent MSG_LIST_STABLED_PETS to npc=0x", std::hex, owner_.stableMasterGuidRef(), std::dec);
}

void SpellHandler::stablePet() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || owner_.stableMasterGuidRef() == 0) return;
    auto pkt = StablePetPacket::build(owner_.stableMasterGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_STABLE_PET to npc=0x", std::hex, owner_.stableMasterGuidRef(), std::dec);
}

void SpellHandler::buyStableSlot() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() ||
        owner_.stableMasterGuidRef() == 0) return;
    auto pkt = BuyStableSlotPacket::build(owner_.stableMasterGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_BUY_STABLE_SLOT to npc=0x", std::hex,
             owner_.stableMasterGuidRef(), std::dec);
}

// Abandoning is not dismissing. Dismiss puts a hunter's pet away and it can be
// called back; abandon gives it up for good, which is why the interface asks
// first and why this is its own message rather than another pet action.
void SpellHandler::abandonPet() {
    if (owner_.petGuidRef() == 0 || owner_.getState() != WorldState::IN_WORLD ||
        !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_ABANDON));
    pkt.writeUInt64(owner_.petGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_PET_ABANDON for pet=0x", std::hex, owner_.petGuidRef(), std::dec);
}

void SpellHandler::unstablePet(uint32_t petNumber) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || owner_.stableMasterGuidRef() == 0 || petNumber == 0) return;
    auto pkt = UnstablePetPacket::build(owner_.stableMasterGuidRef(), petNumber);
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_UNSTABLE_PET: petNumber=", petNumber);
}

void SpellHandler::stableSwapPet(uint32_t petNumber) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || owner_.stableMasterGuidRef() == 0 || petNumber == 0) return;
    auto pkt = StableSwapPetPacket::build(owner_.stableMasterGuidRef(), petNumber);
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_STABLE_SWAP_PET: petNumber=", petNumber);
}

void SpellHandler::handleSpellUpdateChainTargets(network::Packet& packet) {
    auto parsed = parseSpellUpdateChainTargets(packet);
    if (!parsed) {
        LOG_WARNING("SMSG_SPELL_UPDATE_CHAIN_TARGETS: malformed or truncated packet (size=",
                    packet.getSize(), ")");
        return;
    }
    LOG_DEBUG("SMSG_SPELL_UPDATE_CHAIN_TARGETS: caster=0x", std::hex, parsed->casterGuid,
              std::dec, " spell=", parsed->spellId, " targets=", parsed->targets.size());
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem()) {
            svs->setChannelTargets(parsed->casterGuid, parsed->spellId, std::move(parsed->targets));
        }
    }
}

} // namespace game
} // namespace wowee
