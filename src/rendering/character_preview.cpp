#include "rendering/character_preview.hpp"
#include <atomic>
#include <cassert>
#include "rendering/imgui_texture.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/vk_render_target.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/camera.hpp"
#include "rendering/renderer.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/char_sections.hpp"
#include "pipeline/dbc_layout.hpp"
#include "core/appearance_composer.hpp"
#include "core/geoset_rules.hpp"
#include "core/helm_visual.hpp"
#include "core/weapon_attachment.hpp"
#include "pipeline/item_textures.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "core/logger.hpp"
#include <cstdlib>
#include "core/application.hpp"
#include <imgui.h>
#include <backends/imgui_impl_vulkan.h>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <cstring>

namespace wowee {
namespace rendering {

namespace {

/// WoW's own key bone numbering: 4 is the lower spine, 6 the head, 7 the jaw.
constexpr int32_t kKeyBoneHead = 6;

uint32_t allocatePreviewModelId() {
    static std::atomic<uint32_t> nextId{100000};
    return nextId.fetch_add(1, std::memory_order_relaxed);
}

bool isFiniteVec3(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

void frameCameraForModelBounds(Camera& camera, const glm::vec3& boundMin, const glm::vec3& boundMax) {
    if (!isFiniteVec3(boundMin) || !isFiniteVec3(boundMax)) {
        return;
    }

    const glm::vec3 extent = boundMax - boundMin;
    if (extent.z <= 0.0f) {
        return;
    }

    const float fovY = glm::radians(camera.getFovDegrees());
    const float tanHalfY = std::tan(fovY * 0.5f);
    if (!std::isfinite(tanHalfY) || tanHalfY <= 0.0f) {
        return;
    }

    const float tanHalfX = tanHalfY * std::max(camera.getAspectRatio(), 0.1f);
    const float height = std::max(extent.z, 0.1f);
    const float width = std::max(std::max(extent.x, extent.y), 0.1f);
    const float margin = 1.50f;
    const float distanceForHeight = (height * margin) / (2.0f * tanHalfY);
    const float distanceForWidth = (width * margin) / (2.0f * tanHalfX);
    const float distance = std::max({4.5f, distanceForHeight, distanceForWidth});
    const float centerZ = (boundMin.z + boundMax.z) * 0.5f;

    camera.setPosition(glm::vec3(0.0f, distance, centerZ));
    camera.setRotation(270.0f, 0.0f);
}

} // namespace

CharacterPreview::CharacterPreview()
    : modelId_(allocatePreviewModelId()),
      backdropModelId_(allocatePreviewModelId()) {}

CharacterPreview::~CharacterPreview() {
    shutdown();
}

void CharacterPreview::ensureAppearanceGeosetsLoaded() {
    if (appearanceGeosetsLoaded_ || !assetManager_) {
        return;
    }

    appearanceGeosetsLoaded_ = true;
    hairGeosetMap_.clear();
    facialHairGeosetMap_.clear();

    // CharHairGeosets.dbc maps (race, sex, hairStyleId) to the group-0
    // scalp/hair submesh. Activating every group-0 submesh draws all hair
    // variants at once, which shows up as flickering magenta patches.
    if (auto chg = assetManager_->loadDBC("CharHairGeosets.dbc"); chg && chg->isLoaded()) {
        const auto* chgL = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("CharHairGeosets") : nullptr;
        for (uint32_t i = 0; i < chg->getRecordCount(); i++) {
            uint32_t raceId = chg->getUInt32(i, chgL ? (*chgL)["RaceID"] : 1);
            uint32_t sexId = chg->getUInt32(i, chgL ? (*chgL)["SexID"] : 2);
            uint32_t variation = chg->getUInt32(i, chgL ? (*chgL)["Variation"] : 3);
            uint32_t geosetId = chg->getUInt32(i, chgL ? (*chgL)["GeosetID"] : 4);
            const bool useDefaultScalp = chg->getFieldCount() > 5 && chg->getUInt32(i, 5) != 0;
            const uint32_t key = core::appearanceKey(static_cast<uint8_t>(raceId),
                                                    static_cast<uint8_t>(sexId),
                                                    static_cast<uint8_t>(variation));
            hairGeosetMap_[key] = core::hairGeosetFromDbcRow(geosetId, useDefaultScalp);
        }
        LOG_INFO("CharacterPreview: loaded ", hairGeosetMap_.size(), " hair geoset mappings");
    }

    if (auto cfh = assetManager_->loadDBC("CharacterFacialHairStyles.dbc"); cfh && cfh->isLoaded()) {
        const auto* cfhL = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("CharacterFacialHairStyles") : nullptr;
        const auto fhF = pipeline::detectFacialHairFields(cfh.get(), cfhL);
        for (uint32_t i = 0; i < cfh->getRecordCount(); i++) {
            uint32_t raceId = cfh->getUInt32(i, cfhL ? (*cfhL)["RaceID"] : 0);
            uint32_t sexId = cfh->getUInt32(i, cfhL ? (*cfhL)["SexID"] : 1);
            uint32_t variation = cfh->getUInt32(i, cfhL ? (*cfhL)["Variation"] : 2);
            const uint32_t key = core::appearanceKey(static_cast<uint8_t>(raceId),
                                                    static_cast<uint8_t>(sexId),
                                                    static_cast<uint8_t>(variation));

            FacialHairGeosets geosets;
            // Whichever columns this copy of the DBC keeps them in - see
            // detectFacialHairFields, and the same read in EntitySpawner.
            geosets.geoset100 = static_cast<uint16_t>(cfh->getUInt32(i, fhF.geoset100));
            geosets.geoset300 = static_cast<uint16_t>(cfh->getUInt32(i, fhF.geoset300));
            geosets.geoset200 = static_cast<uint16_t>(cfh->getUInt32(i, fhF.geoset200));
            facialHairGeosetMap_[key] = geosets;
        }
        LOG_INFO("CharacterPreview: loaded ", facialHairGeosetMap_.size(), " facial hair geoset mappings");
    }
}

uint16_t CharacterPreview::selectedHairScalpGeoset() const {
    const uint8_t raceId = static_cast<uint8_t>(race_);
    const uint8_t sexId = (gender_ == game::Gender::FEMALE ||
                           (gender_ == game::Gender::NONBINARY && useFemaleModel_)) ? 1u : 0u;
    return core::resolveHairScalpGeoset(hairGeosetMap_, raceId, sexId, hairStyle_);
}

std::unordered_set<uint16_t> CharacterPreview::buildBaseGeosets() {
    ensureAppearanceGeosetsLoaded();

    const uint8_t raceId = static_cast<uint8_t>(race_);
    const uint8_t sexId = (gender_ == game::Gender::FEMALE ||
                           (gender_ == game::Gender::NONBINARY && useFemaleModel_)) ? 1u : 0u;
    const uint16_t selectedHairScalp = selectedHairScalpGeoset();

    uint16_t facial100 = 1, facial200 = 1, facial300 = 1;
    auto itFacial = facialHairGeosetMap_.find(
        core::appearanceKey(raceId, sexId, static_cast<uint8_t>(facialHair_)));
    if (itFacial != facialHairGeosetMap_.end()) {
        facial100 = itFacial->second.geoset100;
        facial200 = itFacial->second.geoset200;
        facial300 = itFacial->second.geoset300;
    }

    // The same bare set the player gets. This used to be its own list and had
    // drifted: it named one of the two feet variants, so an HD model spelling
    // its feet the other way stood in the portrait without them, and it named
    // the no-cloak panel, which the HD models do not carry.
    std::unordered_set<uint16_t> activeGeosets =
        core::bareCharacterGeosets(selectedHairScalp, facial100, facial200, facial300, raceId);

    return activeGeosets;
}

bool CharacterPreview::initialize(pipeline::AssetManager* am, int width, int height) {
    assetManager_ = am;
    // If already initialized with valid resources, reuse them.
    // This avoids destroying GPU resources that may still be referenced by
    // an in-flight command buffer (compositePass recorded earlier this frame).
    if (renderTarget_ && renderTarget_->isValid() && charRenderer_ && camera_) {
        // Mark model as not loaded - loadCharacter() will handle instance cleanup
        modelLoaded_ = false;
        return true;
    }

    // Only where the view is actually being built. The render target, the
    // camera's aspect ratio and the composite are all sized from these, so
    // taking a new size while keeping a target built at the old one would put
    // every one of the three out of step with the image they are drawing into.
    if (width > 0) fboWidth_ = width;
    if (height > 0) fboHeight_ = height;

    auto* appRenderer = core::Application::getInstance().getRenderer();
    vkCtx_ = appRenderer ? appRenderer->getVkContext() : nullptr;
    VkDescriptorSetLayout perFrameLayout = appRenderer ? appRenderer->getPerFrameSetLayout() : VK_NULL_HANDLE;

    if (!vkCtx_ || perFrameLayout == VK_NULL_HANDLE) {
        LOG_ERROR("CharacterPreview: no VkContext or perFrameLayout available");
        return false;
    }

    // Create off-screen render target first (need its render pass for pipeline creation)
    createFBO();
    if (!renderTarget_ || !renderTarget_->isValid()) {
        LOG_ERROR("CharacterPreview: failed to create off-screen render target");
        return false;
    }

    // Share a single off-screen CharacterRenderer across previews with matching MSAA.
    charRenderer_ = appRenderer->getOrCreatePreviewCharacterRenderer(
        am, renderTarget_->getRenderPass(), renderTarget_->getSampleCount());
    if (!charRenderer_) {
        LOG_ERROR("CharacterPreview: failed to acquire preview CharacterRenderer");
        return false;
    }

    camera_ = std::make_unique<Camera>();
    // Portrait-style camera: WoW Z-up coordinate system
    // Model at origin, camera positioned along +Y looking toward -Y
    camera_->setFov(30.0f);
    camera_->setAspectRatio(static_cast<float>(fboWidth_) / static_cast<float>(fboHeight_));
    // Pull camera back far enough to see full body + head with margin
    camera_->setPosition(glm::vec3(0.0f, 4.5f, 0.9f));
    camera_->setRotation(270.0f, 0.0f);

    LOG_INFO("CharacterPreview initialized (", fboWidth_, "x", fboHeight_, ")");
    return true;
}

void CharacterPreview::queryHeadBoneZ() {
    modelHeadZ_ = 0.0f;
    if (charRenderer_ && instanceId_ > 0) {
        float headZ = 0.0f;
        if (charRenderer_->getInstanceKeyBonePivotZ(instanceId_, kKeyBoneHead, headZ)) {
            modelHeadZ_ = headZ;
        }
    }
}

void CharacterPreview::ensurePreviewM2Renderer() {
    if (previewM2Renderer_ || !vkCtx_ || !renderTarget_ || !renderTarget_->isValid()) return;
    auto* appRenderer = core::Application::hasInstance()
        ? core::Application::getInstance().getRenderer()
        : nullptr;
    VkDescriptorSetLayout perFrameLayout = appRenderer ? appRenderer->getPerFrameSetLayout() : VK_NULL_HANDLE;
    if (perFrameLayout == VK_NULL_HANDLE) return;

    auto m2 = std::make_unique<M2Renderer>();
    m2->setRenderTargetOverride(renderTarget_->getRenderPass(), renderTarget_->getSampleCount());
    if (!m2->initialize(vkCtx_, perFrameLayout, assetManager_)) {
        LOG_ERROR("CharacterPreview: failed to initialize preview M2Renderer for particle/ribbon emitters");
        return;
    }
    previewM2Renderer_ = std::move(m2);
}

void CharacterPreview::shutdownPreviewM2Renderer() {
    if (!previewM2Renderer_) return;
    if (charRenderer_) {
        charRenderer_->clearEmittersForTarget(previewM2Renderer_.get());
    }
    previewM2Renderer_->shutdown();
    previewM2Renderer_.reset();
}

void CharacterPreview::releasePreviewInstances() {
    shutdownPreviewM2Renderer();
    if (charRenderer_ && charRenderer_->isInitialized()) {
        if (instanceId_ > 0) charRenderer_->removeInstance(instanceId_);
        if (backdropInstanceId_ > 0) charRenderer_->removeInstance(backdropInstanceId_);
        if (modelId_ > 0) charRenderer_->unloadModelIfUnused(modelId_);
        if (backdropModelId_ > 0) charRenderer_->unloadModelIfUnused(backdropModelId_);
        for (const auto& [assetKey, id] : previewModelIds_) {
            (void)assetKey;
            charRenderer_->unloadModelIfUnused(id);
        }
    }
    previewModelIds_.clear();
    instanceId_ = 0;
    backdropInstanceId_ = 0;
    backdropRace_ = -1;
}

void CharacterPreview::shutdown() {
    // Unregister from renderer before destroying resources
    auto* appRenderer = core::Application::hasInstance()
        ? core::Application::getInstance().getRenderer()
        : nullptr;
    if (appRenderer) appRenderer->unregisterPreview(this);

    releasePreviewInstances();
    charRenderer_.reset();
    camera_.reset();
    destroyFBO();
    vkCtx_ = nullptr;
    modelLoaded_ = false;
    compositeRendered_ = false;
}

void CharacterPreview::createFBO() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator allocator = vkCtx_->getAllocator();

