#include "core/session_replay.hpp"
#include "core/creature_ground_alignment.hpp"
#include "rendering/entity_floor_arbitration.hpp"
#include "core/application.hpp"
#include "game/game_utils.hpp"
#include "game/spline_flight.hpp"
#if defined(WOWEE_IOS)
#include "core/ios_platform.hpp"
#include <TargetConditionals.h>
#endif
#include "core/frame_pacer.hpp"
#include "core/frame_stage_times.hpp"
#include <cassert>
#include <array>
#include "core/env_flag.hpp"
#include "core/character_paths.hpp"
#include "ui/settings_schema.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "core/coordinates.hpp"
#include "ui/minimap_projection.hpp"
#include "core/profiler.hpp"
#include "core/npc_interaction_callback_handler.hpp"
#include "core/audio_callback_handler.hpp"
#include "core/entity_spawn_callback_handler.hpp"
#include "core/animation_callback_handler.hpp"
#include "core/transport_callback_handler.hpp"
#include "core/world_entry_callback_handler.hpp"
#include "core/ui_screen_callback_handler.hpp"
#include "game/spell_classification.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/animation/anim_capability_probe.hpp"
#include "rendering/animation/creature_locomotion.hpp"
#include "rendering/animation/ground_direction.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/spell_visual_system.hpp"
#include <bit>
#include <unordered_set>
#include <cmath>
#include <chrono>
#include <limits>
#include <utility>
#include "core/logger.hpp"
#include "core/memory_monitor.hpp"
#include "core/text_input.hpp"
#include "rendering/renderer.hpp"
#include "rendering/preview_background.hpp"
#include "rendering/post_process_pipeline.hpp"
#include "rendering/loot_sparkles.hpp"
#include "rendering/vk_context.hpp"
#include "audio/npc_voice_manager.hpp"
#include "audio/environment_reverb.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/terrain_renderer.hpp"
#include "rendering/terrain_manager.hpp"
#include "rendering/performance_hud.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/skybox.hpp"
#include "rendering/celestial.hpp"
#include "rendering/starfield.hpp"
#include "rendering/clouds.hpp"
#include "rendering/lens_flare.hpp"
#include "rendering/weather.hpp"
#include "rendering/lighting_manager.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/spell_visual_system.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/minimap.hpp"
#include "rendering/world_map.hpp"
#include "rendering/world_map/map_navigator.hpp"
#include "ui/framexml_takeover.hpp"
#include "ui/dressup_slots.hpp"
#include "ui/keybinding_manager.hpp"
#include "rendering/quest_marker_renderer.hpp"
#include "rendering/footprint_renderer.hpp"
#include "rendering/loading_screen.hpp"
#include "audio/music_manager.hpp"
#include "audio/footstep_manager.hpp"
#include "audio/activity_sound_manager.hpp"
#include "audio/audio_engine.hpp"
#include "addons/lua_api_registrations.hpp"
#include "audio/audio_coordinator.hpp"
#include "addons/addon_manager.hpp"
#include "addons/lua_api_helpers.hpp"
#include "core/click_drag.hpp"
#include <imgui.h>
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_group_path.hpp"
#include "pipeline/wdt_loader.hpp"
#include "pipeline/dbc_loader.hpp"
#include "ui/ui_manager.hpp"
#include "ui/map_window.hpp"
#include "ui/touch_controls.hpp"
#include "ui/gamepad_controls.hpp"
#include "core/gamepad.hpp"
#include "addons/lua_api_registrations.hpp"
#include "core/data_paths.hpp"
#include "ui/ui_services.hpp"
#include "auth/auth_handler.hpp"
#include "game/game_handler.hpp"
#include "game/inventory.hpp"
#include "game/chat_handler.hpp"
#include "game/faction_hostility.hpp"
#include "game/transport_manager.hpp"
#include "game/world.hpp"
#include "game/expansion_profile.hpp"
#include "game/packet_parsers.hpp"
#include "pipeline/asset_inventory.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/spell_icon_paths.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <cstdlib>
#include <climits>
#include <algorithm>
#include <cstring>
#include <cctype>
#include <optional>
#include <sstream>
#include <set>
#include <filesystem>
#include <fstream>

#include <thread>
#ifdef __linux__
#include <sched.h>
#include <pthread.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#endif

namespace wowee {
namespace core {

namespace {

static_assert(rendering::kMoveFlagOnTransport == static_cast<uint32_t>(game::MovementFlags::ONTRANSPORT));
static_assert(rendering::kMoveFlagLevitating  == static_cast<uint32_t>(game::MovementFlags::LEVITATING));
static_assert(rendering::kMoveFlagFalling     == static_cast<uint32_t>(game::MovementFlags::FALLING));
static_assert(rendering::kMoveFlagFallingFar  == static_cast<uint32_t>(game::MovementFlags::FALLINGFAR));
static_assert(rendering::kMoveFlagSwimming    == static_cast<uint32_t>(game::MovementFlags::SWIMMING));
static_assert(rendering::kMoveFlagFlying      == static_cast<uint32_t>(game::MovementFlags::FLYING));
static_assert(rendering::kMoveFlagHover       == static_cast<uint32_t>(game::MovementFlags::HOVER));
static_assert(rendering::kSplineFlagFlying    == game::kTbcSplineFlying);
#if defined(WOWEE_IOS)
// iPadOS-only: the low-memory callbacks below are the sole readers, so the
// global must be guarded too or other platforms see a set-but-unused global
// under -Werror.
Application* gApplicationInstance = nullptr;

void onIosMemoryWarning() {
    if (gApplicationInstance && gApplicationInstance->getAssetManager()) {
        gApplicationInstance->getAssetManager()->clearCache();
        LOG_INFO("iOS memory warning: cleared asset cache");
    }
}

static bool onLowMemoryEvent(void* /*userdata*/, SDL_Event* event) {
    if (event && event->type == SDL_EVENT_LOW_MEMORY) {
        onIosMemoryWarning();
    }
    return true;
}
#endif

std::optional<float> movingEntityFloor(rendering::Renderer* renderer,
                                        const glm::vec3& renderPos,
                                        const std::optional<glm::vec3>& previousRenderPos,
                                        bool isSplineOrMoving = true) {
    if (!renderer) return std::nullopt;

    const float probeZ = renderPos.z + rendering::kEntityFloorMaxStepUp;
    const float minZ = renderPos.z - rendering::kEntityFloorMaxDrop;

    std::optional<float> terrainFloor;
    if (auto* terrain = renderer->getTerrainManager()) {
        terrainFloor = terrain->getHeightAt(renderPos.x, renderPos.y);
    }
    // Raw terrain fast-path only for stationary units whose server Z already matches
    // bare terrain within CMaNGOS's +0.05 yd spawn clearance. Moving/fleeing splines
    // must still consult WMO/M2 so a spline running at terrain Z into a stepped
    // building doorway lifts onto the raised WMO floor above terrain.
    if (!isSplineOrMoving && terrainFloor && *terrainFloor <= probeZ && *terrainFloor >= minZ &&
        std::abs(*terrainFloor - renderPos.z) <= rendering::kEntityFloorTerrainExactTolerance) {
        return terrainFloor;
    }

    std::optional<float> wmoFloor;
    std::optional<float> m2Floor;
    if (auto* wmo = renderer->getWMORenderer()) {
        // Closest to the mover's own feet, so a creature or another player
        // under an overhang is not snapped up to the floor of the level above
        // them - the same flip that pulled the local player between levels.
        wmoFloor = wmo->getFloorHeight(renderPos.x, renderPos.y, probeZ, nullptr, renderPos.z,
                                       nullptr, rendering::kEntityFloorMaxDrop);
    }
    if (auto* m2 = renderer->getM2Renderer()) {
        m2Floor = m2->getFloorHeight(renderPos.x, renderPos.y, probeZ, nullptr,
                                     rendering::kEntityFloorMaxDrop);
    }

    const std::optional<float> chosen = rendering::arbitrateEntityFloor(
        renderPos, previousRenderPos, isSplineOrMoving, terrainFloor, wmoFloor, m2Floor);

    // A jump between floors, named once a second while it is happening.
    //
    // Reported as the character pulled between levels in Undercity - in
    // portals, doorways, overhangs - which is this arbitration flipping between
    // two floors that both sit inside the step-up/drop window near a level
    // transition. Which floor won, from which source, and how far it moved the
    // player is the thing a report cannot carry and this can. Warning level and
    // rate-limited, because the default log is warnings only and a per-frame
    // line would bury everything else.
    if (chosen && previousRenderPos && isSplineOrMoving &&
        std::abs(*chosen - previousRenderPos->z) > 1.0f) {
        static std::chrono::steady_clock::time_point lastFloorJumpLog{};
        static core::LogBudget floorJumpBudget(12, "Floor jump");
        const auto now = std::chrono::steady_clock::now();
        if (now - lastFloorJumpLog > std::chrono::seconds(1) && floorJumpBudget.take()) {
            lastFloorJumpLog = now;
            LOG_WARNING("Floor jump: player z=", renderPos.z, " prev z=",
                        previousRenderPos->z, " -> chose ", *chosen,
                        " (terrain=", terrainFloor ? *terrainFloor : -99999.0f,
                        " wmo=", wmoFloor ? *wmoFloor : -99999.0f,
                        " m2=", m2Floor ? *m2Floor : -99999.0f,
                        ") - moved ", *chosen - previousRenderPos->z);
        }
    }

    return chosen;
}

/// A wheel event's travel in clicks of a clicking wheel, which is what the
/// interface scrolls by.
///
/// macOS reports a trackpad or a Magic Mouse in pixels, and SDL passes those
/// on at a tenth - a "line" per ten pixels - while a clicking wheel comes
/// through as whole clicks. A two-finger swipe with its momentum runs to a
/// hundred of those lines, and a scroll frame moves half a page per notch, so
/// even at a quarter of the scroll speed one swipe went through the quest log
/// ten pages at a time. Elsewhere a trackpad already reports in clicks.
///
/// A precise delta is one with a fraction, which a click never has: SDL rounds
/// those away from zero. Pixels that happen to come to a whole ten do not have
/// one either, so a gesture stays precise for half a second after its last
/// fraction, and momentum keeps it going well past that.
float wheelClicks(float delta, uint64_t timestampNs) {
#if defined(__APPLE__)
    constexpr float kLinesPerClick = 20.0f;
    constexpr uint64_t kGestureGapNs = 500'000'000ull;
    static uint64_t lastPreciseNs = 0;
    const bool fractional = delta != std::trunc(delta);
    if (fractional) lastPreciseNs = timestampNs;
    const bool precise = fractional ||
        (lastPreciseNs != 0 && timestampNs - lastPreciseNs < kGestureGapNs);
    return precise ? delta / kLinesPerClick : delta;
#else
    (void)timestampNs;
    return delta;
#endif
}

// Feet of another unit turning in place: ShuffleLeft/ShuffleRight while its
// facing turns, by the rule of the local character's shuffle
// (rendering::TurnShuffle). Build 8606 does this for other players (keyboard
// and mouse-look turns) and creatures (_experiments/20261118T2030.remote_turn).
// standing: alive, still, on the ground, unmounted and idling in Stand, so
// emotes, ready stances, stand states and casts keep their animation.
void driveTurnShuffle(rendering::CharacterRenderer& characters, uint64_t guid, uint32_t instanceId,
                      EntitySpawner::RemoteTurn& turn, float facing, bool standing,
                      uint32_t idleAnim = rendering::anim::STAND) {
    int turnDirection = 0;
    if (turn.lastFacing) {
        const float delta = coords::normalizeAngleRad(facing - *turn.lastFacing);
        if (delta != 0.0f) turnDirection = delta > 0.0f ? 1 : -1;
    }
    turn.lastFacing = facing;
    if (!standing) {
        turn.shuffle.reset();
        return;
    }
    uint32_t current = 0; float time = 0.0f, duration = 0.0f;
    const bool haveState = characters.getAnimationState(instanceId, current, time, duration);
    const bool shuffling = current == rendering::anim::SHUFFLE_LEFT || current == rendering::anim::SHUFFLE_RIGHT;
    if (!turn.shuffle.active()) {
        if (turnDirection == 0 || !haveState || current != idleAnim) return;
        turn.shuffle.start(turnDirection);
        // A model without the sequence keeps standing.
        if (!characters.hasAnimation(instanceId, turn.shuffle.animation())) {
            turn.shuffle.reset();
            return;
        }
        characters.playAnimation(instanceId, turn.shuffle.animation(), true);
        LOG_DEBUG("Turn shuffle: guid=", guid, " start ", turn.shuffle.animation());
    } else if (!turn.shuffle.update(turnDirection, haveState, current, time)) {
        LOG_DEBUG("Turn shuffle: guid=", guid, " end, playing ", current);
        if (shuffling) characters.playAnimation(instanceId, idleAnim, true);
    } else if (current != turn.shuffle.animation() && (shuffling || current == idleAnim) &&
               characters.hasAnimation(instanceId, turn.shuffle.animation())) {
        // The turn reversed.
        characters.playAnimation(instanceId, turn.shuffle.animation(), true);
        LOG_DEBUG("Turn shuffle: guid=", guid, " reverse ", turn.shuffle.animation());
    }
}

} // namespace

Application* Application::instance = nullptr;

Application::Application() {
    instance = this;
#if defined(WOWEE_IOS)
    gApplicationInstance = this;
#endif
}

rendering::world_map::MapNavigator* Application::mapNavigator() {
    if (mapNavigator_) return mapNavigator_.get();
    if (!assetManager || !gameHandler || !pipeline::getActiveDBCLayout()) return nullptr;
    auto sizes = std::make_shared<std::unordered_map<std::string, glm::ivec2>>();
    mapNavigator_ = std::make_unique<rendering::world_map::MapNavigator>(
        rendering::world_map::loadMapNavigatorData(*assetManager),
        [gh = gameHandler.get()](uint32_t bit) {
            const auto& masks = gh->getPlayerExploredZoneMasks();
            return bit / 32 < masks.size() && (masks[bit / 32] >> (bit % 32) & 1u) != 0;
        },
        [gh = gameHandler.get()](uint32_t id) { return gh->getWorldState(id).value_or(0u); },
        [am = assetManager.get(), sizes](const std::string& folder) {
            auto found = sizes->find(folder);
            if (found == sizes->end()) {
                const auto texture = am->loadTexture("Interface\\WorldMap\\" + folder + "\\" +
                                                     folder + "Highlight.blp");
                found = sizes->emplace(folder, texture.isValid()
                    ? glm::ivec2(texture.width, texture.height) : glm::ivec2(0)).first;
            }
            return found->second;
        });
    return mapNavigator_.get();
}

Application::~Application() {
    shutdown();
    instance = nullptr;
#if defined(WOWEE_IOS)
    gApplicationInstance = nullptr;
#endif
}

bool Application::initialize() {
    LOG_INFO("Initializing Wowee Native Client");

    // Initialize memory monitoring for dynamic cache sizing
    core::MemoryMonitor::getInstance().initialize();

    // Create window
    WindowConfig windowConfig;
    windowConfig.title = "Wowee";
    windowConfig.width = 1280;
    windowConfig.height = 720;
    // Pace rendering to the display by default. The old 240 FPS default kept
    // the main thread near a full core even while the scene was idle.
    windowConfig.vsync = true;

    window = std::make_unique<Window>(windowConfig);
    if (!window->initialize()) {
        LOG_FATAL("Failed to initialize window");
        return false;
    }
    // The frame limits from the start, as the original reads them from
    // Config.wtf: the login screen is paced too, long before the interface
    // that replays the CVar store exists. SetCVar keeps them current after.
    window->setFpsCVars(std::atoi(addons::storedCVarValue("maxFPS", "0").c_str()),
                        std::atoi(addons::storedCVarValue("maxFPSBk", "0").c_str()));
    LOG_INFO("Frame limits: maxFPS=", window->maxFpsCVar(), " maxFPSBk=", window->maxFpsBkCVar());

    // Controllers, which are a window's business rather than a renderer's:
    // SDL delivers their events on the same queue, and a pad plugged in later
    // arrives the same way. A client that cannot talk to them still starts.
    {
        auto& pad = core::gamepad();
        pad.init();
        // UI capture and Lua script dispatch, layered over manager resolution.
        ui::gamepadControls().setKeyRouter([this](const char* padKey, bool down) {
            ui::PadKeyAnswer answer;
            auto* engine = addonManager_ ? addonManager_->getLuaEngine() : nullptr;
            if (!engine) return answer;
            auto outcome = engine->dispatchPadKey(padKey, down);
            if (outcome.taken) {
                answer.kind = ui::PadKeyAnswer::Kind::Taken;
            } else if (!outcome.command.empty()) {
                answer.kind = ui::PadKeyAnswer::Kind::Command;
                answer.command = std::move(outcome.command);
            }
            return answer;
        });
        // A mapping file for a pad SDL does not already know. Beside the
        // installed data first, because that is the directory a player can
        // reach without a terminal, then beside the binary for a checkout.
        for (const std::filesystem::path& where :
             {core::userDataRoot() / "gamecontrollerdb.txt",
              std::filesystem::path("assets/gamecontrollerdb.txt")}) {
            std::error_code ec;
            if (!std::filesystem::exists(where, ec)) continue;
            if (pad.addMappingsFromFile(where.string()) >= 0) break;
        }
    }

    // Create renderer
    renderer = std::make_unique<rendering::Renderer>();
    if (!renderer->initialize(window.get())) {
        LOG_FATAL("Failed to initialize renderer");
        return false;
    }

    // Create and initialize audio coordinator (owns all audio managers)
    audioCoordinator_ = std::make_unique<audio::AudioCoordinator>();
#if defined(__APPLE__) && TARGET_OS_SIMULATOR
    LOG_WARNING("Skipping audio coordinator on iOS simulator (audio subsystem unavailable)");
#else
    if (!audioCoordinator_->initialize())
        LOG_WARNING("Audio coordinator initialization failed - game will run without audio");
#endif
    renderer->setAudioCoordinator(audioCoordinator_.get());

    // Create UI manager
    uiManager = std::make_unique<ui::UIManager>();
    if (!uiManager->initialize(window.get())) {
        LOG_FATAL("Failed to initialize UI manager");
        return false;
    }

    // The saved anti-aliasing setting, applied here rather than from the game
    // screen's update.
    //
    // GameScreen's constructor has just read settings.cfg, so the value is
    // known - but update() does not run until the game screen is up, which is
    // after character select. A saved setting therefore rebuilt the swapchain,
    // every render pass and every pipeline around fifteen hundred frames into
    // the session, with a world loaded, textures resident and uploads in
    // flight. Here the renderer has drawn nothing yet and there is nothing for
    // the rebuild to disturb.
    uiManager->getGameScreen().applySavedAntiAliasing(renderer.get());
    // And the window's own two, for the same reason and at the same moment:
    // nothing has been drawn, so entering fullscreen here costs no visible
    // change of mode.
    uiManager->getGameScreen().applySavedDisplayMode(window.get());

    // Create subsystems
    authHandler = std::make_unique<auth::AuthHandler>();
    world = std::make_unique<game::World>();

    // Create and initialize expansion registry
    expansionRegistry_ = std::make_unique<game::ExpansionRegistry>();

    // Create DBC layout
    dbcLayout_ = std::make_unique<pipeline::DBCLayout>();

    // Create asset manager
    assetManager = std::make_unique<pipeline::AssetManager>();

#if defined(WOWEE_IOS)
    // iPadOS signals memory pressure through both SDL and UIKit; drop caches
    // on either. The event watch is registered only on iOS so other platforms
    // keep their original startup path.
    SDL_AddEventWatch(onLowMemoryEvent, nullptr);
    core::iosSetMemoryWarningCallback(onIosMemoryWarning);
#endif

    // Populate game services - all subsystems now available
    gameServices_.renderer = renderer.get();
    gameServices_.audioCoordinator = audioCoordinator_.get();
    gameServices_.assetManager = assetManager.get();
    gameServices_.expansionRegistry = expansionRegistry_.get();

    // Create game handler with explicit service dependencies
    gameHandler = std::make_unique<game::GameHandler>(gameServices_);

    // Try to get WoW data path from environment variable
    const char* dataPathEnv = std::getenv("WOW_DATA_PATH");
    std::string dataPath = dataPathEnv ? dataPathEnv : "./Data";

    // The client's own expansion tables, into the extraction it is about to
    // read them from. Without this an extraction in the per-user directory -
    // where the asset builder writes one - had no expansion.json, so no
    // expansion was found, no assets opened, and a login went no further. See
    // syncClientTables.
    {
        std::vector<std::string> failures;
        const int copied = core::syncClientTables("Data", dataPath, &failures);
        if (copied > 0) {
            LOG_WARNING("Copied ", copied, " of this client's expansion tables into ",
                        dataPath);
        }
        for (const std::string& f : failures) {
            LOG_WARNING("Could not write ", f, " - that expansion may not be found");
        }
    }

    // Scan for available expansion profiles
    expansionRegistry_->initialize(dataPath);

    // Say what is actually installed, before anything tries to use it.
    //
    // With nothing extracted the client used to start anyway, report no
    // expansions, fall back to a hardcoded default and fail somewhere far from
    // the cause - a missing texture, a model that would not load, a DBC lookup
    // returning nothing. None of it said there were no assets, and none of it
    // said where it had looked.
    assetInventory_ = pipeline::takeInventory(dataPath);
    if (assetInventory_.anyUsable()) {
        // At the level these logs carry, because this is the line that answers
        // the most common question anyone asks of them. One per installed set,
        // and the sets nobody has built are not mentioned at all.
        for (const pipeline::AssetSet& set : assetInventory_.sets) {
            if (set.usable() || set.anyAssets) LOG_WARNING("Assets: ", set.summary());
        }
    } else {
        LOG_WARNING(assetInventory_.troubleText());
#if defined(WOWEE_IOS)
        core::iosShowAlert("WoWee", assetInventory_.troubleText().c_str());
#endif
#ifdef WOWEE_HAVE_ASSET_PANEL
        // Assigned rather than set through setState: several of the
        // subsystems its entry actions touch do not exist yet this early,
        // and setState returns early when the state is unchanged anyway.
        // The rest of initialize() still runs - it is all null-tolerant, and
        // the login screen is what comes after a build and a reopen.
        state = AppState::FIRST_RUN;
        LOG_WARNING("No assets found - opening the asset builder instead of the login screen");
#endif
    }

    // Ask whether there is a newer WoWee, on a thread of its own. Started
    // here rather than earlier so a build that has just been told it has no
    // assets is not also waiting on a socket; it answers into the login
    // screen whenever it answers, and nothing waits for it.
    updateCheck_.start();

    // Load the tables this expansion's protocol is described by.
    if (gameHandler && expansionRegistry_) {
        if (auto* profile = expansionRegistry_->getActive()) {
            loadExpansionTables(*profile);
        }
    }

    // Try expansion-specific asset path first, fall back to base Data/
    std::string assetPath = dataPath;
    if (expansionRegistry_) {
        auto* profile = expansionRegistry_->getActive();
        if (profile && !profile->dataPath.empty()) {
            // Enable expansion-specific CSV DBC lookup (Data/expansions/<id>/db/*.csv).
            assetManager->setExpansionDataPath(profile->dataPath);

            std::string expansionManifest = profile->dataPath + "/manifest.json";
            if (std::filesystem::exists(expansionManifest)) {
                assetPath = profile->dataPath;
                LOG_INFO("Using expansion-specific asset path: ", assetPath);
                // Register base Data/ as fallback so world terrain files are
                // found even when the expansion path only contains overrides.
                // Named, so a base extracted from another client is refused
                // rather than quietly answering for this one.
                if (assetPath != dataPath) {
                    assetManager->setBaseFallbackPath(dataPath, profile->id);
                }
            }
        }
    }

    LOG_INFO("Attempting to load WoW assets from: ", assetPath);
    if (assetManager->initialize(assetPath)) {
        LOG_INFO("Asset manager initialized successfully");

        if (audioCoordinator_) {
            audioCoordinator_->initializeEarlyAssets(assetManager.get());
        }

        // Fonts, now the archives are open and still before any frame is
        // drawn - the only moment the glyph atlas can take another face
        // without being rebuilt.
        //
        // It used to run above this, which meant it could only ever see loose
        // files. An install that never extracted its data keeps every font
        // inside the MPQs, so the search found nothing and the client fell
        // back to ImGui's built-in face - the same build reading the game's
        // own fonts on one machine and not on another. assetPath, not the raw
        // dataPath: extract_assets.sh always writes with --expansion-subdir,
        // so fonts live under expansions/<id>/ alongside everything else.
        // assetPath first, then dataPath: an extraction made with
        // --expansion-subdir keeps its fonts under expansions/<id>/, and one
        // made without keeps them in the base Data. Both exist in the wild.
        if (uiManager) {
            uiManager->loadInterfaceFont(assetPath, assetManager.get());
            uiManager->loadInterfaceFont(dataPath, assetManager.get());
        }

        // Renderer creation precedes AssetManager creation, so DBC-driven
        // lighting must be initialized here rather than in Renderer::initialize.
        if (renderer && renderer->getLightingManager() &&
            !renderer->getLightingManager()->initialize(assetManager.get())) {
            LOG_WARNING("Lighting manager initialization failed; using fallback lighting");
        }

        // Eagerly load creature display DBC lookups so first spawn doesn't stall
        entitySpawner_ = std::make_unique<EntitySpawner>(
            renderer.get(), assetManager.get(), gameHandler.get(), &gameServices_);
        entitySpawner_->initialize();

        appearanceComposer_ = std::make_unique<AppearanceComposer>(
            renderer.get(), assetManager.get(), gameHandler.get(),
            entitySpawner_.get());

        // Wire AppearanceComposer to UI components (Phase A singleton breaking)
        if (uiManager) {
            uiManager->setAppearanceComposer(appearanceComposer_.get());
            
            // Wire all services to UI components (Phase B singleton breaking)
            ui::UIServices uiServices;
            uiServices.window = window.get();
            uiServices.renderer = renderer.get();
            uiServices.assetManager = assetManager.get();
            uiServices.gameHandler = gameHandler.get();
            uiServices.expansionRegistry = expansionRegistry_.get();
            uiServices.addonManager = addonManager_.get();  // May be nullptr here, re-wire later
            uiServices.audioCoordinator = audioCoordinator_.get();
            uiServices.entitySpawner = entitySpawner_.get();
            uiServices.appearanceComposer = appearanceComposer_.get();
            uiServices.worldLoader = worldLoader_.get();
            uiServices.requestReloadUI = [this]() { reloadUiPending_ = true; };
            uiManager->setServices(uiServices);
        }

        // Ensure the main in-world CharacterRenderer can load textures immediately.
        // Previously this was only wired during terrain initialization, which meant early spawns
        // (before terrain load) would render with white fallback textures (notably hair).
        if (renderer && renderer->getCharacterRenderer()) {
            renderer->getCharacterRenderer()->setAssetManager(assetManager.get());
        }

        // Load transport paths from TransportAnimation.dbc and TaxiPathNode.dbc
        if (gameHandler && gameHandler->getTransportManager()) {
            gameHandler->getTransportManager()->loadTransportAnimationDBC(assetManager.get());
            gameHandler->getTransportManager()->loadTaxiPathNodeDBC(assetManager.get());
        }

        // Initialize addon system
        addonManager_ = std::make_unique<addons::AddonManager>();
        // Bindings ask the interface whether someone is typing before they
        // fire. Set here rather than at the call sites because every panel
        // polls its own key from inside its own draw - there are many askers
        // and one answer.
        ui::setTypedInputProbe(
            [this]() -> bool {
                if (!addonManager_ || !addonsLoaded_) return false;
                auto* engine = addonManager_->getLuaEngine();
                return engine != nullptr && engine->editBoxHasFocus();
            });
        ui::setTypedInputReleaseProbe(
            [this](const std::string& key, bool alt) -> bool {
                if (!addonManager_ || !addonsLoaded_) return false;
                if (key != "LEFT" && key != "RIGHT" && key != "UP" && key != "DOWN") return false;
                auto* engine = addonManager_->getLuaEngine();
                return engine != nullptr && engine->focusedEditReleasesArrows(alt);
            });
        addons::LuaServices luaSvc;
        luaSvc.window            = window.get();
        luaSvc.audioCoordinator  = audioCoordinator_.get();
        luaSvc.expansionRegistry = expansionRegistry_.get();
        luaSvc.requestReloadUI = [this]() { reloadUiPending_ = true; };
        luaSvc.textureExists = [this](const std::string& path) {
            return widgetRenderer_.interfaceTextureLoads(path);
        };
        // FrameXML's options panels, driving this client's own settings.
        //
        // One table rather than a hook per setting. Every row is a CVar the
        // Blizzard panels already have a control for, and a field this client
        // already had - they simply had never been introduced.
        luaSvc.getClientSetting = [uim = uiManager.get()](const std::string& key) {
            return uim ? uim->getGameScreen().getSettingsPanel().settingValue(key) : std::string{};
        };
        luaSvc.quitApplication = [this]() {
            LOG_INFO("Exit Game with no session to leave - closing");
            if (window) window->setShouldClose(true);
        };
        luaSvc.setActionBarPage = [uim = uiManager.get()](int page) {
            if (uim) uim->getGameScreen().actionBarPanel().setMainActionBarPage(page);
        };
        luaSvc.setZoneMusicLooping = [this](bool loop) {
            if (audioCoordinator_) audioCoordinator_->setZoneMusicLooping(loop);
        };
        luaSvc.setCameraDistanceMax = [this](float yards) {
            if (renderer && renderer->getCameraController())
                renderer->getCameraController()->setDistanceMax(yards);
        };
        if (renderer && renderer->getCameraController()) {
            auto* cam = renderer->getCameraController();
            // Native Config.wtf keys: view 2 is A ... view 5 is D; pitch is
            // stored positive when looking down (SaveView(2) at -10 wrote 10).
            const auto key = [](const char* what, int view) {
                return std::string("camera") + what + static_cast<char>('A' + view - 2);
            };
            for (int view = 2; view <= 5; ++view) {
                const std::string d = addons::storedCVarValue(key("Distance", view), "");
                const std::string pt = addons::storedCVarValue(key("Pitch", view), "");
                if (!d.empty() && !pt.empty())
                    cam->loadSavedView(view, std::stof(d), -std::stof(pt));
            }
            cam->setViewSavedCallback([key](int view, float distance, float pitch) {
                char buffer[32];
                std::snprintf(buffer, sizeof(buffer), "%.6f", distance);
                addons::setStoredCVar(key("Distance", view), buffer);
                std::snprintf(buffer, sizeof(buffer), "%.6f", -pitch);
                addons::setStoredCVar(key("Pitch", view), buffer);
                addons::setStoredCVar(key("Yaw", view), "0.000000");
            });
        }
        luaSvc.cameraView = [this](const std::string& op, int view) {
            if (!renderer || !renderer->getCameraController()) return;
            auto* cam = renderer->getCameraController();
            if (op == "set") cam->setView(view);
            else if (op == "save") cam->saveView(view);
            else if (op == "reset") cam->resetView(view);
            else if (op == "next") cam->nextView();
            else if (op == "prev") cam->prevView();
            else assert(false && "unknown camera view op");
        };
        luaSvc.cameraMoveView = [this](const std::string& op, float value) {
            if (!renderer || !renderer->getCameraController()) return;
            renderer->getCameraController()->applyScriptedViewMotion(op, value);
        };
        luaSvc.setCameraDistanceMoveSpeed = [this](float yardsPerSecond) {
            if (renderer && renderer->getCameraController())
                renderer->getCameraController()->setDistanceMoveSpeed(yardsPerSecond);
        };
        luaSvc.setCameraYawMoveSpeed = [this](float speed) {
            if (renderer && renderer->getCameraController())
                renderer->getCameraController()->setYawMoveSpeed(speed);
        };
        luaSvc.setCameraPitchMoveSpeed = [this](float speed) {
            if (renderer && renderer->getCameraController())
                renderer->getCameraController()->setPitchMoveSpeed(speed);
        };
        luaSvc.setGroundDetailDistance = [this](float yards) {
            if (!renderer) return;
            renderer->setGroundDetailDistance(yards);
        };
        luaSvc.setAnisotropyLimit = [this](float limit) {
            if (auto* window = this->window.get()) {
                if (auto* ctx = window->getVkContext()) ctx->setAnisotropyLimit(limit);
            }
        };
        luaSvc.setEnvironmentDetail = [this](float detail) {
            if (!renderer) return;
            if (auto* m2 = renderer->getM2Renderer()) m2->setEnvironmentDetail(detail);
        };
        luaSvc.setSmallCull = [this](float threshold) {
            if (!renderer) return;
            if (auto* m2 = renderer->getM2Renderer()) m2->setSmallCull(threshold);
        };
        luaSvc.setDistCull = [this](float yards) {
            if (!renderer) return;
            if (auto* m2 = renderer->getM2Renderer()) m2->setDistCull(yards);
        };
        luaSvc.setObjectFade = [this](bool enabled) {
            if (!renderer) return;
            if (auto* m2 = renderer->getM2Renderer()) m2->setObjectFade(enabled);
        };
        luaSvc.setParticleDensity = [this](float density) {
            if (!renderer) return;
            if (auto* m2 = renderer->getM2Renderer()) m2->setParticleDensity(density);
        };
        luaSvc.setWeatherDensity = [this](int level) {
            if (!renderer) return;
            if (auto* weather = renderer->getWeather()) weather->setDensityLevel(level);
        };
        luaSvc.setClientSetting = [uim = uiManager.get()](const std::string& key,
                                                          const std::string& value) {
            if (!uim) return;
            auto& gs = uim->getGameScreen();
            if (gs.getSettingsPanel().setSettingValue(key, value)) gs.saveSettings();
        };

        // Every schema key must be answered, or its control is drawn and inert.
        //
        // The schema names the settings, the panel answers them, and the two are
        // in different files - so a setting added to one and not the other gives
        // a checkbox that does nothing, with nothing to say why. Checked once at
        // startup rather than left to be noticed.
        {
            std::size_t count = 0;
            const auto* schema = ui::clientSettingsSchema(count);
            for (std::size_t i = 0; i < count; ++i) {
                if (schema[i].store[0] != '\0') continue;  // answered by the game's own store
                if (luaSvc.getClientSetting(schema[i].key).empty()) {
                    LOG_WARNING("Setting '", schema[i].key, "' (", schema[i].label,
                                ") is in the schema but nothing answers it - its "
                                "control in the interface options will do nothing");
                }
            }
        }

        // FrameXML's Sound options, driving this client's own audio settings.
        // Its sliders are 0..1 and these are percentages, so the conversion
        // happens here rather than in the binding.
        luaSvc.getAudioSetting = [uim = uiManager.get()](const std::string& key) -> float {
            if (!uim) return 0.0f;
            auto& sp = uim->getGameScreen().getSettingsPanel();
            if (key == "master")  return static_cast<float>(sp.pendingMasterVolume) / 100.0f;
            if (key == "music")   return static_cast<float>(sp.pendingMusicVolume) / 100.0f;
            if (key == "ambient") return static_cast<float>(sp.pendingAmbientVolume) / 100.0f;
            if (key == "enableall") return sp.soundMuted_ ? 0.0f : 1.0f;
            return 0.0f;
        };
        luaSvc.setAudioSetting = [uim = uiManager.get(), this](const std::string& key, float v) {
            if (!uim) return;
            auto& gs = uim->getGameScreen();
            auto& sp = gs.getSettingsPanel();
            const int pct = static_cast<int>(std::lround(v * 100.0f));
            if (key == "master") {
                sp.pendingMasterVolume = pct;
                // Raising it means sound is wanted, the same as the slider in
                // the client's own panel does.
                if (pct > 0) sp.soundMuted_ = false;
            } else if (key == "music")   { sp.pendingMusicVolume = pct;
            } else if (key == "ambient") { sp.pendingAmbientVolume = pct;
            } else if (key == "enableall") { sp.soundMuted_ = (v <= 0.0f);
            } else { return; }
            sp.applyAudioVolumes(audioCoordinator_.get());
            gs.saveSettings();
        };
        luaSvc.reapplyAudioVolumes = [uim = uiManager.get(), this]() {
            if (!uim) return;
            uim->getGameScreen().getSettingsPanel().applyAudioVolumes(audioCoordinator_.get());
        };
        luaSvc.runMacroText = [uim = uiManager.get(), gh = gameHandler.get()](const std::string& body) {
            if (uim && gh) uim->getGameScreen().getChatPanel().executeMacroText(*gh, body);
        };
        luaSvc.clientChatCommandNames = [uim = uiManager.get()]() {
            std::vector<std::string> out;
            if (uim) out = uim->getGameScreen().getChatPanel().registryCommandNames();
            return out;
        };
        luaSvc.runClientChatCommand = [uim = uiManager.get(), gh = gameHandler.get()](
                const std::string& alias, const std::string& args) -> bool {
            if (!uim || !gh) return false;
            return uim->getGameScreen().getChatPanel().runRegistryCommand(*gh, alias, args);
        };
        luaSvc.playEmoteAnimation = [rend = renderer.get()](const std::string& name) {
            if (!rend) return;
            if (auto* ac = rend->getAnimationController()) ac->playEmote(name);
        };
        luaSvc.setGlowEnabled = [rend = renderer.get()](bool enabled) {
            if (rend && rend->getPostProcessPipeline())
                rend->getPostProcessPipeline()->setGlowEnabled(enabled);
        };
        luaSvc.setDeathEffectEnabled = [rend = renderer.get()](bool enabled) {
            if (rend && rend->getPostProcessPipeline())
                rend->getPostProcessPipeline()->setDeathEffectEnabled(enabled);
        };
        luaSvc.setNetherWorldEnabled = [rend = renderer.get()](bool enabled) {
            if (rend && rend->getPostProcessPipeline())
                rend->getPostProcessPipeline()->setNetherWorldEnabled(enabled);
        };
        // FrameXML's world map asks every question through MapNavigator, which
        // holds every continent at once with the original's rules. This
        // client's own map window keeps its own state and is not consulted:
        // the two answering for one map is how its dropdowns, zoom and world
        // view came to disagree with what was drawn.
        luaSvc.getMapFileName = [this]() -> std::string {
            auto* nav = mapNavigator();
            const auto file = nav ? nav->mapFile() : std::nullopt;
            return file ? *file : std::string();
        };
        luaSvc.getMapOverlays = [this]() {
            std::vector<addons::LuaServices::MapOverlay> out;
            if (auto* nav = mapNavigator()) {
                for (const auto& o : nav->overlays())
                    out.push_back({o.texture, o.width, o.height, o.offsetX, o.offsetY});
            }
            return out;
        };
        luaSvc.getMapLandmarks = [this, gh = gameHandler.get()]() {
            std::vector<addons::LuaServices::MapLandmark> out;
            auto* nav = mapNavigator();
            if (!nav) return out;
            for (const auto& l : nav->landmarks()) {
                out.push_back({l.name, l.description, l.texture, l.x, l.y});
            }
            if (gh) {
                for (const auto& poi : gh->getGossipPois()) {
                    if (poi.questObjectiveIndex != -2) continue;
                    const auto serverPos = core::coords::canonicalToServer({poi.x, poi.y, 0.0f});
                    const auto uv = nav->project(poi.mapId, serverPos.x, serverPos.y);
                    if (!uv) continue;
                    out.push_back({poi.name, std::string(), static_cast<int>(poi.icon), uv->x, uv->y});
                }
            }
            return out;
        };
        luaSvc.getMapHighlightAt = [this](float u, float v) {
            addons::LuaServices::MapHighlight result;
            if (auto* nav = mapNavigator()) {
                const auto h = nav->highlight(u, v);
                result = {h.name.value_or(std::string()), h.file.value_or(std::string()),
                          h.texU, h.texV, h.width, h.height, h.x, h.y};
            }
            return result;
        };
        luaSvc.clickMapPoint = [this](float u, float v) -> bool {
            auto* nav = mapNavigator();
            return nav && nav->click(u, v);
        };
        // These two take this client's canonical coordinates, which are the
        // server's with X and Y exchanged (core::coords::serverToCanonical);
        // the navigator works in the DBC's own convention, X north.
        luaSvc.mapUVForMapPos = [this](uint32_t mapId, float x, float y, float /*z*/,
                                       float& u, float& v) -> bool {
            auto* nav = mapNavigator();
            const auto uv = nav ? nav->project(mapId, y, x) : std::nullopt;
            if (!uv) return false;
            u = uv->x;
            v = uv->y;
            return true;
        };
        luaSvc.mapUVForWorldPos = [this, gh = gameHandler.get()](float x, float y, float /*z*/,
                                                                float& u, float& v) -> bool {
            auto* nav = mapNavigator();
            const auto uv = (nav && gh) ? nav->project(gh->getCurrentMapId(), y, x) : std::nullopt;
            if (!uv) return false;
            u = uv->x;
            v = uv->y;
            return true;
        };
        luaSvc.zoomMapOut = [this]() {
            if (auto* nav = mapNavigator()) nav->zoomOut();
        };
        luaSvc.getMapContinentNames = [this]() -> std::vector<std::string> {
            auto* nav = mapNavigator();
            return nav ? nav->continentNames() : std::vector<std::string>();
        };
        luaSvc.getMapZoneNames = [this](int continent) -> std::vector<std::string> {
            auto* nav = mapNavigator();
            return nav ? nav->zoneNames(continent) : std::vector<std::string>();
        };
        luaSvc.setMapByIndex = [this](int continent, int zone) -> bool {
            auto* nav = mapNavigator();
            if (!nav) return false;
            nav->setZoom(continent, zone);
            return true;
        };
        luaSvc.getMapContinentIndex = [this]() -> int {
            auto* nav = mapNavigator();
            return nav ? nav->continent() : 0;
        };
        luaSvc.getMapZoneIndex = [this]() -> int {
            auto* nav = mapNavigator();
            return nav ? nav->zone() : 0;
        };
        luaSvc.canZoomMapOut = [this]() -> bool {
            auto* nav = mapNavigator();
            return nav && nav->continent() != rendering::world_map::MapNavigator::kCosmic;
        };
        luaSvc.showPlayerMapZone = [this, r = renderer.get(), gh = gameHandler.get()]() {
            auto* nav = mapNavigator();
            if (!nav || !gh || !r) return;
            const auto& movement = gh->getMovementInfo();
            // Canonical X/Y are the server's exchanged; see mapUVForMapPos.
            nav->setToPosition(gh->getCurrentMapId(), movement.y, movement.x, r->getCurrentZoneId());
        };
        luaSvc.getMapWorldAreaId = [this]() -> uint32_t {
            auto* nav = mapNavigator();
            return nav ? nav->mapAreaId() : 0u;
        };
        luaSvc.setMapWorldAreaId = [this](uint32_t id) {
            if (auto* nav = mapNavigator(); nav && !nav->showMapArea(id))
                LOG_WARNING("SetMapByID(", id, "): no WorldMapArea row with that id");
        };
        luaSvc.getLiveZoneId = [r = renderer.get()]() -> uint32_t {
            return r ? r->getCurrentZoneId() : 0u;
        };
        luaSvc.getLiveAreaId = [r = renderer.get()]() -> uint32_t {
            return r ? r->getCurrentAreaId() : 0u;
        };
        luaSvc.getInteriorZoneName = [r = renderer.get()]() -> std::string {
            return r ? r->getInteriorZoneName() : std::string{};
        };
        luaSvc.getInteriorAreaName = [r = renderer.get()]() -> std::string {
            return r ? r->getInteriorAreaName() : std::string{};
        };
        luaSvc.isOnOutdoorPvpObjective = [r = renderer.get()]() -> bool {
            return r && r->isOnOutdoorPvpObjective();
        };
        luaSvc.isInFlyableArea = [r = renderer.get()]() -> bool {
            return r && r->isInFlyableArea();
        };
        luaSvc.takeScreenshot = [uim = uiManager.get()]() {
            if (uim) uim->getGameScreen().takeScreenshot();
        };
        luaSvc.getBarberStyleInfo = [uim = uiManager.get(), gh = gameHandler.get()](
                int selector, std::string& name, bool& isCurrent) -> bool {
            if (!uim || !gh) return false;
            return uim->getGameScreen().windowManager()
                      .barberStyleInfo(*gh, selector, name, isCurrent);
        };
        luaSvc.setNextBarberStyle = [uim = uiManager.get(), gh = gameHandler.get()](
                int selector, int direction) {
            if (uim && gh) {
                uim->getGameScreen().windowManager().barberCycleStyle(*gh, selector, direction);
            }
        };
        luaSvc.getBarberTotalCost = [uim = uiManager.get(), gh = gameHandler.get()]() -> uint32_t {
            if (!uim || !gh) return 0;
            return uim->getGameScreen().windowManager().barberTotalCostCopper(*gh);
        };
        luaSvc.barberReset = [uim = uiManager.get(), gh = gameHandler.get()]() {
            if (uim && gh) uim->getGameScreen().windowManager().barberResetSelections(*gh);
        };
        luaSvc.barberApply = [uim = uiManager.get(), gh = gameHandler.get()]() {
            if (uim && gh) uim->getGameScreen().windowManager().barberApplySelection(*gh);
        };
        luaSvc.isPlayerIndoors = [r = renderer.get()]() -> bool {
            return r && r->isPlayerIndoorRules();
        };
        luaSvc.getFullscreen = [uim = uiManager.get()]() -> bool {
            return uim ? uim->getGameScreen().getFullscreen() : false;
        };
        luaSvc.setFullscreen = [uim = uiManager.get()](bool on) {
            if (uim) uim->getGameScreen().setFullscreen(on);
        };
        luaSvc.getResolutionIndex = [uim = uiManager.get()]() -> int {
            return uim ? uim->getGameScreen().getResolutionIndex() : 0;
        };
        luaSvc.getAntiAliasingIndex = [uim = uiManager.get()]() -> int {
            return uim ? uim->getGameScreen().getAntiAliasingIndex() : 0;
        };
        luaSvc.setAntiAliasingIndex = [uim = uiManager.get()](int i) {
            if (uim) uim->getGameScreen().setAntiAliasingIndex(i);
        };
        luaSvc.setResolutionIndex = [uim = uiManager.get()](int i) {
            if (uim) uim->getGameScreen().setResolutionIndex(i);
        };
        // Gathered once, on the first ask rather than at startup: it is a walk
        // of the whole manifest, and most sessions never open an icon picker.
        luaSvc.listIconTextures = [am = assetManager.get()]() -> const std::vector<std::string>& {
            static std::vector<std::string> icons;
            static bool built = false;
            if (built) return icons;
            built = true;
            if (!am) return icons;
            // Manifest keys are normalised: lower case, backslashes.
            static const std::string kPrefix = "interface\\icons\\";
            for (const auto& [path, entry] : am->getManifest().getEntries()) {
                (void)entry;
                if (path.compare(0, kPrefix.size(), kPrefix) != 0) continue;
                // SetTexture wants the path without the extension, which is
                // also how every icon is named everywhere else in the
                // interface.
                const size_t dot = path.rfind('.');
                const std::string name = path.substr(
                    kPrefix.size(),
                    dot == std::string::npos ? std::string::npos : dot - kPrefix.size());
                if (!name.empty()) icons.push_back("Interface\\Icons\\" + name);
            }
            // A grid the player scrolls through, so the order has to be stable
            // between one frame and the next - the manifest is a hash map and
            // is not.
            std::sort(icons.begin(), icons.end());
            // 2.4.3 offers 780: the question mark first (index 1, the icon a
            // macro shows its spell's icon through), then every Ability_* and
            // Spell_* icon in name order; no INV_* icons.
            if (game::isActiveExpansion("tbc")) {
                std::vector<std::string> tbc{"Interface\\Icons\\INV_Misc_QuestionMark"};
                for (const auto& icon : icons) {
                    const std::string base = icon.substr(std::string("Interface\\Icons\\").size());
                    if (base.rfind("ability_", 0) == 0 || base.rfind("spell_", 0) == 0) tbc.push_back(icon);
                }
                icons = std::move(tbc);
            }
            LOG_INFO("Icon picker: ", icons.size(), " icons from the manifest");
            return icons;
        };
        luaSvc.listItemIconTextures = [am = assetManager.get(), &listMacro = luaSvc.listIconTextures]() -> const std::vector<std::string>& {
            if (!game::isActiveExpansion("tbc")) return listMacro();
            static std::vector<std::string> itemIcons;
            static bool built = false;
            if (built) return itemIcons;
            built = true;
            if (!am) return itemIcons;
            static const std::string kPrefix = "interface\\icons\\";
            std::vector<std::string> inv;
            for (const auto& [path, entry] : am->getManifest().getEntries()) {
                (void)entry;
                if (path.compare(0, kPrefix.size(), kPrefix) != 0) continue;
                const size_t dot = path.rfind('.');
                const std::string name = path.substr(
                    kPrefix.size(),
                    dot == std::string::npos ? std::string::npos : dot - kPrefix.size());
                if (name.empty() || name == "inv_misc_questionmark") continue;
                if (name.rfind("inv_", 0) == 0) {
                    inv.push_back("Interface\\Icons\\" + name);
                }
            }
            std::sort(inv.begin(), inv.end());
            itemIcons.reserve(1 + inv.size());
            itemIcons.push_back("Interface\\Icons\\INV_Misc_QuestionMark");
            itemIcons.insert(itemIcons.end(), inv.begin(), inv.end());
            LOG_INFO("Item icon picker: ", itemIcons.size(), " icons from the manifest");
            return itemIcons;
        };
        // The widget renderer needs the asset manager for Interface\ art and the
        // device to upload it; both exist by now.
        widgetRenderer_.initialize(assetManager.get(),
                                   window ? window->getVkContext() : nullptr);
        if (addonManager_->initialize(gameHandler.get(), luaSvc)) {
            // FrameXML and the AddOns folder are loose directories on disk, not
            // assets reached through the manifest, and they belong to the
            // installation rather than to whichever expansion happens to supply
            // asset overrides. assetPath is the expansion's directory whenever
            // one carries its own manifest - and an overlay holding models and
            // a DBC has no interface/ at all, so taking it here meant the whole
            // Blizzard interface stopped loading the moment any overlay
            // existed, with one warning to say so.
            //
            // The expansion still wins if it does ship an interface, which is
            // what an expansion-specific FrameXML would be for.
            std::string interfaceRoot = dataPath;
            if (assetPath != dataPath) {
                std::error_code ec;
                for (const char* cased : {"/interface", "/Interface"}) {
                    if (std::filesystem::is_directory(assetPath + cased, ec)) {
                        interfaceRoot = assetPath;
                        break;
                    }
                }
            }
            std::string addonsDir = interfaceRoot + "/interface/AddOns";
            addonManager_->setFrameXmlDir(interfaceRoot + "/interface/FrameXML");
            addonManager_->scanAddons(addonsDir);
            widgetRenderer_.setAddonDirectoryResolver([am = addonManager_.get()](const std::string& lowerName) {
                for (const auto* list : {&am->getAddons(), &am->getLoadOnDemandAddons()})
                    for (const auto& toc : *list) {
                        std::string name = toc.addonName;
                        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (name == lowerName) return toc.basePath;
                    }
                return std::string();
            });
            // Wire Lua errors to UI error display
            addonManager_->getLuaEngine()->setLuaErrorCallback([gh = gameHandler.get()](const std::string& err) {
                // Not addUIError: that reports by firing an event, which runs
                // script, which is how a script error came to report itself.
                if (gh) gh->addScriptError(err);
            });
            // No second announcement of a chat message.
            //
            // This registered a callback that fired CHAT_MSG_* itself, off its
            // own hand-written table of chat types, with two arguments -
            // message and sender. The chat handler already announces every
            // message with the twelve the interface reads, so each line went out
            // twice: once complete, and once so short that
            // ChatFrame_MessageEventHandler raised on strlen(arg4) before it
            // drew anything. That raise is the one that filled the log.
            //
            // The table was the other half of it: fifty chat types have names
            // and this knew thirty-two, so the eighteen it had never heard of -
            // money, experience, honour, reputation, the channel notices -
            // produced no event here at all.
            //
            // What it did better, the channel's index, moved into the handler's
            // own firing.
            // Wire generic game events to addon dispatch
            gameHandler->setAddonEventCallback([this](const std::string& event, const std::vector<std::string>& args) {
                if (addonManager_ && addonsLoaded_) {
                    if (event.starts_with("ZONE_CHANGED")) {
                        LOG_INFO("UI area event ", event, " map=", gameHandler->getCurrentMapId(),
                                 " serverZone=", gameHandler->getWorldStateZoneId(),
                                 " liveZone=", renderer->getCurrentZoneId(),
                                 " liveArea=", renderer->getCurrentAreaId(),
                                 " wmoZone='", renderer->getInteriorZoneName(),
                                 "' wmoArea='", renderer->getInteriorAreaName(), "'");
                    }
                    addonManager_->fireEvent(event, args);
                }
            });
            // How a keybinding reaches the frame that replaced this client's own
            // window. Without it, a key toggled a window nothing draws.
            gameHandler->setInterfaceCommandCallback([this](const std::string& lua) {
                if (addonManager_ && addonsLoaded_) {
                    addonManager_->runInterfaceCommand(lua);
                }
            });
            // The interface's GlobalStrings, which hold the client's own texts
            // (cast failures among them) in the expansion's words.
            gameHandler->setGlobalStringLookup([this](const char* name) {
                if (!addonManager_ || !addonsLoaded_) return std::string{};
                return addonManager_->getLuaEngine()->globalString(name);
            });
            gameHandler->setGlobalStringsReadyLookup([this]() {
                return addonManager_ && addonsLoaded_;
            });
            // The same route, for a question rather than an instruction.
            gameHandler->setInterfaceQueryCallback([this](const std::string& expr) {
                if (!addonManager_ || !addonsLoaded_) return false;
                return addonManager_->interfaceCommandBoolean(expr);
            });
            // Wire spell icon path resolver for Lua API (GetSpellInfo, UnitBuff icon, etc.)
            {
                auto spellIconPaths  = std::make_shared<std::unordered_map<uint32_t, std::string>>();
                auto spellIconIds    = std::make_shared<std::unordered_map<uint32_t, uint32_t>>();
                auto loaded          = std::make_shared<bool>(false);
                auto* am = assetManager.get();
                // Shared, because two resolvers now read these maps and either
                // may be asked first. Left inside the spell resolver, a
                // spellbook tab asking for an icon id before any spell had
                // asked for one would have found the table empty and answered
                // nothing, which is the sort of thing that only shows up when
                // the tabs happen to be built first.
                auto ensureLoaded = std::make_shared<std::function<void()>>(
                    [spellIconPaths, spellIconIds, loaded, am]() {
                    if (!am || !am->isInitialized() || *loaded) return;
                    // Initialised, not merely present: loadDBC answers nullptr
                    // before the assets are up, and latching on that left both
                    // tables empty for the rest of the session.
                    *loaded = true;
                    pipeline::loadSpellIconPaths(am, *spellIconPaths);
                    auto spellDbc = am->loadDBC("Spell.dbc");
                    const auto* spellL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;
                    if (spellDbc && spellDbc->isLoaded()) {
                        uint32_t fieldCount = spellDbc->getFieldCount();
                        uint32_t iconField = 133; // WotLK default
                        uint32_t idField = 0;
                        if (spellL) {
                            try {
                                uint32_t layoutId = (*spellL)["ID"];
                                uint32_t layoutIcon = (*spellL)["IconID"];
                                if (layoutId < fieldCount && layoutIcon < fieldCount) {
                                    iconField = layoutIcon;
                                    idField = layoutId;
                                }
                            } catch (...) {}
                        }
                        for (uint32_t i = 0; i < spellDbc->getRecordCount(); i++) {
                            uint32_t id = spellDbc->getUInt32(i, idField);
                            uint32_t iconId = spellDbc->getUInt32(i, iconField);
                            if (id > 0 && iconId > 0) (*spellIconIds)[id] = iconId;
                        }
                    }
                });

                gameHandler->setSpellIconPathResolver(
                    [spellIconPaths, spellIconIds, ensureLoaded](uint32_t spellId) -> std::string {
                    (*ensureLoaded)();
                    auto iit = spellIconIds->find(spellId);
                    if (iit == spellIconIds->end()) return {};
                    auto pit = spellIconPaths->find(iit->second);
                    if (pit == spellIconPaths->end()) return {};
                    return pit->second;
                });

                // Straight to the artwork, for callers that already hold an
                // icon id rather than a spell - SkillLine.dbc names one for
                // each spellbook tab.
                gameHandler->setIconPathResolver(
                    [spellIconPaths, ensureLoaded](uint32_t iconId) -> std::string {
                    if (iconId == 0) return {};
                    (*ensureLoaded)();
                    auto pit = spellIconPaths->find(iconId);
                    return pit == spellIconPaths->end() ? std::string{} : pit->second;
                });
            }
            // Wire item icon path resolver: displayInfoId -> "Interface\\Icons\\INV_..."
            {
                auto iconNames = std::make_shared<std::unordered_map<uint32_t, std::string>>();
                auto loaded    = std::make_shared<bool>(false);
                auto* am = assetManager.get();
                gameHandler->setItemIconPathResolver([iconNames, loaded, am](uint32_t displayInfoId) -> std::string {
                    if (!am || displayInfoId == 0) return {};
                    if (!*loaded && am->isInitialized()) {
                        // Initialised, not merely present: loadDBC answers
                        // nullptr before the assets are up, and latching on
                        // that left this table empty for the session.
                        *loaded = true;
                        auto dbc = am->loadDBC("ItemDisplayInfo.dbc");
                        const auto* dispL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
                        if (dbc && dbc->isLoaded()) {
                            uint32_t iconField = dispL ? (*dispL)["InventoryIcon"] : 5;
                            for (uint32_t i = 0; i < dbc->getRecordCount(); i++) {
                                uint32_t id = dbc->getUInt32(i, 0); // field 0 = ID
                                std::string name = dbc->getString(i, iconField);
                                if (id > 0 && !name.empty()) (*iconNames)[id] = name;
                            }
                            LOG_INFO("Loaded ", iconNames->size(), " item icon names from ItemDisplayInfo.dbc");
                        }
                    }
                    auto it = iconNames->find(displayInfoId);
                    if (it == iconNames->end()) return {};
                    return "Interface\\Icons\\" + it->second;
                });
            }
            // Wire spell data resolver: spellId -> {castTimeMs, minRange, maxRange}
            {
                auto castTimeMap = std::make_shared<std::unordered_map<uint32_t, uint32_t>>();
                auto rangeMap    = std::make_shared<std::unordered_map<uint32_t, std::pair<float,float>>>();
                // SpellRange.dbc Flags by range index; 2 is a ranged weapon range.
                auto rangeFlagMap = std::make_shared<std::unordered_map<uint32_t, uint32_t>>();
                auto spellCastIdx = std::make_shared<std::unordered_map<uint32_t, uint32_t>>(); // spellId→castTimeIdx
                auto spellRangeIdx = std::make_shared<std::unordered_map<uint32_t, uint32_t>>(); // spellId→rangeIdx
                struct SpellCostEntry { uint32_t manaCost = 0; uint8_t powerType = 0; uint32_t manaCostPct = 0; uint32_t manaPerSecond = 0; };
                auto spellCostMap = std::make_shared<std::unordered_map<uint32_t, SpellCostEntry>>();
                auto loaded = std::make_shared<bool>(false);
                auto* am = assetManager.get();
                gameHandler->setSpellDataResolver([castTimeMap, rangeMap, rangeFlagMap, spellCastIdx, spellRangeIdx, spellCostMap, loaded, am](uint32_t spellId) -> game::GameHandler::SpellDataInfo {
                    if (!am) return {};
                    if (!*loaded && am->isInitialized()) {
                        // Initialised, not merely present: loadDBC answers
                        // nullptr before the assets are up, and latching on
                        // that left this table empty for the session.
                        *loaded = true;
                        // Load SpellCastTimes.dbc
                        auto ctDbc = am->loadDBC("SpellCastTimes.dbc");
                        if (ctDbc && ctDbc->isLoaded()) {
                            for (uint32_t i = 0; i < ctDbc->getRecordCount(); ++i) {
                                uint32_t id = ctDbc->getUInt32(i, 0);
                                int32_t base = static_cast<int32_t>(ctDbc->getUInt32(i, 1));
                                if (id > 0 && base > 0) (*castTimeMap)[id] = static_cast<uint32_t>(base);
                            }
                        }
                        // Load SpellRange.dbc
                        const auto* srL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("SpellRange") : nullptr;
                        uint32_t minRField = srL ? (*srL)["MinRange"] : 1;
                        uint32_t maxRField = srL ? (*srL)["MaxRange"] : 4;
                        const uint32_t flagsRField = srL ? srL->tryField("Flags") : 0xFFFFFFFFu;
                        auto rDbc = am->loadDBC("SpellRange.dbc");
                        if (rDbc && rDbc->isLoaded()) {
                            for (uint32_t i = 0; i < rDbc->getRecordCount(); ++i) {
                                uint32_t id = rDbc->getUInt32(i, 0);
                                float minR = rDbc->getFloat(i, minRField);
                                float maxR = rDbc->getFloat(i, maxRField);
                                if (id > 0) (*rangeMap)[id] = {minR, maxR};
                                if (id > 0 && flagsRField < rDbc->getFieldCount())
                                    (*rangeFlagMap)[id] = rDbc->getUInt32(i, flagsRField);
                            }
                        }
                        // Load Spell.dbc: extract castTimeIndex and rangeIndex per spell
                        auto sDbc = am->loadDBC("Spell.dbc");
                        const auto* spL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;
                        if (sDbc && sDbc->isLoaded()) {
                            uint32_t idF = spL ? (*spL)["ID"] : 0;
                            // From the file's shape - Classic and Turtle named
                            // this 15, which is RequiresSpellFocus and zero for
                            // every spell.
                            uint32_t ctF = pipeline::detectSpellTimingFields(sDbc.get(), spL)
                                               .castingTimeIndex;
                            uint32_t rF  = spL ? (*spL)["RangeIndex"] : 132;
                            uint32_t ptF = UINT32_MAX, mcF = UINT32_MAX, mpF = UINT32_MAX, mpsF = UINT32_MAX;
                            if (spL) {
                                try { ptF = (*spL)["PowerType"]; } catch (...) {}
                                try { mcF = (*spL)["ManaCost"]; } catch (...) {}
                                mpF = spL->tryField("ManaCostPercentage");
                                mpsF = spL->tryField("ManaPerSecond");
                            }
                            uint32_t fc = sDbc->getFieldCount();
                            for (uint32_t i = 0; i < sDbc->getRecordCount(); ++i) {
                                uint32_t id = sDbc->getUInt32(i, idF);
                                if (id == 0) continue;
                                uint32_t ct = sDbc->getUInt32(i, ctF);
                                uint32_t ri = sDbc->getUInt32(i, rF);
                                if (ct > 0) (*spellCastIdx)[id] = ct;
                                if (ri > 0) (*spellRangeIdx)[id] = ri;
                                // Extract power cost
                                uint32_t mc = (mcF < fc) ? sDbc->getUInt32(i, mcF) : 0;
                                uint8_t  pt = (ptF < fc) ? static_cast<uint8_t>(sDbc->getUInt32(i, ptF)) : 0;
                                uint32_t mp = (mpF < fc) ? sDbc->getUInt32(i, mpF) : 0;
                                uint32_t mps = (mpsF < fc) ? sDbc->getUInt32(i, mpsF) : 0;
                                if (mc > 0 || mp > 0 || mps > 0) (*spellCostMap)[id] = {.manaCost = mc, .powerType = pt, .manaCostPct = mp, .manaPerSecond = mps};
                            }
                        }
                        LOG_INFO("SpellDataResolver: loaded ", spellCastIdx->size(), " cast indices, ",
                                 spellRangeIdx->size(), " range indices");
                    }
                    game::GameHandler::SpellDataInfo info;
                    auto ciIt = spellCastIdx->find(spellId);
                    if (ciIt != spellCastIdx->end()) {
                        auto ctIt = castTimeMap->find(ciIt->second);
                        if (ctIt != castTimeMap->end()) info.castTimeMs = ctIt->second;
                    }
                    auto riIt = spellRangeIdx->find(spellId);
                    if (riIt != spellRangeIdx->end()) {
                        auto rIt = rangeMap->find(riIt->second);
                        if (rIt != rangeMap->end()) {
                            info.minRange = rIt->second.first;
                            info.maxRange = rIt->second.second;
                        }
                        if (const auto fIt = rangeFlagMap->find(riIt->second); fIt != rangeFlagMap->end())
                            info.rangeFlags = fIt->second;
                    }
                    auto mcIt = spellCostMap->find(spellId);
                    if (mcIt != spellCostMap->end()) {
                        info.manaCost = mcIt->second.manaCost;
                        info.powerType = mcIt->second.powerType;
                        info.manaCostPct = mcIt->second.manaCostPct;
                        info.manaPerSecond = mcIt->second.manaPerSecond;
                    }
                    return info;
                });
            }
            // Wire random property/suffix name resolver for item display
            {
                auto propNames   = std::make_shared<std::unordered_map<int32_t, std::string>>();
                auto propLoaded  = std::make_shared<bool>(false);
                auto* amPtr = assetManager.get();
                gameHandler->setRandomPropertyNameResolver([propNames, propLoaded, amPtr](int32_t id) -> std::string {
                    if (!amPtr || id == 0) return {};
                    // Initialised, not merely present: loadDBC answers nullptr
                    // before the assets are up, and latching on that left the
                    // suffix names empty for the rest of the session.
                    if (!*propLoaded && amPtr->isInitialized()) {
                        *propLoaded = true;
                        // Both DBCs carry the display name ("of the Bear" / "of Strength") as
                        // the first string column, field 1, across classic/tbc/wotlk/turtle.
                        constexpr uint32_t kNameField = 1;
                        // ItemRandomProperties.dbc: ID=0, Name=1 (positive IDs)
                        if (auto dbc = amPtr->loadDBC("ItemRandomProperties.dbc"); dbc && dbc->isLoaded()) {
                            for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                                int32_t rid = static_cast<int32_t>(dbc->getUInt32(r, 0));
                                std::string name = dbc->getString(r, kNameField);
                                if (!name.empty() && rid > 0) (*propNames)[rid] = name;
                            }
                        }
                        // ItemRandomSuffix.dbc: ID=0, Name=1 - keyed as negative IDs
                        if (auto dbc = amPtr->loadDBC("ItemRandomSuffix.dbc"); dbc && dbc->isLoaded()) {
                            for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                                int32_t rid = static_cast<int32_t>(dbc->getUInt32(r, 0));
                                std::string name = dbc->getString(r, kNameField);
                                if (!name.empty() && rid > 0) (*propNames)[-rid] = name;
                            }
                        }
                    }
                    auto it = propNames->find(id);
                    return (it != propNames->end()) ? it->second : std::string{};
                });
            }
            // Wire random-suffix/property stat resolver. Reproduces the server's roll from the
            // same DBCs: a suffix (negative id) scales each SpellItemEnchantment STAT amount by
            // AllocationPct*suffixFactor/10000; a property (positive id) uses the enchant's fixed
            // amount. Caches all three tables on first use.
            {
                struct EnchEffect { uint32_t type; uint32_t arg; int32_t minAmount; };
                auto suffixMap = std::make_shared<std::unordered_map<int32_t, std::vector<std::pair<uint32_t,uint32_t>>>>();
                auto propMap   = std::make_shared<std::unordered_map<int32_t, std::vector<uint32_t>>>();
                auto enchMap   = std::make_shared<std::unordered_map<uint32_t, std::vector<EnchEffect>>>();
                auto loaded    = std::make_shared<bool>(false);
                auto* amPtr = assetManager.get();
                gameHandler->setRandomStatResolver(
                    [suffixMap, propMap, enchMap, loaded, amPtr](int32_t id, uint32_t suffixFactor)
                        -> std::vector<game::GameHandler::RandomStatBonus> {
                    std::vector<game::GameHandler::RandomStatBonus> out;
                    if (!amPtr || id == 0) return out;
                    if (!*loaded && amPtr->isInitialized()) {
                        // Initialised, not merely present: loadDBC answers
                        // nullptr before the assets are up, and latching on
                        // that left this table empty for the session.
                        *loaded = true;
                        // SpellItemEnchantment: enchId -> up to 3 (type, statArg, minAmount).
                        // Arg (stat type) is the 3 fields before Name; the effect-type array
                        // precedes the amount block(s) - 2 blocks (Min+Max) on TBC/WotLK, 1 on Vanilla.
                        if (auto dbc = amPtr->loadDBC("SpellItemEnchantment.dbc"); dbc && dbc->isLoaded()) {
                            const auto* sieL = pipeline::getActiveDBCLayout()
                                ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
                            const uint32_t fc = dbc->getFieldCount();
                            const uint32_t nameF = pipeline::detectEnchantmentNameField(dbc.get(), sieL);
                            if (nameF >= 12 && nameF < fc) {
                                const uint32_t argBase = nameF - 3;
                                const bool singleAmount = fc < 34;  // Vanilla/Turtle: no separate Max array
                                const uint32_t effBase = argBase - (singleAmount ? 6u : 9u);
                                const uint32_t minBase = effBase + 3u;
                                for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                                    uint32_t enchId = dbc->getUInt32(r, 0);
                                    if (enchId == 0) continue;
                                    std::vector<EnchEffect> effs;
                                    for (uint32_t s = 0; s < 3; ++s) {
                                        uint32_t type = dbc->getUInt32(r, effBase + s);
                                        if (type == 0) continue;
                                        effs.push_back({.type = type,
                                                        .arg = dbc->getUInt32(r, argBase + s),
                                                        .minAmount = dbc->getInt32(r, minBase + s)});
                                    }
                                    if (!effs.empty()) (*enchMap)[enchId] = std::move(effs);
                                }
                            }
                        }
                        // ItemRandomSuffix: enchant array at field 19, AllocationPct follows; N=(fc-19)/2.
                        if (auto dbc = amPtr->loadDBC("ItemRandomSuffix.dbc"); dbc && dbc->isLoaded()) {
                            const uint32_t fc = dbc->getFieldCount();
                            if (fc > 21 && (fc - 19u) % 2u == 0u) {
                                const uint32_t n = (fc - 19u) / 2u;
                                for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                                    int32_t sid = static_cast<int32_t>(dbc->getUInt32(r, 0));
                                    if (sid <= 0) continue;
                                    std::vector<std::pair<uint32_t,uint32_t>> ens;
                                    for (uint32_t k = 0; k < n; ++k) {
                                        uint32_t ench = dbc->getUInt32(r, 19u + k);
                                        uint32_t pct  = dbc->getUInt32(r, 19u + n + k);
                                        if (ench != 0) ens.emplace_back(ench, pct);
                                    }
                                    if (!ens.empty()) (*suffixMap)[sid] = std::move(ens);
                                }
                            }
                        }
                        // ItemRandomProperties: up to 5 enchant ids at fields 2..6 (fixed amount).
                        if (auto dbc = amPtr->loadDBC("ItemRandomProperties.dbc"); dbc && dbc->isLoaded()) {
                            if (dbc->getFieldCount() > 6) {
                                for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                                    int32_t pid = static_cast<int32_t>(dbc->getUInt32(r, 0));
                                    if (pid <= 0) continue;
                                    std::vector<uint32_t> ens;
                                    for (uint32_t k = 2; k <= 6; ++k) {
                                        uint32_t ench = dbc->getUInt32(r, k);
                                        if (ench != 0) ens.push_back(ench);
                                    }
                                    if (!ens.empty()) (*propMap)[pid] = std::move(ens);
                                }
                            }
                        }
                    }
                    auto addEnchant = [&](uint32_t enchId, int32_t computedAmount, bool useComputed) {
                        auto eit = enchMap->find(enchId);
                        if (eit == enchMap->end()) return;
                        for (const auto& e : eit->second) {
                            if (e.type != 5) continue;  // ITEM_ENCHANTMENT_TYPE_STAT only
                            int32_t amount = (useComputed && e.minAmount == 0) ? computedAmount : e.minAmount;
                            if (amount != 0) out.push_back({e.arg, amount});
                        }
                    };
                    if (id < 0) {
                        auto sit = suffixMap->find(-id);
                        if (sit != suffixMap->end())
                            for (const auto& [ench, pct] : sit->second) {
                                int32_t amount = static_cast<int32_t>(
                                    (static_cast<int64_t>(pct) * suffixFactor) / 10000);
                                addEnchant(ench, amount, true);
                            }
                    } else {
                        auto pit = propMap->find(id);
                        if (pit != propMap->end())
                            for (uint32_t ench : pit->second) addEnchant(ench, 0, false);
                    }
                    return out;
                });
            }
            LOG_INFO("Addon system initialized, found ", addonManager_->getAddons().size(), " addon(s)");
        } else {
            LOG_WARNING("Failed to initialize addon system");
            addonManager_.reset();
        }

        // Initialize world loader (handles terrain streaming, world preload, map transitions)
        worldLoader_ = std::make_unique<WorldLoader>(
            *this, renderer.get(), assetManager.get(), gameHandler.get(),
            entitySpawner_.get(), appearanceComposer_.get(), window.get(),
            world.get(), addonManager_.get());

        // Re-wire UIServices now that all services (addonManager_, worldLoader_) are available
        if (uiManager) {
            ui::UIServices uiServices;
            uiServices.window = window.get();
            uiServices.renderer = renderer.get();
            uiServices.assetManager = assetManager.get();
            uiServices.gameHandler = gameHandler.get();
            uiServices.expansionRegistry = expansionRegistry_.get();
            uiServices.addonManager = addonManager_.get();
            uiServices.audioCoordinator = audioCoordinator_.get();
            uiServices.entitySpawner = entitySpawner_.get();
            uiServices.appearanceComposer = appearanceComposer_.get();
            uiServices.worldLoader = worldLoader_.get();
            uiServices.requestReloadUI = [this]() { reloadUiPending_ = true; };
            uiManager->setServices(uiServices);
        }

        // Start background preload for last-played character's world.
        // Warms the file cache so terrain tile loading is faster at Enter World.
        {
            auto lastWorld = worldLoader_->loadLastWorldInfo();
            if (lastWorld.valid) {
                worldLoader_->startWorldPreload(lastWorld.mapId, lastWorld.mapName, lastWorld.x, lastWorld.y);
            }
        }

    } else {
        LOG_WARNING("Failed to initialize asset manager - asset loading will be unavailable");
        LOG_WARNING("Set WOW_DATA_PATH environment variable to your WoW Data directory");
    }

    // If the archives never opened, the fonts were not tried at all. Loose
    // files are still worth a look, and this is still before the first frame.
    if (uiManager) {
        uiManager->loadInterfaceFont(assetPath, nullptr);
        uiManager->loadInterfaceFont(dataPath, nullptr);
    }

    // Set up UI callbacks
    setupUICallbacks();

    LOG_INFO("Application initialized successfully");
    running = true;
    return true;
}

void Application::run() {
    ZoneScopedN("Application::run");
    LOG_INFO("Starting main loop");

    // Do not pin the main thread. The shared render pool is created lazily
    // from this thread, and OS threads inherit their creator's affinity mask
    // on Linux. Pinning here silently confined every later render worker to
    // CPU 0 and defeated all command-recording parallelism.

    drawSchedule_ = core::DrawSchedule(core::DrawSchedule::everyFromEnvironment(std::getenv("WOWEE_DRAW_EVERY")));
    if (drawSchedule_.every() != 1) {
        LOG_WARNING("Draw schedule: one tick in ", drawSchedule_.every(),
                    " is drawn while in the world (WOWEE_DRAW_EVERY)");
    }
    agentLink_ = AgentLink::fromEnvironment();
    if (renderer) renderer->setAgentLink(agentLink_.get());

    frameProfileEnabled_ = core::envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    core::frameStageNotes().detailEnabled = frameProfileEnabled_;
    if (frameProfileEnabled_) {
        LOG_WARNING("Frame timing profile enabled (WOWEE_FRAME_PROFILE=1) - "
                    "the per-stage breakdown will be reported at warning");
    }

    // Integer nanoseconds off a monotonic clock, and the finest sleep the
    // platform will give for as long as the loop runs. See frame_pacer.hpp
    // for what each was costing at high refresh rates.
    FramePacer pacer;
    const SleepPrecisionScope sleepPrecision;
    beatWatchdog();
    std::atomic<int64_t>& watchdogHeartbeatMs = watchdogHeartbeatMs_;
    // Signal flag: watchdog sets this when a stall is detected, main loop
    // handles the actual SDL calls. SDL2 video functions must only be called
    // from the main thread (the one that called SDL_Init); calling them from
    // a background thread is UB on macOS (Cocoa) and unsafe on other platforms.
    std::atomic<bool> watchdogRequestRelease{false};
    // std::jthread would express this, but libc++ on the macOS CI image has no
    // <stop_token>, so the flag and the thread stay separate and a guard does
    // what jthread's destructor would: stop and join on every exit from this
    // scope, including an exception. That replaces a try/catch whose only job
    // was to run the same three lines before rethrowing, plus a second copy of
    // them after the loop.
    std::atomic<bool> watchdogRunning{true};
    std::thread watchdogThread([&watchdogRunning, &watchdogHeartbeatMs, &watchdogRequestRelease]() {
        bool signalledForCurrentStall = false;
        while (watchdogRunning.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const int64_t lastBeatMs = watchdogHeartbeatMs.load(std::memory_order_acquire);
            const int64_t stallMs = nowMs - lastBeatMs;

            if (stallMs > 1500) {
                if (!signalledForCurrentStall) {
                    watchdogRequestRelease.store(true, std::memory_order_release);
                    LOG_WARNING("Main-loop stall detected (", stallMs,
                                "ms) - requesting mouse capture release");
                    signalledForCurrentStall = true;
                }
            } else {
                signalledForCurrentStall = false;
            }
        }
    });

    // Stops and joins on the way out of this scope, however that happens.
    struct WatchdogStop {
        std::atomic<bool>& running;
        std::thread& thread;
        ~WatchdogStop() {
            running.store(false, std::memory_order_release);
            if (thread.joinable()) thread.join();
        }
    } watchdogStop{watchdogRunning, watchdogThread};

    // Mouse events carry no modifier mask. Track the queue position rather
    // than asking SDL for the final state after it has pumped all events.
    SDL_Keymod queuedModifiers = core::inputstate::mods();
    // background, minimised, cap, sleep: logged when any of them changes.
    std::array<int, 4> lastPacing{-1, -1, -1, -1};
    auto& sessionReplay = SessionReplay::instance();
    sessionReplay.configureFromEnv();
    replayViewer_ = sessionReplay.replaying() && core::envFlagEnabled("WOWEE_REPLAY_VIEWER");
    int replaySettledFrames = 0;  // frames in a row with nothing loading, at the start of a replayed window
    std::optional<SessionReplay::Pose> replayWindowPose;   // placed; the window's first frame is still to come
    while (running && !window->shouldClose()) {
        const auto frameStart = std::chrono::steady_clock::now();
        if (sessionReplay.replaying() && !sessionReplay.started() && state == AppState::AUTHENTICATION) {
            // A replay begins where its recording did: at the world connect, with nothing behind the socket.
            const auto& info = sessionReplay.connectInfo();
            const auto* profile = expansionRegistry_ ? expansionRegistry_->getActive() : nullptr;
            if (!profile || profile->id != info.expansion) {
                throw std::runtime_error("Session replay: recorded with expansion '" + info.expansion + "', this client runs '" +
                                         (profile ? profile->id : std::string("none")) + "'");
            }
            if (!gameHandler->connect("session-replay", 0, std::vector<uint8_t>(40, 0), info.account, info.build, info.realmId)) {
                throw std::runtime_error("Session replay: the game handler refused the replayed world connect");
            }
            sessionReplay.beginReplay();
            // Input means what it meant in the session only in the same setup.
            if (info.setup.empty()) {
                LOG_WARNING("Session replay: the recording carries no setup (made by a client before the header had it); whether "
                            "this client's window, addons and configuration are the session's is unknown");
            } else {
                const auto differences = sessionSetupDifferences(info.setup, sessionSetup());
                for (const std::string& difference : differences) LOG_WARNING("Session replay: setup differs: ", difference);
                LOG_INFO("Session replay: setup compared with the recording's, ", differences.size(), " differences");
            }
            setState(AppState::CHARACTER_SELECTION);
        }
        // The iteration cut into consecutive parts, each noted under
        // "loop/...": together they are the whole frame, so the report can
        // say how much of it lies outside update() and render(), and how
        // much of those two lies outside the stages they time themselves.
        auto lapStart = frameStart;
        const auto lap = [&lapStart](const char* stage) {
            const auto now = std::chrono::steady_clock::now();
            core::noteFrameStage(stage, std::chrono::duration<double, std::milli>(now - lapStart).count());
            lapStart = now;
        };
        beatWatchdog();
        // What a burst of warnings left in the buffer. A warning no longer
        // writes itself to disk one line at a time - see Logger::flushIfStale -
        // so this is what keeps the tail of one from sitting there.
        Logger::getInstance().flushIfStale();

        // Handle watchdog mouse-release request on the main thread where
        // SDL video calls are safe (required by SDL2 threading model).
        // A client stepped by a program stands between steps for as long as the program takes: that is no stall, and
        // releasing the pointer capture would end a mouse-look drag the program holds.
        if (watchdogRequestRelease.exchange(false, std::memory_order_acq_rel) && !(agentLink_ && agentLink_->stepMode())) {
            // SDL3 captures per window rather than globally. The focused window is the one the player is pointing at, and relative mode means nothing for any other - so that is the one to ask.
            SDL_SetWindowRelativeMouseMode(SDL_GetKeyboardFocus(), false);
            SDL_ShowCursor();
            if (window && window->getSDLWindow()) {
                SDL_SetWindowMouseGrab(window->getSDLWindow(), false);
            }
            if (renderer && renderer->getCameraController()) {
                renderer->getCameraController()->releaseMouseCapture();
            }
            LOG_WARNING("Watchdog: force-released mouse capture on main thread");
        }

        // Hold the frame to the cap, if one is set.
        //
        // Before the delta time is taken, so the wait is part of the frame
        // it paces rather than a stall the next one has to absorb. Sleep
        // granularity is a millisecond or so, which is close enough for a
        // cap and far cheaper than spinning.
        //
        // Two caps: this client's own frame limit setting, and the original's
        // maxFPS/maxFPSBk applied the way build 8606 applies them. The
        // stricter one wins.
        //
        // A replay has its own pace: the recorded length of each tick in its
        // window, none before it (see the end of this loop). This client's
        // caps would stretch both. A stepped tick has the pace of whoever steps it.
        if (agentLink_) agentLink_->beginFrame();
        const uint32_t agentStepMs = (agentLink_ && agentLink_->stepMode()) ? agentLink_->waitForStepMs() : 0U;
        // A stepped tick draws its picture when the step command asks for one (core/draw_schedule.hpp).
        if (agentStepMs > 0U) drawSchedule_.request(agentLink_->stepShouldRender());

        if (window && agentStepMs == 0U && !(sessionReplay.replaying() && sessionReplay.started())) {
            SDL_Window* sdlWindow = window->getSDLWindow();
            const bool minimised =
                sdlWindow && (SDL_GetWindowFlags(sdlWindow) & SDL_WINDOW_MINIMIZED) != 0;
            // Behind another program means no window of this client has the
            // keyboard; the map window having it is still this client in front.
            const bool background = SDL_GetKeyboardFocus() == nullptr;
            const FrameLimit limit = nativeFrameLimit(window->maxFpsCVar(), window->maxFpsBkCVar(),
                                                      background, minimised);
            const int cap = stricterFrameCap(window->frameCap(), limit.fps);
            const std::array<int, 4> pacing{background, minimised, cap, limit.sleepMs};
            if (pacing != lastPacing) {
                LOG_INFO("Frame pacing: ", background ? "background" : "foreground",
                         minimised ? ", minimised" : "", ", cap ", cap,
                         " fps, sleep ", limit.sleepMs, " ms (maxFPS=", window->maxFpsCVar(),
                         " maxFPSBk=", window->maxFpsBkCVar(), " frame limit setting=",
                         window->frameCap(), ")");
                lastPacing = pacing;
            }
            if (limit.sleepMs > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(limit.sleepMs));
            }
            pacer.waitForCap(cap);
        }
        lap("loop/cap wait");

        // Delta, and the start of the frame the cap above will pace. Taken
        // together from one clock reading so the two cannot disagree about
        // where the frame began.
        // A replay runs on the recorded deltas; a recording keeps the one this frame runs on.
        sessionReplay.setWaitingForWorld(sessionReplay.fastForwarding() && worldLoader_ && worldLoader_->isLoadingWorld());
        sessionReplay.setMergingFrames(state == AppState::IN_GAME && gameHandler && gameHandler->isInWorld());
        const std::int64_t pacedNs = pacer.tickNs();
        const std::int64_t deltaNs = sessionReplay.beginFrame(
            agentStepMs > 0U ? static_cast<std::int64_t>(agentStepMs) * 1'000'000LL : pacedNs);
        // Movement integrates in bounded collision substeps. Preserve elapsed
        // time here so low rendering rates do not slow movement relative to
        // the server clock.
        const float deltaTime = agentStepMs > 0U && !sessionReplay.replaying()
            ? static_cast<float>(agentStepMs) * 0.001f
            : FramePacer::toSeconds(deltaNs, std::numeric_limits<float>::max());
        // The instant this frame's physics integrates up to; movement packets
        // are stamped with it (MovementHandler::beginFrame).
        if (gameHandler && gameHandler->getMovementHandler()) {
            auto* mh = gameHandler->getMovementHandler();
            mh->setStepClockMode(agentStepMs > 0U);
            if (agentStepMs > 0U) mh->advanceStepClockMs(agentStepMs);
            mh->beginFrame();
        }

        if (renderer && renderer->getCameraController() && ImGui::GetIO().WantCaptureMouse) {
            renderer->getCameraController()->releaseMouseCapture();
        }

        // Poll events
        //
        // Cleared here rather than after the draw, because the flag only
        // ever describes the iteration it was set in: the pump sets it and
        // the draw, further down this same iteration, is the only reader.
        ui::clearInterfaceConsumedKeys();
        ui::KeybindingManager::getInstance().beginInputFrame();
        ui::ageChatSlashEcho();

        // Text input is up only while something is actually typing, and is
        // always started with the platform's typing assists off
        // (core/text_input.hpp): SDL's plain start defaults to autocorrect on
        // and sentence capitalization, and iPadOS autocorrect rewrites what
        // the player types in chat.
        //
        // SDL2 delivered SDL_TEXTINPUT from the start and nothing had to ask.
        // SDL3 does not - and ImGui's backend calls SDL_StopTextInput every
        // time one of *its* fields loses focus - so after the migration a chat
        // box opened on slash and then took nothing: the slash is inserted by
        // the code that opens the box, and not one character after it arrived.
        // Asserted per frame rather than on a focus change because the backend
        // can turn it off again at any point.
        //
        // Stopping is the other half, and until now nothing stopped it: only
        // an ImGui field losing focus did. Once a Lua edit box had taken the
        // keyboard it never gave it back, so UIKit's hidden text field stayed
        // first responder for the rest of the session - which is what raises
        // the accented-letter popup when a movement key is held down.
#if defined(WOWEE_IOS)
        // On iPadOS the software keyboard's autocorrect/autocapitalise would
        // mangle chat and the on-screen numeric fields, and the keyboard must
        // stay down only while something actually types. Desktop/Android/macOS
        // keep the original edit-box-only behaviour in the #else below - the
        // no-assist properties call is also a newer SDL 3 API than those
        // platforms are required to provide.
        if (window && addonManager_ && addonsLoaded_) {
            if (auto* engine = addonManager_->getLuaEngine()) {
                if (SDL_Window* sdlWindow = window->getSDLWindow(); sdlWindow) {
                    const bool wanted = engine->editBoxHasFocus()
                                     || ImGui::GetIO().WantTextInput
                                     || engine->keyboardFrameWantsText();
                    const SDL_PropertiesID props = wowee::core::textInputNoAssistProperties();
                    if (!SDL_TextInputActive(sdlWindow)) {
                        textInputNoAssistApplied_ = false;
                        if (wanted) {
                            SDL_StartTextInputWithProperties(sdlWindow, props);
                            textInputNoAssistApplied_ = true;
                        }
                    } else if (!wanted) {
                        SDL_StopTextInput(sdlWindow);
                        textInputNoAssistApplied_ = false;
                    } else if (!textInputNoAssistApplied_) {
                        SDL_StartTextInputWithProperties(sdlWindow, props);
                        textInputNoAssistApplied_ = true;
                    }
                }
            }
        }
#else
        if (window && addonManager_ && addonsLoaded_) {
            if (auto* engine = addonManager_->getLuaEngine();
                engine && engine->editBoxHasFocus()) {
                if (SDL_Window* sdlWindow = window->getSDLWindow();
                    sdlWindow && !SDL_TextInputActive(sdlWindow)) {
                    SDL_StartTextInput(sdlWindow);
                }
            }
        }
#endif

        SDL_Event event;
        const SDL_WindowID mainWindowId = SDL_GetWindowID(window->getSDLWindow());
        // SDL's queue while playing (and recording); the recorded events during a replay, where of the live queue
        // only a request to close gets through.
        const auto pollEvent = [&](SDL_Event* out) {
            if (sessionReplay.replaying() && sessionReplay.started()) {
                SDL_Event live;
                while (SDL_PollEvent(&live)) {
                    if (live.type == SDL_EVENT_QUIT || live.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                        *out = live;
                        return true;
                    }
                    // The person watching steers the replay with the live keyboard; nothing else live gets through.
                    if (replayViewer_ && live.type == SDL_EVENT_KEY_DOWN && !live.key.repeat) {
                        replayViewerKey(live.key.scancode, (live.key.mod & SDL_KMOD_SHIFT) != 0);
                    }
                }
                return sessionReplay.nextEvent(out, mainWindowId);
            }
            if (!SDL_PollEvent(out)) return false;
            sessionReplay.recordEvent(*out, mainWindowId);
            return true;
        };
        while (pollEvent(&event)) {
            if (agentLink_) agentLink_->noteEvent(event);
            if (core::envFlagEnabled("WOWEE_INPUT_TRACE") &&
                (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP || event.type == SDL_EVENT_MOUSE_MOTION)) {
                float mx = 0, my = 0;
                const auto buttons = core::inputstate::mouse(&mx, &my);
                LOG_INFO("INPUT_TRACE type=", event.type, " sample=", mx, ",", my, " buttons=", buttons,
                         " event=", event.type == SDL_EVENT_MOUSE_MOTION ? event.motion.x : event.button.x,
                         ",", event.type == SDL_EVENT_MOUSE_MOTION ? event.motion.y : event.button.y,
                         " rel=", event.type == SDL_EVENT_MOUSE_MOTION ? event.motion.xrel : 0,
                         ",", event.type == SDL_EVENT_MOUSE_MOTION ? event.motion.yrel : 0,
                         " mode=", SDL_GetWindowRelativeMouseMode(window->getSDLWindow()));
            }
            // Sound in Background. Off in the real client and off here: losing
            // focus silences the client rather than playing on behind whatever
            // the player switched to. Read at the moment focus changes, so
            // clearing the box takes effect on the next alt-tab and not the
            // next restart.
            //
            // Whether any of this client's windows has the keyboard, not
            // whether this one does: clicking the map window takes focus from
            // the game's, and that is not switching away from the game. Ahead
            // of the map window's dispatch below, which keeps its events.
            if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST ||
                event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
                const bool focused = SDL_GetKeyboardFocus() != nullptr ||
                                     event.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
                const bool playInBackground =
                    addons::storedCVarValue("Sound_EnableSoundWhenGameIsInBG", "0") != "0";
                audio::AudioEngine::instance().setSuspended(!focused && !playInBackground);
            }

            // The map window's own events stop here. A click on the map is not
            // a click on the world behind the game's window, and neither the
            // interface nor the camera may act on it.
            // The map forwards keyboard input but consumes its window events.
            // Observe focus first so forwarded keys can resume after a map focus gain.
            const bool focusEvent = event.type == SDL_EVENT_WINDOW_FOCUS_LOST ||
                                    event.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
            if (focusEvent) ui::KeybindingManager::getInstance().processInputEvent(event);
            if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP)
                queuedModifiers = event.key.mod;
            if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
                queuedModifiers = SDL_KMOD_NONE;
                if (addonManager_ && addonManager_->getLuaEngine())
                    addonManager_->getLuaEngine()->releaseInput();
                ui::gamepadControls().reset();
                if (renderer && renderer->getCameraController())
                    renderer->getCameraController()->releaseMouseCapture();
            }
            if (mapWindow_ && mapWindow_->handleEvent(event)) continue;

            // A right-click with something on the cursor puts it back and does
            // nothing else. Build 8606, anywhere - the world, a unit, a frame,
            // an action button, a bag slot: the press empties the cursor (an
            // item to its bag with ITEM_LOCK_CHANGED, money to the purse, an
            // action dropped) and no interface script, binding, interaction or
            // mouse-look sees it. Taken here, ahead of every reader, and its
            // release with it, so nothing sees half a click.
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                event.button.button == SDL_BUTTON_RIGHT && state == AppState::IN_GAME &&
                addonManager_ && addonManager_->getLuaEngine() &&
                addonManager_->getLuaEngine()->getState() &&
                addons::returnHeldCursor(addonManager_->getLuaEngine()->getState())) {
                rightPressReturnedCursor_ = true;
                continue;
            }
            if (event.type == SDL_EVENT_MOUSE_BUTTON_UP &&
                event.button.button == SDL_BUTTON_RIGHT && rightPressReturnedCursor_) {
                rightPressReturnedCursor_ = false;
                continue;
            }
            Input::getInstance().processEvent(event);

            // Submit native edges only after the UI has had first refusal,
            // including branches that leave this iteration with continue.
            struct NativeInputEvent {
                const SDL_Event& event;
                bool focus;
                ~NativeInputEvent() {
                    if (!focus) ui::KeybindingManager::getInstance().processInputEvent(event);
                }
            } nativeInputEvent{event, focusEvent};

            // Connected and disconnected, which is all the pad needs from the
            // queue - its sticks and buttons are sampled once a frame rather
            // than accumulated out of events.
            core::gamepad().handleEvent(event);
#if defined(__ANDROID__) || defined(WOWEE_IOS)
            // The stick and the pinch read the finger events SDL sends
            // alongside the mouse ones. They claim nothing else: every panel,
            // slider and action button keeps working through the mouse SDL
            // already makes of the first finger.
            {
                int tw = 0, th = 0;
                if (window) SDL_GetWindowSize(window->getSDLWindow(), &tw, &th);
                SDL_Rect safe{};
                if (window && SDL_GetWindowSafeArea(window->getSDLWindow(), &safe)) {
                    ui::touchControls().setSafeArea(safe);
                }
                // On iOS with a mouse/trackpad attached the touch overlay is
                // hidden and the client behaves like the desktop build; do not
                // consume finger events for the stick. Android always claims
                // them, as it always did.
#if defined(WOWEE_IOS)
                if (!SDL_HasMouse()) ui::touchControls().handleEvent(event, tw, th);
#else
                ui::touchControls().handleEvent(event, tw, th);
#endif
            }

            // A fold, a rotation or a move to another display changes what the
            // window is and how dense it is. The swapchain follows the pixel
            // size, the interface follows the density, and a finger held
            // through it is no longer where it was.
            if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED ||
                event.type == SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED ||
                event.type == SDL_EVENT_WINDOW_SAFE_AREA_CHANGED ||
                event.type == SDL_EVENT_WINDOW_RESIZED) {
                if (window && window->getVkContext() &&
                    event.type != SDL_EVENT_WINDOW_SAFE_AREA_CHANGED) {
                    window->getVkContext()->markSwapchainDirty();
                }
                if (uiManager) uiManager->refreshInterfaceScale();
                ui::touchControls().displayChanged();
            }

            // The activity going to the background takes the native window with
            // it, and the Vulkan surface and swapchain built on it die at the
            // same moment. Drawing to them afterwards is what left the client on
            // a black screen it never came back from. SDL sends these on the
            // same thread as the loop, so the teardown happens before the
            // window is gone rather than after.
            if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
                if (window && window->getVkContext()) {
                    window->getVkContext()->releaseSurface();
                }
            } else if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND) {
                if (window && window->getVkContext()) {
                    // Pixels: a surface is built at the drawable size, which
                    // is not the window size on a high density display.
                    int w = 0, h = 0;
                    SDL_GetWindowSizeInPixels(window->getSDLWindow(), &w, &h);
                    if (!window->getVkContext()->restoreSurface(
                            window->getSDLWindow(), w, h)) {
                        LOG_ERROR("Resuming without a surface; the client cannot draw");
                    }
                }
            }
#endif
            // Pass event to UI manager first
            if (uiManager) {
                uiManager->processEvent(event);
            }

            // Mouse bindings use the same command lookup as keyboard bindings.
            // Releases still reach scripts after the pointer enters a UI frame.
            bool pointerBindingTaken = false;
            if (addonManager_ && addonManager_->getLuaEngine() &&
                ((state == AppState::IN_GAME && event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) ||
                 event.type == SDL_EVENT_MOUSE_BUTTON_UP)) {
                const bool down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                addonManager_->getLuaEngine()->noteMouseModifiers(event.button.button, queuedModifiers);
                if (!down || (!ImGui::GetIO().WantCaptureMouse && !ui::frameXmlOwnsMouse())) {
                    const auto mods = queuedModifiers;
                    pointerBindingTaken = addonManager_->getLuaEngine()->dispatchBindingInput(
                        ui::KeybindingManager::mouseButtonNameFromSDL(event.button.button),
                        (mods & SDL_KMOD_SHIFT) != 0, (mods & SDL_KMOD_CTRL) != 0,
                        (mods & SDL_KMOD_ALT) != 0, down);
                }
            }

            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                (pointerBindingTaken || ImGui::GetIO().WantCaptureMouse || ui::frameXmlOwnsMouse()))
                ui::noteInterfaceConsumedKey(ui::KeybindingManager::keyFromName(
                    ui::KeybindingManager::mouseButtonNameFromSDL(event.button.button)));

            // Always deliver camera releases, even if capture/script ownership changed.
            if (renderer && renderer->getCameraController() &&
                (event.type == SDL_EVENT_MOUSE_BUTTON_UP ||
                 (!ImGui::GetIO().WantCaptureMouse && !pointerBindingTaken))) {
                if (event.type == SDL_EVENT_MOUSE_MOTION) {
                    renderer->getCameraController()->processMouseMotion(event.motion);
                }
                else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                    renderer->getCameraController()->processMouseButton(event.button);
                }
                else if (event.type == SDL_EVENT_MOUSE_WHEEL) {
                    // The interface gets first refusal, and only where a
                    // frame under the cursor asked for the wheel. Zooming
                    // the camera while scrolling a quest log is what
                    // happens without the check, and a frame that did not
                    // ask must not swallow it either.
                    bool takenByUi = false;
                    if (addonManager_ && addonManager_->getLuaEngine()) {
                        // ImGui's cursor, not SDL's, because that is what
                        // the rest of the widget dispatch is fed and the
                        // two need not agree on a scaled display. Flipped
                        // to bottom-origin for the same reason the button
                        // dispatch is: the tree measures upward.
                        const ImGuiIO& mio = ImGui::GetIO();
                        takenByUi = addonManager_->getLuaEngine()->dispatchMouseWheel(
                            mio.MousePos.x, mio.DisplaySize.y - mio.MousePos.y,
                            wheelClicks(event.wheel.y, event.wheel.timestamp), queuedModifiers);
                    }
                    if (!takenByUi) {
                        const auto mods = queuedModifiers;
                        const bool shift = (mods & SDL_KMOD_SHIFT) != 0;
                        const bool ctrl = (mods & SDL_KMOD_CTRL) != 0;
                        const bool alt = (mods & SDL_KMOD_ALT) != 0;
                        const std::string key = event.wheel.y > 0 ? "MOUSEWHEELUP" : "MOUSEWHEELDOWN";
                        auto& bindings = ui::KeybindingManager::getInstance();
                        const std::string command = bindings.resolveCommand(
                            ui::KeybindingManager::modifiedKey(key, shift, ctrl, alt));
                        if (!command.empty() && event.wheel.y != 0) {
                            if (command == "CAMERAZOOMIN" || command == "CAMERAZOOMOUT") {
                                // Only pointer capture gates world zoom, not keyboard/text focus.
                                // Preserve fractional trackpad travel and the camera's zoom calibration.
                                renderer->getCameraController()->processMouseWheel(
                                    std::abs(event.wheel.y) * (command == "CAMERAZOOMIN" ? 1.0f : -1.0f));
                            } else if (state == AppState::IN_GAME) {
                                if (addons::clientActsOnBinding(command)) {
                                    bindings.setVirtualCommand(command, "mouse-wheel", true);
                                    bindings.setVirtualCommand(command, "mouse-wheel", false);
                                } else if (addonManager_ && addonManager_->getLuaEngine()) {
                                    auto* engine = addonManager_->getLuaEngine();
                                    engine->dispatchBindingInput(key, shift, ctrl, alt, true);
                                    engine->dispatchBindingInput(key, shift, ctrl, alt, false);
                                }
                            }
                        }
                    }
                }
            }

            // Handle window events
            if (event.type == SDL_EVENT_QUIT) {
                window->setShouldClose(true);
            }
            else if ((event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST)) {
                // Closing the game's window quits. SDL sends QUIT only when the
                // last window closes, so with the map window open, closing this
                // one said nothing but this.
                if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                    window->setShouldClose(true);
                }
                if (event.type == SDL_EVENT_WINDOW_RESIZED) {
                    int newWidth = event.window.data1;
                    int newHeight = event.window.data2;
                    // An external display being unplugged sends a transient
                    // zero-height resize on iPadOS (2300x0 points in one
                    // capture). Recreating the swapchain at a 0 extent fails
                    // to create the depth image and MoltenVK then faults in
                    // populateMTLRenderPassDescriptor. The real size follows
                    // once the display settles, so ignore these entirely.
                    if (newWidth <= 0 || newHeight <= 0) {
                        LOG_WARNING("Ignoring zero-sized window resize ",
                                    newWidth, "x", newHeight);
                    } else {
                    window->setSize(newWidth, newHeight);
                    // Mark swapchain dirty so it gets recreated at the correct size
                    if (window->getVkContext()) {
                        window->getVkContext()->markSwapchainDirty();
                    }
                    // Vulkan viewport set in command buffer, not globally
                    if (renderer && renderer->getCamera() && newHeight > 0) {
                        renderer->getCamera()->setAspectRatio(static_cast<float>(newWidth) / newHeight);
                    }
                    // Notify addons so UI layouts can adapt to the new size
                    if (addonManager_)
                        addonManager_->fireEvent("DISPLAY_SIZE_CHANGED");
                    }
                }
            }
            // Typed text, when an edit box is listening for it - or, when none
            // is, whichever frame has asked for the keyboard.
            //
            // A dialog reads its digits from OnChar and not from OnKeyDown:
            // StackSplitFrame's key handler passes numbers straight through on
            // purpose, so the amount could only be reached with the arrows and
            // typing "12" did nothing at all.
            else if (event.type == SDL_EVENT_TEXT_INPUT) {
                const SDL_Keymod textMods = core::inputstate::mods();
                const bool shortcutSuppressed =
                    ((textMods & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0) &&
                    ((textMods & SDL_KMOD_ALT) == 0);
                if (!shortcutSuppressed && addonManager_ && addonsLoaded_) {
                    if (auto* engine = addonManager_->getLuaEngine()) {
                        if (engine->editBoxHasFocus()) {
                            // Unless it is the slash that opened this box,
                            // arriving after it took focus - see
                            // noteChatOpenedBySlash.
                            if (!ui::consumeChatSlashEcho(event.text.text)) {
                                engine->dispatchText(event.text.text);
                            }
                        } else {
                            engine->dispatchFrameChar(event.text.text);
                        }
                    }
                }
            }
            // Debug controls
            else if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
                // Shift, control and alt announce themselves. The interface
                // watches these to swap what a tooltip shows and what a
                // click will do - item comparison appears on shift, and an
                // action button's self-cast indicator on alt. Four frames
                // listen and none had ever been told.
                if (addonManager_ && addonsLoaded_) {
                    const char* modName = nullptr;
                    switch (event.key.key) {
                        case SDLK_LSHIFT: modName = "LSHIFT"; break;
                        case SDLK_RSHIFT: modName = "RSHIFT"; break;
                        case SDLK_LCTRL:  modName = "LCTRL";  break;
                        case SDLK_RCTRL:  modName = "RCTRL";  break;
                        case SDLK_LALT:   modName = "LALT";   break;
                        case SDLK_RALT:   modName = "RALT";   break;
                        default: break;
                    }
                    // Repeats are not changes: holding shift sends a stream
                    // of key-downs and the interface would rebuild every
                    // tooltip in the game for each one.
                    if (modName && event.key.repeat == 0) {
                        // Said once for shift going down, upstream of any
                        // tooltip. IsModifiedClick(COMPAREITEMS) answered false
                        // through two runs in which the key was pressed, which
                        // is either a key this client never sees or a question
                        // nothing asks again once the tooltip is already up.
                        // This separates them: a line here and no matching
                        // true from the gate means the event arrives and
                        // nothing acts on it.
                        static bool saidShift = false;
                        if (!saidShift && event.type == SDL_EVENT_KEY_DOWN &&
                            (modName[1] == 'S')) {
                            saidShift = true;
                            LOG_WARNING("MODIFIER_STATE_CHANGED fired for ",
                                        modName, " down - the client sees shift");
                        }
                        addonManager_->fireEvent(
                            "MODIFIER_STATE_CHANGED",
                            {modName, event.type == SDL_EVENT_KEY_DOWN ? "1" : "0"});
                    }
                }
            }
            if (event.type == SDL_EVENT_KEY_UP && addonManager_ && addonsLoaded_) {
                if (auto* engine = addonManager_->getLuaEngine()) {
                    engine->dispatchBindingKey(SDL_SCANCODE_TO_KEYCODE(event.key.scancode), false, false, false, false);
                    engine->dispatchFrameKey(event.key.key, false, SDL_SCANCODE_TO_KEYCODE(event.key.scancode), event.key.mod);
                }
            }
            if (event.type == SDL_EVENT_KEY_DOWN) {
                // An addon's edit box takes the keystroke before anything
                // else looks at it. Otherwise typing into one would also
                // walk the character, and backspace would trip a keybind.
                if (addonManager_ && addonsLoaded_) {
                    if (auto* engine = addonManager_->getLuaEngine();
                        engine && engine->editBoxHasFocus()) {
                        ui::noteInterfaceConsumedKey(ui::KeybindingManager::keyFromName(
                            ui::KeybindingManager::keyNameFromSDL(SDL_SCANCODE_TO_KEYCODE(event.key.scancode))));
                        // Command counts as control here, because this is the
                        // copy-and-paste modifier and on a Mac that is the one
                        // every other program uses. Windows and Linux send
                        // control; both are taken, so the gesture is the one
                        // the player already knows on whichever they are on.
                        const bool ctrl =
                            (event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
                        const bool shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
                        const bool alt   = (event.key.mod & SDL_KMOD_ALT) != 0;
                        // Said before the dispatch, because dispatching is
                        // what lets go of the focus that the check above
                        // just used - ask afterwards and the box no longer
                        // admits to having taken anything.
                        //
                        // Only the three that let go. Every other key
                        // leaves the box focused, so the poll's own typing
                        // guard still answers for them.
                        switch (event.key.key) {
                            case SDLK_ESCAPE:
                                ui::noteInterfaceConsumedKey(ImGuiKey_Escape);
                                // The first of the three ways a press ends
                                // early, and the correct one: an edit box
                                // had the keyboard, so Escape closed the
                                // box and means nothing further. WoW stops
                                // here too.
                                LOG_WARNING("Escape: taken in the pump by a "
                                            "focused edit box; it closes the "
                                            "box and stops");
                                break;
                            case SDLK_RETURN:
                            case SDLK_KP_ENTER:
                                ui::noteInterfaceConsumedKey(ImGuiKey_Enter);
                                break;
                            case SDLK_TAB:
                                ui::noteInterfaceConsumedKey(ImGuiKey_Tab);
                                break;
                            default: break;
                        }
                        engine->dispatchKey(event.key.key, ctrl, shift, alt);
                        continue;
                    }
                    // No edit box, but a dialog may still be listening -
                    // the colour picker, the stack splitter, the coin
                    // pickup. The key is only swallowed when one of them
                    // actually takes it, so with nothing up the movement
                    // keys and every binding carry on exactly as before.
                    if (auto* engine = addonManager_->getLuaEngine()) {
                        if (engine->dispatchFrameKey(SDL_GetKeyFromScancode(event.key.scancode, SDL_KMOD_NONE, true), true,
                                                     SDL_SCANCODE_TO_KEYCODE(event.key.scancode), event.key.mod)) {
                            ui::noteInterfaceConsumedKey(ui::KeybindingManager::keyFromName(
                                ui::KeybindingManager::keyNameFromSDL(SDL_SCANCODE_TO_KEYCODE(event.key.scancode))));
                            // Escape says so, because "Escape does nothing"
                            // is a live report and this is one of the three
                            // ways the press can end before the chain that
                            // decides what it means ever runs. At warning:
                            // the default log carries nothing else, so an
                            // info line here is a line nobody will ever
                            // see. See the pair in GameScreen.
                            if (event.key.key == SDLK_ESCAPE) {
                                LOG_WARNING("Escape: taken in the pump by a "
                                            "frame listening for keys; the "
                                            "chain below never runs");
                            }
                            continue;
                        }
                    }
                    // Then whatever the interface has bound to the key.
                    //
                    // Last of the three, because a focused edit box and an
                    // open dialog both outrank a binding - which is WoW's
                    // order too. It declines for anything this client
                    // performs itself, so the keys that already work are
                    // untouched; what it adds is every command the client
                    // has no path for, which until now could be bound in
                    // the interface's own key-binding panel and then never
                    // honoured by any press.
                    if (auto* engine = addonManager_->getLuaEngine()) {
                        const SDL_Keymod mods = event.key.mod;
                        if (!event.key.repeat && engine->dispatchBindingKey(
                                SDL_SCANCODE_TO_KEYCODE(event.key.scancode),
                                (mods & SDL_KMOD_SHIFT) != 0,
                                (mods & SDL_KMOD_CTRL) != 0,
                                (mods & SDL_KMOD_ALT) != 0, true)) {
                            ui::noteInterfaceConsumedKey(ui::KeybindingManager::keyFromName(
                                ui::KeybindingManager::keyNameFromSDL(SDL_SCANCODE_TO_KEYCODE(event.key.scancode))));
                            // The fourth way a press can end in the pump - an
                            // interface key binding claimed it - which had no
                            // line. For the DEFAULT Escape this does not fire:
                            // Escape binds to TOGGLEGAMEMENU, which
                            // clientActsOnBinding lists, so dispatchBindingKey
                            // yields (returns false) and the poll chain below
                            // runs. It fires only if Escape has been rebound to
                            // a FrameXML command a binding script handles - in
                            // which case *that* is why the game menu never
                            // opens, and this line names it. So it is a real
                            // signal for a rebound Escape, not the default one.
                            if (event.key.key == SDLK_ESCAPE) {
                                LOG_WARNING("Escape: taken in the pump by an "
                                            "interface key binding (rebound off "
                                            "TOGGLEGAMEMENU); the game-menu chain "
                                            "never runs");
                            }
                            continue;
                        }
                    }
                }
                // The third way, and the ordinary one: nothing in the
                // interface wanted it, so the poll further down decides.
                // Said as well as the other two, because the whole value of
                // these lines is that exactly one of them appears per
                // press - silence would mean the key never arrived at all,
                // and that is a different fault in a different place.
                if (event.key.key == SDLK_ESCAPE) {
                    LOG_WARNING("Escape: through the pump untaken; the chain "
                                "below decides");
                }
                // Skip non-function-key input when UI (chat) has keyboard focus
                bool uiHasKeyboard = ImGui::GetIO().WantCaptureKeyboard ||
                                     ui::interfaceTakingTypedInput();
                auto sc = event.key.scancode;
                bool isFKey = (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12);
                if (uiHasKeyboard && !isFKey) {
                    ui::noteInterfaceConsumedKey(ui::KeybindingManager::keyFromName(
                        ui::KeybindingManager::keyNameFromSDL(SDL_SCANCODE_TO_KEYCODE(event.key.scancode))));
                    continue;  // Let ImGui handle the keystroke
                }

                // The development keys are not built into a release.
                //
                // They are not bindings the player chose and not anything
                // the interface knows about, so a stray F-key silently
                // changing how the world is drawn is a bug report about
                // rendering rather than about a keystroke. Independent ifs
                // rather than a chain, so either can be compiled out on its
                // own; the scancodes are mutually exclusive anyway.
#ifndef NDEBUG
                // F1: Toggle performance HUD
                if (event.key.scancode == SDL_SCANCODE_F1) {
                    if (renderer && renderer->getPerformanceHUD()) {
                        renderer->getPerformanceHUD()->toggle();
                        bool enabled = renderer->getPerformanceHUD()->isEnabled();
                        LOG_INFO("Performance HUD: ", enabled ? "ON" : "OFF");
                    }
                }
#endif
                // F8: Debug WMO floor at current position
                if (event.key.scancode == SDL_SCANCODE_F8 && event.key.repeat == 0) {
                    if (renderer && renderer->getWMORenderer()) {
                        glm::vec3 pos = renderer->getCharacterPosition();
                        LOG_WARNING("F8: WMO floor debug at render pos (", pos.x, ", ", pos.y, ", ", pos.z, ")");
                        renderer->getWMORenderer()->debugDumpGroupsAtPosition(pos.x, pos.y, pos.z);
                    }
                }
            }
        }
        sessionReplay.syncInputState();
        if (agentLink_) serviceAgentLink(deltaTime);

        if (window->shouldClose()) {
            break;
        }

        // Poll the real pad adapter before gameplay consumes manager commands.
        core::gamepad().update();
        namePadKeysForInterface();
        ui::gamepadControls().setInWorld(state == AppState::IN_GAME);
        ui::gamepadControls().setWindow(window ? window->getSDLWindow() : nullptr);
        if (renderer && renderer->getCameraController()) {
            auto* cam = renderer->getCameraController();
            ui::gamepadControls().setCameraController(cam);
            ui::gamepadControls().update(deltaTime);
            cam->setSteering(ui::gamepadControls().isSteering());
        } else {
            ui::gamepadControls().setCameraController(nullptr);
            ui::gamepadControls().update(deltaTime);
        }

        // Update input
        Input::getInstance().update();
        // A keyboard frame is not text focus: propagated shortcuts and controller
        // commands must still work. Block only physically held native keys when
        // the top frame does not propagate, including frames without key repeats.
        if (addonManager_ && addonsLoaded_) {
            if (auto* engine = addonManager_->getLuaEngine(); engine && engine->keyboardFrameBlocksInput()) {
                int count = 0;
                const bool* keys = core::inputstate::keyboard(&count);
                for (int scan = 1; scan < count; ++scan) {
                    if (!keys[scan]) continue;
                    const auto key = ui::KeybindingManager::keyFromName(ui::KeybindingManager::keyNameFromSDL(
                        SDL_SCANCODE_TO_KEYCODE(scan)));
                    if (key != ImGuiKey_None) ui::noteInterfaceConsumedKey(key);
                }
            }
        }
        if (ui::frameXmlOwnsMouse())
            for (int key = ImGuiKey_MouseLeft; key <= ImGuiKey_MouseX2; ++key)
                ui::noteInterfaceConsumedKey(static_cast<ImGuiKey>(key));
        ui::KeybindingManager::getInstance().updateInput();

        lap("loop/events and input");
        // Whether this tick draws a picture (core/draw_schedule.hpp). Decided
        // here, before the update, because the update leaves out the one
        // thing it prepares for the picture alone (unit shadows); a host
        // that decides per tick says so through drawSchedule().request()
        // before this point of the iteration.
        // The part of a replay before its window is run to arrive at the window's state; nobody watches it.
        if (sessionReplay.fastForwarding()) drawSchedule_.request(false);
        tickDraws_ = drawSchedule_.beginTick(state == AppState::IN_GAME);
        if (renderer) renderer->setTickDraws(tickDraws_);
        core::noteFrameCount("ticks drawn", tickDraws_ ? 1 : 0);
        // Update application state
        try {
            FrameMark;
            update(deltaTime);
        } catch (const std::bad_alloc& e) {
            LOG_ERROR("OOM during Application::update (state=", static_cast<int>(state),
                      ", dt=", deltaTime, "): ", e.what());
            throw;
        } catch (const std::exception& e) {
            LOG_ERROR("Exception during Application::update (state=", static_cast<int>(state),
                      ", dt=", deltaTime, "): ", e.what());
            throw;
        }
        if (postBlockingLoadReset_) {
            // A blocking cross-map world load ran inside update(); re-baseline
            // the pacer and movement clock so loading-screen wall-clock time is
            // never fed as simulation deltaTime into the next frame.
            pacer.reset();
            if (gameHandler && gameHandler->getMovementHandler()) {
                gameHandler->getMovementHandler()->beginFrame();
            }
            postBlockingLoadReset_ = false;
        }
        lap("loop/update");
        const bool inWorldNow = state == AppState::IN_GAME && gameHandler && gameHandler->isInWorld();
        auto* replayCamera = renderer ? renderer->getCameraController() : nullptr;
        if (sessionReplay.recording() && inWorldNow && replayCamera) {
            const auto& movement = gameHandler->getMovementInfo();
            const glm::vec3 ahead = coords::renderToCanonical(renderer->getCharacterPosition());
            sessionReplay.recordPose({.mapId = gameHandler->getCurrentMapId(), .x = movement.x, .y = movement.y, .z = movement.z,
                                      .orientation = movement.orientation, .cameraYaw = replayCamera->getYaw(),
                                      .cameraPitch = replayCamera->getPitch(), .cameraDistance = replayCamera->zoomDistance(),
                                      .target = gameHandler->getTargetGuid(), .hasAhead = true, .aheadX = ahead.x, .aheadY = ahead.y,
                                      .aheadZ = ahead.z, .aheadYawDeg = renderer->getCharacterYaw()});
        }
        if (const auto pose = sessionReplay.takeWindowPose()) {
            // The part before the window ran on merged frames; the player is put where the recording had them.
            if (!inWorldNow || !replayCamera) {
                throw std::runtime_error("Session replay: the window begins at a frame the replay is not in the world at");
            }
            if (pose->mapId != gameHandler->getCurrentMapId()) {
                throw std::runtime_error("Session replay: the window begins on map " + std::to_string(pose->mapId) +
                                         ", the replay stands on map " + std::to_string(gameHandler->getCurrentMapId()));
            }
            gameHandler->setPosition(pose->x, pose->y, pose->z);
            gameHandler->setOrientation(pose->orientation);
            if (gameHandler->worldEntryCallbackRef()) {
                const glm::vec3 server = coords::canonicalToServer(glm::vec3(pose->x, pose->y, pose->z));
                gameHandler->worldEntryCallbackRef()(pose->mapId, server.x, server.y, server.z, false);
            }
            replayCamera->setOrbit(pose->cameraYaw, pose->cameraPitch, pose->cameraDistance);
            // The keys of the recording stay held while the replay stands for the world to load; the character
            // does not act on them until the window plays (see the release below).
            replayCamera->suppressMovementFor(3600.0f);
            if (pose->hasAhead) {
                // The character itself stands where the last recorded physics step left it, one step on from
                // MovementInfo (which the next update fills from the character).
                const glm::vec3 renderPos = coords::canonicalToRender(glm::vec3(pose->aheadX, pose->aheadY, pose->aheadZ));
                renderer->getCharacterPosition() = renderPos;
                if (auto* follow = replayCamera->getFollowTargetMutable()) *follow = renderPos;
                replayCamera->setFacingYaw(pose->aheadYawDeg);
                renderer->setCharacterYaw(pose->aheadYawDeg);
            }
            replayWindowPose = pose;
            if (pose->target != gameHandler->getTargetGuid()) {
                if (pose->target) gameHandler->setTarget(pose->target); else gameHandler->clearTarget();
            }
            replaySettledFrames = 0;
            LOG_INFO("Session replay: window begins at frame ", sessionReplay.frameIndex(), "; waiting for the world to load");
        } else if (sessionReplay.holding()) {
            const auto* terrain = renderer ? renderer->getTerrainManager() : nullptr;
            const bool loading = (worldLoader_ && worldLoader_->isLoadingWorld()) || (terrain && terrain->getRemainingTileCount() > 0) ||
                                 (entitySpawner_ && entitySpawner_->pendingCreatureSpawnCount() > 0);
            replaySettledFrames = loading ? 0 : replaySettledFrames + 1;
            if (replaySettledFrames >= 30) {
                // Played from the next frame on: the character acts on the recorded input again, and MovementInfo
                // is what the recording had at this point (the updates while the replay stood filled it from the
                // character, which is one physics step on).
                sessionReplay.release();
                replayCamera->suppressMovementFor(0.0f);
                if (replayWindowPose) {
                    gameHandler->setPosition(replayWindowPose->x, replayWindowPose->y, replayWindowPose->z);
                    gameHandler->setOrientation(replayWindowPose->orientation);
                }
                replayWindowPose.reset();
                LOG_INFO("Session replay: world loaded, playing the window");
            }
        }
        if (sessionReplay.tracing() && sessionReplay.started() && inWorldNow && !sessionReplay.fastForwarding() && !sessionReplay.holding() &&
            !sessionReplay.paused()) {
            const auto& movement = gameHandler->getMovementInfo();
            uint32_t health = 0;
            if (const auto own = gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid())) {
                health = static_cast<const game::Unit&>(*own).getHealth();
            }
            char line[256];
            std::snprintf(line, sizeof(line), "%llu %.3f %.3f %.3f %.4f %u %llx %zu",
                          static_cast<unsigned long long>(sessionReplay.frameIndex()), movement.x, movement.y, movement.z,
                          movement.orientation, health, static_cast<unsigned long long>(gameHandler->getTargetGuid()),
                          gameHandler->getEntityManager().getEntities().size());
            sessionReplay.trace(line);
        }
        // A replay ends the main loop with its recording; for a person watching, the client stays as the recording left it.
        if (sessionReplay.finished() && !replayViewer_) {
            LOG_INFO("Session replay: the recording has ended after ", sessionReplay.frameIndex(), " frames");
            LOG_INFO("Session replay check, sent packets by opcode: ", sessionReplay.clientPacketCheck());
            break;
        }
        if (window->shouldClose()) {
            break;
        }
        // Render
        try {
            render();
        } catch (const std::bad_alloc& e) {
            LOG_ERROR("OOM during Application::render (state=", static_cast<int>(state), "): ", e.what());
            throw;
        } catch (const std::exception& e) {
            LOG_ERROR("Exception during Application::render (state=", static_cast<int>(state), "): ", e.what());
            throw;
        }
        lap("loop/render");
        // Swap buffers
        try {
            window->swapBuffers();
        } catch (const std::bad_alloc& e) {
            LOG_ERROR("OOM during swapBuffers: ", e.what());
            throw;
        } catch (const std::exception& e) {
            LOG_ERROR("Exception during swapBuffers: ", e.what());
            throw;
        }

        processDeferredLeaveWorld();

        // Exit gracefully on GPU device lost (unrecoverable)
        if (renderer && renderer->getVkContext() && renderer->getVkContext()->isDeviceLost()) {
            LOG_ERROR("GPU device lost - exiting application");
            window->setShouldClose(true);
        }

        // Pace from the start of the frame we just completed. Using deltaTime
        // here measured the previous frame, and relying only on FIFO present
        // still allowed the main thread to saturate a core on high-refresh or
        // compositor-managed displays. VSync defaults to a conservative 60 Hz;
        // disabling it retains the existing 240 Hz ceiling.
        if (sessionReplay.fastForwarding() || sessionReplay.holding()) {
            // Before the window, and while the world loads at its start: as fast as the client runs.
            lap("loop/after render");
        } else if (sessionReplay.replaying() && sessionReplay.started() && agentLink_ && agentLink_->stepMode()) {
            // A stepped replay has the pace of whoever steps it: each step runs one recorded frame on its recorded
            // length of game time, and the next begins when it is asked for.
            lap("loop/after render");
        } else if (sessionReplay.replaying() && sessionReplay.started()) {
            // As long as the recorded frame took, so that what the client times by the wall clock runs as it did.
            lap("loop/after render");
            // A viewer's speed divides the wait; a paused replay (no recorded time in the frame) idles at 60 Hz.
            const auto waitNs = sessionReplay.paused() ? std::int64_t{16'666'667}
                                                       : static_cast<std::int64_t>(static_cast<double>(deltaNs) / sessionReplay.speed());
            std::this_thread::sleep_until(frameStart + std::chrono::nanoseconds(waitNs));
        } else if (!(agentLink_ && agentLink_->stepMode())) {
            const auto targetFrame = window->isVsyncEnabled()
                ? std::chrono::microseconds(16667)
                : std::chrono::microseconds(4167);
            const auto deadline = frameStart + targetFrame;
            const auto now = std::chrono::steady_clock::now();
            lap("loop/after render");
            if (now < deadline) {
                std::this_thread::sleep_until(deadline);
            }
        }
        lap("loop/pace to refresh");
    }
    sessionReplay.close();

    LOG_INFO("Main loop ended");
}

void Application::namePadKeysForInterface() {
    // What the interface calls the pad's buttons, in the pad's own words.
    //
    // FrameXML reads a key's display name out of _G["KEY_"..key], and 3.3.5
    // predates controllers entirely - so with the pad's defaults now in the
    // binding table, the Key Bindings panel showed rows reading "PAD3" where
    // the thing in the player's hands says Square. The names come from the
    // same table the settings panel lists, so a Switch pad reads Y where a
    // PlayStation one reads Square.
    //
    // Written when the pad changes rather than every frame: it is a dozen
    // globals, and the only thing that moves them is a different controller.
    auto& pad = core::gamepad();
    const auto kind = pad.isConnected() ? pad.kind() : core::Gamepad::Kind::Unknown;
    if (kind == padKeyNamesFor_) return;
    padKeyNamesFor_ = kind;
    if (!pad.isConnected()) return;
    auto* engine = addonManager_ ? addonManager_->getLuaEngine() : nullptr;
    if (!engine) {
        // Tried again next frame: the interface is built after the pad is
        // opened, and this is worth nothing until it exists.
        padKeyNamesFor_ = core::Gamepad::Kind::Unknown;
        return;
    }

    std::string code;
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
        const auto button = static_cast<SDL_GamepadButton>(b);
        const char* key = ui::padKeyName(button);
        const char* label = ui::padButtonLabel(button, kind);
        if (!key || !*key || !label || !*label) continue;
        code += "KEY_";
        code += key;
        code += " = \"";
        code += label;
        code += "\"\n";
    }
    if (!code.empty()) engine->executeString(code);
}

void Application::updateMapWindow() {
    if (!uiManager || !renderer || !window) return;
    auto& gameScreen = uiManager->getGameScreen();
    auto& settings = gameScreen.getSettingsPanel();

    // Closed with its own button: that is the player turning it off.
    if (mapWindow_ && mapWindow_->takeClosedByPlayer()) {
        mapWindow_->close();
        settings.showMapWindow_ = false;
        gameScreen.saveSettings();
    }

    // Only in the world. Logging out closes it, and it opens again where it
    // was left when the next character comes in.
    const bool inWorld = (state == AppState::IN_GAME);
    const bool wanted = settings.showMapWindow_ && inWorld;
    const bool open = mapWindow_ && mapWindow_->isOpen();
    if (wanted && !open && !mapWindowFailed_) {
        if (!mapWindow_) mapWindow_ = std::make_unique<ui::MapWindow>();
        if (!mapWindow_->open(window->getSDLWindow(), renderer.get(), window->getVkContext(),
                              assetManager.get(), uiManager.get())) {
            mapWindowFailed_ = true;
        }
    } else if (!wanted && open) {
        mapWindow_->close();
    }
    if (!settings.showMapWindow_) mapWindowFailed_ = false;

    if (mapWindow_ && mapWindow_->isOpen()) {
        mapWindow_->buildFrame(inWorld, renderer->getCharacterPosition(),
                               renderer->getCharacterYaw(),
                               gameHandler ? gameHandler->getWorldStateZoneId() : 0);
    }
}

void Application::shutdown() {
    LOG_DEBUG("Shutting down application...");

    // Release scripts while their game/UI services are still alive.
    if (addonManager_ && addonManager_->getLuaEngine())
        addonManager_->getLuaEngine()->releaseInput();
    ui::gamepadControls().setInWorld(false);
#if defined(__ANDROID__) || defined(WOWEE_IOS)
    ui::touchControls().setInWorld(false);
#endif
    // Before the window, whose destructor takes SDL down with it.
    ui::gamepadControls().setKeyRouter(nullptr);
    core::gamepad().shutdown();

    // Before the renderer it records through and the device it draws with.
    if (mapWindow_) mapWindow_->close();

    // Hide the window immediately so the OS doesn't think the app is frozen
    // during the (potentially slow) resource cleanup below.
    if (window && window->getSDLWindow()) {
        SDL_HideWindow(window->getSDLWindow());
    }

    // Stop background world preloader before destroying AssetManager
    if (worldLoader_) {
        worldLoader_->cancelWorldPreload();
    };

    // End the session while the renderer is still alive. disconnect() fires a
    // despawn callback per entity, and those release creature and player
    // models through EntitySpawner's renderer pointer. Left to ~GameHandler,
    // which runs after renderer.reset(), that pointer is eleven lines of
    // freed memory - the "Exit Game during a logout" path arrived here still
    // holding a world full of entities and crashed on the first one. Calling
    // it now empties the entity list, so the destructor's own disconnect()
    // has nothing left to fire.
    if (gameHandler) {
        gameHandler->disconnect();
    }

    // Save floor cache before renderer is destroyed
    if (renderer && renderer->getWMORenderer()) {
        size_t cacheSize = renderer->getWMORenderer()->getFloorCacheSize();
        if (cacheSize > 0) {
            LOG_DEBUG("Saving WMO floor cache (", cacheSize, " entries)...");
            renderer->getWMORenderer()->saveFloorCache();
            LOG_DEBUG("Floor cache saved.");
        }
    }

    // The portrait's offscreen view holds Vulkan resources and is registered
    // with the renderer, so it has to let go before the renderer does. Left to
    // member destruction order it would free images against a device that has
    // already gone.
    unitPortrait_.shutdown(renderer.get());
    targetPortrait_.shutdown(renderer.get());
    petPortrait_.shutdown(renderer.get());
    focusPortrait_.shutdown(renderer.get());
    npcPortrait_.shutdown(renderer.get());
    inspectModel_.shutdown(renderer.get());
    dressUpModel_.shutdown(renderer.get());
    auctionDressUpModel_.shutdown(renderer.get());
    petModel_.shutdown(renderer.get());
    stableModel_.shutdown(renderer.get());
    companionModel_.shutdown(renderer.get());
    for (auto& p : partyPortraits_) p.shutdown(renderer.get());
    paperdollModel_.shutdown(renderer.get());
    for (auto& [id, view] : unitModels_) {
        if (view) view->shutdown(renderer.get());
    }
    unitModels_.clear();

    // For the same reason, and it was never being done: ImGui's Vulkan backend
    // holds a pipeline, its layout and descriptor set layout, two shader
    // modules, a sampler, a command pool, the font atlas image with its view
    // and memory, and the per-frame vertex and index buffers. Nineteen objects,
    // which is exactly what vkDestroyDevice reported as leaked on every run.
    //
    // UIManager::shutdown() calls ImGui_ImplVulkan_Shutdown and was reached
    // from nowhere; its destructor is defaulted, so nothing released them. It
    // has to run here rather than at member destruction, because the backend
    // waits on the device and frees against it.
    if (uiManager) {
        uiManager->shutdown();
    }

    // What the block upload actually saved this session, rather than what the
    // asset survey predicted it would. Reported here because it is a whole
    // session's total and the walk decides which textures that covers.
    //
    // Latched because shutdown() runs twice on the way out - once from main and
    // again from ~Application - and the counters are static, so unlike every
    // member below they survive the first pass and would report themselves a
    // second time.
    static bool tallyReported = false;
    if (const auto tally = rendering::VkTexture::blockUploadTally();
        tally.textures > 0 && !std::exchange(tallyReported, true)) {
        const double savedPct =
            100.0 * (1.0 - static_cast<double>(tally.blockBytes) /
                               static_cast<double>(tally.decodedBytes));
        LOG_INFO("Block texture upload: ", tally.textures, " textures, ",
                 tally.blockBytes / (1024 * 1024), " MB uploaded vs ",
                 tally.decodedBytes / (1024 * 1024), " MB decoded (",
                 std::lround(savedPct), "% saved)");
    }

    // Explicitly shut down the renderer before destroying it - this ensures
    // all sub-renderers free their VMA allocations in the correct order,
    // before VkContext::shutdown() calls vmaDestroyAllocator().
    LOG_DEBUG("Shutting down renderer...");
    if (renderer) {
        renderer->setAgentLink(nullptr);
        renderer->shutdown();
    }
    LOG_DEBUG("Renderer shutdown complete, resetting...");
    renderer.reset();

    // Shutdown audio coordinator after renderer (renderer may reference audio during shutdown)
    if (audioCoordinator_) {
        audioCoordinator_->shutdown();
    }
    audioCoordinator_.reset();

    LOG_DEBUG("Resetting world...");
    world.reset();
    LOG_DEBUG("Resetting gameHandler...");
    gameHandler.reset();
    gameServices_ = {};
    LOG_DEBUG("Resetting authHandler...");
    authHandler.reset();
    LOG_DEBUG("Resetting assetManager...");
    assetManager.reset();
    LOG_DEBUG("Resetting uiManager...");
    uiManager.reset();
    LOG_DEBUG("Resetting window...");
    window.reset();

    running = false;
    LOG_DEBUG("Application shutdown complete");
}

void Application::setState(AppState newState) {
    if (state == newState) {
        return;
    }

    LOG_INFO("State transition: ", static_cast<int>(state), " -> ", static_cast<int>(newState));
    if (state == AppState::IN_GAME) {
        if (addonManager_ && addonManager_->getLuaEngine())
            addonManager_->getLuaEngine()->releaseInput();
        ui::gamepadControls().setInWorld(false);
#if defined(__ANDROID__) || defined(WOWEE_IOS)
        ui::touchControls().setInWorld(false);
#endif
        if (renderer && renderer->getCameraController())
            renderer->getCameraController()->releaseMouseCapture();
    }
    state = newState;

    // Handle state transitions
    switch (newState) {
        case AppState::FIRST_RUN:
            // Nothing to enter: the screen builds what is missing and the
            // client is reopened afterwards.
            break;
        case AppState::AUTHENTICATION:
            // Show auth screen
            break;
        case AppState::REALM_SELECTION:
            // Show realm screen
            break;
        case AppState::CHARACTER_CREATION:
            // Show character create screen
            break;
        case AppState::CHARACTER_SELECTION:
            // Show character screen
            if (uiManager && assetManager) {
                uiManager->getCharacterScreen().setAssetManager(assetManager.get());
            }
            // A backstop. Leaving the world goes through performLeaveWorld,
            // which takes the interface down there; this catches any other way
            // of arriving here with it still standing, and does nothing when
            // it is already down.
            unloadInterface();
            // Ensure no stale in-world player model leaks into the next login attempt.
            // If we reuse a previously spawned instance without forcing a respawn, appearance (notably hair) can desync.
            npcsSpawned = false;
            playerCharacterSpawned = false;
            if (appearanceComposer_) appearanceComposer_->resetServerSheathState();
            wasAutoAttacking_ = false;
            if (worldLoader_) worldLoader_->resetLoadedMap();
            spawnedPlayerGuid_ = 0;
            spawnedAppearanceBytes_ = 0;
            spawnedFacialFeatures_ = 0;
            if (renderer && renderer->getCharacterRenderer()) {
                uint32_t oldInst = renderer->getCharacterInstanceId();
                if (oldInst > 0) {
                    renderer->setCharacterFollow(0);
                    if (auto* ac = renderer->getAnimationController()) ac->clearMount();
                    renderer->getCharacterRenderer()->removeInstance(oldInst);
                }
            }
            break;
        case AppState::IN_GAME: {
            // Wire up movement opcodes from camera controller
            if (renderer && renderer->getCameraController()) {
                auto* cc = renderer->getCameraController();
                cc->setMovementCallback([this](uint32_t opcode) {
                    if (gameHandler) {
                        if (opcode == static_cast<uint32_t>(game::Opcode::MSG_MOVE_FALL_LAND) ||
                            opcode == static_cast<uint32_t>(game::Opcode::MSG_MOVE_START_SWIM) ||
                            opcode == static_cast<uint32_t>(game::Opcode::MSG_MOVE_STOP_SWIM)) {
                            // Physics has landed on ground or crossed water; regular
                            // position sync still contains the pre-step frame.
                            // Report touchdown / swim transition at its exact instant and place.
                            auto* movement = gameHandler->getMovementHandler();
                            const auto* camera = renderer->getCameraController();
                            const auto touchdown = camera->getTouchdownSeconds();
                            const bool atTouchdown =
                                opcode == static_cast<uint32_t>(game::Opcode::MSG_MOVE_FALL_LAND) && touchdown;
                            const auto position = core::coords::renderToCanonical(
                                atTouchdown ? camera->getTouchdownPosition() : renderer->getCharacterPosition());
                            gameHandler->setPosition(position.x, position.y, position.z);
                            gameHandler->setOrientation(
                                core::coords::characterYawDegToCanonical(camera->getFacingYaw()));
                            movement->recordPhysicsSample(atTouchdown
                                ? movement->previousFrameStartMs() +
                                      static_cast<uint32_t>(std::lround(*touchdown * 1000.0f))
                                : movement->frameStartMs());
                            if (opcode == static_cast<uint32_t>(game::Opcode::MSG_MOVE_FALL_LAND) &&
                                camera->isFlightAirborne()) {
                                gameHandler->setFlightAirborne(true);
                            }
                            if (opcode == static_cast<uint32_t>(game::Opcode::MSG_MOVE_START_SWIM)) {
                                gameHandler->disembarkPlayerTransportIfOffDeck(position);
                            }
                        }
                        gameHandler->sendMovement(static_cast<game::Opcode>(opcode));
                    }
                });
                cc->setPreIntentFacingSyncCallback([this](float facingYawDeg) {
                    if (!renderer || !gameHandler) return;
                    const auto* cam = renderer->getCameraController();
                    if (cam && (cam->isOnTaxi() || cam->isServerControlled())) return;
                    renderer->setCharacterYaw(facingYawDeg);
                    const float canonicalYaw = core::coords::characterYawDegToCanonical(facingYawDeg);
                    gameHandler->setOrientation(canonicalYaw);
                    if (auto* movement = gameHandler->getMovementHandler()) {
                        if (movement->previousFrameStartMs() != 0) {
                            movement->recordPhysicsSample(movement->previousFrameStartMs());
                        }
                    }
                });
                cc->setPostIntentFacingSyncCallback([this](float dt) {
                    if (!renderer || !gameHandler) return;
                    const auto* cam = renderer->getCameraController();
                    if (cam && (cam->isOnTaxi() || cam->isServerControlled())) return;
                    facingSendCooldown_ = std::max(0.0f, facingSendCooldown_ - dt);
                    const auto& mi = gameHandler->getMovementInfo();
                    constexpr uint32_t kTurnFlags =
                        static_cast<uint32_t>(game::MovementFlags::TURN_LEFT) |
                        static_cast<uint32_t>(game::MovementFlags::TURN_RIGHT);
                    if ((mi.flags & kTurnFlags) != 0) return;
                    auto* movement = gameHandler->getMovementHandler();
                    if (!movement) return;
                    const auto unsentDelta = movement->unsentFacingDeltaRad();
                    const float yawDiff = unsentDelta.value_or(core::coords::PI);
                    const float absDiff = std::abs(yawDiff);
                    const bool fastSweep = absDiff >= glm::radians(8.0f) && facingSendCooldown_ <= 0.065f;
                    const bool settledTurn = absDiff >= glm::radians(2.0f) && facingSendCooldown_ <= 0.0f;
                    if (fastSweep || settledTurn) {
                        gameHandler->sendMovement(game::Opcode::MSG_MOVE_SET_FACING);
                        facingSendCooldown_ = 0.095f;
                    }
                });
                cc->setStandUpCallback([this]() {
                    if (gameHandler) {
                        gameHandler->setStandState(rendering::AnimationController::STAND_STATE_STAND);
                    }
                });
                cc->setSitDownCallback([this]() {
                    if (gameHandler) {
                        gameHandler->setStandState(rendering::AnimationController::STAND_STATE_SIT);
                    }
                    if (renderer) {
                        if (auto* ac = renderer->getAnimationController()) {
                            ac->setStandState(rendering::AnimationController::STAND_STATE_SIT);
                        }
                    }
                });
                // The stand state is carried by AnimationCallbackHandler, which
                // owns the one callback slot for it. A second registration here
                // replaced or was replaced by that one depending on which was
                // built last, which is how the seated flag stopped arriving.
                cc->setAutoFollowCancelCallback([this]() {
                    if (gameHandler) {
                        gameHandler->cancelFollow();
                    }
                });
                cc->setUseWoWSpeed(true);
            }
            if (gameHandler) {
                gameHandler->setFaceCameraProvider([this]() -> float {
                    // Report the character's current facing in canonical space using the
                    // shared render-yaw -> canonical conversion so a fishing cast pushes the
                    // exact live heading to the server before CMSG_CAST_SPELL.
                    if (!renderer || !renderer->getCameraController())
                        return gameHandler ? gameHandler->getMovementInfo().orientation : 0.0f;
                    const float facingYawDeg = renderer->getCameraController()->getFacingYaw();
                    renderer->setCharacterYaw(facingYawDeg);
                    return core::coords::characterYawDegToCanonical(facingYawDeg);
                });

                gameHandler->setMeleeSwingCallback([this](uint32_t spellId, bool offHand) {
                    if (renderer) {
                        // Ranged auto-attack spells: Auto Shot (75), Shoot (5019), Throw (2764)
                        if (game::spellclass::isRangedWeaponAutoAttack(spellId)) {
                            if (appearanceComposer_ && !appearanceComposer_->isShowingRanged())
                                appearanceComposer_->showRangedWeapon(true);
                            if (auto* ac = renderer->getAnimationController()) ac->triggerRangedShot();
                        } else if (spellId != 0) {
                            if (appearanceComposer_ && appearanceComposer_->isShowingRanged())
                                appearanceComposer_->showRangedWeapon(false);
                            if (auto* ac = renderer->getAnimationController()) ac->triggerSpecialAttack(spellId);
                        } else {
                            if (appearanceComposer_ && appearanceComposer_->isShowingRanged())
                                appearanceComposer_->showRangedWeapon(false);
                            uint32_t attackTimeMs = 0;
                            if (const auto player = std::dynamic_pointer_cast<game::Unit>(
                                    gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid()))) {
                                const uint16_t attackTimeField = game::fieldIndex(game::UF::UNIT_FIELD_BASEATTACKTIME);
                                if (attackTimeField != 0xFFFF) {
                                    attackTimeMs = player->getField(attackTimeField + (offHand ? 1 : 0));
                                }
                            }
                            if (auto* ac = renderer->getAnimationController()) {
                                ac->triggerMeleeSwing(offHand,
                                                      static_cast<float>(attackTimeMs),
                                                      gameHandler->isCurrentMeleeSwingCrit());
                            }
                        }
                    }
                });
                gameHandler->setRangedWeaponSwapCallback([this](bool show) {
                    if (appearanceComposer_) appearanceComposer_->showRangedWeapon(show);
                });
                if (renderer && renderer->getAnimationController()) {
                    renderer->getAnimationController()->setRangedShotCompleteCallback([this]() {
                        if (appearanceComposer_) appearanceComposer_->showRangedWeapon(false);
                    });
                }
                // The logout countdown finishing is not the end of it: the server
                // confirms with SMSG_LOGOUT_COMPLETE, and only then does the client
                // leave. Without this the countdown ran out and nothing happened.
                //
                // 2.4.3 leaves the world to character select on the same
                // connection either way (CMSG_CHAR_ENUM follows the logout);
                // Quit then closes the connection and the program.
                gameHandler->setLogoutCompleteCallback([this](bool exiting) {
                    LOG_INFO("Logout complete - returning to character select", exiting ? ", then quitting" : "");
                    logoutToCharacterSelect();
                    if (exiting && window) window->setShouldClose(true);
                });
                gameHandler->setKnockBackCallback([this](float vcos, float vsin, float hspeed, float vspeed) {
                    if (renderer && renderer->getCameraController()) {
                        renderer->getCameraController()->applyKnockBack(vcos, vsin, hspeed, vspeed);
                    }
                });
                // Knockback orders wait for applyServerMovementState.
                assert(gameHandler->getMovementHandler());
                gameHandler->getMovementHandler()->setKnockBacksTakenUpByFrame(true);
                gameHandler->setReleasedFallCallback([this]() {
                    assert(renderer && renderer->getCameraController());
                    return renderer->getCameraController()->releaseToFall();
                });
                gameHandler->setCameraShakeCallback([this](float magnitude, float frequency, float duration) {
                    if (renderer && renderer->getCameraController()) {
                        renderer->getCameraController()->triggerShake(magnitude, frequency, duration);
                    }
                });
                gameHandler->setAutoFollowCallback([this](const glm::vec3* renderPos) {
                    if (renderer && renderer->getCameraController()) {
                        if (renderPos) {
                            renderer->getCameraController()->setAutoFollow(renderPos);
                        } else {
                            renderer->getCameraController()->cancelAutoFollow();
                        }
                    }
                });
                // Barber shop and other live appearance changes rebuild the model.
                gameHandler->setPlayerModelRebuildCallback([this]() {
                    refreshPlayerCharacterModel();
                });
                // Guild emblem saved or queried: refresh local and remote players
                // wearing Guild Tabard (5976) in that guild.
                gameHandler->setGuildEmblemChangedCallback([this](uint32_t guildId) {
                    if (!gameHandler || guildId == 0) return;
                    if (gameHandler->getEntityGuildId(gameHandler->getPlayerGuid()) == guildId) {
                        refreshPlayerCharacterModel();
                    }
                    if (entitySpawner_) {
                        for (const auto& [guid, entity] : gameHandler->getEntityManager().getEntities()) {
                            if (!entity || entity->getType() != game::ObjectType::PLAYER) continue;
                            if (guid == gameHandler->getPlayerGuid()) continue;
                            if (gameHandler->getEntityGuildId(guid) != guildId) continue;
                            std::array<uint32_t, 19> displayIds{};
                            std::array<uint8_t, 19> invTypes{};
                            if (gameHandler->getOtherPlayerEquipment(guid, displayIds, invTypes)) {
                                entitySpawner_->queuePlayerEquipment(guid, displayIds, invTypes);
                            }
                        }
                    }
                });
            }
            // Load quest marker models
            loadQuestMarkerModels();
            break;
        }
        case AppState::DISCONNECTED:
            // Back to auth
            break;
    }
}

bool Application::setAssetExpansionOverride(const std::string& id) {
    if (id.empty() || id == "legacy") {
        assetExpansionOverrideId_ = id;
        return true;
    }
    if (!expansionRegistry_) return false;
    const auto* profile = expansionRegistry_->getProfile(id);
    if (!profile || !std::filesystem::exists(profile->dataPath + "/manifest.json")) {
        LOG_WARNING("Cannot select asset profile '", id,
                    "': no extracted manifest is available");
        return false;
    }
    assetExpansionOverrideId_ = id;
    return true;
}

/// Loads the four things that make a protocol profile: its opcode table, its
/// update field table, the packet parsers built for it, and its DBC layouts.
///
/// Read at startup and again whenever the expansion changes, and each of those
/// had its own copy. A table added to one and not the other is invisible until
/// somebody switches expansion, or until somebody does not: the fault appears
/// on exactly one of the two paths, and which one depends on which copy was
/// edited.
///
/// Each table is set active as it loads, because a failed load leaves the
/// previous expansion's table in place rather than none at all, and a wrong
/// table reads better than a null one.
void Application::loadExpansionTables(const game::ExpansionProfile& profile) {
    if (!gameHandler) return;

    const std::string opcodesPath = profile.dataPath + "/opcodes.json";
    if (!gameHandler->getOpcodeTable().loadFromJson(opcodesPath)) {
        LOG_ERROR("Failed to load opcodes from ", opcodesPath);
    }
    game::setActiveOpcodeTable(&gameHandler->getOpcodeTable());

    const std::string updateFieldsPath = profile.dataPath + "/update_fields.json";
    if (!gameHandler->getUpdateFieldTable().loadFromJson(updateFieldsPath)) {
        LOG_ERROR("Failed to load update fields from ", updateFieldsPath);
    }
    game::setActiveUpdateFieldTable(&gameHandler->getUpdateFieldTable());

    // An id with no parser set is a profile this build cannot read the wire
    // for. It still runs, on WotLK's parsers, because refusing to start would
    // break a realm running a hand-written profile that happens to be close
    // enough - but it says so, which is the half that was missing.
    auto packetParsers = game::createPacketParsers(profile.id);
    if (!packetParsers) {
        LOG_ERROR("No packet parsers for expansion '", profile.id,
                  "'. Falling back to WotLK, which will misparse movement and "
                  "update-object against any realm that is not 3.3.5a");
        packetParsers = std::make_unique<game::WotlkPacketParsers>();
    }
    gameHandler->setPacketParsers(std::move(packetParsers));

    if (dbcLayout_) {
        const std::string dbcLayoutsPath = profile.dataPath + "/dbc_layouts.json";
        if (!dbcLayout_->loadFromJson(dbcLayoutsPath)) {
            LOG_ERROR("Failed to load DBC layouts from ", dbcLayoutsPath);
        }
        pipeline::setActiveDBCLayout(dbcLayout_.get());
    }
}

void Application::reloadExpansionData() {
    if (!expansionRegistry_ || !gameHandler) return;
    auto* profile = expansionRegistry_->getActive();
    if (!profile) return;

    LOG_INFO("Reloading expansion data for: ", profile->name);

    loadExpansionTables(*profile);

    // Update expansion data path for CSV DBC lookups and clear DBC cache
    if (assetManager && !profile->dataPath.empty()) {
        const char* dataPathEnv = std::getenv("WOW_DATA_PATH");
        const std::string baseDataPath = dataPathEnv ? dataPathEnv : "./Data";
        const game::ExpansionProfile* assetProfile = profile;
        if (!assetExpansionOverrideId_.empty() &&
            assetExpansionOverrideId_ != "legacy") {
            if (const auto* selected = expansionRegistry_->getProfile(assetExpansionOverrideId_)) {
                assetProfile = selected;
            }
        }
        const std::string assetManifest = assetProfile->dataPath + "/manifest.json";
        const bool useLegacyAssets = assetExpansionOverrideId_ == "legacy";
        const std::string desiredAssetPath = !useLegacyAssets &&
                                                  std::filesystem::exists(assetManifest)
            ? assetProfile->dataPath
            : baseDataPath;
        if (desiredAssetPath != assetManager->getDataPath() &&
            assetManager->switchDataPath(desiredAssetPath) &&
            desiredAssetPath != baseDataPath) {
            assetManager->setBaseFallbackPath(baseDataPath, assetProfile->id);
        }
        LOG_INFO("Protocol profile '", profile->id, "' using asset source '",
                 useLegacyAssets ? std::string("legacy") : assetProfile->id, "'");
        assetManager->setExpansionDataPath(profile->dataPath);
        assetManager->clearDBCCache();
    }

    // Reset map name cache so it reloads from new expansion's Map.dbc
    if (worldLoader_) worldLoader_->resetMapNameCache();

    // Reset game handler DBC caches so they reload from new expansion data
    if (gameHandler) {
        gameHandler->resetDbcCaches();
    }

    // Rebuild creature display lookups with the new expansion's DBC layout
    if (entitySpawner_) entitySpawner_->rebuildLookups();
}

/// The world connection dropped under us.
///
/// Nothing watched for it. WorldState::DISCONNECTED was reached and both of the
/// AppState::DISCONNECTED arms were empty comments, so the client stayed in a
/// world it was no longer connected to - standing in a frozen scene, with the
/// only clue a warning in a log that is not shown.
///
/// The same path a logout takes, so the world is torn down the way it is meant
/// to be, and the reason is put on the login screen where WoW puts it.
void Application::handleWorldDisconnect() {
    if (state != AppState::IN_GAME) return;
    LOG_WARNING("Disconnected from the world server; returning to login");

    disconnectNotice_ = "You have been disconnected from the server.";
    logoutToLogin();
}

void Application::logoutToLogin() {
    leaveWorld(LeaveWorldTo::Login);
}

void Application::logoutToCharacterSelect() {
    leaveWorld(LeaveWorldTo::CharacterSelect);
}

void Application::leaveWorld(LeaveWorldTo destination) {
    if (renderingFrame_) {
        if (!leaveWorldPending_) {
            LOG_INFO("Leaving the world requested during render; deferring until frame completes");
        }
        // A lost connection outranks a logout still waiting for its frame.
        if (!leaveWorldPending_ || destination == LeaveWorldTo::Login) leaveWorldPending_ = destination;
        return;
    }

    performLeaveWorld(destination);
}

void Application::processDeferredLeaveWorld() {
    if (!leaveWorldPending_) return;
    const LeaveWorldTo destination = *leaveWorldPending_;
    leaveWorldPending_.reset();
    performLeaveWorld(destination);
}

void Application::unloadInterface() {
    if (addonManager_ && addonsLoaded_) {
        addonManager_->fireEvent("PLAYER_LEAVING_WORLD");
        // Saves the saved variables on its way out, so this has to run while
        // the outgoing character is still the one named - the per-character
        // files are keyed by that name, and writing them after it changed
        // would put one character's variables in another's file.
        addonManager_->unloadAll();
        // And now it goes, so nothing can be written under it by accident.
        // The next world entry sets the name of whoever logged in before it
        // loads anything; an unset name skips the per-character files rather
        // than guessing at one.
        addonManager_->setCharacterName("");
    }
    // Reset C++ action bar page alongside Lua's __WoweeActionBarPage so /reload,
    // logout, and character switches never leave keyboard hotkeys on a stale page.
    if (uiManager) uiManager->getGameScreen().actionBarPanel().setMainActionBarPage(1);
    for (auto& [id, view] : unitModels_) {
        if (view) view->shutdown(renderer.get());
    }
    unitModels_.clear();
    addonsLoaded_ = false;
}

void Application::performLeaveWorld(LeaveWorldTo destination) {
    LOG_INFO("Leaving the world to ", destination == LeaveWorldTo::Login ? "the login screen" : "character select");

    // The interface leaves the world with the character that was wearing it.
    //
    // Here rather than at character select, which is where this used to
    // happen: leaving it standing until then meant the interface outlived the
    // session it belonged to, dormant but intact, and another account or
    // character logged in to would have found it.
    //
    // Before the disconnect below, so PLAYER_LEAVING_WORLD reaches handlers
    // while there is still a world for them to ask about, which is what the
    // event is for.
    unloadInterface();

    // Disconnect TransportManager from WMORenderer and clear map-local transport
    // and equipment tracking before tearing down the world.
    if (gameHandler) {
        gameHandler->clearPlayerTransport();
        if (auto* tm = gameHandler->getTransportManager()) {
            tm->setWMORenderer(nullptr);
            tm->clearTransports();
        }
        gameHandler->resetEquipmentDirtyTracking();
    }

    if (gameHandler) {
        if (destination == LeaveWorldTo::Login) {
            gameHandler->disconnect();
            if (uiManager) {
                uiManager->getGameScreen().getSettingsPanel().resetStartupLatches();
            }
        } else {
            gameHandler->returnToCharacterSelect();
        }
    }

    // --- Per-session flags ---
    npcsSpawned = false;
    playerCharacterSpawned = false;
    if (appearanceComposer_) appearanceComposer_->resetServerSheathState();
    wasAutoAttacking_ = false;
    if (worldLoader_) worldLoader_->resetLoadedMap();
    if (worldEntryCallbacks_) worldEntryCallbacks_->resetState();
    facingSendCooldown_ = 0.0f;
    idleYawned_ = false;
    if (renderer && renderer->getAnimationController()) {
        renderer->getAnimationController()->setCharging(false);
    }

    // --- Player identity ---
    spawnedPlayerGuid_ = 0;
    spawnedAppearanceBytes_ = 0;
    spawnedFacialFeatures_ = 0;

    if (renderer && renderer->getVkContext() && !renderer->getVkContext()->isDeviceLost()) {
        LOG_DEBUG("Waiting for GPU idle before logout scene cleanup...");
        vkDeviceWaitIdle(renderer->getVkContext()->getDevice());
    }

    // --- Reset all EntitySpawner state (mount, creatures, players, GOs, queues, caches) ---
    if (entitySpawner_) entitySpawner_->resetAllState();

    world.reset();

    if (renderer) {
        renderer->resetCombatVisualState();
        // Full clear of character and world geometry renderers (instances,
        // models, textures, and descriptor pools), matching cross-map teardown
        // in WorldLoader::loadOnlineWorldTerrain so relogging starts clean
        // without needing a destructive cleanup pass after initial spawns arrive.
        if (auto* charRenderer = renderer->getCharacterRenderer()) {
            charRenderer->clear();
        }
        if (auto* wmo = renderer->getWMORenderer()) {
            wmo->clearAll();
        }
        if (auto* m2 = renderer->getM2Renderer()) {
            m2->clear();
        }
        // Clear terrain tile tracking + water surfaces so next world entry starts fresh.
        // softReset() rather than a full teardown: it clears the tile data
        // without blocking on worker thread joins.
        if (auto* terrain = renderer->getTerrainManager()) {
            terrain->softReset();
        }
        if (auto* questMarkers = renderer->getQuestMarkerRenderer()) {
            questMarkers->clear();
        }
        if (auto* footprints = renderer->getFootprintRenderer()) {
            footprints->clear();
        }
        if (auto* ac = renderer->getAnimationController()) ac->clearMount();
        renderer->setCharacterFollow(0);
        if (auto* music = audioCoordinator_ ? audioCoordinator_->getMusicManager() : nullptr) {
            music->stopMusic(0.0f);
        }
    }

    if (destination == LeaveWorldTo::CharacterSelect) {
        // Selection starts from the saved last character again, as at login.
        if (uiManager) uiManager->getCharacterScreen().reset();
        setState(AppState::CHARACTER_SELECTION);
        return;
    }

    // Clear stale realm/character selection so switching servers starts fresh
    if (uiManager) {
        uiManager->getRealmScreen().reset();
        uiManager->getCharacterScreen().reset();
    }
    setState(AppState::AUTHENTICATION);

    // Said on the screen the player lands on, because there is nowhere to say
    // it on the way out: the world is being torn down as this runs.
    if (!disconnectNotice_.empty() && uiManager) {
        uiManager->getAuthScreen().setStatus(disconnectNotice_, true, /*prominent=*/true);
        disconnectNotice_.clear();
    }
}

// One frame of being in the world.
//
// The largest arm of update()'s state switch by a wide margin: input, the
// camera, the entity syncs that keep render instances on top of what the server
// says, the quest markers, the sheathe toggle, the spawn retries.
//
// updateCheckpoint travels by reference because the caller's catch reports it:
// an exception here has to say where here was.
// Everything the server says about how the player moves, handed to the camera.
//
namespace {

void syncServerSpeedsToCamera(rendering::Renderer* renderer,
                              game::GameHandler* gameHandler,
                              core::EntitySpawner* entitySpawner,
                              bool playerCharacterSpawned) {
    if (!renderer || !gameHandler || !renderer->getCameraController()) return;
    auto* cam = renderer->getCameraController();
    cam->setRunSpeedOverride(gameHandler->getServerRunSpeed());
    cam->setWalkSpeedOverride(gameHandler->getServerWalkSpeed());
    cam->setAutoFollowTargetMotion(
        gameHandler->isFollowTargetMoving(),
        gameHandler->isFollowTargetWalking());
    cam->setReportedSwimming(gameHandler->isSwimming());
    cam->setSwimSpeedOverride(gameHandler->getServerSwimSpeed());
    if (game::isActiveExpansion("tbc") && playerCharacterSpawned && entitySpawner) {
        cam->setSwimmingDepth(entitySpawner->getPlayerSwimmingDepth());
    }
    cam->setSwimBackSpeedOverride(gameHandler->getServerSwimBackSpeed());
    cam->setFlightSpeedOverride(gameHandler->getServerFlightSpeed());
    cam->setFlightBackSpeedOverride(gameHandler->getServerFlightBackSpeed());
    cam->setRunBackSpeedOverride(gameHandler->getServerRunBackSpeed());
    cam->setTurnRateOverride(gameHandler->getServerTurnRate());
    cam->setMovementRooted(gameHandler->isPlayerRooted());
    {
        const bool held = !gameHandler->isServerMovementAllowed();
        const bool splineActive = gameHandler->isPlayerServerSplineActive();
        // An unreleased corpse receives SMSG_FORCE_MOVE_ROOT (not CLIENT_CONTROL_UPDATE),
        // which only blocks translation while leaving turning unlocked (e.g. Frost Nova,
        // Spirit of Redemption). Once dead (HP == 0, not yet released as a ghost), lock
        // both movement and facing so camera orbit cannot spin the corpse.
        const bool deadCorpse = gameHandler->isPlayerDead() && !gameHandler->isPlayerGhost();
        const bool serverControlled = held || splineActive || deadCorpse;
        auto self = gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid());
        const bool splineMoving = (held || splineActive) && self && self->isActivelyMoving();
        const float splineSpeed = splineMoving ? self->getLocomotionSpeed() : 0.0f;
        const float walkSpeed = gameHandler->getServerWalkSpeed();
        const float runSpeed = gameHandler->getServerRunSpeed();
        const bool running = std::abs(splineSpeed - runSpeed) < std::abs(splineSpeed - walkSpeed);
        cam->setServerControlled(serverControlled, splineMoving, running, splineSpeed);
        if (auto* ac = renderer->getAnimationController()) {
            const bool fastChargeSpline = splineActive && splineMoving &&
                                          splineSpeed > std::max(runSpeed, 7.0f) * 1.5f;
            if (ac->isCharging() != fastChargeSpline) {
                ac->setCharging(fastChargeSpline);
            }
        }
    }
    cam->setGravityDisabled(gameHandler->isGravityDisabled());
    cam->setFeatherFallActive(gameHandler->isFeatherFalling());
    cam->setWaterWalkActive(gameHandler->isWaterWalking());
    cam->setFlyingActive(gameHandler->canFly());
    gameHandler->setFlightAirborne(cam->isFlightAirborne());
    cam->setHoverActive(gameHandler->isHovering());

    if (gameHandler->isPlayerFlying()) {
        const float pitchRad = cam->getFlightPitchRad();
        gameHandler->setMovementPitch(pitchRad);
        if (gameHandler->isMounted()) {
            if (auto* ac = renderer->getAnimationController()) ac->setMountPitchRoll(pitchRad, 0.0f);
        }
    } else if (gameHandler->isSwimming()) {
        gameHandler->setMovementPitch(cam->getSwimPitchRad());
    } else if (gameHandler->isMounted()) {
        if (auto* ac = renderer->getAnimationController()) ac->setMountPitchRoll(0.0f, 0.0f);
    }
}

} // namespace

// Run, walk, swim, flight and turn speeds, rooting, gravity, feather fall,
// water walking, and which of them the current mount, taxi or transport
// overrides. The camera owns the movement, so this is where the server's word
// about it lands.
void Application::syncWMOTransportRideState() {
    auto* tm = gameHandler->getTransportManager();
    auto* tr = tm ? tm->getTransport(gameHandler->getPlayerTransportGuid()) : nullptr;
    auto* cameraController = renderer->getCameraController();
    if (tr) {
        const uint64_t transportGuid = gameHandler->getPlayerTransportGuid();
        const uint32_t mapId = gameHandler->getCurrentMapId();
        const float currentTransYawDeg = tr->renderYawDeg();
        glm::vec3 localOffset = gameHandler->getPlayerTransportOffset();
        const glm::vec3 tentativeRender = renderer->getCharacterPosition();

        const bool sameRideFrame = hasWMORideLock_ &&
            lastWMORideTransportGuid_ == transportGuid &&
            lastWMORideMapId_ == mapId &&
            lastWMORidePoseEpoch_ == tr->poseEpoch;
        if (!sameRideFrame && !tr->isM2) {
            deckFloorPending_ = true;
        }
        if (sameRideFrame && cameraController) {
            const float deltaYawDeg = std::remainder(
                currentTransYawDeg - lastWMORideTransportYawDeg_, 360.0f);
            cameraController->applyTransportYawDelta(deltaYawDeg);

            const glm::vec3 localMotion =
                tentativeRender - lastWMORideLockedRender_;
            if (cameraController->isMoving()) {
                const glm::vec3 localHoriz = glm::mat3(lastWMORideInvTransform_) *
                    glm::vec3(localMotion.x, localMotion.y, 0.0f);
                localOffset.x += localHoriz.x;
                localOffset.y += localHoriz.y;
            }
            if (!cameraController->isGrounded()) {
                const glm::vec3 localVert = glm::mat3(lastWMORideInvTransform_) *
                    glm::vec3(0.0f, 0.0f, localMotion.z);
                localOffset += localVert;
            }
        }

        const glm::vec3 expectedRender(
            tr->transform * glm::vec4(localOffset, 1.0f));
        glm::vec3 intendedRender = expectedRender;

        if (!tr->isM2 && cameraController && !cameraController->isJumping()) {
            const glm::vec3 intendedCanonical =
                core::coords::renderToCanonical(intendedRender);
            const auto deckFloor = tm->getTransportDeckFloorHeight(
                transportGuid, intendedCanonical);
            if (deckFloor && intendedRender.z >= *deckFloor - 3.0f &&
                intendedRender.z <= *deckFloor + 0.35f) {
                intendedRender.z = *deckFloor + 0.10f;
                cameraController->suppressVerticalPhysics();
                deckFloorPending_ = false;
            } else if (deckFloorPending_ &&
                       !tm->isTransportCollisionReady(transportGuid)) {
                intendedRender = expectedRender;
                cameraController->suppressVerticalPhysics();
            } else if (deckFloorPending_) {
                deckFloorPending_ = false;
            }
        }

        localOffset = glm::vec3(
            tr->invTransform * glm::vec4(intendedRender, 1.0f));
        gameHandler->setPlayerTransportOffset(localOffset);
        lastWMORideInvTransform_ = tr->invTransform;
        lastWMORideTransportYawDeg_ = currentTransYawDeg;
        lastWMORidePoseEpoch_ = tr->poseEpoch;
    }

    glm::vec3 canonical = gameHandler->getComposedWorldPosition();
    glm::vec3 renderPos = core::coords::canonicalToRender(canonical);
    renderer->getCharacterPosition() = renderPos;
    lastWMORideLockedRender_ = renderPos;
    hasWMORideLock_ = tr != nullptr;
    lastWMORideTransportGuid_ = gameHandler->getPlayerTransportGuid();
    lastWMORideMapId_ = gameHandler->getCurrentMapId();
    gameHandler->setPosition(canonical.x, canonical.y, canonical.z);
    if (cameraController) {
        if (!cameraController->isServerControlled()) {
            const float characterYaw = cameraController->getFacingYaw();
            renderer->setCharacterYaw(characterYaw);
            gameHandler->setOrientation(
                core::coords::characterYawDegToCanonical(characterYaw));
        }
        if (glm::vec3* followTarget = cameraController->getFollowTargetMutable()) {
            *followTarget = renderPos;
        }
    }
    if (auto* movement = gameHandler->getMovementHandler()) {
        movement->recordPhysicsSample(movement->previousFrameStartMs());
        movement->releaseHeldBody();
        movement->sendDueHeartbeats();
    }
    gameHandler->updateM2TransportBoarding(canonical);
}

void Application::applyServerMovementState(float deltaTime) {
    syncServerSpeedsToCamera(renderer.get(), gameHandler.get(),
                             entitySpawner_.get(), playerCharacterSpawned);

    bool onTaxi = gameHandler &&
                  (gameHandler->isOnTaxiFlight() ||
                   gameHandler->isTaxiMountActive() ||
                   gameHandler->isTaxiActivationPending());
    // Deliberately narrower than onTaxi: only true once the flight is
    // actually happening (mounted/flying), not merely pending a reply.
    // A rejected CMSG_ACTIVATETAXI sets isTaxiActivationPending() true
    // for one or two frames and then clears it - if that alone counted
    // as "was taxiing", the landing clamp below would arm on every
    // rejected activation and snap the player onto whatever floor
    // candidate is closest to their current (never-actually-flown-from)
    // position, exactly as if a real flight had just landed. Live-hit
    // this at Booty Bay (multi-level WMO): a rejected activation while
    // standing on the upper platform snapped the character down to the
    // level below, with a "Cannot take that flight path" chat message
    // and zero actual movement in between.
    bool actuallyFlying = gameHandler &&
                          (gameHandler->isOnTaxiFlight() ||
                           gameHandler->isTaxiMountActive());
    bool onTransportNow = gameHandler && gameHandler->isOnTransport();
    // Clear stale client-side transport state when the tracked transport no longer exists.
    if (onTransportNow && gameHandler->getTransportManager()) {
        auto* currentTracked = gameHandler->getTransportManager()->getTransport(
            gameHandler->getPlayerTransportGuid());
        if (!currentTracked) {
            gameHandler->clearPlayerTransport();
            onTransportNow = false;
        }
    }
    // M2 transports (trams) use position-delta approach: player keeps normal
    // movement and the transport's frame-to-frame delta is applied on top.
    // Only WMO transports (ships) use full external-driven mode.
    bool isM2Transport = false;
    if (onTransportNow && gameHandler->getTransportManager()) {
        auto* tr = gameHandler->getTransportManager()->getTransport(gameHandler->getPlayerTransportGuid());
        isM2Transport = (tr && tr->isM2);
    }
    bool onWMOTransport = onTransportNow && !isM2Transport;
    if (worldEntryCallbacks_ && worldEntryCallbacks_->getWorldEntryMovementGraceTimer() > 0.0f) {
        worldEntryCallbacks_->setWorldEntryMovementGraceTimer(
            worldEntryCallbacks_->getWorldEntryMovementGraceTimer() - deltaTime);
        // Clear stale movement from before teleport each frame
        // until grace period expires (keys may still be held)
        if (renderer && renderer->getCameraController())
            renderer->getCameraController()->clearMovementInputs();
    }
    // Hearth teleport: delegated to WorldEntryCallbackHandler
    if (worldEntryCallbacks_) {
        worldEntryCallbacks_->update(deltaTime);
    }
    if (renderer && renderer->getCameraController()) {
    // A ship carries the player's reference frame, but it must not
    // freeze local controls like a taxi flight. On-deck walking is
    // folded into the transport-local offset in the sync block below.
    const bool externallyDrivenMotion = onTaxi;
    // Keep physics frozen (externalFollow) during landing clamp when terrain
    // hasn't loaded yet - prevents gravity from pulling player through void.
    bool hearthFreeze = worldEntryCallbacks_ && worldEntryCallbacks_->isHearthTeleportPending();
    const bool transportTransferFreeze = gameHandler &&
        gameHandler->hasPendingPlayerTransportWorldTransfer();
    bool landingClampActive = !onTaxi && worldEntryCallbacks_ && worldEntryCallbacks_->getTaxiLandingClampTimer() > 0.0f &&
                              worldEntryCallbacks_->getWorldEntryMovementGraceTimer() <= 0.0f &&
                              !gameHandler->isMounted();
    updatePossession();
    const bool possessing = gameHandler && gameHandler->getPossessedGuid() != 0 && possessedBody_ == 0;
    if (possessing) renderer->getCameraController()->clearMovementInputs();
    renderer->getCameraController()->setExternalFollow(
        externallyDrivenMotion || landingClampActive || hearthFreeze ||
        transportTransferFreeze || deckFloorPending_ || possessing);
    renderer->getCameraController()->setExternalMoving(externallyDrivenMotion);
    if (externallyDrivenMotion) {
        // Drop any stale local movement toggles while server drives taxi motion.
        renderer->getCameraController()->clearMovementInputs();
        if (worldEntryCallbacks_) worldEntryCallbacks_->setTaxiLandingClampTimer(0.0f);
    }
    if (worldEntryCallbacks_ && worldEntryCallbacks_->getLastTaxiFlight() && !onTaxi) {
        renderer->getCameraController()->clearMovementInputs();
        // Keep clamping until terrain loads at landing position.
        // Timer only counts down once a valid floor is found.
        if (worldEntryCallbacks_) {
            worldEntryCallbacks_->setTaxiLandingClampTimer(2.0f);
            // Capture where the flight itself left the player, before terrain/WMO
            // streaming has a chance to move things around - this is the ground
            // truth the floor-selection below picks the closest candidate to.
            if (renderer) {
                worldEntryCallbacks_->setTaxiLandingReferenceZ(renderer->getCharacterPosition().z);
            }
        }
    }
    if (landingClampActive) {
        if (renderer && gameHandler) {
            glm::vec3 p = renderer->getCharacterPosition();
            std::optional<float> terrainFloor;
            std::optional<float> wmoFloor;
            std::optional<float> m2Floor;
            if (renderer->getTerrainManager()) {
                terrainFloor = renderer->getTerrainManager()->getHeightAt(p.x, p.y);
            }
            // Ground truth for this landing: where the flight itself left
            // the player, captured once when the clamp armed. Both the probe
            // height and the candidate selection below key off it.
            const float referenceZ = worldEntryCallbacks_
                ? worldEntryCallbacks_->getTaxiLandingReferenceZ() : p.z;

            // Probe from a height that does not move, because this clamp
            // rewrites p.z every frame and the structure query only looks
            // for candidates within roughly ten yards of where it is asked.
            //
            // Probing p.z + 40 therefore only found a floor while the
            // player was still far below it. Snapping them onto it lifted
            // the probe out of range, the floor stopped being reported, the
            // clamp fell back to terrain and dropped them again - landing
            // at Booty Bay flip-flopped between the WMO deck at 36.5 and
            // the terrain at 4.5 twelve times over, and whichever the last
            // frame chose is where the player was abandoned as the timer
            // ran out, which is how they ended up thrown up and then under
            // the structure.
            //
            // referenceZ is captured once when the clamp arms, from where
            // the flight itself left the player, and is already the value
            // the selection below measures candidates against. Anchoring
            // the probe to it keeps the candidate set the same every frame,
            // so the choice is stable and the streaming re-query it exists
            // for still works.
            constexpr float kLandingProbeAbove = 2.0f;
            const float probeZ = referenceZ + kLandingProbeAbove;
            if (renderer->getWMORenderer()) {
                wmoFloor = renderer->getWMORenderer()->getFloorHeight(p.x, p.y, probeZ);
            }
            if (renderer->getM2Renderer()) {
                // Include M2 floors (bridges/platforms) in landing recovery.
                m2Floor = renderer->getM2Renderer()->getFloorHeight(p.x, p.y, probeZ);
            }

            // Pick whichever floor candidate is closest to where the taxi flight
            // itself left the player, rather than unconditionally preferring
            // WMO/M2 over terrain. Unconditionally preferring WMO/M2 fixed
            // underground landings (terrain has no notion of being underground -
            // e.g. a WMO tunnel beneath a mountain, like Ironforge's flight point,
            // where terrainFloor=769 the mountain surface beat the correct
            // wmoFloor=502 the tunnel floor with "highest wins"), but could just as
            // easily snap an *outdoor* landing down onto an unrelated structure
            // sitting underneath it. referenceZ - captured once when the clamp
            // armed, from wherever the flight simulation actually left the player -
            // is ground truth for which candidate is plausible.
            std::optional<float> targetFloor;
            const char* pickedFrom = "none";
            float bestDist = std::numeric_limits<float>::max();
            const std::pair<std::optional<float>, const char*> floorCandidates[] = {
                {wmoFloor, "wmo"}, {m2Floor, "m2"}, {terrainFloor, "terrain"}};
            for (const auto& [candidate, name] : floorCandidates) {
                if (!candidate) continue;
                float dist = std::abs(*candidate - referenceZ);
                if (dist < bestDist) {
                    bestDist = dist;
                    targetFloor = candidate;
                    pickedFrom = name;
                }
            }

            LOG_INFO("Taxi landing clamp: pos=(", p.x, ", ", p.y, ", ", p.z, ") ",
                     "referenceZ=", referenceZ, " probeZ=", probeZ, " ",
                     "terrainFloor=", terrainFloor ? std::to_string(*terrainFloor) : "none", " ",
                     "wmoFloor=", wmoFloor ? std::to_string(*wmoFloor) : "none", " ",
                     "m2Floor=", m2Floor ? std::to_string(*m2Floor) : "none", " ",
                     "picked=", pickedFrom, " ",
                     "timer=", worldEntryCallbacks_ ? worldEntryCallbacks_->getTaxiLandingClampTimer() : 0.0f);

            if (targetFloor) {
                // Floor found - snap player to it and start countdown to release
                float targetZ = *targetFloor + 0.10f;
                if (std::abs(p.z - targetZ) > 0.05f) {
                    LOG_INFO("Taxi landing clamp: snapping z ", p.z, " -> ", targetZ,
                             " (source=", pickedFrom, ")");
                    p.z = targetZ;
                    renderer->getCharacterPosition() = p;
                    glm::vec3 canonical = core::coords::renderToCanonical(p);
                    gameHandler->setPosition(canonical.x, canonical.y, canonical.z);
                    gameHandler->sendMovement(game::Opcode::MSG_MOVE_HEARTBEAT);
                }
                float clampTimer = worldEntryCallbacks_ ? worldEntryCallbacks_->getTaxiLandingClampTimer() : 0.0f;
                clampTimer -= deltaTime;
                if (worldEntryCallbacks_) worldEntryCallbacks_->setTaxiLandingClampTimer(clampTimer);
            }
            // No floor found: don't decrement timer, keep player frozen until terrain loads
        }
    }
    bool idleOrbit = renderer->getCameraController()->isIdleOrbit();
    if (idleOrbit && !idleYawned_ && renderer) {
        if (auto* ac = renderer->getAnimationController()) ac->playEmote("yawn");
        idleYawned_ = true;
    } else if (!idleOrbit) {
        idleYawned_ = false;
    }
    }
    if (renderer) {
        if (auto* ac = renderer->getAnimationController()) ac->setTaxiFlight(onTaxi);
        // Round to the character's face while the barber has them in the chair,
        // and back to the player's own view when either ends.
        //
        // Reconciled here rather than on the packet that seats them, because
        // the seat and the shop arrive in either order - they are two packets
        // sent together - and a view set from whichever came first would have
        // been set on half the story.
        if (auto* cam = renderer->getCameraController()) {
            cam->setBarberShopView(gameHandler && gameHandler->isBarberShopOpen() &&
                                   cam->isSeatedInChair());
        }
    }
    if (renderer && renderer->getTerrainManager()) {
    renderer->getTerrainManager()->setStreamingEnabled(true);
    // Taxi flights move fast (32 u/s) - load further ahead so terrain is ready
    // before the camera arrives.  Keep updates frequent to spot new tiles early.
    renderer->getTerrainManager()->setUpdateInterval(onTaxi ? 0.033f : 0.033f);
    const int configuredLoadRadius = renderer->getTerrainLoadRadius();
    const int configuredUnloadRadius = renderer->getTerrainUnloadRadius();
    renderer->getTerrainManager()->setLoadRadius(
        onTaxi ? std::max(8, configuredLoadRadius) : configuredLoadRadius);
    renderer->getTerrainManager()->setUnloadRadius(
        onTaxi ? std::max(12, configuredUnloadRadius) : configuredUnloadRadius);
    renderer->getTerrainManager()->setTaxiStreamingMode(onTaxi);
    }
    if (worldEntryCallbacks_) worldEntryCallbacks_->setLastTaxiFlight(actuallyFlying);

    // Sync character render position ↔ canonical WoW coords each frame
    if (renderer && gameHandler) {
    // For position sync branching, only WMO transports use the dedicated
    // onTransport branch. M2 transports use the normal movement else branch
    // with a position-delta correction applied on top.
    bool onTransport = onWMOTransport;

    static bool wasOnTransport = false;
    bool onTransportNowDbg = gameHandler->isOnTransport();
    if (onTransportNowDbg != wasOnTransport) {
        // At warning, not debug. Whether the player is attached to a transport
        // decides which movement branch runs, and "the zeppelin leaves without
        // me" has no other symptom - the transport moves, the player does not,
        // and nothing anywhere says whether the attachment was ever made.
        LOG_WARNING("Transport state changed: onTransport=", onTransportNowDbg,
                 " isM2=", isM2Transport,
                 " guid=0x", std::hex, gameHandler->getPlayerTransportGuid(), std::dec);
        wasOnTransport = onTransportNowDbg;
    }

    if (onTaxi) {
        auto playerEntity = gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid());
        glm::vec3 canonical(0.0f);
        bool haveCanonical = false;
        if (playerEntity) {
            canonical = glm::vec3(playerEntity->getX(), playerEntity->getY(), playerEntity->getZ());
            haveCanonical = true;
        } else {
            // Fallback for brief entity gaps during taxi start/updates:
            // movementInfo is still updated by client taxi simulation.
            const auto& move = gameHandler->getMovementInfo();
            canonical = glm::vec3(move.x, move.y, move.z);
            haveCanonical = true;
        }
        if (haveCanonical) {
            glm::vec3 renderPos = core::coords::canonicalToRender(canonical);
            renderer->getCharacterPosition() = renderPos;
            if (renderer->getCameraController()) {
                glm::vec3* followTarget = renderer->getCameraController()->getFollowTargetMutable();
                if (followTarget) {
                    *followTarget = renderPos;
                }
            }
        }
    } else if (onTransport) {
        syncWMOTransportRideState();
    } else {
        hasWMORideLock_ = false;
        lastWMORideTransportGuid_ = 0;
        lastWMORideMapId_ = 0xFFFFFFFFu;
        lastWMORidePoseEpoch_ = 0;
        deckFloorPending_ = false;
        glm::vec3 renderPos = renderer->getCharacterPosition();

        // Held or propelled by the server (fear/confuse/charm or Charge/Intercept
        // SMSG_MONSTER_MOVE spline, plus the completion frame where the final
        // waypoint lands). Ground splines project onto the local floor surface
        // and suppress vertical fall integration so 27 yd/s slopes never clip
        // into hills or launch airborne into a fake MSG_MOVE_FALL_LAND.
        uint32_t landedSplineFlags = 0;
        auto* movement = gameHandler->getMovementHandler();
        const bool splineJustLanded =
            movement && movement->consumePlayerServerSplineLanding(landedSplineFlags);
        // An unreleased corpse is server controlled only to lock its input and facing: the
        // server moves it by teleport (a summon, a GM, the agent episode reset), which sets
        // the movement position and not the entity's. Taking the entity's position here put
        // the character back on the spot it died on after such a teleport.
        const bool deadCorpse = gameHandler->isPlayerDead() && !gameHandler->isPlayerGhost();
        const bool serverDrivenNow =
            (renderer->getCameraController() &&
             renderer->getCameraController()->isServerControlled() && !deadCorpse) ||
            splineJustLanded;
        if (serverDrivenNow) {
            if (auto self = gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid())) {
                const glm::vec3 prevRender = renderPos;
                const glm::vec3 canonicalNow = self->isActivelyMoving()
                    ? glm::vec3(self->getX(), self->getY(), self->getZ())
                    : glm::vec3(self->getLatestX(), self->getLatestY(), self->getLatestZ());
                const glm::vec3 splineRender = core::coords::canonicalToRender(canonicalNow);
                renderPos.x = splineRender.x;
                renderPos.y = splineRender.y;
                const uint32_t splineFlags = splineJustLanded
                    ? landedSplineFlags
                    : self->serverSplineFlags();
                constexpr uint32_t kSplineFallingOrFlying = 0x002u | 0x200u;
                if ((splineFlags & kSplineFallingOrFlying) == 0 &&
                    !gameHandler->isPlayerFlying() && !gameHandler->isSwimming()) {
                    if (auto floorZ = movingEntityFloor(renderer.get(), splineRender, prevRender)) {
                        renderPos.z = *floorZ;
                        if (renderer->getCameraController()) {
                            renderer->getCameraController()->suppressVerticalPhysics();
                        }
                    }
                }
                renderer->getCharacterPosition() = renderPos;
                if (renderer->getCameraController()) {
                    if (glm::vec3* followTarget = renderer->getCameraController()->getFollowTargetMutable()) {
                        *followTarget = renderPos;
                    }
                }
                const float facingDeg = core::coords::canonicalToCharacterYawDeg(self->getOrientation());
                if (renderer->getCameraController()) {
                    renderer->getCameraController()->setFacingYaw(facingDeg);
                }
                renderer->setCharacterYaw(facingDeg);
                if (splineJustLanded && movement) {
                    const glm::vec3 settledCanonical = core::coords::renderToCanonical(renderPos);
                    self->setPosition(settledCanonical.x, settledCanonical.y, settledCanonical.z,
                                      self->getOrientation());
                    self->markServerSplinePosition(splineFlags);
                    movement->commitServerSplineArrival(settledCanonical, self->getOrientation());
                }
            }
        }

        // M2 transport riding: resolve in canonical space and lock once per frame.
        // This avoids visible jitter from mixed render/canonical delta application.
        if (isM2Transport && gameHandler->getTransportManager()) {
            auto* tr = gameHandler->getTransportManager()->getTransport(
                gameHandler->getPlayerTransportGuid());
            if (tr) {
                // Ride along at a fixed offset from the transport's current position
                // (set once at boarding - see GameHandler::updateM2TransportBoarding),
                // plus whatever the player has walked on the deck since then. WASD
                // input runs earlier in the frame and moves renderer's character
                // position directly; comparing that (tentativeCanonical) against
                // where *we* locked it last frame isolates just that walked delta,
                // so standing still holds a fixed deck position while active input
                // still moves the player, instead of either (a) fully locking
                // movement or (b) recomputing offset from the absolute position,
                // which is a no-op identity once fed back into
                // lockedCanonical = tr->position + offset: the character's render
                // position could never actually change due to the tram moving, so
                // riding appeared to "float" in place no matter how far the tram
                // traveled underneath.
                const bool isDeeprunTram =
                    game::TransportManager::isDeeprunTramTransport(*tr);
                glm::vec3 localOffset = gameHandler->getPlayerTransportOffset();
                const glm::vec3 tentativeCanonical = core::coords::renderToCanonical(renderPos);
                const auto* camCtrl = renderer->getCameraController();
                const bool hasMovementInput = camCtrl && camCtrl->isMoving();
                const bool isGrounded = !camCtrl || camCtrl->isGrounded();
                // Z is fully locked for the Deeprun tram, so suppress vertical
                // physics every frame to avoid accumulating fall velocity in the
                // floorless tunnel.
                if (isDeeprunTram && renderer->getCameraController()) {
                    renderer->getCameraController()->suppressVerticalPhysics();
                }
                localOffset = game::TransportManager::advanceM2RideOffset(
                    localOffset, tr->position, tentativeCanonical,
                    lastM2RideLockedCanonical_, hasM2RideLock_,
                    isDeeprunTram, hasMovementInput, isGrounded);
                gameHandler->setPlayerTransportOffset(localOffset);

                glm::vec3 lockedCanonical = tr->position + localOffset;
                renderPos = core::coords::canonicalToRender(lockedCanonical);
                renderer->getCharacterPosition() = renderPos;
                lastM2RideLockedCanonical_ = lockedCanonical;
                hasM2RideLock_ = true;
            }
        } else {
            hasM2RideLock_ = false;
        }
        if (auto* ac = renderer->getAnimationController()) {
            ac->setM2TransportRiding(hasM2RideLock_);
        }

        // Model-Z reversal probe: the floor-selection log stays
        // quiet through the reported Undercity bob, so the bob is in
        // the Z that actually reaches the character, not the floor
        // chosen for it - gravity overshooting a stable floor, or a
        // server correction blended in. This watches the committed
        // render Z for a direction flip (up-then-down or the
        // reverse) where both legs clear 0.15, the unmistakable
        // signature of a yo-yo, and names the two steps so the next
        // Undercity walk says how far and how fast it bobs and
        // whether it moves while the feet are otherwise still.
        {
            static float lastZ = renderPos.z;
            static float lastDz = 0.0f;
            static std::chrono::steady_clock::time_point lastRevLog{};
            const float dz = renderPos.z - lastZ;
            if (std::abs(dz) > 0.15f && std::abs(lastDz) > 0.15f &&
                ((dz > 0.0f) != (lastDz > 0.0f))) {
                static core::LogBudget reversalBudget(12, "Player Z reversal");
                const auto now = std::chrono::steady_clock::now();
                if (now - lastRevLog > std::chrono::milliseconds(250) &&
                    reversalBudget.take()) {
                    lastRevLog = now;
                    LOG_WARNING("Player Z reversal: z=", renderPos.z,
                                " step=", dz, " prevStep=", lastDz,
                                " grounded=",
                                renderer->getCameraController() &&
                                renderer->getCameraController()->isGrounded() ? 1 : 0,
                                " moving=",
                                renderer->getCameraController() &&
                                renderer->getCameraController()->isMoving() ? 1 : 0);
                }
            }
            if (std::abs(dz) > 0.02f) lastDz = dz;
            lastZ = renderPos.z;
        }

        glm::vec3 canonical = core::coords::renderToCanonical(renderPos);
        gameHandler->setPosition(canonical.x, canonical.y, canonical.z);

        // Sync orientation: camera yaw (degrees) → WoW orientation (radians)
        float yawDeg = renderer->getCharacterYaw();
        // Keep all game-side orientation in canonical space.
        // We historically sent serverYaw = radians(yawDeg - 90). With the new
        // canonical<->server mapping (serverYaw = PI/2 - canonicalYaw), the
        // equivalent canonical yaw is radians(180 - yawDeg).
        float canonicalYaw = core::coords::characterYawDegToCanonical(yawDeg);
        gameHandler->setOrientation(canonicalYaw);
        // Last frame's physics produced this state, integrated up to the
        // instant last frame began. Heartbeats fall due by that clock;
        // MSG_MOVE_SET_FACING is emitted causally by CameraController's
        // post-intent callback after syncing this frame's pre-step heading.
        if (auto* movement = gameHandler->getMovementHandler()) {
            movement->recordPhysicsSample(movement->previousFrameStartMs());
            movement->releaseHeldBody();
            movement->sendDueHeartbeats();
        }

        // Client-side transport board/disembark check - shared
        // with any other driver that knows the player's canonical position (see
        // GameHandler::updateM2TransportBoarding).
        if (gameHandler->getTransportManager()) {
            glm::vec3 playerCanonical = core::coords::renderToCanonical(renderPos);
            gameHandler->updateM2TransportBoarding(playerCanonical);
        }
    }
    }

    // Knockback orders of this frame's packets: flown from the body's state as
    // just recorded, so that the acknowledgement carries the position and the
    // instant the flight starts from. Build 8606's heartbeats lie on the arc
    // counted from its acknowledgement: 9.99 yd along at fall time 500 with
    // 20 yd/s (-7035.27 to -7025.28), 19.98 at 1000 (4 flights;
    // _experiments/20261124T231500Z.movement_collision_parity_round25).
    if (auto* movement = gameHandler ? gameHandler->getMovementHandler() : nullptr) {
        movement->applyPendingKnockBacks();
    }
}

// Keep the render instances on top of what the server says.
//
// A creature's model is placed once when it spawns and would stay there, while
// the target circle follows the entity - a drift between the two reads as a
// ring sliding off an NPC that never moved. Player instances need the same for
// a different reason: without it they never leave the run animation when they
// stop.
void Application::syncRenderInstancesToEntities(float deltaTime) {
    auto creatureSyncStart = std::chrono::steady_clock::now();
    if (renderer && gameHandler && renderer->getCharacterRenderer()) {
        auto* charRenderer = renderer->getCharacterRenderer();
        if (entitySpawner_) entitySpawner_->syncLocalFootprintModels();
        if (entitySpawner_ && renderer->getCharacterInstanceId() != 0) {
            if (auto self = gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid())) {
                const uint32_t drawnSelf = entitySpawner_->drawnInstanceIdForGuid(gameHandler->getPlayerGuid());
                const uint32_t auraOwner = drawnSelf ? drawnSelf : renderer->getCharacterInstanceId();
                entitySpawner_->syncUnitAuraVisuals(*self, auraOwner);
                // The aura's held animation, Stand excepted (it holds nothing).
                const auto* visuals = renderer->getSpellVisualSystem();
                const uint32_t aura = visuals ? visuals->auraStateAnimation(auraOwner)
                                              : rendering::SpellVisualSystem::kNoAnimation;
                if (auto* ac = renderer->getAnimationController()) {
                    ac->setAuraHoldAnimation(aura == rendering::SpellVisualSystem::kNoAnimation ||
                                             aura == rendering::anim::STAND ? 0 : aura);
                    ac->setStunned(aura == rendering::anim::STUN);
                }
            }
        }
        static float npcWeaponRetryTimer = 0.0f;
        npcWeaponRetryTimer += deltaTime;
        const bool npcWeaponRetryTick = (npcWeaponRetryTimer >= 1.0f);
        if (npcWeaponRetryTick) npcWeaponRetryTimer = 0.0f;
        int weaponAttachesThisTick = 0;
        glm::vec3 playerPos(0.0f);
        glm::vec3 playerRenderPos(0.0f);
        bool havePlayerPos = false;
        if (gameHandler->getPlayerGuid() != 0) {
            // The server does not continuously echo our own movement into
            // the cached player Entity. MovementInfo is the live canonical
            // position that we render and send to the server; using the
            // Entity here eventually distance-culls nearby enemies against
            // the player's old spawn position and freezes their visuals.
            const auto& movement = gameHandler->getMovementInfo();
            playerPos = glm::vec3(movement.x, movement.y, movement.z);
            playerRenderPos = core::coords::canonicalToRender(playerPos);
            havePlayerPos = true;
        }
        const float syncRadiusSq = 320.0f * 320.0f;
        auto& _creatureInstances = entitySpawner_->getCreatureInstances();
        auto& _creatureRenderPosCache = entitySpawner_->getCreatureRenderPosCache();
        auto& _creatureFlyingState = entitySpawner_->getCreatureFlyingState();
        auto& _creatureActiveEmotes = entitySpawner_->getCreatureActiveEmotes();
        auto& _creatureWasMoving = entitySpawner_->getCreatureWasMoving();
        auto& _creatureWasSwimming = entitySpawner_->getCreatureWasSwimming();
        auto& _creatureWasFlying = entitySpawner_->getCreatureWasFlying();
        auto& _creatureWasWalking = entitySpawner_->getCreatureWasWalking();
        const uint64_t currentTargetGuid = gameHandler->hasTarget()
            ? gameHandler->getTargetGuid() : 0;
        const uint64_t autoAttackGuid = gameHandler->getAutoAttackTargetGuid();
        const uint64_t interactionGuid = gameHandler->getInteractNpcGuid();
        std::erase_if(npcInteractionFacing_, [&](const auto& entry) {
            return !_creatureInstances.contains(entry.first);
        });
        npcPanelEmotes_.advance(deltaTime,
            [&](uint64_t guid, uint32_t emoteId) {
                const auto found = _creatureInstances.find(guid);
                if (found == _creatureInstances.end()) return false;
                uint32_t current = 0; float time = 0.0f, duration = 0.0f;
                return charRenderer->getAnimationState(found->second, current, time, duration) &&
                       current == rendering::AnimationController::getEmoteAnimByEmotesId(emoteId);
            },
            [&](uint64_t guid, uint32_t emoteId) {
                const uint32_t anim = rendering::AnimationController::getEmoteAnimByEmotesId(emoteId);
                if (anim == 0) {
                    LOG_WARNING("Panel emote ", emoteId, " has no Emotes.dbc animation");
                    return;
                }
                if (auto& play = gameHandler->emoteAnimCallbackRef())
                    play(guid, anim, /*isState=*/false, emoteId);
            });
        for (const auto& [guid, instanceId] : _creatureInstances) {
            auto entity = gameHandler->getEntityManager().getEntity(guid);
            if (!entity || entity->getType() != game::ObjectType::UNIT) continue;

            if (npcWeaponRetryTick &&
                weaponAttachesThisTick < EntitySpawner::MAX_WEAPON_ATTACHES_PER_TICK) {
                if (entitySpawner_->retryCreatureVirtualWeapons(guid, instanceId, 30)) {
                    weaponAttachesThisTick++;
                }
            }

            // Distance check uses getLatestX/Y/Z (server-authoritative destination) to
            // avoid false-culling entities that moved while getX/Y/Z was stale.
            // Position sync still uses getX/Y/Z to preserve smooth interpolation for
            // nearby entities; distant entities (> 150u) have planarDist≈0 anyway
            // so the renderer remains driven correctly by creatureMoveCallback_.
            glm::vec3 latestCanonical(entity->getLatestX(), entity->getLatestY(), entity->getLatestZ());
            float canonDistSq = 0.0f;
            if (havePlayerPos) {
                glm::vec3 d = latestCanonical - playerPos;
                canonDistSq = glm::dot(d, d);
                const bool activeCombatTarget =
                    guid == currentTargetGuid || guid == autoAttackGuid;
                if (canonDistSq > syncRadiusSq && !activeCombatTarget) continue;
            }

            // Use the destination position once the entity has reached its
            // target.  During the dead-reckoning overrun window getX/Y/Z
            // drifts past the destination at the last known velocity;
            // using getLatest (== moveEnd while isMoving_) avoids the
            // visible forward-drift followed by a backward snap.
            charRenderer->setLocomotionSpeed(instanceId, entity->getLocomotionSpeed());
            entitySpawner_->refreshRemoteMountScale(guid);
            const auto* creatureMount = entitySpawner_->getRemotePlayerMount(guid);
            const bool inOverrun = entity->isEntityMoving() && !entity->isActivelyMoving();
            glm::vec3 canonical(
                inOverrun ? entity->getLatestX() : entity->getX(),
                inOverrun ? entity->getLatestY() : entity->getY(),
                inOverrun ? entity->getLatestZ() : entity->getZ());
            glm::vec3 renderPos = core::coords::canonicalToRender(canonical);
            auto posIt = _creatureRenderPosCache.find(guid);
            std::optional<glm::vec3> previousRenderPos =
                posIt != _creatureRenderPosCache.end()
                    ? std::optional<glm::vec3>(posIt->second)
                    : std::nullopt;
            if (creatureMount && previousRenderPos) previousRenderPos->z -= creatureMount->riderHeight;

            // Grounded creatures need floor projection both between spline points
            // and after stopping. Stopping must not restore stale server Z. Use the floor nearest server Z so outdoor terrain
            // above a tunnel cannot move the model into/onto the WMO shell.
            // LEVITATING disables gravity: CMaNGOS sets it from InhabitType air
            // (Creature.cpp SetLevitate), and such a unit stays at its server
            // height (Enslaved Druid of the Talon, 2852, 2 yd above the floor).
            const auto retainedFlags = entitySpawner_->getRemoteMovementFlags().find(guid);
            const uint32_t creatureMoveFlags =
                retainedFlags != entitySpawner_->getRemoteMovementFlags().end()
                    ? retainedFlags->second
                    : 0u;
            const bool suppressesFloorSnap = rendering::unitSuppressesFloorSnap(
                creatureMoveFlags, entity->serverSplineFlags(), entity->isActivelyMoving());
            const bool effectiveSwimming = entitySpawner_->isCreatureEffectivelySwimming(guid, renderPos);
            const bool groundCreature = !_creatureFlyingState.count(guid) &&
                                        !effectiveSwimming && !suppressesFloorSnap;
            const bool onTransport = gameHandler->transportAttachmentsRef().count(guid) != 0;
            if (!onTransport && effectiveSwimming &&
                !_creatureFlyingState.count(guid) && renderer->getWaterRenderer()) {
                const auto surface = renderer->getWaterRenderer()->getNearestWaterHeightAt(
                    renderPos.x, renderPos.y, renderPos.z, 100.0f);
                if (surface) {
                    const auto swimFloorZ = movingEntityFloor(renderer.get(), renderPos,
                                                              previousRenderPos, false);
                    renderPos.z = rendering::creatureSwimmingZ(renderPos.z, false, true, surface,
                        entitySpawner_->getUnitSwimmingDepth(guid, instanceId), swimFloorZ);
                }
            }
            const auto creatureUnitPtr = std::static_pointer_cast<game::Unit>(entity);
            const auto creatureStandState = static_cast<uint8_t>(
                entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_1)));
            const bool creatureDeadOrCorpse = entitySpawner_->isCreatureDead(guid) ||
                game::isUnitDeadPose(
                    creatureUnitPtr->getHealth(), creatureUnitPtr->getMaxHealth(),
                    creatureUnitPtr->getDynamicFlags(), creatureStandState,
                    creatureUnitPtr->getNpcEmoteState());

            // Locally possessed/charmed unit (Power of the Blue Flight, Mind Control, etc.):
            // driven directly by CameraController physics (including parabolic jump height)
            // and LocomotionFSM, rather than remote-entity floor clamping and position deltas.
            if (guid == possessedBody_) {
                auto* cc = renderer->getCameraController();
                renderPos = renderer->getCharacterPosition();
                charRenderer->setLocomotionSpeed(instanceId,
                    cc ? cc->getGroundLocomotionSpeed() : 0.0f);
                charRenderer->setInstancePosition(instanceId, renderPos);
                _creatureRenderPosCache[guid] = renderPos;

                if (possessedLocomotion_.trackedGuid() != guid ||
                    possessedLocomotion_.trackedInstanceId() != instanceId ||
                    !possessedLocomotion_.capsProbed()) {
                    possessedLocomotion_.bind(guid, instanceId,
                        rendering::AnimCapabilityProbe::probe(renderer.get(), instanceId));
                }

                rendering::PossessedLocomotionDriver::Input locoIn;
                locoIn.dead = creatureDeadOrCorpse;
                if (cc) {
                    locoIn.moving = cc->isMoving();
                    locoIn.sprinting = cc->isSprinting();
                    locoIn.movingForward = cc->isMovingForward();
                    locoIn.movingBackward = cc->isMovingBackward();
                    locoIn.strafeLeft = cc->isStrafingLeft();
                    locoIn.strafeRight = cc->isStrafingRight();
                    locoIn.grounded = cc->isGrounded();
                    locoIn.jumping = cc->isJumping();
                    locoIn.swimming = cc->isSwimming();
                    locoIn.flying = cc->isFlyingActive();
                    if (locoIn.flying) {
                        locoIn.hasFlyForward = charRenderer->hasAnimation(instanceId, rendering::anim::FLY_FORWARD);
                        locoIn.hasFlyIdle = charRenderer->hasAnimation(instanceId, rendering::anim::FLY_IDLE);
                    }
                    locoIn.turnDirection = possessedLocomotion_.computeTurnDirection(
                        renderer->getCharacterYaw(),
                        cc->isTurningLeft() || cc->isTurningRight() || cc->isRightMouseHeld());
                }
                locoIn.haveAnimState = charRenderer->getAnimationState(
                    instanceId, locoIn.currentAnimId, locoIn.currentAnimTime, locoIn.currentAnimDuration);

                const auto decision = possessedLocomotion_.step(locoIn);
                if (decision.shouldPlay) {
                    charRenderer->playAnimation(instanceId, decision.animId, decision.loop, 0, true);
                }

                if (auto* wmo = renderer->getWMORenderer()) {
                    glm::vec3 center; float radius = 0.0f;
                    const bool hidden = charRenderer->getInstanceBounds(instanceId, center, radius) &&
                                        wmo->roomHides(center);
                    charRenderer->setInstanceRoomHidden(instanceId, hidden);
                }
                entitySpawner_->updateRemoteUnitState(guid, instanceId,
                    !creatureDeadOrCorpse && locoIn.moving, false);

                const float facing = core::coords::characterYawDegToCanonical(renderer->getCharacterYaw());
                const float renderYaw = facing + glm::radians(90.0f);
                glm::vec3 groundRotation(0.0f, 0.0f, renderYaw);
                if (locoIn.grounded && !locoIn.swimming && !locoIn.flying && !onTransport) {
                    const auto* model = charRenderer->getInstanceModelData(instanceId);
                    assert(model);
                    groundRotation = creatureGroundRotation(*model,
                        charRenderer->getInstanceScale(instanceId), renderPos, renderYaw,
                        [&](const glm::vec3& sample) {
                            return movingEntityFloor(renderer.get(), sample, renderPos, false);
                        }, creatureDeadOrCorpse);
                }
                charRenderer->setInstanceRotation(instanceId, groundRotation);
                continue;
            }
            if (groundCreature && !onTransport) {
                const bool creatureSplineOrMoving =
                    !creatureDeadOrCorpse &&
                    (entity->isActivelyMoving() || entity->hasServerSplinePosition());
                if (auto floorZ = movingEntityFloor(renderer.get(), renderPos,
                                                    previousRenderPos,
                                                    creatureSplineOrMoving)) {
                    if (!entity->isActivelyMoving() && std::abs(renderPos.z - *floorZ) > 0.1f) {
                        static std::unordered_set<uint64_t> reported;
                        if (reported.size() < 32 && reported.insert(guid).second) {
                            LOG_DEBUG("Stationary NPC ground correction: guid=", guid,
                                      " serverZ=", renderPos.z, " floorZ=", *floorZ);
                        }
                    }
                    renderPos.z = *floorZ;
                }
            }

            const glm::vec3 mountGroundPos = renderPos;
            if (creatureMount) {
                charRenderer->setInstancePosition(creatureMount->instanceId, renderPos);
                charRenderer->setLocomotionSpeed(creatureMount->instanceId, entity->getLocomotionSpeed());
                renderPos.z += creatureMount->riderHeight;
            }

            // No visual collision guard here any more.
            //
            // A creature closer than about two yards used to have its *render*
            // position pushed away from the player, so that a hostile one could
            // not appear to stand inside them while attacking. The cost was
            // that walking up to any hostile NPC made it slide backwards, which
            // is not what WoW does: units have no collision against each other
            // there at all, and a mob overlapping the player is ordinary. It
            // also drew every affected creature somewhere other than where it
            // actually was.

            if (posIt == _creatureRenderPosCache.end()) {
                charRenderer->setInstancePosition(instanceId, renderPos);
                _creatureRenderPosCache[guid] = renderPos;
            } else {
                const glm::vec3 prevPos = posIt->second;
                float ddx2 = renderPos.x - prevPos.x;
                float ddy2 = renderPos.y - prevPos.y;
                float planarDistSq = ddx2 * ddx2 + ddy2 * ddy2;
                float dz = std::abs(renderPos.z - prevPos.z);

                auto unitPtr = creatureUnitPtr;
                const bool deadOrCorpse = creatureDeadOrCorpse;
                const bool largeCorrection = (planarDistSq > 36.0f) || (dz > 3.0f);
                // Use isActivelyMoving() so Run/Walk animation stops when the
                // creature reaches its destination. Don't use position-change
                // (planarDistSq) as a movement indicator when the entity is in
                // the dead-reckoning overrun window - the residual velocity
                // drift would keep the walk/run animation playing long after
                // the creature has actually arrived. Only fall back to position-
                // change detection for entities with no active movement tracking
                // (e.g. teleports or position-only updates from the server).
                const bool entityIsMoving = entity->isActivelyMoving();
                constexpr float kMoveThreshSq = 0.03f * 0.03f;
                const bool posChanging = planarDistSq > kMoveThreshSq || dz > 0.08f;
                const bool transportAttached =
                    gameHandler->transportAttachmentsRef().count(guid) != 0;
                // A stationary deck passenger changes world position every
                // frame because the parent ship moves. That parent motion is
                // not creature locomotion and must not trigger Run. Real
                // transport-local spline movement still reports actively moving.
                const bool positionOnlyLocomotion =
                    posChanging && !entity->isEntityMoving() && !transportAttached;
                const bool isMovingNow =
                    !deadOrCorpse && (entityIsMoving || positionOnlyLocomotion);
                if (deadOrCorpse || largeCorrection || entityIsMoving) {
                    charRenderer->setInstancePosition(instanceId, renderPos);
                } else if (planarDistSq > kMoveThreshSq || dz > 0.08f) {
                    charRenderer->setInstancePosition(instanceId, renderPos);
                }
                // When entity is moving but getX/Y/Z is stale (distance-culled),
                // don't call moveInstanceTo - creatureMoveCallback_ already drove
                // the renderer to the correct destination via the spline packet.
                posIt->second = renderPos;

                // Drive movement animation: Walk/Run/Swim (4/5/42) when moving,
                // Stand/SwimIdle (0/41) when idle. Walk or Run follows the spline
                // speed against the model's Walk stride, not the WALKING flag:
                // CMaNGOS flips its walk mode without telling the client.
                // WoW M2 animation IDs: 4=Walk, 5=Run, 41=SwimIdle, 42=Swim.
                // Only switch on transitions to avoid resetting animation time.
                // Don't override Death (1) animation.
                const bool isSwimmingNow = effectiveSwimming;
                const bool isWalkingNow  = entitySpawner_->remoteGaitWalks(
                    guid, creatureMount ? creatureMount->instanceId : instanceId);
                const bool isFlyingNow   = _creatureFlyingState.count(guid) > 0;
                const bool isStealthedNow = !creatureMount && unitPtr && unitPtr->hasCreepVisibility();
                bool prevMoving   = _creatureWasMoving[guid];
                bool prevSwimming = _creatureWasSwimming[guid];
                bool prevFlying   = _creatureWasFlying[guid];
                bool prevWalking  = _creatureWasWalking[guid];
                bool& prevStealthed = entitySpawner_->getRemoteWasStealthed()[guid];
                // An aura's held animation replaces walk/run (Maulgar spins
                // while moving under Whirlwind); applying or losing it mid-move
                // switches the animation.
                const uint32_t auraLocomotion = creatureMount ? 0 : entitySpawner_->remoteAuraLocomotion(guid);
                uint32_t& prevAuraLocomotion = entitySpawner_->getRemoteWasAuraLocomotion()[guid];
                uint32_t curAnimId = 0; float curT = 0.0f, curDur = 0.0f;
                const bool gotState = charRenderer->getAnimationState(instanceId, curAnimId, curT, curDur);
                const bool leaveCorpsePose = game::shouldLeaveCorpsePoseForMovement(
                    deadOrCorpse, isMovingNow,
                    gotState && rendering::anim::isCorpsePose(curAnimId),
                    rendering::anim::isCorpsePose(auraLocomotion));
                // Trigger animation update on any locomotion-state transition, not just
                // moving/idle - e.g. creature lands while still moving -> FlyForward->Run,
                // or server changes WALKING flag while creature is already running -> Walk,
                // or server clears UNIT_STAND_STATE_DEAD (7) while already moving -> Run.
                const bool stateChanged = (isMovingNow  != prevMoving)   ||
                                          (isSwimmingNow != prevSwimming) ||
                                          (isFlyingNow   != prevFlying)   ||
                                          (isWalkingNow  != prevWalking && isMovingNow) ||
                                          (isStealthedNow != prevStealthed && isMovingNow) ||
                                          (auraLocomotion != prevAuraLocomotion && isMovingNow) ||
                                          leaveCorpsePose;
                if (stateChanged) {
                    _creatureWasMoving[guid]   = isMovingNow;
                    _creatureWasSwimming[guid] = isSwimmingNow;
                    _creatureWasFlying[guid]   = isFlyingNow;
                    _creatureWasWalking[guid]  = isWalkingNow;
                    prevStealthed = isStealthedNow;
                    prevAuraLocomotion = auraLocomotion;
                    if (!deadOrCorpse) {
                        if (creatureMount) {
                            // Mounts only play locomotion and neutral idle poses; rider
                            // cast holds, combat ready stances, emotes, and auras stay
                            // on the rider's upper body (e.g. Dragonmaw Wind Reaver
                            // casting spell 40877 while arriving must not stick its
                            // NetherDrakeElite mount in ReadySpellDirected).
                            uint32_t mountAnim = rendering::creatureMountAnimation(
                                isMovingNow, isFlyingNow, isSwimmingNow, isWalkingNow,
                                entitySpawner_->remoteIdlesInHover(guid));
                            if (!charRenderer->hasAnimation(creatureMount->instanceId, mountAnim)) {
                                mountAnim = isMovingNow ? rendering::anim::RUN : rendering::anim::STAND;
                            }
                            charRenderer->playAnimation(creatureMount->instanceId, mountAnim, true);
                            charRenderer->playAnimation(instanceId, rendering::anim::MOUNT, true);
                        } else {
                            uint32_t targetAnim;
                            if (isMovingNow && auraLocomotion) {
                                targetAnim = auraLocomotion;
                            } else if (isMovingNow) {
                                targetAnim = rendering::creatureMovingAnimation(
                                    isFlyingNow, isSwimmingNow, isWalkingNow, isStealthedNow);
                            } else {
                                if (isFlyingNow)        targetAnim = rendering::anim::FLY_IDLE;
                                else if (isSwimmingNow) targetAnim = rendering::anim::SWIM_IDLE;
                                else {
                                    // Resume a retained state emote (work/chop loop),
                                    // but only if this model ships the animation -
                                    // display swaps can land on models without it
                                    // (the log-carrying peasant has no chop anim).
                                    targetAnim = entitySpawner_->remoteIdleAnimation(guid);
                                    auto emoteIt = _creatureActiveEmotes.find(guid);
                                    if (targetAnim == rendering::anim::STAND && emoteIt != _creatureActiveEmotes.end() &&
                                        charRenderer->hasAnimation(instanceId, emoteIt->second)) {
                                        targetAnim = emoteIt->second;
                                    }
                                }
                            }
                            charRenderer->playAnimation(instanceId, targetAnim, /*loop=*/true);
                        }
                    }
                }
            }
            // A unit standing in a WMO room the camera does not see is not
            // drawn, as native leaves the creatures of Karazhan's upper
            // floors out of the Master's Terrace sky (roomHides).
            if (auto* wmo = renderer->getWMORenderer()) {
                glm::vec3 center; float radius = 0.0f;
                const bool hidden = charRenderer->getInstanceBounds(instanceId, center, radius) &&
                                    wmo->roomHides(center);
                charRenderer->setInstanceRoomHidden(instanceId, hidden);
                if (creatureMount) charRenderer->setInstanceRoomHidden(creatureMount->instanceId, hidden);
            }
            entitySpawner_->updateRemoteUnitState(guid, instanceId,
                !creatureDeadOrCorpse && entity->isActivelyMoving(), creatureMount != nullptr);

            // Native turns the local conversation partner toward this player
            // unless it is not standing or is stunned.
            // This is presentation only: other clients and patrol splines retain
            // the authoritative heading. Closing the panel turns it back.
            std::optional<float> interactionYaw;
            const auto* unit = creatureUnitPtr.get();
            const auto standState = creatureStandState;
            if (guid == interactionGuid && havePlayerPos && !creatureDeadOrCorpse &&
                !entity->isActivelyMoving() &&
                npcTurnsToConversationPartner(standState, unit->getUnitFlags())) {
                const glm::vec2 delta(playerPos.x - canonical.x, playerPos.y - canonical.y);
                if (glm::dot(delta, delta) > 0.0001f)
                    interactionYaw = std::atan2(-delta.y, delta.x);
            }
            float facing = game::creatureTargetFacing(*entity, gameHandler->getEntityManager())
                .value_or(entity->getOrientation());
            if (interactionYaw || npcInteractionFacing_.contains(guid)) {
                auto [it, inserted] = npcInteractionFacing_.try_emplace(guid, facing);
                facing = it->second.advance(interactionYaw.value_or(facing), deltaTime);
                // Facing settles before the authored foot shuffle finishes.
                // Start it once for a real turn, never for another gossip reply.
                // Server emotes, combat, and locomotion retain their animation.
                if (it->second.turnDirection != 0 && groundCreature &&
                    !creatureDeadOrCorpse && !entity->isActivelyMoving()) {
                    const uint32_t shuffle = it->second.turnDirection > 0
                        ? rendering::anim::SHUFFLE_LEFT : rendering::anim::SHUFFLE_RIGHT;
                    uint32_t current = 0; float time = 0.0f, duration = 0.0f;
                    if (charRenderer->getAnimationState(instanceId, current, time, duration) &&
                        (current == rendering::anim::STAND ||
                         current == rendering::anim::SHUFFLE_LEFT ||
                         current == rendering::anim::SHUFFLE_RIGHT) &&
                        current != shuffle && charRenderer->hasPlayableAnimation(instanceId, shuffle)) {
                        charRenderer->playAnimation(instanceId, shuffle, false);
                    }
                }
                entitySpawner_->getRemoteTurns()[guid].lastFacing = facing;
                if (!interactionYaw && std::abs(coords::normalizeAngleRad(facing - entity->getOrientation())) < 0.0001f)
                    npcInteractionFacing_.erase(it);
            }
            // A conversation turn plays its own single shuffle above.
            if (!npcInteractionFacing_.contains(guid)) {
                const uint32_t idleAnim = entitySpawner_->remoteIdleAnimation(guid);
                driveTurnShuffle(*charRenderer, guid, instanceId, entitySpawner_->getRemoteTurns()[guid], facing,
                    groundCreature && !creatureMount && !creatureDeadOrCorpse && !entity->isActivelyMoving() &&
                    (idleAnim == rendering::anim::STAND || idleAnim == rendering::anim::STEALTH_STAND),
                    idleAnim);
            }
            float renderYaw = facing + glm::radians(90.0f);
            glm::vec3 groundRotation(0.0f, 0.0f, renderYaw);
            if (groundCreature && !onTransport) {
                if (creatureMount) {
                    const auto* mountModel = charRenderer->getInstanceModelData(creatureMount->instanceId);
                    if (mountModel) {
                        groundRotation = creatureGroundRotation(*mountModel,
                            charRenderer->getInstanceScale(creatureMount->instanceId),
                            mountGroundPos, renderYaw,
                            [&](const glm::vec3& sample) {
                                return movingEntityFloor(renderer.get(), sample, mountGroundPos, false);
                            }, false);
                    }
                } else {
                    const auto* model = charRenderer->getInstanceModelData(instanceId);
                    assert(model);
                    const auto alignment = creatureGroundAlignment(*model,
                        charRenderer->getInstanceScale(instanceId), renderPos, renderYaw,
                        [&](const glm::vec3& sample) {
                            return movingEntityFloor(renderer.get(), sample, renderPos, false);
                        }, creatureDeadOrCorpse);
                    groundRotation = alignment.rotation;
                    if (alignment.zLift > 0.0f) {
                        renderPos.z += alignment.zLift;
                        charRenderer->setInstancePosition(instanceId, renderPos);
                        _creatureRenderPosCache[guid] = renderPos;
                    }
                }
            }
            charRenderer->setInstanceRotation(instanceId, groundRotation);
            if (creatureMount) {
                charRenderer->setInstanceRotation(creatureMount->instanceId, groundRotation);
            }
            static const char* traceGround = std::getenv("WOWEE_CREATURE_GROUND_TRACE");
            // A guid, or a creature entry (below 2^32) for every unit of that entry.
            const uint64_t traceKey = traceGround ? std::stoull(traceGround, nullptr, 0) : 0;
            if (traceGround && (guid == traceKey ||
                    (traceKey < (1ull << 32) && entity->getField(game::fieldIndex(game::UF::OBJECT_FIELD_ENTRY)) == traceKey))) {
                static double lastTrace = -1.0;
                const double now = SDL_GetTicks() / 1000.0;
                if (now - lastTrace >= 1.0) {
                    lastTrace = now;
                    glm::vec3 actual;
                    const bool found = charRenderer->getInstancePosition(instanceId, actual);
                    assert(found);
                    (void)found;
                    LOG_INFO("Creature ground trace guid=", guid,
                        " server=", canonical.x, ",", canonical.y, ",", canonical.z,
                        " sampled=", renderPos.x, ",", renderPos.y, ",", renderPos.z,
                        " actual=", actual.x, ",", actual.y, ",", actual.z,
                        " rotation=", groundRotation.x, ",", groundRotation.y, ",", groundRotation.z,
                        " grounded=", groundCreature, " transport=", onTransport,
                        " orientation=", entity->getOrientation(), " facing=", facing,
                        " target=0x", std::hex, game::unitTargetGuid(*entity), std::dec,
                        " scale=", charRenderer->getInstanceScale(instanceId));
                    const auto traced = gameHandler->getEntityManager().getEntity(game::unitTargetGuid(*entity));
                    LOG_INFO("Creature facing trace target found=", traced != nullptr,
                        " targetPos=", traced ? traced->getX() : 0.0f, ",", traced ? traced->getY() : 0.0f,
                        " self=", entity->getX(), ",", entity->getY(),
                        " moving=", entity->isActivelyMoving(),
                        " bytes1=0x", std::hex, entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_1)),
                        " unitFlags=0x", unit->getUnitFlags(), std::dec, " hp=", unit->getHealth());
                }
            }
        }
    }
    {
        float csMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - creatureSyncStart).count();
        if (csMs > 5.0f) {
            LOG_WARNING("SLOW update stage 'creature render sync': ", csMs, "ms (",
                        entitySpawner_->getCreatureInstances().size(), " creatures)");
        }
    }

    // --- Online player render sync (position, orientation, animation) ---
    // Mirrors the creature sync loop above but without collision guard or
    // weapon-attach logic.  Without this, online players never transition
    // back to Stand after movement stops ("run in place" bug).
    auto playerSyncStart = std::chrono::steady_clock::now();
    if (renderer && gameHandler && renderer->getCharacterRenderer()) {
        auto* charRenderer = renderer->getCharacterRenderer();
        glm::vec3 pPos(0.0f);
        bool havePPos = false;
        if (gameHandler->getPlayerGuid() != 0) {
            const auto& movement = gameHandler->getMovementInfo();
            pPos = glm::vec3(movement.x, movement.y, movement.z);
            havePPos = true;
        }
        const float pSyncRadiusSq = 320.0f * 320.0f;

        // The local player's weapons follow its own UNIT_FIELD_BYTES_2 byte 0
        // when the server's value changes (login: other clients already see
        // that state, sheathed for a fresh session).
        if (appearanceComposer_ && gameHandler->getPlayerGuid() != 0) {
            if (auto self = gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid())) {
                const auto* selfUnit = dynamic_cast<const game::Unit*>(self.get());
                appearanceComposer_->syncServerSheathState(
                    game::effectiveUnitSheathState(
                        static_cast<uint8_t>(self->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2)) & 0xFFu),
                        selfUnit ? selfUnit->getUnitFlags() : 0u));
                const uint32_t selfInstId = renderer->getCharacterInstanceId();
                if (selfUnit && selfInstId != 0) {
                    charRenderer->setHideBody(selfInstId,
                        game::unitHidesBody(selfUnit->getUnitFlags2()));
                }
            }
        }

        auto& _playerInstances = entitySpawner_->getPlayerInstances();
        auto& _pCreatureWasMoving = entitySpawner_->getCreatureWasMoving();
        auto& _pCreatureWasSwimming = entitySpawner_->getCreatureWasSwimming();
        auto& _pCreatureWasFlying = entitySpawner_->getCreatureWasFlying();
        auto& _pCreatureWasWalking = entitySpawner_->getCreatureWasWalking();
        auto& _pCreatureSwimmingState = entitySpawner_->getCreatureSwimmingState();
        auto& _pCreatureWalkingState = entitySpawner_->getCreatureWalkingState();
        auto& _pCreatureFlyingState = entitySpawner_->getCreatureFlyingState();
        auto& _pCreatureRenderPosCache = entitySpawner_->getCreatureRenderPosCache();
        const uint64_t playerTargetGuid = gameHandler->hasTarget()
            ? gameHandler->getTargetGuid() : 0;
        const uint64_t playerAutoAttackGuid = gameHandler->getAutoAttackTargetGuid();
        for (const auto& [guid, instanceId] : _playerInstances) {
            auto entity = gameHandler->getEntityManager().getEntity(guid);
            if (!entity || entity->getType() != game::ObjectType::PLAYER) continue;
            const auto* remoteUnit = static_cast<const game::Unit*>(entity.get());
            // Weapons follow the player's sheath state (UNIT_FIELD_BYTES_2 byte 0), overridden by UNIT_FLAG_SHEATHE.
            const uint8_t remoteSheath = game::effectiveUnitSheathState(
                static_cast<uint8_t>(entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2)) & 0xFFu),
                remoteUnit->getUnitFlags());
            charRenderer->setLatchWeaponsDrawnByAnimation(instanceId, false);
            charRenderer->setSheathState(instanceId, remoteSheath);
            charRenderer->setHideBody(instanceId, game::unitHidesBody(remoteUnit->getUnitFlags2()));

            // Distance cull
            if (havePPos) {
                glm::vec3 latestCanonical(entity->getLatestX(), entity->getLatestY(), entity->getLatestZ());
                glm::vec3 d = latestCanonical - pPos;
                const bool activeCombatTarget =
                    guid == playerTargetGuid || guid == playerAutoAttackGuid;
                if (glm::dot(d, d) > pSyncRadiusSq && !activeCombatTarget) continue;
            }

            const uint32_t moveFlags = entitySpawner_->getRemoteMovementFlags()[guid];
            const auto hasMoveFlag = [&](game::MovementFlags flag) {
                return (moveFlags & static_cast<uint32_t>(flag)) != 0;
            };
            const bool airborne = entity->isRemoteAirborne() ||
                hasMoveFlag(game::MovementFlags::FALLING) || hasMoveFlag(game::MovementFlags::FALLINGFAR);
            const auto direction = rendering::groundDirection(
                hasMoveFlag(game::MovementFlags::FORWARD), hasMoveFlag(game::MovementFlags::BACKWARD),
                hasMoveFlag(game::MovementFlags::STRAFE_LEFT), hasMoveFlag(game::MovementFlags::STRAFE_RIGHT));
            const auto legs = rendering::airborneLegDirection(
                entitySpawner_->getRemoteAirborneLegs()[guid], airborne, direction);
            charRenderer->setLocomotionSpeed(instanceId, entity->getLocomotionSpeed());

            // Entity owns evaluated movement, including remote ground prediction
            // and the final correction after a stop packet.
            glm::vec3 canonical(entity->getX(), entity->getY(), entity->getZ());
            glm::vec3 renderPos = core::coords::canonicalToRender(canonical);
            auto posIt = _pCreatureRenderPosCache.find(guid);
            const std::optional<glm::vec3> previousRenderPos =
                posIt != _pCreatureRenderPosCache.end()
                    ? std::optional<glm::vec3>(posIt->second)
                    : std::nullopt;
            entitySpawner_->refreshRemoteMountScale(guid);
            const auto* remoteMount = entitySpawner_->getRemotePlayerMount(guid);
            if (remoteMount) charRenderer->setLocomotionSpeed(remoteMount->instanceId, entity->getLocomotionSpeed());
            std::optional<glm::vec3> previousMountPos = previousRenderPos;
            if (remoteMount && previousMountPos) {
                previousMountPos->z -= remoteMount->riderHeight;
            }

            // Match creature projection: terrain alone is not a valid floor in
            // WMO overlap regions (tunnels, buildings, bridges), and server-authored
            // splines (such as CMaNGOS MoveCharge, which adds +1.0 yd to spline Z)
            // require floor projection after arrival while the player stands still.
            const bool suppressesPlayerFloorSnap = rendering::unitSuppressesFloorSnap(
                moveFlags, entity->serverSplineFlags(), entity->isActivelyMoving());
            const bool onTransport = gameHandler->transportAttachmentsRef().count(guid) != 0;
            const bool groundPlayer = !airborne && !suppressesPlayerFloorSnap && !onTransport &&
                                      !_pCreatureFlyingState.count(guid) &&
                                      !_pCreatureSwimmingState.count(guid);
            if ((entity->isActivelyMoving() || entity->hasServerSplinePosition()) && groundPlayer) {
                if (auto floorZ = movingEntityFloor(renderer.get(), renderPos,
                                                    previousMountPos)) {
                    renderPos.z = *floorZ;
                }
            }

            const glm::vec3 mountRenderPos = renderPos;
            if (remoteMount) renderPos.z += remoteMount->riderHeight;
            const auto remoteUnitPtr = std::static_pointer_cast<game::Unit>(entity);
            const auto remoteStandState = static_cast<uint8_t>(
                entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_1)));
            const bool remoteDeadOrCorpse = entitySpawner_->isCreatureDead(guid) ||
                game::isUnitDeadPose(
                    remoteUnitPtr->getHealth(), remoteUnitPtr->getMaxHealth(),
                    remoteUnitPtr->getDynamicFlags(), remoteStandState,
                    remoteUnitPtr->getNpcEmoteState());

            if (posIt == _pCreatureRenderPosCache.end()) {
                charRenderer->setInstancePosition(instanceId, renderPos);
                if (remoteMount) {
                    charRenderer->setInstancePosition(remoteMount->instanceId, mountRenderPos);
                }
                _pCreatureRenderPosCache[guid] = renderPos;
            } else {
                const glm::vec3 prevPos = posIt->second;
                float ddx2 = renderPos.x - prevPos.x;
                float ddy2 = renderPos.y - prevPos.y;
                float planarDistSq = ddx2 * ddx2 + ddy2 * ddy2;
                float dz = std::abs(renderPos.z - prevPos.z);

                const bool deadOrCorpse = remoteDeadOrCorpse;
                const bool largeCorrection = (planarDistSq > 36.0f) || (dz > 3.0f);
                const bool entityIsMoving = entity->isActivelyMoving();
                constexpr float kMoveThreshSq2 = 0.03f * 0.03f;
                const bool posChanging2 = planarDistSq > kMoveThreshSq2 || dz > 0.08f;
                const bool transportAttached =
                    gameHandler->transportAttachmentsRef().count(guid) != 0;
                const bool positionOnlyLocomotion =
                    posChanging2 && !entity->isEntityMoving() && !transportAttached;
                const bool isMovingNow =
                    !deadOrCorpse && (entityIsMoving || positionOnlyLocomotion);

                if (deadOrCorpse || largeCorrection) {
                    charRenderer->setInstancePosition(instanceId, renderPos);
                    if (remoteMount) {
                        charRenderer->setInstancePosition(remoteMount->instanceId, mountRenderPos);
                    }
                } else if (planarDistSq > kMoveThreshSq2 || dz > 0.08f) {
                    // Entity already evaluates movement once per frame. Do not
                    // restart a second interpolation toward its evaluated result.
                    charRenderer->setInstancePosition(instanceId, renderPos);
                    if (remoteMount) {
                        charRenderer->setInstancePosition(remoteMount->instanceId, mountRenderPos);
                    }
                }
                posIt->second = renderPos;

                // Drive movement animation (same logic as creatures)
                const bool isSwimmingNow = _pCreatureSwimmingState.count(guid) > 0;
                const bool isWalkingNow  = _pCreatureWalkingState.count(guid) > 0;
                const bool isFlyingNow   = _pCreatureFlyingState.count(guid) > 0;
                const auto* playerUnit   = static_cast<const game::Unit*>(entity.get());
                const bool isStealthedNow = !remoteMount && playerUnit && playerUnit->hasCreepVisibility();
                // In Mount in the air too: 3.3.5 has no rider flight poses.
                const uint32_t mountedRiderAnim = rendering::anim::MOUNT;
                bool prevMoving   = _pCreatureWasMoving[guid];
                bool prevSwimming = _pCreatureWasSwimming[guid];
                bool prevFlying   = _pCreatureWasFlying[guid];
                bool prevWalking  = _pCreatureWasWalking[guid];
                bool& prevStealthed = entitySpawner_->getRemoteWasStealthed()[guid];
                const bool movingBackward = isMovingNow && direction.backwards;
                const bool prevBackward = entitySpawner_->getRemoteWasMovingBackward()[guid];
                const bool wasAirborne = entitySpawner_->getRemoteWasAirborne()[guid];
                // A rider's movement is played by its mount: walking, running,
                // backing up, jumping, falling and swimming, as native 2.4.3
                // shows another player's horse (RidingHorse.m2 Walkbackwards,
                // JumpStart/Jump/JumpEnd). The rider stays in Mount.
                const uint32_t moverInstance = remoteMount ? remoteMount->instanceId : instanceId;
                const uint32_t drawnInstance = entitySpawner_->drawnInstanceIdForGuid(guid);
                const uint32_t gaitInstance = remoteMount
                    ? remoteMount->instanceId
                    : (drawnInstance != 0 ? drawnInstance : instanceId);
                uint32_t curAnimId = 0; float curT = 0.0f, curDur = 0.0f;
                const bool gotState = charRenderer->getAnimationState(moverInstance, curAnimId, curT, curDur);
                const bool jumpFinished = gotState && curDur > 0.0f && curT >= curDur &&
                    (curAnimId == rendering::anim::JUMP_START || curAnimId == rendering::anim::JUMP_END);
                // An aura's held animation replaces locomotion and the jump
                // (native Whirlwind spins a running and a jumping player).
                const uint32_t auraLocomotion = remoteMount ? 0 : entitySpawner_->remoteAuraLocomotion(guid);
                uint32_t& prevAuraLocomotion = entitySpawner_->getRemoteWasAuraLocomotion()[guid];
                uint32_t groundForwardGait = 0;
                if (isMovingNow && !airborne && !isSwimmingNow && !isFlyingNow &&
                    !movingBackward && !auraLocomotion) {
                    const bool hasStealthLoco = !remoteMount &&
                        (charRenderer->hasAnimation(gaitInstance, rendering::anim::STEALTH_WALK) ||
                         charRenderer->hasAnimation(gaitInstance, rendering::anim::STEALTH_RUN));
                    if (isStealthedNow && hasStealthLoco) {
                        groundForwardGait = isWalkingNow ? rendering::anim::STEALTH_WALK
                                                         : rendering::anim::STEALTH_RUN;
                    } else {
                        const auto walkStride = charRenderer->effectiveLocomotionStride(
                            gaitInstance, rendering::anim::WALK, rendering::kDefaultWalkMoveSpeed);
                        const auto runStride = charRenderer->effectiveLocomotionStride(
                            gaitInstance, rendering::anim::RUN, rendering::kDefaultRunMoveSpeed);
                        const bool hasSprint =
                            charRenderer->hasAnimation(gaitInstance, rendering::anim::SPRINT);
                        groundForwardGait = rendering::selectGroundForwardGaitAnimation(
                            isWalkingNow, entity->getLocomotionSpeed(),
                            walkStride, runStride, hasSprint);
                    }
                }
                const bool isGroundForwardLocoAnim =
                    curAnimId == rendering::anim::WALK ||
                    curAnimId == rendering::anim::RUN ||
                    curAnimId == rendering::anim::SPRINT ||
                    curAnimId == rendering::anim::STEALTH_WALK ||
                    curAnimId == rendering::anim::STEALTH_RUN;
                const bool gaitChanged = groundForwardGait != 0 && gotState &&
                    isGroundForwardLocoAnim && curAnimId != groundForwardGait;
                const bool leaveCorpsePose = game::shouldLeaveCorpsePoseForMovement(
                    deadOrCorpse, isMovingNow,
                    gotState && rendering::anim::isCorpsePose(curAnimId),
                    rendering::anim::isCorpsePose(auraLocomotion));
                const bool stateChanged = (isMovingNow  != prevMoving)   ||
                                          (isSwimmingNow != prevSwimming) ||
                                          (isFlyingNow   != prevFlying)   ||
                                          (isWalkingNow  != prevWalking && isMovingNow) ||
                                          (isStealthedNow != prevStealthed && isMovingNow) ||
                                          (movingBackward != prevBackward) || (airborne != wasAirborne) || jumpFinished ||
                                          (auraLocomotion != prevAuraLocomotion && (isMovingNow || airborne)) ||
                                          gaitChanged || leaveCorpsePose;
                if (stateChanged) {
                    prevAuraLocomotion = auraLocomotion;
                    _pCreatureWasMoving[guid]   = isMovingNow;
                    _pCreatureWasSwimming[guid] = isSwimmingNow;
                    _pCreatureWasFlying[guid]   = isFlyingNow;
                    _pCreatureWasWalking[guid]  = isWalkingNow;
                    prevStealthed = isStealthedNow;
                    entitySpawner_->getRemoteWasMovingBackward()[guid] = movingBackward;
                    entitySpawner_->getRemoteWasAirborne()[guid] = airborne;
                    if (!deadOrCorpse) {
                        uint32_t targetAnim;
                        if (auraLocomotion && (airborne || isMovingNow)) {
                            charRenderer->playAnimation(instanceId, auraLocomotion, true);
                        } else if (airborne) {
                            // Preserve takeoff's one-shot -> airborne chain across
                            // heartbeats and horizontal movement-state changes.
                            if (jumpFinished && curAnimId == rendering::anim::JUMP_START)
                                charRenderer->playAnimation(moverInstance, rendering::anim::JUMP, true);
                            else if (curAnimId != rendering::anim::JUMP_START &&
                                curAnimId != rendering::anim::JUMP && curAnimId != rendering::anim::FALL)
                                charRenderer->playAnimation(moverInstance, rendering::anim::FALL, true);
                        } else {
                            if (remoteMount) {
                                // The rider keeps the mounted seat pose; locomotion
                                // belongs to the separately rendered mount model.
                                uint32_t mountAnim = rendering::anim::STAND;
                                if (isFlyingNow) {
                                    rendering::MountFSM::MountAnimSet flySet;
                                    rendering::MountFSM::populateFlightAnims(
                                        flySet, [&](uint32_t id) { return charRenderer->hasAnimation(moverInstance, id); });
                                    if (isMovingNow) {
                                        if (movingBackward && flySet.flyBackwards != 0)
                                            mountAnim = flySet.flyBackwards;
                                        else if (flySet.flyForward != 0)
                                            mountAnim = flySet.flyForward;
                                        else if (flySet.flyIdle != 0)
                                            mountAnim = flySet.flyIdle;
                                    } else if (flySet.flyIdle != 0) {
                                        mountAnim = flySet.flyIdle;
                                    }
                                } else if (isMovingNow) {
                                    if (isSwimmingNow) mountAnim = rendering::anim::SWIM;
                                    else if (movingBackward) mountAnim = rendering::anim::WALK_BACKWARDS;
                                    else mountAnim = groundForwardGait ? groundForwardGait
                                                   : (isWalkingNow ? rendering::anim::WALK : rendering::anim::RUN);
                                } else if (isSwimmingNow) {
                                    mountAnim = rendering::anim::SWIM_IDLE;
                                }
                                if (wasAirborne && !isSwimmingNow && !isFlyingNow)
                                    charRenderer->playAnimation(moverInstance, rendering::anim::JUMP_END,
                                                                false, mountAnim);
                                else
                                    charRenderer->playAnimation(moverInstance, mountAnim, true);
                                targetAnim = mountedRiderAnim;
                            } else if (isMovingNow) {
                                if (isFlyingNow)        targetAnim = rendering::anim::FLY_FORWARD;
                                else if (isSwimmingNow) targetAnim = rendering::anim::SWIM;
                                else if (movingBackward) targetAnim = rendering::anim::WALK_BACKWARDS;
                                else targetAnim = groundForwardGait ? groundForwardGait
                                                : (isWalkingNow ? rendering::anim::WALK : rendering::anim::RUN);
                            } else {
                                if (isFlyingNow)        targetAnim = rendering::anim::FLY_IDLE;
                                else if (isSwimmingNow) targetAnim = rendering::anim::SWIM_IDLE;
                                else                    targetAnim = entitySpawner_->remoteIdleAnimation(guid);
                            }
                            if (remoteMount) {
                                // Rider: repaired to Mount below.
                            } else if (wasAirborne && !isSwimmingNow && !isFlyingNow && !auraLocomotion) {
                                charRenderer->playAnimation(instanceId, rendering::anim::JUMP_END,
                                                            false, targetAnim);
                            } else {
                                charRenderer->playAnimation(instanceId, targetAnim, /*loop=*/true);
                            }
                        }
                    }
                }

                // Server emotes and state updates can arrive after the mount
                // field and replace the one-shot mounted pose with Stand. A
                // rider's mount field is authoritative, so repair that pose
                // even when their movement state did not transition this frame.
                if (remoteMount) {
                    uint32_t riderAnim = 0;
                    float riderTime = 0.0f, riderDuration = 0.0f;
                    const bool haveRiderState = charRenderer->getAnimationState(
                        instanceId, riderAnim, riderTime, riderDuration);
                    if ((!haveRiderState || riderAnim != mountedRiderAnim) &&
                        !deadOrCorpse) {
                        charRenderer->playAnimation(instanceId, mountedRiderAnim,
                                                    /*loop=*/true);
                    }
                }

                const uint32_t remoteIdleAnim = remoteMount ? rendering::anim::STAND
                                                            : entitySpawner_->remoteIdleAnimation(guid);
                driveTurnShuffle(*charRenderer, guid, moverInstance, entitySpawner_->getRemoteTurns()[guid],
                    entity->getOrientation(),
                    !deadOrCorpse && !isMovingNow && !airborne && !isSwimmingNow && !isFlyingNow &&
                    !auraLocomotion &&
                    (remoteIdleAnim == rendering::anim::STAND ||
                     remoteIdleAnim == rendering::anim::STEALTH_STAND),
                    remoteIdleAnim);
            }

            // A unit standing in a WMO room the camera does not see is not
            // drawn, as native leaves the creatures of Karazhan's upper
            // floors out of the Master's Terrace sky (roomHides).
            if (auto* wmo = renderer->getWMORenderer()) {
                glm::vec3 center; float radius = 0.0f;
                const bool hidden = charRenderer->getInstanceBounds(instanceId, center, radius) &&
                                    wmo->roomHides(center);
                charRenderer->setInstanceRoomHidden(instanceId, hidden);
                if (remoteMount) charRenderer->setInstanceRoomHidden(remoteMount->instanceId, hidden);
            }
            entitySpawner_->updateRemoteUnitState(guid, instanceId,
                !remoteDeadOrCorpse && entity->isActivelyMoving(), remoteMount != nullptr);

            // Orientation sync
            const float facingYaw = entity->getOrientation() + glm::radians(90.0f);
            // On the ground the legs follow the keys; in the air (jump or fall)
            // they keep the direction they left the ground with.
            const bool legsTravel = (airborne || entity->isActivelyMoving()) &&
                !_pCreatureFlyingState.count(guid) && !_pCreatureSwimmingState.count(guid);
            const float targetLegYaw = legsTravel ? legs.modelYawOffset : 0.0f;
            const float targetTorsoYaw = rendering::strafeTorsoYawTarget(
                targetLegYaw, airborne, remoteMount != nullptr);
            float& smoothedLegYaw = entitySpawner_->getRemoteLegYawOffsets()[guid];
            float& smoothedTorsoYaw = entitySpawner_->getRemoteTorsoYawOffsets()[guid];
            if (_pCreatureFlyingState.count(guid)) {
                smoothedLegYaw = 0.0f;
                smoothedTorsoYaw = 0.0f;
            } else {
                smoothedLegYaw = rendering::stepLegYawOffset(
                    smoothedLegYaw, targetLegYaw, deltaTime);
                smoothedTorsoYaw = rendering::stepLegYawOffset(
                    smoothedTorsoYaw, targetTorsoYaw, deltaTime);
            }
            const float renderYaw = facingYaw + smoothedLegYaw;
            charRenderer->setInstanceTorsoYaw(instanceId,
                !remoteMount ? smoothedTorsoYaw : 0.0f);
            glm::vec3 playerRotation(0.0f, 0.0f, renderYaw);
            if (remoteMount) {
                glm::vec3 mountRotation(0.0f, 0.0f, renderYaw);
                if (!airborne && !_pCreatureSwimmingState.count(guid) &&
                    !_pCreatureFlyingState.count(guid) && !onTransport) {
                    glm::vec3 mountPos(0.0f);
                    const auto* mountModel = charRenderer->getInstanceModelData(remoteMount->instanceId);
                    if (mountModel && charRenderer->getInstancePosition(remoteMount->instanceId, mountPos)) {
                        mountRotation = creatureGroundRotation(*mountModel,
                            charRenderer->getInstanceScale(remoteMount->instanceId),
                            mountPos, renderYaw,
                            [&](const glm::vec3& sample) {
                                return movingEntityFloor(renderer.get(), sample, mountPos, false);
                            }, false);
                    }
                }
                charRenderer->setInstanceRotation(remoteMount->instanceId, mountRotation);
                playerRotation = mountRotation;
            }
            charRenderer->setInstanceRotation(instanceId, playerRotation);
        }
    }
    {
        float psMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - playerSyncStart).count();
        if (psMs > 5.0f) {
            LOG_WARNING("SLOW update stage 'player render sync': ", psMs, "ms (",
                        entitySpawner_->getPlayerInstances().size(), " players)");
        }
    }

    syncChannelVisuals();
}

// Channels as the units' fields hold them, for their ChannelKit effects and
// beams. Beam ends sit on M2 attachment 34 (Chest), where the kit's
// ChestEffect also plays, also on helper models WoWee does not draw
// (Netherstorm Trigger, InvisibleStalker.mdx), else on the object's position.
void Application::syncChannelVisuals() {
    auto* visuals = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!visuals || !gameHandler) return;
    const uint16_t spellField = game::fieldIndex(game::UF::UNIT_CHANNEL_SPELL);
    const uint16_t objectLo = game::fieldIndex(game::UF::UNIT_FIELD_CHANNEL_OBJECT_LO);
    const uint16_t objectHi = game::fieldIndex(game::UF::UNIT_FIELD_CHANNEL_OBJECT_HI);
    const uint16_t healthField = game::fieldIndex(game::UF::UNIT_FIELD_HEALTH);
    const uint16_t maxHealthField = game::fieldIndex(game::UF::UNIT_FIELD_MAXHEALTH);
    std::vector<rendering::SpellVisualSystem::UnitChannel> channels;
    if (spellField == 0xFFFF || objectLo == 0xFFFF || objectHi == 0xFFFF) {
        visuals->syncChannels(channels);
        return;
    }
    gameHandler->loadSpellNameCache();
    const auto& spells = gameHandler->spellNameCacheRef();
    auto* characters = renderer->getCharacterRenderer();
    const uint64_t self = gameHandler->getPlayerGuid();
    auto instanceOf = [&](uint64_t guid) -> uint32_t {
        if (entitySpawner_) {
            if (const uint32_t drawn = entitySpawner_->drawnInstanceIdForGuid(guid)) return drawn;
        }
        return guid == self ? renderer->getCharacterInstanceId() : gameHandler->resolveUnitRenderInstance(guid);
    };
    // Where a beam meets this object at `targetAttachment`, false when it is not in the world.
    auto endpoint = [&](const game::Entity& entity, uint32_t targetAttachment, glm::vec3& out) {
        const uint32_t instance = (entity.getType() == game::ObjectType::UNIT ||
                                   entity.getType() == game::ObjectType::PLAYER) ? instanceOf(entity.getGuid()) : 0;
        if (instance && characters) {
            const auto candidates = rendering::beamAttachmentFallbacks(targetAttachment);
            for (size_t i = 0; i < candidates.count; ++i) {
                glm::mat4 attMat(1.0f);
                if (characters->getAttachmentTransform(instance, candidates.ids[i], attMat)) {
                    out = glm::vec3(attMat[3]);
                    return true;
                }
            }
        }
        if (instance && characters && characters->getInstancePosition(instance, out)) return true;
        if (entity.getGuid() == self) { out = possessedBody_ ? glm::vec3(heldPlayerBody_) : renderer->getCharacterPosition(); return true; }
        out = core::coords::canonicalToRender(glm::vec3(entity.getX(), entity.getY(), entity.getZ()));
        // An undrawn helper model's attachment, placed as CharacterRenderer would
        // place the model: facing + 90 degrees about Z, full creatureRenderScale
        // (OBJECT_FIELD_SCALE_X * CreatureDisplayInfo.Scale * CreatureModelData.ModelScale).
        if (instance == 0 && entitySpawner_ && (entity.getType() == game::ObjectType::UNIT)) {
            const auto& unit = static_cast<const game::Unit&>(entity);
            const auto candidates = rendering::beamAttachmentFallbacks(targetAttachment);
            for (size_t i = 0; i < candidates.count; ++i) {
                if (const auto offset = entitySpawner_->helperModelAttachment(unit.getDisplayId(), candidates.ids[i])) {
                    const uint32_t scaleBits = entity.getField(game::fieldIndex(game::UF::OBJECT_FIELD_SCALE_X));
                    float serverScale = 1.0f;
                    if (scaleBits) std::memcpy(&serverScale, &scaleBits, sizeof(serverScale));
                    const float renderScale = entitySpawner_->creatureRenderScale(unit, unit.getDisplayId(), serverScale);
                    const float yaw = entity.getOrientation() + glm::radians(90.0f);
                    const glm::vec3 local = *offset * renderScale;
                    out += glm::vec3(local.x * std::cos(yaw) - local.y * std::sin(yaw),
                                     local.x * std::sin(yaw) + local.y * std::cos(yaw), local.z);
                    break;
                }
            }
        }
        return true;
    };
    const auto& entities = gameHandler->getEntityManager().getEntities();
    for (const auto& [guid, entity] : entities) {
        if (!entity || (entity->getType() != game::ObjectType::UNIT && entity->getType() != game::ObjectType::PLAYER))
            continue;
        const uint32_t spellId = entity->getField(spellField);
        if (!spellId) continue;
        if (maxHealthField != 0xFFFF && entity->getField(maxHealthField) > 0 &&
            healthField != 0xFFFF && entity->getField(healthField) == 0) {
            continue;
        }
        const auto spell = spells.find(spellId);
        if (spell == spells.end() || !spell->second.spellVisualId) continue;
        rendering::SpellVisualSystem::UnitChannel channel;
        channel.casterGuid = guid;
        channel.casterInstanceId = instanceOf(guid);
        channel.visualId = spell->second.spellVisualId;
        endpoint(*entity, rendering::kAttachChestId, channel.casterPosition);
        channel.start = channel.casterPosition;
        // The caster's end follows the hand/event/attachment a missile or beam
        // leaves (SpellVisualSystem::beamStartOrigin), animated with the pose.
        const auto* casterModel = (channel.casterInstanceId && characters)
                                      ? characters->getInstanceModelData(channel.casterInstanceId)
                                      : nullptr;
        const auto origin = visuals->beamStartOrigin(channel.visualId, casterModel);
        if (channel.casterInstanceId && characters) {
            glm::mat4 hand(1.0f);
            if (origin.source == rendering::SpellLaunchOrigin::Source::EventBone &&
                characters->getBonePointTransform(channel.casterInstanceId, origin.bone, origin.localOffset, hand)) {
                channel.start = glm::vec3(hand[3]);
            } else if (origin.source == rendering::SpellLaunchOrigin::Source::Attachment) {
                bool placed = false;
                const auto candidates = rendering::beamAttachmentFallbacks(origin.attachmentId);
                for (size_t i = 0; i < candidates.count; ++i) {
                    if (characters->getAttachmentTransform(channel.casterInstanceId, candidates.ids[i], hand)) {
                        channel.start = glm::vec3(hand[3]);
                        placed = true;
                        break;
                    }
                }
                if (!placed && origin.attachmentId == rendering::kAttachBaseId) {
                    characters->getInstancePosition(channel.casterInstanceId, channel.start);
                }
            }
        } else if (origin.source == rendering::SpellLaunchOrigin::Source::Attachment) {
            endpoint(*entity, origin.attachmentId, channel.start);
        }
        const uint32_t destAttach = visuals->beamDestinationAttachment(channel.visualId);
        const bool isFishingLine = visuals->hasFishingLine(channel.visualId);
        if (isFishingLine && channel.casterInstanceId && characters) {
            const auto spans = characters->getDrawnMeleeWeaponSpans(channel.casterInstanceId);
            if (!spans.empty()) {
                channel.start = spans.front().tipWorld;
            }
        }
        uint64_t target = static_cast<uint64_t>(entity->getField(objectLo)) |
                          (static_cast<uint64_t>(entity->getField(objectHi)) << 32);
        if (isFishingLine && (!target || target == guid)) {
            for (const auto& [goGuid, goEnt] : entities) {
                if (!goEnt || goEnt->getType() != game::ObjectType::GAMEOBJECT) continue;
                const uint64_t createdBy = static_cast<uint64_t>(goEnt->getField(6)) |
                                           (static_cast<uint64_t>(goEnt->getField(7)) << 32);
                if (createdBy != guid) continue;
                const auto& go = static_cast<const game::GameObject&>(*goEnt);
                const auto* info = gameHandler->getCachedGameObjectInfo(go.getEntry());
                if ((info && info->type == 17u) || go.getDisplayId() == 668u) {
                    target = goGuid;
                    break;
                }
            }
        }
        if (target && target != guid) {
            if (const auto targetEntity = gameHandler->getEntityManager().getEntity(target)) {
                channel.hasTarget = endpoint(*targetEntity, destAttach, channel.end);
                if (channel.hasTarget && isFishingLine &&
                    targetEntity->getType() == game::ObjectType::GAMEOBJECT) {
                    channel.end.z += 0.25f;
                    channel.lineAlpha = entitySpawner_ ? entitySpawner_->getGameObjectFade(target) : 1.0f;
                }
            }
        }
        channel.spellId = spellId;
        // A jumping channel's further targets, after the channel object.
        if (channel.hasTarget) {
            for (const uint64_t hop : visuals->channelTargets(guid, spellId)) {
                if (hop == target || hop == guid) continue;
                const auto hopEntity = gameHandler->getEntityManager().getEntity(hop);
                glm::vec3 at;
                if (hopEntity && endpoint(*hopEntity, destAttach, at)) channel.hops.push_back(at);
            }
        }
        channels.push_back(channel);
    }
    // A unit already channelling when it came into view (no SMSG_SPELL_START
    // here) holds its ChannelKit animation as well: build 8606 Tempest-Smith
    // channelling Golem Repair, seen after re-entering view, keeps its arm out
    // toward the Sentinel (_experiments/20261118T122247Z.eye_channel_beam, f2).
    if (entitySpawner_ && characters) {
        std::unordered_set<uint64_t> still;
        for (const auto& channel : channels) {
            if (channel.casterGuid == self || !channel.casterInstanceId) continue;
            // Ended by MSG_CHANNEL_UPDATE 0 ahead of its fields: its pose goes too.
            if (visuals->channelEnded(channel.casterGuid)) continue;
            const uint32_t animation = visuals->channelAnimation(channel.visualId);
            if (animation == rendering::SpellVisualSystem::kNoAnimation) continue;
            if (!characters->resolvesToNonStandAnimation(channel.casterInstanceId, animation)) continue;
            still.insert(channel.casterGuid);
            const uint32_t held = entitySpawner_->remoteCastHold(channel.casterGuid);
            if (held == animation) continue;
            if (held != 0 && !fieldChannelAnimations_.contains(channel.casterGuid)) continue;  // a cast's own hold
            entitySpawner_->setRemoteCastHold(channel.casterGuid, animation);
            fieldChannelAnimations_[channel.casterGuid] = animation;
            if (!characters->isInstanceDead(channel.casterInstanceId))
                characters->playAnimation(channel.casterInstanceId, animation, true);
            LOG_DEBUG("Channel field animation ", animation, " on 0x", std::hex, channel.casterGuid, std::dec);
        }
        for (auto it = fieldChannelAnimations_.begin(); it != fieldChannelAnimations_.end();) {
            if (still.contains(it->first)) { ++it; continue; }
            if (entitySpawner_->remoteCastHold(it->first) == it->second) {
                entitySpawner_->setRemoteCastHold(it->first, 0);
                if (const uint32_t instance = instanceOf(it->first); instance && !characters->isInstanceDead(instance))
                    characters->playAnimation(instance, entitySpawner_->remoteResumeAnimation(it->first), true);
            }
            it = fieldChannelAnimations_.erase(it);
        }
    }
    visuals->syncChannels(channels);
}

void Application::updateInGame(float deltaTime, const char*& updateCheckpoint) {
    updateCheckpoint = "in_game: enter";
    const char* inGameStep = "begin";
    try {
    auto runInGameStage = [&](const char* stageName, auto&& fn) {
        auto stageStart = std::chrono::steady_clock::now();
        try {
            fn();
        } catch (const std::bad_alloc& e) {
            LOG_ERROR("OOM during IN_GAME update stage '", stageName, "': ", e.what());
            throw;
        } catch (const std::exception& e) {
            LOG_ERROR("Exception during IN_GAME update stage '", stageName, "': ", e.what());
            throw;
        }
        auto stageEnd = std::chrono::steady_clock::now();
        float stageMs = std::chrono::duration<float, std::milli>(stageEnd - stageStart).count();
        noteStageTime(stageName, stageMs);
        updateStagesMs_ += stageMs;
        if (stageMs > 50.0f) {
            LOG_WARNING("SLOW update stage '", stageName, "': ", stageMs, "ms");
        }
    };
    inGameStep = "gameHandler update";
    updateCheckpoint = "in_game: gameHandler update";
#if defined(__ANDROID__) || defined(WOWEE_IOS)
#if defined(WOWEE_IOS)
    if (!SDL_HasMouse()) ui::touchControls().update();
#else
    ui::touchControls().update();
#endif
    if (renderer && renderer->getCameraController()) {
        auto* cam = renderer->getCameraController();
        ui::touchControls().setCameraController(cam);
#if defined(WOWEE_IOS)
        // Only suppress SDL's own mouse-look translation while the touch stick
        // is driving the camera; with a real mouse attached we want normal
        // mouse look, like the desktop build.
        cam->setRotationSuppressed(!SDL_HasMouse() &&
                                  ui::touchControls().isSteering());
#else
        // The touch controls turn the view themselves, from whichever finger is
        // doing it. SDL's own translation of the first finger must not turn it
        // as well, or a drag counts twice and the stick swings the camera.
        cam->setRotationSuppressed(true);
#endif
        cam->setSteering(ui::touchControls().isSteering() ||
                         ui::gamepadControls().isSteering());
    }
#endif
    runInGameStage("gameHandler->update", [&] {
        if (gameHandler) {
            // Walking off an edge starts a zero-launch-speed fall without a
            // JUMP opcode. Retain the physics takeoff direction even after
            // input release; observers extrapolate this arc from heartbeats.
            if (renderer && renderer->getCameraController() && !gameHandler->isOnTransport()) {
                const auto* camera = renderer->getCameraController();
                auto* movement = gameHandler->getMovementHandler();
                auto& info = movement->getMovementInfoMut();
                if (camera->isFalling() && !camera->isFlightAirborne() &&
                    camera->getAirborneSeconds() >= 0.15f &&
                    !info.hasFlag(game::MovementFlags::FALLING)) {
                    const auto velocity = core::coords::canonicalToServer(
                        core::coords::renderToCanonical(camera->getAirborneHorizontalVelocity()));
                    const float speed = std::hypot(velocity.x, velocity.y);
                    info.flags |= static_cast<uint32_t>(game::MovementFlags::FALLING);
                    info.jumpVelocity = 0.0f;
                    info.jumpXYSpeed = speed;
                    info.jumpCosAngle = speed > 0.0f ? velocity.x / speed : 0.0f;
                    info.jumpSinAngle = speed > 0.0f ? velocity.y / speed : 0.0f;
                    // The camera's state is last frame's (see beginFrame).
                    const uint32_t airborneMs = static_cast<uint32_t>(
                        std::lround(camera->getAirborneSeconds() * 1000.0f));
                    assert(movement->previousFrameStartMs() >= airborneMs);
                    movement->setFallStartMs(movement->previousFrameStartMs() - airborneMs);
                    LOG_DEBUG("Walk-off fall: elapsed=", camera->getAirborneSeconds(),
                              " horizontalSpeed=", speed);
                }
            }
            gameHandler->update(deltaTime);
        }
    });
    // The socket pump can disconnect and remove the local entity/camera during
    // this frame. The pre-frame state check cannot cover that transition.
    if (state != AppState::IN_GAME) return;
    if (gameHandler && gameHandler->getState() == game::WorldState::DISCONNECTED) {
        handleWorldDisconnect();
        return;
    }
    // NEW_WORLD removes the old entities and queues a world load. Finish that
    // load in update() before any stage reads the former player's render state.
    if (worldLoader_ && worldLoader_->hasPendingEntry()) return;
    // The interface's own frame: OnUpdate handlers, its animations and the
    // timers built on them. The handlers' time is also noted by kind, as
    // "scripts/OnUpdate" and its neighbours (core/frame_stage_times.hpp).
    if (addonManager_ && addonsLoaded_) {
        runInGameStage("addons->update", [&] { addonManager_->update(deltaTime); });
    }
    // Always unsheath on combat engage.
    inGameStep = "auto-unsheathe";
    updateCheckpoint = "in_game: auto-unsheathe";
    if (gameHandler) {
        const bool autoAttacking = gameHandler->isAutoAttacking();
        // Keep the attachment state consistent with the ongoing attack, not
        // just the initial false -> true transition. Z can be pressed after
        // combat has already started, and pre-WotLK servers briefly send
        // ATTACKSTOP while the client retains attack intent for a retry.
        const bool attackWeaponNeeded = autoAttacking || gameHandler->hasAutoAttackIntent();
        const auto& inventory = gameHandler->getInventory();
        const auto& mainHand = inventory.getEquipSlot(game::EquipSlot::MAIN_HAND);
        const auto& offHand = inventory.getEquipSlot(game::EquipSlot::OFF_HAND);
        const auto& ranged = inventory.getEquipSlot(game::EquipSlot::RANGED);
        const bool hasOffHandWeapon = !offHand.empty() &&
            game::isOffHandWeaponInventoryType(offHand.item.inventoryType);
        const bool hasRangedWeapon = !ranged.empty() &&
            (ranged.item.inventoryType == game::InvType::RANGED_BOW ||
             ranged.item.inventoryType == game::InvType::RANGED_GUN ||
             ranged.item.inventoryType == game::InvType::THROWN);
        const bool hasDrawableWeapon = !mainHand.empty() || hasOffHandWeapon || hasRangedWeapon;
        const auto* ac = renderer ? renderer->getAnimationController() : nullptr;
        const auto* cr = renderer ? renderer->getCharacterRenderer() : nullptr;
        const uint32_t charInstanceId = renderer ? renderer->getCharacterInstanceId() : 0;
        const bool castingOrSheathingPose =
            gameHandler->isCasting() ||
            (ac && ac->isSpellCastActive()) ||
            (cr && charInstanceId != 0 && cr->weaponSheathingAnimation(charInstanceId) != 0);
        if (attackWeaponNeeded && !castingOrSheathingPose && hasDrawableWeapon && appearanceComposer_ &&
            appearanceComposer_->isWeaponsSheathed()) {
            if (renderer && renderer->getAnimationController() &&
                renderer->getAnimationController()->getCombatState() != rendering::CombatFSM::State::MELEE_SWING) {
                renderer->getAnimationController()->playWeaponSheathAnimation(
                    appearanceComposer_->sheathSpot(game::EquipSlot::MAIN_HAND),
                    appearanceComposer_->sheathSpot(game::EquipSlot::OFF_HAND));
            }
            appearanceComposer_->setWeaponsSheathed(false);
            appearanceComposer_->loadEquippedWeapons();
        }
        // Swap back to melee weapon when melee auto-attack stops (unless a
        // repeating ranged attack such as Auto Shot is active or stun-suspended).
        if (!autoAttacking && wasAutoAttacking_ &&
            gameHandler->getAutoRepeatSpellId() == 0 &&
            gameHandler->getStunSuspendedAutoRepeatSpellId() == 0 &&
            appearanceComposer_ && appearanceComposer_->isShowingRanged()) {
            appearanceComposer_->showRangedWeapon(false);
        }
        wasAutoAttacking_ = autoAttacking;
    }

    // Weapons go away on entering the water. You cannot swim with a sword out,
    // and retail puts them away for you rather than leaving them drawn through
    // the swim cycle. No reach animation: the character is already swimming, and
    // the sheathe reach would be played over a stroke it does not fit.
    {
        auto* cc = renderer ? renderer->getCameraController() : nullptr;
        const bool swimmingNow = cc && cc->isSwimming();
        if (swimmingNow && !wasSwimmingForSheath_ && appearanceComposer_
            && !appearanceComposer_->isWeaponsSheathed()) {
            appearanceComposer_->setWeaponsSheathed(true);
            appearanceComposer_->loadEquippedWeapons();
        }
        wasSwimmingForSheath_ = swimmingNow;
    }

    // An animation whose AnimationData.WeaponFlags sheathe (0x04 / 0x10)
    // starting on the local character puts its weapons away: the original
    // sends CMSG_SETSHEATHED 0 about 0.1 s after SMSG_SPELL_START of Guile of
    // the Raptor (4153, ReadySpellOmni) and on /wave and /cheer, and the
    // weapons stay sheathed afterwards (pair 1, the other client's view of
    // UNIT_FIELD_BYTES_2). Once per animation start: an auto-attack drawing
    // the weapons during the animation is not undone.
    {
        auto* cr = renderer ? renderer->getCharacterRenderer() : nullptr;
        const uint32_t instanceId = renderer ? renderer->getCharacterInstanceId() : 0;
        const uint32_t sheathing = cr && instanceId ? cr->weaponSheathingAnimation(instanceId) : 0;
        if (sheathing != 0 && sheathing != lastWeaponSheathingAnimation_ && appearanceComposer_ &&
            !appearanceComposer_->isWeaponsSheathed()) {
            LOG_INFO("Animation ", sheathing, " sheathes the local character's weapons");
            appearanceComposer_->setWeaponsSheathed(true);
            appearanceComposer_->loadEquippedWeapons();
        }
        lastWeaponSheathingAnimation_ = sheathing;
    }

    // Toggle weapon sheathe state with Z (ignored while UI captures keyboard).
    inGameStep = "weapon-toggle input";
    updateCheckpoint = "in_game: weapon-toggle input";
    {
        const bool uiWantsKeyboard = ImGui::GetIO().WantCaptureKeyboard ||
                                     ui::interfaceTakingTypedInput();
        if (!uiWantsKeyboard && ui::KeybindingManager::getInstance().isCommandPressed("TOGGLESHEATH") && appearanceComposer_) {
            if (renderer && renderer->getAnimationController()) {
                renderer->getAnimationController()->playWeaponSheathAnimation(
                    appearanceComposer_->sheathSpot(game::EquipSlot::MAIN_HAND),
                    appearanceComposer_->sheathSpot(game::EquipSlot::OFF_HAND));
            }
            appearanceComposer_->toggleWeaponsSheathed();
            appearanceComposer_->loadEquippedWeapons();
        }
    }

    inGameStep = "world update";
    updateCheckpoint = "in_game: world update";
    runInGameStage("world->update", [&] {
        if (world) {
            world->update(deltaTime);
        }
    });
    inGameStep = "spawn/equipment queues";
    updateCheckpoint = "in_game: spawn/equipment queues";
    runInGameStage("spawn/equipment queues", [&] {
        if (entitySpawner_) entitySpawner_->update();
        if (auto* cr = renderer ? renderer->getCharacterRenderer() : nullptr) {
            cr->processPendingNormalMaps(4);
        }
    });
    // Self-heal missing creature visuals: if a nearby UNIT exists in
    // entity state but has no render instance, queue a spawn retry.
    inGameStep = "creature resync scan";
    updateCheckpoint = "in_game: creature resync scan";
    if (gameHandler) {
        static float creatureResyncTimer = 0.0f;
        creatureResyncTimer += deltaTime;
        if (creatureResyncTimer >= 3.0f) {
            creatureResyncTimer = 0.0f;

            glm::vec3 playerPos(0.0f);
            bool havePlayerPos = false;
            uint64_t playerGuid = gameHandler->getPlayerGuid();
            if (auto playerEntity = gameHandler->getEntityManager().getEntity(playerGuid)) {
                playerPos = glm::vec3(playerEntity->getX(), playerEntity->getY(), playerEntity->getZ());
                havePlayerPos = true;
            }

            // Counters for the summary below. "No NPCs at all" has three
            // possible causes that look identical in-world - the server
            // sent no units, the units exist but carry no display id, or
            // they exist and the spawner is refusing them - and the
            // difference decides where to look.
            int unitsSeen = 0, unitsNoDisplay = 0, unitsSpawned = 0, unitsQueued = 0;

            const float kResyncRadiusSq = 260.0f * 260.0f;
            for (const auto& pair : gameHandler->getEntityManager().getEntities()) {
                uint64_t guid = pair.first;
                const auto& entity = pair.second;
                if (!entity || guid == playerGuid) continue;
                if (entity->getType() != game::ObjectType::UNIT) continue;
                unitsSeen++;
                auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
                if (!unit || unit->getDisplayId() == 0) { unitsNoDisplay++; continue; }
                if (entitySpawner_->isCreatureSpawned(guid)) { unitsSpawned++; continue; }
                if (entitySpawner_->isCreaturePending(guid)) { unitsQueued++; continue; }

                if (havePlayerPos) {
                    glm::vec3 pos(unit->getX(), unit->getY(), unit->getZ());
                    glm::vec3 delta = pos - playerPos;
                    float distSq = glm::dot(delta, delta);
                    if (distSq > kResyncRadiusSq) continue;
                }

                float retryScale = 1.0f;
                {
                    using game::fieldIndex; using game::UF;
                    uint16_t si = fieldIndex(UF::OBJECT_FIELD_SCALE_X);
                    if (si != 0xFFFF) {
                        uint32_t raw = unit->getField(si);
                        if (raw != 0) {
                            float s2 = 1.0f;
                            s2 = std::bit_cast<float>(raw);
                            if (s2 > 0.01f && s2 < 100.0f) retryScale = s2;
                        }
                    }
                }
                entitySpawner_->queueCreatureSpawn(guid, unit->getDisplayId(),
                    unit->getX(), unit->getY(), unit->getZ(),
                    unit->getOrientation(), retryScale);
            }

            // Silent during normal play: this only speaks up when the
            // world holds units and none of them have a model.
            if (unitsSeen > 0 && unitsSpawned == 0) {
                LOG_WARNING("No creature models for ", unitsSeen,
                            " units in range (", unitsNoDisplay,
                            " without a display id, ", unitsQueued,
                            " queued, lookups built=",
                            entitySpawner_->areCreatureLookupsBuilt() ? "yes" : "no", ")");
            } else if (unitsSeen == 0) {
                static float noUnitsFor = 0.0f;
                noUnitsFor += 3.0f;
                if (noUnitsFor >= 9.0f) {
                    noUnitsFor = 0.0f;
                    LOG_WARNING("No UNIT entities in range at all - the server has "
                                "sent no creatures, or their update blocks were dropped");
                }
            }
        }
    }

    inGameStep = "gameobject/transport queues";
    updateCheckpoint = "in_game: gameobject/transport queues";
    runInGameStage("gameobject/transport queues", [&] {
        // GO/transport queues handled by entitySpawner_->update() above
    });
    inGameStep = "pending mount";
    updateCheckpoint = "in_game: pending mount";
    runInGameStage("processPendingMount", [&] {
        // Mount processing handled by entitySpawner_->update() above
    });
    // Update 3D quest markers above NPCs
    inGameStep = "quest markers";
    updateCheckpoint = "in_game: quest markers";
    runInGameStage("updateQuestMarkers", [&] {
        updateQuestMarkers();
    });
    runInGameStage("updateLootSparkles", [&] {
        updateLootSparkles();
    });
    // Sync server run speed to camera controller
    inGameStep = "post-update sync";
    updateCheckpoint = "in_game: post-update sync";
    runInGameStage("post-update sync", [&] { applyServerMovementState(deltaTime); });

    // Keep creature render instances aligned with authoritative entity positions.
    // This prevents desync where target circles move with server entities but
    // creature models remain at stale spawn positions.
    inGameStep = "creature render sync";
    updateCheckpoint = "in_game: creature render sync";
    runInGameStage("creature render sync", [&] { syncRenderInstancesToEntities(deltaTime); });
    // Movement heartbeat is sent from GameHandler::update() to avoid
    // duplicate packets from multiple update loops.

    } catch (const std::bad_alloc& e) {
        LOG_ERROR("OOM inside AppState::IN_GAME at step '", inGameStep, "': ", e.what());
        throw;
    } catch (const std::exception& e) {
        LOG_ERROR("Exception inside AppState::IN_GAME at step '", inGameStep, "': ", e.what());
        throw;
    }
}

void Application::update(float deltaTime) {
    ZoneScopedN("Application::update");
    const char* updateCheckpoint = "enter";
    try {
    // A reload asked for by the interface. Done here, between frames, because
    // the request comes from inside the Lua state that the reload destroys -
    // performing it at the call site would free the machinery mid-call.
    if (reloadUiPending_) {
        reloadUiPending_ = false;
        if (addonManager_) {
            // Told to the interface going away, as 2.4.3 does on every reload.
            if (gameHandler && gameHandler->isInWorld()) gameHandler->closeInteractionsForReload();
            addonManager_->reload();
            // The same three the /reload command sends, so an interface
            // reloaded from a popup comes up in the same state as one reloaded
            // from chat rather than waiting for events that already fired.
            // Silent through the login burst, for the same reason the load
            // itself is: the unit frames initialize their dropdowns on these
            // events, every initializer ends in UnitPopup_ShowMenu, and that
            // ends in PlaySound("igMainMenuOpen"). Eight of them arrive inside
            // thirty milliseconds and stack into one hit a few seconds after
            // entering the world. The real client is behind a loading screen
            // here. See LuaEngine::setUiSoundsSuppressed.
            addons::LuaEngine::setUiSoundsSuppressed(true);
            addonManager_->fireEvent("VARIABLES_LOADED");
            // After VARIABLES_LOADED, which is when the chat window
            // settings are available to be read. Every chat frame
            // answers this by applying its saved font, colour, size
            // and docked state; without it they keep the defaults
            // they were built with however much was saved.
            addonManager_->fireEvent("UPDATE_CHAT_WINDOWS");
            addonManager_->fireEvent("PLAYER_LOGIN");
            addonManager_->fireEvent("PLAYER_ENTERING_WORLD");
            // Then, as 2.4.3 after ReloadUI (pair 21): the login packets' state.
            for (const char* event : {"UPDATE_INVENTORY_ALERTS", "PLAYER_AURAS_CHANGED", "PET_BAR_UPDATE", "UPDATE_FACTION"})
                addonManager_->fireEvent(event);
            // PetFrame_OnLoad hid PetFrame while isInterfaceLoading() suppressed "pet";
            // re-announce an active pet so PetFrame and PetCastingBarFrame restore.
            if (gameHandler && gameHandler->getPetGuid() != 0) {
                addonManager_->fireEvent("UNIT_PET", {"player"});
                addonManager_->fireEvent("PET_UI_UPDATE");
            }
            // 2.4.3 follows a /reload with QUEST_LOG_UPDATE, which is what
            // redraws the quest log and the watch frame from the kept state.
            addonManager_->fireEvent("QUEST_LOG_UPDATE");
            addonManager_->fireEvent("UPDATE_PENDING_MAIL");
            if (gameHandler && gameHandler->isPlayerDead() && !gameHandler->isPlayerGhost()) {
                addonManager_->fireEvent("PLAYER_DEAD");
            }
            if (renderer) renderer->invalidateAreaAnnouncement();
            addons::LuaEngine::setUiSoundsSuppressed(false);
        }
    }
    // Update based on current state
    updateCheckpoint = "state switch";
    switch (state) {
        case AppState::FIRST_RUN:
            // Drawn, not driven: the extraction runs on its own thread and
            // the screen reads its progress while laying itself out.
            updateCheckpoint = "first_run: enter";
            break;

        case AppState::AUTHENTICATION:
            updateCheckpoint = "auth: enter";
            if (authHandler) {
                authHandler->update(deltaTime);
            }
            break;

        case AppState::REALM_SELECTION:
            updateCheckpoint = "realm_selection: enter";
            if (authHandler) {
                authHandler->update(deltaTime);
            }
            break;

        case AppState::CHARACTER_CREATION:
            updateCheckpoint = "char_creation: enter";
            if (gameHandler) {
                gameHandler->update(deltaTime);
            }
            if (uiManager) {
                uiManager->getCharacterCreateScreen().update(deltaTime);
            }
            break;

        case AppState::CHARACTER_SELECTION:
            updateCheckpoint = "char_selection: enter";
            if (gameHandler) {
                gameHandler->update(deltaTime);
            }
            break;

        case AppState::IN_GAME:
            // Checked before the frame rather than after it: everything below
            // reads a world that is no longer being updated.
            if (gameHandler &&
                gameHandler->getState() == game::WorldState::DISCONNECTED) {
                handleWorldDisconnect();
                break;
            }
            updateInGame(deltaTime, updateCheckpoint);
            break;

        case AppState::DISCONNECTED:
            // Handle disconnection
            break;
    }

    // Process any pending world entry request via WorldLoader
    if (worldLoader_ && state != AppState::DISCONNECTED) {
        if (worldLoader_->processPendingEntry()) {
            postBlockingLoadReset_ = true;
            deltaTime = 0.0f;
        }
    }

    // Update renderer (camera, etc.) only when in-game
    updateCheckpoint = "renderer update";
    if (renderer && state == AppState::IN_GAME) {
        auto rendererUpdateStart = std::chrono::steady_clock::now();
        try {
            renderer->update(deltaTime);
        } catch (const std::bad_alloc& e) {
            LOG_ERROR("OOM during Application::update stage 'renderer->update': ", e.what());
            throw;
        } catch (const std::exception& e) {
            LOG_ERROR("Exception during Application::update stage 'renderer->update': ", e.what());
            throw;
        }
        float ruMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - rendererUpdateStart).count();
        noteStageTime("renderer->update", ruMs);
        updateStagesMs_ += ruMs;
        // Units have been placed for this frame: their ground shadows. Read
        // by the world pass alone and gathered afresh each time, so a tick
        // that draws nothing gathers none.
        const auto shadowsStart = std::chrono::steady_clock::now();
        if (entitySpawner_ && tickDraws_) renderer->setUnitShadows(entitySpawner_->collectUnitShadows());
        const float shadowsMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - shadowsStart).count();
        noteStageTime("unit shadows", shadowsMs);
        updateStagesMs_ += shadowsMs;
        if (ruMs + shadowsMs > 50.0f) {
            LOG_WARNING("SLOW update stage 'renderer->update': ", ruMs + shadowsMs, "ms");
        }
        if (audioCoordinator_) {
            if (auto* ert = audioCoordinator_->getEnvironmentReverbTable();
                ert && !ert->isLoaded() && assetManager) {
                ert->initialize(assetManager.get());
            }
            audio::EnvironmentQuery envQuery;
            envQuery.reverbEnabled = addons::storedCVarValue("Sound_EnableReverb", "1") != "0";
            const auto* cam = renderer->getCamera();
            const glm::vec3 eyePos = cam ? cam->getPosition() : renderer->getCharacterPosition();
            const glm::vec3 probePos = (renderer->getCharacterInstanceId() != 0u)
                ? renderer->getCharacterPosition()
                : eyePos;
            if (const auto* water = renderer->getWaterRenderer()) {
                uint16_t liquidType = 0;
                const auto waterZ = water->getNearestWaterHeightAt(eyePos.x, eyePos.y, eyePos.z, 400.0f, &liquidType);
                // Exclude opaque magma/slime surfaces (basicType >= 2 in LiquidType, i.e. 2,3,6,7,...)
                const bool nonMagmaSlime = (liquidType == 0u) || (((liquidType - 1u) & 3u) < 2u);
                envQuery.submerged = waterZ.has_value() && (eyePos.z < *waterZ) && nonMagmaSlime;
            }
            if (const auto* wmo = renderer->getWMORenderer()) {
                if (const auto loc = wmo->getInteriorLocation(probePos, false)) {
                    envQuery.hasWmoLocation = true;
                    envQuery.insideInteriorWmo = (loc->groupFlags & 0x2000u) != 0u;
                    envQuery.wmoRootId = loc->rootId;
                    envQuery.wmoNameSet = loc->nameSet;
                    envQuery.wmoGroupId = loc->groupId;
                }
            }
            envQuery.areaId = renderer->getCurrentAreaId();
            envQuery.zoneId = renderer->getCurrentZoneId();
            audioCoordinator_->updateEnvironmentAcoustics(envQuery);
        }
    } else if (audioCoordinator_) {
        audioCoordinator_->clearEnvironmentAcoustics();
    }
    // Update UI
    updateCheckpoint = "ui update";
    if (uiManager) {
        const auto uiUpdateStart = std::chrono::steady_clock::now();
        try {
            uiManager->update(deltaTime);
        } catch (const std::bad_alloc& e) {
            LOG_ERROR("OOM during Application::update stage 'uiManager->update': ", e.what());
            throw;
        } catch (const std::exception& e) {
            LOG_ERROR("Exception during Application::update stage 'uiManager->update': ", e.what());
            throw;
        }
        const float uiUpdateMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - uiUpdateStart).count();
        noteStageTime("uiManager->update", uiUpdateMs);
        updateStagesMs_ += uiUpdateMs;
    }
    } catch (const std::bad_alloc& e) {
        LOG_ERROR("OOM in Application::update checkpoint '", updateCheckpoint, "': ", e.what());
        throw;
    } catch (const std::exception& e) {
        LOG_ERROR("Exception in Application::update checkpoint '", updateCheckpoint, "': ", e.what());
        throw;
    }
}

void Application::beatWatchdog() {
    watchdogHeartbeatMs_.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count(),
        std::memory_order_release);
}

void Application::render() {
#if defined(__ANDROID__) || defined(WOWEE_IOS)
    // Nothing to draw to between the activity leaving the foreground and coming
    // back. Acquiring an image from a destroyed swapchain is undefined, and the
    // frame would be thrown away regardless.
    //
    // update() has already opened an ImGui frame by this point, and ImGui wants
    // every frame closed before the next is opened - returning without doing so
    // aborted on the following NewFrame rather than on anything to do with the
    // surface. EndFrame closes it without drawing it.
    if (window && window->getVkContext() && window->getVkContext()->isSurfaceLost()) {
        if (ImGui::GetCurrentContext() && ImGui::GetFrameCount() > 0) {
            ImGui::EndFrame();
        }
        // The loop still runs, to keep reading the socket. It does not need to
        // run at frame rate to do that, and a phone in someone's pocket should
        // not be spending a core on it.
        SDL_Delay(50);
        return;
    }
#endif

    if (!renderer) {
        return;
    }

    // Mirrors the IN_GAME update stages: a frame that blocks long enough to trip the
    // watchdog needs to say which phase did it.
    auto runRenderStage = [this](const char* stageName, auto&& fn) {
        auto stageStart = std::chrono::steady_clock::now();
        fn();
        float stageMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - stageStart).count();
        noteStageTime(stageName, stageMs);
        // Stages named "a/b" run inside stage "a" and are already counted.
        if (std::strchr(stageName, '/') == nullptr) renderStagesMs_ += stageMs;
        if (stageMs > 50.0f) {
            LOG_WARNING("SLOW render stage '", stageName, "': ", stageMs, "ms");
        }
    };

#if defined(__ANDROID__) || defined(WOWEE_IOS)
    // Drawn into the background list, under everything the interface puts on
    // screen, and only while a thumb is holding it - and on iOS only without a
    // mouse, where the overlay is hidden and the client is the desktop one.
#if defined(WOWEE_IOS)
    if (!SDL_HasMouse()) {
        ui::touchControls().setInWorld(state == AppState::IN_GAME);
        ui::touchControls().draw();
    }
#else
    ui::touchControls().setInWorld(state == AppState::IN_GAME);
    ui::touchControls().draw();
#endif
#endif

    // A tick draws or it does not (core/draw_schedule.hpp). Drawing is
    // beginFrame, renderWorld and endFrame: a swapchain image, the command
    // buffer, the submit and the present. Everything else in this function
    // is the interface - layout, input delivery, script handlers, the ImGui
    // pass - and runs on every tick in the same order, because the next
    // tick's input is resolved against what it leaves behind. On an undrawn
    // tick the renderer is told at the two places it would have drawn, and
    // does there what drawing does besides the picture
    // (Renderer::passFrameUndrawn, passWorldUndrawn).
    const bool draws = tickDraws_;
    renderingFrame_ = true;
    if (draws) {
        runRenderStage("beginFrame", [&] { renderer->beginFrame(); });
    } else {
        runRenderStage("passFrameUndrawn", [&] { renderer->passFrameUndrawn(); });
    }

    // Only render 3D world when in-game
    if (state == AppState::IN_GAME) {
        if (draws) {
            runRenderStage("renderWorld", [&] {
                renderer->renderWorld(world ? world.get() : nullptr, gameHandler.get());
            });
        } else {
            runRenderStage("passWorldUndrawn", [&] { renderer->passWorldUndrawn(); });
        }
    }

    // Render performance HUD (within ImGui frame, before UI ends the frame)
    if (renderer) {
        runRenderStage("renderHUD", [&] { renderer->renderHUD(); });
    }

    // FrameXML and addon-built frames share the widget tree as the in-game
    // interface. This stage updates widget-backed offscreen models, runs layout
    // (including suppressed-frame hiding), and dispatches widget key/mouse
    // input; actual widget drawing runs later in frameXml->draw so panels sit
    // above nameplates and minimap blips added by uiManager->render.
    //
    // Gated on AppState::IN_GAME so frames built in-world do not remain visible
    // or receive input after /logout returns to character select.
    const bool drawWidgets = state == AppState::IN_GAME;
    if (drawWidgets && addonManager_ && addonManager_->getLuaEngine() && renderer) {
        runRenderStage("addonWidgets", [&] {
            const ImGuiIO& io = ImGui::GetIO();
            auto* engine = addonManager_->getLuaEngine();

            // Sync map screen rects and offscreen 3D model/portrait targets
            // feeding FrameXML widgets before layout and input run.
            runRenderStage("addonWidgets/models", [&] {
            if (gameHandler && assetManager) {
                auto& widgets = engine->widgets();
                // Both the world map (an ImGui window) and the minimap
                // (composited off-screen in beginFrame and drawn at its screen
                // rect during the overlay pass) are told where FrameXML placed
                // their host frames rather than handed a texture handle.
                if (auto* wmap = renderer->getWorldMap()) {
                    // The map settles on the player's zone a frame after the
                    // interface asked where it was, so it says when it has and
                    // the dropdowns are rebuilt from the answer rather than
                    // from the one before it.
                    if (wmap->takeViewChanged() && gameHandler) {
                        gameHandler->fireAddonEvent("WORLD_MAP_UPDATE", {});
                    }
                    ui::Widget* wm = worldMapWidgetId_
                        ? widgets.get(worldMapWidgetId_) : nullptr;
                    if (!wm || wm->name != "WorldMapDetailFrame") {
                        wm = widgets.findByName("WorldMapDetailFrame");
                        worldMapWidgetId_ = wm ? wm->id : 0;
                    }
                    if (wm && wm->visible && wm->rectW > 0.0f && wm->rectH > 0.0f) {
                        const float sc = widgets.uiScale();
                        wmap->setFrameRect(wm->left * sc,
                                           io.DisplaySize.y - (wm->bottom + wm->rectH) * sc,
                                           wm->rectW * sc, wm->rectH * sc, true);
                        const auto& mi = gameHandler->getMovementInfo();
                        auto* nav = mapNavigator();
                        wmap->setHostedPlayerMarker(
                            nav ? nav->project(gameHandler->getCurrentMapId(), mi.y, mi.x)
                                : std::nullopt);
                    } else {
                        wmap->clearFrameRect();
                    }
                }

                if (auto* map = renderer->getMinimap()) {
                    ui::Widget* mm = minimapWidgetId_
                        ? widgets.get(minimapWidgetId_) : nullptr;
                    if (!mm || mm->name != "Minimap") {
                        mm = widgets.findByName("Minimap");
                        minimapWidgetId_ = mm ? mm->id : 0;
                    }
                    if (mm && mm->visible && mm->rectW > 0.0f && mm->rectH > 0.0f) {
                        const float sc = widgets.uiScale();
                        map->setScreenRect(mm->left * sc,
                                           io.DisplaySize.y - (mm->bottom + mm->rectH) * sc,
                                           mm->rectW * sc, mm->rectH * sc);

                        // The zoom buttons move a number on the frame, and the
                        // map has to be told: Minimap:SetZoom is the interface
                        // saying what it wants, not the map changing. Six
                        // levels as WoW has them, zero furthest out.
                        map->applyInterfaceZoom(mm->zoomLevel, renderer->isPlayerIndoors());

                        // Minimap:PingLocation, which is all Minimap_OnClick
                        // does. The offsets are minimap-local interface units
                        // from the centre with +y up; the projection works in
                        // pixels with +y down, and the ratio of the two radii
                        // is what carries the scale, so both being interface
                        // units is enough.
                        if (mm->pingRequested) {
                            mm->pingRequested = false;
                            ui::MinimapView view;
                            view.viewRadius = map->getViewRadius();
                            view.mapRadius = mm->rectW * 0.5f;
                            if (map->isRotateWithCamera()) {
                                if (auto* cam = renderer->getCamera()) {
                                    const glm::vec3 fwd = cam->getForward();
                                    const float bearing = std::atan2(fwd.y, -fwd.x);
                                    view.cosBearing = std::cos(bearing);
                                    view.sinBearing = std::sin(bearing);
                                }
                            }
                            glm::vec3 playerRender = renderer->getCharacterInstanceId() != 0
                                ? renderer->getCharacterPosition()
                                : (renderer->getCamera() ? renderer->getCamera()->getPosition()
                                                         : glm::vec3(0.0f));
                            const glm::vec2 d = ui::minimapOffsetToRenderDelta(
                                mm->pingX, -mm->pingY, view);
                            const glm::vec3 canon = core::coords::renderToCanonical(
                                playerRender + glm::vec3(d.x, d.y, 0.0f));
                            if (gameHandler) gameHandler->sendMinimapPing(canon.x, canon.y);
                        }
                    } else {
                        map->clearScreenRect();
                    }
                }

                // How big to build a model view, from the frame it will be
                // drawn into.
                //
                // The aspect is the point. Every one of these was built at
                // 640x800 and stretched to fill a frame with a different shape:
                // the paperdoll's is 233x215, so the character was drawn a
                // third too wide, and the companion preview's is 288x160, so a
                // mount was more than twice too wide. Only the inspect frame
                // happened to match.
                //
                // In pixels, so a larger interface scale gets a larger image
                // rather than a blurrier one, and bounded either way: nothing
                // smaller than is worth compositing, nothing larger than the
                // paperdoll ever needed.
                // Where a Model frame's camera stands, relative to the model's
                // own character-sheet camera: placed for the model scale of the
                // last SetUnit, so a later SetModelScale grows the figure.
                const auto modelCameraScale = [](const ui::Widget& frame) {
                    return frame.modelLoadScale / frame.modelScale;
                };
                auto sizeFor = [&widgets](ui::UnitPortrait& view, const ui::Widget* frame) {
                    if (!frame || frame->rectW <= 0.0f || frame->rectH <= 0.0f) return;
                    const float scale = widgets.uiScale();
                    const auto clampDim = [](float v) {
                        return static_cast<int>(std::clamp(v, 64.0f, 800.0f));
                    };
                    view.setTargetSize(clampDim(frame->rectW * scale),
                                       clampDim(frame->rectH * scale));
                };

            runRenderStage("addonWidgets/paperdoll", [&] {
                // The paperdoll's figure, on the same terms as the portrait:
                // rendered only while a frame is there to show it, and told to
                // the widget every frame because the render target is rebuilt
                // whenever the model is.
                ui::Widget* doll = paperdollWidgetId_
                    ? widgets.get(paperdollWidgetId_) : nullptr;
                if (!doll || doll->name != "CharacterModelFrame") {
                    doll = widgets.findByName("CharacterModelFrame");
                    paperdollWidgetId_ = doll ? doll->id : 0;
                }
                if (doll && doll->visible) {
                    sizeFor(paperdollModel_, doll);
                    paperdollModel_.setFraming(ui::UnitPortrait::Framing::FullBody);
                    paperdollModel_.setModelFrameView(doll->modelFacing, modelCameraScale(*doll));
                    if (appearanceComposer_) {
                        paperdollModel_.setSheathState(appearanceComposer_->sheathState());
                    }
                    paperdollModel_.update(*gameHandler, assetManager.get(),
                                           renderer.get(), io.DeltaTime,
                                           appearanceComposer_
                                               ? appearanceComposer_->hiddenBrokenWeaponSlots() : 0u);
                    doll->externalTexture = paperdollModel_.textureId();
                } else if (doll) {
                    doll->externalTexture = 0;
                }

                // The dressing room. The player as they are, plus whatever
                // has been tried on - which is the player's own paperdoll with
                // an overlay, so it is built from the same character record.
                //
                // Two of them: the auction house has a dressing room of its
                // own, with its own try-on list, and a view each rather than a
                // shared one because sharing would let whichever drew last
                // decide what the other showed.
                struct DressUp {
                    const char* name;
                    ui::UnitPortrait* model;
                    uint32_t* widgetId;
                };
                // NOLINTBEGIN(modernize-use-designated-initializers) - a table
                // whose columns are its field names, with the struct in view
                // directly above.
                const DressUp kDressUps[] = {
                    {"DressUpModel",        &dressUpModel_,        &dressUpWidgetId_},
                    {"AuctionDressUpModel", &auctionDressUpModel_, &auctionDressUpWidgetId_},
                };
                // NOLINTEND(modernize-use-designated-initializers)
                for (const DressUp& room : kDressUps) {
                    ui::Widget* dressUp = *room.widgetId
                        ? widgets.get(*room.widgetId) : nullptr;
                    if (!dressUp || dressUp->name != room.name) {
                        dressUp = widgets.findByName(room.name);
                        *room.widgetId = dressUp ? dressUp->id : 0;
                    }
                    bool shown = false;
                    if (dressUp && dressUp->visible) {
                        const game::Character* self = nullptr;
                        for (const auto& c : gameHandler->getCharacters()) {
                            if (c.guid == gameHandler->getPlayerGuid()) { self = &c; break; }
                        }
                        if (self) {
                            // What they are wearing - from the same place the
                            // portrait beside it reads, not the character list,
                            // which holds the gear of the select screen - or
                            // nothing after Undress(), with the tried-on pieces
                            // laid over it in order, slot by slot.
                            std::array<uint32_t, 19> displayIds{};
                            std::array<uint8_t, 19> invTypes{};
                            if (!dressUp->modelUndressed) {
                                [[maybe_unused]] const bool known = gameHandler->getOtherPlayerEquipment(
                                    self->guid, displayIds, invTypes);
                                assert(known && "the player's own visible equipment");
                            }
                            namespace IT = game::InvType;
                            const auto at = [](game::EquipSlot slot) {
                                return static_cast<size_t>(slot);
                            };
                            // The ranged slot is not drawn: a rogue's thrown
                            // knife never shows in 2.4.3's dressing room.
                            displayIds[at(game::EquipSlot::RANGED)] = 0;
                            // Dual Wield passive: 674 (Warrior/Rogue/Hunter) or
                            // 30798 (Shaman Enhancement). Measured on native
                            // 2.4.3 (pair 19): only dual-wield characters route
                            // a 1H try-on to off-hand when main-hand is filled.
                            const auto& knownSpells = gameHandler->getKnownSpells();
                            const bool canDualWield =
                                knownSpells.count(674u) != 0 ||
                                knownSpells.count(30798u) != 0;
                            for (const auto& tried : dressUp->tryOnItems) {
                                ui::applyDressUpTryOn(displayIds, invTypes,
                                                      tried.displayInfoId,
                                                      tried.inventoryType,
                                                      canDualWield);
                            }
                            std::vector<game::EquipmentItem> worn;
                            for (size_t slot = 0; slot < displayIds.size(); ++slot) {
                                if (displayIds[slot] == 0) continue;
                                uint8_t invType = invTypes[slot];
                                if (slot == at(game::EquipSlot::OFF_HAND) &&
                                    invType == IT::ONE_HAND) {
                                    invType = IT::OFF_HAND;
                                }
                                worn.push_back({.displayModel = displayIds[slot],
                                                .inventoryType = invType,
                                                .enchantment = 0u});
                            }
                            const uint8_t gender =
                                (self->gender == game::Gender::FEMALE ||
                                 (self->gender == game::Gender::NONBINARY &&
                                  self->useFemaleModel)) ? 1 : 0;
                            sizeFor(*room.model, dressUp);
                            room.model->setFraming(ui::UnitPortrait::Framing::FullBody);
                            room.model->setModelFrameView(dressUp->modelFacing,
                                                          modelCameraScale(*dressUp));
                            shown = room.model->updatePlayer(
                                static_cast<uint8_t>(self->race), gender,
                                self->appearanceBytes, self->facialFeatures, worn,
                                assetManager.get(), renderer.get(), io.DeltaTime);
                        }
                    }
                    if (dressUp) {
                        dressUp->externalTexture = shown ? room.model->textureId() : 0;
                    }
                }

                // Frames that have been *told* which creature to show, rather
                // than frames that can work it out. The stable's paperdoll is
                // told a slot and the companion preview a mount or critter, and
                // in both cases only the binding knows which - so the id is
                // written onto the frame and this builds whatever it finds.
                struct CreatureModel {
                    const char* name;
                    ui::UnitPortrait* model;
                    uint32_t* widgetId;
                };
                // NOLINTBEGIN(modernize-use-designated-initializers) - a table
                // whose columns are its field names, with the struct in view
                // directly above.
                const CreatureModel kCreatureModels[] = {
                    {"PetStableModel",      &stableModel_,    &stableModelWidgetId_},
                    {"CompanionModelFrame", &companionModel_, &companionModelWidgetId_},
                };
                // NOLINTEND(modernize-use-designated-initializers)
                for (const CreatureModel& cm : kCreatureModels) {
                    ui::Widget* frame = *cm.widgetId ? widgets.get(*cm.widgetId) : nullptr;
                    if (!frame || frame->name != cm.name) {
                        frame = widgets.findByName(cm.name);
                        *cm.widgetId = frame ? frame->id : 0;
                    }
                    bool shown = false;
                    if (frame && frame->visible && frame->modelDisplayId != 0 &&
                        entitySpawner_) {
                        const std::string modelPath =
                            entitySpawner_->getModelPathForDisplayId(frame->modelDisplayId);
                        if (!modelPath.empty()) {
                            sizeFor(*cm.model, frame);
                            cm.model->setFraming(ui::UnitPortrait::Framing::FullBody);
                            shown = cm.model->updateCreature(
                                modelPath,
                                entitySpawner_->getCreatureSkinPaths(
                                    frame->modelDisplayId, modelPath),
                                assetManager.get(), renderer.get(), io.DeltaTime);
                        }
                    }
                    if (frame) {
                        frame->externalTexture = shown ? cm.model->textureId() : 0;
                    }
                }

                // The pet tab's figure: the pet at full length, from the same
                // display id its portrait is drawn from.
                {
                    ui::Widget* petModel = petModelWidgetId_
                        ? widgets.get(petModelWidgetId_) : nullptr;
                    if (!petModel || petModel->name != "PetModelFrame") {
                        petModel = widgets.findByName("PetModelFrame");
                        petModelWidgetId_ = petModel ? petModel->id : 0;
                    }
                    bool shown = false;
                    if (petModel && petModel->visible) {
                        std::string modelPath;
                        uint32_t petDisplayId = 0;
                        if (const uint64_t petGuid = gameHandler->getPetGuid()) {
                            if (game::Unit* u = gameHandler->getUnitByGuid(petGuid)) {
                                petDisplayId = u->getDisplayId();
                                if (petDisplayId != 0 && entitySpawner_) {
                                    modelPath =
                                        entitySpawner_->getModelPathForDisplayId(petDisplayId);
                                }
                            }
                        }
                        if (!modelPath.empty()) {
                            sizeFor(petModel_, petModel);
                            petModel_.setFraming(ui::UnitPortrait::Framing::FullBody);
                            shown = petModel_.updateCreature(
                                modelPath,
                                entitySpawner_->getCreatureSkinPaths(petDisplayId, modelPath),
                                assetManager.get(), renderer.get(), io.DeltaTime);
                        }
                    }
                    if (petModel) {
                        petModel->externalTexture = shown ? petModel_.textureId() : 0;
                    }
                }

                // The inspect window's figure, on the same terms as the
                // paperdoll's - a whole model rather than a face, and only
                // while the frame is up. Whoever was inspected rather than
                // whoever is targeted: the interface keeps showing the player
                // it was opened on while the target moves on, and the inspect
                // result is where that guid already lives.
                {
                    ui::Widget* inspectModel = inspectModelWidgetId_
                        ? widgets.get(inspectModelWidgetId_) : nullptr;
                    if (!inspectModel || inspectModel->name != "InspectModelFrame") {
                        inspectModel = widgets.findByName("InspectModelFrame");
                        inspectModelWidgetId_ = inspectModel ? inspectModel->id : 0;
                    }
                    bool shown = false;
                    if (inspectModel && inspectModel->visible) {
                        const auto* result = gameHandler->getInspectResult();
                        uint8_t race = 0, gender = 0, facial = 0;
                        uint32_t appearance = 0;
                        if (result && result->guid != 0 &&
                            gameHandler->getPlayerAppearance(result->guid, race, gender,
                                                             appearance, facial)) {
                            std::vector<game::EquipmentItem> worn;
                            std::array<uint32_t, 19> displayIds{};
                            std::array<uint8_t, 19> invTypes{};
                            if (gameHandler->getOtherPlayerEquipment(result->guid, displayIds,
                                                                     invTypes)) {
                                for (size_t slot = 0; slot < displayIds.size(); ++slot) {
                                    if (displayIds[slot] == 0) continue;
                                    worn.push_back({.displayModel = displayIds[slot],
                                                    .inventoryType = invTypes[slot],
                                                    .enchantment = 0u});
                                }
                            }
                            sizeFor(inspectModel_, inspectModel);
                            inspectModel_.setFraming(ui::UnitPortrait::Framing::FullBody);
                            inspectModel_.setModelFrameView(inspectModel->modelFacing,
                                                            modelCameraScale(*inspectModel));
                            {
                                const uint32_t gid = gameHandler->getEntityGuildId(result->guid);
                                if (const auto* qd = gid ? gameHandler->getGuildQueryData(gid) : nullptr) {
                                    pipeline::GuildTabardEmblem emb{qd->emblemStyle, qd->emblemColor,
                                                                    qd->borderStyle, qd->borderColor,
                                                                    qd->backgroundColor};
                                    if (emb.isValid()) inspectModel_.setGuildTabard(emb, false);
                                    else inspectModel_.clearGuildTabard();
                                } else {
                                    inspectModel_.clearGuildTabard();
                                }
                            }
                            shown = inspectModel_.updatePlayer(
                                race, gender, appearance, facial, worn,
                                assetManager.get(), renderer.get(), io.DeltaTime);
                        }
                    }
                    if (inspectModel) {
                        inspectModel->externalTexture = shown ? inspectModel_.textureId() : 0;
                    }
                }

                // Every other model frame bound with Model:SetUnit - addon
                // frames such as MangAdmin's target model. The named frames
                // above keep their own views and are skipped here.
                {
                    const core::ScopedFrameStage scanStage("addonWidgets/paperdoll/unit model scan");
                    const uint32_t named[] = {paperdollWidgetId_, dressUpWidgetId_,
                        auctionDressUpWidgetId_, petModelWidgetId_, stableModelWidgetId_,
                        companionModelWidgetId_, inspectModelWidgetId_};
                    std::unordered_set<uint32_t> live;
                    // The frames given a unit, found from the widgets handed
                    // out since the last frame (WidgetTree::TouchReader)
                    // rather than by asking every widget in the tree: 0.7ms
                    // a frame, usually for none.
                    const auto hasUnit = [](const ui::Widget& w) { return w.modelUnitGuid != 0; };
                    const std::vector<uint32_t> unitFrames = widgets.touchedIndex(
                        ui::WidgetTree::TouchReader::UnitModels, hasUnit);
                    if (ui::widgetSweepVerifyEnabled()) {
                        std::string first;
                        const uint64_t missing = widgets.missingFromIndex(
                            ui::WidgetTree::TouchReader::UnitModels, hasUnit, first);
                        if (missing > 0) {
                            LOG_ERROR("Widget verify: ", missing,
                                      " unit model frames not in the index, first '", first, "'");
                        }
                        core::noteFrameCount("widget verify: unit model index mismatches", missing);
                    }
                    for (const uint32_t id : unitFrames) {
                        ui::Widget* frame = widgets.get(id);
                        if (!frame || frame->modelUnitGuid == 0) continue;
                        if (std::find(std::begin(named), std::end(named), id) != std::end(named)) continue;
                        if (!frame->visible || frame->rectW <= 0.0f || frame->rectH <= 0.0f) {
                            frame->externalTexture = 0;
                            continue;
                        }
                        live.insert(id);
                        auto& slot = unitModels_[id];
                        if (!slot) {
                            slot = std::make_unique<ui::UnitPortrait>();
                            slot->setFraming(ui::UnitPortrait::Framing::FullBody);
                        }
                        sizeFor(*slot, frame);
                        slot->setModelFrameView(frame->modelFacing, modelCameraScale(*frame));
                        const uint64_t guid = frame->modelUnitGuid;
                        bool shown = false;
                        uint8_t race = 0, gender = 0, facial = 0;
                        uint32_t appearance = 0;
                        if (guid == gameHandler->getPlayerGuid()) {
                            if (frame->hasTabardDesign) {
                                slot->setGuildTabard(frame->tabardDesign, true);
                            } else {
                                slot->clearGuildTabard();
                            }
                            slot->update(*gameHandler, assetManager.get(), renderer.get(), io.DeltaTime,
                                         appearanceComposer_
                                             ? appearanceComposer_->hiddenBrokenWeaponSlots() : 0u);
                            shown = slot->textureId() != 0;
                        } else if (gameHandler->getPlayerAppearance(guid, race, gender, appearance, facial)) {
                            std::vector<game::EquipmentItem> worn;
                            std::array<uint32_t, 19> displayIds{};
                            std::array<uint8_t, 19> invTypes{};
                            if (gameHandler->getOtherPlayerEquipment(guid, displayIds, invTypes)) {
                                for (size_t s = 0; s < displayIds.size(); ++s) {
                                    if (displayIds[s] == 0) continue;
                                    worn.push_back({.displayModel = displayIds[s],
                                                    .inventoryType = invTypes[s],
                                                    .enchantment = 0u});
                                }
                            }
                            const uint32_t gid = gameHandler->getEntityGuildId(guid);
                            if (const auto* qd = gid ? gameHandler->getGuildQueryData(gid) : nullptr) {
                                pipeline::GuildTabardEmblem emb{qd->emblemStyle, qd->emblemColor,
                                                                qd->borderStyle, qd->borderColor,
                                                                qd->backgroundColor};
                                if (emb.isValid()) slot->setGuildTabard(emb, false);
                                else slot->clearGuildTabard();
                            } else {
                                slot->clearGuildTabard();
                            }
                            shown = slot->updatePlayer(race, gender, appearance, facial, worn,
                                                       assetManager.get(), renderer.get(), io.DeltaTime);
                        } else if (game::Unit* unit = gameHandler->getUnitByGuid(guid);
                                   unit && entitySpawner_ && unit->getDisplayId() != 0) {
                            const uint32_t display = unit->getDisplayId();
                            const std::string modelPath = entitySpawner_->getModelPathForDisplayId(display);
                            if (!modelPath.empty()) {
                                shown = slot->updateCreature(modelPath,
                                    entitySpawner_->getCreatureSkinPaths(display, modelPath),
                                    assetManager.get(), renderer.get(), io.DeltaTime);
                            }
                        }
                        frame->externalTexture = shown ? slot->textureId() : 0;
                    }
                    // Views are kept for the session, like the named passes'
                    // views: destroying one while its model loads are in
                    // flight crashed (SIGSEGV 13:21:30 after ClearTarget). A
                    // frame that is unbound or hidden only stops showing it.
                    for (const auto& [id, view] : unitModels_) {
                        if (live.contains(id)) continue;
                        if (ui::Widget* idle = widgets.get(id)) idle->externalTexture = 0;
                    }
                }

            });
            runRenderStage("addonWidgets/portrait", [&] {
                // PlayerPortrait and any textures populated via SetPortraitTexture
                // receive a fresh descriptor handle each frame so render-target
                // rebuilds never leave a stale texture id on a widget.
                ui::Widget* portrait = portraitWidgetId_
                    ? widgets.get(portraitWidgetId_) : nullptr;
                if (!portrait || portrait->name != "PlayerPortrait") {
                    portrait = widgets.findByName("PlayerPortrait");
                    portraitWidgetId_ = portrait ? portrait->id : 0;
                }
                if (portrait) {
                    sizeFor(unitPortrait_, portrait);
                    // A shapeshifted or morphed player is drawn from the
                    // display it wears, as the target portrait draws a morph:
                    // native 2.4.3 shows the cat's head on PlayerFrame in Cat
                    // Form. The display differs from UNIT_FIELD_NATIVEDISPLAYID.
                    std::string shiftedModel;
                    uint32_t shiftedDisplay = 0;
                    if (const uint16_t nativeField = game::fieldIndex(game::UF::UNIT_FIELD_NATIVEDISPLAYID);
                        nativeField != 0xFFFF && entitySpawner_) {
                        if (game::Unit* self = gameHandler->getUnitByGuid(gameHandler->getPlayerGuid())) {
                            const uint32_t native = self->getField(nativeField);
                            if (native != 0 && self->getDisplayId() != 0 && self->getDisplayId() != native) {
                                shiftedDisplay = self->getDisplayId();
                                shiftedModel = entitySpawner_->getModelPathForDisplayId(shiftedDisplay);
                            }
                        }
                    }
                    std::string playerCustomPortrait;
                    if (shiftedDisplay != 0 && entitySpawner_) {
                        playerCustomPortrait = entitySpawner_->getPortraitTexturePath(shiftedDisplay);
                    }
                    if (!playerCustomPortrait.empty()) {
                        portrait->externalTexture = 0;
                        portrait->texturePath = playerCustomPortrait;
                        portrait->texCoord[0] = 0.0f;
                        portrait->texCoord[1] = 1.0f;
                        portrait->texCoord[2] = 0.0f;
                        portrait->texCoord[3] = 1.0f;
                        portrait->texCoordRotated = false;
                        portrait->isCircularPortrait = true;
                        portrait->desaturated = rendering::shouldDesaturatePlayerPortrait(
                            gameHandler->isPlayerGhost());
                    } else if (shiftedDisplay != 0 && entitySpawner_) {
                        uint8_t pRace = 0, pGender = 0, pFacial = 0;
                        uint32_t pAppearance = 0;
                        if (!gameHandler->getPlayerAppearance(gameHandler->getPlayerGuid(),
                                                              pRace, pGender, pAppearance, pFacial)) {
                            for (const auto& c : gameHandler->getCharacters()) {
                                if (c.guid == gameHandler->getPlayerGuid()) {
                                    pRace = static_cast<uint8_t>(c.race);
                                    pGender = (c.gender == game::Gender::FEMALE ||
                                               (c.gender == game::Gender::NONBINARY && c.useFemaleModel)) ? 1u : 0u;
                                    pAppearance = c.appearanceBytes;
                                    pFacial = c.facialFeatures;
                                    break;
                                }
                            }
                        }
                        core::PlayerHumanoidMorph illusion;
                        bool renderedPortrait = false;
                        if (entitySpawner_->resolvePlayerIllusion(shiftedDisplay, pAppearance, pFacial,
                                                                  illusion, pRace, pGender) &&
                            (illusion.isEquipablePlayerIllusion || illusion.usePlayerAppearance) &&
                            game::hasPlayerModel(static_cast<game::Race>(illusion.targetRace))) {
                            const bool hideHelm = !gameHandler->isHelmVisible();
                            const bool hideCloak = !gameHandler->isCloakVisible();
                            std::vector<game::EquipmentItem> worn;
                            std::array<uint32_t, 19> displayIds{};
                            std::array<uint8_t, 19> invTypes{};
                            if (illusion.isEquipablePlayerIllusion &&
                                gameHandler->getOtherPlayerEquipment(gameHandler->getPlayerGuid(),
                                                                     displayIds, invTypes)) {
                                for (size_t slot = 0; slot < displayIds.size(); ++slot) {
                                    if (displayIds[slot] == 0) continue;
                                    if (hideHelm && slot == static_cast<size_t>(game::EquipSlot::HEAD)) continue;
                                    if (hideCloak && slot == static_cast<size_t>(game::EquipSlot::BACK)) continue;
                                    uint8_t invType = invTypes[slot];
                                    if (slot == static_cast<size_t>(game::EquipSlot::OFF_HAND) &&
                                        invType == game::InvType::ONE_HAND) {
                                        invType = game::InvType::OFF_HAND;
                                    }
                                    worn.push_back({.displayModel = displayIds[slot],
                                                    .inventoryType = invType,
                                                    .enchantment = 0u});
                                }
                            }
                            unitPortrait_.setBakedSkin("");
                            renderedPortrait = unitPortrait_.updatePlayer(
                                illusion.targetRace, illusion.targetSex,
                                illusion.appearanceBytes, illusion.facialHair, worn,
                                assetManager.get(), renderer.get(), io.DeltaTime,
                                illusion.textureRace, illusion.textureSex);
                        } else {
                            uint8_t nRace = 0, nSex = 0, nFacial = 0;
                            uint32_t nBytes = 0;
                            if (entitySpawner_->getHumanoidAppearance(shiftedDisplay, nRace, nSex,
                                                                      nBytes, nFacial)) {
                                std::vector<game::EquipmentItem> npcWorn;
                                for (const auto& [did, invType] :
                                         entitySpawner_->getHumanoidEquipment(shiftedDisplay)) {
                                    npcWorn.push_back({.displayModel = did, .inventoryType = invType,
                                                       .enchantment = 0u});
                                }
                                unitPortrait_.setBakedSkin(entitySpawner_->getHumanoidBakePath(shiftedDisplay));
                                renderedPortrait = unitPortrait_.updatePlayer(
                                    nRace, nSex, nBytes, nFacial, npcWorn,
                                    assetManager.get(), renderer.get(), io.DeltaTime);
                            }
                        }
                        if (!renderedPortrait && !shiftedModel.empty()) {
                            unitPortrait_.updateCreature(shiftedModel,
                                entitySpawner_->getCreatureSkinPaths(shiftedDisplay, shiftedModel),
                                assetManager.get(), renderer.get(), io.DeltaTime);
                        }
                    } else {
                        unitPortrait_.update(*gameHandler, assetManager.get(),
                                             renderer.get(), io.DeltaTime);
                    }
                    if (playerCustomPortrait.empty()) {
                        // Assigned every frame including when it is zero. Keeping
                        // the last good handle instead would leave the widget
                        // pointing at a descriptor set that has been destroyed -
                        // the render target is torn down whenever the model is
                        // rebuilt - and drawing from that is a use-after-free
                        // rather than a stale picture.
                        portrait->externalTexture = unitPortrait_.textureId();
                        portrait->isCircularPortrait = false;
                        portrait->desaturated = rendering::shouldDesaturatePlayerPortrait(
                            gameHandler->isPlayerGhost());
                    }
                }

                // Every texture SetPortraitTexture was told to fill with the
                // player. Assigned here rather than when it was asked for,
                // because the handle is rebuilt whenever the portrait's render
                // target is and one kept across that is stale. The list is
                // short - five frames name the player in all of FrameXML - so
                // this costs a handful of lookups rather than a scan.
                const std::string playerCustomPortrait =
                    (portrait && portrait->isCircularPortrait && portrait->externalTexture == 0)
                        ? portrait->texturePath : std::string();
                const uint64_t playerFace = playerCustomPortrait.empty() ? unitPortrait_.textureId() : 0;
                for (uint32_t id : widgets.playerPortraits()) {
                    if (ui::Widget* w = widgets.get(id)) {
                        w->externalTexture = playerFace;
                        w->isCircularPortrait = !playerCustomPortrait.empty();
                        if (!playerCustomPortrait.empty()) {
                            w->texturePath = playerCustomPortrait;
                            w->texCoord[0] = 0.0f;
                            w->texCoord[1] = 1.0f;
                            w->texCoord[2] = 0.0f;
                            w->texCoord[3] = 1.0f;
                            w->texCoordRotated = false;
                        }
                    }
                }

                // The target's face and the pet's, on the same terms as the
                // player's, and only while a frame is asking for one - each is
                // a whole offscreen model pass, and running it for a portrait
                // nothing draws costs a render and a composite every frame to
                // produce a picture nobody sees.
                //
                // A player from their appearance and anything else from its
                // display id. Both are read from what the world already has:
                // a creature is a model path, and a player's skin, face and
                // hair come off the update fields their spawn was built from.
                struct UnitFace {
                    const char* unit;
                    ui::UnitPortrait* portrait;
                    uint64_t guid;
                    /// A second name for the same unit, drawn from the same
                    /// view. "npc" and "questnpc" are one face under two names,
                    /// and giving each its own row would render it twice a
                    /// frame to produce the same picture.
                    const char* alias = nullptr;
                };
                // Party guids in the interface's order, which excludes the
                // player - party1 is the first other member in our own subgroup.
                std::array<uint64_t, 4> partyGuids{};
                {
                    const auto& party = gameHandler->getPartyData();
                    const bool raid = game::groupIsRaid(party.groupType);
                    int found = 0;
                    for (const auto& m : party.members) {
                        if (m.guid == gameHandler->getPlayerGuid()) continue;
                        if (raid && m.subGroup != party.subGroup) continue;
                        if (found >= 4) break;
                        partyGuids[static_cast<size_t>(found++)] = m.guid;
                    }
                }
                const uint64_t npcGuid = gameHandler->getInteractNpcGuid();
                // NOLINTBEGIN(modernize-use-designated-initializers) - a table
                // whose columns are its field names, with the struct in view
                // directly above.
                const UnitFace kFaces[] = {
                    // "npc" and "questnpc" are the same unit under two names -
                    // whoever the open window belongs to. The interface uses
                    // the second only in questframe and means nothing different
                    // by it.
                    {"npc", &npcPortrait_, npcGuid, "questnpc"},
                    {"target", &targetPortrait_,   gameHandler->getTargetGuid()},
                    {"pet",    &petPortrait_,      gameHandler->getPetGuid()},
                    {"focus",  &focusPortrait_,    gameHandler->getFocusGuid()},
                    {"party1", &partyPortraits_[0], partyGuids[0]},
                    {"party2", &partyPortraits_[1], partyGuids[1]},
                    {"party3", &partyPortraits_[2], partyGuids[2]},
                    {"party4", &partyPortraits_[3], partyGuids[3]},
                };
                // NOLINTEND(modernize-use-designated-initializers)
                for (const UnitFace& face : kFaces) {
                    static const std::vector<uint32_t> kNoAlias;
                    const auto& claimed = widgets.portraitsFor(face.unit);
                    const auto& alsoClaimed = face.alias
                        ? widgets.portraitsFor(face.alias) : kNoAlias;
                    if (claimed.empty() && alsoClaimed.empty()) continue;

                    bool built = false;
                    std::string customPortrait;
                    std::string modelPath;
                    face.portrait->setFraming(ui::UnitPortrait::Framing::Face);
                    face.portrait->setPanelBackdrop(std::string_view(face.unit) == "npc");
                    // Sized for the circle it is drawn into rather than for the
                    // paperdoll - the shape as much as the scale, since a
                    // portrait frame is square and the old target was not.
                    sizeFor(*face.portrait,
                            widgets.get(claimed.empty() ? alsoClaimed.front()
                                                        : claimed.front()));

                    // A player first, because a player has a display id too and
                    // it is the wrong thing to draw them from: it names the
                    // naked race model, with none of their skin, face or hair.
                    // The world already reads all three off their update
                    // fields, and now so does this.
                    uint8_t race = 0, gender = 0, facial = 0;
                    uint32_t appearance = 0;
                    // A morphed player (Little Red Riding Hood, polymorph) is
                    // drawn from its display, as a creature is: the original's
                    // portrait shows the transform, not the character.
                    uint32_t morphedDisplayId = 0;
                    bool morphed = false;
                    if (const uint16_t nativeField = game::fieldIndex(game::UF::UNIT_FIELD_NATIVEDISPLAYID);
                        face.guid != 0 && nativeField != 0xFFFF) {
                        if (game::Unit* u = gameHandler->getUnitByGuid(face.guid)) {
                            const uint32_t native = u->getField(nativeField);
                            morphed = native != 0 && u->getDisplayId() != 0 && u->getDisplayId() != native;
                            if (morphed) morphedDisplayId = u->getDisplayId();
                        }
                    }
                    bool usePlayerPortrait = false;
                    uint8_t drawRace = 0, drawGender = 0, drawFacial = 0;
                    uint8_t drawTexRace = 0, drawTexGender = 0xFF;
                    uint32_t drawAppearance = 0;
                    bool allowPlayerPortraitEquip = true;
                    if (face.guid != 0 &&
                        gameHandler->getPlayerAppearance(face.guid, race, gender,
                                                         appearance, facial)) {
                        if (!morphed) {
                            usePlayerPortrait = true;
                            drawRace = race;
                            drawGender = gender;
                            drawAppearance = appearance;
                            drawFacial = facial;
                        } else if (entitySpawner_) {
                            core::PlayerHumanoidMorph illusion;
                            if (entitySpawner_->resolvePlayerIllusion(morphedDisplayId, appearance, facial,
                                                                      illusion, race, gender) &&
                                (illusion.isEquipablePlayerIllusion || illusion.usePlayerAppearance) &&
                                game::hasPlayerModel(static_cast<game::Race>(illusion.targetRace))) {
                                usePlayerPortrait = true;
                                allowPlayerPortraitEquip = illusion.isEquipablePlayerIllusion;
                                drawRace = illusion.targetRace;
                                drawGender = illusion.targetSex;
                                drawTexRace = illusion.textureRace;
                                drawTexGender = illusion.textureSex;
                                drawAppearance = illusion.appearanceBytes;
                                drawFacial = illusion.facialHair;
                            }
                        }
                    }
                    if (usePlayerPortrait) {
                        // What they are visibly wearing, where it is known.
                        // Empty means the item queries have not come back, and
                        // the portrait leaves the model dressed as it was
                        // rather than stripping it.
                        // A real player (or CanEquip player illusion) composites their own skin; no bake.
                        face.portrait->setBakedSkin("");
                        bool hideHelm = false;
                        bool hideCloak = false;
                        if (face.guid == gameHandler->getPlayerGuid()) {
                            hideHelm = !gameHandler->isHelmVisible();
                            hideCloak = !gameHandler->isCloakVisible();
                        } else if (game::Unit* u = gameHandler->getUnitByGuid(face.guid)) {
                            const uint16_t pfIdx = game::fieldIndex(game::UF::PLAYER_FLAGS);
                            if (pfIdx != 0xFFFF) {
                                const uint32_t pf = u->getField(pfIdx);
                                hideHelm = (pf & 0x00000400u) != 0;
                                hideCloak = (pf & 0x00000800u) != 0;
                            }
                        }
                        std::vector<game::EquipmentItem> worn;
                        std::array<uint32_t, 19> displayIds{};
                        std::array<uint8_t, 19> invTypes{};
                        if (allowPlayerPortraitEquip &&
                            gameHandler->getOtherPlayerEquipment(face.guid, displayIds,
                                                                 invTypes)) {
                            for (size_t slot = 0; slot < displayIds.size(); ++slot) {
                                if (displayIds[slot] == 0) continue;
                                if (hideHelm && slot == static_cast<size_t>(game::EquipSlot::HEAD)) continue;
                                if (hideCloak && slot == static_cast<size_t>(game::EquipSlot::BACK)) continue;
                                worn.push_back({.displayModel = displayIds[slot],
                                                .inventoryType = invTypes[slot],
                                                .enchantment = 0u});
                            }
                        }
                        // Whether a model actually loaded, not whether one was
                        // asked for. A failed load leaves the view holding the
                        // last unit's face, and a frame that has just changed
                        // unit would go on showing it.
                        built = face.portrait->updatePlayer(
                            drawRace, drawGender, drawAppearance, drawFacial, worn,
                            assetManager.get(), renderer.get(), io.DeltaTime,
                            drawTexRace, drawTexGender);
                    } else {
                        // Out-of-range party members (!UnitIsVisible) have no entity in
                        // EntityManager and fall through to resolveUnitPortraitFallback(...)
                        // matching Native TBC 2.4.3 SetPortraitTexture rather than keeping
                        // a stale 3D render.
                        uint32_t displayId = 0;
                        if (face.guid != 0) {
                            // A unit, not any entity: the display id lives on
                            // Unit and on GameObject, and a targeted game
                            // object has no portrait to put one in.
                            if (game::Unit* u = gameHandler->getUnitByGuid(face.guid)) {
                                displayId = u->getDisplayId();
                            }
                        }
                        if (displayId != 0 && entitySpawner_) {
                            customPortrait = entitySpawner_->getPortraitTexturePath(displayId);
                        }
                        // Mirror image creatures (UNIT_FLAG2_MIRROR_IMAGE + SMSG_MIRRORIMAGE_DATA,
                        // e.g. Kil'jaeden's Sinister Reflections) carry the cloned player's
                        // skin, face, hair, and equipment separately from CreatureDisplayInfo.
                        if (customPortrait.empty() && face.guid != 0) {
                            if (const auto* mirror = gameHandler->getMirrorImageData(face.guid);
                                mirror && mirror->hasPlayerAppearance() &&
                                game::hasPlayerModel(static_cast<game::Race>(mirror->raceId))) {
                                std::array<uint32_t, 19> mDisplayIds{};
                                std::array<uint8_t, 19> mInvTypes{};
                                game::mirrorImageEquipmentToPlayerSlots(
                                    mirror->equipDisplayIds, mDisplayIds, mInvTypes);
                                std::vector<game::EquipmentItem> mirrorWorn;
                                for (size_t slot = 0; slot < mDisplayIds.size(); ++slot) {
                                    if (mDisplayIds[slot] == 0) continue;
                                    mirrorWorn.push_back({.displayModel = mDisplayIds[slot],
                                                          .inventoryType = mInvTypes[slot],
                                                          .enchantment = 0u});
                                }
                                face.portrait->setBakedSkin("");
                                if (mirror->guildId != 0) {
                                    if (const auto* qd = gameHandler->getGuildQueryData(mirror->guildId)) {
                                        pipeline::GuildTabardEmblem emblem;
                                        emblem.emblemStyle = qd->emblemStyle;
                                        emblem.emblemColor = qd->emblemColor;
                                        emblem.borderStyle = qd->borderStyle;
                                        emblem.borderColor = qd->borderColor;
                                        emblem.backgroundColor = qd->backgroundColor;
                                        face.portrait->setGuildTabard(emblem);
                                    } else {
                                        face.portrait->clearGuildTabard();
                                    }
                                } else {
                                    face.portrait->clearGuildTabard();
                                }
                                built = face.portrait->updatePlayer(
                                    mirror->raceId, mirror->gender,
                                    mirror->packedAppearanceBytes(), mirror->facialHair,
                                    mirrorWorn, assetManager.get(), renderer.get(), io.DeltaTime);
                            }
                        }
                        // A humanoid NPC - a guard, a questgiver, an innkeeper -
                        // is drawn the way a character is, from a race and the
                        // same skin, face and hair choices a player has.
                        // CreatureDisplayInfo leaves the skin fields empty for
                        // these, so loading one as a creature gives a shape with
                        // nothing on it. Tried first for that reason.
                        uint8_t nRace = 0, nSex = 0, nFacial = 0;
                        uint32_t nBytes = 0;
                        if (customPortrait.empty() && !built && displayId != 0 && entitySpawner_ &&
                            entitySpawner_->getHumanoidAppearance(displayId, nRace, nSex,
                                                                  nBytes, nFacial)) {
                            // Dressed, from the same row. A questgiver's helm
                            // and shoulders are most of what a portrait framed
                            // on the head can show of them.
                            std::vector<game::EquipmentItem> npcWorn;
                            for (const auto& [did, invType] :
                                     entitySpawner_->getHumanoidEquipment(displayId)) {
                                npcWorn.push_back({.displayModel = did, .inventoryType = invType,
                                                   .enchantment = 0u});
                            }
                            // The bake, where there is one - nearly always.
                            // It is the whole appearance already composited,
                            // armour included, which is the half this client
                            // cannot build for an NPC. The equipment above
                            // still matters: it decides the geosets, and the
                            // bake only paints what they draw.
                            face.portrait->setBakedSkin(
                                entitySpawner_->getHumanoidBakePath(displayId));
                            built = face.portrait->updatePlayer(
                                nRace, nSex, nBytes, nFacial, npcWorn,
                                assetManager.get(), renderer.get(), io.DeltaTime);
                        }
                        if (customPortrait.empty() && !built && displayId != 0 && entitySpawner_) {
                            modelPath = entitySpawner_->getModelPathForDisplayId(displayId);
                        }
                        if (!modelPath.empty()) {
                            built = face.portrait->updateCreature(
                                modelPath,
                                entitySpawner_->getCreatureSkinPaths(displayId, modelPath),
                                assetManager.get(), renderer.get(), io.DeltaTime);
                        }
                    }
                    const uint64_t drawn = (customPortrait.empty() && built) ? face.portrait->textureId() : 0;
                    const bool isPetSlot = std::string_view(face.unit) == "pet";
                    const bool isPlayerGuid = (face.guid != 0) && ((face.guid >> 48) == 0);
                    const bool isCreatureGuid = (face.guid != 0) && !isPlayerGuid && !isPetSlot;
                    const bool zeroVertexVisibleCreature =
                        isCreatureGuid && customPortrait.empty() && !built &&
                        !modelPath.empty() && assetManager &&
                        assetManager->fileExists(modelPath);
                    uint8_t fbRace = 0;
                    uint8_t fbGender = 0xFF;
                    if (drawn == 0 && customPortrait.empty() && isPlayerGuid) {
                        if (game::Unit* u = gameHandler->getUnitByGuid(face.guid)) {
                            const uint16_t b0Idx = game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0);
                            if (b0Idx != 0xFFFF) {
                                const uint32_t b0 = u->getField(b0Idx);
                                fbRace = static_cast<uint8_t>(b0 & 0xFF);
                                fbGender = static_cast<uint8_t>((b0 >> 16) & 0xFF);
                            }
                        }
                        if (fbRace == 0) fbRace = gameHandler->lookupPlayerRace(face.guid);
                        if (fbGender == 0xFF) fbGender = gameHandler->lookupPlayerGender(face.guid);
                        if (fbRace == 0) gameHandler->queryPlayerName(face.guid);
                    }
                    const std::string fallbackPortrait = ui::resolveUnitPortraitFallback(
                        drawn, customPortrait, face.guid, fbRace, fbGender,
                        isPetSlot, isCreatureGuid, zeroVertexVisibleCreature);
                    auto applyPortraitWidget = [&](ui::Widget* w) {
                        if (!w) return;
                        w->externalTexture = drawn;
                        w->isCircularPortrait = !customPortrait.empty() || zeroVertexVisibleCreature;
                        if (zeroVertexVisibleCreature) {
                            w->color[0] = 0.0f;
                            w->color[1] = 0.0f;
                            w->color[2] = 0.0f;
                            w->color[3] = 1.0f;
                        } else if (w->color[0] == 0.0f &&
                                   w->color[1] == 0.0f && w->color[2] == 0.0f) {
                            w->color[0] = 1.0f;
                            w->color[1] = 1.0f;
                            w->color[2] = 1.0f;
                        }
                        if (drawn == 0 && !fallbackPortrait.empty()) {
                            w->texturePath = fallbackPortrait;
                            w->texCoord[0] = 0.0f;
                            w->texCoord[1] = 1.0f;
                            w->texCoord[2] = 0.0f;
                            w->texCoord[3] = 1.0f;
                            w->texCoordRotated = false;
                        }
                    };
                    for (uint32_t id : claimed) applyPortraitWidget(widgets.get(id));
                    for (uint32_t id : alsoClaimed) applyPortraitWidget(widgets.get(id));
                }
            });
            }

            // Lay out first: hit testing reads the rects this produces, so
            // clicking a frame that moved this frame would otherwise use where
            // it used to be.
            //
            // Only the layout. The drawing waits until after the UI stage,
            // which is what puts the nameplates and the minimap's blips into
            // the same ImGui background list - and in a draw list the last
            // thing added is the thing on top. Drawing here put the panels
            // down first, so every player's name and health bar in the world
            // showed through the bags and the auction house.
            });
            runRenderStage("addonWidgets/layout", [&] {
#if defined(__ANDROID__) || defined(WOWEE_IOS)
            // The panel is filled edge to edge, cutout and rounded corners
            // included. Keep the interface out of what they cover.
            if (window) {
                SDL_Window* sdl = window->getSDLWindow();
                SDL_Rect safe{};
                int w = 0, h = 0;
                SDL_GetWindowSize(sdl, &w, &h);
                if (SDL_GetWindowSafeArea(sdl, &safe) && safe.w > 0 && safe.h > 0) {
                    static bool logged = false;
                    if (!logged) {
                        logged = true;
                        LOG_WARNING("Safe area ", safe.x, ",", safe.y, " ", safe.w, "x", safe.h,
                                    " of a ", w, "x", h, " window");
                    }
                    engine->widgets().setSafeInsets(
                        static_cast<float>(safe.x), static_cast<float>(safe.y),
                        static_cast<float>(std::max(w - (safe.x + safe.w), 0)),
                        static_cast<float>(std::max(h - (safe.y + safe.h), 0)));
                }
            }
#endif
            widgetRenderer_.layout(engine->widgets(), io.DisplaySize.x, io.DisplaySize.y);
            });

            // The client's own interface has first claim, but only over the
            // point the cursor is actually on.
            //
            // WantCaptureMouse is the wrong test: it is also true whenever any
            // ImGui item is active anywhere, and this client keeps a chat input
            // on screen. A focused input would hold it true for as long as it
            // held focus, and no addon frame would ever see the mouse no matter
            // where the cursor was. Asking whether a window is under the cursor
            // is the question that was meant.
            //
            // First claim, though, is claimed on the press. Once a frame has
            // taken one the interface keeps the mouse until it comes up again,
            // wherever the cursor goes in the meantime. A drag crosses the
            // screen by definition - spellbook to action bar passes over
            // whatever else is on the way - and dispatchMouse is the only thing
            // that advances the press state, so cutting it off part way does
            // not pause the drag, it strands it: OnDragStop and OnReceiveDrag
            // live on the release path and the release is never seen. That is
            // the whole of "cannot drag a spell to the action bar"; every link
            // in the chain below this one was already correct.
            const bool overClientUi = ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
                                      !engine->holdsMousePress();

            // The keys that open what FrameXML now owns.
            //
            // Each of this client's panels polls its own keybinding from
            // inside its own draw, so a panel that is no longer drawn never
            // sees the key - handing one over made it unopenable. The key has
            // to reach the replacement instead, which is FrameXML's own toggle
            // for that panel.
            runRenderStage("addonWidgets/keys", [&] {
            {
                using ui::UiElement;
                using K = ui::KeybindingManager;
                // Each key runs the body its binding has in the loaded
                // FrameXML's Bindings.xml (__WoweeBindingScripts), so the
                // panel opens the way the original opens it. Hand-written
                // calls drifted from the data: 2.4.3 binds TOGGLEQUESTLOG to
                // ToggleQuestLog(), which shows QuestLogFrame through
                // ShowUIPanel; ToggleFrame(QuestLogFrame) showed it outside
                // the panel manager, so CloseAllWindows did not know it and
                // Escape opened the game menu over it instead of closing it.
                // TOGGLELFGPARENT is ToggleLFGParentFrame() in 2.4.3 and
                // ToggleLFDParentFrame() in 3.3.5.
                struct Route { UiElement element; K::Action action; const char* binding; };
                // NOLINTBEGIN(modernize-use-designated-initializers) - a table
                // whose columns are its field names, with the struct in view
                // directly above.
                static const Route kRoutes[] = {
                    {UiElement::Bags,           K::Action::TOGGLE_BAGS,             "TOGGLEBACKPACK"},
                    {UiElement::Spellbook,      K::Action::TOGGLE_SPELLBOOK,        "TOGGLESPELLBOOK"},
                    {UiElement::QuestLog,       K::Action::TOGGLE_QUESTS,           "TOGGLEQUESTLOG"},
                    {UiElement::CharacterFrame, K::Action::TOGGLE_CHARACTER_SCREEN, "TOGGLECHARACTER0"},
                    {UiElement::WorldMap,       K::Action::TOGGLE_WORLD_MAP,        "TOGGLEWORLDMAP"},
                    {UiElement::Talents,        K::Action::TOGGLE_TALENTS,          "TOGGLETALENTS"},
                    {UiElement::Social,         K::Action::TOGGLE_GUILD_ROSTER,     "TOGGLESOCIAL"},
                    {UiElement::DungeonFinder,  K::Action::TOGGLE_DUNGEON_FINDER,   "TOGGLELFGPARENT"},
                };
                // NOLINTEND(modernize-use-designated-initializers)
                for (const Route& r : kRoutes) {
                    if (!ui::frameXmlOwns(r.element)) continue;
                    if (!K::getInstance().isActionPressed(r.action)) continue;
                    const std::string name = r.binding;
                    if (!engine->executeString(ui::bindingScriptLua(name), "binding " + name)) {
                        LOG_ERROR("Key route: binding ", name, " did not run");
                    }
                }
            }

            // After layout, because the range follows from the rects it just
            // resolved, and before the mouse, so a scroll bar enabled by this
            // frame's range can be clicked in it.
            // Both after layout: what is on screen and how far a frame can
            // scroll are answers layout produces, not things the interface
            // announced. Visibility first, because a panel's OnShow is what
            // fills it in and the size of what it filled is what the range is
            // then measured from.
            });
            runRenderStage("addonWidgets/engine", [&] {
            engine->reportEventListenersOnce();
            // Keep this after widget layout (addonWidgets/layout), which is
            // where suppressed windows are forced hidden. A suppressed frame
            // that some handler showed earlier this iteration is already hidden
            // again by the time this looks, so it never counts as having
            // appeared and its OnShow/OnHide never run. Several of those
            // handlers do real work: LootFrame_OnHide calls CloseLoot, which
            // releases the loot on the server - through the client's own loot
            // window, the one actually on screen. Moving this before layout
            // would take the player's loot.
            engine->updateVisibility();
            // After visibility, because a frame shown this frame is measured
            // this frame and its size is new rather than changed.
            engine->updateSizeChanges();
            engine->updateScrollRanges();
            });

            // A click that never reaches the interface and a click whose
            // handler does nothing look the same from the chair. Said once a
            // second while a button is actually held, so it costs nothing and
            // appears exactly when someone is wondering why nothing happened.
            if (overClientUi && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                static double lastSaid = 0.0;
                static core::LogBudget heldBudget(
                    5, "WidgetInput: click held over this client's own window");
                const double now = ImGui::GetTime();
                if (now - lastSaid > 1.0 && heldBudget.take()) {
                    lastSaid = now;
                    LOG_WARNING("WidgetInput: click held over this client's own "
                                "window, so it was not passed to the interface");
                }
            }

            if (overClientUi) {
                // Nothing below is going to run, so say so rather than leaving
                // the tree believing the cursor is still where it last saw it.
                engine->releaseMouseHover();
            } else {
                addons::LuaEngine::MouseButtons buttons;
                buttons.left   = ImGui::IsMouseDown(ImGuiMouseButton_Left);
                buttons.right  = ImGui::IsMouseDown(ImGuiMouseButton_Right);
                buttons.middle = ImGui::IsMouseDown(ImGuiMouseButton_Middle);
                buttons.button4 = ImGui::IsKeyDown(ImGuiKey_MouseX1);
                buttons.button5 = ImGui::IsKeyDown(ImGuiKey_MouseX2);
                bool worldCameraDragged = false;
                if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    const auto& input = Input::getInstance();
                    const glm::vec2 delta = input.getMouseReleasePosition(SDL_BUTTON_LEFT) -
                                            input.getMousePressPosition(SDL_BUTTON_LEFT);
                    const float threshold = core::clickDragThreshold();
                    const bool camDragged = renderer && renderer->getCameraController() &&
                                            renderer->getCameraController()->wasViewDraggedOnLastRelease();
                    worldCameraDragged = camDragged || (glm::dot(delta, delta) >= threshold * threshold);
                }
                engine->dispatchMouse(io.MousePos.x, io.MousePos.y,
                                      io.DisplaySize.y, buttons, worldCameraDragged);
            }
        });
    }

    if (replayViewer_) drawReplayViewer();

    // Render UI on top (ends ImGui frame with ImGui::Render())
    if (uiManager) {
        runRenderStage("uiManager->render", [&] {
            // Not wrapped in an upload batch, though the temptation is
            // strong: nine screens here upload icons one texture at a time,
            // each submitting and waiting on the shared immediate fence, and
            // batching them took this stage from 682ms to under 200.
            //
            // It also broke correctness, which is why it is not done. This
            // stage does not only build draw lists - character previews on the
            // character select, character create, and inventory screens render
            // models to offscreen targets inside it, and those are real draws.
            // With the batch still open they sampled images whose uploads had
            // not been submitted, and validation began reporting
            // VK_IMAGE_LAYOUT_UNDEFINED one second into every run rather than
            // only at the moment the device was lost.
            //
            // The stall is real and worth fixing, but it has to be fixed where
            // the uploads are - around each screen's icon loop, inside which
            // nothing draws - not around a stage that draws.
            uiManager->render(state, authHandler.get(), gameHandler.get());
        });

        // The interface, over the world and everything the world drew on top
        // of itself. Laid out much earlier, because the frame's clicks are
        // resolved against those rects; drawn here, because the stage above is
        // what adds the nameplates and the minimap blips to the background
        // draw list and the last thing added to one is the thing on top.
        //
        // The same guard the layout runs under, so the two never disagree
        // about whether there is an interface to draw.
        if (drawWidgets && addonManager_ && addonManager_->getLuaEngine() && renderer) {
            runRenderStage("frameXml->draw", [&] {
                const ImGuiIO& uiIo = ImGui::GetIO();
                widgetRenderer_.draw(addonManager_->getLuaEngine()->widgets(),
                                     uiIo.DisplaySize.x, uiIo.DisplaySize.y);
            });
            // __WoweeDumpWidgetRects, answered once the frame it was asked in
            // has been laid out and drawn.
            auto& tree = addonManager_->getLuaEngine()->widgets();
            if (const std::string path = tree.takeRectDumpRequest(); !path.empty()) {
                if (tree.writeRectDump(path)) {
                    LOG_WARNING("Widget rect dump: ", tree.size() - 1, " widgets, ",
                                tree.drawOrder().size(), " drawn, to ", path);
                } else {
                    LOG_ERROR("Widget rect dump: cannot write ", path);
                }
            }
        }

        // Only now is the draw data closed.
        uiManager->finishImGuiFrame();

        runRenderStage("mapWindow", [&] { updateMapWindow(); });
    }

    if (draws) runRenderStage("endFrame", [&] { renderer->endFrame(); });
    if (draws) {
        const auto& t = renderer->lastEndFrameTimes();
        noteStageTime("endFrame/post-process", t.postProcess);
        noteStageTime("endFrame/interface", t.interface);
        noteStageTime("endFrame/submit", t.submit);
        noteStageTime("endFrame/present", t.present);
        // Processor time of this thread inside the present: a present that
        // waits has little, one that copies or spins in the driver has as
        // much as it took (core/thread_cpu_time.hpp).
        if (t.presentUserCpu >= 0.0f) {
            noteStageTime("endFrame/present/cpu in user code", t.presentUserCpu);
            noteStageTime("endFrame/present/cpu in kernel", t.presentSystemCpu);
        }
        if (t.presentGpuWait >= 0.0f) {
            noteStageTime("endFrame/present/wait for the GPU", t.presentGpuWait);
            noteStageTime("endFrame/present/copy to shared memory", t.presentCopy);
            noteStageTime("endFrame/present/put and release", t.presentPut);
        }
        noteStageTime("beginFrame/wait for frame slot", t.frameWait);
        noteStageTime("beginFrame/acquire image", t.acquire);
    }

    // A picture of the client, written once and then done with.
    //
    // What a screen looks like cannot be checked by reading the code that draws
    // it - the login card in particular is measured before it is drawn, and a
    // row counted in one place and not the other comes out as a sheet taller
    // than what is on it, which nothing but looking will catch. The in-game
    // screenshot key cannot reach the login screen, which is where that card is.
    // Counted in drawn frames: there is no new picture to settle or to take
    // on a tick that draws nothing.
    if (const char* shot = std::getenv("WOWEE_SCREENSHOT"); draws && shot != nullptr) {
        // Let the interface settle first: ImGui sizes much of its layout from
        // what it measured last frame, and hides a window outright for its
        // first frame or two while it fits itself.
        if (++screenshotFrames_ == kScreenshotFrame) {
            renderer->captureScreenshot(shot);
            running = false;
        }
    }

    // A recording of the client, from start-up, then done with - the recorder
    // checked end to end without a world to stand in or a key to press:
    // WOWEE_RECORD=<file.mp4>, for WOWEE_RECORD_SECONDS (five by default).
    // Started once the interface has settled, as the screenshot is; stopped by
    // quitting, which finishes the file on the way out.
    if (const char* record = std::getenv("WOWEE_RECORD"); draws && record != nullptr && *record != '\0') {
        ++envRecordFrames_;
        if (envRecordFrames_ == kScreenshotFrame) {
            std::string error;
            if (renderer->startRecording(record, error)) {
                envRecordStart_ = std::chrono::steady_clock::now();
            } else {
                LOG_WARNING("WOWEE_RECORD: could not start: ", error);
                running = false;
            }
        } else if (envRecordFrames_ > kScreenshotFrame) {
            const char* limit = std::getenv("WOWEE_RECORD_SECONDS");
            const double seconds = (limit && *limit) ? std::atof(limit) : 5.0;
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - envRecordStart_).count() >= seconds) {
                running = false;
            }
        }
    }

    // What the widget tree, the script handlers and the engine's sweeps noted
    // for themselves this frame, into the same report as the stages above.
    for (auto& [name, note] : core::frameStageNotes().stages) {
        if (note.calls == 0) continue;
        noteStageTime(name.c_str(), static_cast<float>(note.ms));
        stageStats_[name].calls += note.calls;
        note = core::FrameStageNote{};
    }
    stageStatFrames_ += 1;
    reportStageTimes();
    renderingFrame_ = false;
    processDeferredLeaveWorld();
}

void Application::noteStageTime(const char* stage, float milliseconds) {
    auto& stat = stageStats_[stage];
    stat.totalMs += milliseconds;
    stat.frames += 1;
    if (milliseconds > stat.worstMs) stat.worstMs = milliseconds;
}

void Application::reportStageTimes() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    if (stageStatsSince_.time_since_epoch().count() == 0) {
        stageStatsSince_ = now;
        return;
    }
    const float windowMs = duration<float, std::milli>(now - stageStatsSince_).count();
    if (windowMs < 10000.0f) return;

    if (stageStatFrames_ > 0) {
        const float fps = stageStatFrames_ * 1000.0f / windowMs;
        const bool loud = frameProfileEnabled_;
        std::ostringstream head;
        head << "frame budget over " << static_cast<int>(windowMs / 1000.0f)
             << "s: " << stageStatFrames_ << " frames, " << fps << " fps, "
             << windowMs / static_cast<float>(stageStatFrames_) << "ms each";
        if (loud) LOG_WARNING(head.str()); else LOG_INFO(head.str());
        // Worst first: the stage to look at is the one taking the time, and a
        // long tail matters more than an average on a device that stutters.
        std::vector<std::pair<double, std::string>> byCost;
        byCost.reserve(stageStats_.size());
        for (const auto& [name, stat] : stageStats_) {
            byCost.emplace_back(stat.totalMs, name);
        }
        std::sort(byCost.rbegin(), byCost.rend());
        for (const auto& [total, name] : byCost) {
            const auto& stat = stageStats_[name];
            if (stat.frames == 0) continue;
            std::ostringstream line;
            line << "  " << name << ": "
                 << static_cast<float>(total / stageStatFrames_) << "ms/frame avg, "
                 << stat.worstMs << "ms worst, "
                 << static_cast<int>(100.0 * total / windowMs) << "% of the window";
            // A stage that notes itself can run many times a frame or not in
            // every frame: say how often, so 0.4ms of OnEvent reads as forty
            // handlers rather than as one slow one.
            if (stat.calls > 0) {
                line << ", " << static_cast<float>(stat.calls) / static_cast<float>(stageStatFrames_)
                     << " calls/frame, in " << stat.frames << " frames";
            }
            if (loud) LOG_WARNING(line.str()); else LOG_INFO(line.str());
        }
        // What the loop's parts leave unaccounted: the frame outside every
        // part (the reporting itself), and update() and render() outside the
        // stages they time. A large number here is a stage missing a timer.
        {
            double loopMs = 0.0;
            for (const auto& [name, stat] : stageStats_) {
                if (name.rfind("loop/", 0) == 0) loopMs += stat.totalMs;
            }
            const auto total = [&](const char* name) {
                const auto it = stageStats_.find(name);
                return it == stageStats_.end() ? 0.0 : it->second.totalMs;
            };
            const auto say = [&](const char* what, double ms) {
                std::ostringstream line;
                line << "  " << what << ": " << static_cast<float>(ms / stageStatFrames_)
                     << "ms/frame avg, " << static_cast<int>(100.0 * ms / windowMs)
                     << "% of the window";
                if (loud) LOG_WARNING(line.str()); else LOG_INFO(line.str());
            };
            say("outside the loop's parts", windowMs - loopMs);
            say("loop/update outside its stages", total("loop/update") - updateStagesMs_);
            say("loop/render outside its stages", total("loop/render") - renderStagesMs_);
        }
        auto& notes = core::frameStageNotes();
        for (auto& [name, count] : notes.counts) {
            std::ostringstream line;
            line << "  count " << name << ": " << count << " ("
                 << static_cast<float>(count) / static_cast<float>(stageStatFrames_)
                 << " per frame)";
            if (loud) LOG_WARNING(line.str()); else LOG_INFO(line.str());
            count = 0;
        }
        // Which handlers the script time went to, most expensive first
        // (WOWEE_FRAME_PROFILE only: naming the owner of every call costs).
        if (!notes.detail.empty()) {
            std::vector<std::pair<double, std::string>> owners;
            owners.reserve(notes.detail.size());
            for (const auto& [name, note] : notes.detail) owners.emplace_back(note.ms, name);
            std::sort(owners.rbegin(), owners.rend());
            constexpr size_t kOwnersListed = 25;
            for (size_t i = 0; i < owners.size() && i < kOwnersListed; ++i) {
                const auto& note = notes.detail[owners[i].second];
                LOG_WARNING("  script ", owners[i].second, ": ",
                            static_cast<float>(note.ms / stageStatFrames_), "ms/frame avg, ",
                            static_cast<float>(note.calls) / static_cast<float>(stageStatFrames_),
                            " calls/frame");
            }
            notes.detail.clear();
        }
    }

    // The GPU's own breakdown, from the last completed frame rather than an
    // average: the CPU stages above are where the frame *waits*, and once
    // beginFrame and endFrame dominate they say nothing about which pass the
    // GPU spent it in. One frame is enough to rank the passes, and reading a
    // window of them would mean keeping the marks alive across slots.
    if (renderer && renderer->getVkContext()) {
        const auto& gpu = renderer->getVkContext()->gpuTimings();
        if (!gpu.empty()) {
            double total = 0.0;
            for (const auto& [name, ms] : gpu) total += ms;
            std::ostringstream head;
            head << "  GPU, last frame: " << total << "ms across " << gpu.size()
                 << " passes";
            if (frameProfileEnabled_) LOG_WARNING(head.str()); else LOG_INFO(head.str());
            for (const auto& [name, ms] : gpu) {
                std::ostringstream line;
                line << "    " << name << ": " << ms << "ms";
                if (frameProfileEnabled_) LOG_WARNING(line.str()); else LOG_INFO(line.str());
            }
            // ...and whether any of that is worth believing.
            //
            // A mark is a timestamp, and this driver resolves a timestamp
            // against the render pass that contains it rather than the draw:
            // every mark inside one pass reads the same clock, so the first
            // mark absorbs the whole pass and the rest report a couple of
            // microseconds. That is how a profile came to say terrain cost
            // 14ms and that the characters, the buildings, the water and
            // every doodad in the city came to twenty microseconds between
            // them. Passes that read sensibly are the ones with a render pass
            // to themselves. Rather than let the breakdown be taken at face
            // value, count the collapsed marks and name the way round it.
            int collapsed = 0;
            for (const auto& [name, ms] : gpu) {
                (void)name;
                if (ms < 0.02) ++collapsed;
            }
            if (collapsed >= 2 && total > 1.0) {
                std::ostringstream note;
                note << "    (" << collapsed << " of those read under 20us: this driver "
                        "resolves a timestamp to its render pass, so the first mark in a "
                        "pass holds the whole pass and the rest are empty. Run with "
                        "WOWEE_PASS_ABLATION=1 to attribute the scene pass.)";
                if (frameProfileEnabled_) LOG_WARNING(note.str()); else LOG_INFO(note.str());
            }
        }
    }

    stageStats_.clear();
    updateStagesMs_ = 0.0;
    renderStagesMs_ = 0.0;
    stageStatFrames_ = 0;
    stageStatsSince_ = now;
}

void Application::setupUICallbacks() {
    // Everything below binds references by dereferencing these, and four of
    // them are only created inside `if (assetManager->initialize(...))`. When
    // that fails they stay null, `*entitySpawner_` binds a reference to
    // address zero, and the first callback to touch a member writes through
    // it - the mount callback, which fires from handleLoginVerifyWorld, so the
    // client came up, listed the characters, and died the instant the world
    // was entered. Reported as issue #117 with the fault address 0x9f8, which
    // is a member offset from nothing.
    //
    // A reference bound to null is undefined the moment it is bound, so the
    // check has to be here rather than inside the callbacks.
    if (!entitySpawner_ || !renderer || !gameHandler || !assetManager ||
        !uiManager || !authHandler || !appearanceComposer_) {
        LOG_ERROR("Cannot wire the interface callbacks: ",
                  !assetManager ? "asset manager" :
                  !entitySpawner_ ? "entity spawner" :
                  !appearanceComposer_ ? "appearance composer" :
                  !renderer ? "renderer" :
                  !gameHandler ? "game handler" :
                  !uiManager ? "UI manager" : "auth handler",
                  " was never created - the game data path is the usual reason. "
                  "The client will run without them rather than crash on the "
                  "first packet that needs one.");
        return;
    }

    // ── UI screen callbacks (auth, realm, character selection/creation) ──
    uiScreenCallbacks_ = std::make_unique<UIScreenCallbackHandler>(
        *uiManager, *gameHandler, *authHandler, expansionRegistry_.get(),
        assetManager.get(),
        [this](AppState s) { setState(s); });
    uiScreenCallbacks_->setupCallbacks();

    // ── World entry, unstuck, hearthstone, bind point ──
    worldEntryCallbacks_ = std::make_unique<WorldEntryCallbackHandler>(
        *renderer, *gameHandler, worldLoader_.get(), entitySpawner_.get(),
        assetManager.get());
    worldEntryCallbacks_->setupCallbacks();

    // ── Entity spawn/despawn (creatures, players, game objects) ──
    entitySpawnCallbacks_ = std::make_unique<EntitySpawnCallbackHandler>(
        *entitySpawner_, *renderer, *gameHandler,
        [this](uint64_t guid) {
            uint64_t localGuid = gameHandler ? gameHandler->getPlayerGuid() : 0;
            uint64_t activeGuid = gameHandler ? gameHandler->getActiveCharacterGuid() : 0;
            return (localGuid != 0 && guid == localGuid) ||
                   (activeGuid != 0 && guid == activeGuid) ||
                   (spawnedPlayerGuid_ != 0 && guid == spawnedPlayerGuid_);
        });
    entitySpawnCallbacks_->setupCallbacks();

    // ── Animation: death, respawn, swing, hit, spell, emote, charge, etc. ──
    animationCallbacks_ = std::make_unique<AnimationCallbackHandler>(
        *entitySpawner_, *renderer, *gameHandler, *appearanceComposer_);
    animationCallbacks_->setupCallbacks();

    // ── NPC interaction: greeting, farewell, vendor, aggro voice ──
    npcInteractionCallbacks_ = std::make_unique<NPCInteractionCallbackHandler>(
        *entitySpawner_, *gameHandler, audioCoordinator_.get());
    npcInteractionCallbacks_->setupCallbacks();
    gameHandler->setNpcPanelEmotesCallback(
        [this](uint64_t guid, const std::vector<std::pair<uint32_t, uint32_t>>& delayEmotes) {
            npcPanelEmotes_.start(guid, delayEmotes);
        });
    gameHandler->setLocalNpcInteractTalkCallback(
        [this](uint64_t /*npcGuid*/) {
            if (!renderer) return;
            auto* ac = renderer->getAnimationController();
            if (!ac) return;
            if (ac->isMoving() || ac->isInCombat() || ac->isMounted()) return;
            if (auto* cc = renderer->getCameraController()) {
                if (cc->isSwimming() || cc->isJumping() || !cc->isGrounded()) return;
            }
            ac->playEmote("talk");
        });

    // ── Audio: music, sound effects, level-up, achievement, LFG ──
    audioCallbacks_ = std::make_unique<AudioCallbackHandler>(
        *assetManager, audioCoordinator_.get(), renderer.get(),
        uiManager.get(), *gameHandler);
    audioCallbacks_->setupCallbacks();

    // ── Transport: mount, taxi, transport spawn/move ──
    transportCallbacks_ = std::make_unique<TransportCallbackHandler>(
        *entitySpawner_, *renderer, *gameHandler, appearanceComposer_.get());
    transportCallbacks_->setupCallbacks();
}

void Application::spawnPlayerCharacter() {
    if (playerCharacterSpawned) return;
    if (!renderer || !renderer->getCharacterRenderer() || !renderer->getCamera()) return;

    auto* charRenderer = renderer->getCharacterRenderer();
    auto* camera = renderer->getCamera();
    bool loaded = false;
    // A nonbinary character chose which body to wear, and that choice lives on
    // the character rather than in the gender. Without it this took the
    // two-argument default - the male model - so the paper doll and the
    // character screen showed the body the player picked and the world showed
    // the other one. The voice below already resolves it this way.
    bool useFemaleModel = false;
    if (playerGender_ == game::Gender::NONBINARY && gameHandler) {
        if (const game::Character* ch = gameHandler->getActiveCharacter()) {
            useFemaleModel = ch->useFemaleModel;
        }
    }
    std::string m2Path =
        game::getPlayerModelPath(playerRace_, playerGender_, useFemaleModel);

    // Try loading selected character model from MPQ
    if (assetManager && assetManager->isInitialized()) {
        auto m2Data = assetManager->readFile(m2Path);
        if (!m2Data.empty()) {
            auto model = pipeline::M2Loader::load(m2Data);
            if (model.name.empty()) model.name = m2Path;

            // Load skin file for submesh/batch data
            std::string skinPath = pipeline::skinPathForM2(m2Path);
            auto skinData = assetManager->readFile(skinPath);
            if (!skinData.empty() && model.version >= 264) {
                pipeline::M2Loader::loadSkin(skinData, model);
            }

            if (model.isValid()) {
                // Log texture slots
                for (size_t ti = 0; ti < model.textures.size(); ti++) {
                    auto& tex = model.textures[ti];
                    LOG_INFO("  Texture ", ti, ": type=", tex.type, " name='", tex.filename, "'");
                }

                // Resolve textures from CharSections.dbc via AppearanceComposer
                PlayerTextureInfo texInfo;
                bool useCharSections = true;
                if (appearanceComposer_) {
                    uint32_t appearanceBytes = 0;
                    uint8_t facialFeatures = 0;
                    if (gameHandler) {
                        const game::Character* activeChar = gameHandler->getActiveCharacter();
                        if (activeChar) {
                            appearanceBytes = activeChar->appearanceBytes;
                            facialFeatures = activeChar->facialFeatures;
                        }
                    }
                    texInfo = appearanceComposer_->resolvePlayerTextures(
                        model, playerRace_, playerGender_, appearanceBytes, useFemaleModel,
                        facialFeatures);
                }

                // Load external .anim files for sequences with external data.
                // Sequences WITH flag 0x20 have their animation data inline in the M2 file.
                // Sequences WITHOUT flag 0x20 store data in external .anim files.
                pipeline::loadExternalAnimations(*assetManager, m2Path, m2Data, model);

                charRenderer->loadModel(model, 1);

                // Apply composited textures via AppearanceComposer (saves skin state for re-compositing)
                if (useCharSections && appearanceComposer_) {
                    appearanceComposer_->compositePlayerSkin(1, texInfo);
                }

                loaded = true;
                LOG_INFO("Loaded character model: ", m2Path, " (", model.vertices.size(), " verts, ",
                         model.bones.size(), " bones, ", model.sequences.size(), " anims, ",
                         model.indices.size(), " indices, ", model.batches.size(), " batches");
                // Log all animation sequence IDs
                for (size_t i = 0; i < model.sequences.size(); i++) {
                }
            }
        }
    }

    // Fallback: create a simple cube if MPQ not available
    if (!loaded) {
        pipeline::M2Model testModel;
        float size = 2.0f;
        glm::vec3 cubePos[] = {
            {-size, -size, -size}, { size, -size, -size},
            { size,  size, -size}, {-size,  size, -size},
            {-size, -size,  size}, { size, -size,  size},
            { size,  size,  size}, {-size,  size,  size}
        };
        for (const auto& pos : cubePos) {
            pipeline::M2Vertex v;
            v.position = pos;
            v.normal = glm::normalize(pos);
            v.texCoords[0] = glm::vec2(0.0f);
            v.boneWeights[0] = 255;
            v.boneWeights[1] = v.boneWeights[2] = v.boneWeights[3] = 0;
            v.boneIndices[0] = 0;
            v.boneIndices[1] = v.boneIndices[2] = v.boneIndices[3] = 0;
            testModel.vertices.push_back(v);
        }
        uint16_t cubeIndices[] = {
            0,1,2, 0,2,3, 4,6,5, 4,7,6,
            0,4,5, 0,5,1, 2,6,7, 2,7,3,
            0,3,7, 0,7,4, 1,5,6, 1,6,2
        };
        for (uint16_t idx : cubeIndices)
            testModel.indices.push_back(idx);

        pipeline::M2Bone bone;
        bone.keyBoneId = -1;
        bone.flags = 0;
        bone.parentBone = -1;
        bone.submeshId = 0;
        bone.pivot = glm::vec3(0.0f);
        testModel.bones.push_back(bone);

        pipeline::M2Sequence seq{};
        seq.id = 0;
        seq.duration = 1000;
        testModel.sequences.push_back(seq);

        testModel.name = "TestCube";
        testModel.globalFlags = 0;
        charRenderer->loadModel(testModel, 1);
        LOG_INFO("Loaded fallback cube model (no MPQ data)");
    }

    // Spawn character at the camera controller's default position (matches hearthstone).
    // Most presets snap to floor; explicit WMO-floor presets keep their authored Z.
    auto* camCtrl = renderer->getCameraController();
    glm::vec3 spawnPos = camCtrl ? camCtrl->getDefaultPosition()
                                 : (camera->getPosition() - glm::vec3(0.0f, 0.0f, 5.0f));
    if (spawnSnapToGround && renderer->getTerrainManager()) {
        auto terrainH = renderer->getTerrainManager()->getHeightAt(spawnPos.x, spawnPos.y);
        if (terrainH) {
            spawnPos.z = *terrainH + 0.1f;
        }
    }
    uint32_t instanceId = charRenderer->createInstance(1, spawnPos,
        glm::vec3(0.0f), 1.0f);  // Scale 1.0 = normal WoW character size

    if (instanceId > 0) {
	        // Set up third-person follow
	        renderer->getCharacterPosition() = spawnPos;
	        renderer->setCharacterFollow(instanceId);

	        // Build default geosets for the active character via AppearanceComposer
	        uint8_t hairStyleId = 0;
	        uint8_t facialId = 0;
	        uint8_t raceId = 0;
	        uint8_t sexId = 0;
	        if (gameHandler) {
	            if (const game::Character* ch = gameHandler->getActiveCharacter()) {
	                hairStyleId = static_cast<uint8_t>((ch->appearanceBytes >> 16) & 0xFF);
	                facialId = ch->facialFeatures;
	                raceId = static_cast<uint8_t>(ch->race);
	                sexId = static_cast<uint8_t>(ch->gender);
	            }
	        }
	        auto activeGeosets = appearanceComposer_
	            ? appearanceComposer_->buildDefaultPlayerGeosets(raceId, sexId, hairStyleId, facialId)
	            : std::unordered_set<uint16_t>{};
	        charRenderer->setActiveGeosets(instanceId, activeGeosets);
	        // The player's type 8 slot is filled from CharSections by
	        // resolvePlayerTextures above, so the head-detail batch has art to
	        // draw and is worth drawing. Nothing else is set up for it.
	        charRenderer->setDrawSkinExtra(instanceId, true);

        // Play idle animation
        charRenderer->playAnimation(instanceId, rendering::anim::STAND, true);
        LOG_INFO("Spawned player character at (",
                static_cast<int>(spawnPos.x), ", ",
                static_cast<int>(spawnPos.y), ", ",
                static_cast<int>(spawnPos.z), ")");
        playerCharacterSpawned = true;

        // Set voice profile to match character race/gender
        if (auto* asm_ = audioCoordinator_ ? audioCoordinator_->getActivitySoundManager() : nullptr) {
            // Voice art is filed under the same race folder as the models -
            // Scourge for the Undead - so it comes from the one table in
            // core/character_paths.hpp. The two names here were always equal.
            const char* raceFolder = core::raceModelFolder(static_cast<uint32_t>(playerRace_));
            const char* raceBase = raceFolder;
            bool useFemaleVoice = (playerGender_ == game::Gender::FEMALE);
            if (playerGender_ == game::Gender::NONBINARY && gameHandler) {
                if (const game::Character* ch = gameHandler->getActiveCharacter()) {
                    useFemaleVoice = ch->useFemaleModel;
                }
            }
            asm_->setCharacterVoiceProfile(std::string(raceFolder), std::string(raceBase), !useFemaleVoice);
        }

        // Track which character's appearance this instance represents so we can
        // respawn if the user logs into a different character without restarting.
        spawnedPlayerGuid_ = gameHandler ? gameHandler->getActiveCharacterGuid() : 0;
        spawnedAppearanceBytes_ = 0;
        spawnedFacialFeatures_ = 0;
        if (gameHandler) {
            if (const game::Character* ch = gameHandler->getActiveCharacter()) {
                spawnedAppearanceBytes_ = ch->appearanceBytes;
                spawnedFacialFeatures_ = ch->facialFeatures;
            }
        }

        // Set up camera controller for first-person player hiding
        if (renderer->getCameraController()) {
            renderer->getCameraController()->setCharacterRenderer(charRenderer, instanceId);
        }

        // Load equipped weapons (sword + shield)
        if (appearanceComposer_) appearanceComposer_->loadEquippedWeapons();
    }
}

void Application::refreshPlayerCharacterModel() {
    if (!playerCharacterSpawned || !gameHandler) return;
    const game::Character* ch = gameHandler->getActiveCharacter();
    if (!ch) return;
    // Only rebuild when the visible appearance actually changed. PLAYER_BYTES_2
    // also carries rest state, so the appearance hook fires on entering/leaving
    // inns and cities - a full respawn on those would be needless and jarring.
    if (ch->appearanceBytes == spawnedAppearanceBytes_ &&
        ch->facialFeatures == spawnedFacialFeatures_) {
        return;
    }
    LOG_INFO("Rebuilding player model in place for appearance change (barber shop)");

    // Keep the character exactly where it is - this is the same respawn path
    // teleport uses (so equipment/geometry are fully re-applied), just live.
    const glm::vec3 savedPos = renderer ? renderer->getCharacterPosition() : glm::vec3(0.0f);

    if (renderer && renderer->getCharacterRenderer()) {
        uint32_t oldInst = renderer->getCharacterInstanceId();
        if (oldInst > 0) {
            renderer->setCharacterFollow(0);
            if (auto* ac = renderer->getAnimationController()) ac->clearMount();
            renderer->getCharacterRenderer()->removeInstance(oldInst);
        }
    }
    playerCharacterSpawned = false;
    spawnedPlayerGuid_ = 0;
    spawnedAppearanceBytes_ = 0;
    spawnedFacialFeatures_ = 0;

    spawnSnapToGround = false; // don't snap Z - stay at the current position
    spawnPlayerCharacter();

    if (renderer) renderer->getCharacterPosition() = savedPos;

    // Force equipment geosets/textures to be re-composited onto the fresh model
    // next frame - the respawn only builds the base body, and equipment isn't
    // "dirty" (nothing was equipped), so without this the model loses its armor.
    if (gameHandler) gameHandler->resetEquipmentDirtyTracking();
}

void Application::buildFactionHostilityMap(uint8_t playerRace) {
    if (!assetManager || !gameHandler) return;
    gameHandler->registerFactionMapBuilder([this, playerRace](uint32_t factionTemplateId) {
        game::buildFactionHostilityMap(*assetManager, *gameHandler, playerRace, factionTemplateId);
    }, game::playerRaceFactionTemplate(playerRace));
}

// Render bounds/position queries - delegates to EntitySpawner
bool Application::getRenderBoundsForGuid(uint64_t guid, glm::vec3& outCenter, float& outRadius) const {
    if (entitySpawner_) return entitySpawner_->getRenderBoundsForGuid(guid, outCenter, outRadius);
    return false;
}

bool Application::getSelectionRadiusForGuid(uint64_t guid, float& outRadius) const {
    return entitySpawner_ && entitySpawner_->getSelectionRadiusForGuid(guid, outRadius);
}

bool Application::getRenderFootZForGuid(uint64_t guid, float& outFootZ) const {
    if (entitySpawner_) return entitySpawner_->getRenderFootZForGuid(guid, outFootZ);
    return false;
}

void Application::setGameObjectHighlight(uint64_t guid, float strength) {
    if (!renderer) return;
    auto* m2 = renderer->getM2Renderer();
    if (!m2) return;
    // Remove the previous object highlight before applying hover or press feedback.
    m2->clearInstanceHighlights();
    if (guid == 0 || !entitySpawner_) return;
    const auto& objects = entitySpawner_->getGameObjectInstances();
    auto it = objects.find(guid);
    // A building drawn as a WMO has no M2 instance to light; it keeps the
    // cursor and the name, which is what it had before.
    if (it == objects.end() || it->second.isWmo) return;
    m2->setInstanceHighlight(it->second.instanceId, strength);
}

bool Application::getRenderPositionForGuid(uint64_t guid, glm::vec3& outPos) const {
    if (entitySpawner_) return entitySpawner_->getRenderPositionForGuid(guid, outPos);
    return false;
}

void Application::loadQuestMarkerModels() {
    // The shared M2 renderer loads each authored variant when its first
    // quest status arrives. A world transition drops the previous placements.
    if (renderer && renderer->getQuestMarkerRenderer()) {
        renderer->getQuestMarkerRenderer()->clear();
    }
}

void Application::updateLootSparkles() {
    auto* sparkles = renderer ? renderer->getLootSparkles() : nullptr;
    if (!sparkles || !gameHandler) return;
    auto* m2 = renderer->getM2Renderer();
    const uint16_t goDynamic = game::fieldIndex(game::UF::GAMEOBJECT_DYNAMIC);
    std::vector<rendering::LootSparkles::Spot> spots;
    for (const auto& [guid, entity] : gameHandler->getEntityManager().getEntities()) {
        if (!entity) continue;
        if (entity->getType() == game::ObjectType::GAMEOBJECT) {
            // At the model origin, as the original places it: over
            // GnomeBigGear (origin at the hub, half buried) the stars rise
            // from its rim, not from above its box.
            if (goDynamic == 0xFFFF)
                throw std::runtime_error("update_fields.json lacks GAMEOBJECT_DYNAMIC; deploy current expansion metadata");
            if (!game::gameObjectSparkles(entity->getField(goDynamic)) || !m2 || !entitySpawner_) continue;
            const auto& objects = entitySpawner_->getGameObjectInstances();
            const auto it = objects.find(guid);
            if (it == objects.end() || it->second.isWmo) continue;
            rendering::LootSparkles::Spot spot{.guid = guid, .roomSource = it->second.instanceId};
            float boxHeight = 0.0f;
            float boundRadius = 0.0f;
            if (!m2->getInstancePosition(it->second.instanceId, spot.position) ||
                !m2->getInstanceCollisionBounds(it->second.instanceId, boxHeight, boundRadius)) continue;
            spot.scale = rendering::LootSparkles::objectScale(boxHeight, boundRadius);
            spots.push_back(spot);
            continue;
        }
        if (entity->getType() != game::ObjectType::UNIT) continue;
        // Dead and marked lootable - the flag the server sends only to a player
        // allowed to loot the body, so a corpse tapped by someone else stays dull.
        const auto* unit = static_cast<const game::Unit*>(entity.get());
        if (unit->getHealth() != 0) continue;
        if ((unit->getDynamicFlags() & game::UNIT_DYNFLAG_LOOTABLE) == 0) continue;
        rendering::LootSparkles::Spot spot{.guid = guid};
        float selectionRadius = 0.0f;
        if (getSelectionRadiusForGuid(guid, selectionRadius))
            spot.scale = rendering::LootSparkles::corpseScale(selectionRadius);
        if (getRenderPositionForGuid(guid, spot.position)) spots.push_back(spot);
    }
    sparkles->update(m2, assetManager.get(), spots);
}

void Application::updateQuestMarkers() {
    if (!gameHandler || !renderer) {
        return;
    }

    auto* questMarkerRenderer = renderer->getQuestMarkerRenderer();
    if (!questMarkerRenderer) {
        static bool logged = false;
        if (!logged) {
            LOG_WARNING("QuestMarkerRenderer not available!");
            logged = true;
        }
        return;
    }

    // Service markers share one placement per NPC with quest markers.
    // A visible quest cue takes priority over flight-point discovery.
    auto questStatuses = gameHandler->getNpcQuestStatuses();
    for (const auto& [guid, status] : gameHandler->getTaxiNodeStatuses()) {
        if (status == game::TaxiNodeStatus::Undiscovered)
            questStatuses.try_emplace(guid, game::QuestGiverStatus::NONE);
    }

    // Clear all markers (we'll re-add active ones)
    questMarkerRenderer->clear();

    static bool firstRun = true;
    int markersAdded = 0;

    // Add markers for NPCs and GameObjects with quest status
    for (const auto& [guid, status] : questStatuses) {
        // One mapping for all places that draw this - see quest_giver_status.hpp.
        const auto visual = game::questMarkerVisual(status);
        int markerType = visual.markerType;
        const float markerGrayscale = visual.grayscale;

        auto entity = gameHandler->getEntityManager().getEntity(guid);
        if (!entity) {
            static std::unordered_set<uint64_t> said;
            if (said.insert(guid).second) {
                LOG_WARNING("Quest marker: status ", static_cast<int>(status), " for 0x",
                            std::hex, guid, std::dec, " but no such entity");
            }
            continue;
        }
        if (entity->getType() == game::ObjectType::UNIT &&
            game::taxiDiscoveryMarkerVisible(gameHandler->getTaxiNodeStatus(guid), markerType >= 0)) {
            markerType = 3;
        }

        if (markerType < 0) continue;

        if (!entitySpawner_) continue;

        glm::vec3 anchorPos(0.0f);

        if (entity->getType() == game::ObjectType::GAMEOBJECT) {
            const auto& objects = entitySpawner_->getGameObjectInstances();
            const auto goIt = objects.find(guid);
            if (goIt == objects.end()) continue;
            auto go = std::static_pointer_cast<game::GameObject>(entity);
            const float goScale =
                (std::isfinite(goIt->second.scale) && goIt->second.scale > 0.001f)
                    ? goIt->second.scale
                    : 1.0f;
            bool haveAnchor = false;
            if (!goIt->second.isWmo && assetManager) {
                auto* m2 = renderer->getM2Renderer();
                glm::vec3 goPos(0.0f);
                if (!m2 || !m2->getInstancePosition(goIt->second.instanceId, goPos)) {
                    goPos = core::coords::canonicalToRender(
                        glm::vec3(go->getX(), go->getY(), go->getZ()));
                }
                if (auto localAtt18 = questMarkerRenderer->resolveGameObjectAttachment18(
                        goIt->second.displayId, *assetManager)) {
                    anchorPos = rendering::transformGameObjectAttachment18(
                        goPos, go->effectiveRotation(), goScale, *localAtt18);
                    haveAnchor = true;
                }
            }
            if (!haveAnchor) {
                glm::vec3 worldMin(0.0f);
                glm::vec3 worldMax(0.0f);
                bool haveBounds = false;
                if (goIt->second.isWmo) {
                    auto* wmo = renderer->getWMORenderer();
                    haveBounds = wmo && wmo->getInstanceWorldBounds(goIt->second.instanceId, worldMin, worldMax);
                } else {
                    auto* m2 = renderer->getM2Renderer();
                    haveBounds = m2 && m2->getInstanceVisualWorldBounds(goIt->second.instanceId, worldMin, worldMax);
                }
                if (!haveBounds) continue;
                anchorPos = rendering::gameObjectQuestMarkerFallbackAnchor(worldMin, worldMax);
            }
            questMarkerRenderer->setMarker(
                guid, anchorPos, markerType, goScale, markerGrayscale,
                /*isUnit=*/false, /*unitWorldNameVisible=*/false);
            {
                static std::unordered_set<uint64_t> said;
                if (said.insert(guid).second) {
                    LOG_INFO("Quest marker (GO): 0x", std::hex, guid, std::dec, " type ", markerType,
                             " at ", anchorPos.x, ",", anchorPos.y, ",", anchorPos.z,
                             " scale ", goScale);
                }
            }
            markersAdded++;
            continue;
        }

        if (entity->getType() == game::ObjectType::UNIT) {
            auto unit = std::static_pointer_cast<game::Unit>(entity);
            const std::string& name = unit->getName();
            // Case-insensitive substring scan without copying or lowercasing the
            // whole name into a fresh std::string every frame. Spirit healers
            // and spirit guides use their own white visual cue, so skip them.
            auto containsCI = [&](const char* needle, size_t nlen) {
                if (name.size() < nlen) return false;
                const size_t last = name.size() - nlen;
                for (size_t i = 0; i <= last; ++i) {
                    bool match = true;
                    for (size_t j = 0; j < nlen; ++j) {
                        unsigned char a = static_cast<unsigned char>(name[i + j]);
                        unsigned char b = static_cast<unsigned char>(needle[j]);
                        if (std::tolower(a) != b) { match = false; break; }
                    }
                    if (match) return true;
                }
                return false;
            };
            if (containsCI("spirit healer", 13) || containsCI("spirit guide", 12)) {
                continue;
            }
        } else {
            continue;
        }

        // TBC 2.4.3 anchors both unit quest markers (TalkToMe*.m2) and flight
        // discovery markers (TalkToMeGreen.m2) directly at M2 Attachment 18
        // ($NAME, or Attachment 29 when mounted), inheriting the unit's model
        // scale on quest markers so hunched/sitting poses and scaled NPCs
        // (e.g. 2.65x Grok, TrollMale Griftah, BrokenMale Fantei) match 1:1.
        auto* characters = renderer->getCharacterRenderer();
        if (!characters) continue;
        uint32_t instanceId = entitySpawner_->drawnInstanceIdForGuid(guid);
        if (!instanceId) instanceId = entitySpawner_->characterInstanceIdForGuid(guid);
        glm::vec3 unitPosition(0.0f);
        if (!instanceId || !characters->getInstancePosition(instanceId, unitPosition)) continue;
        const bool mounted = std::static_pointer_cast<game::Unit>(entity)->getMountDisplayId() != 0;
        if (!characters->getInstanceNamePosition(instanceId, mounted, anchorPos)) continue;

        const bool unitWorldNameVisible =
            uiManager && renderer->getCamera() &&
            uiManager->getGameScreen()
                .unitLabelVisibility(*gameHandler, guid, unitPosition, anchorPos, *renderer->getCamera())
                .worldName();
        if (markerType == 3 && unitWorldNameVisible) {
            anchorPos.z += 0.5f;
        }
        const float unitScale = characters->getInstanceScale(instanceId);

        questMarkerRenderer->setMarker(
            guid, anchorPos, markerType, unitScale, markerGrayscale,
            /*isUnit=*/true, unitWorldNameVisible);
        {
            static std::unordered_set<uint64_t> said;
            if (said.insert(guid).second) {
                LOG_INFO("Quest marker: 0x", std::hex, guid, std::dec, " type ", markerType,
                         " at ", anchorPos.x, ",", anchorPos.y, ",", anchorPos.z,
                         " scale ", unitScale, " worldName ", unitWorldNameVisible ? 1 : 0);
            }
        }
        markersAdded++;
    }

    if (auto* m2 = renderer->getM2Renderer(); m2 && assetManager) {
        questMarkerRenderer->syncModels(*m2, *assetManager, renderer->getCamera()->getPosition());
    }

    if (firstRun && markersAdded > 0) {
        LOG_DEBUG("Quest markers: Added ", markersAdded, " markers on first run");
        firstRun = false;
    }
}

void Application::setupTestTransport() {
    if (!entitySpawner_) return;
    if (entitySpawner_->isTestTransportSetup()) return;
    if (!gameHandler || !renderer || !assetManager) return;

    auto* transportManager = gameHandler->getTransportManager();
    auto* wmoRenderer = renderer->getWMORenderer();
    if (!transportManager || !wmoRenderer) return;

    LOG_INFO("========================================");
    LOG_INFO("   SETTING UP TEST TRANSPORT");
    LOG_INFO("========================================");

    // Connect transport manager to WMO renderer
    transportManager->setWMORenderer(wmoRenderer);

    // Connect WMORenderer to M2Renderer (for hierarchical transforms: doodads following WMO parents)
    if (renderer->getM2Renderer()) {
        wmoRenderer->setM2Renderer(renderer->getM2Renderer());
        LOG_INFO("WMORenderer connected to M2Renderer for test transport doodad transforms");
    }

    // Define a simple circular path around Stormwind harbor (canonical coordinates)
    // These coordinates are approximate - adjust based on actual harbor layout
    std::vector<glm::vec3> harborPath = {
        {-8833.0f, 628.0f, 94.0f},   // Start point (Stormwind harbor)
        {-8900.0f, 650.0f, 94.0f},   // Move west
        {-8950.0f, 700.0f, 94.0f},   // Northwest
        {-8950.0f, 780.0f, 94.0f},   // North
        {-8900.0f, 830.0f, 94.0f},   // Northeast
        {-8833.0f, 850.0f, 94.0f},   // East
        {-8766.0f, 830.0f, 94.0f},   // Southeast
        {-8716.0f, 780.0f, 94.0f},   // South
        {-8716.0f, 700.0f, 94.0f},   // Southwest
        {-8766.0f, 650.0f, 94.0f},   // Back to start direction
    };

    // Register the path with transport manager
    uint32_t pathId = 1;
    float speed = 12.0f;  // 12 units/sec (slower than taxi for a leisurely boat ride)
    transportManager->loadPathFromNodes(pathId, harborPath, true, speed);
    LOG_INFO("Registered transport path ", pathId, " with ", harborPath.size(), " waypoints, speed=", speed);

    // Try transport WMOs in manifest-backed paths first.
    std::vector<std::string> transportCandidates = {
        "World\\wmo\\transports\\transport_ship\\transportship.wmo",
        "World\\wmo\\transports\\transport_zeppelin\\transport_zeppelin.wmo",
        "World\\wmo\\transports\\transport_horde_zeppelin\\Transport_Horde_Zeppelin.wmo",
        "World\\wmo\\transports\\icebreaker\\Transport_Icebreaker_ship.wmo",
        // Legacy fallbacks
        "Transports\\Transportship\\Transportship.wmo",
        "Transports\\Boat\\Boat.wmo",
    };

    std::string transportWmoPath;
    std::vector<uint8_t> wmoData;
    for (const auto& candidate : transportCandidates) {
        wmoData = assetManager->readFile(candidate);
        if (!wmoData.empty()) {
            transportWmoPath = candidate;
            break;
        }
    }

    if (wmoData.empty()) {
        LOG_WARNING("No transport WMO found - test transport disabled");
        LOG_INFO("Expected under World\\wmo\\transports\\...");
        return;
    }

    LOG_INFO("Using transport WMO: ", transportWmoPath);

    // Load WMO model
    pipeline::WMOModel wmoModel = pipeline::WMOLoader::load(wmoData);
    wmoModel.sourcePath = transportWmoPath;
    LOG_INFO("Transport WMO root loaded: ", transportWmoPath, " nGroups=", wmoModel.nGroups);

    // Load WMO groups
    int loadedGroups = 0;
    if (wmoModel.nGroups > 0) {
        for (uint32_t gi = 0; gi < wmoModel.nGroups; gi++) {
            bool loaded = false;
            for (const std::string& groupPath :
                 pipeline::wmoGroupCandidates(transportWmoPath, gi)) {
                std::vector<uint8_t> groupData = assetManager->readFile(groupPath);
                if (groupData.empty()) continue;
                pipeline::WMOLoader::loadGroup(groupData, wmoModel, gi);
                loadedGroups++;
                loaded = true;
                break;
            }
            if (!loaded) {
                LOG_WARNING("  Failed to load WMO group ", gi, " for: ", transportWmoPath);
            }
        }
    }

    if (loadedGroups == 0 && wmoModel.nGroups > 0) {
        LOG_WARNING("Failed to load any WMO groups for transport");
        return;
    }

    // Load WMO into renderer
    uint32_t wmoModelId = 99999;  // Use high ID to avoid conflicts
    if (!wmoRenderer->loadModel(wmoModel, wmoModelId)) {
        LOG_WARNING("Failed to load transport WMO model into renderer");
        return;
    }

    // Create WMO instance at first waypoint (convert canonical to render coords)
    glm::vec3 startCanonical = harborPath[0];
    glm::vec3 startRender = core::coords::canonicalToRender(startCanonical);

    uint32_t wmoInstanceId = wmoRenderer->createInstance(wmoModelId, startRender,
                                                          glm::vec3(0.0f, 0.0f, 0.0f), 1.0f);

    if (wmoInstanceId == 0) {
        LOG_WARNING("Failed to create transport WMO instance");
        return;
    }

    // Register transport with transport manager
    uint64_t transportGuid = 0x1000000000000001ULL;  // Fake GUID for test
    transportManager->registerTransport(transportGuid, wmoInstanceId, pathId, startCanonical);

    // Optional: Set deck bounds (rough estimate for a ship deck)
    transportManager->setDeckBounds(transportGuid,
                                    glm::vec3(-15.0f, -30.0f, 0.0f),
                                    glm::vec3(15.0f, 30.0f, 10.0f));

    entitySpawner_->setTestTransportSetup(true);
    LOG_INFO("========================================");
    LOG_INFO("Test transport registered:");
    LOG_INFO("  GUID: 0x", std::hex, transportGuid, std::dec);
    LOG_INFO("  WMO Instance: ", wmoInstanceId);
    LOG_INFO("  Path: ", pathId, " (", harborPath.size(), " waypoints)");
    LOG_INFO("  Speed: ", speed, " units/sec");
    LOG_INFO("========================================");
    LOG_INFO("");
    LOG_INFO("To board the transport, use console command:");
    LOG_INFO("  /transport board");
    LOG_INFO("To disembark:");
    LOG_INFO("  /transport leave");
    LOG_INFO("========================================");
}


// Possession (Unit::TakePossessOf): the camera looks from the unit
// PLAYER_FARSIGHT names, and when the server hands that unit's movement to
// this client (SMSG_CLIENT_CONTROL_UPDATE allow=1) the movement keys, physics
// and MSG_MOVE_* packets drive it - CMaNGOS applies them to the player's
// mover - while the player's own body stays where it stood.
//
// Build 8606, Mind Control on a Privateer (pair 7,
// _experiments/20261118T074350Z.plates_fct mcface.py): at possession start the
// camera keeps its angle to the body's facing (player facing 143, unit -13.4:
// camera yaw 143 -> -13.4 and 75.5 -> -80.9); at release it keeps its world
// yaw (30.5 -> 30.5).
void Application::updatePossession() {
    if (!renderer || !renderer->getCameraController() || !gameHandler) return;
    auto* cc = renderer->getCameraController();
    const uint64_t controlled = gameHandler->getClientControlledUnit();
    if (controlled != possessedBody_) {
        possessedLocomotion_.reset();
        if (possessedBody_ != 0) {
            // Release: back into the player's body, camera yaw unchanged.
            const glm::vec3 body(heldPlayerBody_);
            renderer->getCharacterPosition() = body;
            cc->teleportTo(body);
            cc->clearMovementInputs();
            cc->setFacingYaw(heldPlayerBody_.w);
            renderer->setCharacterYaw(heldPlayerBody_.w);
            renderer->setPlayerBodyHeld(std::nullopt);
            const glm::vec3 canonical = core::coords::renderToCanonical(body);
            gameHandler->setPosition(canonical.x, canonical.y, canonical.z);
            gameHandler->setOrientation(core::coords::characterYawDegToCanonical(heldPlayerBody_.w));
            gameHandler->sendSetActiveMover(gameHandler->getPlayerGuid());
            LOG_INFO("Possession: control of 0x", std::hex, possessedBody_, std::dec, " returned");
            possessedBody_ = 0;
        }
        if (controlled != 0) {
            const auto unit = gameHandler->getEntityManager().getEntity(controlled);
            glm::vec3 unitRender;
            if (unit && getRenderPositionForGuid(controlled, unitRender)) {
                heldPlayerBody_ = glm::vec4(renderer->getCharacterPosition(), renderer->getCharacterYaw());
                const float unitYaw = core::coords::canonicalToCharacterYawDeg(unit->getOrientation());
                cc->clearMovementInputs();
                cc->addCameraYaw(unitYaw - heldPlayerBody_.w);
                cc->setFacingYaw(unitYaw);
                renderer->setCharacterYaw(unitYaw);
                renderer->getCharacterPosition() = unitRender;
                cc->teleportTo(unitRender);
                renderer->setPlayerBodyHeld(heldPlayerBody_);
                gameHandler->setPosition(unit->getX(), unit->getY(), unit->getZ());
                gameHandler->setOrientation(unit->getOrientation());
                gameHandler->sendSetActiveMover(controlled);
                possessedBody_ = controlled;
                LOG_INFO("Possession: moving 0x", std::hex, controlled, std::dec);
            }
        }
    }
    if (possessedBody_ != 0) {
        cc->setViewTarget(std::nullopt);
        // The unit is drawn where this client moves it; the server sends its
        // controller no movement for it.
        if (auto unit = gameHandler->getEntityManager().getEntity(possessedBody_)) {
            const glm::vec3 canonical = core::coords::renderToCanonical(renderer->getCharacterPosition());
            unit->setPosition(canonical.x, canonical.y, canonical.z,
                              core::coords::characterYawDegToCanonical(renderer->getCharacterYaw()));
        }
        return;
    }
    const uint64_t farsight = gameHandler->getFarsightGuid();
    std::optional<glm::vec3> viewTarget;
    if (farsight != 0 && farsight != gameHandler->getPlayerGuid()) {
        glm::vec3 viewPos;
        if (getRenderPositionForGuid(farsight, viewPos)) viewTarget = viewPos;
    }
    // Looking from a unit the player does not move (a chess piece): the
    // camera turns with the view the same way, keeping its angle to the
    // body's facing (build 8606 Control Piece shows the piece from behind).
    if (viewTarget && farsight != viewedUnit_) {
        if (const auto unit = gameHandler->getEntityManager().getEntity(farsight))
            cc->addCameraYaw(core::coords::canonicalToCharacterYawDeg(unit->getOrientation()) -
                             renderer->getCharacterYaw());
    }
    // Release keeps the camera's world yaw (Mind Control: 30.5 -> 30.5).
    viewedUnit_ = viewTarget ? farsight : 0;
    cc->setViewTarget(viewTarget);
}

} // namespace core
} // namespace wowee
