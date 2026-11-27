#include "rendering/terrain_vertex.hpp"
#include "rendering/terrain_mcly.hpp"
#include "rendering/terrain_view_distance.hpp"
#include "rendering/terrain_wdl.hpp"
#include "rendering/shadow_params.hpp"
#include "rendering/terrain_renderer.hpp"
#include "rendering/rt_scene.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_buffer.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/frustum.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/adt_mcsh.hpp"
#include "pipeline/blp_loader.hpp"
#include "game/game_utils.hpp"
#include "core/logger.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <cstdlib>
#include <unordered_set>
#include <limits>
#include <cstring>

namespace wowee {
namespace rendering {

// Matches set 1 binding 7 in terrain.frag.glsl
struct alignas(16) TerrainParamsUBO {
    int32_t layerCount;
    int32_t hasLayer1;
    int32_t hasLayer2;
    int32_t hasLayer3;
    int32_t bigAlpha;
    int32_t isHorizonMesh = 0;
    int32_t _pad1 = 0;
    int32_t _pad2 = 0;
    glm::vec4 layerUvVel01{0.0f};    // xy = layer 0 UV vel, zw = layer 1 UV vel
    glm::vec4 layerUvVel23{0.0f};    // xy = layer 2 UV vel, zw = layer 3 UV vel
    glm::vec4 layerOverbright{0.0f}; // x..w = 1.0 if layer 0..3 has MCLY 0x80
    glm::vec4 layerSpecMask{0.0f};   // x..w = 1.0 if layer 0..3 loaded *_s.blp gloss alpha
};
static_assert(sizeof(TerrainParamsUBO) == 96);

struct alignas(16) TerrainPushConstants {
    glm::mat4 model{1.0f};
    glm::vec4 horizonParams{0.0f}; // x = 1 for WDL horizon pass, y = farclip, z = horizonFarClip
};
static_assert(sizeof(TerrainPushConstants) == 80);

TerrainRenderer::TerrainRenderer() = default;

TerrainRenderer::~TerrainRenderer() {
    shutdown();
}

/// Builds the fill pipeline and its wireframe derivative from a loaded shader
/// pair.
///
/// initialize() and recreatePipelines() both need exactly these two in exactly
/// these states, and each described both for itself. Answers whether the fill
/// pipeline built; the wireframe is a debug view, so its absence is a warning
/// rather than a failure. Destroying the shader modules is left to the caller,
/// which loaded them.
bool TerrainRenderer::buildMainPassPipelines(VkDevice device,
                                             wowee::rendering::VkShaderModule& vertShader,
                                             wowee::rendering::VkShaderModule& fragShader) {
    VkVertexInputBindingDescription vertexBinding{};
    vertexBinding = perVertexBinding(sizeof(pipeline::TerrainVertex));
    const std::vector<VkVertexInputAttributeDescription> vertexAttribs =
        toVkAttributes(kTerrainVertexAttributes);

    // --- Build fill pipeline (base for derivatives - shared state optimization) ---
    VkRenderPass mainPass = vkCtx->getImGuiRenderPass();

    pipeline = PipelineBuilder()
        .setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                    fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({ vertexBinding }, vertexAttribs)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        // Terrain is one-sided: from below it is not drawn and the sky shows
        // through (native, Kalecgos's Spectral Realm 128 yards under the
        // Sunwell Plateau terrain).
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_BACK_BIT)
        .setDepthTest(true, true, VK_COMPARE_OP_LESS_OR_EQUAL)
        .setColorBlendAttachment(PipelineBuilder::blendDisabled())
        .setMultisample(vkCtx->getMsaaSamples())
        .setLayout(pipelineLayout)
        .setRenderPass(mainPass)
        .setDynamicStates(viewportAndScissorDynamic())
        .setFlags(VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT)
        .build(device, vkCtx->getPipelineCache());

    if (!pipeline) {
        LOG_ERROR("TerrainRenderer: failed to create fill pipeline");
        return false;
    }

    // --- Build wireframe pipeline (derivative of fill) ---
    // VK_POLYGON_MODE_LINE needs fillModeNonSolid, which plenty of mobile GPUs
    // do not have. Asking anyway is a validation error and a null pipeline;
    // drawing falls back to the filled one either way.
    if (!vkCtx->isWireframeSupported()) {
        LOG_WARNING("TerrainRenderer: wireframe views need fillModeNonSolid, "
                    "which this device does not support");
        return true;
    }

    wireframePipeline = PipelineBuilder()
        .setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                    fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({ vertexBinding }, vertexAttribs)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_LINE, VK_CULL_MODE_NONE)
        .setDepthTest(true, true, VK_COMPARE_OP_LESS_OR_EQUAL)
        .setColorBlendAttachment(PipelineBuilder::blendDisabled())
        .setMultisample(vkCtx->getMsaaSamples())
        .setLayout(pipelineLayout)
        .setRenderPass(mainPass)
        .setDynamicStates(viewportAndScissorDynamic())
        .setFlags(VK_PIPELINE_CREATE_DERIVATIVE_BIT)
        .setBasePipeline(pipeline)
        .build(device, vkCtx->getPipelineCache());

    if (!wireframePipeline) {
        LOG_WARNING("TerrainRenderer: wireframe pipeline not available");
    }

    return true;
}

bool TerrainRenderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                                  pipeline::AssetManager* assets) {
    vkCtx = ctx;
    assetManager = assets;

    if (!vkCtx || !assetManager) {
        LOG_ERROR("TerrainRenderer: null context or asset manager");
        return false;
    }

    LOG_INFO("Initializing terrain renderer (Vulkan)");
    VkDevice device = vkCtx->getDevice();

    // --- Create material descriptor set layout (set 1) ---
    // bindings 0-6: combined image samplers (base + 3 layer + 3 alpha)
    // binding 7: uniform buffer (TerrainParams)
    // binding 8: combined image sampler (MCSH 64x64 baked shadow map)
    std::vector<VkDescriptorSetLayoutBinding> materialBindings(9);
    for (uint32_t i = 0; i < 7; i++) {
        materialBindings[i] = {};
        materialBindings[i].binding = i;
        materialBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        materialBindings[i].descriptorCount = 1;
        materialBindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    materialBindings[7] = {};
    materialBindings[7].binding = 7;
    materialBindings[7].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    materialBindings[7].descriptorCount = 1;
    materialBindings[7].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    materialBindings[8] = {};
    materialBindings[8].binding = 8;
    materialBindings[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    materialBindings[8].descriptorCount = 1;
    materialBindings[8].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    materialSetLayout = createDescriptorSetLayout(device, materialBindings);
    if (!materialSetLayout) {
        LOG_ERROR("TerrainRenderer: failed to create material set layout");
        return false;
    }

    // Material descriptor pools are created as chunks need them
    // (allocateMaterialSet).

    // --- Create pipeline layout ---
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(TerrainPushConstants);

    std::vector<VkDescriptorSetLayout> setLayouts = { perFrameLayout, materialSetLayout };
    pipelineLayout = createPipelineLayout(device, setLayouts, { pushRange });
    if (!pipelineLayout) {
        LOG_ERROR("TerrainRenderer: failed to create pipeline layout");
        return false;
    }

    // --- Load shaders ---
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/terrain.vert.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load vertex shader");
        return false;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/terrain.frag.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load fragment shader");
        return false;
    }

    // --- Vertex input ---
    if (!buildMainPassPipelines(device, vertShader, fragShader)) {
        vertShader.destroy();
        fragShader.destroy();
        return false;
    }

    vertShader.destroy();
    fragShader.destroy();

    // --- Create fallback textures ---
    whiteTexture = std::make_unique<VkTexture>();
    uint8_t whitePixel[4] = {255, 255, 255, 255};
    whiteTexture->upload(*vkCtx, whitePixel, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
    whiteTexture->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                 VK_SAMPLER_ADDRESS_MODE_REPEAT);

    opaqueAlphaTexture = std::make_unique<VkTexture>();
    uint8_t opaqueAlpha = 255;
    opaqueAlphaTexture->upload(*vkCtx, &opaqueAlpha, 1, 1, VK_FORMAT_R8_UNORM, false);
    opaqueAlphaTexture->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);

    unshadowedTexture = std::make_unique<VkTexture>();
    uint8_t unshadowedVal = 0;
    unshadowedTexture->upload(*vkCtx, &unshadowedVal, 1, 1, VK_FORMAT_R8_UNORM, false);
    unshadowedTexture->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    tilesetCache_.setBudgetBytes(
        envSizeMBOrDefault("WOWEE_TERRAIN_TEX_CACHE_MB", 4096) * 1024ull * 1024ull);
    LOG_INFO("Terrain texture cache budget: ", tilesetCache_.budgetBytes() / (1024 * 1024), " MB");

    // Allocate mega vertex/index buffers and indirect draw buffer.
    // All terrain chunks share these buffers, eliminating per-chunk VB/IB rebinds.
    {
        VmaAllocator allocator = vkCtx->getAllocator();

        // Mega vertex buffer (host-visible for direct write during chunk upload)
        VkBufferCreateInfo vbCI{};
        vbCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        vbCI.size = static_cast<VkDeviceSize>(MEGA_VB_MAX_VERTS) * sizeof(pipeline::TerrainVertex);
        vbCI.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        VmaAllocationCreateInfo vbAllocCI{};
        vbAllocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        vbAllocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo vbInfo{};
        if (vmaCreateBuffer(allocator, &vbCI, &vbAllocCI,
                &megaVB_, &megaVBAlloc_, &vbInfo) == VK_SUCCESS) {
            megaVBMapped_ = vbInfo.pMappedData;
        } else {
            LOG_WARNING("TerrainRenderer: mega VB allocation failed, per-chunk fallback");
        }

        // Mega index buffer
        VkBufferCreateInfo ibCI{};
        ibCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ibCI.size = static_cast<VkDeviceSize>(MEGA_IB_MAX_INDICES) * sizeof(uint32_t);
        ibCI.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        VmaAllocationCreateInfo ibAllocCI{};
        ibAllocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        ibAllocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo ibInfo{};
        if (vmaCreateBuffer(allocator, &ibCI, &ibAllocCI,
                &megaIB_, &megaIBAlloc_, &ibInfo) == VK_SUCCESS) {
            megaIBMapped_ = ibInfo.pMappedData;
        } else {
            LOG_WARNING("TerrainRenderer: mega IB allocation failed, per-chunk fallback");
        }

        // Indirect draw command buffer
        VkBufferCreateInfo indCI{};
        indCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        indCI.size = MAX_INDIRECT_DRAWS * sizeof(VkDrawIndexedIndirectCommand);
        indCI.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
        VmaAllocationCreateInfo indAllocCI{};
        indAllocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        indAllocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo indInfo{};
        if (vmaCreateBuffer(allocator, &indCI, &indAllocCI,
                &indirectBuffer_, &indirectAlloc_, &indInfo) == VK_SUCCESS) {
        } else {
            LOG_WARNING("TerrainRenderer: indirect buffer allocation failed");
        }

        LOG_INFO("Terrain mega buffers: VB=", vbCI.size / (1024*1024), "MB IB=",
                 ibCI.size / (1024*1024), "MB indirect=",
                 indCI.size / 1024, "KB");
    }

    LOG_INFO("Terrain renderer initialized (Vulkan)");
    return true;
}