    // 1. Create off-screen render target with depth
    // WOWEE_PREVIEW_MSAA=1|2|4|8 overrides the preview's own sample count. A
    // diagnostic for the NVIDIA device loss at character select (#154), which
    // needs scene MSAA on and a draw into this 4x pass: it separates "the
    // preview's multisampling" from "the scene's".
    static const VkSampleCountFlagBits previewSamples = [] {
        const char* v = std::getenv("WOWEE_PREVIEW_MSAA");
        if (!v || !*v) return VK_SAMPLE_COUNT_4_BIT;
        switch (std::atoi(v)) {
            case 1: return VK_SAMPLE_COUNT_1_BIT;
            case 2: return VK_SAMPLE_COUNT_2_BIT;
            case 8: return VK_SAMPLE_COUNT_8_BIT;
            default: return VK_SAMPLE_COUNT_4_BIT;
        }
    }();
    if (previewSamples != VK_SAMPLE_COUNT_4_BIT) {
        LOG_WARNING("CharacterPreview: WOWEE_PREVIEW_MSAA - ", static_cast<int>(previewSamples),
                    "x instead of 4x");
    }
    renderTarget_ = std::make_unique<VkRenderTarget>();
    if (!renderTarget_->create(*vkCtx_, fboWidth_, fboHeight_, VK_FORMAT_R8G8B8A8_UNORM, true,
                               previewSamples)) {
        LOG_ERROR("CharacterPreview: failed to create render target");
        renderTarget_.reset();
        return;
    }

    // 1b. Transition the color image from UNDEFINED to SHADER_READ_ONLY_OPTIMAL
    // so that ImGui::Image doesn't sample an image in UNDEFINED layout before
    // the first compositePass runs.
    {
        VkCommandBuffer cmd = vkCtx_->beginSingleTimeCommands();
        VkImageMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = renderTarget_->getColorImage();
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkDependencyInfo barrierDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        barrierDep.dependencyFlags = 0;
        barrierDep.imageMemoryBarrierCount = 1;
        barrierDep.pImageMemoryBarriers = &barrier;
        cmdPipelineBarrier2(cmd, barrierDep);
        vkCtx_->endSingleTimeCommands(cmd);
    }

    // 2. Create 1x1 dummy depth texture (shadow map placeholder, depth=1.0 = no shadow).
    //    Must be a depth format for sampler2DShadow compatibility.
    {
        VkImageCreateInfo imgCI{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imgCI.imageType = VK_IMAGE_TYPE_2D;
        imgCI.format = VK_FORMAT_D16_UNORM;
        imgCI.extent = {.width = 1, .height = 1, .depth = 1};
        imgCI.mipLevels = 1;
        imgCI.arrayLayers = 1;
        imgCI.samples = VK_SAMPLE_COUNT_1_BIT;
        imgCI.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgCI.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocCI{};
        allocCI.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateImage(vkCtx_->getAllocator(), &imgCI, &allocCI,
                &dummyShadowImage_, &dummyShadowAlloc_, nullptr) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create dummy shadow image");
            return;
        }
        VkImageViewCreateInfo viewCI{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewCI.image = dummyShadowImage_;
        viewCI.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewCI.format = VK_FORMAT_D16_UNORM;
        viewCI.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
        if (vkCreateImageView(device, &viewCI, nullptr, &dummyShadowView_) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create dummy shadow image view");
            return;
        }
        // Clear to depth 1.0 and transition to shader-read layout
        vkCtx_->immediateSubmit([&](VkCommandBuffer cmd) {
            VkImageMemoryBarrier2 toTransfer{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            toTransfer.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            toTransfer.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
            toTransfer.image = dummyShadowImage_;
            toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toTransfer.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
            toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            VkDependencyInfo toTransferDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            toTransferDep.dependencyFlags = 0;
            toTransferDep.imageMemoryBarrierCount = 1;
            toTransferDep.pImageMemoryBarriers = &toTransfer;
            cmdPipelineBarrier2(cmd, toTransferDep);
            VkClearDepthStencilValue clearVal{.depth = 1.0f, .stencil = 0};
            VkImageSubresourceRange range{.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
            vkCmdClearDepthStencilImage(cmd, dummyShadowImage_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearVal, 1, &range);
            VkImageMemoryBarrier2 toRead{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            toRead.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
            toRead.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            toRead.image = dummyShadowImage_;
            toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRead.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
            toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            VkDependencyInfo toReadDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            toReadDep.dependencyFlags = 0;
            toReadDep.imageMemoryBarrierCount = 1;
            toReadDep.pImageMemoryBarriers = &toRead;
            cmdPipelineBarrier2(cmd, toReadDep);
        });
    }

    // 3. Create descriptor pool for per-frame sets (2 UBO + 2 shadow + 2 fog volume)
    {
        VkDescriptorPoolSize sizes[2]{};
        sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        sizes[0].descriptorCount = MAX_FRAMES;
        sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sizes[1].descriptorCount = MAX_FRAMES * 4;

        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_FRAMES;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &previewDescPool_) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create descriptor pool");
            return;
        }
    }

    // 4. Create per-frame UBOs and descriptor sets
    auto* appRenderer = core::Application::getInstance().getRenderer();
    VkDescriptorSetLayout perFrameLayout = appRenderer->getPerFrameSetLayout();

    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        // Create mapped UBO
        VkBufferCreateInfo bufInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufInfo.size = sizeof(GPUPerFrameData);
        bufInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

        VmaAllocationCreateInfo allocInfo{};
        allocInfo.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

        VmaAllocationInfo mapInfo{};
        if (vmaCreateBuffer(allocator, &bufInfo, &allocInfo,
                &previewUBO_[i], &previewUBOAlloc_[i], &mapInfo) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create UBO ", i);
            return;
        }
        previewUBOMapped_[i] = mapInfo.pMappedData;

        // Allocate descriptor set
        VkDescriptorSetAllocateInfo setAlloc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        setAlloc.descriptorPool = previewDescPool_;
        setAlloc.descriptorSetCount = 1;
        setAlloc.pSetLayouts = &perFrameLayout;
        if (vkAllocateDescriptorSets(device, &setAlloc, &previewPerFrameSet_[i]) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to allocate descriptor set ", i);
            return;
        }

        // Write UBO binding (0) and shadow sampler binding (1) using dummy white texture
        VkDescriptorBufferInfo descBuf{};
        descBuf.buffer = previewUBO_[i];
        descBuf.offset = 0;
        descBuf.range = sizeof(GPUPerFrameData);

        VkDescriptorImageInfo shadowImg{};
        // sampler is ignored: this set comes from the renderer's per-frame
        // layout, where binding 1 declares an immutable comparison sampler.
        shadowImg.imageView = dummyShadowView_;
        shadowImg.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        // Binding 2 is the fog volume, which a portrait has no air for: the
        // renderer's neutral one, with the block's switch left at zero. Its
        // sampler is immutable in the layout, like binding 1's.
        VkDescriptorImageInfo fogImg{};
        fogImg.imageView = appRenderer->getNeutralFogVolumeView();
        fogImg.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        // Bindings 3 and 4 are the world's ray traced lighting; the neutral
        // image, with the block's switch left at zero.
        VkDescriptorImageInfo rtImg{};
        rtImg.imageView = appRenderer->getNeutralRtLightingView();
        rtImg.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet writes[5]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = previewPerFrameSet_[i];
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].pBufferInfo = &descBuf;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = previewPerFrameSet_[i];
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1].pImageInfo = &shadowImg;
        writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[2].dstSet = previewPerFrameSet_[i];
        writes[2].dstBinding = 2;
        writes[2].descriptorCount = 1;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[2].pImageInfo = &fogImg;
        for (uint32_t b = 3; b <= 4; ++b) {
            writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[b].dstSet = previewPerFrameSet_[i];
            writes[b].dstBinding = b;
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[b].pImageInfo = &rtImg;
        }

        vkUpdateDescriptorSets(device, 5, writes, 0, nullptr);
    }

    // 5. Register the color attachment as an ImGui texture
    imguiTextureId_ = ImGui_ImplVulkan_AddTexture(
        renderTarget_->getSampler(),
        renderTarget_->getColorImageView(),
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    LOG_INFO("CharacterPreview: off-screen FBO created (", fboWidth_, "x", fboHeight_, ")");
}

void CharacterPreview::destroyFBO() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator allocator = vkCtx_->getAllocator();
    if (device == VK_NULL_HANDLE) {
        vkCtx_ = nullptr;
        return;
    }

    // Frames still in flight may sample this target and use these buffers and
    // descriptors. Freeing them under the GPU lost the device (13:13:52, a
    // preview destroyed when an addon model frame was unbound). Previews are
    // torn down rarely, so a full wait is cheap enough.
    if (renderTarget_ || imguiTextureId_ || previewDescPool_) {
        const VkResult idle = vkDeviceWaitIdle(device);
        if (idle != VK_SUCCESS) LOG_ERROR("CharacterPreview: vkDeviceWaitIdle failed: ", static_cast<int>(idle));
    }

