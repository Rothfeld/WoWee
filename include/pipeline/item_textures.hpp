#pragma once

/**
 * item_textures.hpp - where the art for a worn item lives.
 *
 * Two conventions, both of them written out at every call site until now:
 *
 * The eight body regions an item paints onto a character each have their own
 * folder under Item\TextureComponents, and the file in it carries a suffix for
 * who is wearing it - _M, _F, or _U for art that serves both. Which of the three
 * exists is not recorded anywhere; it has to be asked of the filesystem, in that
 * order, and a caller that asks in a different order gets a man's arm on a
 * woman.
 *
 * A cape is filed under either ObjectComponents or TextureComponents, with or
 * without the suffix, and sometimes the DBC already names the folder. Six
 * candidates, in an order that matters, spelled out in three places.
 *
 * The region walk appeared six times and the cape list three, in the local
 * player's composition, in every other player's, in the NPC path twice, in the
 * portrait, and in the HUD. They agreed, which is the only reason nothing was
 * visibly wrong - but the ordering is a rule, and a rule kept in six places is
 * kept by luck.
 */

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace wowee {
namespace pipeline {

class AssetManager;
class DBCFile;

/// The eight texture regions of ItemDisplayInfo, in the order its columns run.
constexpr int kItemTextureRegionCount = 8;

/// The folder under Item\TextureComponents for one region. Out-of-range answers
/// an empty string rather than reading past the table.
///
/// Inline, with the cape list below it, so the rules can be tested without an
/// asset tree to point at - the same reason m2_loader is kept apart from the
/// thing that reads files.
inline const char* itemComponentDir(int region) {
    // In ItemDisplayInfo's own column order. Region 0 is the upper arm and
    // region 7 the foot; the numbering indexes a character's composite atlas,
    // so the order is not free.
    static const char* const kDirs[kItemTextureRegionCount] = {
        "ArmUpperTexture", "ArmLowerTexture", "HandTexture",
        "TorsoUpperTexture", "TorsoLowerTexture",
        "LegUpperTexture", "LegLowerTexture", "FootTexture",
    };
    if (region < 0 || region >= kItemTextureRegionCount) return "";
    return kDirs[region];
}

/// The skin-atlas regions a worn item of this InventoryType paints, as a bit
/// mask over the region numbering above (bit 0 ArmUpper .. bit 7 Foot).
///
/// ItemDisplayInfo does not answer this on its own. Over 1,600 TBC items carry
/// leftover texture names in columns their slot never draws - the art team's
/// mannequin outfit left in the row. Cowl of Nature's Breath (28803, display
/// 44896) names a black leather chest, sleeves and bracers; Dreadnaught
/// Gauntlets (22421) name a whole plate suit; Primalstrike Vest (29525) names
/// a boot shin. Painting every column put that outfit on whoever tried the
/// item on.
///
/// Measured on native 2.4.3 (build 8606, pair 17, DressUpModel:TryOn on a
/// naked tauren, _experiments/20261127T232340Z.helmet_preview_wrong/):
/// - head, neck, shoulders, cloak, rings, trinkets, weapons: nothing
/// - shirt 2248: ArmUpper, ArmLower, TorsoUpper, TorsoLower (its pants dropped)
/// - chest 29525 / 29515, robe 23085: shirt's four plus LegUpper and LegLower
///   (29525's Boot_LL shin is drawn; 29515's Glove_HA and Boot_FO are not)
/// - belt 22422: LegUpper only (its Chest_TL is dropped)
/// - legs 12429: LegUpper, LegLower
/// - boots 21333: LegLower, Foot
/// - bracers 22423: ArmLower
/// - gloves 22421: ArmLower, Hand
/// - tabard: TorsoUpper, TorsoLower (every TBC tabard names only those two)
///
/// Raw InventoryType numbers, as the item query sends them: pipeline does not
/// see game::InvType.
constexpr uint8_t itemTextureRegionMask(uint8_t inventoryType) {
    constexpr uint8_t kArmUpper = 1u << 0, kArmLower = 1u << 1, kHand = 1u << 2,
                      kTorsoUpper = 1u << 3, kTorsoLower = 1u << 4,
                      kLegUpper = 1u << 5, kLegLower = 1u << 6, kFoot = 1u << 7;
    switch (inventoryType) {
        case 4:  return kArmUpper | kArmLower | kTorsoUpper | kTorsoLower;            // shirt
        case 5:                                                                    // chest
        case 20: return kArmUpper | kArmLower | kTorsoUpper | kTorsoLower |
                        kLegUpper | kLegLower;                                     // robe
        case 6:  return kLegUpper;                                                 // waist
        case 7:  return kLegUpper | kLegLower;                                     // legs
        case 8:  return kLegLower | kFoot;                                         // feet
        case 9:  return kArmLower;                                                 // wrists
        case 10: return kArmLower | kHand;                                         // hands
        case 19: return kTorsoUpper | kTorsoLower;                                 // tabard
        default: return 0;
    }
}

/// Whether an item of this InventoryType paints `region` of the skin atlas.
constexpr bool itemPaintsRegion(uint8_t inventoryType, int region) {
    return region >= 0 && region < kItemTextureRegionCount &&
           (itemTextureRegionMask(inventoryType) & (1u << region)) != 0;
}

/// The InventoryType a CreatureDisplayInfoExtra equipment column stands for:
/// helm, shoulder, shirt, cuirass, belt, legs, boots, wrist, gloves, tabard,
/// cape - the column order of the 2.4.3 file.
constexpr uint8_t npcEquipSlotInventoryType(int eqSlot) {
    constexpr uint8_t kTypes[11] = {1, 3, 4, 5, 6, 7, 8, 9, 10, 19, 16};
    return (eqSlot >= 0 && eqSlot < 11) ? kTypes[eqSlot] : 0;
}

/// The path to one region's art for this wearer, or empty if none of the three
/// spellings is on disk.
///
/// Asks for the gendered file first, then the unisex one, then the bare name.
/// `texName` is the value out of ItemDisplayInfo, without a folder or extension.
std::string resolveItemRegionTexture(AssetManager& assets, int region,
                                     const std::string& texName, bool isFemale);

/// The model and texture an item display names.
///
/// ItemDisplayInfo carries two pairs, left and right. The left one is the whole
/// item and the right one is often just a hilt, so the left is asked for first
/// and the right taken only when there is no left - a rule three of the five
/// readers had and two did not, which is a weapon that renders for an NPC and
/// not for the player holding the same one.
///
/// `modelFile` comes back with the extension normalised to .m2: the tables name
/// .mdx, which is the format the models were in before they were converted, and
/// every caller renamed it itself.
struct ItemDisplayArt {
    std::string modelFile;
    std::string textureName;   ///< no folder and no extension, as the table has it
};

ItemDisplayArt readItemDisplayArt(const DBCFile& itemDisplayInfo, uint32_t recordIndex);

/// Every path a cape's texture might be at, in the order to try them.
///
/// A name that already carries a folder is taken as given. Otherwise both
/// component folders are tried, unsuffixed first - which is what the shipped art
/// mostly uses - and then with the wearer's suffix and the unisex one.
inline std::vector<std::string> capeTextureCandidates(const std::string& rawName, bool isFemale) {
    std::vector<std::string> candidates;
    if (rawName.empty()) return candidates;

    std::string name = rawName;
    std::replace(name.begin(), name.end(), '/', '\\');
    const bool hasDir = name.find('\\') != std::string::npos;
    bool hasExt = false;
    if (name.size() >= 4) {
        std::string tail = name.substr(name.size() - 4);
        std::transform(tail.begin(), tail.end(), tail.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        hasExt = (tail == ".blp");
    }

    if (hasDir) {
        candidates.push_back(hasExt ? name : name + ".blp");
        return candidates;
    }

    const std::string baseObj = "Item\\ObjectComponents\\Cape\\" + name;
    const std::string baseTex = "Item\\TextureComponents\\Cape\\" + name;
    if (hasExt) {
        candidates.push_back(baseObj);
        candidates.push_back(baseTex);
    } else {
        candidates.push_back(baseObj + ".blp");
        candidates.push_back(baseTex + ".blp");
    }
    const char* suffix = isFemale ? "_F.blp" : "_M.blp";
    candidates.push_back(baseObj + suffix);
    candidates.push_back(baseObj + "_U.blp");
    candidates.push_back(baseTex + suffix);
    candidates.push_back(baseTex + "_U.blp");
    return candidates;
}

}  // namespace pipeline
}  // namespace wowee
