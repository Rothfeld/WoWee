// What a session's input means depends on more than the packets: the window's size (clicks carry window pixels),
// the addons (a click lands on their windows, Escape closes them), key bindings, interface settings and saved
// variables. A recording carries this "setup" in its header; a replay compares it with its own and says every
// difference. docs/session-replay.md, "Does a replay follow the session?".

#include "core/application.hpp"

#include "addons/addon_manager.hpp"
#include "core/config_paths.hpp"
#include "core/logger.hpp"
#include "core/window.hpp"
#include "core/version.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

namespace wowee::core {

namespace {

void hashBytes(uint64_t& hash, const std::string& bytes) {
    for (const unsigned char byte : bytes) {  // FNV-1a
        hash ^= byte;
        hash *= 1099511628211ull;
    }
}

std::string hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return text;
}

std::string fileContent(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

std::string Application::sessionSetup() const {
    namespace fs = std::filesystem;
    nlohmann::json setup;
    setup["client"] = kVersionString;
    setup["window"] = {window->getWidth(), window->getHeight()};
    // Addons that load with the client, each with a hash over the names and contents of its files.
    nlohmann::json addons = nlohmann::json::array();
    if (addonManager_) {
        for (const auto& toc : addonManager_->getAddons()) {
            uint64_t hash = 14695981039346656037ull;
            for (const std::string& file : toc.files) {
                hashBytes(hash, file);
                hashBytes(hash, fileContent(fs::path(toc.basePath) / file));
            }
            addons.push_back({{"name", toc.addonName}, {"files", toc.files.size()}, {"hash", hex(hash)}});
        }
    }
    std::sort(addons.begin(), addons.end(), [](const nlohmann::json& a, const nlohmann::json& b) { return a["name"] < b["name"]; });
    setup["addons"] = addons;
    // The configuration as it stands on disk: bindings, cvars, interface state, settings, macros, saved variables.
    // Left out: logs (the folder, and the interface's error list), and the login (it holds credentials, and a
    // replay does not log in).
    nlohmann::json config = nlohmann::json::object();
    const fs::path root = getConfigRoot();
    std::error_code error;
    for (fs::recursive_directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error)) {
        const std::string relative = fs::relative(entry->path(), root).generic_string();
        if (entry->is_directory()) {
            if (relative == "logs") entry.disable_recursion_pending();
            continue;
        }
        if (!entry->is_regular_file() || relative == "login.cfg" || relative == "lua_errors.txt") continue;
        config[relative] = fileContent(entry->path());
    }
    if (error) LOG_WARNING("Session setup: reading the configuration under ", root.string(), " stopped: ", error.message());
    setup["config"] = config;
    // A file that is not UTF-8 text keeps its length and place; the odd bytes are replaced.
    return setup.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::vector<std::string> Application::sessionSetupDifferences(const std::string& recordedText, const std::string& ownText) {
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
        if (!ownConfig.contains(file)) differences.push_back("configuration file " + file + ": the recording client had it, this client does not");
        else if (ownConfig[file] != content) differences.push_back("configuration file " + file + ": differs from the recording client's");
    }
    for (const auto& [file, content] : ownConfig.items()) {
        if (!recordedConfig.contains(file)) differences.push_back("configuration file " + file + ": this client has it, the recording client did not");
    }
    if (recorded.at("client") != own.at("client")) {
        differences.push_back("client: recorded by " + recorded.at("client").get<std::string>() + ", this is " + own.at("client").get<std::string>());
    }
    return differences;
}

}  // namespace wowee::core