    if (imguiTextureId_) {
        removeImGuiTexture(imguiTextureId_);
        imguiTextureId_ = VK_NULL_HANDLE;
    }

    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        destroy(allocator, previewUBO_[i], previewUBOAlloc_[i]);
    }

    destroy(device, previewDescPool_);

    if (dummyShadowView_) { vkDestroyImageView(device, dummyShadowView_, nullptr); dummyShadowView_ = VK_NULL_HANDLE; }
    if (dummyShadowImage_) { vmaDestroyImage(allocator, dummyShadowImage_, dummyShadowAlloc_); dummyShadowImage_ = VK_NULL_HANDLE; dummyShadowAlloc_ = VK_NULL_HANDLE; }

    if (renderTarget_) {
        renderTarget_->destroy(device, allocator);
        renderTarget_.reset();
    }
}

bool CharacterPreview::loadCharacter(game::Race race, game::Gender gender,
                                      uint8_t skin, uint8_t face,
                                      uint8_t hairStyle, uint8_t hairColor,
                                      uint8_t facialHair, bool useFemaleModel,
                                      uint8_t textureRace, uint8_t textureSex) {
    if (!charRenderer_ || !assetManager_ || !assetManager_->isInitialized()) {
        return false;
    }

    // Remove existing instance via CharacterRenderer's frame-deferred cleanup;
    // allocate a fresh modelId_ so any in-flight draw of the old model finishes
    // without blocking the main thread on vkDeviceWaitIdle.
    if (instanceId_ > 0) {
        charRenderer_->removeInstance(instanceId_);
        if (modelId_ > 0) charRenderer_->unloadModelIfUnused(modelId_);
        for (const auto& [assetKey, id] : previewModelIds_) {
            (void)assetKey;
            charRenderer_->unloadModelIfUnused(id);
        }
        previewModelIds_.clear();
        instanceId_ = 0;
        modelLoaded_ = false;
    }
    modelId_ = allocatePreviewModelId();

    std::string m2Path = game::getPlayerModelPath(race, gender, useFemaleModel);

    auto m2Data = assetManager_->readFile(m2Path);
    if (m2Data.empty()) {
        LOG_WARNING("CharacterPreview: failed to read M2: ", m2Path);
        return false;
    }

    auto model = pipeline::M2Loader::load(m2Data);
    if (model.name.empty()) model.name = m2Path;

    // M2 version 264+ (WotLK) stores submesh/bone data in external .skin files.
    // Earlier versions (Classic ≤256, TBC ≤263) have skin data embedded in the M2.
    std::string skinPath = pipeline::skinPathForM2(m2Path);
    auto skinData = assetManager_->readFile(skinPath);
    if (!skinData.empty() && model.version >= 264) {
        pipeline::M2Loader::loadSkin(skinData, model);
    }

    if (!model.isValid()) {
        LOG_WARNING("CharacterPreview: invalid model: ", m2Path);
        return false;
    }

    if (camera_) {
        glm::vec3 frameMin = model.boundMin;
        glm::vec3 frameMax = model.boundMax;
        if (!model.vertices.empty()) {
            glm::vec3 tightMin(std::numeric_limits<float>::max());
            glm::vec3 tightMax(-std::numeric_limits<float>::max());
            for (const auto& v : model.vertices) {
                if (!isFiniteVec3(v.position)) continue;
                tightMin = glm::min(tightMin, v.position);
                tightMax = glm::max(tightMax, v.position);
            }
            if (tightMin.x <= tightMax.x && tightMin.y <= tightMax.y && tightMin.z <= tightMax.z) {
                frameMin = tightMin;
                frameMax = tightMax;
            }
        }
        frameCameraForModelBounds(*camera_, frameMin, frameMax);
        modelBoundMinZ_ = frameMin.z;
        modelBoundMaxZ_ = frameMax.z;
        // The head bone needs an instance to read from, and the instance is
        // created further down - the read that used to live here always ran
        // with instanceId_ == 0 (the old instance is removed above) and found
        // nothing, which is how head=0 landed in every framing log. It is
        // read after createInstance instead.
        modelHeadZ_ = 0.0f;
        fullBodyDistance_ = camera_->getPosition().y;
        // Player M2s carry the same type-0 portrait camera as creatures.
        // Use authored framing rather than a generic head-bone distance.
        modelFrameCameraValid_ = false;
        for (const auto& cam : model.cameras) {
            if (cam.type != 1) continue;
            if (!isFiniteVec3(cam.positionBase) || !isFiniteVec3(cam.targetBase) ||
                !(cam.fov > 0.0f)) {
                LOG_ERROR("CharacterPreview: invalid player character-sheet camera: ", m2Path);
                return false;
            }
            modelFrameCameraPos_ = cam.positionBase;
            modelFrameCameraTarget_ = cam.targetBase;
            modelFrameCameraFov_ = cam.fov;
            modelFrameCameraValid_ = true;
            break;
        }
        portraitCameraValid_ = false;
        for (const auto& cam : model.cameras) {
            if (cam.type != 0) continue;
            if (!isFiniteVec3(cam.positionBase) || !isFiniteVec3(cam.targetBase)) {
                LOG_ERROR("CharacterPreview: invalid player portrait camera: ", m2Path);
                return false;
            }
            portraitCameraPos_ = cam.positionBase;
            portraitCameraTarget_ = cam.targetBase;
            portraitCameraFovDegrees_ = glm::degrees(cam.fov);
            portraitCameraValid_ = true;
            break;
        }
    }

    // Look up CharSections.dbc for all appearance textures
    uint32_t targetRaceId = (textureRace != 0)
        ? static_cast<uint32_t>(textureRace)
        : static_cast<uint32_t>(race);
    uint32_t targetSexId = (textureRace != 0 && textureSex <= 1)
        ? static_cast<uint32_t>(textureSex)
        : ((gender == game::Gender::FEMALE ||
            (gender == game::Gender::NONBINARY && useFemaleModel)) ? 1u : 0u);

    pipeline::CharacterSectionTextures sections;
    std::string hairScalpPath;
    std::vector<pipeline::SkinLayer> underwearPaths;
    bodySkinPath_.clear();
    baseLayers_.clear();

    auto charSectionsDbc = assetManager_->loadDBC("CharSections.dbc");
    if (charSectionsDbc) {
        const auto* csL = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
        const auto csF = pipeline::detectCharSectionsFields(charSectionsDbc.get(), csL);

        // The one reader, in pipeline/char_sections.hpp. This copy had no
        // fallback for a face the table does not carry - a character created
        // with a face number that has no row simply had no face - and it
        // matched the skin and underwear rows on variation 0, which the other
        // readers do not, so a table that numbers those rows any other way
        // found nothing here and everything there.
        pipeline::CharacterAppearance who;
        who.raceId = targetRaceId;
        who.sexId = targetSexId;
        who.skinId = static_cast<uint8_t>(skin);
        who.faceId = static_cast<uint8_t>(face);
        who.hairStyleId = static_cast<uint8_t>(hairStyle);
        who.hairColorId = static_cast<uint8_t>(hairColor);
        who.facialHairId = static_cast<uint8_t>(facialHair);

        sections = pipeline::resolveCharacterSections(
            charSectionsDbc.get(), csF, who,
            [](const std::string& path, void* ctx) {
                return static_cast<pipeline::AssetManager*>(ctx)->fileExists(path);
            },
            assetManager_);

        bodySkinPath_   = sections.bodySkin;
        skinExtraPath_  = sections.skinExtra;
        hairScalpPath   = sections.hair;
        underwearPaths  = sections.underwear;

        LOG_INFO("CharSections lookup: skin=",
                 bodySkinPath_.empty() ? "(not found)" : bodySkinPath_,
                 " face=", sections.haveFace
                     ? (sections.exactFace ? sections.faceLower : sections.faceLower + " (nearest)")
                     : "(not found)",
                 " hair=", sections.haveHair ? hairScalpPath : "(not found)",
                 " underwear=", underwearPaths.size(), " textures");
    } else {
        LOG_WARNING("CharSections.dbc not loaded - no character textures");
    }

    // Assign texture filenames on model before GPU upload
    // pipeline/char_sections.hpp fills the runtime slots. This copy still
    // guarded types 1 and 6 with "only if the slot is empty", which is the trap
    // the skin-extra slot was already fixed for: a name in a runtime slot is not
    // a filename, and 'Ohren' is what a model in the wild puts there.
    {
        pipeline::CharacterSectionTextures resolved;
        resolved.bodySkin  = bodySkinPath_;
        resolved.skinExtra = skinExtraPath_;
        resolved.hair      = hairScalpPath;
        resolved.underwear = underwearPaths;
        // The race folder is the second component of the model path:
        // Character\Human\Female\HumanFemale.m2 -> Human. Taken from the path
        // rather than restated, so the two cannot disagree.
        std::string raceFolder;
        {
            const size_t first = m2Path.find('\\');
            const size_t second = (first == std::string::npos)
                ? std::string::npos : m2Path.find('\\', first + 1);
            if (first != std::string::npos && second != std::string::npos) {
                raceFolder = m2Path.substr(first + 1, second - first - 1);
            }
        }
        pipeline::applyCharacterTextures(model, resolved, raceFolder);
    }

    // Load external .anim files for sequences that store keyframes outside the M2.
    // Flag 0x20 = embedded data; when clear, animation lives in {ModelName}{SeqID}-{Var}.anim
    pipeline::loadExternalAnimations(*assetManager_, m2Path, m2Data, model);

    if (!charRenderer_->loadModel(model, modelId_)) {
        LOG_WARNING("CharacterPreview: failed to load model to GPU");
        return false;
    }
    // Composite body skin + face + scalp + facial hair + underwear overlays
    if (!bodySkinPath_.empty()) {
        // Cache for later equipment compositing.
        // Keep baseLayers_ without the base skin (compositeWithRegions takes basePath separately).
        pipeline::appendFaceOverlayLayers(baseLayers_, sections);
        for (const auto& up : underwearPaths) baseLayers_.push_back(up);

        std::vector<pipeline::SkinLayer> layers{{bodySkinPath_, pipeline::SkinRegion::FullAtlas}};
        for (const auto& bl : baseLayers_) {
            layers.push_back(bl);
        }

        if (layers.size() > 1) {
            VkTexture* compositeTex = charRenderer_->compositeTextures(layers);
            if (compositeTex != nullptr) {
                for (size_t ti = 0; ti < model.textures.size(); ti++) {
                    if (model.textures[ti].type == 1) {
                        charRenderer_->setModelTexture(modelId_, static_cast<uint32_t>(ti), compositeTex);
                        break;
                    }
                }
            }
        } else {
            // Single layer (body skin only, no face/underwear overlays) - load directly
            VkTexture* skinTex = charRenderer_->loadTexture(bodySkinPath_);
            if (skinTex != nullptr) {
                for (size_t ti = 0; ti < model.textures.size(); ti++) {
                    if (model.textures[ti].type == 1) {
                        charRenderer_->setModelTexture(modelId_, static_cast<uint32_t>(ti), skinTex);
                        break;
                    }
                }
            }
        }
    }

    // If hair scalp texture was found, ensure it's loaded for type-6 slot
    if (!hairScalpPath.empty()) {
        VkTexture* hairTex = charRenderer_->loadTexture(hairScalpPath);
        if (hairTex != nullptr) {
            for (size_t ti = 0; ti < model.textures.size(); ti++) {
                if (model.textures[ti].type == 6) {
                    charRenderer_->setModelTexture(modelId_, static_cast<uint32_t>(ti), hairTex);
                    break;
                }
            }
        }
    }

    // Bind Skin Extra texture on GPU (type-8 slot: Tauren mane/tail/fur, Naga
    // fins/scales, HD head detail). CharacterRenderer::loadModel leaves all
    // replaceable (type != 0) slots unbound until bound here.
    {
        pipeline::CharacterSectionTextures resolved;
        resolved.bodySkin = bodySkinPath_;
        resolved.skinExtra = skinExtraPath_;
        resolved.underwear = underwearPaths;
        const std::string extraPath = pipeline::resolveSkinExtraTexture(resolved);
        if (!extraPath.empty()) {
            VkTexture* extraTex = charRenderer_->loadTexture(extraPath);
            if (extraTex != nullptr) {
                for (size_t ti = 0; ti < model.textures.size(); ti++) {
                    if (model.textures[ti].type == 8) {
                        charRenderer_->setModelTexture(modelId_, static_cast<uint32_t>(ti), extraTex);
                    }
                }
            }
        }
    }

    // Create instance at origin with current yaw
    instanceId_ = charRenderer_->createInstance(modelId_,
        glm::vec3(0.0f, 0.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, glm::radians(modelYaw_)),
        1.0f);

    if (instanceId_ == 0) {
        LOG_WARNING("CharacterPreview: failed to create instance");
        return false;
    }
    queryHeadBoneZ();

    // The head bone, read where the instance exists to read it from. Face
    // framing aims at this; without it every model fell back to 82% of its
    // bounding-box height, which is a few centimetres off for most races and
    // a head-length off for the short ones.
    {
        float headZ = 0.0f;
        if (charRenderer_->getInstanceKeyBonePivotZ(instanceId_, kKeyBoneHead, headZ)) {
            modelHeadZ_ = headZ;
        }
    }

    // Cache core appearance before geoset selection; the DBC resolver uses it.
    raceKnown_ = true;
    race_ = race;
    gender_ = gender;
    useFemaleModel_ = useFemaleModel;
    hairStyle_ = hairStyle;
    facialHair_ = facialHair;

    std::unordered_set<uint16_t> activeGeosets = buildBaseGeosets();
    charRenderer_->setActiveGeosets(instanceId_, activeGeosets);

    // Play idle animation (Stand = animation ID 0)
    charRenderer_->playAnimation(instanceId_, rendering::anim::STAND, true);

    // Cache the type-1 texture slot index so applyEquipment can update it.
    skinTextureSlotIndex_ = 0;
    for (size_t ti = 0; ti < model.textures.size(); ti++) {
        if (model.textures[ti].type == 1) {
            skinTextureSlotIndex_ = static_cast<uint32_t>(ti);
            break;
        }
    }

    modelLoaded_ = true;
    loadRacialBackdrop(race);
    LOG_INFO("CharacterPreview: loaded ", m2Path,
             " skin=", static_cast<int>(skin), " face=", static_cast<int>(face),
             " hair=", static_cast<int>(hairStyle), " hairColor=", static_cast<int>(hairColor),
             " facial=", static_cast<int>(facialHair));
    return true;
}

