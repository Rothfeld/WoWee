#include "core/entity_spawner.hpp"
#include "rendering/unit_fade.hpp"
#include "core/game_object_animation_policy.hpp"

#include <set>
#include "rendering/m2_model_classifier.hpp"
#include "game/transport_path_repository.hpp"
#include "game/game_object_interaction.hpp"
#include "game/update_field_helpers.hpp"
#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "rendering/renderer.hpp"
#include "rendering/placement_transform.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/character_emitters.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/npc_voice_manager.hpp"
#include "audio/sound_entries.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_group_path.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/animation/creature_locomotion.hpp"
#include "rendering/animation/rider_pose.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/char_sections.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "pipeline/item_textures.hpp"
#include "game/game_handler.hpp"
#include "game/game_services.hpp"
#include "game/game_utils.hpp"
#include "game/transport_manager.hpp"

#include <cmath>
#include <cassert>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <cstring>
#include <limits>

namespace wowee {
namespace core {

void EntitySpawner::processAsyncCreatureResults(bool unlimited) {
    // Check completed async model loads and finalize on main thread (GPU upload + instance creation).
    // Limit GPU model uploads per tick to avoid long main-thread stalls that can starve socket updates.
    // Even in unlimited mode (load screen), keep a small cap and budget to prevent multi-second stalls.
    static constexpr int kMaxModelUploadsPerTick = 1;
    static constexpr int kMaxModelUploadsPerTickWarmup = 1;
    static constexpr float kFinalizeBudgetMs = 2.0f;
    static constexpr float kFinalizeBudgetWarmupMs = 2.0f;
    const int maxUploadsThisTick = unlimited ? kMaxModelUploadsPerTickWarmup : kMaxModelUploadsPerTick;
    const float budgetMs = unlimited ? kFinalizeBudgetWarmupMs : kFinalizeBudgetMs;
    const auto tickStart = std::chrono::steady_clock::now();
    int modelUploads = 0;

    for (auto it = asyncCreatureLoads_.begin(); it != asyncCreatureLoads_.end(); ) {
        if (std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - tickStart).count() >= budgetMs) {
            break;
        }

        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }

        auto result = it->future.get();
        it = asyncCreatureLoads_.erase(it);
        asyncCreatureDisplayLoads_.erase(result.displayId);

        auto requested = requestedCreatureDisplayIds_.find(result.guid);
        if (requested == requestedCreatureDisplayIds_.end() ||
            requested->second != result.displayId) {
            // A VALUES update changed the display while this model was loading.
            // The replacement request is already queued; never instantiate stale
            // geometry (notably the lumberjack's log-carrying model while chopping).
            // Release the pending marker unless a replacement queue entry still
            // holds it - a stranded marker blocks the resync sweep forever.
            erasePendingGuidIfUnqueued(result.guid);
            continue;
        }

        // Failures and cache hits need no GPU work - process them even when the
        // upload budget is exhausted. Previously the budget check was above this
        // point, blocking ALL ready futures (including zero-cost ones) after a
        // single upload, which throttled creature spawn throughput during world load.
        if (result.permanent_failure) {
            removeReplacedCreatureInstance(result.guid);
            nonRenderableCreatureDisplayIds_.insert(result.displayId);
            creaturePermanentFailureGuids_.insert(result.guid);
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }
        if (!result.valid || !result.model) {
            removeReplacedCreatureInstance(result.guid);
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }

        // Another async result may have already uploaded this displayId while this
        // task was still running; in that case, skip duplicate GPU upload.
        if (displayIdModelCache_.find(result.displayId) != displayIdModelCache_.end()) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            if (!creatureInstances_.count(result.guid) &&
                !creaturePermanentFailureGuids_.count(result.guid)) {
                PendingCreatureSpawn s{};
                s.guid = result.guid;
                s.displayId = result.displayId;
                s.x = result.x;
                s.y = result.y;
                s.z = result.z;
                s.orientation = result.orientation;
                s.scale = result.scale;
                pendingCreatureSpawns_.push_back(s);
                pendingCreatureSpawnGuids_.insert(result.guid);
            }
            continue;
        }

        // Only actual GPU uploads count toward the per-tick budget.
        if (modelUploads >= maxUploadsThisTick) {
            // Re-queue this result - it needs a GPU upload but we're at budget.
            // Push a new pending spawn so it's retried next frame.
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            PendingCreatureSpawn s{};
            s.guid = result.guid;
            s.displayId = result.displayId;
            s.x = result.x; s.y = result.y; s.z = result.z;
            s.orientation = result.orientation;
            s.scale = result.scale;
            pendingCreatureSpawns_.push_back(s);
            pendingCreatureSpawnGuids_.insert(result.guid);
            continue;
        }

        // Model parsed on background thread - upload to GPU on main thread.
        auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (!charRenderer) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            continue;
        }

        // Count upload attempts toward the frame budget even if upload fails.
        // Otherwise repeated failures can consume an unbounded amount of frame time.
        modelUploads++;

        // Upload model to GPU (must happen on main thread)
        // Use pre-decoded BLP cache to skip main-thread texture decode
        auto uploadStart = std::chrono::steady_clock::now();
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);
        if (!charRenderer->loadModel(*result.model, result.modelId)) {
            charRenderer->setPredecodedBLPCache(nullptr);
            removeReplacedCreatureInstance(result.guid);
            nonRenderableCreatureDisplayIds_.insert(result.displayId);
            creaturePermanentFailureGuids_.insert(result.guid);
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }
        charRenderer->setPredecodedBLPCache(nullptr);
        {
            auto uploadEnd = std::chrono::steady_clock::now();
            float uploadMs = std::chrono::duration<float, std::milli>(uploadEnd - uploadStart).count();
            if (uploadMs > 100.0f) {
                LOG_WARNING("charRenderer->loadModel took ", uploadMs, "ms displayId=", result.displayId,
                            " preDecoded=", result.predecodedTextures.size());
            }
        }
        // Save remaining pre-decoded textures (display skins) for spawnOnlineCreature
        if (!result.predecodedTextures.empty()) {
            displayIdPredecodedTextures_[result.displayId] = std::move(result.predecodedTextures);
        }
        displayIdModelCache_[result.displayId] = result.modelId;
        pendingCreatureSpawnGuids_.erase(result.guid);
        creatureSpawnRetryDeadlines_.erase(result.guid);

        // Re-queue as a normal pending spawn - model is now cached, so sync spawn is fast
        // (only creates instance + applies textures, no file I/O).
        if (!creatureInstances_.count(result.guid) &&
            !creaturePermanentFailureGuids_.count(result.guid)) {
            PendingCreatureSpawn s{};
            s.guid = result.guid;
            s.displayId = result.displayId;
            s.x = result.x;
            s.y = result.y;
            s.z = result.z;
            s.orientation = result.orientation;
            s.scale = result.scale;
            pendingCreatureSpawns_.push_back(s);
            pendingCreatureSpawnGuids_.insert(result.guid);
        }
    }
}

void EntitySpawner::processAsyncNpcCompositeResults(bool unlimited) {
    if (asyncNpcCompositeLoads_.empty()) return;
    // Every texture this loop loads or composites goes through immediateSubmit,
    // which submits and then blocks on a fence - unless a batch is open, in
    // which case it records and returns. loadModel and processPendingNormalMaps
    // already open one; this path did not, so each texture was a full GPU
    // round-trip and one NPC's skin was dozens of them back to back.
    //
    // That is what the 2 ms budget could not catch: it gates whether a new item
    // starts and cannot interrupt one already running. The stage was measured at
    // 406-675 ms against a 2 ms budget, and the device was lost inside one of
    // these waits.
    auto* batchCtx = renderer_ ? renderer_->getVkContext() : nullptr;
    if (batchCtx) batchCtx->beginUploadBatch();
    struct BatchGuard {
        rendering::VkContext* ctx;
        ~BatchGuard() { if (ctx) ctx->endUploadBatchSync(); }
    } batchGuard{batchCtx};

    auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!charRenderer) return;

    // Budget: 2ms per frame to avoid stalling when many NPCs complete skin compositing
    // simultaneously. In unlimited mode (load screen), process everything without cap.
    static constexpr float kCompositeBudgetMs = 2.0f;
    auto startTime = std::chrono::steady_clock::now();

    for (auto it = asyncNpcCompositeLoads_.begin(); it != asyncNpcCompositeLoads_.end(); ) {
        if (!unlimited) {
            float elapsed = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - startTime).count();
            if (elapsed >= kCompositeBudgetMs) break;
        }
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        auto result = it->future.get();
        it = asyncNpcCompositeLoads_.erase(it);

        const auto& info = result.info;

        // Set pre-decoded cache so texture loads skip synchronous BLP decode
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);

        // --- Apply skin to type-1 slots ---
        rendering::VkTexture* skinTex = nullptr;

        if (info.hasBakedSkin) {
            // Baked skin: load from pre-decoded cache
            skinTex = charRenderer->loadTexture(info.bakedSkinPath);
        }

        if (info.hasComposite) {
            // Composite with face/underwear/equipment regions on top of base skin
            rendering::VkTexture* compositeTex = nullptr;
            if (!info.regionLayers.empty()) {
                compositeTex = charRenderer->compositeWithRegions(info.basePath,
                    info.overlayPaths, info.regionLayers);
            } else if (!info.overlayPaths.empty()) {
                std::vector<pipeline::SkinLayer> skinLayers{{info.basePath, pipeline::SkinRegion::FullAtlas}};
                for (const auto& op : info.overlayPaths) skinLayers.push_back(op);
                compositeTex = charRenderer->compositeTextures(skinLayers);
            }
            if (compositeTex) skinTex = compositeTex;
        } else if (info.hasSimpleSkin) {
            // Simple skin: just base texture, no compositing
            auto* baseTex = charRenderer->loadTexture(info.basePath);
            if (baseTex) skinTex = baseTex;
        }

        if (skinTex) {
            for (uint32_t slot : info.skinTextureSlots) {
                charRenderer->setModelTexture(info.modelId, slot, skinTex);
            }
        }

        // --- Apply hair texture to type-6 slots ---
        if (!info.hairTexturePath.empty()) {
            rendering::VkTexture* hairTex = charRenderer->loadTexture(info.hairTexturePath);
            rendering::VkTexture* whTex = charRenderer->loadTexture("");
            if (hairTex && hairTex != whTex) {
                for (uint32_t slot : info.hairTextureSlots) {
                    charRenderer->setModelTexture(info.modelId, slot, hairTex);
                }
            }
        } else if (info.useBakedForHair && skinTex) {
            // Bald NPC: use skin/baked texture for scalp cap
            for (uint32_t slot : info.hairTextureSlots) {
                charRenderer->setModelTexture(info.modelId, slot, skinTex);
            }
        }

        charRenderer->setPredecodedBLPCache(nullptr);
    }
}