void TerrainRenderer::recreatePipelines() {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();

    // Destroy old pipelines (keep layouts)
    destroy(device, pipeline);
    destroy(device, wireframePipeline);

    // Load shaders
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/terrain.vert.spv")) {
        LOG_ERROR("TerrainRenderer::recreatePipelines: failed to load vertex shader");
        return;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/terrain.frag.spv")) {
        LOG_ERROR("TerrainRenderer::recreatePipelines: failed to load fragment shader");
        vertShader.destroy();
        return;
    }

    buildMainPassPipelines(device, vertShader, fragShader);

    vertShader.destroy();
    fragShader.destroy();
}

void TerrainRenderer::shutdown() {
    LOG_INFO("Shutting down terrain renderer");

    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();

    vkDeviceWaitIdle(device);

    clear();
    // clear() defers chunk destruction, and no further frames will run to drain
    // the queue - so run it now, while the descriptor pools those lambdas free
    // sets from are still alive. Without this every resident chunk's vertex and
    // index buffers outlived the device: twenty thousand of each.
    vkCtx->flushDeferredCleanup();

    tilesetCache_.drain([&](TerrainTilesetTexture& tileset) {
        if (tileset.texture) tileset.texture->destroy(device, allocator);
    });
    loggedTextureLoadFails_.clear();

    if (whiteTexture) { whiteTexture->destroy(device, allocator); whiteTexture.reset(); }
    if (opaqueAlphaTexture) { opaqueAlphaTexture->destroy(device, allocator); opaqueAlphaTexture.reset(); }
    if (unshadowedTexture) { unshadowedTexture->destroy(device, allocator); unshadowedTexture.reset(); }

    destroy(device, pipeline);
    destroy(device, wireframePipeline);
    destroy(device, pipelineLayout);
    materialPools_.destroyAll([&](VkDescriptorPool pool) { destroy(device, pool); });
    destroy(device, materialSetLayout);

    // Shadow pipeline cleanup
    destroy(device, shadowPipeline_);
    destroy(device, shadowPipelineLayout_);
    destroyShadowParamsSet(device, allocator, shadowParams_);

    // Destroy mega buffers and indirect draw buffer
    if (megaVB_) { vmaDestroyBuffer(allocator, megaVB_, megaVBAlloc_); megaVB_ = VK_NULL_HANDLE; megaVBAlloc_ = VK_NULL_HANDLE; megaVBMapped_ = nullptr; }
    if (megaIB_) { vmaDestroyBuffer(allocator, megaIB_, megaIBAlloc_); megaIB_ = VK_NULL_HANDLE; megaIBAlloc_ = VK_NULL_HANDLE; megaIBMapped_ = nullptr; }
    if (indirectBuffer_) { vmaDestroyBuffer(allocator, indirectBuffer_, indirectAlloc_); indirectBuffer_ = VK_NULL_HANDLE; indirectAlloc_ = VK_NULL_HANDLE; }
    megaVBUsed_ = 0;
    megaIBUsed_ = 0;

    vkCtx = nullptr;
}

bool TerrainRenderer::loadTerrain(const pipeline::TerrainMesh& mesh,
                                   const std::vector<std::string>& texturePaths,
                                   int tileX, int tileY) {
    if (mesh.validChunkCount == 0) {
        LOG_WARNING("loadTerrain[", tileX, ",", tileY, "]: mesh has 0 valid chunks (", texturePaths.size(), " textures)");
        return false;
    }
    LOG_DEBUG("Loading terrain mesh: ", mesh.validChunkCount, " chunks");

    vkCtx->beginUploadBatch();

    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            const auto& chunk = mesh.getChunk(x, y);
            if (!chunk.isValid()) continue;

            TerrainChunkGPU gpuChunk = uploadChunk(chunk);
            if (!gpuChunk.isValid()) {
                LOG_WARNING("Failed to upload chunk [", x, ",", y, "]");
                continue;
            }

            calculateBoundingSphere(gpuChunk, chunk);

            // Load textures for this chunk
            bindChunkTextures(gpuChunk, chunk, texturePaths, tileX, tileY, x, y);

            gpuChunk.tileX = tileX;
            gpuChunk.tileY = tileY;

            // Create per-chunk params UBO
            // A failed allocation here is pressure rather than corruption, but
            // this path has no way to come back for the chunk, so it skips it.
            if (!createChunkParamsUBO(gpuChunk)) {
                LOG_WARNING("Terrain chunk UBO allocation failed - skipping chunk");
                destroyChunkGPU(gpuChunk);
                continue;
            }

            if (!allocateMaterialSet(gpuChunk)) {
                destroyChunkGPU(gpuChunk);
                continue;
            }
            if (!writeMaterialDescriptors(gpuChunk.materialSet, gpuChunk)) {
                destroyChunkGPU(gpuChunk);
                continue;
            }

            registerRtChunk(gpuChunk, chunk);
            chunks.push_back(std::move(gpuChunk));
        }
    }

    vkCtx->endUploadBatch();

    LOG_DEBUG("Loaded ", chunks.size(), " terrain chunks to GPU");
    return !chunks.empty();
}

