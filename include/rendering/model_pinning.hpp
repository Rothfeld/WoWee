#pragma once

#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

namespace wowee::rendering {

inline void updateModelPin(std::unordered_set<uint32_t>& pins,
                           std::unordered_map<uint32_t, std::chrono::steady_clock::time_point>& unusedSince,
                           uint32_t modelId, bool pinned) {
    if (pinned) {
        pins.insert(modelId);
        unusedSince.erase(modelId);
    } else {
        pins.erase(modelId);
    }
}

} // namespace wowee::rendering
