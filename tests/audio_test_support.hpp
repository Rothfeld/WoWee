#pragma once

#include "audio/audio_engine.hpp"
#include <catch_amalgamated.hpp>
#include <algorithm>
#include <cmath>
#include <vector>

namespace wowee::test {

struct ChannelRms {
    double left = 0.0;
    double right = 0.0;
    double total = 0.0;
};

inline ChannelRms renderRms(uint32_t frames) {
    std::vector<float> pcm(static_cast<size_t>(frames) * 2u, 0.0f);
    const uint32_t got = audio::AudioEngine::instance().renderMixFrames(pcm.data(), frames);
    REQUIRE(got == frames);
    double sumL = 0.0;
    double sumR = 0.0;
    for (uint32_t i = 0; i < frames; ++i) {
        const double l = pcm[static_cast<size_t>(i) * 2u];
        const double r = pcm[static_cast<size_t>(i) * 2u + 1u];
        REQUIRE(std::isfinite(l));
        REQUIRE(std::isfinite(r));
        sumL += l * l;
        sumR += r * r;
    }
    ChannelRms out;
    out.left = std::sqrt(sumL / std::max<uint32_t>(1u, frames));
    out.right = std::sqrt(sumR / std::max<uint32_t>(1u, frames));
    out.total = std::sqrt((sumL + sumR) / std::max<uint32_t>(1u, frames * 2u));
    return out;
}

inline void resetHeadlessEngine(pipeline::AssetManager& assets) {
    auto& engine = audio::AudioEngine::instance();
    engine.setPlaybackObserver({});
    engine.shutdown();
    REQUIRE(engine.initializeHeadless(48000, 2));
    engine.setAssetManager(&assets);
    engine.setMasterVolume(1.0f);
    engine.setSuspended(false);
    engine.setListenerPosition(glm::vec3(0.0f));
    engine.setListenerOrientation(glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
}

} // namespace wowee::test