bool TerrainRenderer::loadTerrainIncremental(const pipeline::TerrainMesh& mesh,
                                              const std::vector<std::string>& texturePaths,
                                              int tileX, int tileY,
                                              int& chunkIndex, int maxChunksPerCall) {
    // Batch all GPU uploads (VBs, IBs, textures) into a single command buffer
    // submission with one fence wait, instead of one per buffer/texture.
    vkCtx->beginUploadBatch();

    int uploaded = 0;
    while (chunkIndex < 256 && uploaded < maxChunksPerCall) {
        int cy = chunkIndex / 16;
        int cx = chunkIndex % 16;
        chunkIndex++;

        const auto& chunk = mesh.getChunk(cx, cy);
        if (!chunk.isValid()) continue;

        TerrainChunkGPU gpuChunk = uploadChunk(chunk);
        if (!gpuChunk.isValid()) continue;

        calculateBoundingSphere(gpuChunk, chunk);

        bindChunkTextures(gpuChunk, chunk, texturePaths, tileX, tileY, cx, cy);

        gpuChunk.tileX = tileX;
        gpuChunk.tileY = tileY;

        if (!createChunkParamsUBO(gpuChunk)) {
            LOG_WARNING("Terrain[", tileX, ",", tileY, "] chunk UBO allocation failed"
                        " - retrying next frame");
            destroyChunkGPU(gpuChunk);
            chunkIndex--;
            break;
        }

        if (!allocateMaterialSet(gpuChunk)) {
            destroyChunkGPU(gpuChunk);
            // Give the chunk back rather than dropping it. Both failures above
            // are pressure, not corruption: the descriptor pool is shared by
            // every resident tile and its sets come back only through
            // deferAfterAllFrameFences, so a tile arriving while an unloaded
            // one is still in flight can find the pool momentarily full. A
            // dropped chunk was never retried - the tile counted as loaded
            // with a hole in it, and the hole stayed for the rest of the
            // session. Stepping the index back and leaving means the caller
            // sees "not finished" and comes back once the frees have landed.
            chunkIndex--;
            break;
        }
        if (!writeMaterialDescriptors(gpuChunk.materialSet, gpuChunk)) {
            // Not the retry above: that one is descriptor-pool pressure, which
            // passes. This is the fallback textures being unsampleable, which
            // does not, so the chunk is dropped rather than asked for again.
            destroyChunkGPU(gpuChunk);
            continue;
        }

        registerRtChunk(gpuChunk, chunk);
        chunks.push_back(std::move(gpuChunk));
        uploaded++;
    }

    vkCtx->endUploadBatch();

    return chunkIndex >= 256;
}

void TerrainRenderer::bindChunkTextures(TerrainChunkGPU& gpuChunk,
                                        const pipeline::ChunkMesh& chunk,
                                        const std::vector<std::string>& texturePaths,
                                        int tileX, int tileY, int chunkX, int chunkY) {
    gpuChunk.shadowTexture = unshadowedTexture.get();
    if (chunk.hasShadowMap) {
        if (auto map = createShadowTexture(chunk.shadowMap)) {
            gpuChunk.shadowTexture = map.get();
            gpuChunk.ownedShadowMap = std::move(map);
            ++liveChunkMaps_;
        }
    }

    if (chunk.layers.empty()) {
        gpuChunk.baseTexture = whiteTexture.get();
        return;
    }

    // Layer `slot`'s tileset texture, pinned for this chunk the moment the
    // cache hands it over: loading the next layer may have to evict, and
    // only a pin keeps what this chunk already holds out of that.
    auto bindTileset = [&](size_t slot) -> VkTexture* {
        const uint32_t textureId = chunk.layers[slot].textureId;
        gpuChunk.layerFlags[slot] = chunk.layers[slot].flags;
        gpuChunk.layerSpecMask[slot] = 0.0f;
        if (textureId >= texturePaths.size()) {
            LOG_WARNING("Terrain[", tileX, ",", tileY, "] chunk[", chunkX, ",", chunkY,
                        "] layer[", slot, "] textureId ", textureId,
                        " >= texturePaths size ", texturePaths.size(),
                        " - white fallback");
            return whiteTexture.get();
        }
        TerrainTilesetCache::Entry* entry = loadTexture(texturePaths[textureId]);
        if (!entry) return whiteTexture.get();
        tilesetCache_.pin(*entry);
        gpuChunk.tilesetPins[slot] = entry;
        gpuChunk.layerSpecMask[slot] = entry->value.hasSpecularAlpha ? 1.0f : 0.0f;
        return entry->value.texture.get();
    };

    gpuChunk.baseTexture = bindTileset(0);

    // Layer 0 is the base, so the three blended layers are 1..3.
    for (size_t i = 1; i < chunk.layers.size() && i < 4; i++) {
        const auto& layer = chunk.layers[i];
        int li = static_cast<int>(i) - 1;
        gpuChunk.layerTextures[li] = bindTileset(i);

        // A layer with no alpha map covers everything under it.
        gpuChunk.alphaTextures[li] = opaqueAlphaTexture.get();
        if (!layer.alphaData.empty()) {
            if (auto map = createAlphaTexture(layer.alphaData)) {
                gpuChunk.alphaTextures[li] = map.get();
                gpuChunk.ownedAlphaMaps[li] = std::move(map);
                ++liveChunkMaps_;
            }
        }
        gpuChunk.layerCount = static_cast<int>(i);
    }
}

bool TerrainRenderer::createChunkParamsUBO(TerrainChunkGPU& gpuChunk) {
    TerrainParamsUBO params{};
    params.layerCount = gpuChunk.layerCount;
    params.hasLayer1 = gpuChunk.layerCount >= 1 ? 1 : 0;
    params.hasLayer2 = gpuChunk.layerCount >= 2 ? 1 : 0;
    params.hasLayer3 = gpuChunk.layerCount >= 3 ? 1 : 0;
    params.bigAlpha = gpuChunk.bigAlpha ? 1 : 0;
    const TerrainLayerMclyParams l0 = decodeMclyLayer(gpuChunk.layerFlags[0]);
    const TerrainLayerMclyParams l1 = decodeMclyLayer(gpuChunk.layerFlags[1]);
    const TerrainLayerMclyParams l2 = decodeMclyLayer(gpuChunk.layerFlags[2]);
    const TerrainLayerMclyParams l3 = decodeMclyLayer(gpuChunk.layerFlags[3]);
    params.layerUvVel01 = glm::vec4(l0.uvVelocity, l1.uvVelocity);
    params.layerUvVel23 = glm::vec4(l2.uvVelocity, l3.uvVelocity);
    params.layerOverbright = glm::vec4(
        l0.overbright ? 1.0f : 0.0f,
        l1.overbright ? 1.0f : 0.0f,
        l2.overbright ? 1.0f : 0.0f,
        l3.overbright ? 1.0f : 0.0f);
    params.layerSpecMask = glm::vec4(
        gpuChunk.layerSpecMask[0],
        gpuChunk.layerSpecMask[1],
        gpuChunk.layerSpecMask[2],
        gpuChunk.layerSpecMask[3]);

    VkBufferCreateInfo bufCI{};
    bufCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufCI.size = sizeof(TerrainParamsUBO);
    bufCI.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

    VmaAllocationCreateInfo allocCI{};
    allocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    allocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VmaAllocationInfo mapInfo{};
    // Check the return value - a null UBO handle would leave the GPU reading
    // from an invalid descriptor, crashing the driver under memory pressure
    // rather than losing one chunk.
    if (vmaCreateBuffer(vkCtx->getAllocator(), &bufCI, &allocCI,
                        &gpuChunk.paramsUBO, &gpuChunk.paramsAlloc, &mapInfo) != VK_SUCCESS) {
        return false;
    }
    if (mapInfo.pMappedData) {
        std::memcpy(mapInfo.pMappedData, &params, sizeof(params));
    }
    return true;
}