void EntitySpawner::processCreatureSpawnQueue(bool unlimited) {
    auto startTime = std::chrono::steady_clock::now();
    // Budget: max 2ms per frame for creature spawning to prevent stutter.
    // In unlimited mode (load screen), process everything without budget cap.
    static constexpr float kSpawnBudgetMs = 2.0f;

    // First, finalize any async model loads that completed on background threads.
    processAsyncCreatureResults(unlimited);
    {
        auto now = std::chrono::steady_clock::now();
        float asyncMs = std::chrono::duration<float, std::milli>(now - startTime).count();
        if (asyncMs > 100.0f) {
            LOG_WARNING("processAsyncCreatureResults took ", asyncMs, "ms");
        }
    }

    if (pendingCreatureSpawns_.empty()) return;
    if (!creatureLookupsBuilt_) {
        buildCreatureDisplayLookups();
        if (!creatureLookupsBuilt_) return;
    }

    int processed = 0;
    int asyncLaunched = 0;
    size_t rotationsLeft = pendingCreatureSpawns_.size();
    while (!pendingCreatureSpawns_.empty() &&
           (unlimited || processed < MAX_SPAWNS_PER_FRAME) &&
           rotationsLeft > 0) {
        // Check time budget every iteration (including first - async results may
        // have already consumed the budget via GPU model uploads).
        if (!unlimited) {
            auto now = std::chrono::steady_clock::now();
            float elapsedMs = std::chrono::duration<float, std::milli>(now - startTime).count();
            if (elapsedMs >= kSpawnBudgetMs) break;
        }

        PendingCreatureSpawn s = pendingCreatureSpawns_.front();
        pendingCreatureSpawns_.pop_front();

        auto requested = requestedCreatureDisplayIds_.find(s.guid);
        if (requested == requestedCreatureDisplayIds_.end() ||
            requested->second != s.displayId) {
            // Stale entry superseded by a newer display request for this guid.
            erasePendingGuidIfUnqueued(s.guid);
            continue;
        }

        if (nonRenderableCreatureDisplayIds_.count(s.displayId)) {
            removeReplacedCreatureInstance(s.guid);
            pendingCreatureSpawnGuids_.erase(s.guid);
            creatureSpawnRetryDeadlines_.erase(s.guid);
            processed++;
            rotationsLeft = pendingCreatureSpawns_.size();
            continue;
        }

        const bool needsNewModel = (displayIdModelCache_.find(s.displayId) == displayIdModelCache_.end());

        // For new models: launch async load on background thread instead of blocking.
        if (needsNewModel) {
            // Keep exactly one background load per displayId. Additional spawns for
            // the same displayId stay queued and will spawn once cache is populated.
            if (asyncCreatureDisplayLoads_.count(s.displayId)) {
                pendingCreatureSpawns_.push_back(s);
                rotationsLeft--;
                continue;
            }

            const int maxAsync = unlimited ? (MAX_ASYNC_CREATURE_LOADS * 4) : MAX_ASYNC_CREATURE_LOADS;
            if (static_cast<int>(asyncCreatureLoads_.size()) + asyncLaunched >= maxAsync) {
                // Too many in-flight - defer to next frame
                pendingCreatureSpawns_.push_back(s);
                rotationsLeft--;
                continue;
            }

            std::string m2Path = getModelPathForDisplayId(s.displayId);
            if (m2Path.empty()) {
                removeReplacedCreatureInstance(s.guid);
                nonRenderableCreatureDisplayIds_.insert(s.displayId);
                creaturePermanentFailureGuids_.insert(s.guid);
                pendingCreatureSpawnGuids_.erase(s.guid);
                creatureSpawnRetryDeadlines_.erase(s.guid);
                processed++;
                rotationsLeft = pendingCreatureSpawns_.size();
                continue;
            }

            // Launch async M2 load - file I/O and parsing happen off the main thread.
            uint32_t modelId = nextCreatureModelId_++;
            auto* am = assetManager_;

            // Collect display skin texture paths for background pre-decode
            std::vector<std::string> displaySkinPaths;
            {
                auto itDD = displayDataMap_.find(s.displayId);
                if (itDD != displayDataMap_.end()) {
                    std::string modelDir;
                    size_t lastSlash = m2Path.find_last_of("\\/");
                    if (lastSlash != std::string::npos) modelDir = m2Path.substr(0, lastSlash + 1);

                    auto resolveForAsync = [&](const std::string& skinField) {
                        if (skinField.empty()) return;
                        std::string raw = skinField;
                        std::replace(raw.begin(), raw.end(), '/', '\\');
                        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front()))) raw.erase(raw.begin());
                        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) raw.pop_back();
                        if (raw.empty()) return;
                        bool hasExt = raw.size() >= 4 && raw.substr(raw.size()-4) == ".blp";
                        bool hasDir = raw.find('\\') != std::string::npos;
                        std::vector<std::string> candidates;
                        if (hasDir) {
                            candidates.push_back(raw);
                            if (!hasExt) candidates.push_back(raw + ".blp");
                        } else {
                            candidates.push_back(modelDir + raw);
                            if (!hasExt) candidates.push_back(modelDir + raw + ".blp");
                            candidates.push_back(raw);
                            if (!hasExt) candidates.push_back(raw + ".blp");
                        }
                        for (const auto& c : candidates) {
                            if (am->fileExists(c)) { displaySkinPaths.push_back(c); return; }
                        }
                    };
                    resolveForAsync(itDD->second.skin1);
                    resolveForAsync(itDD->second.skin2);
                    resolveForAsync(itDD->second.skin3);

                    // Pre-decode humanoid NPC textures (bake, skin, face, underwear, hair, equipment)
                    if (itDD->second.extraDisplayId != 0) {
                        auto itHE = humanoidExtraMap_.find(itDD->second.extraDisplayId);
                        if (itHE != humanoidExtraMap_.end()) {
                            const auto& he = itHE->second;
                            // Baked texture
                            if (!he.bakeName.empty()) {
                                displaySkinPaths.push_back("Textures\\BakedNpcTextures\\" + he.bakeName);
                            }
                            // CharSections, through the one reader in
                            // pipeline/char_sections.hpp. This was a fifth
                            // hand-written copy of that scan, and a prefetch
                            // that names different paths than the spawn will
                            // ask for is a prefetch that does nothing - it
                            // never collected the skin row's second texture,
                            // so the head detail sheet was always decoded on
                            // the main thread at spawn time.
                            auto csDbc = am->loadDBC("CharSections.dbc");
                            if (csDbc) {
                                const auto* csL = pipeline::getActiveDBCLayout()
                                    ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
                                const auto csF = pipeline::detectCharSectionsFields(csDbc.get(), csL);
                                pipeline::CharacterAppearance who;
                                who.raceId = he.raceId;
                                who.sexId = he.sexId;
                                who.skinId = he.skinId;
                                who.faceId = he.faceId;
                                who.hairStyleId = he.hairStyleId;
                                who.hairColorId = he.hairColorId;
                                who.facialHairId = he.facialHairId;
                                // With the same existence check the spawn uses:
                                // the underwear rows name art that was never
                                // shipped - every Broken male torso among it -
                                // and without the check this prefetched a file
                                // the spawn never asks for, and warned that it
                                // was missing.
                                const auto sections = pipeline::resolveCharacterSections(
                                    csDbc.get(), csF, who,
                                    [](const std::string& path, void* ctx) {
                                        return static_cast<pipeline::AssetManager*>(ctx)->fileExists(path);
                                    },
                                    am);
                                for (const std::string* path : {&sections.bodySkin, &sections.skinExtra,
                                                                &sections.faceLower, &sections.faceUpper,
                                                                &sections.scalpLower, &sections.scalpUpper,
                                                                &sections.facialLower, &sections.facialUpper,
                                                                &sections.hair}) {
                                    if (!path->empty()) displaySkinPaths.push_back(*path);
                                }
                                for (const auto& uw : sections.underwear) displaySkinPaths.push_back(uw.path);
                            }
                            // Equipment region textures
                            auto idiDbc = am->loadDBC("ItemDisplayInfo.dbc");
                            if (idiDbc) {
                                const auto* idiL = pipeline::getActiveDBCLayout()
                                    ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
                                // Through the shared resolver, which reconciles
                                // the layout against the file's own field count.
                                // Written out here instead, this path read the
                                // eight names one column to the left of where
                                // the 25-field file keeps them - the chest
                                // texture on the legs, the sleeves on the
                                // hands, and nothing on the upper arm - while
                                // the other reader of the same eight columns
                                // went through the resolver and was right.
                                uint32_t trf[8];
                                pipeline::getItemDisplayInfoTextureFields(*idiDbc, idiL, trf);
                                const bool isFem = (he.sexId == 1);
                                for (uint32_t did : he.equipDisplayId) {
                                    if (did == 0) continue;
                                    int32_t recIdx = idiDbc->findRecordById(did);
                                    if (recIdx < 0) continue;
                                    for (int region = 0; region < 8; region++) {
                                        std::string texName = idiDbc->getString(static_cast<uint32_t>(recIdx), trf[region]);
                                        if (texName.empty()) continue;
                                        std::string path = pipeline::resolveItemRegionTexture(
                                            *am, region, texName, isFem);
                                        if (!path.empty()) displaySkinPaths.push_back(path);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            AsyncCreatureLoad load;
            load.future = std::async(std::launch::async,
                [am, m2Path, modelId, s, skinPaths = std::move(displaySkinPaths)]() -> PreparedCreatureModel {
                    PreparedCreatureModel result;
                    result.guid = s.guid;
                    result.displayId = s.displayId;
                    result.modelId = modelId;
                    result.x = s.x;
                    result.y = s.y;
                    result.z = s.z;
                    result.orientation = s.orientation;
                    result.scale = s.scale;

                    auto m2Data = am->readFile(m2Path);
                    if (m2Data.empty()) {
                        result.permanent_failure = true;
                        return result;
                    }

                    auto model = std::make_shared<pipeline::M2Model>(pipeline::M2Loader::load(m2Data));
                    if (model->name.empty()) model->name = m2Path;
                    // InvisibleStalker.m2 has bones, attachments and bounds but
                    // no vertices; build 8606 still selects it and draws its
                    // plate. Only a model with neither failed to parse.
                    if (model->vertices.empty() && model->bones.empty()) {
                        LOG_WARNING("Creature model parsed to nothing: displayId=",
                                    s.displayId, " ", m2Path, " (", m2Data.size(), " bytes)");
                        result.permanent_failure = true;
                        return result;
                    }
                    // What was actually read off disk for this display, and how
                    // big it is. A path that resolves to the model wanted and a
                    // model that is drawn are two different claims, and only the
                    // second one is what is on screen.
                    {
                        std::string lower = m2Path;
                        std::transform(lower.begin(), lower.end(), lower.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        // Every humanoid NPC in the world announced itself
                        // here, which is thirty-nine lines a session saying a
                        // model loaded correctly. At debug: the log carries
                        // warnings and above, and what belongs there is what
                        // went wrong.
                        if (lower.rfind("character\\", 0) == 0) {
                            LOG_DEBUG("Humanoid NPC model loaded: displayId=", s.displayId,
                                      " ", m2Path, " vertices=", model->vertices.size(),
                                      " bones=", model->bones.size(),
                                      " submeshes=", model->batches.size());
                        }
                    }

                    // Load skin file
                    if (model->version >= 264) {
                        std::string skinPath = pipeline::skinPathForM2(m2Path);
                        auto skinData = am->readFile(skinPath);
                        if (!skinData.empty()) {
                            pipeline::M2Loader::loadSkin(skinData, *model);
                        }
                    }

                    // This runs on a background thread, so every external
                    // sequence can be loaded.
                    pipeline::loadExternalAnimations(*am, m2Path, m2Data, *model);

                    // Pre-decode model textures on background thread
                    for (const auto& tex : model->textures) {
                        if (tex.filename.empty()) continue;
                        std::string texKey = tex.filename;
                        std::replace(texKey.begin(), texKey.end(), '/', '\\');
                        std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (result.predecodedTextures.find(texKey) != result.predecodedTextures.end()) continue;
                        auto blp = am->loadTexture(texKey);
                        if (blp.isValid()) {
                            result.predecodedTextures[texKey] = std::move(blp);
                        }
                    }

                    // Pre-decode display skin textures (skin1/skin2/skin3 from CreatureDisplayInfo)
                    for (const auto& sp : skinPaths) {
                        std::string key = sp;
                        std::replace(key.begin(), key.end(), '/', '\\');
                        std::transform(key.begin(), key.end(), key.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (result.predecodedTextures.count(key)) continue;
                        auto blp = am->loadTexture(key);
                        if (blp.isValid()) {
                            result.predecodedTextures[key] = std::move(blp);
                        }
                    }

                    result.model = std::move(model);
                    result.valid = true;
                    return result;
                });
            asyncCreatureLoads_.push_back(std::move(load));
            asyncCreatureDisplayLoads_.insert(s.displayId);
            asyncLaunched++;
            // Don't erase from pendingCreatureSpawnGuids_ - the async result handler will do it
            rotationsLeft = pendingCreatureSpawns_.size();
            processed++;
            continue;
        }

        // Guard the invariant spawnOnlineCreature relies on: it will not load a model
        // itself, so a cache miss here must go back through the async path rather than
        // silently dropping the creature.
        if (displayIdModelCache_.find(s.displayId) == displayIdModelCache_.end()) {
            pendingCreatureSpawns_.push_back(s);
            rotationsLeft--;
            continue;
        }

        // Cached model - spawn is fast (no file I/O, just instance creation + texture setup)
        {
            auto spawnStart = std::chrono::steady_clock::now();
            spawnOnlineCreature(s.guid, s.displayId, s.x, s.y, s.z, s.orientation, s.scale);
            auto spawnEnd = std::chrono::steady_clock::now();
            float spawnMs = std::chrono::duration<float, std::milli>(spawnEnd - spawnStart).count();
            if (spawnMs > 100.0f) {
                LOG_WARNING("spawnOnlineCreature took ", spawnMs, "ms displayId=", s.displayId);
            }
        }
        pendingCreatureSpawnGuids_.erase(s.guid);

        // If spawn still failed, retry for a bounded wall-clock window. A frame
        // count made the timeout vary wildly with refresh rate and load stalls.
        if (!creatureInstances_.count(s.guid)) {
            if (creaturePermanentFailureGuids_.erase(s.guid) > 0) {
                creatureSpawnRetryDeadlines_.erase(s.guid);
                processed++;
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            const auto deadlineIt = creatureSpawnRetryDeadlines_.try_emplace(
                s.guid, now + CREATURE_SPAWN_RETRY_WINDOW).first;
            if (now < deadlineIt->second) {
                pendingCreatureSpawns_.push_back(s);
                pendingCreatureSpawnGuids_.insert(s.guid);
            } else {
                creatureSpawnRetryDeadlines_.erase(s.guid);
                const int used = ++creatureSpawnRetryWindowsUsed_[s.guid];
                if (used < MAX_CREATURE_SPAWN_RETRY_WINDOWS) {
                    // Another window rather than an abandonment. Nothing asks
                    // again once this queue lets go: the server does not
                    // re-send an object already in range, so the creature was
                    // simply missing from then on.
                    LOG_WARNING("Creature spawn still failing after retry window ",
                                used, " of ", MAX_CREATURE_SPAWN_RETRY_WINDOWS,
                                ": guid=0x", std::hex, s.guid, std::dec,
                                " displayId=", s.displayId, " - retrying");
                    pendingCreatureSpawns_.push_back(s);
                    pendingCreatureSpawnGuids_.insert(s.guid);
                } else {
                    creatureSpawnRetryWindowsUsed_.erase(s.guid);
                    LOG_WARNING("Dropping creature spawn after ",
                                MAX_CREATURE_SPAWN_RETRY_WINDOWS,
                                " retry windows: guid=0x",
                                std::hex, s.guid, std::dec,
                                " displayId=", s.displayId);
                }
            }
        } else {
            creatureSpawnRetryDeadlines_.erase(s.guid);
            creatureSpawnRetryWindowsUsed_.erase(s.guid);
        }
        rotationsLeft = pendingCreatureSpawns_.size();
        processed++;
    }
}

void EntitySpawner::processPlayerSpawnQueue() {
    if (pendingPlayerSpawns_.empty()) return;
    if (!assetManager_ || !assetManager_->isInitialized()) return;

    int processed = 0;
    while (!pendingPlayerSpawns_.empty() && processed < MAX_SPAWNS_PER_FRAME) {
        PendingPlayerSpawn s = pendingPlayerSpawns_.front();
        pendingPlayerSpawns_.erase(pendingPlayerSpawns_.begin());
        pendingPlayerSpawnGuids_.erase(s.guid);

        // Skip if already spawned (could have been spawned by a previous update this frame)
        if (playerInstances_.count(s.guid)) {
            processed++;
            continue;
        }

        spawnOnlinePlayer(s.guid, s.raceId, s.genderId, s.appearanceBytes, s.facialFeatures, s.x, s.y, s.z, s.orientation);
        // Apply any equipment updates that arrived before the player was spawned.
        auto pit = pendingOnlinePlayerEquipment_.find(s.guid);
        if (pit != pendingOnlinePlayerEquipment_.end()) {
            deferredEquipmentQueue_.emplace_back(s.guid, pit->second);
            pendingOnlinePlayerEquipment_.erase(pit);
        }
        processed++;
    }
}

std::vector<std::string> EntitySpawner::resolveEquipmentTexturePaths(uint64_t guid,
    const std::array<uint32_t, 19>& displayInfoIds,
    const std::array<uint8_t, 19>& inventoryTypes) const {
    std::vector<std::string> paths;

    auto it = onlinePlayerAppearance_.find(guid);
    if (it == onlinePlayerAppearance_.end()) return paths;
    const OnlinePlayerAppearanceState& st = it->second;

    // Add base skin + underwear paths
    if (!st.bodySkinPath.empty()) paths.push_back(st.bodySkinPath);
    for (const auto& up : st.underwearPaths) {
        if (!up.path.empty()) paths.push_back(up.path);
    }

    // Resolve equipment region texture paths (same logic as setOnlinePlayerEquipment)
    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc) return paths;
    const auto* idiL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;

    uint32_t texRegionFields[8];
    pipeline::getItemDisplayInfoTextureFields(*displayInfoDbc, idiL, texRegionFields);
    const bool isFemale = (st.genderId == 1);

    for (int s = 0; s < 19; s++) {
        uint32_t did = displayInfoIds[s];
        if (did == 0) continue;
        int32_t recIdx = displayInfoDbc->findRecordById(did);
        if (recIdx < 0) continue;
        for (int region = 0; region < 8; region++) {
            if (!pipeline::itemPaintsRegion(inventoryTypes[s], region)) continue;
            std::string texName = displayInfoDbc->getString(
                static_cast<uint32_t>(recIdx), texRegionFields[region]);
            if (texName.empty()) continue;
            std::string path = pipeline::resolveItemRegionTexture(
                *assetManager_, region, texName, isFemale);
            if (!path.empty()) paths.push_back(path);
        }
    }
    return paths;
}

void EntitySpawner::processAsyncEquipmentResults() {
    for (auto it = asyncEquipmentLoads_.begin(); it != asyncEquipmentLoads_.end(); ) {
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        auto result = it->future.get();
        it = asyncEquipmentLoads_.erase(it);

        auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (!charRenderer) continue;

        // Set pre-decoded cache so compositeWithRegions skips synchronous BLP decode
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);
        setOnlinePlayerEquipment(result.guid, result.displayInfoIds, result.inventoryTypes);
        charRenderer->setPredecodedBLPCache(nullptr);
    }
}

void EntitySpawner::processDeferredEquipmentQueue() {
    // First, finalize any completed async pre-decodes
    processAsyncEquipmentResults();

    if (deferredEquipmentQueue_.empty()) return;
    // Limit in-flight async equipment loads
    if (asyncEquipmentLoads_.size() >= 2) return;

    auto [guid, equipData] = deferredEquipmentQueue_.front();
    deferredEquipmentQueue_.erase(deferredEquipmentQueue_.begin());

    // Resolve all texture paths that compositeWithRegions will need
    auto texturePaths = resolveEquipmentTexturePaths(guid, equipData.first, equipData.second);

    if (texturePaths.empty()) {
        // No textures to pre-decode - just apply directly (fast path)
        LOG_WARNING("Equipment fast path for guid=0x", std::hex, guid, std::dec,
                    " (no textures to pre-decode)");
        setOnlinePlayerEquipment(guid, equipData.first, equipData.second);
        return;
    }
    LOG_DEBUG("Equipment async pre-decode for guid=0x", std::hex, guid, std::dec,
                " textures=", texturePaths.size());

    // Launch background BLP pre-decode
    auto* am = assetManager_;
    auto displayInfoIds = equipData.first;
    auto inventoryTypes = equipData.second;
    AsyncEquipmentLoad load;
    load.future = std::async(std::launch::async,
        [am, guid, displayInfoIds, inventoryTypes, paths = std::move(texturePaths)]() -> PreparedEquipmentUpdate {
            PreparedEquipmentUpdate result;
            result.guid = guid;
            result.displayInfoIds = displayInfoIds;
            result.inventoryTypes = inventoryTypes;
            for (const auto& path : paths) {
                std::string key = path;
                std::replace(key.begin(), key.end(), '/', '\\');
                std::transform(key.begin(), key.end(), key.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (result.predecodedTextures.count(key)) continue;
                auto blp = am->loadTexture(key);
                if (blp.isValid()) {
                    result.predecodedTextures[key] = std::move(blp);
                }
            }
            return result;
        });
    asyncEquipmentLoads_.push_back(std::move(load));
}

void EntitySpawner::processAsyncGameObjectResults() {
    for (auto it = asyncGameObjectLoads_.begin(); it != asyncGameObjectLoads_.end(); ) {
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }

        auto result = it->future.get();
        it = asyncGameObjectLoads_.erase(it);

        if (!result.valid || !result.isWmo || !result.wmoModel) {
            // Fallback: spawn via sync path (likely an M2 or failed WMO)
            spawnOnlineGameObject(result.guid, result.entry, result.displayId,
                                 result.x, result.y, result.z, result.orientation, result.scale,
                                 result.rotation);
            continue;
        }

        // WMO parsed on background thread - do GPU upload + instance creation on main thread
        auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
        if (!wmoRenderer) continue;

        uint32_t modelId = 0;
        auto itCache = gameObjectDisplayIdWmoCache_.find(result.displayId);
        if (itCache == gameObjectDisplayIdWmoCache_.end()) {
            // Not uploaded yet: hand it to the incremental uploader rather than
            // pushing the whole model through here, which stalled the frame for
            // as long as 40ms on a transport. The spawn finishes in
            // finishWmoSpawn once every texture and group is up.
            PendingWmoUpload pending;
            pending.result = std::move(result);
            pending.modelId = nextGameObjectWmoModelId_++;
            pendingWmoUploads_.push_back(std::move(pending));
            continue;
        }
        modelId = itCache->second;

    finishWmoSpawn(result, modelId);
    }
}

// Creates the render instance and the transport/doodad follow-ups once a model
// is fully uploaded. Split out so both the cached path and the incremental
// uploader end the same way.
void EntitySpawner::finishWmoSpawn(const PreparedGameObjectWMO& result, uint32_t modelId) {
    auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
    if (!wmoRenderer) return;

    glm::vec3 renderPos = core::coords::canonicalToRender(
        glm::vec3(result.x, result.y, result.z));
    const glm::quat wmoRotation = result.rotation * glm::angleAxis(-glm::half_pi<float>(), glm::vec3(0.0f, 0.0f, 1.0f));
    const glm::mat4 wmoModelMatrix = rendering::placementModelMatrix(renderPos, wmoRotation, result.scale);
    uint32_t instanceId = wmoRenderer->createInstanceWithMatrix(modelId, wmoModelMatrix);
    if (instanceId == 0) return;

    gameObjectInstances_[result.guid] = {.modelId = modelId, .instanceId = instanceId, .displayId = result.displayId, .isWmo = true, .scale = result.scale, .modelMatrix = wmoModelMatrix, .renderPos = renderPos};
    if (auto pendingArt = gameObjectPendingArtKit_.find(result.guid);
        pendingArt != gameObjectPendingArtKit_.end()) {
        const uint32_t artKit = pendingArt->second;
        gameObjectPendingArtKit_.erase(pendingArt);
        applyGameObjectArtKit(result.guid, artKit);
    }

    // The synchronous WMO path notifies TransportManager after creating the
    // render instance. Do the same here: unique/uncached transport WMOs (notably
    // the Kraken icebreaker) otherwise become visible but remain unregistered
    // and stationary forever.
    if (gameHandler_ && gameHandler_->isTransportGuid(result.guid)) {
        gameHandler_->notifyTransportSpawned(
            result.guid, result.entry, result.displayId,
            result.x, result.y, result.z, result.orientation);
    }

    // A transport's doodads ride with it and are attached in batches. Which
    // objects are transports the server says (GAMEOBJECT_TYPE_TRANSPORT /
    // MO_TRANSPORT guids), not the model's file name.
    if (gameHandler_ && gameHandler_->isTransportGuid(result.guid)) {
        const auto* doodadTemplates = wmoRenderer->getDoodadTemplates(modelId);
        if (doodadTemplates && !doodadTemplates->empty()) {
            PendingTransportDoodadBatch batch;
            batch.guid = result.guid;
            batch.modelId = modelId;
            batch.instanceId = instanceId;
            batch.x = result.x;
            batch.y = result.y;
            batch.z = result.z;
            batch.orientation = result.orientation;
            batch.doodadBudget = doodadTemplates->size();
            pendingTransportDoodadBatches_.push_back(batch);
        }
    }
}

// Uploads one pending model per frame under a budget, finishing its spawn when
// the last texture and group are in.
void EntitySpawner::processPendingWmoUploads() {
    if (pendingWmoUploads_.empty()) return;
    auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
    if (!wmoRenderer) { pendingWmoUploads_.clear(); return; }

    constexpr float kUploadBudgetMs = 6.0f;
    auto& pending = pendingWmoUploads_.front();

    wmoRenderer->setPredecodedBLPCache(&pending.result.predecodedTextures);
    const auto status = wmoRenderer->loadModelIncremental(
        *pending.result.wmoModel, pending.modelId, kUploadBudgetMs);
    wmoRenderer->setPredecodedBLPCache(nullptr);

    if (status == rendering::WMORenderer::ModelLoadResult::InProgress) return;

    if (status == rendering::WMORenderer::ModelLoadResult::Complete) {
        gameObjectDisplayIdWmoCache_[pending.result.displayId] = pending.modelId;
        finishWmoSpawn(pending.result, pending.modelId);
    } else {
        LOG_WARNING("Failed to load async gameobject WMO: ", pending.result.modelPath);
    }
    pendingWmoUploads_.erase(pendingWmoUploads_.begin());
}

bool EntitySpawner::gameObjectHiddenByDifficulty(uint32_t entry) const {
    // GAMEOBJECT_TYPE_DUNGEON_DIFFICULTY: data0 map, data1 difficulty
    // (CMaNGOS GameObject.h dungeonDifficulty). The server sends both of an
    // entrance's pair - Hellfire Ramparts' InstancePortal_PurpleDifficulty
    // (data1 0, plain swirl) and ..._PurpleDifficultyIcon (data1 1, skull) at
    // one spot - and 2.4.3 draws the one of the player's dungeon difficulty.
    // Magisters' Terrace has only the skull, inside (188177) and at its
    // Quel'Danas door (188178), and natively neither is there at normal.
    // The player's setting decides, not the map's: the skull stayed at
    // Hellfire after a far port in heroic (SMSG_INSTANCE_DIFFICULTY 0), and
    // went inside a heroic Magisters' Terrace when joining a normal group
    // (MSG_SET_DUNGEON_DIFFICULTY 0)
    // (_experiments/20261119T143842.heroic_portal_difficulty).
    if (!gameHandler_ || entry == 0) return false;
    const auto* info = gameHandler_->getCachedGameObjectInfo(entry);
    if (!info || info->type != 31u) return false;
    assert(info->hasData);
    return info->data[1] != gameHandler_->getDungeonDifficulty();
}

void EntitySpawner::applyDungeonDifficulty() {
    appliedDungeonDifficulty_ = gameHandler_ ? gameHandler_->getDungeonDifficulty() : 0u;
    for (const auto& [guid, spawn] : serverGameObjectSpawns_) {
        const auto* info = gameHandler_ ? gameHandler_->getCachedGameObjectInfo(spawn.entry) : nullptr;
        if (!info || info->type != 31u) continue;
        const bool hidden = gameObjectHiddenByDifficulty(spawn.entry);
        if (hidden) {
            if (gameObjectInstances_.count(guid)) {
                despawnGameObject(guid);
                LOG_INFO("DUNGEON_DIFFICULTY object removed: guid=0x", std::hex, guid, std::dec,
                         " entry=", spawn.entry, " difficulty=", info->data[1],
                         " player=", appliedDungeonDifficulty_);
            }
            continue;
        }
        if (gameObjectInstances_.count(guid)) continue;
        const bool queued = std::any_of(pendingGameObjectSpawns_.begin(), pendingGameObjectSpawns_.end(),
                                        [guid](const PendingGameObjectSpawn& p) { return p.guid == guid; });
        if (queued) continue;
        pendingGameObjectSpawns_.push_back(spawn);
        LOG_INFO("DUNGEON_DIFFICULTY object queued: guid=0x", std::hex, guid, std::dec,
                 " entry=", spawn.entry, " difficulty=", info->data[1]);
    }
}

void EntitySpawner::processGameObjectSpawnQueue() {
    if (gameHandler_ && gameHandler_->getDungeonDifficulty() != appliedDungeonDifficulty_) {
        applyDungeonDifficulty();
    }
    // Finalize any completed async WMO loads first
    processAsyncGameObjectResults();
    // Then advance one in-progress upload, which may finish a spawn.
    processPendingWmoUploads();

    if (pendingGameObjectSpawns_.empty()) return;

    static int goQueueLogCounter = 0;
    if (++goQueueLogCounter % 60 == 1) {
        LOG_DEBUG("GO queue: ", pendingGameObjectSpawns_.size(), " pending, ",
                 gameObjectInstances_.size(), " spawned, ",
                 gameObjectDisplayIdFailedCache_.size(), " failed");
    }

    // Process spawns: cached WMOs and M2s go sync (cheap), uncached WMOs go async
    auto startTime = std::chrono::steady_clock::now();
    static constexpr float kBudgetMs = 2.0f;
    static constexpr int kMaxAsyncLoads = 2;

    while (!pendingGameObjectSpawns_.empty()) {
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kBudgetMs) break;

        auto& s = pendingGameObjectSpawns_.front();

        // Check if this is an uncached WMO that needs async loading
        std::string modelPath;
        if (gameObjectLookupsBuilt_) {
            // Check transport overrides first
            if (gameHandler_ && gameHandler_->isTransportGuid(s.guid)) {
                modelPath = transportModelPath(s.entry, s.displayId);
            }
            if (modelPath.empty())
                modelPath = getGameObjectModelPathForDisplayId(s.displayId);
        }

        std::string lowerPath = modelPath;
        std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        bool isWmo = lowerPath.size() >= 4 && lowerPath.substr(lowerPath.size() - 4) == ".wmo";
        bool isCached = isWmo && gameObjectDisplayIdWmoCache_.count(s.displayId);

        if (isWmo && !isCached && !modelPath.empty() &&
            static_cast<int>(asyncGameObjectLoads_.size()) < kMaxAsyncLoads) {
            // Launch async WMO load - file I/O + parse on background thread
            auto* am = assetManager_;
            PendingGameObjectSpawn capture = s;
            std::string capturePath = modelPath;
            AsyncGameObjectLoad load;
            load.future = std::async(std::launch::async,
                [am, capture, capturePath]() -> PreparedGameObjectWMO {
                    PreparedGameObjectWMO result;
                    result.guid = capture.guid;
                    result.entry = capture.entry;
                    result.displayId = capture.displayId;
                    result.x = capture.x;
                    result.y = capture.y;
                    result.z = capture.z;
                    result.orientation = capture.orientation;
                    result.scale = capture.scale;
                    result.rotation = capture.rotation;
                    result.modelPath = capturePath;
                    result.isWmo = true;

                    auto wmoData = am->readFile(capturePath);
                    if (wmoData.empty()) return result;

                    auto wmo = std::make_shared<pipeline::WMOModel>(
                        pipeline::WMOLoader::load(wmoData));
                    wmo->sourcePath = capturePath;

                    // Load groups
                    if (wmo->nGroups > 0) {
                        for (uint32_t gi = 0; gi < wmo->nGroups; gi++) {
                            for (const std::string& groupPath :
                                 pipeline::wmoGroupCandidates(capturePath, gi)) {
                                auto groupData = am->readFile(groupPath);
                                if (groupData.empty()) continue;
                                pipeline::WMOLoader::loadGroup(groupData, *wmo, gi);
                                break;
                            }
                        }
                    }

                    // Pre-decode WMO textures on background thread
                    for (const auto& texPath : wmo->textures) {
                        if (texPath.empty()) continue;
                        std::string texKey = texPath;
                        size_t nul = texKey.find('\0');
                        if (nul != std::string::npos) texKey.resize(nul);
                        std::replace(texKey.begin(), texKey.end(), '/', '\\');
                        std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (texKey.empty()) continue;
                        // Convert to .blp extension
                        if (texKey.size() >= 4) {
                            std::string ext = texKey.substr(texKey.size() - 4);
                            if (ext == ".tga" || ext == ".dds") {
                                texKey = texKey.substr(0, texKey.size() - 4) + ".blp";
                            }
                        }
                        if (result.predecodedTextures.find(texKey) != result.predecodedTextures.end()) continue;
                        auto blp = am->loadTexture(texKey);
                        if (blp.isValid()) {
                            result.predecodedTextures[texKey] = std::move(blp);
                        }
                    }

                    result.wmoModel = wmo;
                    result.valid = true;
                    return result;
                });
            asyncGameObjectLoads_.push_back(std::move(load));
            pendingGameObjectSpawns_.erase(pendingGameObjectSpawns_.begin());
            continue;
        }

        // An uncached WMO that could not get an async slot must wait for one.
        // Falling through to the synchronous path here meant decoding its
        // textures on the main thread: measured at 35-51ms for a transport,
        // against this loop's 2ms budget. The async path pre-decodes them on a
        // worker, so waiting a frame for a free slot is far cheaper than doing
        // the work here. Only reachable when several uncached WMOs arrive at
        // once - a zone with a few ships in view does exactly that.
        if (isWmo && !isCached && !modelPath.empty()) {
            break;  // retry next frame, keeping queue order
        }

        // Cached WMO or M2 - spawn synchronously (cheap)
        spawnOnlineGameObject(s.guid, s.entry, s.displayId, s.x, s.y, s.z, s.orientation, s.scale, s.rotation);
        pendingGameObjectSpawns_.erase(pendingGameObjectSpawns_.begin());
    }
}

void EntitySpawner::processPendingTransportRegistrations() {
    if (pendingTransportRegistrations_.empty()) return;
    if (!gameHandler_ || !renderer_) return;

    auto* transportManager = gameHandler_->getTransportManager();
    if (!transportManager) return;

    auto startTime = std::chrono::steady_clock::now();
    static constexpr int kMaxRegistrationsPerFrame = 2;
    static constexpr float kRegistrationBudgetMs = 2.0f;
    int processed = 0;

    for (auto it = pendingTransportRegistrations_.begin();
         it != pendingTransportRegistrations_.end() && processed < kMaxRegistrationsPerFrame;) {
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kRegistrationBudgetMs) break;

        const PendingTransportRegistration pending = *it;
        auto goIt = gameObjectInstances_.find(pending.guid);
        if (goIt == gameObjectInstances_.end()) {
            // GO model spawns are budgeted per frame and often land AFTER the
            // transport registration is queued. Erasing on the first miss
            // silently raced the spawn queue and left transports (Deeprun
            // Tram cars) permanently unregistered. Retry until the instance
            // exists; give up loudly after ~30s (despawned/failed model).
            if (++it->retryFrames > 1800) {
                LOG_WARNING("Transport registration dropped: GO render instance never "
                            "spawned for GUID 0x", std::hex, pending.guid, std::dec,
                            " entry=", pending.entry, " displayId=", pending.displayId);
                it = pendingTransportRegistrations_.erase(it);
            } else {
                ++it;
            }
            continue;
        }

        if (transportManager->getTransport(pending.guid)) {
            transportManager->rebindTransportInstance(
                pending.guid, goIt->second.instanceId, !goIt->second.isWmo, pending.displayId);
            transportManager->updateServerTransport(
                pending.guid, glm::vec3(pending.x, pending.y, pending.z), pending.orientation);
            it = pendingTransportRegistrations_.erase(it);
            continue;
        }

        const uint32_t wmoInstanceId = goIt->second.instanceId;
        LOG_DEBUG("Registering server transport: GUID=0x", std::hex, pending.guid, std::dec,
                 " entry=", pending.entry, " displayId=", pending.displayId, " wmoInstance=", wmoInstanceId,
                 " pos=(", pending.x, ", ", pending.y, ", ", pending.z, ")");

        // TransportAnimation.dbc is indexed by GameObject entry.
        uint32_t pathId = pending.entry;
        const bool preferServerData = gameHandler_->hasServerTransportUpdate(pending.guid);

        bool clientAnim = transportManager->isClientSideAnimation();
        LOG_DEBUG("Transport spawn callback: clientAnimation=", clientAnim,
                 " guid=0x", std::hex, pending.guid, std::dec,
                 " entry=", pending.entry, " pathId=", pathId,
                 " preferServer=", preferServerData);

        glm::vec3 canonicalSpawnPos(pending.x, pending.y, pending.z);
        // Elevators were in this list too - 807 and 808 are Gnomeregan's
        // lifts, 2454 the Searing Gorge scaffold cars, 1587 a GO named
        // "Elevator" - and being taken for a ship means the stricter
        // "must travel 25 units" check rejects their short vertical path.
        const bool shipOrZeppelinDisplay =
            game::isVehicleTransportDisplay(pending.displayId);
        bool hasUsablePath = transportManager->hasPathForEntry(pending.entry);
        if (shipOrZeppelinDisplay) {
            hasUsablePath = transportManager->hasUsableMovingPathForEntry(pending.entry, 25.0f);
        }

        LOG_DEBUG("Transport path check: entry=", pending.entry, " hasUsablePath=", hasUsablePath,
                 " preferServerData=", preferServerData, " shipOrZepDisplay=", shipOrZeppelinDisplay);

        if (preferServerData) {
            if (!hasUsablePath) {
                std::vector<glm::vec3> path = { canonicalSpawnPos };
                transportManager->loadPathFromNodes(pathId, path, false, 0.0f);
                LOG_DEBUG("Server-first strict registration: stationary fallback for GUID 0x",
                         std::hex, pending.guid, std::dec, " entry=", pending.entry);
            } else {
                LOG_DEBUG("Server-first transport registration: using entry DBC path for entry ", pending.entry);
            }
        } else if (!hasUsablePath) {
            bool allowZOnly = (pending.displayId == 455 || pending.displayId == 462);
            uint32_t inferredPath = shipOrZeppelinDisplay
                ? 0u
                : transportManager->inferDbcPathForSpawn(canonicalSpawnPos, 1200.0f, allowZOnly);
            if (inferredPath != 0) {
                pathId = inferredPath;
                LOG_WARNING("Using inferred transport path ", pathId, " for entry ", pending.entry);
            } else {
                uint32_t remappedPath = transportManager->pickFallbackMovingPath(pending.entry, pending.displayId);
                if (remappedPath != 0) {
                    pathId = remappedPath;
                    LOG_WARNING("Using remapped fallback transport path ", pathId,
                             " for entry ", pending.entry, " displayId=", pending.displayId,
                             " (usableEntryPath=", transportManager->hasPathForEntry(pending.entry), ")");
                } else {
                    // DEBUG, not WARNING: TaxiPath-driven ships (Auberdine/Stormwind boats,
                    // etc.) legitimately have no TransportAnimation.dbc entry and hit this
                    // spawn-time fallback, then receive their real route via
                    // assignTaxiPathToTransport and sail normally - so this fired for boats
                    // that move fine and was misleading noise when scanning the log.
                    LOG_DEBUG("No TransportAnimation.dbc path for entry ", pending.entry,
                              " - transport will be stationary until a route is assigned");
                    std::vector<glm::vec3> path = { canonicalSpawnPos };
                    transportManager->loadPathFromNodes(pathId, path, false, 0.0f);
                }
            }
        } else {
            LOG_DEBUG("Using real transport path from TransportAnimation.dbc for entry ", pending.entry);
        }

        const bool isM2Transport = !goIt->second.isWmo;

        transportManager->registerTransport(pending.guid,
                                            wmoInstanceId,
                                            pathId,
                                            canonicalSpawnPos,
                                            pending.entry,
                                            pending.displayId,
                                            isM2Transport,
                                            pending.orientation);

        transportManager->updateServerTransport(
            pending.guid, glm::vec3(pending.x, pending.y, pending.z), pending.orientation);

        auto moveIt = pendingTransportMoves_.find(pending.guid);
        if (moveIt != pendingTransportMoves_.end()) {
            const PendingTransportMove latestMove = moveIt->second;
            transportManager->updateServerTransport(
                pending.guid, glm::vec3(latestMove.x, latestMove.y, latestMove.z), latestMove.orientation);
            LOG_DEBUG("Replayed queued transport move for GUID=0x", std::hex, pending.guid, std::dec,
                     " pos=(", latestMove.x, ", ", latestMove.y, ", ", latestMove.z,
                     ") orientation=", latestMove.orientation);
            pendingTransportMoves_.erase(moveIt);
        }

        // MO_TRANSPORT (type 15) boats route via their taxi path (data[0] ->
        // TaxiPathNode.dbc), which is a world-coordinate path and thus independent of
        // where the boat spawned. Assign it whenever the GO template is already cached
        // - not only for origin-spawned transports. Boats spawn at their dock (a
        // non-origin position), so the old origin gate here meant the cached path was
        // never applied and the boat fell back to an unrelated route. If the template
        // isn't cached yet, the GO-query response hook assigns it when it arrives.
        {
            auto goData = gameHandler_->getCachedGameObjectInfo(pending.entry);
            if (goData && goData->type == 15 && goData->hasData && goData->data[0] != 0) {
                uint32_t taxiPathId = goData->data[0];
                const uint32_t mapId = gameHandler_->getCurrentMapId();
                if (transportManager->hasTaxiPathForMap(taxiPathId, mapId)) {
                    transportManager->assignTaxiPathToTransport(pending.entry, taxiPathId, mapId,
                                                                goData->data[1], goData->data[2]);
                    LOG_DEBUG("Assigned cached TaxiPathNode path for MO_TRANSPORT entry=", pending.entry,
                             " taxiPathId=", taxiPathId, " map=", mapId);
                }
            } else if (shipOrZeppelinDisplay && !goData) {
                // A zeppelin and a continent ship have no TransportAnimation.dbc
                // route; the GO template's taxiPathId is the only one there is.
                // Spawning before the query answers is normal and the hook picks
                // it up - but if the answer never comes, the transport is left
                // docked with nothing anywhere saying why. Said once per entry.
                static std::set<uint32_t> saidNoTemplate;
                if (saidNoTemplate.insert(pending.entry).second) {
                    LOG_WARNING("Transport entry=", pending.entry, " displayId=", pending.displayId,
                                " spawned before its GameObject template arrived - it stays docked"
                                " until the query answers with a taxiPathId");
                }
            }
        }

        if (auto* tr = transportManager->getTransport(pending.guid); tr) {
            if (pending.displayId == 3831u) {
                LOG_DEBUG("Deeprun tram registration complete: guid=0x", std::hex, pending.guid, std::dec,
                            " entry=", pending.entry,
                            " displayId=", pending.displayId,
                            " pathId=", tr->pathId,
                            " isM2=", tr->isM2,
                            " mode=", (tr->useClientAnimation ? "client" : "server"),
                            " serverUpdates=", tr->serverUpdateCount);
            } else {
                LOG_DEBUG("Transport registered: guid=0x", std::hex, pending.guid, std::dec,
                         " entry=", pending.entry, " displayId=", pending.displayId,
                         " pathId=", tr->pathId,
                         " mode=", (tr->useClientAnimation ? "client" : "server"),
                         " serverUpdates=", tr->serverUpdateCount);
            }

            glm::vec3 restoredWorldPosition(0.0f);
            float restoredCanonicalYaw = 0.0f;
            float restoredCameraYawDeg = 0.0f;
            if (gameHandler_->completePlayerTransportWorldTransfer(
                    pending.guid, restoredWorldPosition,
                    restoredCanonicalYaw, restoredCameraYawDeg)) {
                const glm::vec3 renderPosition =
                    core::coords::canonicalToRender(restoredWorldPosition);
                const float restoredFacingDeg =
                    core::coords::canonicalToCharacterYawDeg(restoredCanonicalYaw);
                renderer_->getCharacterPosition() = renderPosition;
                renderer_->setCharacterYaw(restoredFacingDeg);
                if (auto* camera = renderer_->getCameraController()) {
                    camera->setCameraAndFacingYaw(restoredCameraYawDeg, restoredFacingDeg);
                    camera->teleportTo(renderPosition);
                    camera->clearMovementInputs();
                    camera->suspendGravityFor(2.0f);
                    if (auto* followTarget = camera->getFollowTargetMutable()) {
                        *followTarget = renderPosition;
                    }
                }
            }
        } else {
            LOG_DEBUG("Transport registered: guid=0x", std::hex, pending.guid, std::dec,
                     " entry=", pending.entry, " displayId=", pending.displayId,
                     " (TransportManager instance missing)");
        }

        ++processed;
        it = pendingTransportRegistrations_.erase(it);
    }
}

void EntitySpawner::processPendingTransportDoodads() {
    if (pendingTransportDoodadBatches_.empty()) return;
    if (!renderer_ || !assetManager_) return;

    auto* wmoRenderer = renderer_->getWMORenderer();
    auto* m2Renderer = renderer_->getM2Renderer();
    if (!wmoRenderer || !m2Renderer) return;

    auto startTime = std::chrono::steady_clock::now();
    static constexpr float kDoodadBudgetMs = 4.0f;

    // Batch all GPU uploads into a single async command buffer submission so that
    // N doodads with multiple textures each don't each block on vkQueueSubmit +
    // vkWaitForFences. Without batching, 30+ doodads × several textures = hundreds
    // of sync GPU submits → the 490ms stall that preceded the VK_ERROR_DEVICE_LOST.
    auto* vkCtx = renderer_->getVkContext();
    if (vkCtx) vkCtx->beginUploadBatch();

    size_t budgetLeft = MAX_TRANSPORT_DOODADS_PER_FRAME;
    for (auto it = pendingTransportDoodadBatches_.begin();
         it != pendingTransportDoodadBatches_.end() && budgetLeft > 0;) {
        // Time budget check
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kDoodadBudgetMs) break;
        auto goIt = gameObjectInstances_.find(it->guid);
        if (goIt == gameObjectInstances_.end() || !goIt->second.isWmo ||
            goIt->second.instanceId != it->instanceId || goIt->second.modelId != it->modelId) {
            it = pendingTransportDoodadBatches_.erase(it);
            continue;
        }

        const auto* doodadTemplates = wmoRenderer->getDoodadTemplates(it->modelId);
        if (!doodadTemplates || doodadTemplates->empty()) {
            it = pendingTransportDoodadBatches_.erase(it);
            continue;
        }

        const size_t maxIndex = std::min(it->doodadBudget, doodadTemplates->size());
        while (it->nextIndex < maxIndex && budgetLeft > 0) {
            // Per-doodad time budget (each does synchronous file I/O + parse + GPU upload)
            float innerMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - startTime).count();
            if (innerMs >= kDoodadBudgetMs) { budgetLeft = 0; break; }

            const auto& doodadTemplate = (*doodadTemplates)[it->nextIndex];
            it->nextIndex++;
            budgetLeft--;

            // Every failure below used to be a silent continue, so a transport
            // that lost a doodad lost it without a trace - the ship rendered,
            // minus its sails or its paddlewheel, and nothing said why. A v264
            // model carries no indices of its own, so a .skin that does not
            // resolve leaves isValid() false and drops the piece; that is the
            // one worth naming loudly.
            uint32_t doodadModelId = static_cast<uint32_t>(std::hash<std::string>{}(doodadTemplate.m2Path));
            auto m2Data = assetManager_->readFile(doodadTemplate.m2Path);
            if (m2Data.empty()) {
                LOG_WARNING("Transport doodad missing: ", doodadTemplate.m2Path);
                continue;
            }

            pipeline::M2Model m2Model = pipeline::M2Loader::load(m2Data);
            if (m2Model.name.empty()) m2Model.name = doodadTemplate.m2Path;
            std::string skinPath = pipeline::skinPathForM2(doodadTemplate.m2Path);
            std::vector<uint8_t> skinData = assetManager_->readFile(skinPath);
            if (!skinData.empty() && m2Model.version >= 264) {
                pipeline::M2Loader::loadSkin(skinData, m2Model);
            } else if (skinData.empty() && m2Model.version >= 264) {
                LOG_WARNING("Transport doodad ", doodadTemplate.m2Path, " is version ",
                            m2Model.version, " and its skin '", skinPath,
                            "' did not resolve - it has no indices and will be skipped");
            }
            if (!m2Model.hasRenderableContent()) {
                LOG_WARNING("Transport doodad unusable: ", doodadTemplate.m2Path,
                            " version=", m2Model.version,
                            " verts=", m2Model.vertices.size(),
                            " indices=", m2Model.indices.size());
                continue;
            }

            if (!m2Renderer->loadModel(m2Model, doodadModelId)) {
                LOG_WARNING("Transport doodad failed to upload: ", doodadTemplate.m2Path);
                continue;
            }
            // Created at the origin and moved into place by the parent WMO's
            // transform, so its position here is a placeholder and must not be
            // deduplicated against - otherwise the second ship of a class is
            // handed the first ship's sails rather than getting its own, and
            // the thirteen barrels in a hold collapse into one barrel.
            uint32_t m2InstanceId = m2Renderer->createInstance(
                doodadModelId, glm::vec3(0.0f), glm::vec3(0.0f), 1.0f,
                /*allowPositionDedup=*/false);
            if (m2InstanceId == 0) {
                LOG_WARNING("Transport doodad got no instance: ", doodadTemplate.m2Path);
                continue;
            }
            m2Renderer->setSkipCollision(m2InstanceId, true);
            // Ship WMO children use the dedicated transport animation states:
            // 162=ShipStart, 163=ShipMoving, 164=ShipStop. Leaving them on the
            // first sequence freezes the icebreaker paddle (its sequence 0 is
            // static) and can leave the Bravery's sail rig in its furled pose.
            m2Renderer->setInstanceAnimation(m2InstanceId, rendering::anim::SHIP_MOVING, true);
            wmoRenderer->addDoodadToInstance(it->instanceId, m2InstanceId, doodadTemplate.localTransform);
            if (m2Renderer->hasAnimation(m2InstanceId, rendering::anim::SHIP_MOVING)) {
                // Moving machinery (sails, paddle wheels): report where it
                // actually ended up, on the ship or at the world origin.
                glm::vec3 where(0.0f);
                float radius = 0.0f;
                const bool haveBounds = m2Renderer->getInstanceBounds(m2InstanceId, where, radius);
                LOG_DEBUG("Transport machinery spawned: ", doodadTemplate.m2Path,
                            " instance=", m2InstanceId,
                            " wmoInstance=", it->instanceId,
                            " hasShipMoving=", m2Renderer->hasAnimation(m2InstanceId, rendering::anim::SHIP_MOVING),
                            " bounds=", haveBounds,
                            " worldPos=(", where.x, ",", where.y, ",", where.z, ")",
                            " radius=", radius);
            }
            it->spawnedDoodads++;
        }

        if (it->nextIndex >= maxIndex) {
            if (it->spawnedDoodads > 0) {
                LOG_DEBUG("Spawned ", it->spawnedDoodads,
                         " transport doodads for WMO instance ", it->instanceId);
                glm::vec3 renderPos = core::coords::canonicalToRender(glm::vec3(it->x, it->y, it->z));
                glm::mat4 wmoTransform(1.0f);
                wmoTransform = glm::translate(wmoTransform, renderPos);
                wmoTransform = glm::rotate(wmoTransform, it->orientation, glm::vec3(0, 0, 1));
                wmoRenderer->setInstanceTransform(it->instanceId, wmoTransform);
            }
            it = pendingTransportDoodadBatches_.erase(it);
        } else {
            ++it;
        }
    }

    // Finalize the upload batch - submit all GPU copies in one shot (async, no wait).
    if (vkCtx) vkCtx->endUploadBatch();
}