bool CharacterPreview::applyEquipment(const std::vector<game::EquipmentItem>& equipment,
                                      const pipeline::GuildTabardEmblem* guildTabard) {
    if (!modelLoaded_ || instanceId_ == 0 || !charRenderer_ || !assetManager_ || !assetManager_->isInitialized()) {
        return false;
    }

    // Weapons first, and unconditionally: they depend on nothing below, while the
    // geoset/skin work that follows bails out early on characters whose body skin
    // could not be composited. Attaching last meant those characters showed no
    // weapon at all - and kept the previously selected character's weapon and
    // enchant, since detaching happens here too.
    attachWeapons(equipment);

    charRenderer_->clearTextureSlotOverride(instanceId_, static_cast<uint16_t>(skinTextureSlotIndex_));
    charRenderer_->setGroupTextureOverride(instanceId_, 15, nullptr);

    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc || !displayInfoDbc->isLoaded()) {
        LOG_WARNING("applyEquipment: ItemDisplayInfo.dbc not loaded");
        return false;
    }

    auto hasInvType = [&](std::initializer_list<uint8_t> types) -> bool {
        for (const auto& it : equipment) {
            if (it.displayModel == 0) continue;
            for (uint8_t t : types) {
                if (it.inventoryType == t) return true;
            }
        }
        return false;
    };

    auto findDisplayId = [&](std::initializer_list<uint8_t> types) -> uint32_t {
        for (const auto& it : equipment) {
            if (it.displayModel == 0) continue;
            for (uint8_t t : types) {
                if (it.inventoryType == t) return it.displayModel;
            }
        }
        return 0;
    };

    const auto* idiL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
    const uint32_t geosetGroup1Field = idiL ? (*idiL)["GeosetGroup1"] : 7u;
    const uint32_t geosetGroup3Field = idiL ? (*idiL)["GeosetGroup3"] : 9u;

    auto getGeosetGroup = [&](uint32_t displayInfoId, uint32_t fieldIdx) -> uint32_t {
        if (displayInfoId == 0) return 0;
        int32_t recIdx = displayInfoDbc->findRecordById(displayInfoId);
        if (recIdx < 0) return 0;
        return displayInfoDbc->getUInt32(static_cast<uint32_t>(recIdx), fieldIdx);
    };

    // --- Geosets ---
    // M2 geoset IDs encode body part group × 100 + variant (e.g., 801 = group 8
    // (sleeves) variant 1, 1301 = group 13 (pants) variant 1). ItemDisplayInfo.dbc
    // provides the variant offset per equipped item; base IDs are per-group constants.
    std::unordered_set<uint16_t> geosets = buildBaseGeosets();

    std::unordered_set<uint16_t> modelGeosets;
    if (const auto* modelData = charRenderer_->getModelData(modelId_)) {
        for (const auto& batch : modelData->batches) {
            modelGeosets.insert(batch.submeshId);
        }
    }

    const uint32_t geosetGroup2Field = geosetGroup1Field + 1;
    core::PlayerEquipmentGeosetInput equipInput;
    {
        uint32_t did = findDisplayId({5, 20});
        if (did == 0) did = findDisplayId({4});
        equipInput.chestGG1 = getGeosetGroup(did, geosetGroup1Field);
        equipInput.chestGG2 = getGeosetGroup(did, geosetGroup2Field);
        equipInput.chestGG3 = getGeosetGroup(did, geosetGroup3Field);
    }
    equipInput.wristsGG1 = getGeosetGroup(findDisplayId({9}), geosetGroup1Field);
    {
        const uint32_t did = findDisplayId({7});
        equipInput.legsGG1 = getGeosetGroup(did, geosetGroup1Field);
        equipInput.legsGG2 = getGeosetGroup(did, geosetGroup2Field);
        equipInput.legsGG3 = getGeosetGroup(did, geosetGroup3Field);
    }
    equipInput.bootsGG1  = getGeosetGroup(findDisplayId({8}), geosetGroup1Field);
    equipInput.glovesGG1 = getGeosetGroup(findDisplayId({10}), geosetGroup1Field);
    equipInput.beltGG1   = getGeosetGroup(findDisplayId({6}), geosetGroup1Field);
    equipInput.hasCape   = hasInvType({16});
    equipInput.capeGG1   = getGeosetGroup(findDisplayId({16}), geosetGroup1Field);
    equipInput.hasTabard = hasInvType({19});
    equipInput.tabardGG1 = getGeosetGroup(findDisplayId({19}), geosetGroup1Field);

    core::applyPlayerEquipmentGeosets(geosets, modelGeosets, equipInput);

    core::hideGeosetGroups(geosets, core::helmHiddenGeosetGroups(
        *assetManager_, findDisplayId({1}), static_cast<uint8_t>(race_),
        static_cast<uint8_t>(gender_)));

    charRenderer_->setActiveGeosets(instanceId_, geosets);

    // --- Textures (equipment overlays onto body skin) ---
    if (bodySkinPath_.empty()) return true; // geosets applied, but can't composite


    // Texture component region fields - use DBC layout when available, fall back to binary offsets.
    uint32_t texRegionFields[8];
    pipeline::getItemDisplayInfoTextureFields(*displayInfoDbc, idiL, texRegionFields);

    std::vector<std::pair<int, std::string>> regionLayers;
    regionLayers.reserve(32);

    const bool legsHasSkirt = equipInput.legsGG3 > 0;
    auto textureEquipment = equipment;
    // Chest/robes cover the lower-body texture supplied by leggings and boots;
    // leg-slot kilts (legsGG3 > 0) cover boot shins the same way.
    std::stable_sort(textureEquipment.begin(), textureEquipment.end(), [legsHasSkirt](const auto& a, const auto& b) {
        return core::equipmentTextureLayer(a.inventoryType, legsHasSkirt) <
               core::equipmentTextureLayer(b.inventoryType, legsHasSkirt);
    });
    for (const auto& it : textureEquipment) {
        if (it.displayModel == 0) continue;
        int32_t recIdx = displayInfoDbc->findRecordById(it.displayModel);
        if (recIdx < 0) continue;

        bool appendedCustomTabard = false;
        for (int region = 0; region < 8; region++) {
            if (!pipeline::itemPaintsRegion(it.inventoryType, region)) continue;
            std::string texName = displayInfoDbc->getString(static_cast<uint32_t>(recIdx), texRegionFields[region]);
            if (texName.empty()) continue;

            if (it.inventoryType == 19 && guildTabard && guildTabard->isValid() &&
                pipeline::isGuildTabardTextureName(texName)) {
                if (!appendedCustomTabard) {
                    pipeline::appendGuildTabardRegionLayers(regionLayers, *guildTabard);
                    appendedCustomTabard = true;
                }
                continue;
            }

            const std::string fullPath = pipeline::resolveItemRegionTexture(
                *assetManager_, region, texName, gender_ == game::Gender::FEMALE);
            if (fullPath.empty()) continue;
            regionLayers.emplace_back(region, fullPath);
        }
    }

    if (!regionLayers.empty()) {
        VkTexture* newTex = charRenderer_->compositeWithRegions(bodySkinPath_, baseLayers_, regionLayers);
        if (newTex != nullptr) {
            charRenderer_->setTextureSlotOverride(instanceId_, static_cast<uint16_t>(skinTextureSlotIndex_), newTex);
        }
    }

    // Cloak texture (group 15) is separate from body compositing.
    if (hasInvType({16})) {
        uint32_t capeDisplayId = findDisplayId({16});
        if (capeDisplayId != 0) {
            int32_t capeRecIdx = displayInfoDbc->findRecordById(capeDisplayId);
            if (capeRecIdx >= 0) {
                std::vector<std::string> capeNames;
                auto addName = [&](const std::string& n) {
                    if (!n.empty() && std::find(capeNames.begin(), capeNames.end(), n) == capeNames.end()) {
                        capeNames.push_back(n);
                    }
                };
                std::string leftName = displayInfoDbc->getString(static_cast<uint32_t>(capeRecIdx), 3);
                std::string rightName = displayInfoDbc->getString(static_cast<uint32_t>(capeRecIdx), 4);
                if (gender_ == game::Gender::FEMALE) {
                    addName(rightName);
                    addName(leftName);
                } else {
                    addName(leftName);
                    addName(rightName);
                }

                // pipeline/item_textures.hpp knows where a cape's art is and
                // in what order to try for it.
                std::vector<std::string> candidates;
                for (const auto& nameRaw : capeNames) {
                    for (auto& c : pipeline::capeTextureCandidates(
                             nameRaw, gender_ == game::Gender::FEMALE)) {
                        if (std::find(candidates.begin(), candidates.end(), c) == candidates.end()) {
                            candidates.push_back(std::move(c));
                        }
                    }
                }
                VkTexture* whiteTex = charRenderer_->loadTexture("");
                for (const auto& c : candidates) {
                    VkTexture* capeTex = charRenderer_->loadTexture(c);
                    if (capeTex != nullptr && capeTex != whiteTex) {
                        // Bind only type-2 (Object Skin) slots; group 15 also carries
                        // non-cape batches such as TaurenMale's tail (type 8) and
                        // ScourgeMale's exposed spine (type 1).
                        if (const auto* md = charRenderer_->getModelData(modelId_)) {
                            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                                if (md->textures[ti].type == 2) {
                                    charRenderer_->setTextureSlotOverride(instanceId_, static_cast<uint16_t>(ti), capeTex);
                                }
                            }
                        }
                        break;
                    }
                }
            }
        }
    } else {
        if (const auto* md = charRenderer_->getModelData(modelId_)) {
            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                if (md->textures[ti].type == 2) {
                    charRenderer_->clearTextureSlotOverride(instanceId_, static_cast<uint16_t>(ti));
                }
            }
        }
    }

    return true;
}