TerrainChunkGPU TerrainRenderer::uploadChunk(const pipeline::ChunkMesh& chunk) {
    TerrainChunkGPU gpuChunk;
    gpuChunk.bigAlpha = chunk.bigAlpha;

    gpuChunk.worldX = chunk.worldX;
    gpuChunk.worldY = chunk.worldY;
    gpuChunk.worldZ = chunk.worldZ;
    gpuChunk.indexCount = static_cast<uint32_t>(chunk.indices.size());
    gpuChunk.vertexCount = static_cast<uint32_t>(chunk.vertices.size());

    VkDeviceSize vbSize = chunk.vertices.size() * sizeof(pipeline::TerrainVertex);
    AllocatedBuffer vb = uploadBuffer(*vkCtx, chunk.vertices.data(), vbSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    gpuChunk.vertexBuffer = vb.buffer;
    gpuChunk.vertexAlloc = vb.allocation;

    VkDeviceSize ibSize = chunk.indices.size() * sizeof(pipeline::TerrainIndex);
    AllocatedBuffer ib = uploadBuffer(*vkCtx, chunk.indices.data(), ibSize,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    gpuChunk.indexBuffer = ib.buffer;
    gpuChunk.indexAlloc = ib.allocation;

    // Also copy into mega buffers for indirect drawing
    uint32_t vertCount = static_cast<uint32_t>(chunk.vertices.size());
    uint32_t idxCount = static_cast<uint32_t>(chunk.indices.size());
    if (megaVBMapped_ && megaIBMapped_ &&
        megaVBUsed_ + vertCount <= MEGA_VB_MAX_VERTS &&
        megaIBUsed_ + idxCount <= MEGA_IB_MAX_INDICES) {
        // Copy vertices
        auto* vbDst = static_cast<pipeline::TerrainVertex*>(megaVBMapped_) + megaVBUsed_;
        std::memcpy(vbDst, chunk.vertices.data(), vertCount * sizeof(pipeline::TerrainVertex));
        // Copy indices
        auto* ibDst = static_cast<uint32_t*>(megaIBMapped_) + megaIBUsed_;
        std::memcpy(ibDst, chunk.indices.data(), idxCount * sizeof(uint32_t));

        gpuChunk.megaBaseVertex = static_cast<int32_t>(megaVBUsed_);
        gpuChunk.megaFirstIndex = megaIBUsed_;
        megaVBUsed_ += vertCount;
        megaIBUsed_ += idxCount;
    }

    return gpuChunk;
}

TerrainRenderer::TextureCacheStats TerrainRenderer::getTextureCacheStats() const {
    TextureCacheStats stats;
    stats.entries = tilesetCache_.size();
    stats.pinnedEntries = tilesetCache_.pinnedEntries();
    stats.accountedBytes = tilesetCache_.bytes();
    stats.budgetBytes = tilesetCache_.budgetBytes();
    stats.chunks = chunks.size();
    stats.chunkMaps = liveChunkMaps_;
    return stats;
}

bool TerrainRenderer::evictTexturesFor(size_t needBytes) {
    if (!vkCtx) return false;

    std::vector<TerrainTilesetTexture> evicted;
    const size_t bytesBefore = tilesetCache_.bytes();
    const bool fits = tilesetCache_.makeRoom(needBytes, evicted);

    if (!evicted.empty()) {
        const size_t freedBytes = bytesBefore - tilesetCache_.bytes();
        // The first one at warning, because it means the tileset textures of
        // the places visited this session passed the budget. After that it is
        // routine.
        static bool saidFirstEviction = false;
        if (!saidFirstEviction) {
            saidFirstEviction = true;
            LOG_WARNING("Terrain texture cache reached its ",
                        tilesetCache_.budgetBytes() / (1024 * 1024),
                        " MB budget and is now evicting - freed ", evicted.size(),
                        " textures, ", freedBytes / (1024 * 1024), " MB");
        }
        LOG_DEBUG("Terrain texture cache: evicted ", evicted.size(), " textures (",
                  freedBytes / (1024 * 1024), " MB), now ",
                  tilesetCache_.bytes() / (1024 * 1024), " MB of ",
                  tilesetCache_.budgetBytes() / (1024 * 1024), " MB");

        VkDevice device = vkCtx->getDevice();
        VmaAllocator allocator = vkCtx->getAllocator();
        auto retired = std::make_shared<std::vector<TerrainTilesetTexture>>(std::move(evicted));
        vkCtx->deferAfterAllFrameFences([device, allocator, retired]() {
            for (auto& tileset : *retired) {
                if (tileset.texture) tileset.texture->destroy(device, allocator);
            }
            retired->clear();
        });
    }

    return fits;
}

TerrainTilesetCache::Entry* TerrainRenderer::loadTexture(const std::string& path) {
    auto normalizeKey = [](std::string key) {
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return key;
    };
    std::string key = normalizeKey(path);

    if (TerrainTilesetCache::Entry* cached = tilesetCache_.find(key)) return cached;

    // In TBC 2.4.3 (terrain1_s..terrain3_s.bls), tileset textures that ship a
    // companion <stem>_s.blp store identical diffuse RGB plus an 8-bit specular
    // gloss mask in alpha. Tilesets without <stem>_s.blp fall back to <stem>.blp
    // with layerSpecMask = 0 so opaque DXT1 alpha (1.0) is never read as gloss.
    bool loadedSpecVariant = false;
    pipeline::BLPImage blp;
    if (game::isActiveExpansion("tbc") && key.size() > 4 &&
        key.ends_with(".blp") && !key.ends_with("_s.blp")) {
        const std::string specKey = key.substr(0, key.size() - 4) + "_s.blp";
        blp = assetManager->loadTexture(specKey, true);
        if (blp.isValid()) {
            loadedSpecVariant = true;
        }
    }
    if (!blp.isValid()) {
        // Terrain tileset textures are sampled and never read back, so they go
        // up as blocks with the file's own mip levels.
        blp = assetManager->loadTexture(key, true);
    }
    if (!blp.isValid()) {
        // Not cached as a failure: the next tile asks again, in case the
        // asset has become available.
        if (loggedTextureLoadFails_.insert(key).second) {
            LOG_WARNING("Failed to load texture: ", path);
        }
        return nullptr;
    }

    const size_t approxBytes = blp.approxUploadBytes();
    if (!evictTexturesFor(approxBytes)) {
        // Every texture in the cache is pinned by a live chunk, so there is
        // nothing to give back. White ground is what this looks like; it ends
        // when chunks unload and release their pins. Said once per texture.
        if (loggedTextureLoadFails_.insert("budget:" + key).second) {
            LOG_WARNING("Terrain texture cache full (", tilesetCache_.bytes() / (1024 * 1024),
                        " MB / ", tilesetCache_.budgetBytes() / (1024 * 1024),
                        " MB) and nothing in it is evictable - white ground for: ", path);
        }
        return nullptr;
    }

    TerrainTilesetTexture tileset;
    tileset.texture = std::make_unique<VkTexture>();
    if (!tileset.texture->uploadBLP(*vkCtx, blp)) {
        LOG_WARNING("Failed to upload texture to GPU: ", path);
        return nullptr;
    }
    tileset.texture->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                   VK_SAMPLER_ADDRESS_MODE_REPEAT);
    tileset.hasSpecularAlpha = loadedSpecVariant;

    return &tilesetCache_.insert(std::move(key), std::move(tileset), approxBytes);
}

void TerrainRenderer::uploadPreloadedTextures(
    const std::unordered_map<std::string, pipeline::BLPImage>& textures) {
    auto normalizeKey = [](std::string key) {
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return key;
    };
    const bool useSpecVariants = game::isActiveExpansion("tbc");
    std::unordered_map<std::string, const pipeline::BLPImage*> specVariants;
    if (useSpecVariants) {
        for (const auto& [path, blp] : textures) {
            if (!blp.isValid()) continue;
            std::string key = normalizeKey(path);
            if (key.ends_with("_s.blp")) {
                specVariants[key] = &blp;
            }
        }
    }

    // Batch all texture uploads into a single command buffer submission
    vkCtx->beginUploadBatch();

    for (const auto& [path, baseBlp] : textures) {
        std::string key = normalizeKey(path);
        if (useSpecVariants && key.ends_with("_s.blp")) continue;
        if (tilesetCache_.contains(key)) continue;

        const pipeline::BLPImage* chosen = &baseBlp;
        bool hasSpec = false;
        if (useSpecVariants && key.size() > 4 && key.ends_with(".blp")) {
            auto specIt = specVariants.find(key.substr(0, key.size() - 4) + "_s.blp");
            if (specIt != specVariants.end() && specIt->second->isValid()) {
                chosen = specIt->second;
                hasSpec = true;
            }
        }
        if (!chosen->isValid()) continue;

        const size_t approxBytes = chosen->approxUploadBytes();
        if (!evictTexturesFor(approxBytes)) continue;

        TerrainTilesetTexture tileset;
        tileset.texture = std::make_unique<VkTexture>();
        if (!tileset.texture->uploadBLP(*vkCtx, *chosen)) continue;
        tileset.texture->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                       VK_SAMPLER_ADDRESS_MODE_REPEAT);
        tileset.hasSpecularAlpha = hasSpec;
        tilesetCache_.insert(std::move(key), std::move(tileset), approxBytes);
    }

    vkCtx->endUploadBatch();
}

