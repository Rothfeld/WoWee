#pragma once

#include "pipeline/dbc_layout.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/m2_loader.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace wowee::rendering {

/// One row of GameObjectArtKit.dbc (17 rows in TBC 2.4.3).
/// Drives dynamic visual overlays / attachments on GameObjects when
/// GAMEOBJECT_ARTKIT (TBC/Classic) or GAMEOBJECT_BYTES_1 byte 2 (WotLK) is set,
/// such as Outdoor PvP tower/fort banners (Hellfire Peninsula 61..69, Eastern
/// Plaguelands 1/2/21), Midsummer Festival bonfires (121/122), lava splashes
/// (81), traps (82), and Auchindoun ribbons (101).
struct GameObjectArtKitEntry {
    uint32_t id = 0;
    std::array<std::string, 3> textureVariations;
    std::array<std::string, 4> attachModels; // Normalized to .m2 when non-empty
};

class GameObjectArtKitTable {
public:
    bool load(const pipeline::DBCFile& dbc, const pipeline::DBCFieldMap* layout = nullptr) {
        entries_.clear();
        loaded_ = false;
        if (!dbc.isLoaded() || dbc.getFieldCount() < 8) return false;

        const uint32_t idCol = (layout && layout->tryField("ID") != 0xFFFFFFFFu)
            ? layout->tryField("ID") : 0u;
        std::array<uint32_t, 3> texCols = {1u, 2u, 3u};
        std::array<uint32_t, 4> modelCols = {4u, 5u, 6u, 7u};
        if (layout) {
            for (size_t i = 0; i < 3; ++i) {
                const uint32_t f = layout->tryField(std::string("TextureVariation").append(std::to_string(i)));
                if (f != 0xFFFFFFFFu) texCols[i] = f;
            }
            for (size_t i = 0; i < 4; ++i) {
                const uint32_t f = layout->tryField(std::string("AttachModel").append(std::to_string(i)));
                if (f != 0xFFFFFFFFu) modelCols[i] = f;
            }
        }

        const uint32_t fc = dbc.getFieldCount();
        for (uint32_t r = 0; r < dbc.getRecordCount(); ++r) {
            if (idCol >= fc) continue;
            const uint32_t id = dbc.getUInt32(r, idCol);
            if (id == 0) continue;

            GameObjectArtKitEntry entry;
            entry.id = id;
            for (size_t i = 0; i < 3; ++i) {
                if (texCols[i] < fc) {
                    entry.textureVariations[i] = dbc.getString(r, texCols[i]);
                }
            }
            for (size_t i = 0; i < 4; ++i) {
                if (modelCols[i] < fc) {
                    std::string raw = dbc.getString(r, modelCols[i]);
                    if (!raw.empty()) {
                        entry.attachModels[i] = pipeline::modelPathToM2(raw);
                    }
                }
            }
            entries_[id] = std::move(entry);
        }
        loaded_ = true;
        return true;
    }

    const GameObjectArtKitEntry* lookup(uint32_t artKitId) const {
        if (artKitId == 0) return nullptr;
        const auto it = entries_.find(artKitId);
        return it != entries_.end() ? &it->second : nullptr;
    }

    size_t size() const { return entries_.size(); }
    bool isLoaded() const { return loaded_; }

private:
    std::unordered_map<uint32_t, GameObjectArtKitEntry> entries_;
    bool loaded_ = false;
};

} // namespace wowee::rendering