/// Any model, by path, with none of the appearance work.
///
/// loadCharacter builds a player: a race model, a composited skin, geosets
/// chosen from hair and facial hair, underwear. A creature is none of that -
/// its M2 names its own textures and has no geoset choices to make - so this
/// is the same three steps with the middle two thirds left out: read the M2,
/// frame the camera on its bounds, hand it to the renderer and stand it up.
///
/// The renderer is the one that already draws every unit in the world, so a
/// creature model needs nothing here that the world does not already do.
bool CharacterPreview::setBakedSkin(const std::string& bakePath) {
    if (!charRenderer_ || instanceId_ == 0 || bakePath.empty()) return false;
    // A bake is only right for the model it was baked for. Where an asset pack
    // has put an HD character model under a display, the bake knows nothing
    // about its face and the table is the better answer - the same rule, and
    // the same vertex ceiling, the world spawner applies.
    constexpr size_t kShippedCharacterVertexCeiling = 12000;
    if (const auto* md = charRenderer_->getModelData(modelId_)) {
        if (md->vertices.size() > kShippedCharacterVertexCeiling) return false;
    }
    VkTexture* tex = charRenderer_->loadTexture(bakePath);
    if (!tex) return false;
    charRenderer_->setTextureSlotOverride(
        instanceId_, static_cast<uint16_t>(skinTextureSlotIndex_), tex);
    return true;
}

bool CharacterPreview::loadCreature(
        const std::string& m2Path,
        const std::vector<std::pair<uint32_t, std::string>>& skins) {
    if (!charRenderer_ || !assetManager_ || !assetManager_->isInitialized()) {
        return false;
    }
    if (m2Path.empty()) return false;

    if (instanceId_ > 0) {
        charRenderer_->removeInstance(instanceId_);
        if (modelId_ > 0) charRenderer_->unloadModelIfUnused(modelId_);
        for (const auto& [assetKey, id] : previewModelIds_) {
            (void)assetKey;
            charRenderer_->unloadModelIfUnused(id);
        }
        previewModelIds_.clear();
        instanceId_ = 0;
    }
    modelId_ = allocatePreviewModelId();

    pipeline::M2Model model;
    if (!loadPreviewM2(m2Path, model)) {
        LOG_WARNING("CharacterPreview: could not read creature model: ", m2Path);
        return false;
    }

    if (camera_) {
        // The declared bounds where there are any, and the vertices where
        // there are not - the same choice loadCharacter makes, and for the
        // same reason: a model whose header bounds are wrong frames wrong.
        glm::vec3 frameMin = model.boundMin;
        glm::vec3 frameMax = model.boundMax;
        if (!model.vertices.empty()) {
            glm::vec3 tightMin(std::numeric_limits<float>::max());
            glm::vec3 tightMax(-std::numeric_limits<float>::max());
            for (const auto& v : model.vertices) {
                if (!isFiniteVec3(v.position)) continue;
                tightMin = glm::min(tightMin, v.position);
                tightMax = glm::max(tightMax, v.position);
            }
            if (tightMin.x <= tightMax.x && tightMin.y <= tightMax.y &&
                tightMin.z <= tightMax.z) {
                frameMin = tightMin;
                frameMax = tightMax;
            }
        }
        frameCameraForModelBounds(*camera_, frameMin, frameMax);
        modelBoundMinZ_ = frameMin.z;
        modelBoundMaxZ_ = frameMax.z;
        // As in loadCharacter: the head bone is read after createInstance,
        // where an instance exists to read it from.
        modelHeadZ_ = 0.0f;
        fullBodyDistance_ = camera_->getPosition().y;
    }
    raceKnown_ = false;  // a creature has no race; framing uses the geometry fallback

    // The artist's own portrait framing, where the model carries one.
    portraitCameraValid_ = false;
    for (const auto& cam : model.cameras) {
        if (cam.type != 0) continue;
        if (!isFiniteVec3(cam.positionBase) || !isFiniteVec3(cam.targetBase)) break;
        portraitCameraPos_ = cam.positionBase;
        portraitCameraTarget_ = cam.targetBase;
        portraitCameraFovDegrees_ =
            (cam.fov > 0.0f && cam.fov < 3.14159f) ? glm::degrees(cam.fov) : 0.0f;
        portraitCameraValid_ = true;
        break;
    }

    if (!charRenderer_->loadModel(model, modelId_)) {
        LOG_WARNING("CharacterPreview: failed to upload creature model");
        return false;
    }

    instanceId_ = charRenderer_->createInstance(modelId_,
        glm::vec3(0.0f, 0.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, glm::radians(modelYaw_)),
        1.0f);
    if (instanceId_ == 0) {
        LOG_WARNING("CharacterPreview: failed to create creature instance");
        return false;
    }
    queryHeadBoneZ();
    if (zoomLevel_ > 0.0f) applyPreviewView();

    // The creature's head bone, on the same terms as a player's.
    {
        float headZ = 0.0f;
        if (charRenderer_->getInstanceKeyBonePivotZ(instanceId_, kKeyBoneHead, headZ)) {
            modelHeadZ_ = headZ;
        }
    }

    // The display's skins, into the slots the model declared for them. Without
    // this the geometry draws with no texture at all, which is what the target
    // frame's portrait showed: a white shape in the right silhouette.
    if (const auto* data = charRenderer_->getModelData(modelId_)) {
        for (size_t ti = 0; ti < data->textures.size(); ++ti) {
            for (const auto& [texType, path] : skins) {
                if (data->textures[ti].type != texType) continue;
                if (VkTexture* tex = charRenderer_->loadTexture(path)) {
                    charRenderer_->setModelTexture(modelId_,
                                                   static_cast<uint32_t>(ti), tex);
                }
                break;
            }
        }
    }

    // No geoset selection: a creature shows every submesh its skin declares,
    // which is what leaving the active set alone means.
    charRenderer_->playAnimation(instanceId_, rendering::anim::STAND, true);
    modelLoaded_ = true;
    return true;
}

bool CharacterPreview::loadPreviewM2(const std::string& m2Path, pipeline::M2Model& outModel) {
    if (!assetManager_) return false;
    return pipeline::loadM2WithSkin(*assetManager_, m2Path, outModel);  // m2_asset_loader.hpp
}

void CharacterPreview::setSheathState(uint8_t sheathState) {
    assert(sheathState <= core::kSheathStateRanged);
    sheathState_ = sheathState;
    if (charRenderer_ && instanceId_ != 0) {
        charRenderer_->setSheathState(instanceId_, sheathState_);
    }
}