std::unique_ptr<VkTexture> TerrainRenderer::createAlphaTexture(const std::vector<uint8_t>& alphaData) {
    std::vector<uint8_t> expanded;
    const uint8_t* src = alphaData.data();
    if (alphaData.size() < 4096) {
        expanded.assign(4096, 255);
        std::copy(alphaData.begin(), alphaData.end(), expanded.begin());
        src = expanded.data();
    }

    auto tex = std::make_unique<VkTexture>();
    if (!tex->upload(*vkCtx, src, 64, 64, VK_FORMAT_R8_UNORM, false)) {
        return nullptr;
    }
    tex->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, 1.0f);
    return tex;
}

std::unique_ptr<VkTexture> TerrainRenderer::createShadowTexture(const std::array<uint8_t, 512>& shadowMap) {
    const auto unpacked = pipeline::softenMcshShadowMap(pipeline::unpackMcshShadowMap(shadowMap));

    auto tex = std::make_unique<VkTexture>();
    if (!tex->upload(*vkCtx, unpacked.data(), 64, 64, VK_FORMAT_R8_UNORM, false)) {
        return nullptr;
    }
    tex->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, 1.0f);
    return tex;
}

namespace {

// The two Vulkan calls behind DescriptorPoolChain for terrain material sets.
struct MaterialPoolBackend {
    VkDevice device;
    VkDescriptorSetLayout layout;
    uint32_t setsPerPool;

    VkDescriptorPool createPool() const {
        // Per set: 8 combined image samplers (base, three layers, three alpha
        // maps, shadow map) and the params UBO.
        const VkDescriptorPoolSize poolSizes[] = {
            { .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = setsPerPool * 8 },
            { .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = setsPerPool },
        };
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.maxSets = setsPerPool;
        poolInfo.poolSizeCount = 2;
        poolInfo.pPoolSizes = poolSizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool) != VK_SUCCESS) {
            LOG_ERROR("TerrainRenderer: failed to create a material descriptor pool");
            return VK_NULL_HANDLE;
        }
        return pool;
    }

    VkDescriptorSet allocate(VkDescriptorPool pool) const {
        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.descriptorPool = pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        // A full pool answers VK_ERROR_OUT_OF_POOL_MEMORY; the chain then asks
        // the next pool or creates one.
        if (vkAllocateDescriptorSets(device, &allocInfo, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        return set;
    }
};

} // namespace

bool TerrainRenderer::allocateMaterialSet(TerrainChunkGPU& chunk) {
    const size_t poolsBefore = materialPools_.pools().size();
    const auto allocation = materialPools_.allocate(
        MaterialPoolBackend{vkCtx->getDevice(), materialSetLayout, MATERIAL_SETS_PER_POOL});
    if (materialPools_.pools().size() != poolsBefore) {
        LOG_INFO("TerrainRenderer: material descriptor pool ", materialPools_.pools().size(),
                 " created (", MATERIAL_SETS_PER_POOL, " sets each)");
    }
    if (!allocation) {
        static uint64_t failCount = 0;
        ++failCount;
        if (failCount <= 8 || (failCount % 256) == 0) {
            LOG_WARNING("TerrainRenderer: failed to allocate material descriptor set (count=", failCount, ")");
        }
        return false;
    }
    chunk.materialSet = allocation.set;
    chunk.materialPool = allocation.pool;
    return true;
}

bool TerrainRenderer::writeMaterialDescriptors(VkDescriptorSet set, const TerrainChunkGPU& chunk) {
    VkTexture* white = whiteTexture.get();
    VkTexture* opaque = opaqueAlphaTexture.get();
    VkTexture* unshadowed = unshadowedTexture.get();

    // Valid, not merely non-null. descriptorInfo() returns the texture's
    // handles as they are, so one whose upload or view creation failed writes
    // VK_NULL_HANDLE into a live descriptor and declares
    // SHADER_READ_ONLY_OPTIMAL over it. Sampling that is undefined behaviour
    // and reaches an NVIDIA driver as a graphics engine exception and a lost
    // device rather than as anything this client can catch. See #123.
    //
    // A chunk texture failing is ordinary - it is what the cache does under
    // memory pressure - and the 1x1 fallbacks are what that case is for.
    const auto sampleable = [](VkTexture* t) { return t && t->isValid(); };
    const auto pick = [&](VkTexture* wanted, VkTexture* fallback) {
        return sampleable(wanted) ? wanted : fallback;
    };
    if (!sampleable(white) || !sampleable(opaque) || !sampleable(unshadowed)) {
        // The fallbacks themselves are gone, so there is nothing safe to write.
        // The caller drops the chunk: a hole in the ground costs a view of one
        // tile, and a null image view costs the device.
        static bool told = false;
        if (!told) {
            told = true;
            LOG_ERROR("TerrainRenderer: the 1x1 fallback textures are not "
                      "sampleable, so no chunk can be drawn");
        }
        return false;
    }

    VkDescriptorImageInfo imageInfos[8];
    imageInfos[0] = pick(chunk.baseTexture, white)->descriptorInfo();
    for (int i = 0; i < 3; i++) {
        imageInfos[1 + i] = pick(chunk.layerTextures[i], white)->descriptorInfo();
        imageInfos[4 + i] = pick(chunk.alphaTextures[i], opaque)->descriptorInfo();
    }
    imageInfos[7] = pick(chunk.shadowTexture, unshadowed)->descriptorInfo();

    VkDescriptorBufferInfo bufInfo{};
    bufInfo.buffer = chunk.paramsUBO;
    bufInfo.offset = 0;
    bufInfo.range = sizeof(TerrainParamsUBO);

    VkWriteDescriptorSet writes[9] = {};
    for (int i = 0; i < 7; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = static_cast<uint32_t>(i);
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &imageInfos[i];
    }
    writes[7].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[7].dstSet = set;
    writes[7].dstBinding = 7;
    writes[7].descriptorCount = 1;
    writes[7].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[7].pBufferInfo = &bufInfo;

    writes[8].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[8].dstSet = set;
    writes[8].dstBinding = 8;
    writes[8].descriptorCount = 1;
    writes[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[8].pImageInfo = &imageInfos[7];

    vkUpdateDescriptorSets(vkCtx->getDevice(), 9, writes, 0, nullptr);
    return true;
}

void TerrainRenderer::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera) {
    if (chunks.empty() || !pipeline) {
        static int emptyLog = 0;
        if (++emptyLog <= 3)
            LOG_WARNING("TerrainRenderer::render: chunks=", chunks.size(), " pipeline=", (pipeline != VK_NULL_HANDLE));
        return;
    }

    // One-time diagnostic: log chunk nearest to camera
    static bool loggedDiag = false;
    if (!loggedDiag && !chunks.empty()) {
        loggedDiag = true;
        glm::vec3 cam = camera.getPosition();
        // Find chunk nearest to camera
        const TerrainChunkGPU* nearest = nullptr;
        float nearestDist = std::numeric_limits<float>::max();
        for (const auto& ch : chunks) {
            float dx = ch.boundingSphereCenter.x - cam.x;
            float dy = ch.boundingSphereCenter.y - cam.y;
            float dz = ch.boundingSphereCenter.z - cam.z;
            float d = dx*dx + dy*dy + dz*dz;
            if (d < nearestDist) { nearestDist = d; nearest = &ch; }
        }
        if (nearest) {
            float d2d = std::sqrt((nearest->boundingSphereCenter.x-cam.x)*(nearest->boundingSphereCenter.x-cam.x) +
                                  (nearest->boundingSphereCenter.y-cam.y)*(nearest->boundingSphereCenter.y-cam.y));
            LOG_INFO("Terrain diag: chunks=", chunks.size(),
                     " cam=(", cam.x, ",", cam.y, ",", cam.z, ")",
                     " nearest_center=(", nearest->boundingSphereCenter.x, ",", nearest->boundingSphereCenter.y, ",", nearest->boundingSphereCenter.z, ")",
                     " dist2d=", d2d, " dist3d=", std::sqrt(nearestDist),
                     " radius=", nearest->boundingSphereRadius,
                     " matSet=", (nearest->materialSet != VK_NULL_HANDLE ? "ok" : "NULL"));
        }
    }

    VkPipeline activePipeline = (wireframe && wireframePipeline) ? wireframePipeline : pipeline;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, activePipeline);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
                             0, 1, &perFrameSet, 0, nullptr);

    TerrainPushConstants push{};
    push.model = glm::mat4(1.0f);
    push.horizonParams = glm::vec4(0.0f);
    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT,
                        0, sizeof(TerrainPushConstants), &push);

    Frustum frustum;
    if (frustumCullingEnabled) {
        glm::mat4 viewProj = camera.getProjectionMatrix() * camera.getViewMatrix();
        frustum.extractFromMatrix(viewProj);
    }

    glm::vec3 camPos = camera.getPosition();
    const glm::vec3 camFwd = camera.getForward();

    renderedChunks = 0;
    culledChunks = 0;
    furthestDrawnSq_ = 0.0f;

    // Use mega VB + IB when available.
    // Bind mega buffers once, then use direct draws with base vertex/index offsets.
    const bool useMegaBuffers = (megaVB_ && megaIB_);
    bool megaBuffersBound = false;
    if (useMegaBuffers) {
        VkDeviceSize megaOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
        vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT32);
        megaBuffersBound = true;
    }

    for (const auto& chunk : chunks) {
        if (!chunk.isValid() || !chunk.materialSet) continue;

        float dx = chunk.boundingSphereCenter.x - camPos.x;
        float dy = chunk.boundingSphereCenter.y - camPos.y;
        float distSq = dx * dx + dy * dy;
        if (!terrainWithinViewPlane(chunk.boundingSphereCenter,
                                    chunk.boundingSphereRadius, camPos,
                                    camFwd, maxViewDistance_)) {
            culledChunks++;
            continue;
        }

        if (frustumCullingEnabled && !isChunkVisible(chunk, frustum)) {
            culledChunks++;
            continue;
        }

        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
                                 1, 1, &chunk.materialSet, 0, nullptr);

        if (useMegaBuffers && chunk.megaBaseVertex >= 0) {
            // Rebound if a fallback chunk bound its own buffers since. The mega
            // buffers are bound once before the loop, and a chunk without a
            // place in them binds its own - which stays bound for whatever comes
            // next. A chunk after that one then drew its mega offsets against a
            // single chunk's buffer: firstIndex 6,290,784 into 3,072 bytes,
            // which is what took the GPU down.
            if (!megaBuffersBound) {
                VkDeviceSize megaOffset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
                vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT32);
                megaBuffersBound = true;
            }
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1,
                             chunk.megaFirstIndex, chunk.megaBaseVertex, 0);
        } else {
            // Fallback: per-chunk VB/IB bind + direct draw
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &chunk.vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, chunk.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1, 0, 0, 0);
            megaBuffersBound = false;
        }
        renderedChunks++;
        if (distSq > furthestDrawnSq_) furthestDrawnSq_ = distSq;
    }

    // Render `.wdl` low-resolution horizon silhouette beyond `maxViewDistance_`
    // out to `kDefaultHorizonFarClip` (`2112` yd in TBC 2.4.3).
    if (!wdlTiles_.empty() && wdlVB_ != VK_NULL_HANDLE && wdlIB_ != VK_NULL_HANDLE &&
        wdlMaterialSet_ != VK_NULL_HANDLE) {
        const float horizonFar = std::max(kDefaultHorizonFarClip, maxViewDistance_);
        TerrainPushConstants wdlPush{};
        wdlPush.model = glm::mat4(1.0f);
        wdlPush.horizonParams = glm::vec4(1.0f, maxViewDistance_, horizonFar, 0.0f);
        vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT,
                            0, sizeof(TerrainPushConstants), &wdlPush);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
                                 1, 1, &wdlMaterialSet_, 0, nullptr);
        VkDeviceSize wdlOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &wdlVB_, &wdlOffset);
        vkCmdBindIndexBuffer(cmd, wdlIB_, 0, VK_INDEX_TYPE_UINT32);

        for (const auto& wt : wdlTiles_) {
            if (wt.indexCount == 0) continue;
            if (!wdlTileWithinHorizonView(wt.boundingSphereCenter, wt.boundingSphereRadius,
                                          camPos, camFwd, maxViewDistance_, horizonFar)) {
                continue;
            }
            if (frustumCullingEnabled &&
                !frustum.intersectsSphere(wt.boundingSphereCenter, wt.boundingSphereRadius)) {
                continue;
            }
            vkCmdDrawIndexed(cmd, wt.indexCount, 1, wt.firstIndex, wt.baseVertex, 0);
        }
    }

}

