#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace wowee::core {

/// Configuration files under getConfigRoot() that are excluded from session
/// setup snapshots and comparisons:
/// - login.cfg: holds credentials (and a replay does not log in).
/// - lua_errors.txt: runtime interface error log.
/// - last_world.cfg: world preload hint written by WorldLoader when entering a world.
[[nodiscard]] inline bool isIgnoredSessionSetupConfigFile(std::string_view relative) {
    return relative == "login.cfg" ||
           relative == "lua_errors.txt" ||
           relative == "last_world.cfg";
}

/// Every way `ownText` differs from `recordedText` (two sessionSetup JSON strings),
/// one human-readable line each.
[[nodiscard]] inline std::vector<std::string> sessionSetupDifferences(
    const std::string& recordedText,
    const std::string& ownText) {
    std::vector<std::string> differences;
    const auto recorded = nlohmann::json::parse(recordedText);
    const auto own = nlohmann::json::parse(ownText);
    if (recorded.at("window") != own.at("window")) {
        differences.push_back("window: recorded at " + recorded.at("window").dump() + ", this client's is " + own.at("window").dump() +
                              " (recorded clicks carry window pixels)");
    }
    const auto byName = [](const nlohmann::json& addons) {
        nlohmann::json named = nlohmann::json::object();
        for (const auto& addon : addons) named[addon.at("name").get<std::string>()] = addon.at("hash");
        return named;
    };
    const auto recordedAddons = byName(recorded.at("addons"));
    const auto ownAddons = byName(own.at("addons"));
    for (const auto& [name, hash] : recordedAddons.items()) {
        if (!ownAddons.contains(name)) differences.push_back("addon '" + name + "': the recording client had it, this client does not");
        else if (ownAddons[name] != hash) differences.push_back("addon '" + name + "': its files differ from the recording client's");
    }
    for (const auto& [name, hash] : ownAddons.items()) {
        if (!recordedAddons.contains(name)) differences.push_back("addon '" + name + "': this client has it, the recording client did not");
    }
    const auto& recordedConfig = recorded.at("config");
    const auto& ownConfig = own.at("config");
    for (const auto& [file, content] : recordedConfig.items()) {
        if (isIgnoredSessionSetupConfigFile(file)) continue;
        if (!ownConfig.contains(file)) differences.push_back("configuration file " + file + ": the recording client had it, this client does not");
        else if (ownConfig[file] != content) differences.push_back("configuration file " + file + ": differs from the recording client's");
    }
    for (const auto& [file, content] : ownConfig.items()) {
        if (isIgnoredSessionSetupConfigFile(file)) continue;
        if (!recordedConfig.contains(file)) differences.push_back("configuration file " + file + ": this client has it, the recording client did not");
    }
    if (recorded.at("client") != own.at("client")) {
        differences.push_back("client: recorded by " + recorded.at("client").get<std::string>() + ", this is " + own.at("client").get<std::string>());
    }
    return differences;
}

}  // namespace wowee::core