void EntitySpawner::processPendingMount() {
    if (pendingMountDisplayId_ == 0) return;
    uint32_t mountDisplayId = pendingMountDisplayId_;
    pendingMountDisplayId_ = 0;

    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return;
    auto* charRenderer = renderer_->getCharacterRenderer();

    // Already mounted on this exact displayId and its instance is still alive:
    // skip redundant tear-down and recreation (mirrors processPendingRemotePlayerMounts).
    if (mountInstanceId_ != 0 && mountDisplayId_ == mountDisplayId &&
        charRenderer->hasInstance(mountInstanceId_)) {
        return;
    }

    LOG_INFO("processPendingMount: loading displayId ", mountDisplayId);

    std::string m2Path = getModelPathForDisplayId(mountDisplayId);
    if (m2Path.empty()) {
        LOG_WARNING("No model path for mount displayId ", mountDisplayId);
        return;
    }

    // Check model cache
    uint32_t modelId = 0;
    auto cacheIt = displayIdModelCache_.find(mountDisplayId);
    if (cacheIt != displayIdModelCache_.end()) {
        modelId = cacheIt->second;
    } else {
        modelId = nextCreatureModelId_++;

        auto m2Data = assetManager_->readFile(m2Path);
        if (m2Data.empty()) {
            LOG_WARNING("Failed to read mount M2: ", m2Path);
            return;
        }

        pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
        if (model.name.empty()) model.name = m2Path;
        if (model.vertices.empty()) {
            LOG_WARNING("Failed to parse mount M2: ", m2Path);
            return;
        }

        // Load skin file (only for WotLK M2s - vanilla has embedded skin)
        if (model.version >= 264) {
            std::string skinPath = pipeline::skinPathForM2(m2Path);
            auto skinData = assetManager_->readFile(skinPath);
            if (!skinData.empty()) {
                pipeline::M2Loader::loadSkin(skinData, model);
            } else {
                LOG_WARNING("Missing skin file for WotLK mount M2: ", skinPath);
            }
        }

        // Load external .anim files (only idle + run needed for mounts)
        // Only what a mount does while standing still; the rest would stall.
        pipeline::loadExternalAnimations(
            *assetManager_, m2Path, m2Data, model,
            {rendering::anim::STAND, rendering::anim::WALK, rendering::anim::RUN});

        if (!charRenderer->loadModel(model, modelId)) {
            LOG_WARNING("Failed to load mount model: ", m2Path);
            return;
        }

        displayIdModelCache_[mountDisplayId] = modelId;
    }

    // Creature skins from the mount's own CreatureDisplayInfo row, onto the
    // model's type 11/12/13 texture slots - the rule every creature follows.
    if (const auto display = displayDataMap_.find(mountDisplayId); display != displayDataMap_.end()) {
        applyCreatureDisplayTextures(mountDisplayId, modelId, display->second);
    } else {
        LOG_ERROR("Mount display ", mountDisplayId, " is not in CreatureDisplayInfo.dbc; model ",
                  m2Path, " keeps its embedded textures");
    }

    mountModelId_ = modelId;

    // Create mount instance at player position
    glm::vec3 mountPos = renderer_->getCharacterPosition();
    float yawRad = glm::radians(renderer_->getCharacterYaw());
    // Own display scale times the rider's drawn scale, as for every other
    // rider (rendering/animation/rider_pose.hpp): the original grows a
    // tauren's or gnome's horse with the character.
    const uint32_t riderInstance = drawnInstanceIdForGuid(gameHandler_ ? gameHandler_->getPlayerGuid() : 0);
    const float riderScale = riderInstance ? charRenderer->getInstanceScale(riderInstance) : 1.0f;
    const float mountScale = rendering::remoteMountScale(
        riderScale, creatureDisplayScale(mountDisplayId), creatureModelScale(mountDisplayId));
    uint32_t instanceId = charRenderer->createInstance(modelId, mountPos,
        glm::vec3(0.0f, 0.0f, yawRad), mountScale);

    if (instanceId == 0) {
        LOG_WARNING("Failed to create mount instance");
        return;
    }

    charRenderer->setInstanceCreatureMaterialRules(instanceId, true);

    // Replacing an active mount directly (e.g. client-predicted taxi mount
    // superseded by authoritative UNIT_FIELD_MOUNTDISPLAYID) must destroy the
    // previous CharacterRenderer instance, otherwise the old mount stays
    // orphaned in the world at its last position and pitch/roll.
    if (mountInstanceId_ != 0) {
        charRenderer->removeInstance(mountInstanceId_);
    }

    mountInstanceId_ = instanceId;
    mountDisplayId_ = mountDisplayId;

    // Compute height offset - place player above mount's back.
    //
    // The seat is not something to derive: the artist placed it, as attachment
    // 0 ("MountMain"), and every rideable model carries one. Take it when it is
    // there. This is also what the camera is offset by, so a mount whose seat
    // is nowhere near its silhouette gets a sane camera too.
    const auto* modelData = charRenderer->getModelData(modelId);
    float heightOffset = 1.8f;
    bool haveSeatPoint = false;
    if (modelData) {
        for (const auto& att : modelData->attachments) {
            if (att.id == 0) {
                heightOffset = att.position.z;
                haveSeatPoint = (heightOffset > 0.1f);
                if (haveSeatPoint) {
                    LOG_INFO("Mount seat attachment: z=", heightOffset);
                } else {
                    heightOffset = 1.8f;
                }
                break;
            }
        }
    }

    // No attachment: fall back to a guess from tight bounds of the actual
    // vertices (M2 header bounds can be inaccurate).
    //
    // The guess is a fraction of the tallest vertex, which assumes the tallest
    // part of the model is roughly over the seat - true of a horse, false of
    // anything with a mast, a stack or handlebars. The motorcycle's tallest
    // vertex is 5.11 against a seat at 0.76, so the rider sat four yards over
    // the bike. It is only ever reached now when the model names no seat.
    if (!haveSeatPoint && modelData && !modelData->vertices.empty()) {
        float minZ =  std::numeric_limits<float>::max();
        float maxZ = -std::numeric_limits<float>::max();
        for (const auto& v : modelData->vertices) {
            if (v.position.z < minZ) minZ = v.position.z;
            if (v.position.z > maxZ) maxZ = v.position.z;
        }
        float extentZ = maxZ - minZ;
        LOG_INFO("Mount tight bounds: minZ=", minZ, " maxZ=", maxZ, " extentZ=", extentZ);
        if (extentZ > 0.5f) {
            // Saddle point is roughly 75% up the model, measured from model origin
            heightOffset = maxZ * 0.8f;
            if (heightOffset < 1.0f) heightOffset = extentZ * 0.75f;
            if (heightOffset < 1.0f) heightOffset = 1.8f;
        }
    }

    // The rider sits on the drawn seat; the camera rises by the seat as the
    // mount display authors it, whatever the rider's scale: natively a horse
    // lifts the pivot 0.30 more than a gryphon for every race, tauren and
    // gnome included (MountMain 1.866 against 1.568).
    const float cameraSeat = heightOffset * (mountScale / std::max(0.001f, riderScale));
    heightOffset *= mountScale;
    if (auto* ac = renderer_->getAnimationController()) ac->setMounted(instanceId, mountDisplayId, heightOffset, m2Path);
    if (auto* camera = renderer_->getCameraController()) camera->setMountHeightOffset(cameraSeat);

    // For taxi mounts, start with flying animation; for ground mounts, start with stand
    bool isTaxi = gameHandler_ && gameHandler_->isOnTaxiFlight();
    uint32_t startAnim = rendering::anim::STAND;
    if (isTaxi) {
        // Try WotLK fly anims first, then Vanilla-friendly fallbacks
        using namespace rendering::anim;
        uint32_t taxiCandidates[] = {FLY_FORWARD, FLY_IDLE, FLY_RUN, FLY_SPELL, FLY_RISE, SPELL_KNEEL_LOOP, FLY_CUSTOM_SPELL_10, DEAD, RUN};
        for (uint32_t anim : taxiCandidates) {
            if (charRenderer->hasAnimation(instanceId, anim)) {
                startAnim = anim;
                break;
            }
        }
        // If none found, startAnim stays 0 (Stand/hover) which is fine for flying creatures
    }
    charRenderer->playAnimation(instanceId, startAnim, true);

    LOG_INFO("processPendingMount: DONE displayId=", mountDisplayId, " model=", m2Path, " heightOffset=", heightOffset,
             " scale=", mountScale);
}