bool TerrainRenderer::initializeShadow(VkRenderPass shadowRenderPass) {
    if (!vkCtx || shadowRenderPass == VK_NULL_HANDLE) return false;
    if (shadowPipeline_ != VK_NULL_HANDLE) return true;  // already initialised
    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();

    if (!createShadowParamsSet(device, allocator, sizeof(ShadowParamsUBO),
                               whiteTexture->getImageView(),
                               whiteTexture->getSampler(), "TerrainRenderer",
                               shadowParams_)) {
        return false;
    }

    // Pipeline layout: set 0 = shadowParams_.layout, push 128 bytes (lightSpaceMatrix + model)
    VkPushConstantRange pc{};
    // The fragment stage reads the alpha-test flags out of the same block.
    pc.stageFlags = kSharedShadowPushStages;
    pc.offset = 0;
    pc.size = sizeof(ShadowPush);  // one combined matrix and the pass flags
    shadowPipelineLayout_ = createPipelineLayout(device, {shadowParams_.layout}, {pc});
    if (!shadowPipelineLayout_) {
        LOG_ERROR("TerrainRenderer: failed to create shadow pipeline layout");
        return false;
    }

    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/shadow.vert.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load shadow vertex shader");
        return false;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/shadow.frag.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load shadow fragment shader");
        vertShader.destroy();
        return false;
    }

    // The shadow shader is shared with the skinned renderers, so it declares
    // bone inputs terrain has none of; kTerrainShadowVertexAttributes says
    // where they point and why.
    const VkVertexInputBindingDescription vertBind =
        perVertexBinding(sizeof(pipeline::TerrainVertex));
    const std::vector<VkVertexInputAttributeDescription> vertAttrs =
        toVkAttributes(kTerrainShadowVertexAttributes);

    shadowPipeline_ = buildShadowPipeline(
        device, vkCtx->getPipelineCache(),
        vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
        fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT),
        vertBind, vertAttrs, shadowPipelineLayout_, shadowRenderPass,
        vkCtx->useDynamicRendering());

    vertShader.destroy();
    fragShader.destroy();

    if (!shadowPipeline_) {
        LOG_ERROR("TerrainRenderer: failed to create shadow pipeline");
        return false;
    }
    LOG_INFO("TerrainRenderer shadow pipeline initialized");
    return true;
}

void TerrainRenderer::renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                                    const glm::vec3& shadowCenter, float shadowRadius) {
    if (!shadowPipeline_ || !shadowParams_.set) return;
    if (chunks.empty()) return;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_,
        0, 1, &shadowParams_.set, 0, nullptr);

    // Identity model matrix - terrain vertices are already in world space
    // Terrain is already in world space, so the model matrix it used to push
    // was the identity: the combined matrix is the light-space one.
    ShadowPush push{.lightSpaceModel = lightSpaceMatrix};
    vkCmdPushConstants(cmd, shadowPipelineLayout_, kSharedShadowPushStages,
                       0, sizeof(ShadowPush), &push);

    // Bind mega buffers once for shadow pass (same as opaque)
    const bool useMegaShadow = (megaVB_ && megaIB_);
    bool megaShadowBound = false;
    if (useMegaShadow) {
        VkDeviceSize megaOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
        vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT32);
        megaShadowBound = true;
    }

    // Culled against the map's own footprint, not a sphere round the player.
    // The map is a box reaching hundreds of yards toward the sun, and a ridge
    // that far off in that direction is exactly what shades the ground and the
    // air round the player - the sphere left it out, so the sun lit the mist
    // straight through it. A chunk is kept if its centre lands on the map
    // across the light, at any depth along it; the orthographic scale of the
    // matrix is what turns the chunk's radius into the same units.
    //
    // Bounded in depth as well. Beyond the player, on the side away from the
    // sun, terrain shades nothing the camera is near - and left in, a low sun
    // turned the footprint into a strip the length of the loaded world, and
    // the shadow pass drew thousands of chunks a frame.
    const glm::vec4 centreLs = lightSpaceMatrix * glm::vec4(shadowCenter, 1.0f);
    const float scaleZ = glm::length(glm::vec3(lightSpaceMatrix[0][2], lightSpaceMatrix[1][2],
                                               lightSpaceMatrix[2][2]));
    const float scaleX = glm::length(glm::vec3(lightSpaceMatrix[0][0], lightSpaceMatrix[1][0],
                                               lightSpaceMatrix[2][0]));
    const float scaleY = glm::length(glm::vec3(lightSpaceMatrix[0][1], lightSpaceMatrix[1][1],
                                               lightSpaceMatrix[2][1]));

    uint32_t shadowChunksDrawn = 0;
    for (const auto& chunk : chunks) {
        if (!chunk.isValid()) continue;

        const glm::vec4 ls = lightSpaceMatrix * glm::vec4(chunk.boundingSphereCenter, 1.0f);
        if (std::abs(ls.x) > 1.0f + chunk.boundingSphereRadius * scaleX ||
            std::abs(ls.y) > 1.0f + chunk.boundingSphereRadius * scaleY) {
            continue;
        }
        // Depth grows away from the light in either depth convention.
        if (ls.z > centreLs.z + (shadowRadius + chunk.boundingSphereRadius) * scaleZ) continue;
        ++shadowChunksDrawn;

        if (useMegaShadow && chunk.megaBaseVertex >= 0) {
            // Rebound after a fallback chunk, for the reason given in the main
            // pass above: the mega offsets are meaningless against the buffer a
            // single chunk left bound.
            if (!megaShadowBound) {
                VkDeviceSize megaOffset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
                vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT32);
                megaShadowBound = true;
            }
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1, chunk.megaFirstIndex, chunk.megaBaseVertex, 0);
        } else {
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &chunk.vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, chunk.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1, 0, 0, 0);
            megaShadowBound = false;
        }
    }
    // How many chunks cast, said when it moves by a quarter: the count is the
    // cost of this pass, and the cull that decides it is not obvious.
    static uint32_t lastReported = 0;
    if (shadowChunksDrawn > lastReported + lastReported / 4 + 16 ||
        shadowChunksDrawn + lastReported / 4 + 16 < lastReported) {
        LOG_WARNING("Terrain shadow pass: ", shadowChunksDrawn, " of ", chunks.size(),
                    " chunks cast");
        lastReported = shadowChunksDrawn;
    }
}

