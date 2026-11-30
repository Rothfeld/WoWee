#include "core/session_replay.hpp"
#include "core/application.hpp"
#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "addons/addon_manager.hpp"
#include "game/entity.hpp"
#include "game/game_handler.hpp"
#include "game/opcode_table.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/character_renderer.hpp"
#include "core/entity_spawner.hpp"
#include "core/frame_stage_times.hpp"
#include "core/window.hpp"
#include "rendering/terrain_manager.hpp"
#include "core/world_loader.hpp"
#include "rendering/renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/wmo_renderer.hpp"
#include "ui/scene_pick.hpp"

#include <imgui.h>
#include <nlohmann/json.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>
#include <string>

namespace wowee {
namespace core {

namespace {
std::string guidText(uint64_t guid) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%016llx", static_cast<unsigned long long>(guid));
    return text;
}

// Where a canonical position lands in the window, as fractions of its width
// and height from the top left; null when it is behind the camera.
nlohmann::json screenPoint(const rendering::Camera* camera, const glm::vec3& canonical) {
    if (!camera) return nullptr;
    const glm::vec4 clip = camera->getViewProjectionMatrix() * glm::vec4(coords::canonicalToRender(canonical), 1.0f);
    if (clip.w <= 0.0f) return nullptr;
    return nlohmann::json::array({clip.x / clip.w * 0.5f + 0.5f, clip.y / clip.w * 0.5f + 0.5f});
}

// Where a right-click selects this unit: a window position, as fractions from
// the top left, that the click picker (ui::pickScene with the right-click
// parameters) resolves to this very unit, so buildings, doodads, terrain and
// units nearer to the camera are accounted for.
//
// A unit is picked by its drawn triangles at the current pose, so what can be
// clicked is its silhouette, and a point on the rim of it stops working when
// the pose or the pointer moves by a pixel. The point given is therefore the
// one deepest inside the silhouette: whole pixels on a grid over the model's
// bounds are tested against the unit's own triangles, each hit is rated by how
// many grid steps of hits surround it on all sides, and the best rated one
// that the picker resolves to the unit is returned.
//
// `point` is null when none resolves to the unit; `block` then names what
// stopped the deepest one that did hit the model: "wmo", "m2", "terrain",
// "unit" (another unit or object takes the click), or "miss" when no grid
// point hits the model at all.
struct PickPoint {
    nlohmann::json point = nullptr;
    const char* block = "";
};

PickPoint pickPoint(game::GameHandler& gameHandler, rendering::Renderer& renderer, const rendering::Camera* camera,
                    uint64_t guid, uint32_t instanceId, float width, float height) {
    PickPoint result;
    const rendering::CharacterRenderer* characters = renderer.getCharacterRenderer();
    if (!camera || !characters || instanceId == 0) { result.block = "undrawn"; return result; }
    glm::vec3 center;
    float radius = 0.0f;
    if (!characters->getInstanceBounds(instanceId, center, radius)) { result.block = "undrawn"; return result; }
    const glm::mat4 viewProjection = camera->getViewProjectionMatrix();
    const glm::vec4 clipCenter = viewProjection * glm::vec4(center, 1.0f);
    const glm::vec4 clipEdge = viewProjection * glm::vec4(center + camera->getUp() * radius, 1.0f);
    result.block = "miss";
    if (clipCenter.w <= 0.0f || clipEdge.w <= 0.0f) return result;
    const float centerX = (clipCenter.x / clipCenter.w * 0.5f + 0.5f) * width;
    const float centerY = (clipCenter.y / clipCenter.w * 0.5f + 0.5f) * height;
    const float extent = std::abs((clipEdge.y / clipEdge.w * 0.5f + 0.5f) * height - centerY);  // bounds radius in pixels

    constexpr int kHalf = 14;                // grid is (2 * kHalf + 1) squared; a humanoid 14 yards from the camera is about 10 pixels wide
    constexpr int kSide = 2 * kHalf + 1;
    const int step = std::max(1, static_cast<int>(std::ceil(extent / kHalf)));  // pixels between grid points
    const int originX = static_cast<int>(std::floor(centerX)) - kHalf * step;
    const int originY = static_cast<int>(std::floor(centerY)) - kHalf * step;
    // A mouse event carries whole pixels; the ray goes through the middle of one.
    const auto rayAt = [&](int column, int row) {
        return camera->screenToWorldRay(originX + column * step + 0.5f, originY + row * step + 0.5f, width, height);
    };
    // Which grid points lie on the model. A ray through a pixel hits a triangle exactly when the pixel's middle
    // lies inside the triangle as drawn on screen, so the model's triangles are put on screen once and each marks
    // the grid points it covers: work grows with triangles plus covered points. One ray per grid point
    // (intersectInstance: pose and test the whole model for each) took 11-29 ms a frame with 19 units around.
    // A model that reaches behind the camera's near plane has no such picture; it gets the rays.
    std::array<bool, kSide * kSide> hit{};
    {
    const ScopedFrameStage stage("agentLink/state/pick/grid");
    // No grid point inside the window: nothing to mark, the unit is off screen.
    if (originX + (kSide - 1) * step < 0 || originY + (kSide - 1) * step < 0 ||
        originX >= static_cast<int>(width) || originY >= static_cast<int>(height)) return result;
    std::vector<glm::vec3> triangles;
    characters->appendInstancePickTriangles(instanceId, triangles);
    std::vector<glm::vec2> onScreen(triangles.size());
    bool behindNearPlane = false;
    for (size_t i = 0; i < triangles.size() && !behindNearPlane; ++i) {
        const glm::vec4 clip = viewProjection * glm::vec4(triangles[i], 1.0f);
        behindNearPlane = clip.w <= 0.0f || clip.z <= 0.0f;
        if (!behindNearPlane) onScreen[i] = {(clip.x / clip.w * 0.5f + 0.5f) * width, (clip.y / clip.w * 0.5f + 0.5f) * height};
    }
    const auto inWindow = [&](int column, int row) {
        const int x = originX + column * step;
        const int y = originY + row * step;
        return x >= 0 && y >= 0 && x < static_cast<int>(width) && y < static_cast<int>(height);
    };
    if (behindNearPlane) {
        noteFrameCount("agent link units picked by rays", 1);
        for (int row = 0; row < kSide; ++row) {
            for (int column = 0; column < kSide; ++column) {
                if (!inWindow(column, row)) continue;
                const rendering::Ray ray = rayAt(column, row);
                float distance = 0.0f;
                hit[row * kSide + column] = characters->intersectInstance(instanceId, ray.origin, ray.direction, distance);
            }
        }
    } else {
        // Pixel middle of grid point (column, row): origin + index * step + 0.5.
        const auto gridIndex = [&](float pixel, int origin) { return (pixel - 0.5f - static_cast<float>(origin)) / static_cast<float>(step); };
        for (size_t i = 0; i + 2 < onScreen.size(); i += 3) {
            const glm::vec2 a = onScreen[i], b = onScreen[i + 1], c = onScreen[i + 2];
            const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
            if (area == 0.0f) continue;
            const int firstColumn = std::max(0, static_cast<int>(std::ceil(gridIndex(std::min({a.x, b.x, c.x}), originX))));
            const int lastColumn = std::min(kSide - 1, static_cast<int>(std::floor(gridIndex(std::max({a.x, b.x, c.x}), originX))));
            const int firstRow = std::max(0, static_cast<int>(std::ceil(gridIndex(std::min({a.y, b.y, c.y}), originY))));
            const int lastRow = std::min(kSide - 1, static_cast<int>(std::floor(gridIndex(std::max({a.y, b.y, c.y}), originY))));
            for (int row = firstRow; row <= lastRow; ++row) {
                for (int column = firstColumn; column <= lastColumn; ++column) {
                    if (hit[row * kSide + column] || !inWindow(column, row)) continue;
                    const glm::vec2 p(originX + column * step + 0.5f, originY + row * step + 0.5f);
                    // Two-sided, edges included, as pickVisualTriangles.
                    const float ab = ((b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x)) / area;
                    const float bc = ((c.x - b.x) * (p.y - b.y) - (c.y - b.y) * (p.x - b.x)) / area;
                    const float ca = ((a.x - c.x) * (p.y - c.y) - (a.y - c.y) * (p.x - c.x)) / area;
                    hit[row * kSide + column] = ab >= 0.0f && bc >= 0.0f && ca >= 0.0f;
                }
            }
        }
    }
    if (std::getenv("WOWEE_AGENT_PICK_CHECK")) {  // compare against one ray per grid point
        uint64_t differing = 0, compared = 0, onModel = 0, rayOnly = 0;
        for (int row = 0; row < kSide; ++row) {
            for (int column = 0; column < kSide; ++column) {
                if (!inWindow(column, row)) continue;
                const rendering::Ray ray = rayAt(column, row);
                float distance = 0.0f;
                const bool byRay = characters->intersectInstance(instanceId, ray.origin, ray.direction, distance);
                ++compared;
                onModel += byRay;
                differing += byRay != hit[row * kSide + column];
                rayOnly += byRay && !hit[row * kSide + column];
            }
        }
        noteFrameCount("agent link pick check: grid points compared", compared);
        noteFrameCount("agent link pick check: grid points on the model by ray", onModel);
        noteFrameCount("agent link pick check: grid points differing", differing);
        noteFrameCount("agent link pick check: units", 1);
        noteFrameCount("agent link pick check: units differing", differing > 0);
        noteFrameCount("agent link pick check: on model by ray only", rayOnly);
    }
    }
    // Depth of a hit: grid steps to the nearest miss in any of the eight directions (the grid's rim counts as a miss).
    struct Candidate { int depth; int column; int row; };
    std::vector<Candidate> candidates;
    for (int row = 0; row < kSide; ++row) {
        for (int column = 0; column < kSide; ++column) {
            if (!hit[row * kSide + column]) continue;
            int depth = 1;
            for (bool inside = true; inside; ++depth) {
                for (int dy = -depth; dy <= depth && inside; ++dy) {
                    for (int dx = -depth; dx <= depth && inside; ++dx) {
                        if (std::max(std::abs(dx), std::abs(dy)) != depth) continue;
                        const int c = column + dx;
                        const int r = row + dy;
                        inside = c >= 0 && r >= 0 && c < kSide && r < kSide && hit[r * kSide + c];
                    }
                }
                if (!inside) break;
            }
            candidates.push_back({depth, column, row});
        }
    }
    // Deepest first; among equally deep ones the one nearest the middle of all hits.
    float meanColumn = 0.0f;
    float meanRow = 0.0f;
    for (const Candidate& candidate : candidates) { meanColumn += candidate.column; meanRow += candidate.row; }
    if (!candidates.empty()) { meanColumn /= candidates.size(); meanRow /= candidates.size(); }
    const auto offCentre = [&](const Candidate& c) { return (c.column - meanColumn) * (c.column - meanColumn) + (c.row - meanRow) * (c.row - meanRow); };
    std::stable_sort(candidates.begin(), candidates.end(), [&](const Candidate& a, const Candidate& b) {
        return a.depth != b.depth ? a.depth > b.depth : offCentre(a) < offCentre(b);
    });

    ui::ScenePickParams params;  // as the right-click handler in ui/game_screen.cpp
    params.unitHitRadius = 1.5f;
    params.unitHeightOffset = 1.5f;
    bool explained = false;
    noteFrameCount("agent link units with grid hits", candidates.empty() ? 0 : 1);
    const ScopedFrameStage stage("agentLink/state/pick/scene picks");
    // A scene pick costs about 0.1 ms and a unit behind a wall fails every one of up to 841: the kDense best
    // rated candidates are tried, then kSparse more spread evenly over the rest. A unit of which only a few
    // scattered grid points are clickable can so be reported without a point.
    constexpr size_t kDense = 8;
    constexpr size_t kSparse = 8;
    const size_t rest = candidates.size() > kDense ? candidates.size() - kDense : 0;
    const size_t stride = std::max<size_t>(1, (rest + kSparse - 1) / kSparse);
    if (std::getenv("WOWEE_AGENT_PICK_CHECK")) {  // compare against trying every candidate
        size_t firstAll = candidates.size(), firstTried = candidates.size();
        for (size_t i = 0; i < candidates.size() && firstAll == candidates.size(); ++i) {
            if (ui::pickScene(gameHandler, rayAt(candidates[i].column, candidates[i].row), params).resolve() != guid) continue;
            firstAll = i;
        }
        if (firstAll < candidates.size() && (firstAll < kDense || (firstAll - kDense) % stride == 0)) firstTried = firstAll;
        for (size_t i = firstAll + 1; i < candidates.size() && firstTried == candidates.size(); ++i) {
            if (i >= kDense && (i - kDense) % stride != 0) continue;
            if (ui::pickScene(gameHandler, rayAt(candidates[i].column, candidates[i].row), params).resolve() == guid) firstTried = i;
        }
        noteFrameCount("agent link pick check: units with a point among all candidates", firstAll < candidates.size());
        noteFrameCount("agent link pick check: of those, without a point among the tried candidates", firstAll < candidates.size() && firstTried == candidates.size());
    }
    for (size_t index = 0; index < candidates.size(); ++index) {
        if (index >= kDense && (index - kDense) % stride != 0) continue;
        const Candidate& candidate = candidates[index];
        const rendering::Ray ray = rayAt(candidate.column, candidate.row);
        noteFrameCount("agent link scene picks", 1);
        if (ui::pickScene(gameHandler, ray, params).resolve() == guid) {
            result.point = nlohmann::json::array({(originX + candidate.column * step + 0.5f) / width,
                                                  (originY + candidate.row * step + 0.5f) / height});
            result.block = "";
            return result;
        }
        if (explained) continue;
        explained = true;
        float distance = 0.0f;
        characters->intersectInstance(instanceId, ray.origin, ray.direction, distance);
        const auto* wmo = renderer.getWMORenderer();
        const auto* m2 = renderer.getM2Renderer();
        const auto* terrain = renderer.getTerrainManager();
        if (wmo && wmo->raycastVisibleGeometry(ray.origin, ray.direction, distance) < distance) result.block = "wmo";
        else if (m2 && m2->raycastVisibleGeometry(ray.origin, ray.direction, distance, 0) < distance) result.block = "m2";
        else if (terrain && ui::terrainOccludesSceneRay(ray, distance, [terrain](float x, float y) {
                     return terrain->isHoleAt(x, y) ? std::optional<float>{} : terrain->getHeightAt(x, y);
                 })) result.block = "terrain";
        else result.block = "unit";
    }
    return result;
}
}

void Application::serviceAgentLink(float deltaTime) {
    const bool inWorld = state == AppState::IN_GAME && gameHandler && gameHandler->isInWorld();
    auto* cameraController = renderer ? renderer->getCameraController() : nullptr;

    if (const auto request = agentLink_->takeSaveReplay()) {
        nlohmann::json reply{{"type", "replay_saved"}, {"path", request->path}};
        try {
            const auto saved = SessionReplay::instance().saveWindow(request->path, request->seconds);
            reply["first_frame"] = saved.firstFrame;
            reply["last_frame"] = saved.lastFrame;
            reply["seconds"] = saved.seconds;
            reply["bytes"] = saved.bytes;
            reply["from_keyframe"] = saved.fromKeyframe;
            reply["lead_seconds"] = saved.leadSeconds;
        } catch (const std::runtime_error& error) {
            LOG_ERROR("Agent link: save_replay to ", request->path, " failed: ", error.what());
            reply["error"] = error.what();
        }
        agentLink_->notify(reply.dump());
    }

    if (const int view = agentLink_->takeViewReset(); view != 0) {
        if (inWorld && cameraController) {
            cameraController->setView(view);
            if (!std::isnan(agentLink_->viewDistance()) || !std::isnan(agentLink_->viewPitch())) {
                cameraController->setOrbit(cameraController->getYaw(),
                                           std::isnan(agentLink_->viewPitch()) ? cameraController->getPitch() : agentLink_->viewPitch(),
                                           std::isnan(agentLink_->viewDistance()) ? cameraController->zoomDistance() : agentLink_->viewDistance());
            }
            gameHandler->clearTarget();
            if (addonManager_ && addonsLoaded_) {
                if (!addonManager_->runScript("CloseAllWindows() ClearCursor() if ChatFrameEditBox then ChatFrameEditBox:Hide() end for i = 1, NUM_CHAT_WINDOWS do local frame = getglobal(\"ChatFrame\" .. i) if frame then frame:Clear() end end")) {
                    LOG_ERROR("Agent link: view reset could not close the interface windows");
                }
            }
        } else {
            LOG_ERROR("Agent link: view reset asked for outside the world");
        }
        agentLink_->notify(nlohmann::json{{"type", "view_reset_done"}, {"frame", agentLink_->frame()}, {"applied", inWorld && cameraController != nullptr}}.dump());
    }

    std::string stateJson;
    if (const float radius = agentLink_->stateRadius(); radius > 0.0f) {
        const ScopedFrameStage stage("agentLink/state");
        nlohmann::json out{{"in_world", inWorld}};
        if (inWorld) {
            const auto& movement = gameHandler->getMovementInfo();
            const glm::vec3 player = coords::canonicalToServer(glm::vec3(movement.x, movement.y, movement.z));
            out["player"] = {{"x", player.x}, {"y", player.y}, {"z", player.z}, {"orientation", coords::canonicalToServerYaw(movement.orientation)}};
            // What the interface has open, as it says itself: a chat line being typed takes the keys, the game menu
            // and panels cover the scene. Who reads pictures and input of a session (a person's, replayed) cannot
            // tell these from play without it.
            if (auto* engine = (addonManager_ && addonsLoaded_) ? addonManager_->getLuaEngine() : nullptr) {
                // Asked of the Lua state directly, with one result taken: LuaEngine::evaluateBoolean runs its chunk
                // for no results and then reads whatever lies on the stack.
                lua_State* L = engine->getState();
                const auto shown = [L](const char* expression) {
                    const int base = lua_gettop(L);
                    bool truth = false;
                    if (luaL_loadstring(L, expression) == 0 && lua_pcall(L, 0, 1, 0) == 0) {
                        truth = lua_toboolean(L, -1) != 0;
                    } else {
                        LOG_ERROR("Agent link: interface question failed: ", expression, ": ", lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
                    }
                    lua_settop(L, base);
                    return truth;
                };
                out["ui"] = {{"typing", engine->editBoxHasFocus()},
                             {"game_menu", shown("return GameMenuFrame ~= nil and GameMenuFrame:IsVisible() ~= nil and GameMenuFrame:IsVisible() ~= false")},
                             {"panel", shown("return GetUIPanel ~= nil and (GetUIPanel('left') ~= nil or GetUIPanel('center') ~= nil or "
                                             "GetUIPanel('doublewide') ~= nil or GetUIPanel('fullscreen') ~= nil)")},
                             {"loot", shown("return LootFrame ~= nil and LootFrame:IsVisible() ~= nil and LootFrame:IsVisible() ~= false")},
                             {"map", shown("return WorldMapFrame ~= nil and WorldMapFrame:IsVisible() ~= nil and WorldMapFrame:IsVisible() ~= false")},
                             // A window Escape would close that is no panel: an addon's (they enter themselves in
                             // UISpecialFrames for that), a pinned item tooltip.
                             {"window", shown("if UISpecialFrames == nil then return false end "
                                              "for _, name in ipairs(UISpecialFrames) do local frame = getglobal(name) "
                                              "if frame ~= nil and frame:IsVisible() then return true end end return false")}};
            }
            if (cameraController) {
                out["camera"] = {{"yaw", cameraController->getYaw()}, {"pitch", cameraController->getPitch()},
                                 {"distance", cameraController->zoomDistance()}};
            }
            out["target"] = guidText(gameHandler->getTargetGuid());
            // The player's own figures as the interface shows them: health and power bar, combo points on the
            // target frame, auto-attack.
            if (const auto own = gameHandler->getEntityManager().getEntity(gameHandler->getPlayerGuid())) {
                const auto& ownUnit = static_cast<const game::Unit&>(*own);
                out["self"] = {{"health", ownUnit.getHealth()}, {"max_health", ownUnit.getMaxHealth()},
                               {"power", ownUnit.getPower()}, {"max_power", ownUnit.getMaxPower()},
                               {"combo_points", gameHandler->getComboPoints()}, {"combo_target", guidText(gameHandler->getComboTarget())},
                               {"auto_attack", gameHandler->isAutoAttacking()},
                               {"auto_attack_target", guidText(gameHandler->getAutoAttackTargetGuid())}};
                // Running cooldowns of the known spells (spell id -> seconds left), as the action bar shows them:
                // the spell's own cooldown or that of its category, whichever runs longer (Evasion 5277 runs on
                // its category's), without the global cooldown.
                nlohmann::json cooldowns = nlohmann::json::object();
                for (const uint32_t spellId : gameHandler->getKnownSpells()) {
                    if (const float seconds = gameHandler->getSpellCooldown(spellId); seconds > 0.0f) cooldowns[std::to_string(spellId)] = seconds;
                }
                out["self"]["cooldowns"] = std::move(cooldowns);
            }
            nlohmann::json units = nlohmann::json::array();
            const rendering::Camera* camera = renderer->getCamera();
            const uint64_t self = gameHandler->getPlayerGuid();
            // Poses stand still during this loop: each unit is skinned once for all scene picks of all units.
            // Off again however the loop is left (a throw from the state code included).
            struct PickPoseCacheScope {
                rendering::CharacterRenderer* characters;
                explicit PickPoseCacheScope(rendering::CharacterRenderer* c) : characters(c) { if (characters) characters->setPickPoseCache(true); }
                ~PickPoseCacheScope() { if (characters) characters->setPickPoseCache(false); }
            } pickPoseCacheScope(renderer->getCharacterRenderer());
            for (const auto& entity : gameHandler->getEntityManager().getEntitiesNear(movement.x, movement.y, radius)) {
                if (!entity || entity->getGuid() == self) continue;
                if (entity->getType() != game::ObjectType::UNIT && entity->getType() != game::ObjectType::PLAYER) continue;
                noteFrameCount("agent link units", 1);
                const auto& unit = static_cast<const game::Unit&>(*entity);
                const glm::vec3 position = coords::canonicalToServer(glm::vec3(unit.getX(), unit.getY(), unit.getZ()));
                const std::string guid = guidText(unit.getGuid());
                nlohmann::json row = {{"guid", guid}, {"entry", unit.getEntry()}, {"name", unit.getName()},
                                      {"x", position.x}, {"y", position.y}, {"z", position.z},
                                      {"health", unit.getHealth()}, {"max_health", unit.getMaxHealth()},
                                      {"level", unit.getLevel()},
                                      {"dynamic_flags", unit.getDynamicFlags()}, {"unit_flags", unit.getUnitFlags()},
                                      {"screen_feet", screenPoint(camera, glm::vec3(unit.getX(), unit.getY(), unit.getZ()))}};
                // A unit the step did not ask a pick point for has neither key.
                if (agentLink_->wantsPick(guid)) {
                    const PickPoint pick = pickPoint(*gameHandler, *renderer, camera, unit.getGuid(),
                                                     entitySpawner_ ? entitySpawner_->drawnInstanceIdForGuid(unit.getGuid()) : 0,
                                                     static_cast<float>(window->getWidth()), static_cast<float>(window->getHeight()));
                    row["screen_pick"] = pick.point;
                    row["pick_block"] = pick.block;
                }
                units.push_back(std::move(row));
            }
            out["units"] = std::move(units);
        }
        stateJson = out.dump();
    }
    const auto* terrain = renderer ? renderer->getTerrainManager() : nullptr;
    const std::string load = nlohmann::json{
        {"world", worldLoader_ && worldLoader_->isLoadingWorld()},
        {"tiles", terrain ? terrain->getRemainingTileCount() : 0},
        {"spawns", entitySpawner_ ? entitySpawner_->pendingCreatureSpawnCount() : 0}}.dump();
    const auto& sessionReplay = SessionReplay::instance();
    const std::string replay = sessionReplay.replaying() && sessionReplay.started()
        ? nlohmann::json{{"frame", sessionReplay.frameIndex()}, {"seconds", sessionReplay.positionSeconds()}}.dump()
        : std::string();
    agentLink_->endFrame(deltaTime, stateJson, load, replay);
}

void Application::replayViewerKey(SDL_Scancode key, bool shift) {
    auto& replay = SessionReplay::instance();
    const double now = replay.positionSeconds();
    switch (key) {
        case SDL_SCANCODE_SPACE:
            replay.setPaused(!replay.paused());
            break;
        case SDL_SCANCODE_UP:
            replay.setSpeed(replay.speed() * 2.0);
            break;
        case SDL_SCANCODE_DOWN:
            replay.setSpeed(replay.speed() * 0.5);
            break;
        case SDL_SCANCODE_RIGHT:
            if (!replay.seekTo(now + (shift ? 300.0 : 30.0))) LOG_INFO("Replay viewer: nothing to run on to from ", now, " s");
            break;
        case SDL_SCANCODE_PAGEDOWN: {
            // Ten seconds before the next kill that is more than ten seconds ahead.
            if (!replayKillSeconds_) return;
            const auto next = std::find_if(replayKillSeconds_->begin(), replayKillSeconds_->end(), [now](double at) { return at > now + 11.0; });
            if (next == replayKillSeconds_->end() || !replay.seekTo(*next - 10.0)) LOG_INFO("Replay viewer: no kill ahead of ", now, " s");
            break;
        }
        default:
            return;
    }
    LOG_INFO("Replay viewer: key ", SDL_GetScancodeName(key), " at ", now, " s; paused ", replay.paused() ? 1 : 0, ", speed ", replay.speed(),
             ", running on ", replay.fastForwarding() ? 1 : 0);
}

void Application::drawReplayViewer() {
    auto& replay = SessionReplay::instance();
    if (!replay.started()) return;
    if (!replayKillSeconds_ && game::getActiveOpcodeTable()) {
        replayKillSeconds_ = replay.serverPacketSeconds(game::wireOpcode(game::Opcode::SMSG_PARTYKILLLOG));
    }
    const double now = replay.positionSeconds();
    const double length = std::max(replay.lengthSeconds(), 1e-3);
    const ImGuiIO& io = ImGui::GetIO();
    const float width = std::min(720.0f, io.DisplaySize.x - 40.0f);
    ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - width) * 0.5f, 8.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.6f);
    // The recorded pointer moves over this bar as over everything else; it takes no input.
    ImGui::Begin("##replay_viewer", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                                 ImGuiWindowFlags_NoBringToFrontOnFocus);
    const char* standing = replay.finished() ? "  ended" : replay.holding() ? "  loading" : replay.paused() ? "  paused" : "";
    ImGui::Text("Replay %d:%02d / %d:%02d   x%.2g%s", static_cast<int>(now) / 60, static_cast<int>(now) % 60, static_cast<int>(length) / 60,
                static_cast<int>(length) % 60, replay.speed(), standing);
    // The bar: how far the replay is, and a mark at every kill.
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float barWidth = ImGui::GetContentRegionAvail().x;
    const float barHeight = 10.0f;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(origin, ImVec2(origin.x + barWidth, origin.y + barHeight), IM_COL32(60, 60, 60, 255));
    draw->AddRectFilled(origin, ImVec2(origin.x + barWidth * static_cast<float>(now / length), origin.y + barHeight), IM_COL32(90, 150, 230, 255));
    if (replayKillSeconds_) {
        for (const double at : *replayKillSeconds_) {
            const float x = origin.x + barWidth * static_cast<float>(at / length);
            draw->AddLine(ImVec2(x, origin.y - 2.0f), ImVec2(x, origin.y + barHeight + 2.0f), IM_COL32(230, 90, 70, 255), 2.0f);
        }
    }
    ImGui::Dummy(ImVec2(barWidth, barHeight + 4.0f));
    // What the recorded player holds in this frame.
    std::string held;
    int keyCount = 0;
    const bool* keys = replay.keyboardState(&keyCount);
    for (int scancode = 0; scancode < keyCount; ++scancode) {
        if (keys[scancode]) held += std::string(held.empty() ? "" : " ") + SDL_GetScancodeName(static_cast<SDL_Scancode>(scancode));
    }
    float pointerX = 0.0f;
    float pointerY = 0.0f;
    const SDL_MouseButtonFlags buttons = replay.mouseState(&pointerX, &pointerY);
    if (buttons & SDL_BUTTON_LMASK) held += std::string(held.empty() ? "" : " ") + "LeftButton";
    if (buttons & SDL_BUTTON_RMASK) held += std::string(held.empty() ? "" : " ") + "RightButton";
    ImGui::Text("Held: %s", held.empty() ? "-" : held.c_str());
    ImGui::TextDisabled("Space pause   Up/Down speed   Right +30 s (Shift +5 min)   PageDown next kill");
    ImGui::End();
}

} // namespace core
} // namespace wowee