bool EntitySpawner::loadRemoteMountModel(uint32_t displayId, uint32_t& modelId,
                                         std::string& modelPath, float& riderHeight) {
    modelId = 0;
    riderHeight = 1.8f;
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return false;
    auto* cr = renderer_->getCharacterRenderer();

    modelPath = getModelPathForDisplayId(displayId);
    if (modelPath.empty()) {
        LOG_WARNING("Remote player mount has no model path: displayId=", displayId);
        return false;
    }

    auto cached = displayIdModelCache_.find(displayId);
    if (cached != displayIdModelCache_.end() && cr->getModelData(cached->second)) {
        modelId = cached->second;
    } else {
        auto m2Data = assetManager_->readFile(modelPath);
        if (m2Data.empty()) return false;
        pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
        if (model.name.empty()) model.name = modelPath;
        if (model.vertices.empty()) return false;

        if (model.version >= 264 && modelPath.size() >= 3) {
            std::string skinPath = pipeline::skinPathForM2(modelPath);
            auto skinData = assetManager_->readFile(skinPath);
            if (!skinData.empty()) pipeline::M2Loader::loadSkin(skinData, model);
        }
        if (!model.isValid()) return false;

        pipeline::loadExternalAnimations(
            *assetManager_, modelPath, m2Data, model,
            {rendering::anim::STAND, rendering::anim::WALK, rendering::anim::RUN,
             rendering::anim::FLY_IDLE, rendering::anim::FLY_FORWARD});

        modelId = nextCreatureModelId_++;
        if (!cr->loadModel(model, modelId)) return false;
        displayIdModelCache_[displayId] = modelId;

        // CreatureDisplayInfo supplies the replaceable mount skins. Mount model
        // IDs are cached per display ID, so applying them to the model is safe.
        if (const auto display = displayDataMap_.find(displayId); display != displayDataMap_.end()) {
            applyCreatureDisplayTextures(displayId, modelId, display->second);
        } else {
            LOG_ERROR("Remote mount display ", displayId, " is not in CreatureDisplayInfo.dbc");
        }
    }

    const float mountScale = creatureDisplayScale(displayId) * creatureModelScale(displayId);
    if (const auto* md = cr->getModelData(modelId); md && !md->vertices.empty()) {
        for (const auto& attachment : md->attachments) {
            if (attachment.id == 0) { // MountMain, authored rider seat.
                riderHeight = attachment.position.z * mountScale;
                return modelId != 0;
            }
        }
        LOG_WARNING("Remote mount lacks MountMain attachment; estimating seat from bounds: displayId=",
                    displayId, " model=", modelPath);
        float minZ = std::numeric_limits<float>::max();
        float maxZ = -std::numeric_limits<float>::max();
        for (const auto& vertex : md->vertices) {
            minZ = std::min(minZ, vertex.position.z);
            maxZ = std::max(maxZ, vertex.position.z);
        }
        const float extent = maxZ - minZ;
        if (extent > 0.5f) {
            riderHeight = maxZ * 0.8f;
            if (riderHeight < 1.0f) riderHeight = extent * 0.75f;
            if (riderHeight < 1.0f) riderHeight = 1.8f;
        }
    }
    riderHeight *= mountScale;
    return modelId != 0;
}