void TerrainRenderer::removeTile(int tileX, int tileY) {
    int removed = 0;
    auto it = chunks.begin();
    while (it != chunks.end()) {
        if (it->tileX == tileX && it->tileY == tileY) {
            destroyChunkGPU(*it);
            it = chunks.erase(it);
            removed++;
        } else {
            ++it;
        }
    }
    if (removed > 0) {
        LOG_DEBUG("Removed ", removed, " terrain chunks for tile [", tileX, ",", tileY, "]");
    }
}

void TerrainRenderer::clear() {
    if (!vkCtx) return;

    for (auto& chunk : chunks) {
        destroyChunkGPU(chunk);
    }
    chunks.clear();
    clearHorizonMesh();
    renderedChunks = 0;
}

void TerrainRenderer::clearHorizonMesh() {
    loadedHorizonMapName_.clear();
    wdlTiles_.clear();
    if (!vkCtx) return;

    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();
    ::VkBuffer vb = wdlVB_;
    VmaAllocation vbAlloc = wdlVBAlloc_;
    ::VkBuffer ib = wdlIB_;
    VmaAllocation ibAlloc = wdlIBAlloc_;
    ::VkBuffer ubo = wdlParamsUBO_;
    VmaAllocation uboAlloc = wdlParamsAlloc_;
    VkDescriptorSet set = wdlMaterialSet_;
    VkDescriptorPool pool = wdlMaterialPool_;

    wdlVB_ = VK_NULL_HANDLE;
    wdlVBAlloc_ = VK_NULL_HANDLE;
    wdlIB_ = VK_NULL_HANDLE;
    wdlIBAlloc_ = VK_NULL_HANDLE;
    wdlParamsUBO_ = VK_NULL_HANDLE;
    wdlParamsAlloc_ = VK_NULL_HANDLE;
    wdlMaterialSet_ = VK_NULL_HANDLE;
    wdlMaterialPool_ = VK_NULL_HANDLE;

    if (!vb && !ib && !ubo && !set) return;

    vkCtx->deferAfterAllFrameFences([device, allocator, vb, vbAlloc, ib, ibAlloc, ubo, uboAlloc, set, pool]() {
        if (vb) {
            AllocatedBuffer ab{}; ab.buffer = vb; ab.allocation = vbAlloc;
            destroyBuffer(allocator, ab);
        }
        if (ib) {
            AllocatedBuffer ab{}; ab.buffer = ib; ab.allocation = ibAlloc;
            destroyBuffer(allocator, ab);
        }
        if (ubo) {
            AllocatedBuffer ab{}; ab.buffer = ubo; ab.allocation = uboAlloc;
            destroyBuffer(allocator, ab);
        }
        if (set && pool) {
            VkDescriptorSet s = set;
            vkFreeDescriptorSets(device, pool, 1, &s);
        }
    });
}

