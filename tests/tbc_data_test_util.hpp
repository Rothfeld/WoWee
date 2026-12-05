#pragma once

#include <catch_amalgamated.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace wowee::test {

inline std::filesystem::path tbcAssetPath(const std::filesystem::path& relative = {}) {
    const char* dir = std::getenv("WOWEE_TBC_DATA_DIR");
    const std::filesystem::path root = dir && *dir ? dir : "Data/expansions/tbc";
    return root / relative;
}

inline std::vector<uint8_t> readTbcData(const char* relative) {
    const char* root = std::getenv("WOWEE_TBC_DATA_DIR");
    if ((!root || !*root) && !std::filesystem::is_regular_file(tbcAssetPath(relative)))
        SKIP("Set WOWEE_TBC_DATA_DIR to client/wowee-data/expansions/tbc");
    std::ifstream in(tbcAssetPath(relative), std::ios::binary);
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
    REQUIRE_FALSE(bytes.empty());
    return bytes;
}

inline std::string findTbcLayoutJsonPath() {
#ifdef WOWEE_SOURCE_DIR
    std::filesystem::path srcLayout =
        std::filesystem::path(WOWEE_SOURCE_DIR) / "Data" / "expansions" / "tbc" / "dbc_layouts.json";
    if (std::filesystem::exists(srcLayout)) return srcLayout.string();
#endif
    if (std::filesystem::exists("Data/expansions/tbc/dbc_layouts.json")) {
        return "Data/expansions/tbc/dbc_layouts.json";
    }
    return {};
}

} // namespace wowee::test