void EntitySpawner::processPendingRemotePlayerMounts() {
    if (pendingRemotePlayerMounts_.empty() || !renderer_) return;
    auto* cr = renderer_->getCharacterRenderer();
    if (!cr) return;

    // Mount model loading can touch disk and upload GPU resources. Process at
    // most one transition per frame, consistent with the other spawn queues.
    for (auto it = pendingRemotePlayerMounts_.begin();
         it != pendingRemotePlayerMounts_.end(); ++it) {
        const uint64_t guid = it->first;
        const uint32_t displayId = it->second;

        if (displayId == 0) {
            removeRemotePlayerMount(guid);
            pendingRemotePlayerMounts_.erase(it);
            return;
        }
        // The mount update field belongs to every unit, including NPCs.
        const uint32_t riderInstance = characterInstanceIdForGuid(guid);
        if (!riderInstance) continue; // initial fields can precede rendering

        auto current = remotePlayerMounts_.find(guid);
        if (current != remotePlayerMounts_.end() && current->second.displayId == displayId) {
            pendingRemotePlayerMounts_.erase(it);
            return;
        }
        removeRemotePlayerMount(guid);

        uint32_t modelId = 0;
        float riderHeight = 0.0f;
        std::string modelPath;
        if (!loadRemoteMountModel(displayId, modelId, modelPath, riderHeight)) {
            LOG_WARNING("Failed to load remote player mount: guid=0x", std::hex, guid,
                        std::dec, " displayId=", displayId);
            pendingRemotePlayerMounts_.erase(it);
            return;
        }

        glm::vec3 pos(0.0f);
        cr->getInstancePosition(riderInstance, pos);
        // The rider's drawn scale carries over to its mount (rider_pose.hpp).
        const uint32_t drawnRider = drawnInstanceIdForGuid(guid);
        const float riderScale = cr->getInstanceScale(drawnRider ? drawnRider : riderInstance);
        const float mountScale = rendering::remoteMountScale(
            riderScale, creatureDisplayScale(displayId), creatureModelScale(displayId));
        const float seatHeight = riderHeight;
        riderHeight *= riderScale;
        uint32_t mountInstance = cr->createInstance(modelId, pos, glm::vec3(0.0f), mountScale);
        if (mountInstance != 0) {
            cr->setInstanceCreatureMaterialRules(mountInstance, true);
            cr->inheritFadeIn(riderInstance, mountInstance, creatureDisplayAlpha(displayId));
            const bool moving = gameHandler_ && [&] {
                auto entity = gameHandler_->getEntityManager().getEntity(guid);
                return entity && entity->isActivelyMoving();
            }();
            const bool flying = creatureFlyingState_.count(guid) > 0;
            const bool swimming = creatureSwimmingState_.count(guid) > 0;
            const bool walking = remoteGaitWalks(guid, mountInstance);
            uint32_t mountAnim = rendering::creatureMountAnimation(
                moving, flying, swimming, walking, remoteIdlesInHover(guid));
            if (!cr->hasAnimation(mountInstance, mountAnim)) {
                mountAnim = moving ? rendering::anim::RUN : rendering::anim::STAND;
            }
            cr->playAnimation(mountInstance, mountAnim, true);
            cr->setInstanceRiding(riderInstance, true);
            // Without a MountMain the rider stays at the estimated height
            // above the mount's origin (warned in loadRemoteMountModel).
            if (cr->hasAttachmentPoint(mountInstance, 0)) cr->setInstanceSeat(riderInstance, mountInstance);
            cr->playAnimation(riderInstance, rendering::anim::MOUNT, true);
            remotePlayerMounts_[guid] = {.displayId = displayId, .modelId = modelId,
                                         .instanceId = mountInstance, .riderHeight = riderHeight,
                                         .seatHeight = seatHeight, .riderScale = riderScale};
            LOG_INFO("Remote player mounted: guid=0x", std::hex, guid, std::dec,
                     " displayId=", displayId, " riderHeight=", riderHeight,
                     " scale=", mountScale, " (rider ", riderScale, ")",
                     " model=", modelPath);
        }
        pendingRemotePlayerMounts_.erase(it);
        return;
    }
}