bool TerrainRenderer::loadHorizonMap(const std::string& mapName) {
    if (mapName.empty() || !vkCtx || !assetManager) return false;
    if (loadedHorizonMapName_ == mapName) return !wdlTiles_.empty();

    clearHorizonMesh();
    loadedHorizonMapName_ = mapName;

    const std::string wdlPath = "World\\Maps\\" + mapName + "\\" + mapName + ".wdl";
    const std::vector<uint8_t> raw = assetManager->readFile(wdlPath);
    if (raw.empty()) {
        LOG_DEBUG("TerrainRenderer: no WDL horizon file for map ", mapName);
        return false;
    }

    WdlHorizonMap wdl;
    if (!parseWdlHorizon(raw, wdl) || wdl.tiles.empty()) {
        LOG_DEBUG("TerrainRenderer: WDL for map ", mapName, " has 0 active horizon tiles");
        return false;
    }

    std::vector<pipeline::TerrainVertex> allVerts;
    std::vector<uint32_t> allIndices;
    allVerts.reserve(wdl.tiles.size() * 545u);
    allIndices.reserve(wdl.tiles.size() * 3072u);
    wdlTiles_.reserve(wdl.tiles.size());

    std::vector<pipeline::TerrainVertex> tileVerts;
    std::vector<uint32_t> tileIndices;
    for (const auto& t : wdl.tiles) {
        glm::vec3 center{0.0f};
        float radius = 0.0f;
        buildWdlTileMesh(t, tileVerts, tileIndices, center, radius);
        if (tileVerts.empty() || tileIndices.empty()) continue;

        WdlTileDraw draw{};
        draw.boundingSphereCenter = center;
        draw.boundingSphereRadius = radius;
        draw.baseVertex = static_cast<int32_t>(allVerts.size());
        draw.firstIndex = static_cast<uint32_t>(allIndices.size());
        draw.indexCount = static_cast<uint32_t>(tileIndices.size());
        wdlTiles_.push_back(draw);

        allVerts.insert(allVerts.end(), tileVerts.begin(), tileVerts.end());
        allIndices.insert(allIndices.end(), tileIndices.begin(), tileIndices.end());
    }

    if (wdlTiles_.empty() || allVerts.empty() || allIndices.empty()) {
        wdlTiles_.clear();
        return false;
    }

    vkCtx->beginUploadBatch();
    AllocatedBuffer vb = uploadBuffer(*vkCtx, allVerts.data(),
                                      allVerts.size() * sizeof(pipeline::TerrainVertex),
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    AllocatedBuffer ib = uploadBuffer(*vkCtx, allIndices.data(),
                                      allIndices.size() * sizeof(uint32_t),
                                      VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    vkCtx->endUploadBatch();

    if (!vb.buffer || !ib.buffer) {
        if (vb.buffer) destroyBuffer(vkCtx->getAllocator(), vb);
        if (ib.buffer) destroyBuffer(vkCtx->getAllocator(), ib);
        wdlTiles_.clear();
        return false;
    }
    wdlVB_ = vb.buffer;
    wdlVBAlloc_ = vb.allocation;
    wdlIB_ = ib.buffer;
    wdlIBAlloc_ = ib.allocation;

    TerrainParamsUBO params{};
    params.layerCount = 1;
    params.isHorizonMesh = 1;
    AllocatedBuffer ubo = createBuffer(vkCtx->getAllocator(), sizeof(TerrainParamsUBO),
                                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                       VMA_MEMORY_USAGE_CPU_TO_GPU);
    if (!ubo.buffer || !ubo.info.pMappedData) {
        if (ubo.buffer) destroyBuffer(vkCtx->getAllocator(), ubo);
        clearHorizonMesh();
        loadedHorizonMapName_ = mapName;
        return false;
    }
    std::memcpy(ubo.info.pMappedData, &params, sizeof(TerrainParamsUBO));
    wdlParamsUBO_ = ubo.buffer;
    wdlParamsAlloc_ = ubo.allocation;

    TerrainChunkGPU dummyChunk{};
    dummyChunk.paramsUBO = wdlParamsUBO_;
    dummyChunk.baseTexture = whiteTexture.get();
    for (int i = 0; i < 3; ++i) {
        dummyChunk.layerTextures[i] = whiteTexture.get();
        dummyChunk.alphaTextures[i] = opaqueAlphaTexture.get();
    }
    dummyChunk.shadowTexture = unshadowedTexture.get();
    if (!allocateMaterialSet(dummyChunk) || !writeMaterialDescriptors(dummyChunk.materialSet, dummyChunk)) {
        if (dummyChunk.materialSet && dummyChunk.materialPool) {
            VkDescriptorSet s = dummyChunk.materialSet;
            vkFreeDescriptorSets(vkCtx->getDevice(), dummyChunk.materialPool, 1, &s);
        }
        clearHorizonMesh();
        loadedHorizonMapName_ = mapName;
        return false;
    }
    wdlMaterialSet_ = dummyChunk.materialSet;
    wdlMaterialPool_ = dummyChunk.materialPool;

    LOG_INFO("TerrainRenderer: loaded WDL horizon mesh for ", mapName, " (",
             wdlTiles_.size(), " tiles, ", allVerts.size(), " verts, ",
             allIndices.size() / 3, " tris)");
    return true;
}

void TerrainRenderer::registerRtChunk(TerrainChunkGPU& gpuChunk, const pipeline::ChunkMesh& chunk) {
    if (!rtScene_) return;
    RtScene::MeshSource src;
    src.positions.reserve(chunk.vertices.size());
    for (const auto& v : chunk.vertices) {
        src.positions.emplace_back(v.position[0], v.position[1], v.position[2]);
    }
    src.indices.assign(chunk.indices.begin(), chunk.indices.end());

    // One colour for the chunk: the base layer's, with each layer over it in
    // proportion to how much of the chunk its alpha map covers.
    glm::vec3 albedo = gpuChunk.baseTexture ? gpuChunk.baseTexture->averageColor() : glm::vec3(0.5f);
    for (int i = 0; i < 3 && i + 1 < static_cast<int>(chunk.layers.size()); ++i) {
        const VkTexture* tex = gpuChunk.layerTextures[i];
        const auto& alpha = chunk.layers[i + 1].alphaData;
        if (!tex || alpha.empty()) continue;
        uint64_t sum = 0;
        for (uint8_t a : alpha) sum += a;
        const float cover = static_cast<float>(sum) / (255.0f * static_cast<float>(alpha.size()));
        albedo = glm::mix(albedo, tex->averageColor(), cover);
    }
    src.surfaces.push_back(packRtSurface(albedo, 1.0f));

    gpuChunk.rtMesh = rtScene_->addMesh(std::move(src));
    // Terrain vertices are already in world space.
    gpuChunk.rtInstance = rtScene_->addInstance(gpuChunk.rtMesh, glm::mat4(1.0f));
}

void TerrainRenderer::destroyChunkGPU(TerrainChunkGPU& chunk) {
    if (!vkCtx) return;

    if (rtScene_ && chunk.rtMesh != RtScene::kInvalid) {
        rtScene_->removeInstance(chunk.rtInstance);
        rtScene_->removeMesh(chunk.rtMesh);
        chunk.rtInstance = chunk.rtMesh = RtScene::kInvalid;
    }

    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();

    // These resources may still be referenced by in-flight command buffers from
    // previous frames. Defer actual destruction until this frame slot is safe.
    ::VkBuffer vertexBuffer = chunk.vertexBuffer;
    VmaAllocation vertexAlloc = chunk.vertexAlloc;
    ::VkBuffer indexBuffer = chunk.indexBuffer;
    VmaAllocation indexAlloc = chunk.indexAlloc;
    ::VkBuffer paramsUBO = chunk.paramsUBO;
    VmaAllocation paramsAlloc = chunk.paramsAlloc;
    VkDescriptorPool pool = chunk.materialPool;
    VkDescriptorSet materialSet = chunk.materialSet;

    // The shared tileset textures go back to the cache's keeping: unpinned,
    // they stay cached for the next chunk that asks and become evictable.
    for (TerrainTilesetCache::Entry*& pin : chunk.tilesetPins) {
        if (pin) tilesetCache_.unpin(*pin);
        pin = nullptr;
    }

    // The chunk's own alpha and shadow maps die with it. They are named by
    // the material set like the buffers below, so they wait for the same
    // fences. shared_ptr because std::function wants a copyable lambda.
    auto ownedMaps = std::make_shared<std::vector<std::unique_ptr<VkTexture>>>();
    for (auto& map : chunk.ownedAlphaMaps) {
        if (map) ownedMaps->push_back(std::move(map));
    }
    if (chunk.ownedShadowMap) ownedMaps->push_back(std::move(chunk.ownedShadowMap));
    liveChunkMaps_ -= ownedMaps->size();

    chunk.vertexBuffer = VK_NULL_HANDLE;
    chunk.vertexAlloc = VK_NULL_HANDLE;
    chunk.indexBuffer = VK_NULL_HANDLE;
    chunk.indexAlloc = VK_NULL_HANDLE;
    chunk.paramsUBO = VK_NULL_HANDLE;
    chunk.paramsAlloc = VK_NULL_HANDLE;
    chunk.materialSet = VK_NULL_HANDLE;
    chunk.materialPool = VK_NULL_HANDLE;
    chunk.baseTexture = nullptr;
    for (VkTexture*& t : chunk.layerTextures) t = nullptr;
    for (VkTexture*& t : chunk.alphaTextures) t = nullptr;
    chunk.shadowTexture = nullptr;

    vkCtx->deferAfterAllFrameFences([device, allocator, vertexBuffer, vertexAlloc, indexBuffer, indexAlloc,
                                     paramsUBO, paramsAlloc, pool, materialSet, ownedMaps]() {
        for (auto& map : *ownedMaps) map->destroy(device, allocator);
        ownedMaps->clear();
        if (vertexBuffer) {
            AllocatedBuffer ab{}; ab.buffer = vertexBuffer; ab.allocation = vertexAlloc;
            destroyBuffer(allocator, ab);
        }
        if (indexBuffer) {
            AllocatedBuffer ab{}; ab.buffer = indexBuffer; ab.allocation = indexAlloc;
            destroyBuffer(allocator, ab);
        }
        if (paramsUBO) {
            AllocatedBuffer ab{}; ab.buffer = paramsUBO; ab.allocation = paramsAlloc;
            destroyBuffer(allocator, ab);
        }
        if (materialSet && pool) {
            VkDescriptorSet set = materialSet;
            vkFreeDescriptorSets(device, pool, 1, &set);
        }
    });
}

int TerrainRenderer::getTriangleCount() const {
    int total = 0;
    for (const auto& chunk : chunks) {
        total += chunk.indexCount / 3;
    }
    return total;
}

bool TerrainRenderer::isChunkVisible(const TerrainChunkGPU& chunk, const Frustum& frustum) {
    return frustum.intersectsSphere(chunk.boundingSphereCenter, chunk.boundingSphereRadius);
}

void TerrainRenderer::calculateBoundingSphere(TerrainChunkGPU& gpuChunk,
                                                const pipeline::ChunkMesh& meshChunk) {
    if (meshChunk.vertices.empty()) {
        gpuChunk.boundingSphereRadius = 0.0f;
        gpuChunk.boundingSphereCenter = glm::vec3(0.0f);
        return;
    }

    glm::vec3 min(std::numeric_limits<float>::max());
    glm::vec3 max(std::numeric_limits<float>::lowest());

    for (const auto& vertex : meshChunk.vertices) {
        glm::vec3 pos(vertex.position[0], vertex.position[1], vertex.position[2]);
        min = glm::min(min, pos);
        max = glm::max(max, pos);
    }

    gpuChunk.boundingSphereCenter = (min + max) * 0.5f;

    float maxDistSq = 0.0f;
    for (const auto& vertex : meshChunk.vertices) {
        glm::vec3 pos(vertex.position[0], vertex.position[1], vertex.position[2]);
        glm::vec3 diff = pos - gpuChunk.boundingSphereCenter;
        float distSq = glm::dot(diff, diff);
        maxDistSq = std::max(maxDistSq, distSq);
    }

    gpuChunk.boundingSphereRadius = std::sqrt(maxDistSq);
}

} // namespace rendering
} // namespace wowee