void CharacterPreview::attachWeapons(const std::vector<game::EquipmentItem>& equipment) {
    if (!charRenderer_ || !assetManager_ || instanceId_ == 0) return;

    charRenderer_->detachWeapon(instanceId_, core::kAttachHelm);
    for (const auto& item : equipment) {
        if (item.inventoryType != 1 || !item.displayModel) continue;
        const auto helm = core::resolveHelmVisual(*assetManager_, item.displayModel,
            static_cast<uint8_t>(race_), static_cast<uint8_t>(gender_));
        if (!helm.valid()) continue;
        const std::string path = assetManager_->fileExists(helm.racialModelPath)
            ? helm.racialModelPath : helm.baseModelPath;
        pipeline::M2Model model;
        if (!loadPreviewM2(path, model) ||
            !charRenderer_->attachWeapon(instanceId_, core::kAttachHelm, model,
                                         previewModelIdFor(path + "|" + helm.texturePath), helm.texturePath)) {
            LOG_ERROR("CharacterPreview helmet attachment failed: ", path);
        }
        break;
    }

    charRenderer_->detachWeapon(instanceId_, core::kAttachRightShoulder);
    charRenderer_->detachWeapon(instanceId_, core::kAttachLeftShoulder);
    for (const auto& item : equipment) {
        if (item.inventoryType != 3 || !item.displayModel) continue;
        const auto shoulders = core::resolveShoulderVisual(*assetManager_, item.displayModel,
            static_cast<uint8_t>(race_), static_cast<uint8_t>(gender_));
        if (!shoulders.valid()) continue;
        const auto attachSide = [&](const core::HelmVisual& side, uint32_t attachPoint) {
            if (!side.valid()) return;
            const std::string path = (!side.racialModelPath.empty() &&
                                      assetManager_->fileExists(side.racialModelPath))
                ? side.racialModelPath : side.baseModelPath;
            pipeline::M2Model model;
            if (!loadPreviewM2(path, model) ||
                !charRenderer_->attachWeapon(instanceId_, attachPoint, model,
                                             previewModelIdFor(path + "|" + side.texturePath), side.texturePath)) {
                LOG_ERROR("CharacterPreview shoulder attachment failed: ", path);
            }
        };
        attachSide(shoulders.left, core::kAttachLeftShoulder);
        attachSide(shoulders.right, core::kAttachRightShoulder);
        break;
    }

    // Attachment 0 = shield, 1 = right hand, 2 = left hand.
    charRenderer_->detachWeapon(instanceId_, core::kAttachShield);
    charRenderer_->detachWeapon(instanceId_, core::kAttachRightHand);
    charRenderer_->detachWeapon(instanceId_, core::kAttachLeftHand);
    charRenderer_->setSheathState(instanceId_, sheathState_);

    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc || !displayInfoDbc->isLoaded()) return;

    struct WeaponSlot {
        std::initializer_list<uint8_t> invTypes;
        game::EquipSlot equipSlot;
    };
    // Main hand also covers two-handers, thrown weapons, guns and wands; off
    // hand covers shields and held items, and a bow, which 2.4.3's dressing
    // room puts in the left hand.
    const WeaponSlot slots[] = {
        { .invTypes = {13, 17, 21, 25, 26}, .equipSlot = game::EquipSlot::MAIN_HAND },
        { .invTypes = {14, 22, 23, 15},     .equipSlot = game::EquipSlot::OFF_HAND },
    };

    for (const auto& ws : slots) {
        uint32_t displayId = 0;
        uint32_t itemVisualId = 0;
        uint8_t matchedInvType = 0;
        uint8_t matchedSheath = 0;
        for (const auto& item : equipment) {
            if (item.displayModel == 0) continue;
            for (uint8_t t : ws.invTypes) {
                if (item.inventoryType == t) {
                    displayId = item.displayModel;
                    matchedInvType = item.inventoryType;
                    matchedSheath = item.sheath;
                    // SMSG_CHAR_ENUM already reports the enchant as its ItemVisual id.
                    itemVisualId = item.enchantment;
                    break;
                }
            }
            if (displayId != 0) break;
        }
        if (displayId == 0) continue;

        int32_t recIdx = displayInfoDbc->findRecordById(displayId);
        if (recIdx < 0) continue;

        const auto art = pipeline::readItemDisplayArt(*displayInfoDbc,
                                                      static_cast<uint32_t>(recIdx));
        if (art.modelFile.empty()) continue;
        const std::string& modelFile = art.modelFile;
        const std::string& textureName = art.textureName;

        pipeline::M2Model weaponModel;
        std::string m2Path = "Item\\ObjectComponents\\Weapon\\" + modelFile;
        if (!loadPreviewM2(m2Path, weaponModel)) {
            m2Path = "Item\\ObjectComponents\\Shield\\" + modelFile;
            if (!loadPreviewM2(m2Path, weaponModel)) {
                LOG_WARNING("CharacterPreview: failed to load weapon model ", modelFile);
                continue;
            }
        }

        std::string texturePath;
        if (!textureName.empty()) {
            texturePath = "Item\\ObjectComponents\\Weapon\\" + textureName + ".blp";
            if (!assetManager_->fileExists(texturePath)) {
                texturePath = "Item\\ObjectComponents\\Shield\\" + textureName + ".blp";
            }
        }

        const uint32_t held = core::heldAttachment(ws.equipSlot, matchedInvType);
        const int8_t heldState = static_cast<int8_t>(core::heldSheathState(ws.equipSlot));
        uint32_t sheath = core::sheathAttachment(matchedSheath, ws.equipSlot);
        if (sheath != UINT32_MAX && !charRenderer_->hasAttachmentPoint(instanceId_, sheath)) {
            sheath = UINT32_MAX;
        }

        const uint32_t weaponModelId = previewModelIdFor(m2Path + "|" + texturePath);
        if (!charRenderer_->attachWeapon(instanceId_, held, weaponModel,
                                         weaponModelId, texturePath,
                                         glm::mat4(1.0f), heldState, sheath)) {
            continue;
        }
        attachWeaponEnchantVisual(held, heldState, itemVisualId);
    }
}

uint32_t CharacterPreview::previewModelIdFor(const std::string& assetKey) {
    auto it = previewModelIds_.find(assetKey);
    if (it != previewModelIds_.end()) return it->second;
    uint32_t id = allocatePreviewModelId();
    previewModelIds_.emplace(assetKey, id);
    return id;
}

void CharacterPreview::attachWeaponEnchantVisual(uint32_t attachmentId, int8_t heldSheathState,
                                                 uint32_t itemVisualId) {
    if (itemVisualId == 0 || !charRenderer_ || !assetManager_) return;

    auto visualsDbc = assetManager_->loadDBC("ItemVisuals.dbc");
    auto effectsDbc = assetManager_->loadDBC("ItemVisualEffects.dbc");
    if (!visualsDbc || !visualsDbc->isLoaded() || !effectsDbc || !effectsDbc->isLoaded()) return;

    auto effectModels = pipeline::resolveItemVisualModels(itemVisualId, visualsDbc.get(),
                                                          effectsDbc.get());

    for (uint32_t visualSlot = 0; visualSlot < effectModels.size(); ++visualSlot) {
        const std::string& modelName = effectModels[visualSlot];
        if (modelName.empty()) continue;

        std::string m2Path = modelName;
        size_t dot = m2Path.rfind('.');
        m2Path = (dot != std::string::npos ? m2Path.substr(0, dot) : m2Path) + ".m2";

        pipeline::M2Model effectModel;
        if (!loadPreviewM2(m2Path, effectModel)) {
            LOG_WARNING("CharacterPreview: failed to load enchant visual ", m2Path);
            continue;
        }
        charRenderer_->attachWeaponEffect(instanceId_, attachmentId, heldSheathState, visualSlot,
                                          effectModel, previewModelIdFor(m2Path));
    }
}

void CharacterPreview::loadRacialBackdrop(game::Race race) {
    // Only character select/creation scenes render a 3D racial backdrop.
    if (!previewLoadsRacialBackdrop(backgroundMode_)) return;

    if (!charRenderer_ || !assetManager_) return;
    if (backdropRace_ == static_cast<int>(race) && backdropInstanceId_ != 0) {
        // Appearance changes recreate the character instance but keep the racial
        // scene. Reapply its stand mark and camera rig to the new instance.
        applyPreviewView();
        return;
    }

    if (backdropInstanceId_ != 0) {
        charRenderer_->removeInstance(backdropInstanceId_);
        if (backdropModelId_ > 0) charRenderer_->unloadModelIfUnused(backdropModelId_);
        backdropModelId_ = allocatePreviewModelId();
        backdropInstanceId_ = 0;
    }
    backdropRace_ = static_cast<int>(race);
    previewStandPosition_ = glm::vec3(0.0f);
    previewViewDirection_ = glm::vec3(0.0f, 1.0f, 0.0f);
    modelYaw_ = 90.0f;
    applyPreviewView();

    // The glue screens each stand the character in their racial home - humans in
    // Stormwind, orcs in Durotar, and so on. Undead reuse the Scourge scene.
    const char* sceneName = nullptr;
    switch (race) {
        case game::Race::HUMAN:     sceneName = "UI_Human";    break;
        case game::Race::ORC:       sceneName = "UI_Orc";      break;
        case game::Race::DWARF:     sceneName = "UI_Dwarf";    break;
        case game::Race::NIGHT_ELF: sceneName = "UI_NightElf"; break;
        case game::Race::UNDEAD:    sceneName = "UI_Scourge";  break;
        case game::Race::TAUREN:    sceneName = "UI_Tauren";   break;
        // Blizzard does not ship separate Gnome or Troll glue scenes in the
        // Classic/TBC/WotLK asset sets. These races intentionally share their
        // faction partner's authored selection backdrop.
        case game::Race::GNOME:     sceneName = "UI_Dwarf";    break;
        case game::Race::TROLL:     sceneName = "UI_Orc";      break;
        case game::Race::BLOOD_ELF: sceneName = "UI_BloodElf"; break;
        case game::Race::DRAENEI:   sceneName = "UI_Draenei";  break;
        default: break;
    }
    if (!sceneName) return;

    std::string scenePath = std::string("Interface\\Glues\\Models\\") + sceneName + "\\" +
                            sceneName + ".m2";
    pipeline::M2Model sceneModel;
    if (!loadPreviewM2(scenePath, sceneModel)) {
        LOG_WARNING("CharacterPreview: no racial backdrop at ", scenePath);
        return;
    }

    // These scenes are authored in their own space - the human one sits ~230 units
    // from its origin - and carry the camera and the spot the character stands on.
    // Without both there is no way to place the scene, so leave it out entirely
    // rather than drop geometry somewhere off-screen.
    if (sceneModel.cameras.empty()) {
        LOG_WARNING("CharacterPreview: racial backdrop ", scenePath, " has no camera; skipping");
        return;
    }
    const auto& sceneCam = sceneModel.cameras[0];

    // Attachment 0 is the character's mark on the scene's ground.
    glm::vec3 standPos = sceneCam.targetBase;
    for (const auto& att : sceneModel.attachments) {
        if (att.id == 0) { standPos = att.position; break; }
    }

    if (!charRenderer_->loadModel(sceneModel, backdropModelId_)) {
        LOG_WARNING("CharacterPreview: failed to load racial backdrop ", scenePath);
        return;
    }

    backdropInstanceId_ = charRenderer_->createInstance(backdropModelId_, glm::vec3(0.0f));
    if (backdropInstanceId_ == 0) return;
    charRenderer_->setInstanceSceneModel(backdropInstanceId_, true);

    // Keep the character on the scene's authored stand mark and use the scene
    // camera only for viewing direction. Distance and focus come from our portrait
    // rig so scroll-wheel zoom can move naturally toward the face.
    glm::vec3 toCamera = sceneCam.positionBase - sceneCam.targetBase;
    if (glm::length(toCamera) < 0.001f) toCamera = glm::vec3(0.0f, 1.0f, 0.0f);
    previewStandPosition_ = standPos;
    previewViewDirection_ = glm::normalize(toCamera);
    modelYaw_ = glm::degrees(std::atan2(previewViewDirection_.y, previewViewDirection_.x));
    applyPreviewView();

    LOG_INFO("CharacterPreview: racial backdrop ", scenePath,
             " stand=(", standPos.x, ",", standPos.y, ",", standPos.z, ")");
}

void CharacterPreview::update(float deltaTime) {
    if (charRenderer_ && modelLoaded_) {
        // Racial glue scenes place the character far from world origin (the
        // human scene is roughly 230 units away). Update only this preview's
        // instances against its own camera so multiple previews sharing one
        // CharacterRenderer neither advance each other's clocks nor overwrite
        // billboard-bone camera positions.
        const glm::vec3 cameraPos = camera_ ? camera_->getPosition()
                                            : previewStandPosition_;
        if (backdropInstanceId_ != 0) {
            charRenderer_->update(deltaTime, cameraPos, backdropInstanceId_);
        }
        if (instanceId_ != 0) {
            charRenderer_->update(deltaTime, cameraPos, instanceId_);
        }
        if (previewM2Renderer_ ||
            charRenderer_->hasEmittersForRoots(instanceId_, backdropInstanceId_)) {
            ensurePreviewM2Renderer();
            if (previewM2Renderer_) {
                previewM2Renderer_->setPreviewCameraPosition(cameraPos);
                charRenderer_->syncEmitters(*previewM2Renderer_, instanceId_, backdropInstanceId_);
                previewM2Renderer_->updateExternalPoseEffects(deltaTime);
            }
        }
    }
}