void EntitySpawner::refreshRemoteMountScale(uint64_t guid) {
    const auto mount = remotePlayerMounts_.find(guid);
    if (mount == remotePlayerMounts_.end() || !renderer_) return;
    auto* cr = renderer_->getCharacterRenderer();
    const uint32_t rider = drawnInstanceIdForGuid(guid);
    if (!cr || !rider) return;
    const float riderScale = cr->getInstanceScale(rider);
    auto& state = mount->second;
    if (riderScale == state.riderScale) return;
    // A player morphed while mounted rides at the creature's size, as the
    // original grew a player's horse and gryphon under .modify morph 21546.
    state.riderScale = riderScale;
    state.riderHeight = state.seatHeight * riderScale;
    cr->setInstanceScale(state.instanceId, rendering::remoteMountScale(
        riderScale, creatureDisplayScale(state.displayId), creatureModelScale(state.displayId)));
    LOG_INFO("Remote mount rescaled: guid=0x", std::hex, guid, std::dec, " rider scale ", riderScale);
}

void EntitySpawner::erasePendingGuidIfUnqueued(uint64_t guid) {
    for (const auto& pending : pendingCreatureSpawns_) {
        if (pending.guid == guid) return;
    }
    pendingCreatureSpawnGuids_.erase(guid);
}

void EntitySpawner::despawnCreatureFromServer(uint64_t guid) {
    // Native fades server-destroyed units out (corpses, dismissed/replaced pets).
    // The instance is handed to the renderer to fade and remove; everything here
    // forgets the guid at once, so a respawn under the same guid starts clean.
    const bool corpse = deadCreatureGuids_.count(guid) != 0;
    auto it = creatureInstances_.find(guid);
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (it != creatureInstances_.end() && characters) {
        const float duration = corpse
            ? rendering::kUnitFadeSeconds
            : rendering::kUnitDespawnFadeOutSeconds;
        characters->fadeOutAndRemove(it->second, duration);
        creatureInstances_.erase(it);  // despawnCreature must not remove it now
    }
    despawnCreature(guid);
}

void EntitySpawner::despawnCreature(uint64_t guid) {
    despawnCreatureInternal(guid, /*holdInstanceForDisplaySwap=*/false);
}

void EntitySpawner::despawnCreatureInternal(uint64_t guid, bool holdInstanceForDisplaySwap) {
    // If this guid is a PLAYER or CORPSE (active or queued), route to the
    // player despawn path so we do not leave stale queued spawns or instances.
    if (playerInstances_.count(guid) || pendingPlayerSpawnGuids_.count(guid)) {
        despawnPlayer(guid);
        return;
    }

    if (!holdInstanceForDisplaySwap)
        removeReplacedCreatureInstance(guid);

    pendingRemotePlayerMounts_.erase(guid);
    removeRemotePlayerMount(guid);
    pendingCreatureSpawnGuids_.erase(guid);
    requestedCreatureDisplayIds_.erase(guid);
    creatureActiveEmotes_.erase(guid);
    remoteCastHolds_.erase(guid);
    remoteWasAuraLocomotion_.erase(guid);
    remoteStandStates_.erase(guid);
    unitTransformAuraVisuals_.erase(guid);
    remoteIdleAnims_.erase(guid);
    creatureSpawnRetryDeadlines_.erase(guid);
    // Cleared with the rest, so the map does not grow and a creature that
    // comes back into range starts with its full allowance again.
    creatureSpawnRetryWindowsUsed_.erase(guid);
    creaturePermanentFailureGuids_.erase(guid);
    deadCreatureGuids_.erase(guid);
    dyingCreatureGuids_.erase(guid);
    displayChangedCreatureGuids_.erase(guid);

    auto it = creatureInstances_.find(guid);
    if (it == creatureInstances_.end()) return;

    if (renderer_ && renderer_->getCharacterRenderer()) {
        auto* charRenderer = renderer_->getCharacterRenderer();
        if (holdInstanceForDisplaySwap && it->second != 0 && charRenderer->hasInstance(it->second)) {
            removeReplacedCreatureInstance(guid);
            charRenderer->setInstanceReplaced(it->second, true);
            replacedCreatureInstances_[guid] = it->second;
        } else {
            charRenderer->removeInstance(it->second);
        }
    }

    creatureInstances_.erase(it);
    creatureModelIds_.erase(guid);
    creatureDisplayIds_.erase(guid);
    creatureRenderPosCache_.erase(guid);
    creatureWeaponStates_.erase(guid);
    creatureWeaponAttachments_.erase(guid);
    creatureRangedDrawn_.erase(guid);
    creatureWeaponsAttached_.erase(guid);
    creatureWeaponAttachAttempts_.erase(guid);
    clearRemoteMotionState(guid);
    creatureSwimmingState_.erase(guid);
    creatureWalkingState_.erase(guid);
    creatureFlyingState_.erase(guid);
    creatureAppliedOpacity_.erase(guid);
    creatureServerScaleBits_.erase(guid);

    LOG_DEBUG("Despawned creature: guid=0x", std::hex, guid, std::dec);
}

void EntitySpawner::applyGameObjectAnimationPolicy(uint64_t guid, uint32_t entry,
                                                   uint32_t instanceId) {
    auto* m2Renderer = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2Renderer) return;

    const game::GameObjectQueryResponseData* info =
        (gameHandler_ && entry != 0) ? gameHandler_->getCachedGameObjectInfo(entry) : nullptr;
    if (!info) {
        // The type has not arrived yet. Freeze for now - a door caught mid-swing
        // is worse than a pool of still fish - and revisit in
        // onGameObjectInfoReceived once the query response lands.
        m2Renderer->setInstanceAnimationFrozen(instanceId, true);
        if (entry != 0) gameObjectPendingAnimPolicy_[entry].push_back(instanceId);
        return;
    }

    auto hasStateOrDestroySequences = [&](uint32_t id) {
        for (uint32_t seqId : {146u, 147u, 148u, 149u, 150u}) {
            if (m2Renderer->hasAnimation(id, seqId)) return true;
        }
        return false;
    };
    const bool freeze = gameObjectPoseIsStateDriven(info->type) &&
        (gameObjectBindPoseShowsReady(info->type) || hasStateOrDestroySequences(instanceId));
    m2Renderer->setInstanceAnimationFrozen(instanceId, freeze);
    if (info->type == 16u) { // DUEL_ARBITER: Spawn once, then Stand.
        m2Renderer->setInstanceAnimation(instanceId, 145u, false);
    }
    LOG_DEBUG("GO animation policy: guid=0x", std::hex, guid, std::dec,
              " entry=", entry, " type=", info->type, " frozen=", freeze);
}

void EntitySpawner::playGameObjectStateSound(uint64_t guid, uint8_t goState) {
    auto instIt = gameObjectInstances_.find(guid);
    if (instIt == gameObjectInstances_.end()) return;
    auto sndIt = gameObjectDisplaySounds_.find(instIt->second.displayId);
    if (sndIt == gameObjectDisplaySounds_.end()) return;

    uint32_t soundId = 0;
    if (goState == 0) soundId = sndIt->second.openSoundId;
    else if (goState == 1) soundId = sndIt->second.closeSoundId;
    else if (goState == 2) soundId = sndIt->second.destroySoundId;
    if (soundId == 0 || !assetManager_ || !renderer_) return;
    auto* ac = renderer_->getAudioCoordinator();
    if (!ac || ac->getSfxVolumeScale() <= 0.0f) return;

    glm::vec3 renderPos(0.0f);
    if (!getRenderPositionForGuid(guid, renderPos)) {
        auto srvIt = serverGameObjectSpawns_.find(guid);
        if (srvIt == serverGameObjectSpawns_.end()) return;
        renderPos = core::coords::canonicalToRender(glm::vec3(srvIt->second.x, srvIt->second.y, srvIt->second.z));
    }
    audio::SoundEntryTable::instance().play3D(assetManager_, soundId, renderPos, ac->getSfxVolumeScale());
}

void EntitySpawner::playGameObjectCustomSound(uint64_t guid, uint32_t customIndex) {
    if (customIndex >= 4 || !assetManager_ || !renderer_) return;
    auto* ac = renderer_->getAudioCoordinator();
    if (!ac || ac->getSfxVolumeScale() <= 0.0f) return;

    auto instIt = gameObjectInstances_.find(guid);
    if (instIt == gameObjectInstances_.end()) return;
    auto sndIt = gameObjectDisplaySounds_.find(instIt->second.displayId);
    if (sndIt == gameObjectDisplaySounds_.end()) return;

    const uint32_t soundId = sndIt->second.customSoundIds[customIndex];
    if (soundId == 0) return;

    glm::vec3 renderPos(0.0f);
    if (!getRenderPositionForGuid(guid, renderPos)) {
        auto srvIt = serverGameObjectSpawns_.find(guid);
        if (srvIt == serverGameObjectSpawns_.end()) return;
        renderPos = core::coords::canonicalToRender(glm::vec3(srvIt->second.x, srvIt->second.y, srvIt->second.z));
    }
    audio::SoundEntryTable::instance().play3D(assetManager_, soundId, renderPos, ac->getSfxVolumeScale());
}

void EntitySpawner::applyGameObjectAnimProgress(uint64_t guid, uint8_t animProgress) {
    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) {
        gameObjectPendingAnimProgress_[guid] = animProgress;
        return;
    }
    if (it->second.isWmo) return;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2) return;
    m2->setInstanceAnimProgress(it->second.instanceId, game::normalizeGameObjectAnimProgress(animProgress));
}

void EntitySpawner::applyGameObjectArtKit(uint64_t guid, uint32_t artKitId) {
    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) {
        if (artKitId != 0) gameObjectPendingArtKit_[guid] = artKitId;
        else gameObjectPendingArtKit_.erase(guid);
        return;
    }
    auto& info = it->second;
    if (info.artKitId == artKitId) return;

    auto* m2Renderer = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (m2Renderer) {
        for (uint32_t childInst : info.artKitInstanceIds) {
            m2Renderer->removeInstance(childInst);
        }
    }
    info.artKitInstanceIds.clear();
    info.artKitId = artKitId;
    if (artKitId == 0 || !m2Renderer || !assetManager_) return;

    if (!gameObjectArtKitLoaded_) {
        gameObjectArtKitLoaded_ = true;
        if (auto dbc = assetManager_->loadDBC("GameObjectArtKit.dbc"); dbc && dbc->isLoaded()) {
            const auto* layout = pipeline::getActiveDBCLayout()
                ? pipeline::getActiveDBCLayout()->getLayout("GameObjectArtKit")
                : nullptr;
            gameObjectArtKitTable_.load(*dbc, layout);
            LOG_INFO("Loaded GameObjectArtKit.dbc: ", gameObjectArtKitTable_.size(), " art kits");
        }
    }

    const auto* entry = gameObjectArtKitTable_.lookup(artKitId);
    if (!entry) return;

    for (const auto& modelPath : entry->attachModels) {
        if (modelPath.empty()) continue;
        if (gameObjectArtKitFailedCache_.count(modelPath)) continue;

        uint32_t modelId = 0;
        if (auto cacheIt = gameObjectArtKitModelCache_.find(modelPath);
            cacheIt != gameObjectArtKitModelCache_.end()) {
            modelId = cacheIt->second;
        } else {
            auto m2Data = assetManager_->readFile(modelPath);
            if (m2Data.empty()) {
                LOG_WARNING("GameObjectArtKit ", artKitId, ": failed to read M2 ", modelPath);
                gameObjectArtKitFailedCache_.insert(modelPath);
                continue;
            }
            pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
            model.name = modelPath;
            const std::string skinPath = pipeline::skinPathForM2(modelPath);
            auto skinData = assetManager_->readFile(skinPath);
            if (!skinData.empty() && model.version >= 264) {
                pipeline::M2Loader::loadSkin(skinData, model);
            }
            if (!model.hasRenderableContent()) {
                LOG_WARNING("GameObjectArtKit ", artKitId, ": M2 has nothing to draw: ", modelPath);
                gameObjectArtKitFailedCache_.insert(modelPath);
                continue;
            }
            modelId = nextGameObjectModelId_++;
            if (!m2Renderer->loadModel(model, modelId)) {
                LOG_WARNING("GameObjectArtKit ", artKitId, ": failed to load M2 ", modelPath);
                gameObjectArtKitFailedCache_.insert(modelPath);
                continue;
            }
            m2Renderer->setModelPinned(modelId, true);
            m2Renderer->markModelAsGameObject(modelId);
            gameObjectArtKitModelCache_[modelPath] = modelId;
        }

        const uint32_t childInst = m2Renderer->createInstanceWithMatrix(
            modelId, info.modelMatrix, info.renderPos, /*allowPositionDedup=*/false);
        if (childInst != 0) {
            m2Renderer->setInstanceIsGameObject(childInst, true);
            m2Renderer->setSkipCollision(childInst, true);
            info.artKitInstanceIds.push_back(childInst);
        }
    }
    LOG_DEBUG("GameObjectArtKit: guid=0x", std::hex, guid, std::dec,
              " artKit=", artKitId, " attached=", info.artKitInstanceIds.size());
}

void EntitySpawner::applyGameObjectState(uint64_t guid, uint8_t goState) {
    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) {
        // The model is built after the create block is read, and a door that
        // is already open when it comes into view has its state in that block.
        gameObjectPendingState_[guid] = goState;
        return;
    }
    // A WMO has no animation sequences to hold a pose with.
    if (it->second.isWmo) return;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2) return;

    const uint32_t instanceId = it->second.instanceId;
    const auto appliedIt = gameObjectAppliedState_.find(guid);
    const std::optional<uint8_t> prevApplied =
        (appliedIt != gameObjectAppliedState_.end())
            ? std::optional<uint8_t>(appliedIt->second)
            : std::nullopt;
    if (!game::shouldApplyGameObjectState(prevApplied, goState)) {
        gameObjectPendingState_.erase(guid);
        return;
    }
    gameObjectAppliedState_[guid] = goState;
    gameObjectDespawningGuids_.erase(guid);
    // Canonical GOState: 0 ACTIVE (open), 1 READY (closed), 2 ACTIVE_ALTERNATIVE
    // (destroyed). The animation ids are the game's own: OPEN, CLOSE, DESTROY.
    const uint32_t anim = goState == 0 ? 148u : (goState == 2 ? 149u : 146u);
    // Straight to the end when the state arrived before the model: the swing
    // belongs to the moment a door opens, not to the moment it is first seen.
    const bool skipToEnd = gameObjectPendingState_.erase(guid) > 0;
    if (!skipToEnd) {
        playGameObjectStateSound(guid, goState);
    }

    // Whether an open pose should also stop blocking.
    //
    // An M2's collision is a static list of triangles and does not follow the
    // bones, so a door that swings open keeps its collision in the shut
    // position and the doorway stays as solid as it ever was. That is what
    // "the lift door did not open" was from the player's side: the log has
    // them blocked by UNDEADELEVATORDOOR with nothing else in the way. Only
    // for the types that are actually a way through - a chest with its lid up
    // is still a chest to walk into.
    uint32_t goType = 0xFFFFFFFFu;
    if (gameHandler_) {
        if (auto entity = gameHandler_->getEntityManager().getEntity(guid)) {
            if (entity->getType() == game::ObjectType::GAMEOBJECT) {
                const uint32_t entry =
                    std::static_pointer_cast<game::GameObject>(entity)->getEntry();
                if (const auto* info = gameHandler_->getCachedGameObjectInfo(entry)) {
                    goType = info->type;
                }
            }
        }
    }
    if (goType == 0u || goType == 35u) {   // DOOR, TRAPDOOR
        m2->setSkipCollision(instanceId, goState == 0);
        // Said for the first few, because a door that never opens and a door
        // the server never tells us to open look identical from in front of
        // it. A lift door is meant to cycle at each level; if these lines
        // never appear while the car arrives, nothing is driving them and the
        // client would have to derive it from the car's own route phase.
        static int saidDoor = 0;
        if (saidDoor < 16) {
            ++saidDoor;
            LOG_WARNING("Door state: guid=0x", std::hex, guid, std::dec,
                        " type=", goType, " state=", static_cast<int>(goState),
                        (goState == 0 ? " (open)" : " (shut)"));
        }
    }

    if (goType != 0xFFFFFFFFu && applyGameObjectDestroyPose(instanceId, goType, goState, skipToEnd))
        return;

    // A model with a state loop shows the state with it: Closed (147) for
    // READY, Opened (149) for ACTIVE, entered through Close (146) / Open (148)
    // when the state changes in view. Warpwood Pod (179526, display 391,
    // G_PulsatingPlant.m2: 147/148/149, no 146) natively stands as a closed
    // pulsing bulb (_experiments/20261117T181105Z.pair0_ghost_names_gossip,
    // crop-pod4.png); without Close, the bind pose drew its leaves spread.
    LOG_DEBUG("GO state: guid=0x", std::hex, guid, std::dec, " state=", static_cast<int>(goState),
              " closed=", m2->hasAnimation(instanceId, 147u), " opened=", m2->hasAnimation(instanceId, 149u),
              " skipToEnd=", skipToEnd);
    // GENERIC and CAMERA loop Stand in READY instead (gameObjectReadyShowsStand);
    // a type still unknown here is revisited in onGameObjectInfoReceived.
    if (goState <= 1) {
        uint32_t stateLoop = goState == 0 ? 149u : 147u;
        const bool reverseClose = (goState == 1) &&
            gameObjectCloseReversesOpen(m2->hasAnimation(instanceId, 146u),
                                          m2->hasAnimation(instanceId, 148u));
        const uint32_t transitionAnim = reverseClose ? 148u : anim;
        if (m2->hasAnimation(instanceId, stateLoop)) {
            if (goState == 1 && goType != 0xFFFFFFFFu && gameObjectReadyShowsStand(goType))
                stateLoop = m2->standSequenceId(instanceId).value();
            m2->setInstanceStateAnimation(instanceId, transitionAnim, stateLoop,
                                          !skipToEnd, reverseClose);
            return;
        }
        if (reverseClose) {
            const uint32_t readyLoop = m2->standSequenceId(instanceId).value_or(148u);
            m2->setInstanceStateAnimation(instanceId, 148u, readyLoop, !skipToEnd, true);
            return;
        }
    }
    if (m2->hasAnimation(instanceId, anim)) {
        m2->setInstanceAnimationHeld(instanceId, anim, skipToEnd);
        return;
    }
    // Without state sequences, only a stateful type shows its state through
    // the bind pose. Any other type keeps looping Stand as its animation
    // policy set it: Shattrath's Draenei HoloRunes (GENERIC, entries
    // 183318-183320, DR_Draenei_HoloRunes02/03.m2) move their spark emitter
    // bones along the floor lines in Stand; READY froze them at the line
    // starts, where the sparks piled up into static white orbs.
    // Unknown type: applyGameObjectAnimationPolicy has frozen the instance
    // and onGameObjectInfoReceived resolves it.
    if (goType != 0xFFFFFFFFu && !gameObjectPoseIsStateDriven(goType)) return;
    // Traps and chests without state sequences keep Stand running (see
    // gameObjectBindPoseShowsReady); their type froze them at spawn.
    if (goType != 0xFFFFFFFFu && !gameObjectBindPoseShowsReady(goType)) {
        m2->setInstanceAnimationFrozen(instanceId, false);
        return;
    }
    // No OPEN or CLOSE sequence of its own, but one animation that is the
    // opening: Undercity's lift doors are one bone and one sequence, id 0,
    // 3333ms. Held at its end the door stands open. Simply letting it run -
    // which is what this did - swung it open and shut on a loop forever,
    // and freezing it put it back to shut, so the door never opened at all.
    if (goState == 0) {
        if (const auto only = m2->soleSequenceId(instanceId)) {
            m2->setInstanceAnimationHeld(instanceId, *only, skipToEnd);
            return;
        }
    }
    // The closed pose is the bind pose.
    m2->setInstanceAnimationFrozen(instanceId, goState != 0);
}

bool EntitySpawner::applyGameObjectDestroyPose(uint32_t instanceId, uint32_t goType,
                                               uint8_t goState, bool skipToEnd) {
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2 || !gameObjectActiveShowsDestroy(goType, m2->hasAnimation(instanceId, 148u),
                                             m2->hasAnimation(instanceId, 149u),
                                             m2->hasAnimation(instanceId, 150u)))
        return false;
    if (goState == 0) {
        m2->setInstanceAnimationHeld(instanceId, 150u, skipToEnd);
    } else {
        // Lit again: the original's flames grow back from the brazier.
        m2->playInstanceStand(instanceId);
    }
    LOG_DEBUG("GO destroy pose: instance=", instanceId, " type=", goType,
              " state=", static_cast<int>(goState), " skipToEnd=", skipToEnd);
    return true;
}