void CharacterPreview::render() {
    // No-op - actual rendering happens in compositePass() called from Renderer::beginFrame()
}

void CharacterPreview::compositePass(VkCommandBuffer cmd, uint32_t frameIndex) {
    // Only composite when a UI screen actually requested it this frame
    if (!compositeRequested_) return;
    compositeRequested_ = false;

    if (!charRenderer_ || !camera_ || !modelLoaded_ || !renderTarget_ || !renderTarget_->isValid()) {
        return;
    }

    uint32_t fi = frameIndex % MAX_FRAMES;
    vkCtx_->checkpoint(cmd, "character preview start");

    // Face framing aims where the head actually is, not where the bind pose
    // left it. The bone matrix is a delta from bind (identity at rest), and a
    // hunched idle - an undead's Stand - hangs the head a third of a close
    // crop below the bind pivot, which is how the portrait came to show the
    // top of the skull and the neck with no face between them. Re-aimed here
    // rather than at rebuild so the idle sway stays centred as well.
    //
    // Only where this preview's own rig is framing the face: a creature that
    // carries the artist's portrait camera is framed by it (applyPreviewView),
    // and re-aiming here would override that framing after the fact.
    if (zoomLevel_ >= 1.0f && !portraitCameraValid_ &&
        instanceId_ > 0 && charRenderer_ && camera_) {
        float hx = 0.0f, hy = 0.0f, hz = 0.0f;
        float bx = 0.0f, by = 0.0f, bz = 0.0f;
        float cx = 0.0f, cy = 0.0f, cz = 0.0f;
        const bool havePose =
            charRenderer_->getInstanceKeyBoneAnimatedPos(instanceId_, kKeyBoneHead, hx, hy, hz) &&
            charRenderer_->getInstanceKeyBonePivot(instanceId_, kKeyBoneHead, bx, by, bz);
        // A model needs enough head mesh above the bone for this rig to have
        // something to frame; otherwise the bone-only fallback below stands in.
        const bool haveCentroid =
            charRenderer_->getInstanceHeadCentroid(instanceId_, kKeyBoneHead, cx, cy, cz);
        if (havePose && haveCentroid) {
            // Aim at the face, not the neck. Aiming square at the animated
            // head bone centres the neck; the face sits off that bone, and a
            // hunch drops the head away from it. This is the trim tuned by eye
            // on device: a base that centres an upright face, plus a part
            // proportional to (head - bind) that follows a hunch. It was
            // approved for the blood elf and undead - later experiments
            // (centroid measurement, head-follow, uniform shifts) framed
            // those two worse, so it is the default for other models.
            constexpr float kFaceTrimBase = 0.10f;
            constexpr float kFaceTrimFactor = -1.35f;
            const float trimX = kFaceTrimBase + kFaceTrimFactor * (hx - bx);
            // Some races have a bind bone far to one side of a widely swaying
            // head, so the pose-proportional trim blows up and pins the face to
            // the frame edge. Those are calibrated per race on device: the
            // tauren needs a left bias and a lift, the orc a left bias, the troll
            // (face on the bone) follows it, and the night elf needs a nudge.
            //
            // Measured on device: bind bone pivot x (bx), animated head x range
            // (hx), head-geometry centroid x (cx), bind head height, final aim:
            //   human:     bx=-0.033 hx=-0.17      cx=-0.011 z=1.712 aim=+0.115
            //   night elf: bx=-0.045 hx=-0.45..-0.49 cx=-0.049 z=2.258 aim=+0.154
            //   dwarf:     bx=-0.011 hx=-0.11      cx=+0.023 z=1.843 aim=+0.122
            //   gnome:     bx=-0.030 hx=-0.08      cx=+0.016 z=0.752 aim=+0.087
            //   blood elf: bx=+0.021 hx=+0.15..+0.33 cx=+0.070 z=1.916 aim=+0.076..+0.013
            //   undead:    bx=-0.049 hx=-0.35..-0.28 cx=-0.055 z=1.901 aim=+0.156..+0.132
            //   tauren:    bx=+0.384 hx=-0.09..+0.19 cx=+0.358 z=1.894 aim=-0.390..-0.110
            //   orc:       bx=+0.125 hx=+0.03..+0.19 cx=+0.109 z=2.104 aim=-0.270..-0.110
            //   troll:     bx=+0.048 hx=-0.26..-0.15 cx=+0.057 z=2.682 aim=-0.260..-0.150
            // A per-race calibration, not a universal rule: a centroid-derived
            // aim was tried first and framed elf/undead worse. Keying on bind
            // head height is wrong: a human's bind head (1.712)
            // is below every tauren measurement and was being given the tauren
            // shift, pushing its face out of frame. Key on the race instead.
            // Creature previews carry their own camera and never reach here,
            // so race_ is a player; the height bands are a fallback only for a
            // model whose race is unknown.
            enum class Framing { DEFAULT, TAUREN, ORC, TROLL, NIGHT_ELF };
            Framing framing = Framing::DEFAULT;
            if (raceKnown_) {
                switch (race_) {
                    case game::Race::TAUREN:    framing = Framing::TAUREN; break;
                    case game::Race::ORC:       framing = Framing::ORC; break;
                    case game::Race::TROLL:     framing = Framing::TROLL; break;
                    case game::Race::NIGHT_ELF: framing = Framing::NIGHT_ELF; break;
                    default: break;
                }
            } else {
                constexpr float kTaurenBindHeadZ = 1.897f;
                constexpr float kOrcBindHeadZLow = 2.02f;
                constexpr float kOrcBindHeadZHigh = 2.30f;
                constexpr float kTrollBindHeadZ = 2.50f;
                if (modelHeadZ_ < kTaurenBindHeadZ) framing = Framing::TAUREN;
                else if (modelHeadZ_ > kOrcBindHeadZLow && modelHeadZ_ < kOrcBindHeadZHigh) framing = Framing::ORC;
                else if (modelHeadZ_ > kTrollBindHeadZ) framing = Framing::TROLL;
            }
            constexpr float kTaurenLeftShift = 0.30f;
            constexpr float kTaurenLift = 0.18f;
            constexpr float kOrcLeftShift = 0.30f;
            // The night elf's DEFAULT trim lands 0.25 past its face centroid,
            // a touch further right than the approved undead/elf framing; nudge
            // it left by 0.05 to match. Measured: bx=-0.045 hx=-0.45..-0.49
            // cx=-0.049 bindZ=2.258.
            constexpr float kNightElfLeftShift = 0.05f;
            const bool tauren = framing == Framing::TAUREN;
            const float aimX = tauren ? (hx - kTaurenLeftShift)
                               : framing == Framing::ORC ? (hx - kOrcLeftShift)
                               : framing == Framing::TROLL ? hx
                               : framing == Framing::NIGHT_ELF ? (hx + trimX - kNightElfLeftShift)
                                       : (hx + trimX);
            const float aimY = hy;
            // Lowering the aim lifts the head in frame.
            const float aimZ = hz - (tauren ? kTaurenLift : 0.0f);
            const float modelHeight =
                std::max(modelBoundMaxZ_ - modelBoundMinZ_, 0.1f);
            // The crop is sized by the head as well as the whole model: a
            // tauren is a fifth taller than a human but its head and horns
            // are half again bigger, and a height-scaled distance filled the
            // frame with horns and cropped the face. The head spans from the
            // head bone to the top of the bounds, and a distance that frames
            // that span is a lower bound on the height-scaled one - races
            // whose head is proportionally small keep the framing they had.
            // The span is measured from the bind pivot, not the animated
            // position: a hunch drops the head low in the bounds and would
            // inflate the span and pull every hunched model back out.
            const float kHeadSpanFloor = 0.45f;
            const float headSpan =
                std::max(modelBoundMaxZ_ - bz, kHeadSpanFloor);
            const float faceDistance =
                std::max({1.15f, modelHeight * 0.70f, headSpan * 3.0f});
            const float distance =
                fullBodyDistance_ +
                (std::min(faceDistance, fullBodyDistance_) - fullBodyDistance_) *
                    zoomLevel_;
            const glm::vec3 focus =
                previewStandPosition_ + glm::vec3(aimX, aimY, aimZ);
            const glm::vec3 camPos =
                focus + previewViewDirection_ * distance;
            camera_->setPosition(camPos);
            const glm::vec3 forward = glm::normalize(focus - camPos);
            camera_->setRotation(
                glm::degrees(std::atan2(forward.y, forward.x)),
                glm::degrees(std::asin(std::clamp(forward.z, -1.0f, 1.0f))));
        } else if (havePose) {
            // No head mesh to measure (or too little of one): the bone rig,
            // aimed at the animated head with the lateral trim that centres
            // a face on a neck bone - tuned by eye on an upright and a
            // hunched model before the centroid measurement existed.
            const float modelHeight =
                std::max(modelBoundMaxZ_ - modelBoundMinZ_, 0.1f);
            const float faceDistance = std::max(1.15f, modelHeight * 0.70f);
            const float distance =
                fullBodyDistance_ +
                (std::min(faceDistance, fullBodyDistance_) - fullBodyDistance_) *
                    zoomLevel_;
            constexpr float kFaceTrimBase = 0.10f;
            constexpr float kFaceTrimFactor = -1.35f;
            const float trimX = kFaceTrimBase + kFaceTrimFactor * (hx - bx);
            const glm::vec3 focus =
                previewStandPosition_ + glm::vec3(hx + trimX, hy, hz);
            const glm::vec3 camPos =
                focus + previewViewDirection_ * distance;
            camera_->setPosition(camPos);
            const glm::vec3 forward = glm::normalize(focus - camPos);
            camera_->setRotation(
                glm::degrees(std::atan2(forward.y, forward.x)),
                glm::degrees(std::asin(std::clamp(forward.z, -1.0f, 1.0f))));
        }
    }

    // Update per-frame UBO with preview camera matrices and studio lighting
    GPUPerFrameData ubo{};
    ubo.view = camera_->getViewMatrix();
    ubo.projection = camera_->getProjectionMatrix();
    ubo.lightSpaceMatrix = glm::mat4(1.0f);
    // TBC 2.4.3 studio lighting (measured via DressUpModel:GetLight() and
    // CharacterModelFrame:GetLight() on build 8606):
    // - UI Model frames (Transparent / OpaquePortrait): dir = (0, +1, 0) in WoW
    //   camera space (+Y = camRight, so ldir = -camRight lights screen-left),
    //   ambient = (0.70, 0.70, 0.70), diffuse = (0.80, 0.80, 0.64).
    // - Racial glue scenes (RacialScene): overhead-front key light matching
    //   characterselect.lua with the same TBC model2.bls (lightDir.w = 1.0) rig.
    const glm::vec3 camFwd = camera_->getForward();
    const glm::vec3 camRight = camera_->getRight();
    const glm::vec3 camUp = camera_->getUp();
    const auto studio = previewStudioLightConstants();
    const glm::vec3 rayDir = (backgroundMode_ == PreviewBackgroundMode::RacialScene)
        ? glm::normalize(camFwd - 0.35f * camRight - 0.45f * camUp)
        : glm::normalize(camRight);
    ubo.lightDir = glm::vec4(rayDir, studio.lightDirW);
    ubo.lightColor = glm::vec4(studio.perFrameLightColorRGB[0],
                               studio.perFrameLightColorRGB[1],
                               studio.perFrameLightColorRGB[2],
                               0.0f);
    ubo.ambientColor = glm::vec4(studio.ambientRGB[0],
                                 studio.ambientRGB[1],
                                 studio.ambientRGB[2],
                                 0.0f);
    ubo.unitLight = glm::vec4(studio.unitAmbGain, 0.0f, 0.0f, 0.0f);
    ubo.viewPos = glm::vec4(camera_->getPosition(), 0.0f);
    // No fog in preview
    ubo.fogColor = glm::vec4(0.05f, 0.05f, 0.1f, 0.0f);
    ubo.fogParams = glm::vec4(9999.0f, 10000.0f, 0.0f, 0.0f);
    ubo.outdoorFogColor = ubo.fogColor;
    ubo.outdoorFogParams = glm::vec4(9999.0f, 10000.0f, 0.0f, 0.0f);
    // Off-screen preview has no real shadow pass/light-space setup. Sampling
    // the global shadow binding here can produce unstable fragments on some
    // drivers, so keep the portrait on studio lighting only.
    ubo.shadowParams = glm::vec4(0.0f);

    std::memcpy(previewUBOMapped_[fi], &ubo, sizeof(GPUPerFrameData));

    // Begin off-screen render pass
    const auto rgba = previewClearColorRGBA(backgroundMode_);
    VkClearColorValue clearColor{{rgba[0], rgba[1], rgba[2], rgba[3]}};
    renderTarget_->beginPass(cmd, clearColor);

    // Preview rendering bypasses Renderer::renderWorld(), so it must run the
    // same resource-preparation hook itself after server appearance data has
    // produced bone matrices. This preserves lazy data loading while keeping
    // GPU allocation outside CharacterRenderer::render().
    charRenderer_->prepareRender(fi);

    // Render only this preview's racial backdrop (when present) and character
    // instance (+ attached weapons/helm/shoulders/effects), interleaved with
    // M2 particle/ribbon emitters (e.g. Spellfire Longsword, Thunderfury, weapon
    // enchants, glowing armor, elemental portraits) in BeforeTransparent and
    // AfterTransparent order matching the world pass.
    if (backdropInstanceId_ != 0) {
        charRenderer_->render(cmd, previewPerFrameSet_[fi], *camera_,
                              CharacterRenderer::RenderPhase::Solid, backdropInstanceId_);
    }
    if (instanceId_ != 0) {
        charRenderer_->render(cmd, previewPerFrameSet_[fi], *camera_,
                              CharacterRenderer::RenderPhase::Solid, instanceId_);
    }
    if (previewM2Renderer_) {
        previewM2Renderer_->setPreviewCameraPosition(camera_->getPosition());
        previewM2Renderer_->renderM2Ribbons(cmd, previewPerFrameSet_[fi],
                                            M2Renderer::ParticlePhase::BeforeTransparent);
        previewM2Renderer_->renderM2Particles(cmd, previewPerFrameSet_[fi],
                                              M2Renderer::ParticlePhase::BeforeTransparent);
    }
    if (backdropInstanceId_ != 0) {
        charRenderer_->render(cmd, previewPerFrameSet_[fi], *camera_,
                              CharacterRenderer::RenderPhase::Blended, backdropInstanceId_);
    }
    if (instanceId_ != 0) {
        charRenderer_->render(cmd, previewPerFrameSet_[fi], *camera_,
                              CharacterRenderer::RenderPhase::Blended, instanceId_);
    }
    if (previewM2Renderer_) {
        previewM2Renderer_->renderM2Ribbons(cmd, previewPerFrameSet_[fi],
                                            M2Renderer::ParticlePhase::AfterTransparent);
        previewM2Renderer_->renderM2Particles(cmd, previewPerFrameSet_[fi],
                                              M2Renderer::ParticlePhase::AfterTransparent);
    }
    vkCtx_->checkpoint(cmd, "character preview draws recorded");

    renderTarget_->endPass(cmd);
    vkCtx_->checkpoint(cmd, "character preview end");

    compositeRendered_ = true;
}