void EntitySpawner::onGameObjectInfoReceived(uint32_t entry) {
    if (const auto* info = gameHandler_ ? gameHandler_->getCachedGameObjectInfo(entry) : nullptr) {
        if (info->type == 31u) {
            applyDungeonDifficulty();
        }
        std::vector<uint64_t> markersToDespawn;
        for (const auto& [guid, spawn] : serverGameObjectSpawns_) {
            if (spawn.entry != entry || !gameObjectInstances_.count(guid)) continue;
            uint32_t goFlags = 0u;
            if (const auto ent = gameHandler_->getEntityManager().getEntity(guid)) {
                const uint16_t flagsIdx = game::fieldIndex(game::UF::GAMEOBJECT_FLAGS);
                if (flagsIdx != 0xFFFFu) goFlags = ent->getField(flagsIdx);
            }
            const std::string modelPath = getGameObjectModelPathForDisplayId(spawn.displayId);
            if (game::isHiddenDesignerMarkerGameObject(info->type, goFlags, modelPath)) {
                markersToDespawn.push_back(guid);
            }
        }
        for (uint64_t guid : markersToDespawn) {
            despawnGameObject(guid);
            LOG_INFO("GO designer marker removed after query: guid=0x", std::hex, guid, std::dec,
                     " entry=", entry, " type=", info->type);
        }
    }
    // A door's open state can arrive before its query response (BRS
    // portcullises: state 0 at 22:01:01.8, type at 22:01:02.7), when
    // applyGameObjectState could not yet tell it was a door and left its
    // collision shut. Apply the door rule now to those already in view.
    if (auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr; m2 && gameHandler_) {
        const auto* doorInfo = gameHandler_->getCachedGameObjectInfo(entry);
        if (doorInfo && (doorInfo->type == 0u || doorInfo->type == 35u)) {
            for (const auto& [guid, state] : gameObjectAppliedState_) {
                auto inst = gameObjectInstances_.find(guid);
                if (inst == gameObjectInstances_.end() || inst->second.isWmo) continue;
                auto entity = gameHandler_->getEntityManager().getEntity(guid);
                if (!entity || entity->getType() != game::ObjectType::GAMEOBJECT) continue;
                if (std::static_pointer_cast<game::GameObject>(entity)->getEntry() != entry) continue;
                m2->setSkipCollision(inst->second.instanceId, state == 0);
                LOG_INFO("Door collision after query: guid=0x", std::hex, guid, std::dec,
                         " entry=", entry, " state=", static_cast<int>(state));
            }
        }
    }
    // A used brazier's ACTIVE can likewise arrive before its type.
    if (const auto* info = gameHandler_ ? gameHandler_->getCachedGameObjectInfo(entry) : nullptr) {
        for (const auto& [guid, state] : gameObjectAppliedState_) {
            auto inst = gameObjectInstances_.find(guid);
            if (inst == gameObjectInstances_.end() || inst->second.isWmo) continue;
            auto entity = gameHandler_->getEntityManager().getEntity(guid);
            if (!entity || entity->getType() != game::ObjectType::GAMEOBJECT) continue;
            if (std::static_pointer_cast<game::GameObject>(entity)->getEntry() != entry) continue;
            const uint32_t instanceId = inst->second.instanceId;
            applyGameObjectDestroyPose(instanceId, info->type, state, true);
            // READY looped Closed while the type was unknown.
            auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
            if (m2 && state == 1 && gameObjectReadyShowsStand(info->type) &&
                m2->hasAnimation(instanceId, 147u)) {
                m2->setInstanceStateAnimation(instanceId, 146u,
                                              m2->standSequenceId(instanceId).value(), false);
                LOG_DEBUG("GO READY shows Stand after query: guid=0x", std::hex, guid, std::dec,
                          " type=", info->type);
            }
        }
    }
    auto it = gameObjectPendingAnimPolicy_.find(entry);
    if (it == gameObjectPendingAnimPolicy_.end()) return;
    auto* m2Renderer = renderer_ ? renderer_->getM2Renderer() : nullptr;
    const game::GameObjectQueryResponseData* info =
        (gameHandler_ && m2Renderer) ? gameHandler_->getCachedGameObjectInfo(entry) : nullptr;
    if (info && !gameObjectPoseIsStateDriven(info->type)) {
        for (uint32_t instanceId : it->second) {
            // No-op for instances that despawned while the query was in flight.
            m2Renderer->setInstanceAnimationFrozen(instanceId, false);
            if (info->type == 16u) {
                m2Renderer->setInstanceAnimation(instanceId, 145u, false);
            }
        }
        LOG_DEBUG("GO animation policy resolved: entry=", entry,
                  " type=", info->type, " unfroze ", it->second.size(), " instance(s)");
    } else if (info && !gameObjectBindPoseShowsReady(info->type)) {
        // A stateful object whose state arrived before its type: one without
        // state or destroy sequences was frozen at its bind pose by
        // applyGameObjectState. Those with them already play their state or
        // destroy pose and keep it.
        for (uint32_t instanceId : it->second) {
            bool stateSequences = false;
            for (uint32_t id : {146u, 147u, 148u, 149u, 150u})
                stateSequences = stateSequences || m2Renderer->hasAnimation(instanceId, id);
            if (!stateSequences) m2Renderer->setInstanceAnimationFrozen(instanceId, false);
        }
        LOG_DEBUG("GO animation policy resolved: entry=", entry, " type=", info->type,
                  " keeps Stand running without state sequences");
    }
    gameObjectPendingAnimPolicy_.erase(it);
}

void EntitySpawner::playGameObjectDespawnAnim(uint64_t guid) {
    auto it = gameObjectInstances_.find(guid);
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    const bool hasDespawn = (it != gameObjectInstances_.end() && !it->second.isWmo && m2 &&
                             m2->hasAnimation(it->second.instanceId, rendering::anim::DESPAWN));
    if (it != gameObjectInstances_.end() &&
        game::resolveGameObjectDespawnAnim(it->second.isWmo, hasDespawn) ==
            game::GameObjectDespawnAnimAction::PLAY_DESPAWN_ANIM) {
        const uint32_t instanceId = it->second.instanceId;
        m2->setInstanceAnimationFrozen(instanceId, false);
        m2->setInstanceAnimationHeld(instanceId, rendering::anim::DESPAWN, /*skipToEnd=*/false);
        gameObjectDespawningGuids_.insert(guid);
        LOG_DEBUG("Playing GO despawn animation (157): guid=0x", std::hex, guid, std::dec,
                  " instance=", instanceId);
        return;
    }
    // Never despawn or fade out on SMSG_GAMEOBJECT_DESPAWN_ANIM: CMaNGOS
    // GameObject::Update (GO_JUST_DEACTIVATED) sends 0x215 on static DB doors
    // and goobers (e.g. Scholomance Kirtonos gate 175570) before resetting
    // GAMEOBJECT_STATE = READY (1) without removing the object.
    LOG_DEBUG("Ignoring SMSG_GAMEOBJECT_DESPAWN_ANIM (no DESPAWN sequence 157): guid=0x",
              std::hex, guid, std::dec);
}

void EntitySpawner::despawnGameObjectFromServer(uint64_t guid) {
    serverGameObjectSpawns_.erase(guid);
    const bool waitForDespawnAnim = gameObjectDespawningGuids_.erase(guid) != 0;
    float startAlpha = 1.0f;
    for (auto fit = fadingInGameObjects_.begin(); fit != fadingInGameObjects_.end(); ++fit) {
        if (fit->guid == guid) {
            startAlpha = fit->currentAlpha;
            fadingInGameObjects_.erase(fit);
            break;
        }
    }
    auto it = gameObjectInstances_.find(guid);
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (it != gameObjectInstances_.end() && !it->second.isWmo && m2 &&
        !(gameHandler_ && gameHandler_->isTransportGuid(guid))) {
        if (waitForDespawnAnim && startAlpha < 1.0f) {
            startAlpha = 1.0f;
            m2->setInstanceFade(it->second.instanceId, 1.0f);
        }
        fadingGameObjects_.push_back({it->second.instanceId, std::chrono::steady_clock::now(),
                                      startAlpha, waitForDespawnAnim});
        gameObjectInstances_.erase(it);  // despawnGameObject must not remove it now
        LOG_DEBUG("Fading out gameobject: guid=0x", std::hex, guid, std::dec,
                  " startAlpha=", startAlpha, " waitForDespawnAnim=", waitForDespawnAnim);
    }
    despawnGameObject(guid);
}

float EntitySpawner::getGameObjectFade(uint64_t guid) const {
    for (const auto& fadingIn : fadingInGameObjects_) {
        if (fadingIn.guid == guid) return fadingIn.currentAlpha;
    }
    return gameObjectInstances_.contains(guid) ? 1.0f : 0.0f;
}

void EntitySpawner::processFadingGameObjects() {
    if (fadingGameObjects_.empty() && fadingInGameObjects_.empty()) return;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    assert(m2 && "fading game objects without an M2 renderer");
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(fadingInGameObjects_, [&](FadingInGameObject& fadingIn) {
        const float elapsed = std::chrono::duration<float>(now - fadingIn.start).count();
        const float alpha = rendering::gameObjectFadeInOpacity(1.0f, elapsed, rendering::kGameObjectFadeInSeconds);
        fadingIn.currentAlpha = alpha;
        m2->setInstanceFade(fadingIn.instanceId, alpha);
        return alpha >= 1.0f;
    });
    std::erase_if(fadingGameObjects_, [&](FadingGameObject& fading) {
        if (fading.waitForAnimationEnd) {
            if (!m2->isInstanceHeldAtEnd(fading.instanceId)) {
                return false;
            }
            fading.waitForAnimationEnd = false;
            fading.start = now;
        }
        const float elapsed = std::chrono::duration<float>(now - fading.start).count();
        const float alpha = rendering::fadeOutOpacity(fading.startAlpha, elapsed, rendering::kGameObjectFadeSeconds);
        if (alpha <= 0.0f) {
            m2->removeInstance(fading.instanceId);
            return true;
        }
        m2->setInstanceFade(fading.instanceId, alpha);
        return false;
    });
}

void EntitySpawner::removeFadingGameObjects() {
    if (auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr)
        for (const auto& fading : fadingGameObjects_) m2->removeInstance(fading.instanceId);
    fadingGameObjects_.clear();
    fadingInGameObjects_.clear();
    gameObjectDespawningGuids_.clear();
}

void EntitySpawner::despawnGameObject(uint64_t guid) {
    gameObjectAppliedState_.erase(guid);
    gameObjectPendingAnimProgress_.erase(guid);
    gameObjectPendingArtKit_.erase(guid);
    gameObjectDespawningGuids_.erase(guid);
    std::erase_if(fadingInGameObjects_, [guid](const FadingInGameObject& f) { return f.guid == guid; });
    pendingTransportDoodadBatches_.erase(
        std::remove_if(pendingTransportDoodadBatches_.begin(), pendingTransportDoodadBatches_.end(),
                       [guid](const PendingTransportDoodadBatch& b) { return b.guid == guid; }),
        pendingTransportDoodadBatches_.end());

    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) return;

    if (gameHandler_ && gameHandler_->isTransportGuid(guid)) {
        if (auto* transportManager = gameHandler_->getTransportManager()) {
            if (auto* transport = transportManager->getTransport(guid)) {
                const bool isDeeprunTram =
                    game::TransportManager::isDeeprunTramTransport(*transport);
                if (transport->isM2 && isDeeprunTram && game::isPreWotlk()) {
                    LOG_DEBUG("Keeping Deeprun tram render instance through server despawn: guid=0x",
                                std::hex, guid, std::dec,
                                " entry=", transport->entry,
                                " displayId=", transport->displayId,
                                " pathId=", transport->pathId,
                                " instanceId=", it->second.instanceId);
                    return;
                }
            }
        }
    }

    if (renderer_) {
        if (auto* m2Renderer = renderer_->getM2Renderer()) {
            for (uint32_t childInst : it->second.artKitInstanceIds) {
                m2Renderer->removeInstance(childInst);
            }
        }
        if (it->second.isWmo) {
            if (auto* wmoRenderer = renderer_->getWMORenderer()) {
                wmoRenderer->removeInstance(it->second.instanceId);
            }
        } else {
            if (auto* m2Renderer = renderer_->getM2Renderer()) {
                m2Renderer->removeInstance(it->second.instanceId);
            }
        }
    }

    gameObjectInstances_.erase(it);

    LOG_DEBUG("Despawned gameobject: guid=0x", std::hex, guid, std::dec);
}

uint32_t EntitySpawner::equippedItemVisual(uint32_t displayId, uint32_t permanentEnchant,
                                           uint32_t temporaryEnchant) {
    // The original's precedence, pair 1 (_experiments/20261117T194000Z.weapon_glow,
    // frames/kopesh_oil2, perm2, perm4): Crystalline Kopesh keeps its display's
    // YellowFlame (visual 129) under Mongoose and under Frost Oil; a Warglaive
    // with Mongoose shows Mongoose under a Frost Oil applied after it; one with
    // Frost Oil alone shows the oil's BlueFlame.
    auto displayDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    assert(displayDbc && displayDbc->isLoaded());
    const auto* displayLayout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
    assert(displayLayout);
    const uint32_t visualField = displayLayout->field("ItemVisual");
    if (displayId != 0 && visualField != 0xFFFFFFFF) {
        const int32_t row = displayDbc->findRecordById(displayId);
        if (row >= 0) {
            const uint32_t visual = displayDbc->getUInt32(static_cast<uint32_t>(row), visualField);
            if (visual != 0) return visual;
        }
    }
    if (permanentEnchant == 0 && temporaryEnchant == 0) return 0;
    auto sieDbc = assetManager_->loadDBC("SpellItemEnchantment.dbc");
    assert(sieDbc && sieDbc->isLoaded());
    const auto* sieLayout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
    if (const uint32_t visual = pipeline::enchantItemVisualId(permanentEnchant, sieDbc.get(), sieLayout))
        return visual;
    return pipeline::enchantItemVisualId(temporaryEnchant, sieDbc.get(), sieLayout);
}

void EntitySpawner::attachItemVisual(uint32_t instanceId, uint32_t attachmentId,
                                     int8_t heldSheathState, uint32_t itemVisualId) {
    auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    assert(charRenderer);
    charRenderer->detachWeaponEffects(instanceId, attachmentId, heldSheathState);
    if (itemVisualId == 0) return;

    auto visualsDbc = assetManager_->loadDBC("ItemVisuals.dbc");
    auto effectsDbc = assetManager_->loadDBC("ItemVisualEffects.dbc");
    assert(visualsDbc && visualsDbc->isLoaded() && effectsDbc && effectsDbc->isLoaded());
    const auto effectModels = pipeline::resolveItemVisualModels(itemVisualId, visualsDbc.get(),
                                                                effectsDbc.get());
    for (uint32_t visualSlot = 0; visualSlot < effectModels.size(); ++visualSlot) {
        const std::string& modelName = effectModels[visualSlot];
        if (modelName.empty()) continue;
        // The table names .mdx; the shipped files are .m2.
        const size_t dot = modelName.rfind('.');
        const std::string m2Path = (dot != std::string::npos ? modelName.substr(0, dot) : modelName) + ".m2";
        // Effect models are mostly emitters with no mesh, which
        // loadWeaponM2 reports as invalid.
        pipeline::M2Model effectModel;
        if (!assetManager_->fileExists(m2Path) ||
            (!loadWeaponM2(m2Path, effectModel) && !rendering::hasEffectEmitters(effectModel))) {
            LOG_ERROR("Item visual ", itemVisualId, ": cannot load ", m2Path);
            continue;
        }
        if (charRenderer->attachWeaponEffect(instanceId, attachmentId, heldSheathState, visualSlot,
                                             effectModel, nextWeaponModelId_++)) {
            LOG_INFO("Item visual ", itemVisualId, ": ", m2Path, " on instance ", instanceId,
                     " weapon at ", attachmentId, ", its attachment ", visualSlot);
        } else {
            LOG_INFO("Item visual ", itemVisualId, ": weapon at ", attachmentId, " on instance ",
                     instanceId, " has no attachment ", visualSlot, "; ", m2Path, " not drawn");
        }
    }
}

bool EntitySpawner::loadWeaponM2(const std::string& m2Path, pipeline::M2Model& outModel) {
    // pipeline/m2_asset_loader.hpp. This copy did not name the model after its
    // path, so a weapon loaded here was a model nothing downstream could
    // identify.
    return pipeline::loadM2WithSkin(*assetManager_, m2Path, outModel);
}


} // namespace core
} // namespace wowee