void CharacterPreview::rotate(float yawDelta) {
    modelYaw_ += yawDelta;
    if (instanceId_ > 0 && charRenderer_) {
        charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f, 0.0f, glm::radians(modelYaw_)));
    }
}

void CharacterPreview::zoom(float wheelDelta) {
    if (!std::isfinite(wheelDelta) || wheelDelta == 0.0f) return;
    zoomLevel_ = std::clamp(zoomLevel_ + wheelDelta * 0.12f, 0.0f, 1.0f);
    applyPreviewView();
}

void CharacterPreview::setBackgroundMode(PreviewBackgroundMode mode) {
    backgroundMode_ = mode;
    if (!previewLoadsRacialBackdrop(mode) && backdropInstanceId_ != 0 && charRenderer_) {
        charRenderer_->removeInstance(backdropInstanceId_);
        if (backdropModelId_ > 0) charRenderer_->unloadModelIfUnused(backdropModelId_);
        backdropInstanceId_ = 0;
        backdropRace_ = -1;
    }
}

void CharacterPreview::setPortraitFraming() {
    zoomLevel_ = 1.0f;
    // Straight at the character. The model is turned to face the camera in the
    // same breath, which is the part loadRacialBackdrop would otherwise be the
    // only place to do.
    previewViewDirection_ = glm::vec3(0.0f, 1.0f, 0.0f);
    modelYaw_ = glm::degrees(std::atan2(previewViewDirection_.y,
                                        previewViewDirection_.x));
    if (instanceId_ > 0 && charRenderer_) {
        charRenderer_->resetToPrimaryStandPose(instanceId_);
    }
    applyPreviewView();
}

bool CharacterPreview::setModelFrameView(float facingRadians, float cameraScale) {
    if (!camera_ || !modelFrameCameraValid_) return false;
    assert(cameraScale > 0.0f);
    const glm::vec3 target = modelFrameCameraTarget_ * cameraScale;
    const glm::vec3 camPos = modelFrameCameraPos_ * cameraScale;
    camera_->setPosition(camPos);
    const glm::vec3 forward = glm::normalize(target - camPos);
    camera_->setRotation(glm::degrees(std::atan2(forward.y, forward.x)),
                         glm::degrees(std::asin(std::clamp(forward.z, -1.0f, 1.0f))));
    if (defaultFovDegrees_ <= 0.0f) defaultFovDegrees_ = camera_->getFovDegrees();
    // The M2 field of view is diagonal; Camera takes the vertical one.
    const float aspect = camera_->getAspectRatio();
    camera_->setFov(glm::degrees(modelFrameCameraFov_) / std::sqrt(1.0f + aspect * aspect));
    if (instanceId_ > 0 && charRenderer_) {
        charRenderer_->setInstancePosition(instanceId_, glm::vec3(0.0f));
        charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f, 0.0f, facingRadians));
    }
    return true;
}

void CharacterPreview::resetView() {
    zoomLevel_ = 0.0f;
    applyPreviewView();
}

void CharacterPreview::applyPreviewView() {
    if (!camera_) return;

    // Authored portrait cameras use model-space positions and targets.
    // Keep the model in its authored orientation for this view.
    if (zoomLevel_ >= 1.0f && portraitCameraValid_) {
        const glm::vec3 focus = previewStandPosition_ + portraitCameraTarget_;
        const glm::vec3 camPos =
            focus + (portraitCameraPos_ - portraitCameraTarget_);
        camera_->setPosition(camPos);
        const glm::vec3 forward = glm::normalize(focus - camPos);
        camera_->setRotation(glm::degrees(std::atan2(forward.y, forward.x)),
                             glm::degrees(std::asin(std::clamp(forward.z, -1.0f, 1.0f))));
        if (portraitCameraFovDegrees_ > 0.0f) {
            if (defaultFovDegrees_ <= 0.0f) defaultFovDegrees_ = camera_->getFovDegrees();
            // M2 cameras store diagonal FOV; Camera expects vertical FOV.
            const float aspect = camera_->getAspectRatio();
            camera_->setFov(portraitCameraFovDegrees_ / std::sqrt(1.0f + aspect * aspect));
        }
        if (instanceId_ > 0 && charRenderer_) {
            charRenderer_->setInstancePosition(instanceId_, previewStandPosition_);
            charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f));
        }
        return;
    }

    // Whatever a portrait camera last set, handed back.
    if (defaultFovDegrees_ > 0.0f) camera_->setFov(defaultFovDegrees_);

    const float modelHeight = std::max(modelBoundMaxZ_ - modelBoundMinZ_, 0.1f);
    const float bodyFocusZ = (modelBoundMinZ_ + modelBoundMaxZ_) * 0.5f;

    // Aim at the bone the head is on, not at a share of the bounding box.
    //
    // Measured across the player models, the head bone sits at 82% of height
    // on a tauren and a dwarf - which is why 82% was chosen and why it looked
    // right - but at 87% on a human, 89% on a night elf and 60% on a gnome. A
    // gnome's hair and oversized head are 40% of everything above its feet, so
    // the fraction aimed 26cm over the top of its skull and the face fell out
    // of the bottom of the frame. The skeleton has no such opinion: the head
    // bone is where the head is, on every race, by construction.
    //
    // This is what the creature path already does by another route, reading
    // the artist's own portrait camera - whose target for a gnoll is within a
    // few centimetres of that model's head bone.
    const float faceFocusZ = modelHeadZ_ > 0.001f
                                 ? modelHeadZ_
                                 : modelBoundMinZ_ + modelHeight * 0.82f;
    const float focusZ = bodyFocusZ + (faceFocusZ - bodyFocusZ) * zoomLevel_;

    // Stay outside the near plane while getting close enough to inspect facial
    // textures and hair. Large races retain proportionally more distance.
    // The floor is a guard, not a tuning knob: going below it clipped the
    // face out of the frame and left only its edges (the nose and helm are
    // close, and the near plane is nearer than they are at portrait range).
    const float faceDistance = std::max(1.15f, modelHeight * 0.70f);
    const float distance = fullBodyDistance_ +
                           (std::min(faceDistance, fullBodyDistance_) - fullBodyDistance_) * zoomLevel_;
    const glm::vec3 focus = previewStandPosition_ + glm::vec3(0.0f, 0.0f, focusZ);
    const glm::vec3 camPos = focus + previewViewDirection_ * distance;
    camera_->setPosition(camPos);

    const glm::vec3 forward = glm::normalize(focus - camPos);
    const float yaw = glm::degrees(std::atan2(forward.y, forward.x));
    const float pitch = glm::degrees(std::asin(std::clamp(forward.z, -1.0f, 1.0f)));
    camera_->setRotation(yaw, pitch);

    if (instanceId_ > 0 && charRenderer_) {
        charRenderer_->setInstancePosition(instanceId_, previewStandPosition_);
        charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f, 0.0f, glm::radians(modelYaw_)));
    }
}

} // namespace rendering
} // namespace wowee
