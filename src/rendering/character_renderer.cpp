#include <cassert>
#include "rendering/animation/stand_pose.hpp"
#include "rendering/animation/rider_pose.hpp"
#include "rendering/animation/upper_body_split.hpp"
#include "rendering/animation/creature_locomotion.hpp"
/**
 * CharacterRenderer - GPU rendering of M2 character models with skeletal animation (Vulkan)
 *
 * Handles:
 *  - Uploading M2 vertex/index data to Vulkan buffers via VMA
 *  - Per-frame bone matrix computation (hierarchical, with keyframe interpolation)
 *  - GPU vertex skinning via a bone-matrix SSBO in the vertex shader
 *  - Per-batch texture binding through the M2 texture-lookup indirection
 *  - Geoset filtering (activeGeosets) to show/hide body part groups
 *  - CPU texture compositing for character skins (base skin + underwear overlays)
 *
 * The character texture compositing uses the WoW CharComponentTextureSections
 * layout, placing region overlays (pelvis, torso, etc.) at their correct pixel
 * positions on the 512x512 body skin atlas. Region coordinates sourced from
 * the original WoW Model Viewer (charcontrol.h, REGION_FAC=2).
 */
#include <atomic>
#include "rendering/character_renderer.hpp"
#include "rendering/m2_attachment_lookup.hpp"
#include "rendering/body_mover.hpp"
#include "rendering/character_depth_bias.hpp"
#include "rendering/m2_blend_mode.hpp"
#include "rendering/m2_foliage_culling.hpp"
#include "rendering/m2_billboard.hpp"
#include <glm/gtx/string_cast.hpp>
#include "rendering/character_emitters.hpp"
#include "rendering/particle_emission.hpp"
#include "rendering/unit_fade.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/visual_mesh_pick.hpp"
#include "rendering/animation/gesture_weapons.hpp"
#include "rendering/animation/weapon_spell_anim.hpp"
#include "rendering/weapon_trail.hpp"
#include "rendering/collision_geometry.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/camera_shake.hpp"
#include "rendering/footprint_renderer.hpp"
#include "rendering/unit_pick.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/dbc_loader.hpp"
#include "rendering/footfall_window.hpp"
#include "rendering/pom_quality.hpp"
#include "rendering/shadow_params.hpp"
#include "rendering/normal_map.hpp"
#include "rendering/m2_track_sampler.hpp"
#include "rendering/animation/sequence_variation.hpp"
#include "rendering/animation/sample_time.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/animation/freeze_anim_policy.hpp"
#include "rendering/spell_launch_origin.hpp"
#include "core/thread_pool.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/bone_slots.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/character_material_policy.hpp"
#include "rendering/vk_buffer.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/camera.hpp"
#include "rendering/frustum.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "core/env_flag.hpp"
#include "core/geoset_rules.hpp"
#include "core/logger.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/quaternion.hpp>
#include <algorithm>
#include <climits>
#include <cmath>
#include <filesystem>
#include <future>
#include <numeric>
#include <random>
#include <thread>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <cstring>

namespace wowee {
namespace rendering {

constexpr int32_t kKeyBoneSpineLow = 4;  // M2 key bone of the upper-body layer
constexpr int32_t kKeyBoneHead = 6;      // M2 key bone of the head

namespace {

// Held and reversed animations (LootHold, LootUp, backwards stand-ins):
// rendering/animation/sample_time.hpp. Native 188/189 sequences take
// precedence over the Loot (50) alias.
float animationSampleTime(uint32_t requestedId, const pipeline::M2Sequence& sequence,
                          float elapsed, bool reversed) {
    return rendering::animationSampleTime(requestedId, sequence.id,
                                          static_cast<float>(sequence.duration), elapsed, reversed);
}

size_t approxTextureBytesWithMips(int w, int h) {
    if (w <= 0 || h <= 0) return 0;
    size_t base = static_cast<size_t>(w) * static_cast<size_t>(h) * 4ull;
    return base + (base / 3);  // ~4/3 for mip chain
}

std::string normalizeTexturePathKey(std::string key) {
    std::replace(key.begin(), key.end(), '/', '\\');
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return key;
}

bool isMagentaKeyCandidate(const uint8_t* rgba) {
    const int r = rgba[0];
    const int g = rgba[1];
    const int b = rgba[2];
    const int rbDelta = (r > b) ? (r - b) : (b - r);
    return r >= 170 && b >= 170 && g <= 120 &&
           r >= g + 70 && b >= g + 70 && rbDelta <= 96;
}

bool shouldApplyMagentaKey(const std::string& normalizedPath) {
    return normalizedPath.find("character\\") == 0 ||
           normalizedPath.find("item\\texturecomponents\\") == 0 ||
           normalizedPath.find("item\\objectcomponents\\") == 0 ||
           normalizedPath.find("\\hair") != std::string::npos ||
           normalizedPath.find("hair") == 0 ||
           normalizedPath.find("\\cape\\") != std::string::npos ||
           normalizedPath.find("cape\\") == 0;
}

size_t bleedAndStripMagentaKey(std::vector<uint8_t>& rgba, int width, int height) {
    if (width <= 0 || height <= 0 || rgba.size() < static_cast<size_t>(width) * height * 4) {
        return 0;
    }

    const size_t pixelCount = static_cast<size_t>(width) * height;
    std::vector<uint8_t> source = rgba;
    std::vector<uint8_t> mask(pixelCount, 0);
    size_t stripped = 0;

    for (size_t p = 0; p < pixelCount; ++p) {
        size_t i = p * 4;
        if (!isMagentaKeyCandidate(&source[i])) continue;
        mask[p] = 1;
        ++stripped;
    }

    if (stripped == 0) return 0;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            size_t p = static_cast<size_t>(y) * width + x;
            if (!mask[p]) continue;

            uint32_t rSum = 0;
            uint32_t gSum = 0;
            uint32_t bSum = 0;
            uint32_t samples = 0;

            for (int radius = 1; radius <= 8 && samples == 0; ++radius) {
                for (int dy = -radius; dy <= radius; ++dy) {
                    int ny = y + dy;
                    if (ny < 0 || ny >= height) continue;
                    for (int dx = -radius; dx <= radius; ++dx) {
                        if (std::abs(dx) != radius && std::abs(dy) != radius) continue;
                        int nx = x + dx;
                        if (nx < 0 || nx >= width) continue;

                        size_t np = static_cast<size_t>(ny) * width + nx;
                        if (mask[np]) continue;
                        size_t ni = np * 4;
                        if (source[ni + 3] == 0) continue;
                        rSum += source[ni + 0];
                        gSum += source[ni + 1];
                        bSum += source[ni + 2];
                        ++samples;
                    }
                }
            }

            size_t i = p * 4;
            if (samples > 0) {
                rgba[i + 0] = static_cast<uint8_t>(rSum / samples);
                rgba[i + 1] = static_cast<uint8_t>(gSum / samples);
                rgba[i + 2] = static_cast<uint8_t>(bSum / samples);
            } else {
                rgba[i + 0] = 0;
                rgba[i + 1] = 0;
                rgba[i + 2] = 0;
            }
            rgba[i + 3] = 0;
        }
    }
    return stripped;
}

bool hasNonOpaqueAlpha(const std::vector<uint8_t>& rgba) {
    for (size_t i = 3; i < rgba.size(); i += 4) {
        if (rgba[i] != 255) {
            return true;
        }
    }
    return false;
}

void applyMagentaKeyIfNeeded(pipeline::BLPImage& image, const std::string& path) {
    if (!image.isValid()) return;
    std::string key = normalizeTexturePathKey(path);
    if (!shouldApplyMagentaKey(key)) return;
    bleedAndStripMagentaKey(image.data, image.width, image.height);
}
} // namespace

// Descriptor pool sizing
static constexpr uint32_t MAX_MATERIAL_SETS = 4096;
static constexpr uint32_t MAX_BONE_SETS = 8192;

// Texture compositing sizes (NPC skin upscale)
static constexpr int kBaseTexSize    = 256;  // NPC baked texture default
static constexpr int kUpscaleTexSize = 512;  // Target size for region compositing
static constexpr int32_t kPreviewSimpleTextureMode = -31336;

// WOWEE_SCENE_DIAG=1 - dump what each glue-scene backdrop batch is handed at draw
// time. The scene renders through the character path, so when it comes out wrong
// the question is always which texture, blend mode and shader path it actually got.
static bool sceneDiagEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("WOWEE_SCENE_DIAG");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

// CharMaterial UBO layout (matches character.frag.glsl set=1 binding=1)
struct CharMaterialUBO {
    float opacity;
    int32_t alphaTest;
    int32_t colorKeyBlack;
    int32_t unlit;
    float emissiveBoost;
    float emissiveTintR, emissiveTintG, emissiveTintB;
    float specularIntensity;
    int32_t enableNormalMap;
    int32_t enablePOM;
    float pomScale;
    int32_t pomMaxSamples;
    float heightMapVariance;
    float normalMapStrength;
    int32_t hairMaterial;
    float hoverHighlight;
    float kitColorR, kitColorG, kitColorB;
    // M2 texture unit: up to two textures, each with its UV source
    // (0/1 mesh UV set, -1 environment map) and texture-animation offset.
    int32_t textureCount;
    int32_t texCoordSet;
    int32_t texCoordSet2;
    int32_t blendMode;
    float uvOffsetX, uvOffsetY;
    float uvOffset2X, uvOffset2Y;
    int32_t combiner0, combiner1;  // texture stage modes, see character.frag
    float interiorLightR, interiorLightG, interiorLightB;
    int32_t interiorLit;
    float kitLightR, kitLightG, kitLightB;
    // The batch's M2 colour (at rest), as m2.frag's tint.
    float tintR, tintG, tintB;
    float unitDiffuseR, unitDiffuseG, unitDiffuseB;
    float unitLightDirX, unitLightDirY, unitLightDirZ;
    float unitModelCenterX, unitModelCenterY, unitModelCenterZ;
    float unitModelRadius;
    int32_t unitHasCustomLight;
};
static_assert(sizeof(CharMaterialUBO) == 51 * sizeof(float),
              "CharMaterialUBO must remain tightly packed 4-byte scalars matching character.frag.glsl");

// GPU vertex struct with tangent (expanded from M2Vertex for normal mapping)
struct CharVertexGPU {
    glm::vec3 position;      // 12 bytes, offset 0
    uint8_t boneWeights[4];  // 4 bytes,  offset 12
    uint8_t boneIndices[4];  // 4 bytes,  offset 16
    glm::vec3 normal;        // 12 bytes, offset 20
    glm::vec2 texCoords;     // 8 bytes,  offset 32
    glm::vec4 tangent;       // 16 bytes, offset 40 (xyz=dir, w=handedness)
    glm::vec2 texCoords2;    // 8 bytes,  offset 56 (M2 second UV set)
};  // 64 bytes total

CharacterRenderer::CharacterRenderer() {
}

CharacterRenderer::~CharacterRenderer() {
    shutdown();
}

/// Builds the five main-pass pipelines from an already-loaded shader pair.
///
/// initialize() and recreatePipelines() both need exactly these five, blend
/// state apart, and each described the vertex layout and the builder for
/// itself. The layout is the part worth having once: the bone weights and
/// indices are packed bytes, so a description that drifts from the struct
/// feeds the skinning garbage rather than failing to build.
void CharacterRenderer::buildMainPassPipelines(VkDevice device, VkRenderPass mainPass,
                                               VkSampleCountFlagBits samples,
                                               wowee::rendering::VkShaderModule& charVert,
                                               wowee::rendering::VkShaderModule& charFrag) {
    // --- Vertex input ---
    // CharVertexGPU: vec3 pos(12) + uint8[4] boneWeights(4) + uint8[4] boneIndices(4) +
    //               vec3 normal(12) + vec2 texCoords(8) + vec4 tangent(16) +
    //               vec2 texCoords2(8) = 64 bytes
    VkVertexInputBindingDescription charBinding{};
    charBinding.binding = 0;
    charBinding.stride = sizeof(CharVertexGPU);
    charBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    std::vector<VkVertexInputAttributeDescription> charAttrs = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, position))},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM,   .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, boneWeights))},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UINT,     .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, boneIndices))},
        {.location = 3, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT,  .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, normal))},
        {.location = 4, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,     .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, texCoords))},
        {.location = 5, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, tangent))},
        {.location = 6, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,     .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, texCoords2))},
    };

    // --- Build pipelines ---
    // Match D3D9 D3DCMP_LESSEQUAL (and M2Renderer / WMORenderer / TerrainRenderer)
    // so later coplanar submesh/layer draws overwrite earlier ones deterministically
    // instead of failing z < z and z-fighting (e.g. TitanFemale.m2 skirt).
    auto buildCharPipeline = [&](VkPipelineColorBlendAttachmentState blendState,
                                  bool depthWrite, bool alphaToCoverage = false,
                                  VkCompareOp depthCompare = VK_COMPARE_OP_LESS_OR_EQUAL,
                                  VkCullModeFlags cullMode = VK_CULL_MODE_NONE,
                                  bool depthTest = true) -> VkPipeline {
        auto builder = PipelineBuilder()
            .setShaders(charVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                        charFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
            .setVertexInput({charBinding}, charAttrs)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
            .setRasterization(VK_POLYGON_MODE_FILL, cullMode, kM2FoliageFrontFace)
            .setDepthTest(depthTest, depthTest && depthWrite, depthCompare)
            .setDepthBias(0.0f, 0.0f)
            .setColorBlendAttachment(blendState)
            .setMultisample(samples);
        if (alphaToCoverage)
            builder.setAlphaToCoverage(true);
        return builder
            .setLayout(pipelineLayout_)
            .setRenderPass(mainPass)
            .setDynamicStates({VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS})
            .build(device, vkCtx_->getPipelineCache());
    };

    opaquePipeline_ = buildCharPipeline(PipelineBuilder::blendDisabled(), true);
    alphaTestPipeline_ = buildCharPipeline(PipelineBuilder::blendDisabled(), true, true);
    alphaPipeline_ = buildCharPipeline(PipelineBuilder::blendAlpha(), false);
    additivePipeline_ = buildCharPipeline(PipelineBuilder::blendAdditive(), false);
    // M2Blend 5 Mod (dst * src) and 6 Mod2x (dst * src * 2), as M2Renderer's
    // particle pipelines. Item reflection layers are Mod2x over the base mesh.
    VkPipelineColorBlendAttachmentState mod = PipelineBuilder::blendAlpha();
    mod.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
    mod.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    mod.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    mod.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    modPipeline_ = buildCharPipeline(mod, false);
    VkPipelineColorBlendAttachmentState mod2x = mod;
    mod2x.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
    mod2xPipeline_ = buildCharPipeline(mod2x, false);
    translucentPipeline_ = buildCharPipeline(PipelineBuilder::blendAlpha(), true);
    auto depthOnly = PipelineBuilder::blendDisabled();
    depthOnly.colorWriteMask = 0;
    cameraDepthPipeline_ = buildCharPipeline(depthOnly, true);
    cameraFadePipeline_ = buildCharPipeline(PipelineBuilder::blendAlpha(), false,
                                           false, VK_COMPARE_OP_EQUAL);
    fadeAlphaPipeline_ = buildCharPipeline(PipelineBuilder::blendAlpha(), false,
                                          false, VK_COMPARE_OP_LESS_OR_EQUAL);
    fadeAdditivePipeline_ = buildCharPipeline(PipelineBuilder::blendAdditive(), false,
                                             false, VK_COMPARE_OP_LESS_OR_EQUAL);
    fadeModPipeline_ = buildCharPipeline(mod, false, false, VK_COMPARE_OP_LESS_OR_EQUAL);
    fadeMod2xPipeline_ = buildCharPipeline(mod2x, false, false, VK_COMPARE_OP_LESS_OR_EQUAL);

    // A material without the two-sided flag (0x04) shows its front faces
    // only, as on world M2s (m2UseAuthoredCull). Drake.m2's wings (materials
    // 0-2, flags 0) are single sheets: from below a drake the original draws
    // no wing at all, where drawing both sides hung the membranes' undersides
    // under Azurous. Chimera.m2's materials 2-3 carry 0x04 and keep both
    // sides; native shows a Chillwind Chimaera's wings from below.
    culledPipelines_.clear();
    auto culled = [&](VkPipeline twoSided, VkPipelineColorBlendAttachmentState blendState, bool depthWrite,
                      bool alphaToCoverage = false, VkCompareOp depthCompare = VK_COMPARE_OP_LESS_OR_EQUAL) {
        culledPipelines_[twoSided] = buildCharPipeline(blendState, depthWrite, alphaToCoverage, depthCompare,
                                                       VK_CULL_MODE_BACK_BIT);
    };
    culled(opaquePipeline_, PipelineBuilder::blendDisabled(), true);
    culled(alphaTestPipeline_, PipelineBuilder::blendDisabled(), true, true);
    culled(alphaPipeline_, PipelineBuilder::blendAlpha(), false);
    culled(additivePipeline_, PipelineBuilder::blendAdditive(), false);
    culled(modPipeline_, mod, false);
    culled(mod2xPipeline_, mod2x, false);
    culled(translucentPipeline_, PipelineBuilder::blendAlpha(), true);
    culled(cameraDepthPipeline_, depthOnly, true);
    culled(cameraFadePipeline_, PipelineBuilder::blendAlpha(), false, false, VK_COMPARE_OP_EQUAL);
    culled(fadeAlphaPipeline_, PipelineBuilder::blendAlpha(), false, false, VK_COMPARE_OP_LESS_OR_EQUAL);
    culled(fadeAdditivePipeline_, PipelineBuilder::blendAdditive(), false, false, VK_COMPARE_OP_LESS_OR_EQUAL);
    culled(fadeModPipeline_, mod, false, false, VK_COMPARE_OP_LESS_OR_EQUAL);
    culled(fadeMod2xPipeline_, mod2x, false, false, VK_COMPARE_OP_LESS_OR_EQUAL);

    // M2 renderFlags & 0x08 (NoDepthTest): creature/gryphon/gryphon_ghost.m2 (0x18),
    // spells/curseoftongues_state_chest.m2 (0x1f), spells/bloodlust_player_state_head.m2 (0x1b).
    noDepthTestPipelines_.clear();
    auto noDepth = [&](VkPipeline twoSided, VkPipelineColorBlendAttachmentState blendState,
                       bool alphaToCoverage = false) {
        noDepthTestPipelines_[twoSided] = buildCharPipeline(
            blendState, false, alphaToCoverage, VK_COMPARE_OP_LESS_OR_EQUAL,
            VK_CULL_MODE_NONE, /*depthTest=*/false);
        auto it = culledPipelines_.find(twoSided);
        if (it != culledPipelines_.end()) {
            noDepthTestPipelines_[it->second] = buildCharPipeline(
                blendState, false, alphaToCoverage, VK_COMPARE_OP_LESS_OR_EQUAL,
                VK_CULL_MODE_BACK_BIT, /*depthTest=*/false);
        }
    };
    noDepth(opaquePipeline_, PipelineBuilder::blendDisabled());
    noDepth(alphaTestPipeline_, PipelineBuilder::blendDisabled(), true);
    noDepth(alphaPipeline_, PipelineBuilder::blendAlpha());
    noDepth(additivePipeline_, PipelineBuilder::blendAdditive());
    noDepth(modPipeline_, mod);
    noDepth(mod2xPipeline_, mod2x);
    noDepth(translucentPipeline_, PipelineBuilder::blendAlpha());
    noDepth(fadeAlphaPipeline_, PipelineBuilder::blendAlpha());
    noDepth(fadeAdditivePipeline_, PipelineBuilder::blendAdditive());
    noDepth(fadeModPipeline_, mod);
    noDepth(fadeMod2xPipeline_, mod2x);

}

bool CharacterRenderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                                    pipeline::AssetManager* am,
                                    VkRenderPass renderPassOverride,
                                    VkSampleCountFlagBits msaaSamples) {
    core::Logger::getInstance().info("Initializing character renderer (Vulkan)...");

    vkCtx_ = ctx;
    assetManager = am;
    perFrameLayout_ = perFrameLayout;
    renderPassOverride_ = renderPassOverride;
    msaaSamplesOverride_ = msaaSamples;
    const unsigned hc = std::thread::hardware_concurrency();
    const size_t availableCores = (hc > 1u) ? static_cast<size_t>(hc - 1u) : 1ull;
    // Character updates run alongside M2/WMO work; default to a smaller share.
    const size_t defaultAnimThreads = std::max<size_t>(1, availableCores / 4);
    numAnimThreads_ = static_cast<uint32_t>(std::max<size_t>(
        1, envSizeOrDefault("WOWEE_CHAR_ANIM_THREADS", defaultAnimThreads)));
    core::Logger::getInstance().info("Character anim threads: ", numAnimThreads_);

    VkDevice device = vkCtx_->getDevice();

    // --- Descriptor set layouts ---

    // Material set layout (set 1): binding 0 = sampler2D, binding 1 = CharMaterial UBO, binding 2 = normal/height map
    {
        VkDescriptorSetLayoutBinding bindings[4] = {};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[2].binding = 2;
        bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[2].descriptorCount = 1;
        bindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        // binding 3 = second texture of a two-texture M2 unit
        bindings[3].binding = 3;
        bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[3].descriptorCount = 1;
        bindings[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 4;
        ci.pBindings = bindings;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &materialSetLayout_);
    }

    // Bone set layout (set 2): binding 0 = STORAGE_BUFFER (bone matrices)
    {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &boneSetLayout_);
    }

    // --- Descriptor pools ---
    // Material descriptors are transient and allocated every draw; keep per-frame
    // pools so we can reset safely each frame slot without exhausting descriptors.
    for (auto& materialDescPool : materialDescPools_) {
        VkDescriptorPoolSize sizes[] = {
            {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = MAX_MATERIAL_SETS * 3},  // diffuse + normal/height + second texture
            {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .descriptorCount = MAX_MATERIAL_SETS},
        };
        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_MATERIAL_SETS;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        vkCreateDescriptorPool(device, &ci, nullptr, &materialDescPool);
    }
    {
        VkDescriptorPoolSize sizes[] = {
            {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = MAX_BONE_SETS},
        };
        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_BONE_SETS;
        ci.poolSizeCount = 1;
        ci.pPoolSizes = sizes;
        ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        vkCreateDescriptorPool(device, &ci, nullptr, &boneDescPool_);
    }

    // --- Material UBO ring buffers (one per frame slot) ---
    {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(ctx->getPhysicalDevice(), &props);
        materialUboAlignment_ = static_cast<uint32_t>(props.limits.minUniformBufferOffsetAlignment);
        if (materialUboAlignment_ < 1) materialUboAlignment_ = 1;
        // Round up UBO size to alignment
        uint32_t alignedUboSize = (sizeof(CharMaterialUBO) + materialUboAlignment_ - 1) & ~(materialUboAlignment_ - 1);
        uint32_t ringSize = alignedUboSize * MATERIAL_RING_CAPACITY;
        for (int i = 0; i < 2; i++) {
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = ringSize;
            bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo allocInfo{};
            vmaCreateBuffer(ctx->getAllocator(), &bci, &aci,
                            &materialRingBuffer_[i], &materialRingAlloc_[i], &allocInfo);
            materialRingMapped_[i] = allocInfo.pMappedData;
        }
    }

    // --- Pipeline layout ---
    // set 0 = perFrame, set 1 = material, set 2 = bones
    // Push constant: mat4 model = 64 bytes
    {
        VkDescriptorSetLayout setLayouts[] = {perFrameLayout, materialSetLayout_, boneSetLayout_};
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = 64; // mat4

        VkPipelineLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 3;
        ci.pSetLayouts = setLayouts;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &pushRange;
        vkCreatePipelineLayout(device, &ci, nullptr, &pipelineLayout_);
    }

    // --- Load shaders ---
    rendering::VkShaderModule charVert, charFrag;
    if (!charVert.loadFromFile(device, "assets/shaders/character.vert.spv") ||
        !charFrag.loadFromFile(device, "assets/shaders/character.frag.spv")) {
        LOG_ERROR("Character: Missing required shaders, cannot initialize");
        return false;
    }

    VkRenderPass mainPass = renderPassOverride_ ? renderPassOverride_ : vkCtx_->getImGuiRenderPass();
    VkSampleCountFlagBits samples = renderPassOverride_ ? msaaSamplesOverride_ : vkCtx_->getMsaaSamples();

    buildMainPassPipelines(device, mainPass, samples, charVert, charFrag);

    // Clean up shader modules
    charVert.destroy();
    charFrag.destroy();

    createFallbackTextures(device);

    // Diagnostics-only: cache lifetime is currently tied to renderer lifetime.
    textureCacheBudgetBytes_ = envSizeMBOrDefault("WOWEE_CHARACTER_TEX_CACHE_MB", 4096) * 1024ull * 1024ull;
    LOG_INFO("Character texture cache budget: ", textureCacheBudgetBytes_ / (1024 * 1024), " MB");

    core::Logger::getInstance().info("Character renderer initialized (Vulkan)");
    return true;
}

void CharacterRenderer::shutdown() {
    if (!vkCtx_) return;

    LOG_INFO("CharacterRenderer::shutdown instances=", instances.size(),
             " models=", models.size(), " override=", (void*)renderPassOverride_);

    // Wait for any in-flight background normal map generation threads
    {
        std::unique_lock<std::mutex> lock(normalMapResultsMutex_);
        normalMapDoneCV_.wait(lock, [this] {
            return pendingNormalMapCount_.load(std::memory_order_acquire) == 0;
        });
    }

    vkDeviceWaitIdle(vkCtx_->getDevice());
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator alloc = vkCtx_->getAllocator();

    // Clean up GPU resources for models
    for (auto& pair : models) {
        destroyModelGPU(pair.second);
    }

    // Clean up instance bone buffers
    for (auto& pair : instances) {
        destroyInstanceBones(pair.second);
    }

    // Model and bone destruction above is deferred; drain it now while the
    // descriptor pools are still alive, since no further frames will run.
    vkCtx_->flushDeferredCleanup();

    // ~VkTexture is empty by design -- it has no device or allocator to free
    // with -- so clearing the map drops the unique_ptrs without destroying the
    // image, view or allocation behind each one. Both textures in an entry are
    // owned here.
    for (auto& [path, entry] : textureCache) {
        if (entry.texture) entry.texture->destroy(device, alloc);
        if (entry.normalHeightMap) entry.normalHeightMap->destroy(device, alloc);
    }
    textureCache.clear();
    // The singletons the cache never held. Same reason as above.
    if (whiteTexture_)       { whiteTexture_->destroy(device, alloc);       whiteTexture_.reset(); }
    if (transparentTexture_) { transparentTexture_->destroy(device, alloc); transparentTexture_.reset(); }
    if (flatNormalTexture_)  { flatNormalTexture_->destroy(device, alloc);  flatNormalTexture_.reset(); }
    texturePropsByPtr_.clear();
    normalMapByTexPtr_.clear();
    textureCacheBytes_ = 0;
    textureCacheCounter_ = 0;

    // Clean up composite cache
    compositeCache_.clear();
    failedTextureCache_.clear();
    failedTextureRetryAt_.clear();
    textureLookupSerial_ = 0;

    whiteTexture_.reset();
    transparentTexture_.reset();
    flatNormalTexture_.reset();

    models.clear();
    instances.clear();

    // Destroy pipelines
    auto destroyPipeline = [&](VkPipeline& p) {
        destroy(device, p);
    };
    destroyPipeline(opaquePipeline_);
    destroyPipeline(alphaTestPipeline_);
    destroyPipeline(alphaPipeline_);
    destroyPipeline(additivePipeline_);
    destroyPipeline(modPipeline_);
    destroyPipeline(mod2xPipeline_);
    destroyPipeline(translucentPipeline_);
    destroyPipeline(cameraDepthPipeline_);
    destroyPipeline(cameraFadePipeline_);
    destroyPipeline(fadeAlphaPipeline_);
    destroyPipeline(fadeAdditivePipeline_);
    destroyPipeline(fadeModPipeline_);
    destroyPipeline(fadeMod2xPipeline_);
    for (auto& [twoSided, culledPipeline] : culledPipelines_) destroyPipeline(culledPipeline);
    culledPipelines_.clear();
    for (auto& [base, p] : noDepthTestPipelines_) destroyPipeline(p);
    noDepthTestPipelines_.clear();

    destroy(device, pipelineLayout_);

    // Destroy material ring buffers
    for (int i = 0; i < 2; i++) {
        if (materialRingBuffer_[i]) {
            vmaDestroyBuffer(alloc, materialRingBuffer_[i], materialRingAlloc_[i]);
            materialRingBuffer_[i] = VK_NULL_HANDLE;
            materialRingAlloc_[i] = VK_NULL_HANDLE;
            materialRingMapped_[i] = nullptr;
        }
        materialRingOffset_[i] = 0;
    }

    // Destroy descriptor pools and layouts
    for (auto& materialDescPool : materialDescPools_) {
        destroy(device, materialDescPool);
    }
    if (boneDescPool_) {
        if (boneDescPoolGeneration_) boneDescPoolGeneration_->fetch_add(1, std::memory_order_relaxed);
        vkDestroyDescriptorPool(device, boneDescPool_, nullptr);
        boneDescPool_ = VK_NULL_HANDLE;
    }
    destroy(device, materialSetLayout_);
    destroy(device, boneSetLayout_);

    // Shadow resources
    destroy(device, shadowPipeline_);
    destroy(device, shadowPipelineLayout_);
    destroyShadowParamsSet(device, alloc, shadowParams_);
    shadowTexSetCache_.clear();
    for (auto& pool : shadowTexPool_) {
        if (pool) { vkDestroyDescriptorPool(device, pool, nullptr); pool = VK_NULL_HANDLE; }
    }

    vkCtx_ = nullptr;
}

void CharacterRenderer::clear() {
    if (!vkCtx_) return;

    LOG_INFO("CharacterRenderer::clear instances=", instances.size(),
             " models=", models.size());

    // Wait for any in-flight background normal map generation threads
    {
        std::unique_lock<std::mutex> lock(normalMapResultsMutex_);
        normalMapDoneCV_.wait(lock, [this] {
            return pendingNormalMapCount_.load(std::memory_order_acquire) == 0;
        });
    }
    // Discard any completed results that haven't been uploaded
    {
        std::lock_guard<std::mutex> lock(normalMapResultsMutex_);
        completedNormalMaps_.clear();
    }

    vkDeviceWaitIdle(vkCtx_->getDevice());
    VkDevice device = vkCtx_->getDevice();

    // Destroy GPU resources for all models
    for (auto& pair : models) {
        destroyModelGPU(pair.second);
    }

    // Destroy bone buffers for all instances
    for (auto& pair : instances) {
        destroyInstanceBones(pair.second);
    }

    // See CharacterRenderer::shutdown: ~VkTexture frees nothing on its own.
    if (vkCtx_) {
        VkDevice dev = vkCtx_->getDevice();
        VmaAllocator vma = vkCtx_->getAllocator();
        for (auto& [path, entry] : textureCache) {
            if (entry.texture) entry.texture->destroy(dev, vma);
            if (entry.normalHeightMap) entry.normalHeightMap->destroy(dev, vma);
        }
    }
    textureCache.clear();
    texturePropsByPtr_.clear();
    normalMapByTexPtr_.clear();
    textureCacheBytes_ = 0;
    textureCacheCounter_ = 0;
    loggedTextureLoadFails_.clear();
    failedTextureRetryAt_.clear();
    textureLookupSerial_ = 0;

    // Clear composite and failed caches
    compositeCache_.clear();
    failedTextureCache_.clear();

    // Preserve 1x1 fallback textures across map clears when already valid:
    // shadowParams_.set permanently binds whiteTexture_->getImageView() at
    // binding 0, so destroying whiteTexture_ here invalidated shadowParams_.set
    // on every map transition (VUID-vkCmdDrawIndexed-None-08114).
    if (!whiteTexture_ || !whiteTexture_->isValid() ||
        !transparentTexture_ || !transparentTexture_->isValid() ||
        !flatNormalTexture_ || !flatNormalTexture_->isValid()) {
        whiteTexture_.reset();
        transparentTexture_.reset();
        flatNormalTexture_.reset();
        createFallbackTextures(device);
        if (shadowParams_.set != VK_NULL_HANDLE && whiteTexture_ && whiteTexture_->isValid()) {
            VkDescriptorImageInfo imgInfo = whiteTexture_->descriptorInfo();
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = shadowParams_.set;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &imgInfo;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }
    }

    models.clear();
    instances.clear();

    // Reset material ring buffer offsets (buffers persist, just reset write position)
    for (uint32_t& offset : materialRingOffset_) {
        offset = 0;
    }

    // Reset descriptor pools (don't destroy - reuse for new allocations)
    for (auto& materialDescPool : materialDescPools_) {
        if (materialDescPool) {
            vkResetDescriptorPool(device, materialDescPool, 0);
        }
    }
    if (boneDescPool_) {
        if (boneDescPoolGeneration_) boneDescPoolGeneration_->fetch_add(1, std::memory_order_relaxed);
        vkResetDescriptorPool(device, boneDescPool_, 0);
    }
}

void CharacterRenderer::createFallbackTextures(VkDevice device) {
    // White: default diffuse when no texture is assigned
    {
        uint8_t white[] = {255, 255, 255, 255};
        whiteTexture_ = std::make_unique<VkTexture>();
        whiteTexture_->upload(*vkCtx_, white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
        whiteTexture_->createSampler(device, VK_FILTER_NEAREST, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    }
    // Transparent: placeholder for optional overlay layers (e.g. hair highlights)
    {
        uint8_t transparent[] = {0, 0, 0, 0};
        transparentTexture_ = std::make_unique<VkTexture>();
        transparentTexture_->upload(*vkCtx_, transparent, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
        transparentTexture_->createSampler(device, VK_FILTER_NEAREST, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    }
    // Flat normal: neutral normal map (128,128,255) + 0.5 height in alpha channel
    {
        uint8_t flatNormal[] = {128, 128, 255, 128};
        flatNormalTexture_ = std::make_unique<VkTexture>();
        flatNormalTexture_->upload(*vkCtx_, flatNormal, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
        flatNormalTexture_->createSampler(device, VK_FILTER_NEAREST, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    }
}

void CharacterRenderer::destroyModelGPU(M2ModelGPU& gpuModel, bool defer) {
    if (!vkCtx_) return;
    VmaAllocator alloc = vkCtx_->getAllocator();

    // Snapshot raw handles and null the model fields immediately
    ::VkBuffer vb = gpuModel.vertexBuffer;
    VmaAllocation vbAlloc = gpuModel.vertexAlloc;
    ::VkBuffer ib = gpuModel.indexBuffer;
    VmaAllocation ibAlloc = gpuModel.indexAlloc;
    gpuModel.vertexBuffer = VK_NULL_HANDLE;
    gpuModel.vertexAlloc = VK_NULL_HANDLE;
    gpuModel.indexBuffer = VK_NULL_HANDLE;
    gpuModel.indexAlloc = VK_NULL_HANDLE;

    if (!defer) {
        // Safe after vkDeviceWaitIdle (shutdown / clear paths)
        if (vb) vmaDestroyBuffer(alloc, vb, vbAlloc);
        if (ib) vmaDestroyBuffer(alloc, ib, ibAlloc);
    } else if (vb || ib) {
        // Streaming path: in-flight command buffers may still reference these
        vkCtx_->deferAfterAllFrameFences([alloc, vb, vbAlloc, ib, ibAlloc]() {
            if (vb) vmaDestroyBuffer(alloc, vb, vbAlloc);
            if (ib) vmaDestroyBuffer(alloc, ib, ibAlloc);
        });
    }
}

void CharacterRenderer::destroyInstanceBones(CharacterInstance& inst, bool defer) {
    if (!vkCtx_) return;
    releaseInstanceBones(*vkCtx_, boneDescPool_, boneDescPoolGeneration_, inst, defer);
}

std::unique_ptr<VkTexture> CharacterRenderer::generateNormalHeightMap(
        const uint8_t* pixels, uint32_t width, uint32_t height, float& outVariance) {
    if (!vkCtx_ || width == 0 || height == 0) return nullptr;

    // Use the CPU-only static method, then upload to GPU
    std::vector<uint8_t> dummy(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    std::memcpy(dummy.data(), pixels, dummy.size());
    auto result = generateNormalHeightMapCPU("", std::move(dummy), width, height);
    outVariance = result.variance;

    auto tex = std::make_unique<VkTexture>();
    if (!tex->upload(*vkCtx_, result.pixels.data(), width, height, VK_FORMAT_R8G8B8A8_UNORM, true)) {
        return nullptr;
    }
    tex->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                        VK_SAMPLER_ADDRESS_MODE_REPEAT);
    return tex;
}

// Static, thread-safe CPU-only normal map generation (no GPU access)
bool CharacterRenderer::queueNormalMapGeneration(const std::string& cacheKey,
                                                std::vector<uint8_t> pixels,
                                                uint32_t width, uint32_t height) {
    // Every surface this renderer draws derives its normal map from its own
    // diffuse art, and this is the one place that starts that work. It used to
    // be spelled out inside the file-loading path alone - so a texture that
    // never came from a file never got one, and a character's body is exactly
    // that: composited in memory from a skin, a face and whatever armour is
    // worn. The largest lit surface on screen was the one surface with no
    // normal map, which reads as the lighting working everywhere except on
    // people.
    if (width < 32 || height < 32) return false;
    // Use acq_rel so the increment is visible to shutdown()'s acquire load
    // before the thread body begins (relaxed could delay visibility and cause
    // shutdown() to see 0 and proceed while a thread is still running).
    pendingNormalMapCount_.fetch_add(1, std::memory_order_acq_rel);
    auto* self = this;
    std::thread([self, ck = cacheKey, px = std::move(pixels), width, height]() mutable {
        // try-catch guarantees the counter is decremented even if the compute
        // throws (e.g., bad_alloc). Without this, shutdown() would deadlock
        // waiting for a count that never reaches zero.
        try {
            auto result = generateNormalHeightMapCPU(std::move(ck), std::move(px),
                                                     width, height);
            {
                std::lock_guard<std::mutex> lock(self->normalMapResultsMutex_);
                self->completedNormalMaps_.push_back(std::move(result));
            }
        } catch (const std::exception& e) {
            LOG_ERROR("Normal map generation failed: ", e.what());
        }
        if (self->pendingNormalMapCount_.fetch_sub(1, std::memory_order_release) == 1) {
            self->normalMapDoneCV_.notify_one();
        }
    }).detach();
    return true;
}

CharacterRenderer::NormalMapResult CharacterRenderer::generateNormalHeightMapCPU(
        std::string cacheKey, std::vector<uint8_t> srcPixels, uint32_t width, uint32_t height) {
    NormalMapResult result;
    result.cacheKey = std::move(cacheKey);
    result.width = width;
    result.height = height;
    result.variance = 0.0f;
    // Five, where the WMO renderer asks for two: this is skin and cloth seen
    // close up, and it wants the gradient exaggerated.
    result.pixels = rendering::generateNormalHeightMap(
        srcPixels.data(), width, height, /*strength=*/5.0f, result.variance);
    return result;
}

VkTexture* CharacterRenderer::loadTexture(const std::string& path) {
    constexpr uint64_t kFailedTextureRetryLookups = 512;
    // Skip empty or whitespace-only paths (type-0 textures have no filename)
    if (path.empty()) return whiteTexture_.get();
    bool allWhitespace = true;
    for (char c : path) {
        if (c != ' ' && c != '\t' && c != '\0' && c != '\n') { allWhitespace = false; break; }
    }
    if (allWhitespace) return whiteTexture_.get();

    std::string key = normalizeTexturePathKey(path);
    const uint64_t lookupSerial = ++textureLookupSerial_;

    // Check cache
    auto it = textureCache.find(key);
    if (it != textureCache.end()) {
        it->second.lastUse = ++textureCacheCounter_;
        return it->second.texture.get();
    }
    auto failIt = failedTextureRetryAt_.find(key);
    if (failIt != failedTextureRetryAt_.end() && lookupSerial < failIt->second) {
        return whiteTexture_.get();
    }

    if (!assetManager || !assetManager->isInitialized()) {
        return whiteTexture_.get();
    }

    // Check pre-decoded BLP cache first (populated by background threads)
    pipeline::BLPImage blpImage;
    if (predecodedBLPCache_) {
        auto pit = predecodedBLPCache_->find(key);
        if (pit != predecodedBLPCache_->end()) {
            blpImage = std::move(pit->second);
            predecodedBLPCache_->erase(pit);
        }
    }
    if (!blpImage.isValid()) {
        blpImage = assetManager->loadTexture(key);
    }
    if (!blpImage.isValid()) {
        // Cache misses briefly to avoid repeated expensive MPQ/disk probes.
        failedTextureCache_.insert(key);
        failedTextureRetryAt_[key] = lookupSerial + kFailedTextureRetryLookups;
        if (loggedTextureLoadFails_.insert(key).second) {
            core::Logger::getInstance().warning("Failed to load texture: ", path);
        }
        return whiteTexture_.get();
    }

    applyMagentaKeyIfNeeded(blpImage, key);

    size_t approxBytes = approxTextureBytesWithMips(blpImage.width, blpImage.height);
    if (textureCacheBytes_ + approxBytes > textureCacheBudgetBytes_) {
        static constexpr size_t kMaxFailedTextureCache = 200000;
        if (failedTextureCache_.size() < kMaxFailedTextureCache) {
            // Budget is saturated; avoid repeatedly decoding/uploading this texture.
            failedTextureCache_.insert(key);
            failedTextureRetryAt_[key] = lookupSerial + kFailedTextureRetryLookups;
        }
        if (textureBudgetRejectWarnings_ < 3) {
            core::Logger::getInstance().warning(
                "Character texture cache full (",
                textureCacheBytes_ / (1024 * 1024), " MB / ",
                textureCacheBudgetBytes_ / (1024 * 1024), " MB), rejecting texture: ",
                path);
        }
        ++textureBudgetRejectWarnings_;
        return whiteTexture_.get();
    }

    bool hasAlpha = false;
    for (size_t i = 3; i < blpImage.data.size(); i += 4) {
        if (blpImage.data[i] != 255) {
            hasAlpha = true;
            break;
        }
    }

    auto tex = std::make_unique<VkTexture>();
    tex->upload(*vkCtx_, blpImage.data.data(), blpImage.width, blpImage.height,
                VK_FORMAT_R8G8B8A8_UNORM, true);
    tex->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                       VK_SAMPLER_ADDRESS_MODE_REPEAT);

    VkTexture* texPtr = tex.get();

    TextureCacheEntry e;
    e.texture = std::move(tex);
    e.approxBytes = approxBytes;
    e.lastUse = ++textureCacheCounter_;
    e.hasAlpha = hasAlpha;

    // Launch normal map generation on background thread - CPU work is pure compute,
    // only the GPU upload (in processPendingNormalMaps) needs the main thread (~1-2ms).
    e.normalMapPending = queueNormalMapGeneration(
        key, std::vector<uint8_t>(blpImage.data.begin(), blpImage.data.end()),
        blpImage.width, blpImage.height);

    textureCacheBytes_ += e.approxBytes;
    texturePropsByPtr_[texPtr] = {.hasAlpha = hasAlpha};
    textureCache[key] = std::move(e);
    failedTextureCache_.erase(key);
    failedTextureRetryAt_.erase(key);

    core::Logger::getInstance().debug("Loaded character texture: ", path, " (", blpImage.width, "x", blpImage.height, ")");
    return texPtr;
}

void CharacterRenderer::processPendingNormalMaps(int budget) {
    if (!vkCtx_) return;

    // Collect completed results from background threads
    std::deque<NormalMapResult> ready;
    {
        std::lock_guard<std::mutex> lock(normalMapResultsMutex_);
        if (completedNormalMaps_.empty()) return;
        int count = std::min(budget, static_cast<int>(completedNormalMaps_.size()));
        for (int i = 0; i < count; i++) {
            ready.push_back(std::move(completedNormalMaps_.front()));
            completedNormalMaps_.pop_front();
        }
    }

    // GPU upload only (~1-2ms each) - CPU work already done on background thread
    for (auto& result : ready) {
        auto it = textureCache.find(result.cacheKey);
        if (it == textureCache.end()) continue;  // texture was evicted

        vkCtx_->beginUploadBatch();
        auto tex = std::make_unique<VkTexture>();
        bool ok = tex->upload(*vkCtx_, result.pixels.data(), result.width, result.height,
                              VK_FORMAT_R8G8B8A8_UNORM, true);
        if (ok) {
            tex->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                               VK_SAMPLER_ADDRESS_MODE_REPEAT);
            it->second.heightMapVariance = result.variance;
            it->second.approxBytes += approxTextureBytesWithMips(result.width, result.height);
            textureCacheBytes_ += approxTextureBytesWithMips(result.width, result.height);
            it->second.normalHeightMap = std::move(tex);
            if (it->second.texture) {
                normalMapByTexPtr_[it->second.texture.get()] = {
                    .normalMap = it->second.normalHeightMap.get(), .heightMapVariance = it->second.heightMapVariance};
            }
        }
        vkCtx_->endUploadBatch();
        it->second.normalMapPending = false;
    }
}

// Alpha-blend overlay onto composite at (dstX, dstY)
static void blitOverlay(std::vector<uint8_t>& composite, int compW, int compH,
                         const pipeline::BLPImage& overlay, int dstX, int dstY) {
    for (int sy = 0; sy < overlay.height; sy++) {
        int dy = dstY + sy;
        if (dy < 0 || dy >= compH) continue;
        for (int sx = 0; sx < overlay.width; sx++) {
            int dx = dstX + sx;
            if (dx < 0 || dx >= compW) continue;

            size_t srcIdx = (static_cast<size_t>(sy) * overlay.width + sx) * 4;
            size_t dstIdx = (static_cast<size_t>(dy) * compW + dx) * 4;

            uint8_t srcA = overlay.data[srcIdx + 3];
            if (srcA == 0) continue;

            if (srcA == 255) {
                composite[dstIdx + 0] = overlay.data[srcIdx + 0];
                composite[dstIdx + 1] = overlay.data[srcIdx + 1];
                composite[dstIdx + 2] = overlay.data[srcIdx + 2];
                composite[dstIdx + 3] = 255;
            } else {
                float alpha = srcA / 255.0f;
                float invAlpha = 1.0f - alpha;
                composite[dstIdx + 0] = static_cast<uint8_t>(overlay.data[srcIdx + 0] * alpha + composite[dstIdx + 0] * invAlpha);
                composite[dstIdx + 1] = static_cast<uint8_t>(overlay.data[srcIdx + 1] * alpha + composite[dstIdx + 1] * invAlpha);
                composite[dstIdx + 2] = static_cast<uint8_t>(overlay.data[srcIdx + 2] * alpha + composite[dstIdx + 2] * invAlpha);
                composite[dstIdx + 3] = std::max(composite[dstIdx + 3], srcA);
            }
        }
    }
}

// Nearest-neighbor NxN scale blit of overlay onto composite at (dstX, dstY)
// Blit an overlay resampled to an explicit destination size. The integer-scale
// version below only grows an overlay, and only by a whole factor, so an overlay
// that arrives larger than the region it belongs in was pasted at its own size
// and covered several regions of the atlas. Nearest-neighbour is enough here:
// these are small atlas patches, and the alternative was no resize at all.
static void blitOverlayResampled(std::vector<uint8_t>& composite, int compW, int compH,
                                 const pipeline::BLPImage& overlay,
                                 int dstX, int dstY, int dstW, int dstH) {
    if (dstW <= 0 || dstH <= 0 || overlay.width <= 0 || overlay.height <= 0) return;
    for (int y = 0; y < dstH; ++y) {
        const int dy = dstY + y;
        if (dy < 0 || dy >= compH) continue;
        const int sy = std::min(overlay.height - 1, y * overlay.height / dstH);
        for (int x = 0; x < dstW; ++x) {
            const int dx = dstX + x;
            if (dx < 0 || dx >= compW) continue;
            const int sx = std::min(overlay.width - 1, x * overlay.width / dstW);

            const size_t srcIdx = (static_cast<size_t>(sy) * overlay.width + sx) * 4;
            const uint8_t srcA = overlay.data[srcIdx + 3];
            if (srcA == 0) continue;

            const size_t dstIdx = (static_cast<size_t>(dy) * compW + dx) * 4;
            if (srcA == 255) {
                composite[dstIdx + 0] = overlay.data[srcIdx + 0];
                composite[dstIdx + 1] = overlay.data[srcIdx + 1];
                composite[dstIdx + 2] = overlay.data[srcIdx + 2];
                composite[dstIdx + 3] = 255;
            } else {
                const float alpha = srcA / 255.0f;
                const float inv = 1.0f - alpha;
                for (int c = 0; c < 3; ++c) {
                    composite[dstIdx + c] = static_cast<uint8_t>(
                        overlay.data[srcIdx + c] * alpha + composite[dstIdx + c] * inv);
                }
                composite[dstIdx + 3] = std::max(composite[dstIdx + 3], srcA);
            }
        }
    }
}

static void blitOverlayScaledN(std::vector<uint8_t>& composite, int compW, int compH,
                                const pipeline::BLPImage& overlay, int dstX, int dstY, int scale) {
    if (scale < 1) scale = 1;
    for (int sy = 0; sy < overlay.height; sy++) {
        for (int sx = 0; sx < overlay.width; sx++) {
            size_t srcIdx = (static_cast<size_t>(sy) * overlay.width + sx) * 4;
            uint8_t srcA = overlay.data[srcIdx + 3];
            if (srcA == 0) continue;

            // Write to scale x scale block of destination pixels
            for (int dy2 = 0; dy2 < scale; dy2++) {
                int dy = dstY + sy * scale + dy2;
                if (dy < 0 || dy >= compH) continue;
                for (int dx2 = 0; dx2 < scale; dx2++) {
                    int dx = dstX + sx * scale + dx2;
                    if (dx < 0 || dx >= compW) continue;

                    size_t dstIdx = (static_cast<size_t>(dy) * compW + dx) * 4;
                    if (srcA == 255) {
                        composite[dstIdx + 0] = overlay.data[srcIdx + 0];
                        composite[dstIdx + 1] = overlay.data[srcIdx + 1];
                        composite[dstIdx + 2] = overlay.data[srcIdx + 2];
                        composite[dstIdx + 3] = 255;
                    } else {
                        float alpha = srcA / 255.0f;
                        float invAlpha = 1.0f - alpha;
                        composite[dstIdx + 0] = static_cast<uint8_t>(overlay.data[srcIdx + 0] * alpha + composite[dstIdx + 0] * invAlpha);
                        composite[dstIdx + 1] = static_cast<uint8_t>(overlay.data[srcIdx + 1] * alpha + composite[dstIdx + 1] * invAlpha);
                        composite[dstIdx + 2] = static_cast<uint8_t>(overlay.data[srcIdx + 2] * alpha + composite[dstIdx + 2] * invAlpha);
                        composite[dstIdx + 3] = std::max(composite[dstIdx + 3], srcA);
                    }
                }
            }
        }
    }
}

// Legacy 2x wrapper
static void blitOverlayScaled2x(std::vector<uint8_t>& composite, int compW, int compH,
                                 const pipeline::BLPImage& overlay, int dstX, int dstY) {
    blitOverlayScaledN(composite, compW, compH, overlay, dstX, dstY, 2);
}

// Nearest-neighbor downscale blit: sample every Nth pixel from overlay
static void blitOverlayDownscaleN(std::vector<uint8_t>& composite, int compW, int compH,
                                   const pipeline::BLPImage& overlay, int dstX, int dstY, int scale) {
    if (scale < 2) { blitOverlay(composite, compW, compH, overlay, dstX, dstY); return; }
    int outW = overlay.width / scale;
    int outH = overlay.height / scale;
    for (int oy = 0; oy < outH; oy++) {
        int dy = dstY + oy;
        if (dy < 0 || dy >= compH) continue;
        for (int ox = 0; ox < outW; ox++) {
            int dx = dstX + ox;
            if (dx < 0 || dx >= compW) continue;

            int sx = ox * scale;
            int sy = oy * scale;
            size_t srcIdx = (static_cast<size_t>(sy) * overlay.width + sx) * 4;
            size_t dstIdx = (static_cast<size_t>(dy) * compW + dx) * 4;

            uint8_t srcA = overlay.data[srcIdx + 3];
            if (srcA == 0) continue;

            if (srcA == 255) {
                composite[dstIdx + 0] = overlay.data[srcIdx + 0];
                composite[dstIdx + 1] = overlay.data[srcIdx + 1];
                composite[dstIdx + 2] = overlay.data[srcIdx + 2];
                composite[dstIdx + 3] = 255;
            } else {
                float alpha = srcA / 255.0f;
                float invAlpha = 1.0f - alpha;
                composite[dstIdx + 0] = static_cast<uint8_t>(overlay.data[srcIdx + 0] * alpha + composite[dstIdx + 0] * invAlpha);
                composite[dstIdx + 1] = static_cast<uint8_t>(overlay.data[srcIdx + 1] * alpha + composite[dstIdx + 1] * invAlpha);
                composite[dstIdx + 2] = static_cast<uint8_t>(overlay.data[srcIdx + 2] * alpha + composite[dstIdx + 2] * invAlpha);
                composite[dstIdx + 3] = std::max(composite[dstIdx + 3], srcA);
            }
        }
    }
}

namespace {

/// Where a character-texture overlay belongs on the body atlas, in the
/// coordinates of the 256x256 reference atlas everything is expressed in.
///
/// One table, consulted twice: once to work out how big the canvas has to be
/// for the art being laid on it, and once to place each layer. It was written
/// out inline at the placement site alone, and then the size question could
/// only be answered by guessing.
struct AtlasRegion256 { int x, y, w, h; bool known; };

AtlasRegion256 regionFor(pipeline::SkinRegion region) {
    using R = pipeline::SkinRegion;
    switch (region) {
        case R::FaceUpper: return {.x = 0,   .y = 160, .w = 128, .h = 32, .known = true};
        case R::FaceLower: return {.x = 0,   .y = 192, .w = 128, .h = 64, .known = true};
        case R::Pelvis:    return {.x = 128, .y = 96,  .w = 128, .h = 64, .known = true};
        case R::Torso:     return {.x = 128, .y = 0,   .w = 128, .h = 64, .known = true};
        case R::FullAtlas: break;
    }
    return {.x = 0, .y = 0, .w = 0, .h = 0, .known = false};
}

/// The atlas scale a layer of this size implies for its region. A face authored
/// at 512x256 belongs in a 128x64 region, so it is asking for a 1024 atlas.
int impliedScale(const AtlasRegion256& region, int overlayWidth) {
    if (!region.known || region.w <= 0 || overlayWidth <= 0) return 1;
    int scale = overlayWidth / region.w;
    return scale < 1 ? 1 : scale;
}

}  // namespace

VkTexture* CharacterRenderer::compositeTextures(const std::vector<pipeline::SkinLayer>& layers) {
    std::vector<std::string> layerPaths;
    layerPaths.reserve(layers.size());
    for (const auto& layer : layers) layerPaths.push_back(layer.path);
    if (layerPaths.empty() || !assetManager || !assetManager->isInitialized()) {
        return whiteTexture_.get();
    }

    // Composite key is deterministic from layer set; if we've already built it,
    // reuse the existing GPU texture to keep live instance pointers valid.
    std::string cacheKey = "__composite__";
    for (const auto& lp : layerPaths) { cacheKey += '|'; cacheKey += lp; }
    auto cachedComposite = textureCache.find(cacheKey);
    if (cachedComposite != textureCache.end()) {
        cachedComposite->second.lastUse = ++textureCacheCounter_;
        return cachedComposite->second.texture.get();
    }

    // Load base layer
    pipeline::BLPImage base;
    if (predecodedBLPCache_) {
        std::string key = layerPaths[0];
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        auto pit = predecodedBLPCache_->find(key);
        if (pit != predecodedBLPCache_->end()) {
            base = std::move(pit->second);
            predecodedBLPCache_->erase(pit);
        }
    }
    if (!base.isValid()) base = assetManager->loadTexture(layerPaths[0]);
    if (!base.isValid()) {
        core::Logger::getInstance().warning("Composite: failed to load base layer: ", layerPaths[0]);
        return whiteTexture_.get();
    }
    applyMagentaKeyIfNeeded(base, layerPaths[0]);

    // Copy base pixel data as our working buffer
    std::vector<uint8_t> composite = base.data;
    int width = base.width;
    int height = base.height;

    core::Logger::getInstance().info("Composite: base layer ", width, "x", height, " from ", layerPaths[0]);

    // WoW character texture atlas regions (from WoW Model Viewer / CharComponentTextureSections)
    // Coordinates at 256x256 base resolution:
    // Region          X    Y    W    H
    // Base            0    0    256  256
    // Arm Upper       0    0    128  64
    // Arm Lower       0    64   128  64
    // Hand            0    128  128  32
    // Face Upper      0    160  128  32
    // Face Lower      0    192  128  64
    // Torso Upper     128  0    128  64
    // Torso Lower     128  64   128  32
    // Pelvis Upper    128  96   128  64
    // Pelvis Lower    128  160  128  64
    // Foot            128  224  128  32

    // Scale factor: base texture may be larger than the 256x256 reference atlas
    int coordScale = width / 256;
    if (coordScale < 1) coordScale = 1;

    // Load every overlay before deciding how big the canvas is.
    //
    // The body decided the atlas size on its own, and each overlay was then
    // squeezed into whatever region that gave it. An HD art set ships a body at
    // the size the stock one uses and a face at twice it - so a 512x256 face was
    // resampled down to 256x128 to fit a 512 body, which throws away exactly the
    // detail the art exists for and lands it soft next to a crisp body.
    //
    // The canvas is sized to the most demanding layer instead. Nothing changes
    // for art that agrees with its body, which is every set that shipped with
    // the game; a set that asks for more gets a bigger atlas and is placed at
    // its own resolution.
    struct LoadedOverlay { std::string path; pipeline::SkinRegion region; pipeline::BLPImage image; };
    std::vector<LoadedOverlay> overlays;
    overlays.reserve(layerPaths.size());
    int requiredScale = coordScale;
    int largestRegionScale = 1;
    bool sawRegionLayer = false;
    for (size_t layer = 1; layer < layerPaths.size(); layer++) {
        if (layerPaths[layer].empty()) continue;
        pipeline::BLPImage overlay;
        if (predecodedBLPCache_) {
            std::string key = layerPaths[layer];
            std::replace(key.begin(), key.end(), '/', '\\');
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            auto pit = predecodedBLPCache_->find(key);
            if (pit != predecodedBLPCache_->end()) {
                overlay = std::move(pit->second);
                predecodedBLPCache_->erase(pit);
            }
        }
        if (!overlay.isValid()) overlay = assetManager->loadTexture(layerPaths[layer]);
        if (!overlay.isValid()) {
            core::Logger::getInstance().warning("Composite: FAILED to load overlay: ",
                                                layerPaths[layer]);
            continue;
        }
        applyMagentaKeyIfNeeded(overlay, layerPaths[layer]);
        // A full-atlas layer speaks for itself and is not a region at all.
        if (overlay.width != width || overlay.height != height) {
            const AtlasRegion256 region = regionFor(layers[layer].region);
            if (region.known) {
                const int want = impliedScale(region, overlay.width);
                if (want > largestRegionScale) largestRegionScale = want;
                sawRegionLayer = true;
            }
        }
        overlays.push_back({.path = layerPaths[layer], .region = layers[layer].region,
                            .image = std::move(overlay)});
    }

    // Grow to the most demanding layer.
    //
    // A layer that does not fit its region is not merely higher resolution. A
    // draenei's HD faceLower is a front-facing head where the stock one is a
    // side profile, and a tauren's is a muzzle seen head on where the stock one
    // is the side of a head - different pictures, not larger ones, and shrinking
    // them into a region sized for the stock art puts the wrong thing on the
    // face. At 512x256 they are exactly their region on a 1024 atlas, which is
    // the size their scale is asking for.
    //
    // The cost is the layers that do fit: a body, a pelvis and a torso authored
    // for a 512 atlas get upscaled to sit beside them. That is softer, and
    // softer in the right place beats sharp in the wrong one. It applies only
    // to the four race and sex pairs that ship such a layer; every other set
    // agrees with its body and is untouched.
    if (sawRegionLayer && largestRegionScale > coordScale) {
        requiredScale = largestRegionScale;
    }

    if (requiredScale > coordScale) {
        const int newSize = 256 * requiredScale;
        std::vector<uint8_t> grown(static_cast<size_t>(newSize) * newSize * 4);
        const int factor = newSize / width;
        for (int y = 0; y < newSize; y++) {
            const int srcY = y / factor;
            for (int x = 0; x < newSize; x++) {
                const int srcIdx = (srcY * width + x / factor) * 4;
                const int dstIdx = (y * newSize + x) * 4;
                grown[dstIdx + 0] = composite[srcIdx + 0];
                grown[dstIdx + 1] = composite[srcIdx + 1];
                grown[dstIdx + 2] = composite[srcIdx + 2];
                grown[dstIdx + 3] = composite[srcIdx + 3];
            }
        }
        core::Logger::getInstance().info("Composite: body is ", width, "x", height,
                                         " but its art asks for ", newSize, "x", newSize,
                                         " - growing the atlas to keep the detail");
        composite = std::move(grown);
        width = height = newSize;
        coordScale = requiredScale;
    }

    // Alpha-blend each overlay onto the composite
    for (auto& loaded : overlays) {
        const pipeline::BLPImage& overlay = loaded.image;

        core::Logger::getInstance().info("Composite: overlay ", loaded.path,
            " (", overlay.width, "x", overlay.height, ")");

        if (overlay.width == width && overlay.height == height) {
            // Same size: full alpha-blend
            blitOverlay(composite, width, height, overlay, 0, 0);
        } else {
            // Where this layer belongs, from the one table that also sized the
            // canvas above.
            const AtlasRegion256 region = regionFor(loaded.region);
            if (!region.known) {
                // Unknown -- center placement as fallback
                const int cx = (width - overlay.width) / 2;
                const int cy = (height - overlay.height) / 2;
                core::Logger::getInstance().info("Composite: UNKNOWN region for '",
                    loaded.path, "', centering at (", cx, ",", cy, ")");
                blitOverlay(composite, width, height, overlay, cx, cy);
                continue;
            }
            int dstX = region.x, dstY = region.y;
            const int expectedW256 = region.w, expectedH256 = region.h;

            // Scale coordinates from 256-base to actual canvas
            dstX *= coordScale;
            dstY *= coordScale;

            // The region is a fixed fraction of the atlas, so the overlay has to
            // land at exactly this size whatever resolution it was authored at.
            // Growing it by a whole factor was not enough, because it only ever
            // grew: an overlay arriving larger than its region was pasted at its
            // own size, spilling across neighbouring regions and dragging every
            // feature on the head to the wrong scale. These assets ship at two
            // resolutions - a 256-wide face belongs in a 128-wide slot on a
            // 256-wide atlas - so the two can meet whenever a lookup resolves
            // the body and the face from different sets.
            const int expectedW = expectedW256 * coordScale;
            const int expectedH = expectedH256 * coordScale;
            const bool needsResample =
                (overlay.width != expectedW || overlay.height != expectedH);

            if (needsResample) {
                // Resampling here means this overlay was authored for a different
                // atlas size than the body it is going onto - the two came from
                // different art sets. It will be placed correctly, but a quarter
                // resolution face stretched over an HD head is soft and muddy
                // next to a crisp body, and that reads as the face not fitting.
                core::Logger::getInstance().warning(
                    "Composite: '", loaded.path, "' is ", overlay.width, "x",
                    overlay.height, " but its region on this ", width, "x", height,
                    " body is ", expectedW, "x", expectedH,
                    " - mismatched art sets; resampling to fit");
            } else {
                core::Logger::getInstance().info("Composite: placing '", loaded.path,
                    "' (", overlay.width, "x", overlay.height,
                    ") at (", dstX, ",", dstY, ") on ", width, "x", height);
            }

            if (needsResample) {
                blitOverlayResampled(composite, width, height, overlay,
                                     dstX, dstY, expectedW, expectedH);
            } else {
                blitOverlay(composite, width, height, overlay, dstX, dstY);
            }
        }
    }

    bleedAndStripMagentaKey(composite, width, height);
    const bool hasAlpha = hasNonOpaqueAlpha(composite);

    // Upload composite to GPU via VkTexture
    auto tex = std::make_unique<VkTexture>();
    tex->upload(*vkCtx_, composite.data(), width, height, VK_FORMAT_R8G8B8A8_UNORM, true);
    tex->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                       VK_SAMPLER_ADDRESS_MODE_REPEAT);

    VkTexture* texPtr = tex.get();

    // Store in texture cache with deterministic key.
    // Keep the first allocation for a key to avoid invalidating raw pointers
    // held by active render instances.
    TextureCacheEntry e;
    e.texture = std::move(tex);
    e.approxBytes = approxTextureBytesWithMips(width, height);
    e.lastUse = ++textureCacheCounter_;
    e.hasAlpha = hasAlpha;
    texturePropsByPtr_[texPtr] = {.hasAlpha = hasAlpha};
    // No derived normal map for a composited body, and this is why: the
    // derivation reads luminance as height, which holds for stone and bark and
    // does not hold for skin. Every freckle, every painted shadow under a
    // collarbone, becomes a ridge - and on a character that reads as stretch
    // marks. Art authored as a surface gets one; art authored as a person does
    // not.
    // Checked before emplacing, not after. emplace builds its node from the
    // arguments and then destroys that node if the key is already present --
    // and ~VkTexture frees nothing, so the texture goes in, comes back out
    // destroyed-but-not-freed, and there is no longer a pointer to free it by.
    if (auto existing = textureCache.find(cacheKey); existing != textureCache.end()) {
        e.texture->destroy(vkCtx_->getDevice(), vkCtx_->getAllocator());
        existing->second.lastUse = ++textureCacheCounter_;
        return existing->second.texture.get();
    }
    textureCache.emplace(cacheKey, std::move(e));

    core::Logger::getInstance().info("Composite texture created: ", width, "x", height, " from ", layerPaths.size(), " layers");
    return texPtr;
}

void CharacterRenderer::clearCompositeCache() {
    // Just clear the lookup map so next compositeWithRegions() creates fresh textures.
    // Don't delete GPU textures -- they may still be referenced by models or instances.
    // Orphaned textures will be cleaned up when their model/instance is destroyed.
    compositeCache_.clear();
}

VkTexture* CharacterRenderer::compositeWithRegions(const std::string& basePath,
                                                const std::vector<pipeline::SkinLayer>& baseLayers,
                                                const std::vector<std::pair<int, std::string>>& regionLayers) {
    // Build cache key from all inputs to avoid redundant compositing
    std::string cacheKey = basePath;
    for (const auto& bl : baseLayers) { cacheKey += '|'; cacheKey += bl.path; }
    cacheKey += '#';
    for (const auto& rl : regionLayers) {
        cacheKey += std::to_string(rl.first);
        cacheKey += ':';
        cacheKey += rl.second;
        cacheKey += ',';
    }
    auto cacheIt = compositeCache_.find(cacheKey);
    if (cacheIt != compositeCache_.end() && cacheIt->second != nullptr) {
        return cacheIt->second;
    }

    // If the lookup map was cleared, recover from the texture cache without
    // regenerating/replacing the underlying GPU texture.
    std::string storageKey = "__compositeRegions__" + cacheKey;
    auto cachedComposite = textureCache.find(storageKey);
    if (cachedComposite != textureCache.end()) {
        cachedComposite->second.lastUse = ++textureCacheCounter_;
        VkTexture* texPtr = cachedComposite->second.texture.get();
        compositeCache_[cacheKey] = texPtr;
        return texPtr;
    }

    // Region index -> pixel coordinates on the 256x256 base atlas
    // These are scaled up by (width/256, height/256) for larger textures (512x512, 1024x1024)
    static constexpr int regionCoords256[][2] = {
        {   0,   0 },  // 0 = ArmUpper
        {   0,  64 },  // 1 = ArmLower
        {   0, 128 },  // 2 = Hand
        { 128,   0 },  // 3 = TorsoUpper
        { 128,  64 },  // 4 = TorsoLower
        { 128,  96 },  // 5 = LegUpper
        { 128, 160 },  // 6 = LegLower
        { 128, 224 },  // 7 = Foot
    };

    // First, build base skin + underwear using existing compositeTextures
    // Load base composite into CPU buffer
    if (!assetManager || !assetManager->isInitialized()) {
        return whiteTexture_.get();
    }

    pipeline::BLPImage base;
    if (predecodedBLPCache_) {
        std::string key = basePath;
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        auto pit = predecodedBLPCache_->find(key);
        if (pit != predecodedBLPCache_->end()) {
            base = std::move(pit->second);
            predecodedBLPCache_->erase(pit);
        }
    }
    if (!base.isValid()) base = assetManager->loadTexture(basePath);
    if (!base.isValid()) {
        return whiteTexture_.get();
    }
    applyMagentaKeyIfNeeded(base, basePath);

    std::vector<uint8_t> composite;
    int width = base.width;
    int height = base.height;

    // No atlas growth on this path, and the reason is the equipment.
    //
    // Growing it here scales the region coordinates but not the art placed into
    // them: the equipment layers are authored for a 512 atlas, so on a 1024 one
    // they land at quarter size in the right corner of the right region, and a
    // fully armoured NPC comes out naked with fragments of armour scattered
    // over it. That is what growing this path did, and it is worse than what it
    // was meant to fix.
    //
    // The face it was meant to fix is a dwarf's, and a dwarf's HD faceLower is
    // a faithful 2x of the stock one - same parts in the same places - so
    // resampling it down gives back the stock picture. Softer, and right.
    // compositeTextures still grows, because it has no equipment to misplace.

    // If base texture is 256x256 (e.g., baked NPC texture), upscale to 512x512
    // so equipment regions can be composited at correct coordinates
    if (width == kBaseTexSize && height == kBaseTexSize && !regionLayers.empty()) {
        width = kUpscaleTexSize;
        height = kUpscaleTexSize;
        composite.resize(width * height * 4);
        // Simple 2x nearest-neighbor upscale
        for (int y = 0; y < kUpscaleTexSize; y++) {
            for (int x = 0; x < kUpscaleTexSize; x++) {
                int srcX = x / 2;
                int srcY = y / 2;
                int srcIdx = (srcY * kBaseTexSize + srcX) * 4;
                int dstIdx = (y * kUpscaleTexSize + x) * 4;
                composite[dstIdx + 0] = base.data[srcIdx + 0];
                composite[dstIdx + 1] = base.data[srcIdx + 1];
                composite[dstIdx + 2] = base.data[srcIdx + 2];
                composite[dstIdx + 3] = base.data[srcIdx + 3];
            }
        }
        core::Logger::getInstance().debug("compositeWithRegions: upscaled 256x256 to 512x512");
    } else {
        composite = base.data;
    }

    // Blend face + underwear overlays
    // If we upscaled from 256->512, scale coords and texels with blitOverlayScaled2x.
    // For native 512/1024 textures, face overlays are full atlas size (hit width==width branch).
    bool upscaled = (base.width == kBaseTexSize && base.height == kBaseTexSize && width == kUpscaleTexSize);
    for (const auto& baseLayer : baseLayers) {
        const std::string& ul = baseLayer.path;
        if (ul.empty()) continue;
        pipeline::BLPImage overlay;
        if (predecodedBLPCache_) {
            std::string key = ul;
            std::replace(key.begin(), key.end(), '/', '\\');
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            auto pit = predecodedBLPCache_->find(key);
            if (pit != predecodedBLPCache_->end()) {
                overlay = std::move(pit->second);
                predecodedBLPCache_->erase(pit);
            }
        }
        if (!overlay.isValid()) overlay = assetManager->loadTexture(ul);
        if (!overlay.isValid()) continue;
        applyMagentaKeyIfNeeded(overlay, ul);

        if (overlay.width == width && overlay.height == height) {
            blitOverlay(composite, width, height, overlay, 0, 0);
        } else {
            // WoW 256-scale atlas coordinates (from CharComponentTextureSections)
            int dstX = 0, dstY = 0;

            // Scale factor from 256-base coordinates to actual canvas size
            int coordScale = width / 256;
            if (coordScale < 1) coordScale = 1;
            bool useScale = true;

            const AtlasRegion256 region = regionFor(baseLayer.region);
            if (region.known) {
                dstX = region.x; dstY = region.y;
            } else {
                // Fallback: center overlay on canvas (already in canvas coords)
                dstX = (width - overlay.width) / 2;
                dstY = (height - overlay.height) / 2;
                useScale = false;
            }

            if (useScale) {
                dstX *= coordScale;
                dstY *= coordScale;
            }

            if (upscaled) {
                // Overlay is 256-base sized, needs 2x texel scaling for 512 canvas
                blitOverlayScaled2x(composite, width, height, overlay, dstX, dstY);
            } else {
                blitOverlay(composite, width, height, overlay, dstX, dstY);
            }
        }
    }

    // Expected region sizes on the 256x256 base atlas (scaled like coords)
    static constexpr int regionSizes256[][2] = {
        { 128,  64 },  // 0 = ArmUpper
        { 128,  64 },  // 1 = ArmLower
        { 128,  32 },  // 2 = Hand
        { 128,  64 },  // 3 = TorsoUpper
        { 128,  32 },  // 4 = TorsoLower
        { 128,  64 },  // 5 = LegUpper
        { 128,  64 },  // 6 = LegLower
        { 128,  32 },  // 7 = Foot
    };

    // Scale factor from 256-base to actual texture size
    int scaleX = width / 256;
    int scaleY = height / 256;
    if (scaleX < 1) scaleX = 1;
    if (scaleY < 1) scaleY = 1;

    // Now blit equipment region textures at explicit coordinates
    for (const auto& rl : regionLayers) {
        int regionIdx = rl.first;
        if (regionIdx < 0 || regionIdx >= 8) continue;

        pipeline::BLPImage overlay;
        if (predecodedBLPCache_) {
            std::string key = rl.second;
            std::replace(key.begin(), key.end(), '/', '\\');
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            auto pit = predecodedBLPCache_->find(key);
            if (pit != predecodedBLPCache_->end()) {
                overlay = std::move(pit->second);
                predecodedBLPCache_->erase(pit);
            }
        }
        if (!overlay.isValid()) overlay = assetManager->loadTexture(rl.second);
        if (!overlay.isValid()) {
            core::Logger::getInstance().warning("compositeWithRegions: failed to load ", rl.second);
            continue;
        }
        applyMagentaKeyIfNeeded(overlay, rl.second);

        int dstX = regionCoords256[regionIdx][0] * scaleX;
        int dstY = regionCoords256[regionIdx][1] * scaleY;

        // Expected full-resolution size for this region at current atlas scale
        int expectedW = regionSizes256[regionIdx][0] * scaleX;
        int expectedH = regionSizes256[regionIdx][1] * scaleY;
        if (overlay.width == expectedW && overlay.height == expectedH) {
            // Exact match - blit 1:1
            blitOverlay(composite, width, height, overlay, dstX, dstY);
        } else if (overlay.width * 2 == expectedW && overlay.height * 2 == expectedH) {
            // Overlay is half size - upscale 2x
            blitOverlayScaled2x(composite, width, height, overlay, dstX, dstY);
        } else if (overlay.width > expectedW && overlay.height > expectedH &&
                   expectedW > 0 && expectedH > 0) {
            // Overlay is larger than region (e.g. HD textures for 1024 atlas on 512 canvas)
            // Downscale to fit
            int dsX = overlay.width / expectedW;
            int dsY = overlay.height / expectedH;
            int ds = std::min(dsX, dsY);
            if (ds >= 2) {
                blitOverlayDownscaleN(composite, width, height, overlay, dstX, dstY, ds);
            } else {
                blitOverlay(composite, width, height, overlay, dstX, dstY);
            }
        } else {
            // Size mismatch - blit at natural size (may clip or leave gap)
            core::Logger::getInstance().warning("compositeWithRegions: region ", regionIdx,
                " at (", dstX, ",", dstY, ") overlay=", overlay.width, "x", overlay.height,
                " expected=", expectedW, "x", expectedH, " from ", rl.second);
            blitOverlay(composite, width, height, overlay, dstX, dstY);
        }
    }

    bleedAndStripMagentaKey(composite, width, height);
    const bool hasAlpha = hasNonOpaqueAlpha(composite);

    // Upload to GPU via VkTexture
    auto tex = std::make_unique<VkTexture>();
    tex->upload(*vkCtx_, composite.data(), width, height, VK_FORMAT_R8G8B8A8_UNORM, true);
    tex->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                       VK_SAMPLER_ADDRESS_MODE_REPEAT);

    VkTexture* texPtr = tex.get();

    // Store in texture cache.
    // Use emplace to avoid replacing an existing texture for this key; replacing
    // would invalidate pointers currently bound to active instances.
    TextureCacheEntry entry;
    entry.texture = std::move(tex);
    entry.approxBytes = approxTextureBytesWithMips(width, height);
    entry.lastUse = ++textureCacheCounter_;
    entry.hasAlpha = hasAlpha;
    texturePropsByPtr_[texPtr] = {.hasAlpha = hasAlpha};
    // Skin again, with armour composited onto it. Same reason as above.
    // Checked before emplacing: see the note in compositeTexture. Testing
    // ins.second afterwards is too late -- by then the texture has been moved
    // into a node that emplace already destroyed, leaking it with no handle
    // left to free.
    if (auto existing = textureCache.find(storageKey); existing != textureCache.end()) {
        entry.texture->destroy(vkCtx_->getDevice(), vkCtx_->getAllocator());
        existing->second.lastUse = ++textureCacheCounter_;
        compositeCache_[cacheKey] = existing->second.texture.get();
        return existing->second.texture.get();
    }
    textureCache.emplace(storageKey, std::move(entry));

    core::Logger::getInstance().debug("compositeWithRegions: created ", width, "x", height,
        " texture with ", regionLayers.size(), " equipment regions");
    compositeCache_[cacheKey] = texPtr;
    return texPtr;
}

void CharacterRenderer::setModelTexture(uint32_t modelId, uint32_t textureSlot, VkTexture* texture) {
    auto it = models.find(modelId);
    if (it == models.end()) {
        core::Logger::getInstance().warning("setModelTexture: model ", modelId, " not found");
        return;
    }

    auto& gpuModel = it->second;
    if (textureSlot >= gpuModel.textureIds.size()) {
        core::Logger::getInstance().warning("setModelTexture: slot ", textureSlot, " out of range (", gpuModel.textureIds.size(), " textures)");
        return;
    }

    gpuModel.textureIds[textureSlot] = texture;
    core::Logger::getInstance().debug("Replaced model ", modelId, " texture slot ", textureSlot, " with composited texture");
}
bool CharacterRenderer::loadModel(const pipeline::M2Model& model, uint32_t id) {
    // A model may be emitters only (item visuals such as
    // Spells/Enchantments/BlueFlame_Low.m2: one particle emitter, no mesh,
    // drawn through syncEmitters) or bones only (InvisibleStalker.m2, loaded
    // for its bones, attachments and bounds; drawing skips it).
    if (!model.isValid() && !hasEffectEmitters(model) && model.bones.empty()) {
        core::Logger::getInstance().error("Cannot load invalid M2 model");
        return false;
    }

    auto existingIt = models.find(id);
    if (existingIt != models.end()) {
        core::Logger::getInstance().warning("Model ID ", id, " already loaded, replacing");
        destroyModelGPU(existingIt->second, /*defer=*/true);
        models.erase(existingIt);
    }

    M2ModelGPU gpuModel;
    gpuModel.data = model;
    gpuModel.handGrip = makeHandGripPose(model);
    gpuModel.hasBillboardBones = std::any_of(model.bones.begin(), model.bones.end(),
        [](const pipeline::M2Bone& bone) { return isBillboardBone(bone.flags); });
    if (!model.vertices.empty()) {
        gpuModel.visualBoundMin = glm::vec3(std::numeric_limits<float>::max());
        gpuModel.visualBoundMax = glm::vec3(-std::numeric_limits<float>::max());
        for (const auto& vertex : model.vertices) {
            if (!std::isfinite(vertex.position.x) || !std::isfinite(vertex.position.y) ||
                !std::isfinite(vertex.position.z)) continue;
            gpuModel.visualBoundMin = glm::min(gpuModel.visualBoundMin, vertex.position);
            gpuModel.visualBoundMax = glm::max(gpuModel.visualBoundMax, vertex.position);
        }
        if (gpuModel.visualBoundMin.x <= gpuModel.visualBoundMax.x) {
            gpuModel.visualBoundRadius =
                glm::length(gpuModel.visualBoundMax - gpuModel.visualBoundMin) * 0.5f;
        } else {
            gpuModel.visualBoundMin = glm::vec3(0.0f);
            gpuModel.visualBoundMax = glm::vec3(0.0f);
        }
    }
    const auto classification = classifyM2Model(
        model.name, model.boundMin, model.boundMax,
        model.vertices.size(), model.particleEmitters.size());
    gpuModel.isSkyBird = classification.isSkyBird;

    // Every model this renderer takes on, named once.
    //
    // The same line M2Renderer::loadModel carries, and it has to be in both:
    // creatures and players are drawn here, not there, so a diagnostic that
    // only named M2Renderer's models reported four hundred doodads and not one
    // creature. Three rounds of the Elemental Slave's white sheets were spent
    // reading M2Renderer's particle, glow and bone code before it was noticed
    // that the creature never goes through any of it.
    //
    // The emitter count is worth having here for its own reason: this renderer
    // reads it to classify and then draws none of them, so a creature whose
    // effects are missing entirely says so on this line.
    // Behind the same switch as M2Renderer's: an inventory rather than a
    // fault, and 41 more lines on top of that one's 197.
    static const bool kLoadDiag = core::envFlagEnabled("WOWEE_M2_LOAD_DIAG", false);
    if (kLoadDiag) {
        static core::LogBudget characterLoadBudget(300, "character models named at load");
        if (characterLoadBudget.take()) {
            LOG_WARNING("Character M2 load: '",
                        model.name.empty() ? "<unnamed>" : model.name,
                        "' id=", id,
                        " verts=", model.vertices.size(),
                        " emitters=", model.particleEmitters.size(),
                        " (not drawn)",
                        " ribbons=", model.ribbonEmitters.size());
        }
    }

    // Batch all GPU uploads (VB, IB, textures) into a single command buffer
    // submission with one fence wait, instead of one fence wait per upload.
    vkCtx_->beginUploadBatch();

    // Setup GPU buffers
    setupModelBuffers(gpuModel);

    // Calculate bind pose
    calculateBindPose(gpuModel);

    // Load textures from model.
    //
    // Only type 0 names its own file. Every other type is a slot the client
    // fills: the body and hair from CharSections, the monster skins from
    // CreatureDisplayInfo, the tabard from the guild. Whatever name a model
    // carries on one of those is leftover from whoever built it, and loading
    // it is loading the wrong thing.
    //
    // It reads as nothing on the shipped data, where those names are empty -
    // of 946 creature models and 38 character models, not one names a
    // replaceable slot, and the only three among 8205 item models are
    // Blizzard's own build machine ("Z:\World of Warcraft Proj Server\...")
    // and could never have resolved. It is imported models that carry them:
    // 103 of 784 from a Legion installation, naming Legion paths this
    // installation does not have. The boar's mane asked for "maehne" and drew
    // untextured when nothing answered, because CreatureDisplayInfo has no
    // second skin for it to be overwritten with.
    for (const auto& tex : model.textures) {
        VkTexture* texPtr = tex.type == 0 ? loadTexture(tex.filename) : nullptr;
        gpuModel.textureIds.push_back(texPtr);
    }

    vkCtx_->endUploadBatch();

    // Precompute batch render order (priorityPlane, skinSectionIndex, materialLayer).
    // The result depends only on the model, so caching it here removes the per-frame
    // per-instance allocate + sort from render().
    gpuModel.sortedBatchIndices.resize(gpuModel.data.batches.size());
    std::iota(gpuModel.sortedBatchIndices.begin(), gpuModel.sortedBatchIndices.end(), 0);
    std::stable_sort(gpuModel.sortedBatchIndices.begin(), gpuModel.sortedBatchIndices.end(),
        [&batches = gpuModel.data.batches](size_t a, size_t b) {
            const auto& ba = batches[a];
            const auto& bb = batches[b];
            return characterBatchDrawsBefore(
                ba.priorityPlane, ba.skinSectionIndex, ba.materialLayer,
                bb.priorityPlane, bb.skinSectionIndex, bb.materialLayer);
        });


    models[id] = std::move(gpuModel);

    core::Logger::getInstance().debug("Loaded M2 model ", id, " (", model.vertices.size(),
                       " verts, ", model.bones.size(), " bones, ", model.sequences.size(),
                       " anims, ", model.textures.size(), " textures)");

    return true;
}

void CharacterRenderer::setupModelBuffers(M2ModelGPU& gpuModel) {
    auto& model = gpuModel.data;

    if (model.vertices.empty() || model.indices.empty()) return;

    const size_t vertCount = model.vertices.size();
    const size_t idxCount = model.indices.size();

    // Build expanded GPU vertex buffer with tangents (Lengyel's method)
    std::vector<CharVertexGPU> gpuVerts(vertCount);
    std::vector<glm::vec3> tanAccum(vertCount, glm::vec3(0.0f));
    std::vector<glm::vec3> bitanAccum(vertCount, glm::vec3(0.0f));

    // Copy base vertex data
    size_t numBones = model.bones.size();
    int outOfRangeCount = 0, nonzeroWeightOOR = 0;
    for (size_t i = 0; i < vertCount; i++) {
        const auto& src = model.vertices[i];
        auto& dst = gpuVerts[i];
        dst.position = src.position;
        std::memcpy(dst.boneWeights, src.boneWeights, 4);
        std::memcpy(dst.boneIndices, src.boneIndices, 4);
        dst.normal = src.normal;
        dst.texCoords = src.texCoords[0];
        dst.texCoords2 = src.texCoords[1];
        dst.tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f); // default

        // Diagnostic: check bone indices
        for (int j = 0; j < 4; j++) {
            uint8_t bi = src.boneIndices[j];
            uint8_t bw = src.boneWeights[j];
            if (bi >= numBones) {
                outOfRangeCount++;
                if (bw > 0) nonzeroWeightOOR++;
            }
        }
    }
    // A bone index past the end of the bone list, which is a broken model or a
    // misread one.
    //
    // An index at or above 128 is not that: it is what any model with more than
    // 128 bones has, and the character models have 219. Warning on it fired on
    // every character in the world and reported outOfRange=0 every time - a
    // line per model saying nothing was wrong, in a log whose whole value is
    // that what is in it is.
    if (outOfRangeCount > 0) {
        LOG_WARNING("Model has bone indices past its bone list: bones=", numBones,
                    " verts=", vertCount, " outOfRange=", outOfRangeCount,
                    " (nonzeroWeight=", nonzeroWeightOOR, ")",
                    " - those vertices skin to nothing and collapse to the origin");
    }

    // Accumulate tangent/bitangent per triangle
    for (size_t i = 0; i + 2 < idxCount; i += 3) {
        uint16_t i0 = model.indices[i], i1 = model.indices[i+1], i2 = model.indices[i+2];
        if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount) continue;

        const glm::vec3& p0 = gpuVerts[i0].position;
        const glm::vec3& p1 = gpuVerts[i1].position;
        const glm::vec3& p2 = gpuVerts[i2].position;
        const glm::vec2& uv0 = gpuVerts[i0].texCoords;
        const glm::vec2& uv1 = gpuVerts[i1].texCoords;
        const glm::vec2& uv2 = gpuVerts[i2].texCoords;

        glm::vec3 edge1 = p1 - p0;
        glm::vec3 edge2 = p2 - p0;
        glm::vec2 duv1 = uv1 - uv0;
        glm::vec2 duv2 = uv2 - uv0;

        float det = duv1.x * duv2.y - duv2.x * duv1.y;
        if (std::abs(det) < 1e-8f) continue;
        float invDet = 1.0f / det;

        glm::vec3 t = (edge1 * duv2.y - edge2 * duv1.y) * invDet;
        glm::vec3 b = (edge2 * duv1.x - edge1 * duv2.x) * invDet;

        tanAccum[i0] += t; tanAccum[i1] += t; tanAccum[i2] += t;
        bitanAccum[i0] += b; bitanAccum[i1] += b; bitanAccum[i2] += b;
    }

    // Orthogonalize and compute handedness
    for (size_t i = 0; i < vertCount; i++) {
        const glm::vec3& n = gpuVerts[i].normal;
        const glm::vec3& t = tanAccum[i];
        if (glm::dot(t, t) < 1e-8f) {
            gpuVerts[i].tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
            continue;
        }
        // Gram-Schmidt orthogonalize
        glm::vec3 tOrtho = glm::normalize(t - n * glm::dot(n, t));
        float w = (glm::dot(glm::cross(n, t), bitanAccum[i]) < 0.0f) ? -1.0f : 1.0f;
        gpuVerts[i].tangent = glm::vec4(tOrtho, w);
    }

    // Upload vertex buffer (CharVertexGPU, 64 bytes per vertex)
    auto vb = uploadBuffer(*vkCtx_,
        gpuVerts.data(),
        gpuVerts.size() * sizeof(CharVertexGPU),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    gpuModel.vertexBuffer = vb.buffer;
    gpuModel.vertexAlloc = vb.allocation;
    gpuModel.vertexCount = static_cast<uint32_t>(vertCount);

    // Upload index buffer
    auto ib = uploadBuffer(*vkCtx_,
        model.indices.data(),
        idxCount * sizeof(uint16_t),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    gpuModel.indexBuffer = ib.buffer;
    gpuModel.indexAlloc = ib.allocation;
    gpuModel.indexCount = static_cast<uint32_t>(idxCount);
}

void CharacterRenderer::calculateBindPose(M2ModelGPU& gpuModel) {
    auto& bones = gpuModel.data.bones;
    size_t numBones = bones.size();
    gpuModel.bindPose.resize(numBones);

    // Compute full hierarchical rest pose, then invert.
    // Each bone's rest position is T(pivot), composed with its parent chain.
    std::vector<glm::mat4> restPose(numBones);
    for (size_t i = 0; i < numBones; i++) {
        glm::mat4 local = glm::translate(glm::mat4(1.0f), bones[i].pivot);
        if (bones[i].parentBone >= 0 && static_cast<size_t>(bones[i].parentBone) < numBones) {
            restPose[i] = restPose[bones[i].parentBone] * local;
        } else {
            restPose[i] = local;
        }
        gpuModel.bindPose[i] = glm::inverse(restPose[i]);
    }
}

uint32_t CharacterRenderer::createInstance(uint32_t modelId, const glm::vec3& position,
                                           const glm::vec3& rotation, float scale) {
    auto modelIt = models.find(modelId);
    if (modelIt == models.end()) {
        core::Logger::getInstance().error("Cannot create instance: model ", modelId, " not loaded");
        return 0;
    }

    CharacterInstance instance;
    instance.id = nextInstanceId++;
    instance.modelId = modelId;
    instance.position = position;
    instance.rotation = rotation;
    instance.scale = scale;
    instance.initialModelMatrix = getModelMatrix(instance);

    // Initialize bone matrices to identity
    auto& gpuRef = modelIt->second;
    instance.boneMatrices.resize(std::max(static_cast<size_t>(1), gpuRef.data.bones.size()), glm::mat4(1.0f));
    instance.cachedModel = &gpuRef;

    uint32_t id = instance.id;
    instances[id] = std::move(instance);
    return id;
}

void CharacterRenderer::setLocomotionSpeed(uint32_t instanceId, float speed) {
    assert(std::isfinite(speed) && speed >= 0.0f);
    instances.at(instanceId).locomotionSpeed = speed;
}

float CharacterRenderer::getLocomotionSpeed(uint32_t instanceId) const {
    const auto it = instances.find(instanceId);
    return it != instances.end() ? it->second.locomotionSpeed : -1.0f;
}

void CharacterRenderer::loadAnimationData() {
    if (animationFallbackLoaded_) return;
    animationFallbackLoaded_ = true;
    const auto dbc = assetManager ? assetManager->loadDBC("AnimationData.dbc") : nullptr;
    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("AnimationData") : nullptr;
    const uint32_t field = layout ? layout->field("Fallback") : 0xFFFFFFFFu;
    if (!dbc || field == 0xFFFFFFFFu || field >= dbc->getFieldCount()) {
        LOG_ERROR("AnimationData.dbc or its Fallback column is unavailable; "
                  "missing animations play the model's first sequence");
        return;
    }
    // Flags: 0x20 holds the last frame (LootHold, Dead), 0x10 plays reversed
    // (LootUp). Dead (6) falls back to Death (1) with 0x20.
    const uint32_t flagsField = layout->tryField("Flags");
    if (flagsField == 0xFFFFFFFFu || flagsField >= dbc->getFieldCount())
        throw std::runtime_error("dbc_layouts.json lacks AnimationData Flags; deploy current expansion metadata");
    const uint32_t weaponField = layout->tryField("WeaponFlags");
    if (weaponField == 0xFFFFFFFFu || weaponField >= dbc->getFieldCount())
        throw std::runtime_error("dbc_layouts.json lacks AnimationData WeaponFlags; deploy current expansion metadata");
    const uint32_t layoutBodyField = layout->tryField("BodyFlags");
    const uint32_t bodyField = layoutBodyField != 0xFFFFFFFFu ? layoutBodyField : (weaponField + 1u);
    assert(bodyField < dbc->getFieldCount());
    for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
        const uint32_t id = dbc->getUInt32(r, 0);
        animationFallback_[id] = dbc->getUInt32(r, field);
        animationFlags_[id] = dbc->getUInt32(r, flagsField);
        animationWeaponFlags_[id] = dbc->getUInt32(r, weaponField);
        animationBodyFlags_[id] = dbc->getUInt32(r, bodyField);
    }
}

std::optional<uint32_t> CharacterRenderer::animationFallback(uint32_t animationId) {
    loadAnimationData();
    const auto it = animationFallback_.find(animationId);
    if (it == animationFallback_.end()) return std::nullopt;
    return it->second;
}

uint32_t CharacterRenderer::animationFlags(uint32_t animationId) {
    loadAnimationData();
    const auto it = animationFlags_.find(animationId);
    return it == animationFlags_.end() ? 0u : it->second;
}

uint32_t CharacterRenderer::animationBodyFlags(uint32_t animationId) {
    loadAnimationData();
    const auto it = animationBodyFlags_.find(animationId);
    return it == animationBodyFlags_.end() ? 0u : it->second;
}

std::optional<PlayableStandIn> CharacterRenderer::playableStandIn(const pipeline::M2Model& model,
                                                                  uint32_t animationId) {
    return resolvePlayableStandIn(
        animationId, model.playableAnimations,
        [&](uint32_t id) {
            return std::any_of(model.sequences.begin(), model.sequences.end(),
                               [id](const auto& sequence) { return sequence.id == id; });
        },
        [this](uint32_t id) { return animationFallback(id); },
        [this](uint32_t id) { return animationFlags(id); });
}

bool CharacterRenderer::isInstanceDead(uint32_t instanceId) const {
    const auto it = instances.find(instanceId);
    return it != instances.end() && it->second.isDead;
}

void CharacterRenderer::playAnimation(uint32_t instanceId, uint32_t animationId, bool loop,
                                      uint32_t oneShotReturnAnim, bool holdFinalPose) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) {
        core::Logger::getInstance().warning("Cannot play animation: instance ", instanceId, " not found");
        return;
    }

    auto& instance = it->second;
    // SpellVisualKit CharProc 11 freezes the unit in its current pose until
    // the aura clears; allow only the initial sequence selection when none
    // has been bound yet (e.g. a statue spawning already carrying Stoned).
    if (!frozenAnimationAllowsPlay(instance.kitAnimationFrozen, instance.currentSequenceIndex)) {
        return;
    }
    if (animationId == anim::STUN && instance.auraStateAnimId != 0 &&
        hasAnimation(instanceId, instance.auraStateAnimId)) {
        animationId = instance.auraStateAnimId;
        loop = true;
    }
    syncAttachedWeaponAnimations(instanceId, animationId);
    auto& model = models[instance.modelId].data;

    int clearedShuffleUpperSeq = -1;
    float clearedShuffleUpperTime = 0.0f;

    // A rider keeps its seat (rider_pose.hpp): seat poses are Mount, the
    // rest plays from SpineLow up. A model without the requested animation
    // shows its AnimationData fallback there; one that falls back to a seat
    // pose leaves the rider seated.
    if (instance.riding && (animationId == anim::DEATH || animationId == anim::DEAD)) {
        instance.upperBodySequenceIndex = -1;
        instance.upperBodyFromTurnShuffle = false;
        instance.upperBodyOneShotMaxDurationMs = 0.0f;
        instance.upperBodyReturnAnim = 0;
        instance.pendingMeleeSwing.clear();
    } else if (instance.riding) {
        const auto riderSequence = [&](uint32_t wanted) -> uint32_t {
            for (int hop = 0; hop < 16; ++hop) {
                if (riderKeepsSeat(wanted)) return 0;
                for (const auto& sequence : model.sequences)
                    if (sequence.id == wanted && sequence.variationIndex == 0 && sequence.duration > 0)
                        return wanted;
                const auto next = animationFallback(wanted);
                if (!next || *next == wanted) return 0;
                wanted = *next;
            }
            return 0;
        };
        const bool hasSpine = std::any_of(model.bones.begin(), model.bones.end(),
            [](const auto& bone) { return bone.keyBoneId == kKeyBoneSpineLow; });
        if (hasSpine) {
            if (riderKeepsSeat(animationId)) {
                // Mount itself is the per-frame seat repair and the mount's
                // locomotion changes; it leaves a cast or swing running.
                if (animationId != anim::MOUNT) {
                    instance.upperBodySequenceIndex = -1;
                    instance.upperBodyFromTurnShuffle = false;
                    instance.upperBodyOneShotMaxDurationMs = 0.0f;
                    instance.upperBodyReturnAnim = 0;
                }
                if (instance.currentAnimationId == anim::MOUNT && instance.currentSequenceIndex >= 0) return;
                animationId = anim::MOUNT;
                loop = true;
            } else {
                const uint32_t upper = riderSequence(animationId);
                if (upper == 0) return;
                const uint32_t held = loop ? 0 : riderSequence(oneShotReturnAnim);
                setUpperBodyAnimation(instanceId, 0);
                setUpperBodyAnimation(instanceId, upper, loop);
                instance.upperBodyReturnAnim = held;
                return;
            }
        }
    } else {
        const bool hasSpine = std::any_of(model.bones.begin(), model.bones.end(),
            [](const auto& bone) { return bone.keyBoneId == kKeyBoneSpineLow; });
        const auto buildUpperBodyMask = [&]() {
            instance.upperBodyBones.assign(model.bones.size(), false);
            for (size_t i = 0; i < model.bones.size(); ++i) {
                const auto& bone = model.bones[i];
                assert(bone.parentBone < static_cast<int>(i));
                const bool spine = bone.keyBoneId == kKeyBoneSpineLow;
                instance.upperBodyBones[i] = spine ||
                    (bone.parentBone >= 0 && instance.upperBodyBones[bone.parentBone]);
            }
        };
        const uint32_t curBodyFlags = animationBodyFlags(instance.currentAnimationId);
        const uint32_t incBodyFlags = animationBodyFlags(animationId);
        // 1) A one-shot upper-body action (swing, instant cast, wound, parry)
        // arriving while the unit is already running/walking plays from SpineLow
        // upward so the legs keep moving.
        if (shouldPlayOnUpperBodyOverLocomotion({
                .hasSpineLow = hasSpine,
                .riding = false,
                .currentSequenceValid = instance.currentSequenceIndex >= 0 &&
                    static_cast<size_t>(instance.currentSequenceIndex) < model.sequences.size(),
                .currentLoop = instance.animationLoop,
                .currentAnimId = instance.currentAnimationId,
                .currentBodyFlags = curBodyFlags,
                .incomingAnimId = animationId,
                .incomingBodyFlags = incBodyFlags,
                .incomingLoop = loop,
                .incomingHoldFinalPose = holdFinalPose,
            })) {
            int seqIdx = -1;
            static std::mt19937 upperVariationRandom(std::random_device{}());
            if (const auto drawn = drawSequenceVariation(model.sequences, animationId, upperVariationRandom)) {
                if (model.sequences[drawn->index].duration > 0) seqIdx = drawn->index;
            }
            if (seqIdx < 0) {
                if (const auto standIn = playableStandIn(model, animationId);
                    standIn && !standIn->frozenAtEnd && !standIn->reversed) {
                    if (standInAllowsVariationDraw(*standIn, animationId, /*loop=*/false)) {
                        if (const auto drawn = drawSequenceVariation(model.sequences, standIn->animationId, upperVariationRandom)) {
                            if (model.sequences[drawn->index].duration > 0) seqIdx = drawn->index;
                        }
                    }
                    if (seqIdx < 0) {
                        for (size_t i = 0; i < model.sequences.size(); ++i) {
                            if (model.sequences[i].id != standIn->animationId || model.sequences[i].duration == 0)
                                continue;
                            seqIdx = static_cast<int>(i);
                            if (model.sequences[i].variationIndex == 0) break;
                        }
                    }
                }
            }
            if (seqIdx >= 0) {
                uint32_t returnStance = 0;
                if (instance.upperBodySequenceIndex >= 0) {
                    if (instance.upperBodyFromTurnShuffle &&
                        static_cast<size_t>(instance.upperBodySequenceIndex) < model.sequences.size()) {
                        returnStance = model.sequences[instance.upperBodySequenceIndex].id;
                    }
                    instance.upperBodyBlendSequence = instance.upperBodySequenceIndex;
                    instance.upperBodyBlendTime = instance.upperBodyAnimationTime;
                } else if (instance.currentSequenceIndex >= 0) {
                    instance.upperBodyBlendSequence = instance.currentSequenceIndex;
                    instance.upperBodyBlendTime = animationSampleTime(
                        instance.currentAnimationId, model.sequences[instance.currentSequenceIndex],
                        instance.animationTime, instance.playReversed);
                }
                instance.upperBodyBlendElapsed = 0.0f;
                instance.upperBodyBlendDuration = static_cast<float>(model.sequences[seqIdx].blendTime);
                if (instance.upperBodyBlendDuration <= 0.0f) instance.upperBodyBlendSequence = -1;
                instance.upperBodySequenceIndex = seqIdx;
                instance.upperBodyAnimationTime = 0.0f;
                instance.upperBodyAnimationLoop = false;
                instance.upperBodyFromTurnShuffle = false;
                instance.upperBodyOneShotMaxDurationMs = 0.0f;
                instance.upperBodyReturnAnim = returnStance;
                buildUpperBodyMask();
                return;
            }
        }
        // 2) Starting locomotion (Run/Walk/Swim) while an upper-body one-shot
        // (e.g. a Felguard's melee swing) is still in progress promotes that
        // swing seamlessly onto the upper-body layer at its current timestamp
        // while the legs immediately begin running.
        const bool prevValid = instance.currentSequenceIndex >= 0 &&
            static_cast<size_t>(instance.currentSequenceIndex) < model.sequences.size();
        const float prevDuration = prevValid
            ? static_cast<float>(model.sequences[instance.currentSequenceIndex].duration) : 0.0f;
        if (shouldPromoteToUpperBodyOnBaseChange({
                .hasSpineLow = hasSpine,
                .riding = false,
                .previousSequenceValid = prevValid,
                .previousLoop = instance.animationLoop,
                .previousAnimId = instance.currentAnimationId,
                .previousBodyFlags = curBodyFlags,
                .previousTimeMs = instance.animationTime,
                .previousDurationMs = prevDuration,
                .incomingAnimId = animationId,
                .incomingBodyFlags = incBodyFlags,
                .incomingLoop = loop,
            })) {
            instance.upperBodySequenceIndex = instance.currentSequenceIndex;
            instance.upperBodyAnimationTime = instance.animationTime;
            instance.upperBodyAnimationLoop = false;
            instance.upperBodyFromTurnShuffle = false;
            instance.upperBodyOneShotMaxDurationMs = instance.oneShotMaxDurationMs;
            instance.upperBodyReturnAnim = 0;
            instance.upperBodyBlendSequence = -1;
            buildUpperBodyMask();
        } else if (shouldPreserveUpperBodyStanceOnShuffle({
                .hasSpineLow = hasSpine,
                .riding = false,
                .previousSequenceValid = prevValid,
                .previousLoop = instance.animationLoop,
                .previousAnimId = instance.currentAnimationId,
                .upperBodyActive = instance.upperBodySequenceIndex >= 0,
                .incomingAnimId = animationId,
                .incomingLoop = loop,
            })) {
            // ShuffleLeft/ShuffleRight only author lower-body footwork on TBC
            // playable models; keep the stationary stance looping above SpineLow.
            instance.upperBodySequenceIndex = instance.currentSequenceIndex;
            instance.upperBodyAnimationTime = instance.animationTime;
            instance.upperBodyAnimationLoop = true;
            instance.upperBodyFromTurnShuffle = true;
            instance.upperBodyOneShotMaxDurationMs = 0.0f;
            instance.upperBodyReturnAnim = 0;
            instance.upperBodyBlendSequence = -1;
            buildUpperBodyMask();
        } else if (instance.upperBodyFromTurnShuffle && !isTurnShuffleAnimation(animationId)) {
            if (instance.upperBodySequenceIndex >= 0 &&
                static_cast<size_t>(instance.upperBodySequenceIndex) < model.sequences.size()) {
                clearedShuffleUpperSeq = instance.upperBodySequenceIndex;
                clearedShuffleUpperTime = instance.upperBodyAnimationTime;
            }
            instance.upperBodySequenceIndex = -1;
            instance.upperBodyAnimationTime = 0.0f;
            instance.upperBodyFromTurnShuffle = false;
            instance.upperBodyOneShotMaxDurationMs = 0.0f;
            instance.upperBodyReturnAnim = 0;
            instance.upperBodyBlendSequence = -1;
        } else if (instance.upperBodySequenceIndex >= 0 &&
                   !upperBodyAllowsBase(animationId, incBodyFlags, false)) {
            instance.upperBodySequenceIndex = -1;
            instance.upperBodyAnimationTime = 0.0f;
            instance.upperBodyFromTurnShuffle = false;
            instance.upperBodyOneShotMaxDurationMs = 0.0f;
            instance.upperBodyReturnAnim = 0;
            instance.upperBodyBlendSequence = -1;
            instance.pendingMeleeSwing.clear();
        }
    }

    if (!isMeleeSwingAnimation(animationId) &&
        !(instance.upperBodySequenceIndex >= 0 && !instance.upperBodyAnimationLoop)) {
        instance.pendingMeleeSwing.clear();
    } else if (instance.pendingMeleeSwing.valid()) {
        instance.pendingMeleeSwing.returnAnim = retargetPendingMeleeReturnOnBaseChange(
            instance.pendingMeleeSwing.returnAnim, animationId, loop,
            instance.upperBodySequenceIndex >= 0 && !instance.upperBodyAnimationLoop,
            instance.riding);
    }

    instance.oneShotReturnAnim = loop ? 0 : oneShotReturnAnim;
    instance.holdFinalPose = holdFinalPose;

    // Track death state for preventing movement while dead
    if (animationId == anim::DEATH || animationId == anim::DEAD) {
        instance.isDead = true;
    } else if (instance.isDead) {
        instance.isDead = false;  // Respawned or exited a Dead-pose aura (e.g. Impaling Spine)
    }

    // Find animation sequence index by ID
    const uint32_t previousId = instance.currentAnimationId;
    const float previousTime = instance.animationTime;
    const bool previousLoop = instance.animationLoop;
    const bool previousReversed = instance.playReversed;
    const uint32_t previousRepeats = instance.sequenceRepeatsRemaining;
    const int previousSequence = instance.currentSequenceIndex;
    const int previousBlendSequence = instance.blendSequenceIndex;
    const float previousBlendTime = instance.blendAnimationTime;
    const float previousBlendDuration = instance.blendDuration;
    const float previousBlendElapsed = instance.blendElapsed;
    const float previousBlendPlaybackRate = instance.blendPlaybackRate;
    const bool previousBlendLoop = instance.blendAnimationLoop;
    const uint32_t previousBlendAnimId =
        (previousBlendSequence >= 0 &&
         static_cast<size_t>(previousBlendSequence) < model.sequences.size())
            ? model.sequences[previousBlendSequence].id
            : 0u;
    instance.currentAnimationId = animationId;
    instance.currentSequenceIndex = -1;
    instance.armSequenceIndex[0] = instance.armSequenceIndex[1] = -1;
    instance.animationTime = 0.0f;
    instance.animationLoop = loop;
    instance.sequenceRepeatsRemaining = 0;
    instance.oneShotMaxDurationMs = 0.0f;

    // Prefer variationIndex==0 (primary animation); fall back to first match
    int firstMatch = -1;
    for (size_t i = 0; i < model.sequences.size(); i++) {
        if (model.sequences[i].id == animationId) {
            if (firstMatch < 0) firstMatch = static_cast<int>(i);
            if (model.sequences[i].variationIndex == 0) {
                instance.currentSequenceIndex = static_cast<int>(i);
                break;
            }
        }
    }
    if (instance.currentSequenceIndex < 0 && firstMatch >= 0) {
        instance.currentSequenceIndex = firstMatch;
    }
    // A looping animation starts on a variation drawn by frequency, as it
    // continues at each loop boundary once its replay count is spent. The
    // first-listed one is often the rare fidget: FelReaver (Void Reaver)
    // lists Stand 5 (frequency 7281, an arm raised) before Stand 11 (25485);
    // WoWee restarted 5 after every swing and the boss raised its arm
    // constantly, which build 8606 does not show
    // (_experiments/20261118T122247Z.eye_channel_beam, void reaver). Walk
    // has variations too: DoomGuardOutland.m2 Walk 0 (frequency 16383, on
    // its feet) and Walk 33 (16383, replay 3-5, wings beating, feet off the
    // ground). Native Illidari Fearbringers (22954) in Black Temple switch
    // between the two along their patrol
    // (_experiments/20261118T1350Z.akama_gait, bt1).
    // A one-shot draws its variation by frequency too: Murloc.m2 has two
    // AttackUnarmed sequences (5: a leap upright, 8: a low lunge with an arm
    // raised, frequency 16383 each); native 2.4.3 played the leap in two of
    // four `.npc playemote 35` swings and the lunge in the other two, where
    // WoWee always took the first-listed leap
    // (_experiments/20261119T0840Z.sweepfx_verify/rep1-rep4 in the workspace).
    if (instance.currentSequenceIndex >= 0) {
        static std::mt19937 variationRandom(std::random_device{}());
        if (const auto first = drawSequenceVariation(model.sequences, animationId, variationRandom)) {
            if (animationId != anim::STAND && first->index != instance.currentSequenceIndex)
                LOG_DEBUG("Sequence variation: instance=", instanceId, " animation=", animationId,
                          " sequence=", first->index, " repeats=", loop ? first->repeats : 0);
            instance.currentSequenceIndex = first->index;
            instance.sequenceRepeatsRemaining = loop ? first->repeats : 0;
        }
    }

    if (instance.currentSequenceIndex < 0 &&
        (animationId == anim::LOOT_HOLD || animationId == anim::LOOT_UP)) {
        for (size_t i = 0; i < model.sequences.size(); ++i) {
            if (model.sequences[i].id != anim::LOOT) continue;
            instance.currentSequenceIndex = static_cast<int>(i);
            if (model.sequences[i].variationIndex == 0) break;
        }
        if (instance.currentSequenceIndex >= 0) {
            // Closing during the downward motion reverses from the current
            // pose, rather than teleporting to the fully bent pose first.
            if (animationId == anim::LOOT_UP && previousId == anim::LOOT) {
                const float duration = model.sequences[instance.currentSequenceIndex].duration;
                instance.animationTime = duration - std::min(previousTime, duration);
            }
            LOG_DEBUG("AnimationData loot alias ", animationId, " uses sequence 50");
        }
    }

    // A model without the animation plays the stand-in its playable lookup
    // names (playable_animation.hpp): Ready1H -> ReadyUnarmed -> Stand,
    // Walkbackwards -> Walk backwards. The requested id stays current, so a
    // Stand reached this way is the primary Stand and never rolls Stand
    // fidget variations (Bear.m2 has no ReadyUnarmed; the original holds its
    // plain Stand between swings, never the rearing fidget,
    // _experiments/20261117T145702Z.combat_observations).
    instance.playReversed = false;
    if (instance.currentSequenceIndex < 0) {
        if (const auto standIn = playableStandIn(model, animationId)) {
            if (standInAllowsVariationDraw(*standIn, animationId, loop)) {
                static std::mt19937 standInVariationRandom(std::random_device{}());
                if (const auto drawn = drawSequenceVariation(model.sequences, standIn->animationId, standInVariationRandom)) {
                    instance.currentSequenceIndex = drawn->index;
                    instance.sequenceRepeatsRemaining = loop ? drawn->repeats : 0;
                }
            }
            if (instance.currentSequenceIndex < 0) {
                for (size_t i = 0; i < model.sequences.size(); i++) {
                    if (model.sequences[i].id != standIn->animationId) continue;
                    instance.currentSequenceIndex = static_cast<int>(i);
                    if (model.sequences[i].variationIndex == 0) break;
                }
            }
            assert(instance.currentSequenceIndex >= 0);
            LOG_DEBUG("Animation ", animationId, " shows ", standIn->animationId, " in model ", instance.modelId,
                      standIn->reversed ? " backwards" : "", standIn->frozenAtEnd ? " frozen on its last frame" : "");
            // Frozen on the last frame: Dead without its own sequence is
            // Death's final pose, so a corpse that comes into view lies still
            // instead of dying again.
            if (standIn->frozenAtEnd) {
                instance.animationLoop = false;
                instance.holdFinalPose = true;
                instance.animationTime =
                    static_cast<float>(model.sequences[instance.currentSequenceIndex].duration);
            }
            instance.playReversed = standIn->reversed;
        }
    }

    if (instance.currentSequenceIndex < 0) {
        // Fall back to first sequence
        if (!model.sequences.empty()) {
            instance.currentSequenceIndex = 0;
            instance.currentAnimationId = model.sequences[0].id;
        }

        // Only log missing animation once per model (reduce spam)
        static std::unordered_map<uint32_t, std::unordered_set<uint32_t>> loggedMissingAnims;
        uint32_t mId = instance.modelId;  // Use modelId as identifier
        if (loggedMissingAnims[mId].insert(animationId).second) {
            // First time seeing this missing animation for this model
            LOG_WARNING("Animation ", animationId, " not found in model ", mId, ", using default");
        }
    }
    // Every change of animation cross-fades from the pose shown to the new
    // sequence over that sequence's authored blend time, one-shots included.
    // Native build 8606 Ice Thistle Yeti (Wendigo.m2, AttackUnarmed 1000 ms,
    // Stand blend 350 ms) moves on for 1.27-1.30 s after each swing packet
    // and eases back to Stand; WoWee cut from the swing's last frame to
    // Stand's first, the snap to the idle pose after every attack the user
    // reported (_experiments/20261118T205000Z.anim_fallback, yeti2, yo1).
    // A one-shot restarted (consecutive swings) blends from where it was. A
    // stand-in frozen on its last frame (a corpse coming into view) is shown
    // at once.
    const bool frozenStandIn = instance.holdFinalPose && instance.currentSequenceIndex >= 0 &&
        instance.animationTime >= static_cast<float>(model.sequences[instance.currentSequenceIndex].duration);
    if (preservesPlayingSequenceOnStandIn(previousId, animationId, previousSequence,
                                          instance.currentSequenceIndex, previousReversed,
                                          instance.playReversed, loop, frozenStandIn)) {
        instance.animationTime = previousTime;
        instance.sequenceRepeatsRemaining = previousRepeats;
    } else {
        const float targetBlendDuration =
            (instance.currentSequenceIndex >= 0 &&
             static_cast<size_t>(instance.currentSequenceIndex) < model.sequences.size())
                ? static_cast<float>(model.sequences[instance.currentSequenceIndex].blendTime)
                : 0.0f;
        // The outgoing pose is the one shown: LootHold's held end, LootUp's
        // and a backwards stand-in's mirrored clock (sample_time.hpp).
        const bool previousSequenceValid = previousSequence >= 0 &&
            static_cast<size_t>(previousSequence) < model.sequences.size();
        const float previousShownTime = previousSequenceValid
            ? animationSampleTime(previousId, model.sequences[previousSequence], previousTime, previousReversed)
            : previousTime;
        const float previousShownRate = previousSequenceValid
            ? animationSampleRate(previousId, model.sequences[previousSequence].id, previousReversed,
                                  instance.playbackRate)
            : instance.playbackRate;
        const AnimationBlendTransition blend = resolveAnimationBlendTransition({
            .previousSequenceIndex = previousSequence,
            .previousAnimId = previousId,
            .previousTime = previousShownTime,
            .previousPlaybackRate = previousShownRate,
            .previousLoop = previousLoop,
            .previousBlendSequenceIndex = previousBlendSequence,
            .previousBlendAnimId = previousBlendAnimId,
            .previousBlendTime = previousBlendTime,
            .previousBlendDuration = previousBlendDuration,
            .previousBlendElapsed = previousBlendElapsed,
            .previousBlendPlaybackRate = previousBlendPlaybackRate,
            .previousBlendLoop = previousBlendLoop,
            .newSequenceIndex = instance.currentSequenceIndex,
            .newAnimId = instance.currentAnimationId,
            .newBlendDuration = targetBlendDuration,
            .newLoop = loop,
            .frozenStandIn = frozenStandIn,
        });
        if (blend.resumePreviousBlendPose && previousBlendSequence >= 0 &&
            static_cast<size_t>(previousBlendSequence) < model.sequences.size()) {
            instance.currentSequenceIndex = previousBlendSequence;
            // The blend source holds a shown time; a backwards stand-in's clock mirrors it.
            const float duration = static_cast<float>(model.sequences[previousBlendSequence].duration);
            instance.animationTime = instance.playReversed
                ? std::max(0.0f, duration - previousBlendTime) : previousBlendTime;
        }
        instance.blendSequenceIndex = blend.blendSequenceIndex;
        instance.blendAnimationTime = blend.blendAnimationTime;
        instance.blendPlaybackRate = blend.blendPlaybackRate;
        instance.blendAnimationLoop = blend.blendAnimationLoop;
        instance.blendDuration = blend.blendDuration;
        instance.blendElapsed = blend.blendElapsed;
        // When exiting a turn shuffle back to a full-body animation, keep the
        // upper body blending from its preserved stance (not the unposed
        // shuffle upper body). If returning to the same stance (e.g. Stand),
        // resume that exact sequence and timestamp for zero discontinuity.
        if (clearedShuffleUpperSeq >= 0 && instance.currentSequenceIndex >= 0 && !frozenStandIn) {
            if (loop && model.sequences[clearedShuffleUpperSeq].id == instance.currentAnimationId) {
                instance.currentSequenceIndex = clearedShuffleUpperSeq;
                instance.animationTime = clearedShuffleUpperTime;
            }
            const float upperBlendDur = static_cast<float>(model.sequences[instance.currentSequenceIndex].blendTime);
            if (upperBlendDur > 0.0f) {
                instance.upperBodyBlendSequence = clearedShuffleUpperSeq;
                instance.upperBodyBlendTime = clearedShuffleUpperTime;
                instance.upperBodyBlendElapsed = 0.0f;
                instance.upperBodyBlendDuration = upperBlendDur;
            }
        }
    }
    static const bool kUnitAnimationTrace = core::envFlagEnabled("WOWEE_UNIT_ANIMATION_TRACE");
    if (kUnitAnimationTrace) {
        LOG_INFO("Unit animation instance=", instanceId, " request=", animationId,
                 " id=", instance.currentAnimationId, " sequence=", instance.currentSequenceIndex,
                 " loop=", instance.animationLoop, " return=", instance.oneShotReturnAnim,
                 " from=", previousId);
    }
    if (core::envFlagEnabled("WOWEE_SWIM_ANIMATION_TRACE") &&
        ((previousId >= anim::SWIM_IDLE && previousId <= anim::SWIM_BACKWARDS) ||
         (animationId >= anim::SWIM_IDLE && animationId <= anim::SWIM_BACKWARDS))) {
        LOG_INFO("Swim animation instance=", instanceId, " from=", previousId,
                 " to=", instance.currentAnimationId, " outgoingTimeMs=", previousTime,
                 " blendMs=", instance.blendSequenceIndex >= 0 ? instance.blendDuration : 0.0f);
    }

}

void CharacterRenderer::playMeleeSwing(uint32_t instanceId, uint32_t animationId,
                                       uint32_t oneShotReturnAnim, float maxDurationMs) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    auto& instance = it->second;
    if (instance.isDead || !frozenAnimationAllowsPlay(instance.kitAnimationFrozen, instance.currentSequenceIndex)) {
        return;
    }
    const auto modelIt = models.find(instance.modelId);
    if (modelIt == models.end()) return;
    const auto& sequences = modelIt->second.data.sequences;

    // Queue behind an active spell-cast one-shot so ability clips finish cleanly.
    // Overlapping melee swings start immediately, cross-fading over the new
    // sequence's authored blendTime and fitting solely to attackTimeMs.
    if (instance.upperBodySequenceIndex >= 0 &&
        static_cast<size_t>(instance.upperBodySequenceIndex) < sequences.size() &&
        !instance.upperBodyAnimationLoop) {
        const auto& upperSeq = sequences[instance.upperBodySequenceIndex];
        const float upperDur = static_cast<float>(upperSeq.duration);
        if (shouldQueueIncomingMeleeSwing(true, upperSeq.id, instance.upperBodyAnimationTime, upperDur)) {
            instance.pendingMeleeSwing = {animationId, oneShotReturnAnim, maxDurationMs};
            LOG_DEBUG("Queued upper-body melee swing instance=", instanceId, " anim=", animationId,
                      " behind cast=", upperSeq.id, " maxMs=", maxDurationMs);
            return;
        }
    } else if (!instance.animationLoop && !instance.holdFinalPose &&
               instance.currentSequenceIndex >= 0 &&
               static_cast<size_t>(instance.currentSequenceIndex) < sequences.size()) {
        const auto& curSeq = sequences[instance.currentSequenceIndex];
        const float curDur = static_cast<float>(curSeq.duration);
        if (shouldQueueIncomingMeleeSwing(true, instance.currentAnimationId, instance.animationTime, curDur)) {
            instance.pendingMeleeSwing = {animationId, oneShotReturnAnim, maxDurationMs};
            LOG_DEBUG("Queued melee swing instance=", instanceId, " anim=", animationId,
                      " behind cast=", instance.currentAnimationId, " maxMs=", maxDurationMs);
            return;
        }
    }

    instance.pendingMeleeSwing.clear();
    playAnimation(instanceId, animationId, false, oneShotReturnAnim);
    if (maxDurationMs > 0.0f) {
        fitOneShotDuration(instanceId, maxDurationMs);
    }
}

float CharacterRenderer::sequenceMeleeHitDelaySeconds(
    const pipeline::M2Model& model, int sequenceIndex, float maxDurationMs) {
    if (sequenceIndex < 0 || static_cast<size_t>(sequenceIndex) >= model.sequences.size()) {
        return 0.0f;
    }
    uint32_t bestMs = UINT32_MAX;
    for (const auto& ev : model.audioEvents) {
        if (ev.type != pipeline::M2AudioEventType::CombatAttackHit) continue;
        if (static_cast<size_t>(sequenceIndex) >= ev.times.size()) continue;
        const auto& stamps = ev.times[sequenceIndex];
        if (!stamps.empty() && stamps.front() < bestMs) {
            bestMs = stamps.front();
        }
    }
    if (bestMs == UINT32_MAX) return 0.0f;
    float hitMs = static_cast<float>(bestMs);
    const float seqDurMs = static_cast<float>(model.sequences[sequenceIndex].duration);
    if (maxDurationMs > 0.0f && seqDurMs > maxDurationMs && seqDurMs > 0.0f) {
        hitMs *= (maxDurationMs / seqDurMs);
    }
    return std::clamp(hitMs / 1000.0f, 0.0f, 1.5f);
}

float CharacterRenderer::getMeleeHitDelaySeconds(
    uint32_t instanceId, uint32_t fallbackAnimId, float fallbackMaxDurationMs) const {
    const auto it = instances.find(instanceId);
    if (it == instances.end()) return 0.0f;
    const auto& instance = it->second;
    const auto modelIt = models.find(instance.modelId);
    if (modelIt == models.end()) return 0.0f;
    const auto& model = modelIt->second.data;

    auto firstHitDelayForAnim = [&](uint32_t animId, float maxMs) -> float {
        if (animId == 0) return 0.0f;
        int fallbackSeq = -1;
        for (size_t s = 0; s < model.sequences.size(); ++s) {
            if (model.sequences[s].id != animId) continue;
            if (fallbackSeq < 0) fallbackSeq = static_cast<int>(s);
            const float d = sequenceMeleeHitDelaySeconds(model, static_cast<int>(s), maxMs);
            if (d > 0.0f) return d;
        }
        return fallbackSeq >= 0 ? sequenceMeleeHitDelaySeconds(model, fallbackSeq, maxMs) : 0.0f;
    };

    if (instance.pendingMeleeSwing.valid()) {
        float leadSec = 0.0f;
        if (instance.upperBodySequenceIndex >= 0 &&
            static_cast<size_t>(instance.upperBodySequenceIndex) < model.sequences.size() &&
            !instance.upperBodyAnimationLoop) {
            const float dur = static_cast<float>(model.sequences[instance.upperBodySequenceIndex].duration);
            const float effMax = (instance.upperBodyOneShotMaxDurationMs > 0.0f && dur > instance.upperBodyOneShotMaxDurationMs)
                ? instance.upperBodyOneShotMaxDurationMs : dur;
            if (dur > 0.0f && instance.upperBodyAnimationTime < dur) {
                leadSec = (1.0f - instance.upperBodyAnimationTime / dur) * (effMax / 1000.0f);
            }
        } else if (!instance.animationLoop && !instance.holdFinalPose &&
                   instance.currentSequenceIndex >= 0 &&
                   static_cast<size_t>(instance.currentSequenceIndex) < model.sequences.size()) {
            const float dur = static_cast<float>(model.sequences[instance.currentSequenceIndex].duration);
            const float effMax = (instance.oneShotMaxDurationMs > 0.0f && dur > instance.oneShotMaxDurationMs)
                ? instance.oneShotMaxDurationMs : dur;
            if (dur > 0.0f && instance.animationTime < dur) {
                leadSec = (1.0f - instance.animationTime / dur) * (effMax / 1000.0f);
            }
        }
        const float swingHit = firstHitDelayForAnim(
            instance.pendingMeleeSwing.animId, instance.pendingMeleeSwing.maxDurationMs);
        return swingHit > 0.0f ? std::clamp(leadSec + swingHit, 0.0f, 1.5f) : 0.0f;
    }

    if (instance.upperBodySequenceIndex >= 0 && !instance.upperBodyAnimationLoop &&
        static_cast<size_t>(instance.upperBodySequenceIndex) < model.sequences.size() &&
        isMeleeSwingAnimation(model.sequences[instance.upperBodySequenceIndex].id)) {
        return sequenceMeleeHitDelaySeconds(
            model, instance.upperBodySequenceIndex, instance.upperBodyOneShotMaxDurationMs);
    }

    if (!instance.animationLoop && !instance.holdFinalPose &&
        instance.currentSequenceIndex >= 0 &&
        isMeleeSwingAnimation(instance.currentAnimationId)) {
        return sequenceMeleeHitDelaySeconds(
            model, instance.currentSequenceIndex, instance.oneShotMaxDurationMs);
    }

    return firstHitDelayForAnim(fallbackAnimId, fallbackMaxDurationMs);
}

void CharacterRenderer::fitOneShotDuration(uint32_t instanceId, float maxMs) {
    assert(maxMs > 0.0f);
    auto& instance = instances.at(instanceId);
    if (!instance.animationLoop) {
        instance.oneShotMaxDurationMs = maxMs;
    } else {
        assert(instance.upperBodySequenceIndex >= 0 && !instance.upperBodyAnimationLoop);
        instance.upperBodyOneShotMaxDurationMs = maxMs;
    }
}

void CharacterRenderer::retargetOneShotReturn(uint32_t instanceId, uint32_t from, uint32_t to) {
    auto& instance = instances.at(instanceId);
    if (instance.pendingMeleeSwing.valid() && instance.pendingMeleeSwing.returnAnim == from) {
        instance.pendingMeleeSwing.returnAnim = to;
    }
    if (!instance.animationLoop && !instance.holdFinalPose) {
        const uint32_t resumes = instance.oneShotReturnAnim != 0 ? instance.oneShotReturnAnim : anim::STAND;
        if (resumes == from) instance.oneShotReturnAnim = to;
        return;
    }
    if (instance.upperBodySequenceIndex >= 0 && !instance.upperBodyAnimationLoop) {
        if (instance.upperBodyReturnAnim == from) instance.upperBodyReturnAnim = to;
    }
}

bool CharacterRenderer::isPlayingOneShot(uint32_t instanceId, uint32_t* outAnimId) const {
    const auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    const auto& instance = it->second;
    if (!instance.animationLoop && !instance.holdFinalPose && instance.currentSequenceIndex >= 0) {
        if (outAnimId) *outAnimId = instance.currentAnimationId;
        return true;
    }
    if (instance.upperBodySequenceIndex >= 0 && !instance.upperBodyAnimationLoop) {
        const auto modelIt = models.find(instance.modelId);
        if (modelIt != models.end() &&
            static_cast<size_t>(instance.upperBodySequenceIndex) < modelIt->second.data.sequences.size()) {
            if (outAnimId) *outAnimId = modelIt->second.data.sequences[instance.upperBodySequenceIndex].id;
            return true;
        }
    }
    return false;
}

void CharacterRenderer::setOneShotReturn(uint32_t instanceId, uint32_t returnAnim) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    auto& instance = it->second;
    if (instance.pendingMeleeSwing.valid()) {
        instance.pendingMeleeSwing.returnAnim = returnAnim;
    }
    if (!instance.animationLoop && !instance.holdFinalPose) {
        instance.oneShotReturnAnim = returnAnim;
        return;
    }
    if (instance.upperBodySequenceIndex >= 0 && !instance.upperBodyAnimationLoop) {
        instance.upperBodyReturnAnim = returnAnim;
    }
}

uint32_t CharacterRenderer::getOneShotResumeAnimation(uint32_t instanceId) const {
    const auto it = instances.find(instanceId);
    if (it == instances.end()) return 0;
    const auto& instance = it->second;
    return resolveOneShotResumeAnimation(
        instance.animationLoop, instance.holdFinalPose,
        instance.currentAnimationId, instance.oneShotReturnAnim);
}

void CharacterRenderer::update(float deltaTime, const glm::vec3& cameraPos,
                               uint32_t onlyInstance) {
    std::unordered_set<uint32_t> scopedIds;
    if (onlyInstance != 0) {
        auto rootIt = instances.find(onlyInstance);
        if (rootIt == instances.end()) return;
        scopedIds.insert(onlyInstance);
        for (const auto& wa : rootIt->second.weaponAttachments) {
            scopedIds.insert(wa.weaponInstanceId);
            for (const auto& fx : wa.effects) scopedIds.insert(fx.effectInstanceId);
        }
    } else {
        // Instances whose fade-out reached zero last frame (drawn at zero opacity,
        // which the draw skips). Removed here, outside the iteration below.
        for (const uint32_t id : fadedOut_) removeInstance(id);
        fadedOut_.clear();
    }

    boneCameraPos_ = cameraPos;

    // Units are animated as far as they are drawn (setViewDistance).
    const float animUpdateRadiusSq = viewDistance_ * viewDistance_;

    // Single pass: fade-in, movement, and animation bone collection
    toUpdate_.clear();

    for (auto& pair : instances) {
        if (onlyInstance != 0 && scopedIds.find(pair.first) == scopedIds.end()) continue;
        auto& inst = pair.second;

        // Fade-out ahead of removal; the instance goes once it reaches zero.
        if (inst.fadeOutDuration > 0.0f) {
            inst.fadeOutTime += deltaTime;
            const float opacity = fadeOutOpacity(inst.fadeOutStartOpacity, inst.fadeOutTime,
                                                 inst.fadeOutDuration);
            inst.opacity = opacity;
            for (const auto& attachment : inst.weaponAttachments) {
                if (auto w = instances.find(attachment.weaponInstanceId); w != instances.end())
                    w->second.opacity = opacity;
                for (const auto& effect : attachment.effects)
                    if (auto e = instances.find(effect.effectInstanceId); e != instances.end())
                        e->second.opacity = opacity;
            }
            if (inst.fadeOutTime >= inst.fadeOutDuration) fadedOut_.push_back(pair.first);
        }

        // Floor / terrain MCSH light under the feet. Attached weapons/effects
        // receive their wielder's floorLight in the attachment loop below.
        if (!inst.hasOverrideModelMatrix && (unitFloorLightQuery_ || interiorLightQuery_)) {
            inst.interiorLightAge += deltaTime;
            const glm::vec3 moved = inst.position - inst.interiorLightQueriedAt;
            if (!inst.floorLight.valid || inst.interiorLightAge >= 0.25f || glm::dot(moved, moved) > 0.0025f) {
                if (unitFloorLightQuery_) {
                    float topZ = 2.03f;
                    if (inst.cachedModel) {
                        topZ = std::max({inst.cachedModel->data.boundMin.z,
                                         inst.cachedModel->data.boundMax.z, 0.5f});
                    }
                    const float sampleHeight = 0.585f * topZ * std::max(inst.scale, 0.1f);
                    inst.floorLight = unitFloorLightQuery_(inst.position, sampleHeight);
                    inst.interiorLight = inst.floorLight.isInterior
                        ? std::optional<glm::vec3>(inst.floorLight.indoorRig.ambient)
                        : std::nullopt;
                } else if (interiorLightQuery_) {
                    inst.interiorLight = interiorLightQuery_(inst.position);
                    inst.floorLight = UnitFloorLight{
                        .valid = true,
                        .isInterior = inst.interiorLight.has_value(),
                        .indoorRig = inst.interiorLight ? indoorUnitRig(*inst.interiorLight) : DirectionalLightRig{},
                    };
                }
                static const bool traceInteriorLight = core::envFlagEnabled("WOWEE_INTERIOR_LIGHT_TRACE");
                if (traceInteriorLight) {
                    LOG_INFO("Interior light: instance ", pair.first, " at (", inst.position.x, ",",
                             inst.position.y, ",", inst.position.z, ") = ",
                             inst.interiorLight ? glm::to_string(*inst.interiorLight) : std::string("outdoor"));
                }
                inst.interiorLightQueriedAt = inst.position;
                inst.interiorLightAge = 0.0f;
            }
        }

        // CharProc 13 light runs out on its own clock.
        if (inst.kitLightRemaining > 0.0f) {
            inst.kitLightRemaining -= deltaTime;
            if (inst.kitLightRemaining <= 0.0f) {
                inst.kitLightRemaining = 0.0f;
                inst.kitLight = glm::vec3(1.0f);
            }
        }

        // Kit opacity transition, carried to the unit's weapons and their effects.
        if (inst.kitOpacity != inst.kitOpacityTarget) {
            inst.kitOpacityTime += deltaTime;
            const float duration = inst.kitOpacityDuration > 0.0f ? inst.kitOpacityDuration : kKitOpacityTransition;
            inst.kitOpacity = kitTransitionOpacity(inst.kitOpacityFrom, inst.kitOpacityTarget,
                                                   inst.kitOpacityTime, duration);
            // Attachments follow the drawn value; their own target matches it so
            // their entries in this loop do not start a transition.
            for (const auto& attachment : inst.weaponAttachments) {
                if (auto w = instances.find(attachment.weaponInstanceId); w != instances.end())
                    w->second.kitOpacity = w->second.kitOpacityTarget = inst.kitOpacity;
                for (const auto& effect : attachment.effects)
                    if (auto e = instances.find(effect.effectInstanceId); e != instances.end())
                        e->second.kitOpacity = e->second.kitOpacityTarget = inst.kitOpacity;
            }
        }

        // Update fade-in opacity (carried to the unit's weapons and their effects)
        if (inst.fadeInDuration > 0.0f) {
            inst.fadeInTime += deltaTime;
            const float opacity = fadeInOpacity(inst.fadeInTargetOpacity, inst.fadeInTime,
                                                inst.fadeInDuration);
            inst.opacity = opacity;
            for (const auto& attachment : inst.weaponAttachments) {
                if (auto w = instances.find(attachment.weaponInstanceId); w != instances.end())
                    w->second.opacity = opacity;
                for (const auto& effect : attachment.effects)
                    if (auto e = instances.find(effect.effectInstanceId); e != instances.end())
                        e->second.opacity = opacity;
            }
            if (inst.fadeInTime >= inst.fadeInDuration) {
                inst.fadeInDuration = 0.0f;
            }
        }

        // Interpolate creature movement
        if (inst.isMoving) {
            inst.moveElapsed += deltaTime;
            float t = inst.moveElapsed / inst.moveDuration;
            if (t >= 1.0f) {
                inst.position = inst.moveEnd;
                inst.isMoving = false;
            } else {
                inst.position = glm::mix(inst.moveStart, inst.moveEnd, t);
            }
        }

        // Attached item models (weapons, shoulders, helms) take their placement
        // from the wearer's bone, but run their own clock: texture animations,
        // colour/transparency tracks and bones advance on it. The Warglaive of
        // Azzinoth's fel glow scrolls on global sequence 0 (5267 ms) and its
        // attachment bones scale on global sequence 1.
        float distSq = glm::distance2(inst.position, cameraPos);
        if (distSq > animUpdateRadiusSq && !inst.isSceneModel) continue;

        if (inst.scaleTransitionMs >= 0.0f) {
            inst.scaleTransitionMs += deltaTime * 1000.0f;
            const float u = std::min(1.0f, inst.scaleTransitionMs / kScaleTransitionMs);
            inst.scale = inst.scaleFrom + (inst.targetScale - inst.scaleFrom) * u;
            if (u >= 1.0f) inst.scaleTransitionMs = -1.0f;
        }

        if (inst.cachedModel && !inst.cachedModel->data.sequences.empty() && inst.currentSequenceIndex < 0) {
            inst.currentSequenceIndex = pipeline::standSequenceIndex(
                inst.cachedModel->data.sequences, inst.cachedModel->data.playableAnimations);
            inst.currentAnimationId = inst.cachedModel->data.sequences[inst.currentSequenceIndex].id;
        }

        if (inst.kitAnimationFrozen) {
            toUpdate_.push_back(std::ref(inst));
            continue;
        }

        // Snapshot pre-step animation & placement state for sub-stepped weapon
        // trail sampling before advancing timers this frame.
        if (!inst.weaponAttachments.empty() && inst.cachedModel &&
            inst.currentSequenceIndex >= 0 &&
            static_cast<size_t>(inst.currentSequenceIndex) < inst.cachedModel->data.sequences.size()) {
            inst.prevTrailHasState = true;
            inst.prevTrailSequenceIndex = inst.currentSequenceIndex;
            inst.prevTrailAnimationTime = inst.animationTime;
            inst.prevTrailUpperSequenceIndex = inst.upperBodySequenceIndex;
            inst.prevTrailUpperAnimationTime = inst.upperBodyAnimationTime;
            inst.prevTrailGlobalSequenceTime = inst.globalSequenceTime;
            inst.prevTrailModelMatrix = inst.hasOverrideModelMatrix
                ? inst.overrideModelMatrix : getModelMatrix(inst);
        }

        // Advance global sequence timer (accumulates independently of animation wrapping)
        inst.globalSequenceTime += deltaTime * 1000.0f;

        if (inst.upperBodyBlendSequence >= 0) {
            inst.upperBodyBlendElapsed += deltaTime * 1000.0f;
            if (inst.upperBodyBlendElapsed >= inst.upperBodyBlendDuration) inst.upperBodyBlendSequence = -1;
        }
        if (inst.upperBodySequenceIndex >= 0 && inst.currentAnimationId != anim::SIT_GROUND_DOWN) {
            const auto& upper = inst.cachedModel->data.sequences[inst.upperBodySequenceIndex];
            float upperRate = 1.0f;
            if (!inst.upperBodyAnimationLoop && inst.upperBodyOneShotMaxDurationMs > 0.0f &&
                static_cast<float>(upper.duration) > inst.upperBodyOneShotMaxDurationMs) {
                upperRate = static_cast<float>(upper.duration) / inst.upperBodyOneShotMaxDurationMs;
            }
            inst.upperBodyAnimationTime += deltaTime * 1000.0f * upperRate;
            if (inst.upperBodyAnimationLoop)
                inst.upperBodyAnimationTime = std::fmod(inst.upperBodyAnimationTime, static_cast<float>(upper.duration));
            else if (inst.upperBodyAnimationTime >= upper.duration ||
                     !upperBodyAllowsBase(inst.currentAnimationId,
                                          animationBodyFlags(inst.currentAnimationId), inst.riding)) {
                const bool baseAllowsUpper = upperBodyAllowsBase(
                    inst.currentAnimationId, animationBodyFlags(inst.currentAnimationId), inst.riding);
                if (baseAllowsUpper && inst.pendingMeleeSwing.valid()) {
                    const auto next = inst.pendingMeleeSwing;
                    inst.pendingMeleeSwing.clear();
                    inst.upperBodyAnimationTime = static_cast<float>(upper.duration);
                    playAnimation(pair.first, next.animId, false, next.returnAnim);
                    if (next.maxDurationMs > 0.0f) {
                        fitOneShotDuration(pair.first, next.maxDurationMs);
                    }
                } else {
                    if (!baseAllowsUpper) inst.pendingMeleeSwing.clear();
                    // Fade from the finished pose into the base animation at its
                    // authored blend time instead of cutting to it.
                    inst.upperBodyBlendSequence = inst.upperBodySequenceIndex;
                    inst.upperBodyBlendTime = std::min(inst.upperBodyAnimationTime, static_cast<float>(upper.duration));
                    inst.upperBodyBlendElapsed = 0.0f;
                    inst.upperBodyBlendDuration = inst.currentSequenceIndex >= 0
                        ? static_cast<float>(inst.cachedModel->data.sequences[inst.currentSequenceIndex].blendTime) : 0.0f;
                    if (inst.upperBodyBlendDuration <= 0.0f) inst.upperBodyBlendSequence = -1;
                    inst.upperBodySequenceIndex = -1;
                    inst.upperBodyOneShotMaxDurationMs = 0.0f;
                    // A rider's swing or cast ends in the hold it interrupted
                    // (a channel, a precast); a turn-shuffle one-shot returns
                    // to the preserved stationary stance above SpineLow.
                    if (inst.riding && inst.currentAnimationId == anim::MOUNT && inst.upperBodyReturnAnim != 0) {
                        const uint32_t held = inst.upperBodyReturnAnim;
                        inst.upperBodyReturnAnim = 0;
                        setUpperBodyAnimation(pair.first, held, true);
                    } else if (!inst.riding && isTurnShuffleAnimation(inst.currentAnimationId) &&
                               inst.upperBodyReturnAnim != 0) {
                        const uint32_t held = inst.upperBodyReturnAnim;
                        inst.upperBodyReturnAnim = 0;
                        setUpperBodyAnimation(pair.first, held, true);
                        inst.upperBodyFromTurnShuffle = true;
                    }
                }
            }
        }

        // Always advance animation time (cheap)
        if (inst.cachedModel && !inst.cachedModel->data.sequences.empty()) {
            if (inst.currentSequenceIndex < 0) {
                inst.currentSequenceIndex = pipeline::standSequenceIndex(
                    inst.cachedModel->data.sequences, inst.cachedModel->data.playableAnimations);
                inst.currentAnimationId = inst.cachedModel->data.sequences[inst.currentSequenceIndex].id;
            }
            const auto& seq = inst.cachedModel->data.sequences[inst.currentSequenceIndex];
            float playbackRate = computeLocomotionPlaybackRate(
                inst.currentAnimationId, inst.locomotionSpeed, seq.movingSpeed, inst.scale);
            if (!inst.animationLoop && inst.oneShotMaxDurationMs > 0.0f &&
                static_cast<float>(seq.duration) > inst.oneShotMaxDurationMs)
                playbackRate = static_cast<float>(seq.duration) / inst.oneShotMaxDurationMs;
            inst.playbackRate = playbackRate;
            inst.animationTime += deltaTime * 1000.0f * playbackRate;
            if (inst.blendSequenceIndex >= 0) {
                inst.blendElapsed += deltaTime * 1000.0f;
                const auto& outgoing = inst.cachedModel->data.sequences[inst.blendSequenceIndex];
                // Source time is the shown sequence time; its rate is signed
                // (0 held, negative backwards): sample_time.hpp.
                inst.blendAnimationTime = advanceBlendSourceTime(
                    inst.blendAnimationTime, inst.blendPlaybackRate, deltaTime * 1000.0f,
                    static_cast<float>(outgoing.duration), inst.blendAnimationLoop);
                if (inst.blendElapsed >= inst.blendDuration) inst.blendSequenceIndex = -1;
            }
            if (seq.duration > 0 && inst.animationTime >= static_cast<float>(seq.duration)) {
                if (inst.animationLoop) {
                    const auto& sequences = inst.cachedModel->data.sequences;
                    while (sequences[inst.currentSequenceIndex].duration > 0 &&
                           inst.animationTime >= sequences[inst.currentSequenceIndex].duration) {
                        const int previous = inst.currentSequenceIndex;
                        inst.animationTime -= sequences[previous].duration;
                        // Variations (Stand fidgets, DoomGuardOutland's two
                        // Walks) change only at complete sequence boundaries.
                        if (inst.sequenceRepeatsRemaining > 0) {
                            --inst.sequenceRepeatsRemaining;
                        } else {
                            static std::mt19937 variationRandom(std::random_device{}());
                            if (const auto variation = drawSequenceVariation(
                                    sequences, inst.currentAnimationId, variationRandom)) {
                                if (inst.currentAnimationId != anim::STAND && variation->index != previous)
                                    LOG_DEBUG("Loop variation: instance=", pair.first, " animation=",
                                              inst.currentAnimationId, " sequence=", variation->index,
                                              " repeats=", variation->repeats);
                                inst.currentSequenceIndex = variation->index;
                                inst.sequenceRepeatsRemaining = variation->repeats;
                            }
                        }
                        const auto& next = sequences[inst.currentSequenceIndex];
                        // Repeating a Stand variant also crosses a pose boundary.
                        // DwarfMale sequence 40 has different first/last spine poses.
                        // Other loops blend only into a different variation.
                        if (next.blendTime > 0 &&
                            (inst.currentAnimationId == anim::STAND || inst.currentSequenceIndex != previous)) {
                            inst.blendSequenceIndex = previous;
                            // The outgoing fidget ended here. Blending from its
                            // first frame creates a visible snap at the boundary.
                            inst.blendAnimationTime = static_cast<float>(sequences[previous].duration);
                            inst.blendPlaybackRate = 1.0f;
                            inst.blendAnimationLoop = false;
                            inst.blendElapsed = 0.0f;
                            inst.blendDuration = next.blendTime;
                        }
                    }
                } else {
                    // Caller-owned completion holds the final pose until its FSM
                    // chooses the successor. NPC one-shots can resume a state emote.
                    if (!inst.holdFinalPose && inst.currentAnimationId != anim::DEATH &&
                        inst.currentAnimationId != anim::JUMP_START &&
                        inst.currentAnimationId != anim::JUMP_END) {
                        if (inst.pendingMeleeSwing.valid()) {
                            const auto next = inst.pendingMeleeSwing;
                            inst.pendingMeleeSwing.clear();
                            inst.animationTime = static_cast<float>(seq.duration);
                            playAnimation(pair.first, next.animId, false, next.returnAnim);
                            if (next.maxDurationMs > 0.0f) {
                                fitOneShotDuration(pair.first, next.maxDurationMs);
                            }
                        } else {
                            const uint32_t resumeAnim =
                                inst.oneShotReturnAnim != 0 ? inst.oneShotReturnAnim : anim::STAND;
                            playAnimation(pair.first, resumeAnim, true);
                        }
                    } else if (deathTransitionsToAuthoredDeadLoop(
                                   inst.currentAnimationId, inst.cachedModel->data.sequences)) {
                        // Models that author their own DEAD (6) loop (e.g. Krakken.m2)
                        // transition from DEATH's final pose into looping DEAD.
                        inst.animationTime = static_cast<float>(seq.duration);
                        playAnimation(pair.first, anim::DEAD, true);
                    } else {
                        // Hold until the owning state machine consumes completion.
                        // An automatic Stand here flashes between chained poses.
                        inst.animationTime = static_cast<float>(seq.duration);
                    }
                }
            }
        }

        // Visible animation advances at the display cadence at every distance.
        toUpdate_.push_back(std::ref(inst));
    }

    const size_t updatedCount = toUpdate_.size();

    // Thread bone matrix computation in chunks
    if (updatedCount >= 8 && numAnimThreads_ > 1) {
        static const size_t minAnimWorkPerThread = std::max<size_t>(
            8, envSizeOrDefault("WOWEE_CHAR_ANIM_WORK_PER_THREAD", 16));
        const size_t maxUsefulThreads = std::max<size_t>(
            1, (updatedCount + minAnimWorkPerThread - 1) / minAnimWorkPerThread);
        const size_t numThreads = std::min(static_cast<size_t>(numAnimThreads_), maxUsefulThreads);

        if (numThreads <= 1) {
            for (auto& instRef : toUpdate_) {
                calculateBoneMatrices(instRef.get());
            }
        } else {
            const size_t chunkSize = updatedCount / numThreads;
            const size_t remainder = updatedCount % numThreads;

            auto processRange = [this](size_t begin, size_t end) {
                for (size_t i = begin; i < end; i++) {
                    calculateBoneMatrices(toUpdate_[i].get());
                }
            };

            animFutures_.clear();
            if (animFutures_.capacity() < numThreads) {
                animFutures_.reserve(numThreads);
            }

            // Dispatch all but the last chunk to the shared pool; process the
            // last chunk on this thread so the pool is never a hard dependency
            // for finishing this frame's bone work.
            size_t start = 0;
            for (size_t t = 0; t + 1 < numThreads; t++) {
                size_t end = start + chunkSize + (t < remainder ? 1 : 0);
                animFutures_.push_back(core::ThreadPool::frameWorkers().submit(
                    [processRange, start, end]() { processRange(start, end); }));
                start = end;
            }
            processRange(start, updatedCount);

            for (auto& f : animFutures_) {
                f.get();
            }
        }
    } else {
        for (auto& instRef : toUpdate_) {
            calculateBoneMatrices(instRef.get());
        }
    }

    // Riders onto their mounts' seats as this frame posed them, before
    // anything attached to a rider (weapons, helm) is placed from it.
    for (auto& [id, rider] : instances) {
        if (onlyInstance != 0 && scopedIds.find(id) == scopedIds.end()) continue;
        if (!rider.seatMountId) continue;
        glm::mat4 seat(1.0f);
        const bool found = getAttachmentTransform(rider.seatMountId, 0, seat);
        assert(found);
        (void)found;
        const auto pose = riderSeatPose(seat);
        rider.position = rider.moveStart = rider.moveEnd = pose.position;
        rider.isMoving = false;
        rider.rotation = pose.rotation;
    }

    // Update weapon attachment transforms (after all bone matrices are computed)
    loadAnimationData();
    for (auto& pair : instances) {
        if (onlyInstance != 0 && pair.first != onlyInstance) continue;
        auto& instance = pair.second;
        if (instance.weaponAttachments.empty()) continue;
        if (glm::distance2(instance.position, cameraPos) > animUpdateRadiusSq) {
            // Not placed this frame, so not drawn: the attachment keeps its
            // last matrix, the identity for one never placed, and drew at the
            // world origin. The Eye's entrance hall stands on the origin, and
            // the polearms and shoulders of Bloodwarders 190 yards off hung
            // there as a spiked mass (_experiments/20261118T113900Z.eye_gate).
            // The unit itself is beyond the same radius and not drawn.
            for (const auto& wa : instance.weaponAttachments) {
                auto weapIt = instances.find(wa.weaponInstanceId);
                if (weapIt == instances.end()) continue;
                weapIt->second.visible = false;
                for (const auto& effect : wa.effects)
                    instances.at(effect.effectInstanceId).visible = false;
            }
            continue;
        }

        glm::mat4 charModelMat = instance.hasOverrideModelMatrix
            ? instance.overrideModelMatrix
            : getModelMatrix(instance);

        const uint32_t upperAnimation = instance.upperBodySequenceIndex >= 0
            ? instance.cachedModel->data.sequences[instance.upperBodySequenceIndex].id : 0;
        if (!gestureWeaponPoseActive(instance.gestureSheathAnimation,
                instance.currentAnimationId, upperAnimation))
            instance.gestureSheathAnimation = 0;
        if (!gestureWeaponPoseActive(instance.gestureHoldAnimation,
                instance.currentAnimationId, upperAnimation))
            instance.gestureHoldAnimation = 0;
        // Original, pair 1: a remote player at sheath state 1 shows its
        // weapons on its back while it plays ReadySpellOmni (52) and a
        // Scarlet Wizard's staff is not drawn from Fire Shield's precast (52)
        // until SpellCastOmni (54) has finished; both have WeaponFlags 4, as
        // do the other cast, swim, mount, sleep and chair animations, and
        // emotes, SitGround and Kneel have 16.
        instance.poseSheathAnimation = 0;
        instance.poseSheathFlags = 0;
        // A rider's weapons follow its upper-body swing or cast, else its
        // seat, which sheathes them (riderWeaponPoseAnimation).
        const uint32_t riderPose = instance.riding
            ? riderWeaponPoseAnimation(upperAnimation, instance.currentAnimationId) : 0;
        for (const uint32_t animation : {instance.riding ? riderPose : upperAnimation,
                                         instance.riding ? 0u : instance.currentAnimationId}) {
            if (animation == 0 || animation == instance.gestureHoldAnimation) continue;
            const auto flags = animationWeaponFlags_.find(animation);
            if (flags != animationWeaponFlags_.end() && (flags->second & 0x14u)) {
                instance.poseSheathAnimation = animation;
                instance.poseSheathFlags = flags->second;
                break;
            }
        }
        // Weapon swings, ready stances and Whirlwind (WeaponFlags 0x20) draw
        // the melee weapons even at sheath state 0. NPCs latch drawn for the
        // life of the instance (Leotheras/Defias Thug); players follow their
        // explicit UNIT_FIELD_BYTES_2 sheath state once the 0x20 animation ends.
        bool activeAnimDrawsMelee = false;
        uint32_t drawingAnim = 0;
        uint32_t drawingFlags = 0;
        if (instance.poseSheathAnimation == 0) {
            for (const uint32_t animation : {upperAnimation, instance.currentAnimationId}) {
                const auto flags = animationWeaponFlags_.find(animation);
                if (animation != 0 && flags != animationWeaponFlags_.end() &&
                    animationSheathState(flags->second, instance.sheathState) != instance.sheathState) {
                    activeAnimDrawsMelee = true;
                    drawingAnim = animation;
                    drawingFlags = flags->second;
                    break;
                }
            }
        }
        const bool prevDrawn = instance.weaponsDrawnByAnimation;
        instance.weaponsDrawnByAnimation = updateWeaponsDrawnByAnimation(
            prevDrawn, instance.latchWeaponsDrawnByAnimation,
            instance.poseSheathAnimation != 0, activeAnimDrawsMelee);
        if (!prevDrawn && instance.weaponsDrawnByAnimation) {
            LOG_INFO("Animation ", drawingAnim, " (weapon flags ", drawingFlags, ") draws the weapons of instance ",
                     pair.first, " at sheath state ", int(instance.sheathState));
        }

        for (auto& wa : instance.weaponAttachments) {
            auto weapIt = instances.find(wa.weaponInstanceId);
            if (weapIt == instances.end()) continue;

            const bool sheathed = weaponSheathed(instance, wa);
            const bool hiddenHoldable = sheathed && wa.sheathAttachmentId == UINT32_MAX;
            bool attachmentVisible = true;
            if (!hiddenHoldable && instance.cachedModel) {
                const auto& m2Data = instance.cachedModel->data;
                const uint32_t activeAttId = sheathed ? wa.sheathAttachmentId : wa.attachmentId;
                const pipeline::M2Attachment* activeAtt = nullptr;
                if (activeAttId < m2Data.attachmentLookup.size()) {
                    const uint16_t idx = m2Data.attachmentLookup[activeAttId];
                    if (idx < m2Data.attachments.size()) activeAtt = &m2Data.attachments[idx];
                }
                if (!activeAtt) {
                    for (const auto& a : m2Data.attachments) {
                        if (a.id == activeAttId) {
                            activeAtt = &a;
                            break;
                        }
                    }
                }
                if (activeAtt && !activeAtt->animateAttached.sequences.empty()) {
                    attachmentVisible = m2_track::sampleFloat(
                        activeAtt->animateAttached, instance.currentSequenceIndex,
                        instance.animationTime, instance.globalSequenceTime,
                        m2Data.globalSequenceDurations, 1.0f) > 0.0f;
                }
            }
            const bool tempHidden = hiddenHoldable || !attachmentVisible;
            const bool parentActive = instance.visible && !instance.replaced && !instance.roomHidden &&
                characterEmitterFade(true, instance.opacity, instance.cameraOpacity, instance.kitOpacity) > 0.0f;
            weapIt->second.visible = instance.visible && !instance.replaced && !tempHidden;
            weapIt->second.roomHidden = instance.roomHidden;
            weapIt->second.preserveEmittersWhileHidden = parentActive && tempHidden;
            for (const auto& effect : wa.effects) {
                auto& fxInst = instances.at(effect.effectInstanceId);
                fxInst.visible = weapIt->second.visible;
                fxInst.roomHidden = instance.roomHidden;
                fxInst.preserveEmittersWhileHidden = parentActive && tempHidden;
            }
            if (tempHidden && !parentActive) continue;

            // Get the bone matrix for the attachment bone
            glm::mat4 boneMat(1.0f);
            if (wa.boneIndex < instance.boneMatrices.size()) {
                boneMat = instance.boneMatrices[wa.boneIndex];
            }

            // Weapon model matrix = character model * bone transform * attachment
            // offset * item/sheath orientation.
            glm::mat4 weaponMat =
                charModelMat * boneMat * glm::translate(glm::mat4(1.0f), wa.offset) *
                wa.localTransform;
            if (sheathed && !hiddenHoldable) {
                // The item model sits at the sheath point as authored, like
                // in the hand: the attachment's bone carries its orientation.
                if (!getAttachmentTransform(pair.first, wa.sheathAttachmentId, weaponMat))
                    throw std::runtime_error("Sheath attachment missing from character model");
            }

            weapIt->second.overrideModelMatrix = weaponMat;
            weapIt->second.hasOverrideModelMatrix = true;
            // Animation distance culling works off instance position.
            weapIt->second.position = instance.position;
            weapIt->second.floorLight = instance.floorLight;
            weapIt->second.interiorLight = instance.interiorLight;
            weapIt->second.opacity = instance.opacity;
            weapIt->second.cameraOpacity = instance.cameraOpacity;
            weapIt->second.kitColor = instance.kitColor;
            weapIt->second.kitLight = instance.kitLight;
            weapIt->second.kitLightRemaining = instance.kitLightRemaining;
            weapIt->second.kitOpacity = weapIt->second.kitOpacityTarget = instance.kitOpacity;
            if (weapIt->second.cachedModel && weapIt->second.cachedModel->hasBillboardBones)
                calculateBoneMatrices(weapIt->second);

            // Item visuals ride the weapon at their attachment on it: the
            // weapon bone carries it (Glave_1H_DualBlade_D_02 scales its
            // attachment bones 1-5 by 1.32 on a global sequence).
            for (const auto& fx : wa.effects) {
                auto fxIt = instances.find(fx.effectInstanceId);
                if (fxIt == instances.end()) continue;
                const auto& weaponBones = weapIt->second.boneMatrices;
                assert(fx.boneIndex < weaponBones.size());
                fxIt->second.overrideModelMatrix = weaponMat * weaponBones[fx.boneIndex] *
                    glm::translate(glm::mat4(1.0f), fx.offset);
                fxIt->second.hasOverrideModelMatrix = true;
                // Keep the effect near the character so animation distance culling
                // (which works off instance position) treats it like its wielder.
                fxIt->second.position = instance.position;
                fxIt->second.floorLight = instance.floorLight;
                fxIt->second.interiorLight = instance.interiorLight;
                fxIt->second.opacity = instance.opacity;
                fxIt->second.cameraOpacity = instance.cameraOpacity;
                fxIt->second.kitColor = instance.kitColor;
                fxIt->second.kitLight = instance.kitLight;
                fxIt->second.kitLightRemaining = instance.kitLightRemaining;
                fxIt->second.kitOpacity = fxIt->second.kitOpacityTarget = instance.kitOpacity;
                if (fxIt->second.cachedModel && fxIt->second.cachedModel->hasBillboardBones)
                    calculateBoneMatrices(fxIt->second);
            }
        }
    }
}
bool CharacterRenderer::isPlayerWeaponTrailUnit(uint32_t charInstanceId) const {
    const auto it = instances.find(charInstanceId);
    if (it == instances.end()) return false;
    return !it->second.latchWeaponsDrawnByAnimation;
}

std::vector<CharacterRenderer::DrawnWeaponSpan>
CharacterRenderer::getDrawnMeleeWeaponSpans(uint32_t charInstanceId) const {
    std::vector<DrawnWeaponSpan> result;
    const auto it = instances.find(charInstanceId);
    if (it == instances.end()) return result;
    const auto& inst = it->second;
    if (!inst.visible || inst.replaced || inst.roomHidden || inst.latchWeaponsDrawnByAnimation) {
        return result;
    }
    for (const auto& wa : inst.weaponAttachments) {
        const bool sheathed = weaponSheathed(inst, wa);
        const auto weapIt = instances.find(wa.weaponInstanceId);
        if (weapIt == instances.end()) continue;
        const auto& weap = weapIt->second;
        if (!weap.visible || !weap.hasOverrideModelMatrix) continue;
        const auto modelIt = models.find(weap.modelId);
        if (modelIt == models.end()) continue;
        const bool hasTrailAnchors =
            modelIt->second.data.weaponTrailBase.has_value() &&
            modelIt->second.data.weaponTrailTip.has_value();
        if (!canEmitWeaponTrail(inst.latchWeaponsDrawnByAnimation, wa.attachmentId,
                                wa.heldSheathState, sheathed, hasTrailAnchors)) {
            continue;
        }
        const glm::vec3 baseLocal = modelIt->second.data.weaponTrailBase->position;
        const glm::vec3 tipLocal = modelIt->second.data.weaponTrailTip->position;
        const glm::vec3 baseWorld = glm::vec3(weap.overrideModelMatrix * glm::vec4(baseLocal, 1.0f));
        const glm::vec3 tipWorld = glm::vec3(weap.overrideModelMatrix * glm::vec4(tipLocal, 1.0f));
        result.push_back({wa.weaponInstanceId, baseWorld, tipWorld});
    }
    return result;
}

std::vector<CharacterRenderer::DrawnWeaponSpanSample>
CharacterRenderer::getDrawnMeleeWeaponSpansSubstepped(
    uint32_t charInstanceId, float deltaTime, float maxStepSec) {
    const int steps = weaponTrailSubstepCount(deltaTime, maxStepSec);
    std::vector<DrawnWeaponSpan> endSpans = getDrawnMeleeWeaponSpans(charInstanceId);
    const auto it = instances.find(charInstanceId);
    if (it == instances.end()) return {{deltaTime, false, std::move(endSpans)}};
    const auto& inst = it->second;
    const bool seqChanged = inst.prevTrailHasState &&
                            (inst.prevTrailSequenceIndex != inst.currentSequenceIndex ||
                             inst.prevTrailUpperSequenceIndex != inst.upperBodySequenceIndex);
    if (steps <= 1 || endSpans.empty() || seqChanged ||
        !inst.prevTrailHasState || !inst.cachedModel ||
        inst.currentSequenceIndex < 0 ||
        static_cast<size_t>(inst.currentSequenceIndex) >= inst.cachedModel->data.sequences.size()) {
        return {{deltaTime, seqChanged, std::move(endSpans)}};
    }

    const auto& model = inst.cachedModel->data;
    const size_t numBones = model.bones.size();
    const auto& gsd = model.globalSequenceDurations;
    const float lowerDur = static_cast<float>(model.sequences[inst.currentSequenceIndex].duration);
    const bool sameUpper = inst.upperBodySequenceIndex >= 0 &&
                           inst.prevTrailUpperSequenceIndex == inst.upperBodySequenceIndex &&
                           static_cast<size_t>(inst.upperBodySequenceIndex) < model.sequences.size();
    const float upperDur = sameUpper
        ? static_cast<float>(model.sequences[inst.upperBodySequenceIndex].duration) : 0.0f;
    const glm::mat4 curCharModel = inst.hasOverrideModelMatrix
        ? inst.overrideModelMatrix : getModelMatrix(inst);

    struct ActiveWeaponInfo {
        const WeaponAttachment* wa;
        glm::vec3 baseLocal;
        glm::vec3 tipLocal;
        std::vector<uint16_t> boneChain;  // root -> leaf
    };
    std::vector<ActiveWeaponInfo> activeWeapons;
    for (const auto& wa : inst.weaponAttachments) {
        const bool sheathed = weaponSheathed(inst, wa);
        const auto weapIt = instances.find(wa.weaponInstanceId);
        if (weapIt == instances.end() || !weapIt->second.visible || !weapIt->second.hasOverrideModelMatrix) continue;
        const auto modelIt = models.find(weapIt->second.modelId);
        if (modelIt == models.end()) continue;
        const bool hasTrailAnchors =
            modelIt->second.data.weaponTrailBase.has_value() &&
            modelIt->second.data.weaponTrailTip.has_value();
        if (!canEmitWeaponTrail(inst.latchWeaponsDrawnByAnimation, wa.attachmentId,
                                wa.heldSheathState, sheathed, hasTrailAnchors)) {
            continue;
        }
        ActiveWeaponInfo info;
        info.wa = &wa;
        info.baseLocal = modelIt->second.data.weaponTrailBase->position;
        info.tipLocal = modelIt->second.data.weaponTrailTip->position;
        int curBone = static_cast<int>(wa.boneIndex);
        for (int depth = 0; depth < 32 && curBone >= 0 && static_cast<size_t>(curBone) < numBones; ++depth) {
            info.boneChain.push_back(static_cast<uint16_t>(curBone));
            curBone = model.bones[curBone].parentBone;
        }
        std::reverse(info.boneChain.begin(), info.boneChain.end());
        activeWeapons.push_back(std::move(info));
    }
    if (activeWeapons.empty()) {
        return {{deltaTime, false, std::move(endSpans)}};
    }

    const float stepDt = deltaTime / static_cast<float>(steps);
    std::vector<DrawnWeaponSpanSample> samples;
    samples.reserve(static_cast<size_t>(steps));

    for (int s = 1; s < steps; ++s) {
        const float subFrac = static_cast<float>(s) / static_cast<float>(steps);
        glm::mat4 stepCharModel(0.0f);
        for (int c = 0; c < 4; ++c) {
            stepCharModel[c] = glm::mix(inst.prevTrailModelMatrix[c], curCharModel[c], subFrac);
        }
        const float stepLowerTime = interpolateSequenceTimeMs(
            inst.prevTrailAnimationTime, inst.animationTime, lowerDur, subFrac);
        const float stepUpperTime = sameUpper
            ? interpolateSequenceTimeMs(inst.prevTrailUpperAnimationTime, inst.upperBodyAnimationTime, upperDur, subFrac)
            : inst.upperBodyAnimationTime;
        const float stepGlobalTime = glm::mix(inst.prevTrailGlobalSequenceTime, inst.globalSequenceTime, subFrac);

        DrawnWeaponSpanSample sample;
        sample.stepDt = stepDt;
        sample.spans.reserve(activeWeapons.size());
        for (const auto& info : activeWeapons) {
            glm::mat4 boneMat(1.0f);
            for (const uint16_t bIdx : info.boneChain) {
                const auto& bone = model.bones[bIdx];
                int seq = inst.currentSequenceIndex;
                float time = animationSampleTime(inst.currentAnimationId,
                                                 model.sequences[seq], stepLowerTime, inst.playReversed);
                if (inst.upperBodySequenceIndex >= 0 &&
                    bIdx < inst.upperBodyBones.size() && inst.upperBodyBones[bIdx]) {
                    seq = inst.upperBodySequenceIndex;
                    time = animationSampleTime(model.sequences[seq].id,
                                               model.sequences[seq], stepUpperTime, false);
                }
                glm::mat4 localTransform = getBoneTransform(bone, time, stepGlobalTime, seq, gsd, -1, 0.0f, 0.0f);
                const float extraBoneYawRad =
                    (bone.keyBoneId == kKeyBoneSpineLow) ? inst.torsoYawOverrideRad :
                    (bone.keyBoneId == kKeyBoneHead)     ? inst.headYawOverrideRad  : 0.0f;
                if (extraBoneYawRad != 0.0f) {
                    glm::mat4 extraYaw = glm::translate(glm::mat4(1.0f), bone.pivot)
                                       * glm::rotate(glm::mat4(1.0f), extraBoneYawRad, glm::vec3(0.0f, 0.0f, 1.0f))
                                       * glm::translate(glm::mat4(1.0f), -bone.pivot);
                    localTransform = extraYaw * localTransform;
                }
                boneMat = boneMat * localTransform;
            }
            const glm::mat4 weaponMat =
                stepCharModel * boneMat * glm::translate(glm::mat4(1.0f), info.wa->offset) *
                info.wa->localTransform;
            sample.spans.push_back({
                info.wa->weaponInstanceId,
                glm::vec3(weaponMat * glm::vec4(info.baseLocal, 1.0f)),
                glm::vec3(weaponMat * glm::vec4(info.tipLocal, 1.0f)),
            });
        }
        samples.push_back(std::move(sample));
    }

    samples.push_back({stepDt, false, std::move(endSpans)});
    return samples;
}
uint32_t CharacterRenderer::gatherAuthoredM2Lights(const glm::vec3& centerPos,
                                                   glm::vec4* outPosRadius,
                                                   glm::vec4* outColorIntensity,
                                                   uint32_t maxLights) const {
    if (!outPosRadius || !outColorIntensity || maxLights == 0) return 0;

    struct Candidate {
        float distSq;
        glm::vec4 posRadius;
        glm::vec4 colorIntensity;
    };
    std::vector<Candidate> candidates;

    for (const auto& [instId, instance] : instances) {
        (void)instId;
        if (!instance.visible || instance.replaced || instance.opacity <= 0.0f) continue;
        const auto* gpuModel = instance.cachedModel;
        if (!gpuModel || gpuModel->data.lights.empty()) continue;

        const glm::mat4 modelMat = instance.hasOverrideModelMatrix
            ? instance.overrideModelMatrix
            : getModelMatrix(instance);
        const glm::vec3 instOrigin = instance.hasOverrideModelMatrix
            ? glm::vec3(modelMat[3])
            : instance.position;
        const glm::vec3 instDelta = instOrigin - centerPos;
        if (glm::dot(instDelta, instDelta) > 250.0f * 250.0f) continue;
        const float scale = std::max(instance.scale, 1e-4f);
        for (const auto& light : gpuModel->data.lights) {
            if (light.type != 1 || !light.visible || light.attenuationEnd <= 0.0f ||
                light.diffuseIntensity <= 0.0f) {
                continue;
            }
            glm::vec3 localPos = light.position;
            if (light.bone >= 0 && static_cast<size_t>(light.bone) < instance.boneMatrices.size()) {
                localPos = glm::vec3(instance.boneMatrices[light.bone] * glm::vec4(localPos, 1.0f));
            }
            const glm::vec3 worldPos(modelMat * glm::vec4(localPos, 1.0f));
            const float radius = light.attenuationEnd * scale;
            const glm::vec3 d = worldPos - centerPos;
            candidates.push_back({
                .distSq = glm::dot(d, d),
                .posRadius = glm::vec4(worldPos, radius),
                .colorIntensity = glm::vec4(light.diffuseColor * light.diffuseIntensity, 1.0f),
            });
        }
    }

    const uint32_t count = std::min<uint32_t>(maxLights, static_cast<uint32_t>(candidates.size()));
    if (count == 0) return 0;
    std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(),
                      [](const Candidate& a, const Candidate& b) { return a.distSq < b.distSq; });
    for (uint32_t i = 0; i < count; ++i) {
        outPosRadius[i] = candidates[i].posRadius;
        outColorIntensity[i] = candidates[i].colorIntensity;
    }
    return count;
}
bool CharacterRenderer::hasEmittersForRoots(uint32_t rootA, uint32_t rootB) const {
    auto checkRoot = [&](uint32_t rootId) -> bool {
        if (rootId == 0) return false;
        const auto rootIt = instances.find(rootId);
        if (rootIt == instances.end()) return false;
        auto checkInst = [&](const CharacterInstance& inst) -> bool {
            const auto modelIt = models.find(inst.modelId);
            return modelIt != models.end() && hasEffectEmitters(modelIt->second.data);
        };
        if (checkInst(rootIt->second)) return true;
        for (const auto& wa : rootIt->second.weaponAttachments) {
            if (const auto wIt = instances.find(wa.weaponInstanceId);
                wIt != instances.end() && checkInst(wIt->second)) {
                return true;
            }
            for (const auto& fx : wa.effects) {
                if (const auto fxIt = instances.find(fx.effectInstanceId);
                    fxIt != instances.end() && checkInst(fxIt->second)) {
                    return true;
                }
            }
        }
        return false;
    };
    return checkRoot(rootA) || checkRoot(rootB);
}

void CharacterRenderer::clearEmittersForTarget(M2Renderer* m2Renderer) {
    if (!m2Renderer) return;
    emitterTargets_.erase(m2Renderer);
}

void CharacterRenderer::syncEmitters(M2Renderer& m2Renderer, uint32_t onlyRootA, uint32_t onlyRootB) {
    auto& targetState = emitterTargets_[&m2Renderer];
    auto& companions = targetState.companions;
    auto& modelsLoaded = targetState.modelsLoaded;

    std::unordered_set<uint32_t> scopedIds;
    const bool scoped = (onlyRootA != 0 || onlyRootB != 0);
    if (scoped) {
        auto collectRoot = [&](uint32_t rootId) {
            if (rootId == 0) return;
            const auto rootIt = instances.find(rootId);
            if (rootIt == instances.end()) return;
            scopedIds.insert(rootId);
            for (const auto& wa : rootIt->second.weaponAttachments) {
                scopedIds.insert(wa.weaponInstanceId);
                for (const auto& fx : wa.effects) scopedIds.insert(fx.effectInstanceId);
            }
        };
        collectRoot(onlyRootA);
        collectRoot(onlyRootB);
    }

    // Drop emitters whose owner is gone, no longer drawn, replaced by another
    // model, or whose M2 instance a renderer-wide clear removed.
    for (auto it = companions.begin(); it != companions.end();) {
        const auto owner = instances.find(it->first);
        const bool inScope = !scoped || scopedIds.count(it->first) != 0;
        const bool keep = inScope && owner != instances.end() &&
            owner->second.modelId == it->second.characterModelId &&
            displayParticleColorId(owner->second.displayId) == it->second.particleColorId &&
            characterEmitterKeepAlive(
                characterEmitterFade(owner->second.visible && !owner->second.replaced, owner->second.opacity,
                                     owner->second.cameraOpacity, owner->second.kitOpacity),
                owner->second.preserveEmittersWhileHidden) &&
            m2Renderer.hasInstance(it->second.m2InstanceId);
        if (keep) { ++it; continue; }
        if (m2Renderer.hasInstance(it->second.m2InstanceId))
            m2Renderer.removeInstance(it->second.m2InstanceId);
        it = companions.erase(it);
    }

    for (const auto& [id, instance] : instances) {
        if (scoped && scopedIds.count(id) == 0) continue;
        const float fade = characterEmitterFade(instance.visible && !instance.replaced && !instance.roomHidden,
                                                instance.opacity, instance.cameraOpacity, instance.kitOpacity);
        if (!characterEmitterKeepAlive(fade, instance.preserveEmittersWhileHidden)) continue;
        const auto modelIt = models.find(instance.modelId);
        if (modelIt == models.end()) continue;
        const auto& model = modelIt->second.data;
        if (!hasEffectEmitters(model)) continue;

        const glm::mat4 modelMatrix = instance.hasOverrideModelMatrix
            ? instance.overrideModelMatrix : getModelMatrix(instance);
        auto companion = companions.find(id);
        if (companion == companions.end()) {
            const uint32_t particleColorId = displayParticleColorId(instance.displayId);
            const uint32_t emitterModelId = characterEmitterModelId(model.name, instance.modelId,
                                                                    particleColorId);
            if (!m2Renderer.hasModel(emitterModelId)) {
                auto effects = emitterOnlyModel(model);
                if (particleColorId != 0) {
                    const auto row = particleColorRows_.find(particleColorId);
                    assert(row != particleColorRows_.end() && "CreatureDisplayInfo names a missing ParticleColor row");
                    applyParticleColors(effects, row->second);
                }
                if (!m2Renderer.loadModel(effects, emitterModelId)) {
                    LOG_ERROR("Character emitters: cannot load '", model.name, "' into the M2 renderer");
                    throw std::runtime_error("Cannot load character emitters: " + model.name);
                }
                modelsLoaded.insert(emitterModelId);
            } else if (!modelsLoaded.count(emitterModelId)) {
                LOG_ERROR("Character emitters: model id ", emitterModelId, " for '", model.name,
                          "' is already taken in the M2 renderer");
                throw std::runtime_error("Character emitter model id collision: " + model.name);
            }
            const glm::mat4 initMatrix = instance.hasOverrideModelMatrix
                ? modelMatrix : instance.initialModelMatrix;
            const uint32_t m2InstanceId = m2Renderer.createExternalPoseInstance(emitterModelId, initMatrix);
            if (!m2InstanceId) {
                LOG_ERROR("Character emitters: cannot create instance for '", model.name, "'");
                throw std::runtime_error("Cannot create character emitter instance: " + model.name);
            }
            companion = companions.emplace(id, EmitterCompanion{instance.modelId, m2InstanceId,
                                                                particleColorId}).first;
            LOG_INFO("Character emitters: '", model.name, "' character instance=", id,
                     " particles=", model.particleEmitters.size(),
                     " ribbons=", model.ribbonEmitters.size());
        }

        // The sequence and time the skeleton was posed with this frame, so the
        // emitters' rate, lifespan and speed tracks follow the same animation
        // (including firearm BowRelease 161 muzzle flash / barrel smoke).
        // Attached items that have not run update() yet resolve their Stand sequence.
        const int sequence = instance.currentSequenceIndex >= 0 &&
            instance.currentSequenceIndex < static_cast<int>(model.sequences.size())
            ? instance.currentSequenceIndex
            : (model.sequences.empty()
                   ? 0
                   : pipeline::standSequenceIndex(model.sequences, model.playableAnimations));
        const float time = model.sequences.empty() ? instance.animationTime
            : animationSampleTime(instance.currentAnimationId, model.sequences[sequence],
                                  instance.animationTime, instance.playReversed);
        M2Renderer::ExternalPose pose;
        pose.modelMatrix = modelMatrix;
        pose.boneMatrices = &instance.boneMatrices;
        pose.sequenceIndex = sequence;
        pose.animTimeMs = time;
        pose.globalSequenceTimeMs = instance.globalSequenceTime;
        pose.fade = fade;
        pose.clockHeld = !model.sequences.empty() && characterEmitterClockHeld(
            instance.animationLoop, model.sequences[sequence].duration, instance.animationTime);
        // An item visual (ItemVisuals.dbc model on a weapon attachment) keeps
        // its own particle size: the weapon, the attachment bone's authored
        // scale and the wielder's scale move its particles but do not grow
        // them. Bonechewer Blade Fury (23235, display scale 2 x model 1.3,
        // Axe_1H_OutlandRaid_D_06 attachment bones 1.8) wears Fear_State_Head:
        // native wisps are the authored size, 4.68x smaller than the chain's
        // scale made them; a player's .modify scale 2 leaves the wisps on its
        // dagger as they were.
        pose.particleScale = instance.isEffectModel ? instance.scale
                                                    : particlePlacementScale(modelMatrix);
        m2Renderer.setExternalPose(companion->second.m2InstanceId, pose);
    }
}

uint32_t CharacterRenderer::displayParticleColorId(uint32_t displayId) {
    if (displayId == 0) return 0;
    if (!particleColorsLoaded_) {
        particleColorsLoaded_ = true;
        const auto* layout = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("CreatureDisplayInfo") : nullptr;
        const uint32_t field = layout ? (*layout)["ParticleColorID"] : 0xFFFFFFFFu;
        if (field == 0xFFFFFFFFu) return 0;  // noted once by the layout lookup
        auto displays = assetManager->loadDBC("CreatureDisplayInfo.dbc");
        auto colors = assetManager->loadDBC("ParticleColor.dbc");
        assert(displays && displays->isLoaded() && colors && colors->isLoaded());
        for (uint32_t i = 0; i < displays->getRecordCount(); ++i)
            if (const uint32_t id = displays->getUInt32(i, field))
                displayParticleColor_[displays->getUInt32(i, 0)] = id;
        assert(colors->getFieldCount() == 10);
        for (uint32_t i = 0; i < colors->getRecordCount(); ++i) {
            std::array<uint32_t, 9> row{};
            for (uint32_t f = 0; f < 9; ++f) row[f] = colors->getUInt32(i, f + 1);
            particleColorRows_[colors->getUInt32(i, 0)] = row;
        }
        LOG_INFO("Particle colours: ", displayParticleColor_.size(), " displays, ",
                 particleColorRows_.size(), " ParticleColor rows");
    }
    const auto it = displayParticleColor_.find(displayId);
    return it == displayParticleColor_.end() ? 0 : it->second;
}

// --- Bone transform calculation ---

constexpr int32_t kKeyBoneShoulderL = 2;
constexpr int32_t kKeyBoneShoulderR = 3;

void CharacterRenderer::setArmAnimations(uint32_t instanceId, uint32_t leftArmAnim, uint32_t rightArmAnim) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    auto& instance = it->second;
    const auto& model = models[instance.modelId].data;
    const auto& sequences = model.sequences;
    const uint32_t anims[2] = {leftArmAnim, rightArmAnim};
    for (int arm = 0; arm < 2; arm++) {
        instance.armSequenceIndex[arm] = -1;
        instance.armSequenceLoops[arm] = anims[arm] == anim::STAND;
        for (size_t i = 0; i < sequences.size(); i++) {
            if (sequences[i].id == anims[arm] && sequences[i].variationIndex == 0) {
                instance.armSequenceIndex[arm] = static_cast<int>(i);
                break;
            }
        }
    }

    // Which arm each bone is in - a shoulder and everything below it. Parents
    // come first, so one pass finds both.
    instance.boneArm.assign(model.bones.size(), -1);
    for (size_t i = 0; i < model.bones.size(); i++) {
        const auto& bone = model.bones[i];
        instance.boneArm[i] = bone.keyBoneId == kKeyBoneShoulderL ? 0
                            : bone.keyBoneId == kKeyBoneShoulderR ? 1
                            : bone.parentBone >= 0 && static_cast<size_t>(bone.parentBone) < i
                                ? instance.boneArm[bone.parentBone] : -1;
    }
}

void CharacterRenderer::setInstanceRiding(uint32_t instanceId, bool riding) {
    auto found = instances.find(instanceId);
    assert(found != instances.end());
    auto& instance = found->second;
    if (instance.riding == riding) return;
    instance.riding = riding;
    if (!riding) {
        instance.upperBodyBlendSequence = -1;
        instance.upperBodySequenceIndex = -1;
        instance.upperBodyFromTurnShuffle = false;
        instance.upperBodyAnimationTime = 0.0f;
        instance.upperBodyReturnAnim = 0;
    }
}

void CharacterRenderer::setInstanceSeat(uint32_t riderInstanceId, uint32_t mountInstanceId) {
    auto found = instances.find(riderInstanceId);
    assert(found != instances.end());
    assert(mountInstanceId == 0 || hasAttachmentPoint(mountInstanceId, 0));
    found->second.seatMountId = mountInstanceId;
}

uint32_t CharacterRenderer::instanceSeat(uint32_t riderInstanceId) const {
    const auto found = instances.find(riderInstanceId);
    return found == instances.end() ? 0 : found->second.seatMountId;
}

void CharacterRenderer::setUpperBodyAnimation(uint32_t instanceId, uint32_t animationId, bool loop) {
    auto found = instances.find(instanceId);
    assert(found != instances.end());
    auto& instance = found->second;
    if (instance.kitAnimationFrozen) return;
    if (animationId == 0) {
        // The cleared pose stays the blend source for what follows.
        if (instance.upperBodySequenceIndex >= 0) {
            instance.upperBodyBlendSequence = instance.upperBodySequenceIndex;
            instance.upperBodyBlendTime = instance.upperBodyAnimationTime;
            instance.upperBodyBlendElapsed = 0.0f;
            instance.upperBodyBlendDuration = instance.currentSequenceIndex >= 0
                ? static_cast<float>(instance.cachedModel->data.sequences[instance.currentSequenceIndex].blendTime) : 0.0f;
            if (instance.upperBodyBlendDuration <= 0.0f) instance.upperBodyBlendSequence = -1;
        }
        instance.upperBodySequenceIndex = -1;
        instance.upperBodyFromTurnShuffle = false;
        instance.upperBodyAnimationTime = 0.0f;
        return;
    }
    assert(instance.cachedModel);
    const auto& model = instance.cachedModel->data;
    if (instance.upperBodySequenceIndex >= 0 &&
        model.sequences[instance.upperBodySequenceIndex].id == animationId) return;
    const auto sequence = std::find_if(model.sequences.begin(), model.sequences.end(),
        [animationId](const auto& value) { return value.id == animationId && value.variationIndex == 0; });
    assert(sequence != model.sequences.end() && sequence->duration > 0);
    // Fade in over the incoming sequence's blend time from what the upper
    // body showed: the previous upper sequence, else the base sequence.
    if (instance.upperBodySequenceIndex >= 0) {
        instance.upperBodyBlendSequence = instance.upperBodySequenceIndex;
        instance.upperBodyBlendTime = instance.upperBodyAnimationTime;
    } else if (instance.upperBodyBlendSequence >= 0) {
        // Just cleared (above): keep fading from that pose.
    } else if (instance.currentSequenceIndex >= 0) {
        instance.upperBodyBlendSequence = instance.currentSequenceIndex;
        instance.upperBodyBlendTime = animationSampleTime(
            instance.currentAnimationId, model.sequences[instance.currentSequenceIndex],
            instance.animationTime, instance.playReversed);
    }
    instance.upperBodyBlendElapsed = 0.0f;
    instance.upperBodyBlendDuration = static_cast<float>(sequence->blendTime);
    if (instance.upperBodyBlendDuration <= 0.0f) instance.upperBodyBlendSequence = -1;
    instance.upperBodyAnimationLoop = loop;
    instance.upperBodyFromTurnShuffle = false;
    instance.upperBodySequenceIndex = static_cast<int>(sequence - model.sequences.begin());
    instance.upperBodyAnimationTime = 0.0f;
    instance.upperBodyBones.assign(model.bones.size(), false);
    bool haveSpine = false;
    for (size_t i = 0; i < model.bones.size(); ++i) {
        const auto& bone = model.bones[i];
        assert(bone.parentBone < static_cast<int>(i));
        const bool spine = bone.keyBoneId == kKeyBoneSpineLow;
        haveSpine = haveSpine || spine;
        instance.upperBodyBones[i] = spine ||
            (bone.parentBone >= 0 && instance.upperBodyBones[bone.parentBone]);
    }
    assert(haveSpine);
    syncAttachedWeaponAnimations(instanceId, animationId);
}

void CharacterRenderer::syncAttachedWeaponAnimations(uint32_t charInstanceId, uint32_t wielderAnimId) {
    const auto charIt = instances.find(charInstanceId);
    if (charIt == instances.end() || charIt->second.weaponAttachments.empty()) return;
    const auto action = rangedWeaponAnimForWielder(wielderAnimId);
    for (const auto& wa : charIt->second.weaponAttachments) {
        const auto weapIt = instances.find(wa.weaponInstanceId);
        if (weapIt == instances.end() || !weapIt->second.cachedModel) continue;
        const auto& weapModel = weapIt->second.cachedModel->data;
        if (action.animId != 0) {
            const bool hasSeq = std::any_of(weapModel.sequences.begin(), weapModel.sequences.end(),
                [id = action.animId](const auto& seq) { return seq.id == id && seq.duration > 0; });
            if (!hasSeq) continue;
            if (action.holdFinalPose && weapIt->second.currentAnimationId == action.animId) continue;
            playAnimation(wa.weaponInstanceId, action.animId, /*loop=*/false,
                          /*oneShotReturnAnim=*/anim::STAND, /*holdFinalPose=*/action.holdFinalPose);
        } else if (weapIt->second.currentAnimationId == anim::BOW_PULL) {
            playAnimation(wa.weaponInstanceId, anim::STAND, /*loop=*/true);
        }
    }
}

void CharacterRenderer::calculateBoneMatrices(CharacterInstance& instance) {
    if (!instance.cachedModel) return;
    auto& model = instance.cachedModel->data;

    if (model.bones.empty()) {
        return;
    }

    size_t numBones = model.bones.size();
    instance.boneMatrices.resize(numBones);

    const auto& gsd = model.globalSequenceDurations;

    // One-time diagnostic: check bone ordering (parents must precede children)
    static bool checkedBoneOrder = false;
    if (!checkedBoneOrder) {
        checkedBoneOrder = true;
        for (size_t i = 0; i < numBones; i++) {
            const auto& bone = model.bones[i];
            if (bone.parentBone >= 0 && static_cast<size_t>(bone.parentBone) >= i) {
                LOG_WARNING("Bone ", i, " references parent ", bone.parentBone,
                            " which comes AFTER it - will use stale matrix!");
            }
        }
    }

    // How many more calls the extreme-translation probe below runs for.
    // Declared here rather than inside the loop so it can be advanced once per
    // call, after it, instead of on a bone the loop happens to reach.
    static int diagFrames = 0;

    const bool armsOwnSequences = (instance.armSequenceIndex[0] >= 0 || instance.armSequenceIndex[1] >= 0) &&
                                  instance.boneArm.size() == numBones;

    // Billboard bones turn toward the camera in the instance's own frame.
    // An attached item (helm, weapon) is placed by its wearer, so its
    // placement is final only after the wearer's bones: update() recomputes
    // such items once they are placed.
    glm::vec3 cameraModel(0.0f), worldUpModel(0.0f, 0.0f, 1.0f);
    if (instance.cachedModel->hasBillboardBones) {
        const glm::mat4 toModel = glm::inverse(instance.hasOverrideModelMatrix
            ? instance.overrideModelMatrix : getModelMatrix(instance));
        cameraModel = glm::vec3(toModel * glm::vec4(boneCameraPos_, 1.0f));
        worldUpModel = glm::normalize(glm::vec3(toModel * glm::vec4(0.0f, 0.0f, 1.0f, 0.0f)));
    }

    const auto& grip = instance.cachedModel->handGrip;
    bool heldHand[3] = {false, false, false};
    for (const auto& attachment : instance.weaponAttachments) {
        if ((attachment.attachmentId == 1 || attachment.attachmentId == 2) &&
            !weaponSheathed(instance, attachment))
            heldHand[attachment.attachmentId] = true;
    }
    const bool hasGrip = grip.sequence >= 0 && (heldHand[1] || heldHand[2]);
    assert(!hasGrip || grip.boneHand.size() == numBones);

    for (size_t i = 0; i < numBones; i++) {
        const auto& bone = model.bones[i];

        int sequence = instance.currentSequenceIndex;
        float time = animationSampleTime(instance.currentAnimationId,
                                         model.sequences[sequence], instance.animationTime, instance.playReversed);
        if (instance.upperBodySequenceIndex >= 0 && instance.upperBodyBones[i]) {
            sequence = instance.upperBodySequenceIndex;
            time = animationSampleTime(model.sequences[sequence].id,
                                       model.sequences[sequence], instance.upperBodyAnimationTime, false);
        }
        const int arm = armsOwnSequences ? instance.boneArm[i] : -1;
        if (arm >= 0 && instance.armSequenceIndex[arm] >= 0) {
            sequence = instance.armSequenceIndex[arm];
            const float duration = static_cast<float>(model.sequences[sequence].duration);
            if (duration > 0.0f) {
                time = instance.armSequenceLoops[arm] ? std::fmod(time, duration) : std::min(time, duration);
            }
        }

        // Fingers grip the held item independently of body/arm animation.
        // Wrists and weapon attachment bones retain their animated transforms.
        const bool gripping = hasGrip && heldHand[grip.boneHand[i]];
        if (gripping) {
            sequence = grip.sequence;
            time = 1.0f;
        }

        // Local transform includes pivot bracket: T(pivot)*T*R*S*T(-pivot)
        // At rest this is identity, so no separate bind pose is needed
        const bool upperBlend = !gripping && arm < 0 && instance.upperBodyBlendSequence >= 0 &&
            i < instance.upperBodyBones.size() && instance.upperBodyBones[i];
        glm::mat4 localTransform = upperBlend
            ? getBoneTransform(bone, time, instance.globalSequenceTime, sequence, gsd,
                               instance.upperBodyBlendSequence, instance.upperBodyBlendTime,
                               1.0f - glm::smoothstep(0.0f, instance.upperBodyBlendDuration,
                                                      instance.upperBodyBlendElapsed))
            : getBoneTransform(bone, time, instance.globalSequenceTime,
                                                    sequence, gsd,
            !gripping && sequence == instance.currentSequenceIndex ? instance.blendSequenceIndex : -1,
            instance.blendAnimationTime,
            instance.blendSequenceIndex >= 0
                ? 1.0f - glm::smoothstep(0.0f, instance.blendDuration, instance.blendElapsed) : 0.0f);

        const float extraBoneYawRad =
            (bone.keyBoneId == kKeyBoneSpineLow) ? instance.torsoYawOverrideRad :
            (bone.keyBoneId == kKeyBoneHead)     ? instance.headYawOverrideRad  : 0.0f;
        if (extraBoneYawRad != 0.0f) {
            glm::mat4 extraYaw = glm::translate(glm::mat4(1.0f), bone.pivot)
                                * glm::rotate(glm::mat4(1.0f), extraBoneYawRad, glm::vec3(0.0f, 0.0f, 1.0f))
                                * glm::translate(glm::mat4(1.0f), -bone.pivot);
            localTransform = extraYaw * localTransform;
        }

        // Compose with parent
        const glm::mat4 parent = bone.parentBone >= 0 && static_cast<size_t>(bone.parentBone) < numBones
            ? instance.boneMatrices[bone.parentBone] : glm::mat4(1.0f);
        if (isBillboardBone(bone.flags)) {
            instance.boneMatrices[i] = billboardBoneMatrix(bone.flags, bone.pivot,
                m2_track::sampleVec3(bone.translation, sequence, time, instance.globalSequenceTime,
                                     gsd, glm::vec3(0.0f)),
                m2_track::sampleVec3(bone.scale, sequence, time, instance.globalSequenceTime,
                                     gsd, glm::vec3(1.0f)),
                parent, cameraModel, worldUpModel);
        } else {
            instance.boneMatrices[i] = parent * localTransform;
        }

        // Diagnostic: detect bones with extreme translation. Gated so the abs()
        // probes and the post-loop counter bump only run for the first few frames.
        if (diagFrames < 3) {
            float tx = std::abs(instance.boneMatrices[i][3][0]);
            float ty = std::abs(instance.boneMatrices[i][3][1]);
            float tz = std::abs(instance.boneMatrices[i][3][2]);
            if (tx > 50.0f || ty > 50.0f || tz > 50.0f) {
                LOG_DEBUG("BONE DIAG: bone[", i, "] keyBone=", bone.keyBoneId,
                            " flags=0x", std::hex, bone.flags, std::dec,
                            " parent=", bone.parentBone,
                            " pivot=(", bone.pivot.x, ",", bone.pivot.y, ",", bone.pivot.z, ")",
                            " mat_t=(", instance.boneMatrices[i][3][0], ",",
                            instance.boneMatrices[i][3][1], ",", instance.boneMatrices[i][3][2], ")",
                            " local_t=(", localTransform[3][0], ",", localTransform[3][1], ",",
                            localTransform[3][2], ")",
                            " animTime=", instance.animationTime,
                            " gsTime=", instance.globalSequenceTime,
                            " seqIdx=", instance.currentSequenceIndex);
            }
        }
    }
    // Once per call, not once per last bone. The bump used to sit inside the
    // loop under `i == numBones - 1`, which this loop does reach - but a
    // counter that only advances on a condition inside the block it guards is
    // the shape that had a light-volume diagnostic logging every frame of every
    // session (a5080cec), and one `continue` added above would make this the
    // same fault. tools/bounded_log_check.py reports it.
    if (diagFrames < 3) diagFrames++;
}

glm::mat4 CharacterRenderer::getBoneTransform(const pipeline::M2Bone& bone, float animTime, float globalSeqTime,
                                               int sequenceIndex, const std::vector<uint32_t>& globalSeqDurations,
                                               int blendSequence, float blendTime, float blendWeight) {
    // Resolve global sequences: bones with globalSequence >= 0 use sequence 0
    // with time wrapped at the global sequence duration, independent of the
    // character's current animation.
    glm::vec3 translation = m2_track::sampleVec3(
        bone.translation, sequenceIndex, animTime, globalSeqTime,
        globalSeqDurations, glm::vec3(0.0f));
    glm::quat rotation = m2_track::sampleQuat(
        bone.rotation, sequenceIndex, animTime, globalSeqTime,
        globalSeqDurations);
    glm::vec3 scale = m2_track::sampleVec3(
        bone.scale, sequenceIndex, animTime, globalSeqTime,
        globalSeqDurations, glm::vec3(1.0f));

    if (blendSequence >= 0 && blendWeight > 0.0f) {
        translation = glm::mix(translation, m2_track::sampleVec3(
            bone.translation, blendSequence, blendTime, globalSeqTime,
            globalSeqDurations, glm::vec3(0.0f)), blendWeight);
        rotation = glm::slerp(rotation, m2_track::sampleQuat(
            bone.rotation, blendSequence, blendTime, globalSeqTime,
            globalSeqDurations), blendWeight);
        scale = glm::mix(scale, m2_track::sampleVec3(
            bone.scale, blendSequence, blendTime, globalSeqTime,
            globalSeqDurations, glm::vec3(1.0f)), blendWeight);
    }

    // M2 bone transform: T(pivot) * T(trans) * R(rot) * S(scale) * T(-pivot).
    // Build directly instead of chaining glm::translate/rotate/scale (each of
    // those is a full mat4 multiply). The composed matrix has:
    //   linear part      = R * diag(scale)     (3 column scales of R)
    //   translation part = pivot + trans - RS * pivot
    glm::mat3 R = glm::mat3_cast(rotation);
    glm::vec3 c0 = R[0] * scale.x;
    glm::vec3 c1 = R[1] * scale.y;
    glm::vec3 c2 = R[2] * scale.z;
    glm::vec3 t  = (bone.pivot + translation)
                   - (c0 * bone.pivot.x + c1 * bone.pivot.y + c2 * bone.pivot.z);
    glm::mat4 transform;
    transform[0] = glm::vec4(c0, 0.0f);
    transform[1] = glm::vec4(c1, 0.0f);
    transform[2] = glm::vec4(c2, 0.0f);
    transform[3] = glm::vec4(t,  1.0f);
    return transform;
}

// --- Rendering ---

void CharacterRenderer::prepareRender(uint32_t frameIndex) {
    if (instances.empty() || !opaquePipeline_) return;
    if (frameIndex >= 2 || boneDescPool_ == VK_NULL_HANDLE || boneSetLayout_ == VK_NULL_HANDLE) return;

    // Pre-allocate bone SSBOs + descriptor sets on main thread (pool ops not thread-safe)
    for (auto& [id, instance] : instances) {
        int numBones = std::min(static_cast<int>(instance.boneMatrices.size()), MAX_BONES);
        if (numBones <= 0) continue;

        if (!instance.boneBuffer[frameIndex]) {
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = MAX_BONES * sizeof(glm::mat4);
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo allocInfo{};
            if (vmaCreateBuffer(vkCtx_->getAllocator(), &bci, &aci,
                            &instance.boneBuffer[frameIndex], &instance.boneAlloc[frameIndex], &allocInfo) != VK_SUCCESS) {
                instance.boneBuffer[frameIndex] = VK_NULL_HANDLE;
                instance.boneAlloc[frameIndex] = VK_NULL_HANDLE;
                instance.boneMapped[frameIndex] = nullptr;
                continue;
            }
            instance.boneMapped[frameIndex] = allocInfo.pMappedData;

            // Initialize all bone slots to identity so out-of-range indices
            // produce correct (neutral) transforms instead of GPU garbage
            if (instance.boneMapped[frameIndex]) {
                auto* dst = static_cast<glm::mat4*>(instance.boneMapped[frameIndex]);
                for (int j = 0; j < MAX_BONES; j++) dst[j] = glm::mat4(1.0f);
            }

            VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = boneDescPool_;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &boneSetLayout_;
            VkResult dsRes = vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &instance.boneSet[frameIndex]);
            if (dsRes != VK_SUCCESS) {
                LOG_ERROR("CharacterRenderer::prepareRender: bone descriptor alloc failed (instance=",
                          id, ", frame=", frameIndex, ", vk=", static_cast<int>(dsRes), ")");
                if (instance.boneBuffer[frameIndex]) {
                    vmaDestroyBuffer(vkCtx_->getAllocator(),
                                     instance.boneBuffer[frameIndex], instance.boneAlloc[frameIndex]);
                    instance.boneBuffer[frameIndex] = VK_NULL_HANDLE;
                    instance.boneAlloc[frameIndex] = VK_NULL_HANDLE;
                    instance.boneMapped[frameIndex] = nullptr;
                }
                continue;
            }

            if (instance.boneSet[frameIndex]) {
                VkDescriptorBufferInfo bufInfo{};
                bufInfo.buffer = instance.boneBuffer[frameIndex];
                bufInfo.offset = 0;
                bufInfo.range = bci.size;
                VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.dstSet = instance.boneSet[frameIndex];
                write.dstBinding = 0;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                write.pBufferInfo = &bufInfo;
                vkUpdateDescriptorSets(vkCtx_->getDevice(), 1, &write, 0, nullptr);
            }
        }
    }
}

std::vector<std::pair<float, uint32_t>> CharacterRenderer::drawOrder(const Camera& camera) const {
    std::vector<std::pair<float, uint32_t>> order;
    order.reserve(instances.size());
    const auto& view = camera.getViewMatrix();
    for (const auto& [id, instance] : instances) {
        if (!instance.visible || instance.replaced || instance.roomHidden) continue;
        // Attached weapons, helms, shoulders, and enchant effects are expanded
        // with their owning root character via drawOrderForInstance(). Emitting
        // them here too drew every attachment twice in the merged blended pass.
        if (instance.hasOverrideModelMatrix) continue;
        order.emplace_back((view * glm::vec4(instance.position, 1.0f)).z, id);
    }
    std::sort(order.begin(), order.end());
    return order;
}

std::vector<std::pair<float, uint32_t>> CharacterRenderer::drawOrderForInstance(
        const Camera& camera, uint32_t onlyInstance) const {
    std::vector<std::pair<float, uint32_t>> order;
    auto rootIt = instances.find(onlyInstance);
    if (rootIt == instances.end()) return order;
    const auto& view = camera.getViewMatrix();
    const auto appendIfVisible = [&](uint32_t id) {
        auto it = instances.find(id);
        if (it == instances.end()) return;
        const auto& instance = it->second;
        if (!instance.visible || instance.replaced || instance.roomHidden) return;
        const glm::vec3 position = instance.hasOverrideModelMatrix
            ? glm::vec3(instance.overrideModelMatrix[3]) : instance.position;
        order.emplace_back((view * glm::vec4(position, 1.0f)).z, id);
    };
    if (!rootIt->second.hideBody) {
        appendIfVisible(onlyInstance);
    }
    for (const auto& wa : rootIt->second.weaponAttachments) {
        appendIfVisible(wa.weaponInstanceId);
        for (const auto& fx : wa.effects) appendIfVisible(fx.effectInstanceId);
    }
    std::sort(order.begin(), order.end());
    return order;
}

void CharacterRenderer::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                               RenderPhase phase, uint32_t onlyInstance) {
    if (instances.empty() || !opaquePipeline_) {
        return;
    }
    // Default frustum-cull radius when model bounds aren't available.
    // 4.0 covers Tauren, mounted characters, and most creature models.
    constexpr float kDefaultCharacterCullRadius = 4.0f;
    const glm::vec3 camPos = camera.getPosition();

    // Extract frustum planes for per-instance visibility testing
    Frustum frustum;
    frustum.extractFromMatrix(camera.getViewProjectionMatrix());

    uint32_t frameIndex = vkCtx_->getCurrentFrame();
    uint32_t frameSlot = frameIndex % 2u;

    // Reset material ring buffer and descriptor pool once per frame slot.
    if (lastMaterialPoolResetFrame_ != frameIndex) {
        materialRingOffset_[frameSlot] = 0;
        if (materialDescPools_[frameSlot]) {
            vkResetDescriptorPool(vkCtx_->getDevice(), materialDescPools_[frameSlot], 0);
        }
        materialDescriptorCache_[frameSlot].clear();
        lastMaterialPoolResetFrame_ = frameIndex;
    }

    // Pre-compute aligned UBO stride for ring buffer sub-allocation
    const uint32_t uboStride = (sizeof(CharMaterialUBO) + materialUboAlignment_ - 1) & ~(materialUboAlignment_ - 1);
    const uint32_t ringCapacityBytes = uboStride * MATERIAL_RING_CAPACITY;
    auto getMaterialDescriptorSet = [&](VkTexture* diffuse, VkTexture* normal,
                                        VkTexture* second) -> VkDescriptorSet {
        // Valid, not merely non-null. descriptorInfo() hands back whatever the
        // texture holds - VK_NULL_HANDLE for a view and a sampler that were
        // never created - and declares SHADER_READ_ONLY_OPTIMAL either way. A
        // draw that samples that is undefined behaviour, and on NVIDIA it
        // surfaces as a graphics engine exception and a lost device rather
        // than anything this client can catch.
        //
        // Both call sites check the diffuse and neither checks the normal, and
        // the normal is the one that can arrive from an asynchronous generation
        // pass or from a flat fallback whose own upload can fail under the same
        // memory pressure that makes the texture cache start rejecting.
        if (!diffuse || !diffuse->isValid()) diffuse = whiteTexture_.get();
        if (!normal || !normal->isValid()) normal = flatNormalTexture_.get();
        // Single-texture units leave binding 3 unsampled (textureCount 1).
        if (!second || !second->isValid()) second = whiteTexture_.get();
        if (!diffuse || !diffuse->isValid() || !normal || !normal->isValid() ||
            !second || !second->isValid()) {
            // Even the fallbacks are gone. Skipping the draw loses a model;
            // binding a null view loses the device.
            return VK_NULL_HANDLE;
        }
        const VkDescriptorImageInfo diffuseInfo = diffuse->descriptorInfo();
        const VkDescriptorImageInfo normalInfo = normal->descriptorInfo();
        const VkDescriptorImageInfo secondInfo = second->descriptorInfo();
        const MaterialDescriptorKey key{.diffuse = diffuseInfo.imageView, .normal = normalInfo.imageView,
                                        .diffuseSampler = diffuseInfo.sampler, .normalSampler = normalInfo.sampler,
                                        .second = secondInfo.imageView, .secondSampler = secondInfo.sampler};
        auto& cache = materialDescriptorCache_[frameSlot];
        if (auto it = cache.find(key); it != cache.end()) return it->second;

        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = materialDescPools_[frameSlot];
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &materialSetLayout_;
        if (vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &set) != VK_SUCCESS)
            return VK_NULL_HANDLE;

        VkDescriptorBufferInfo bufferInfo{};
        bufferInfo.buffer = materialRingBuffer_[frameSlot];
        bufferInfo.offset = 0;
        bufferInfo.range = sizeof(CharMaterialUBO);
        VkWriteDescriptorSet writes[4] = {};
        writes[0] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = nullptr, .dstSet = set, .dstBinding = 0, .dstArrayElement = 0, .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &diffuseInfo, .pBufferInfo = nullptr, .pTexelBufferView = nullptr};
        writes[1] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = nullptr, .dstSet = set, .dstBinding = 1, .dstArrayElement = 0, .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pImageInfo = nullptr, .pBufferInfo = &bufferInfo, .pTexelBufferView = nullptr};
        writes[2] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = nullptr, .dstSet = set, .dstBinding = 2, .dstArrayElement = 0, .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &normalInfo, .pBufferInfo = nullptr, .pTexelBufferView = nullptr};
        writes[3] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = nullptr, .dstSet = set, .dstBinding = 3, .dstArrayElement = 0, .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &secondInfo, .pBufferInfo = nullptr, .pTexelBufferView = nullptr};
        vkUpdateDescriptorSets(vkCtx_->getDevice(), 4, writes, 0, nullptr);
        cache.emplace(key, set);
        return set;
    };

    // Bind per-frame descriptor set (set 0) -- shared across all draws
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipelineLayout_, 0, 1, &perFrameSet, 0, nullptr);

    // Start with opaque pipeline
    VkPipeline currentPipeline = opaquePipeline_;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, currentPipeline);

    // Alpha-blended wings do not write depth. Ordering whole creatures by hash
    // table iteration lets a distant moth paint over a nearer one. Establish
    // camera depth order, then finish solid geometry for ALL instances before
    // compositing their blended surfaces back to front.
    //
    // Pass 0 draws solid batches. A fading instance has none: its depth
    // prepass (-1) and blended colour (1) run together, one whole unit (root +
    // attached helm, shoulders, weapons, enchants) at a time, in the blended
    // stream. Its prepass must not run with the solid geometry: a stealthed
    // rogue in front of an opaque one then wrote depth before the opaque one
    // was drawn, and cut it out of the picture where 2.4.3 shows it through
    // the faded body. Running (-1) across the entire unit before (1) prevents
    // overlapping helm/shoulders/weapons from double-blending over the body.
    const auto roots = onlyInstance
        ? std::vector<std::pair<float, uint32_t>>{{0.0f, onlyInstance}}
        : drawOrder(camera);
    std::vector<std::vector<uint32_t>> unitGroups;
    unitGroups.reserve(roots.size());
    for (const auto& [depth, rootId] : roots) {
        const auto members = drawOrderForInstance(camera, rootId);
        if (members.empty()) continue;
        std::vector<uint32_t> ids;
        ids.reserve(members.size());
        for (const auto& m : members) ids.push_back(m.second);
        unitGroups.push_back(std::move(ids));
    }
    std::vector<std::pair<int, uint32_t>> steps;
    steps.reserve(unitGroups.size() * 6);
    if (phase != RenderPhase::Blended) {
        for (const auto& group : unitGroups) {
            appendUnitRenderSteps(steps, group, /*includeSolid=*/true, /*includeBlended=*/false);
        }
    }
    if (phase != RenderPhase::Solid) {
        for (const auto& group : unitGroups) {
            appendUnitRenderSteps(steps, group, /*includeSolid=*/false, /*includeBlended=*/true);
        }
    }
    for (const auto& [pass, id] : steps) {
        auto& instance = instances.at(id);
        // Whole-model fades need the same nearest-surface depth prepass as
        // camera fading. Blending triangles while writing depth exposes mesh
        // submission order as dark patches on ghosts and stealth models.
        const float renderOpacity = effectiveUnitOpacity(
            instance.opacity, instance.cameraOpacity, instance.kitOpacity);
        const bool surfaceFade = renderOpacity < 0.999f && !instance.isEffectModel;
        if (pass == -1 && !surfaceFade) continue;

        // Skip invisible instances (e.g., player in first-person mode) or UNIT_FLAG2_HIDE_BODY roots
        if (!instance.visible || instance.replaced || instance.roomHidden) continue;
        if (instance.hideBody && !instance.hasOverrideModelMatrix) continue;

        // Character instance culling: view distance and frustum. No unit
        // distance of its own (setViewDistance): Archimonde (scale 12) 137 yd
        // off and a human 190 yd off are both drawn by 2.4.3.
        if (!instance.hasOverrideModelMatrix && !instance.isSceneModel) {
            // Compute per-instance bounding radius from model data when available.
            // The rendered-vertex box and radius from the M2 header, the
            // sphere centred on the box centre (turned with the unit), not on
            // its feet: DragonNefarian.m2's box centre sits 13.6 yd up and 5 yd
            // back, so a feet-centred sphere culled his corpse (scale 2) while
            // a wing filled the screen beside the camera.
            float cullRadius = kDefaultCharacterCullRadius;
            glm::vec3 cullCentre = instance.position;
            auto mIt = models.find(instance.modelId);
            if (mIt != models.end()) {
                const auto& gpuMdl = mIt->second;
                const auto& data = gpuMdl.data;
                const float scale = std::max(0.001f, instance.scale);
                if (data.vertexRadius > 0.01f) {
                    const glm::vec3 local = (data.vertexBoxMin + data.vertexBoxMax) * 0.5f * scale;
                    const float c = std::cos(instance.rotation.z), sn = std::sin(instance.rotation.z);
                    cullCentre += glm::vec3(local.x * c - local.y * sn, local.x * sn + local.y * c, local.z);
                    cullRadius = std::max(kDefaultCharacterCullRadius, data.vertexRadius * scale);
                } else if (gpuMdl.visualBoundRadius > 0.01f) {
                    const glm::vec3 local = (gpuMdl.visualBoundMin + gpuMdl.visualBoundMax) * 0.5f * scale;
                    const float c = std::cos(instance.rotation.z), sn = std::sin(instance.rotation.z);
                    cullCentre += glm::vec3(local.x * c - local.y * sn, local.x * sn + local.y * c, local.z);
                    cullRadius = std::max(kDefaultCharacterCullRadius, gpuMdl.visualBoundRadius * scale);
                }
            }

            if (glm::distance(cullCentre, camPos) - cullRadius > viewDistance_) continue;
            // Frustum cull: skip if outside view frustum
            if (!frustum.intersectsSphere(cullCentre, cullRadius)) continue;
            // Outside the sealed interior the camera is in (Kalecgos 128
            // yards above the Spectral Realm): native does not draw it.
            if (visibleRegion_ &&
                (glm::any(glm::lessThan(instance.position, visibleRegion_->first)) ||
                 glm::any(glm::greaterThan(instance.position, visibleRegion_->second)))) continue;
        }

        if (!instance.cachedModel) continue;
        const auto& gpuModel = *instance.cachedModel;

        // Skip models without GPU buffers
        if (!gpuModel.vertexBuffer) continue;

        // Skip fully transparent instances
        if (renderOpacity <= 0.0f) continue;

        // Set model matrix (use override for weapon instances)
        glm::mat4 modelMat = instance.hasOverrideModelMatrix
            ? instance.overrideModelMatrix
            : getModelMatrix(instance);

        // Push model matrix
        vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(glm::mat4), &modelMat);
        // A reflecting transform turns the winding round; such an instance
        // keeps both sides rather than losing its front faces.
        const bool windingPreserved = m2FoliageTransformPreservesWinding(modelMat);

        // Upload bone matrices to SSBO
        int numBones = std::min(static_cast<int>(instance.boneMatrices.size()), MAX_BONES);
        if (numBones > 0) {
            // GPU allocation is performed by prepareRender() before command
            // recording. Never allocate buffers/descriptors from the draw loop.
            if (!instance.boneBuffer[frameIndex] || !instance.boneSet[frameIndex]) continue;

            // Upload bone matrices
            if (instance.boneMapped[frameIndex]) {
                memcpy(instance.boneMapped[frameIndex], instance.boneMatrices.data(),
                       numBones * sizeof(glm::mat4));
            }

            // Bind bone descriptor set (set 2)
            if (instance.boneSet[frameIndex]) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                        pipelineLayout_, 2, 1, &instance.boneSet[frameIndex], 0, nullptr);
            }
        }

        // Bind vertex and index buffers
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &gpuModel.vertexBuffer, &offset);
        vkCmdBindIndexBuffer(cmd, gpuModel.indexBuffer, 0, VK_INDEX_TYPE_UINT16);

        if (!gpuModel.data.batches.empty()) {
            bool applyGeosetFilter = !instance.activeGeosets.empty();
            if (applyGeosetFilter) {
                bool hasRenderableGeoset = false;
                for (const auto& batch : gpuModel.data.batches) {
                    if (instance.activeGeosets.find(batch.submeshId) != instance.activeGeosets.end()) {
                        hasRenderableGeoset = true;
                        break;
                    }
                }
                if (!hasRenderableGeoset) {
                    static std::unordered_set<uint32_t> loggedGeosetFallback;
                    if (loggedGeosetFallback.insert(instance.id).second) {
                        LOG_WARNING("Geoset filter matched no batches for instance ",
                                    instance.id, " (model ", instance.modelId,
                                    "); rendering all batches as fallback");
                    }
                    applyGeosetFilter = false;
                }
            }


            auto batchUsesTextureType = [](const M2ModelGPU& gm, const pipeline::M2Batch& b, uint32_t wantedType) {
                if (b.textureIndex == 0xFFFF || gm.data.textureLookup.empty()) return false;

                uint32_t comboCount = b.textureCount ? static_cast<uint32_t>(b.textureCount) : 1u;
                comboCount = std::min<uint32_t>(comboCount, 8u);
                for (uint32_t i = 0; i < comboCount; ++i) {
                    uint32_t lookupPos = static_cast<uint32_t>(b.textureIndex) + i;
                    if (lookupPos >= gm.data.textureLookup.size()) break;
                    uint16_t texSlot = gm.data.textureLookup[lookupPos];
                    if (texSlot < gm.data.textures.size() && gm.data.textures[texSlot].type == wantedType)
                        return true;
                }
                return false;
            };

            const bool previewMainModel = renderPassOverride_ != VK_NULL_HANDLE &&
                                          !instance.hasOverrideModelMatrix;
            const auto materialDomain = characterMaterialDomain(
                instance.isSceneModel, instance.creatureMaterialRules,
                instance.hasOverrideModelMatrix, instance.isEffectModel);

            // Use precomputed batch render order (cached on gpuModel at load time;
            // depends only on static batch metadata, so per-frame re-sorting was waste).
            const auto& sortedBatchIndices = gpuModel.sortedBatchIndices;

            // Fill depth for the entire fading surface before blending any
            // color. A single blended depth-writing pass still composites back
            // faces drawn before the front, making the head look hollow.
            for (size_t bi : sortedBatchIndices) {
                const auto& batch = gpuModel.data.batches[bi];
                if (applyGeosetFilter) {
                    if (instance.activeGeosets.find(batch.submeshId) == instance.activeGeosets.end()) {
                        continue;
                    }
                } else {
                    // Even without a geoset filter, skip eye glow (group 17)
                    // and group 18 unless explicitly opted in. These geosets are
                    // only for DK/NE eye glow and should be off by default.
                    //
                    // Group 15 is drawn. A model without a filter is a creature
                    // model, and 2.4.3 draws all of its submeshes; on those, 15xx
                    // is ordinary body. Kalecgos (23459, Kalecgos.m2) has his
                    // upper chest and collar in 1501, and skipping it showed the
                    // inside of his cape through his chest. Akama, Medivh,
                    // Rexxar, Zul'jin and 34 more creature models carry 15xx.
                    uint16_t grp = batch.submeshId / 100;
                    if (grp == 17 || grp == 18) continue;
                }
                // One line per head batch, for the first few instances: which
                // texture slot it resolved to and what type that slot is. The
                // player and an NPC use the same model, the same art and the
                // same pairing, and one of them draws a face - so the answer is
                // in what each batch actually got, which nothing has yet shown.
                // Only instances that are actually a character in the world: one
                // with per-instance texture overrides is an NPC, and the player
                // is the one that draws its head detail. The first run of this
                // spent all its lines on the character-select models before a
                // single NPC had spawned.
                const bool worldCharacter =
                    !instance.textureSlotOverrides.empty() || instance.drawSkinExtra;
                if (batch.submeshId == 0 && worldCharacter && headBatchCanaryCount_ < 24) {
                    ++headBatchCanaryCount_;
                    uint32_t chosenType = 0;
                    if (batch.textureIndex != 0xFFFF && !gpuModel.data.textureLookup.empty()) {
                        uint16_t sl = gpuModel.data.textureLookup[batch.textureIndex];
                        if (sl < gpuModel.data.textures.size())
                            chosenType = gpuModel.data.textures[sl].type;
                    }
                    VkTexture* rt = resolveBatchTexture(instance, gpuModel, batch);
                    // At debug: this canary was for heads resolving to the
                    // white texture, and they resolve to a texture. Twenty-four
                    // of them a session is noise in a log read for faults.
                    core::Logger::getInstance().debug(
                        "Head batch: instance=", instance.id, " model=", instance.modelId,
                        " geoset=", batch.submeshId, " firstSlotType=", chosenType,
                        " resolved=", (rt == whiteTexture_.get() ? "WHITE"
                                       : (rt == nullptr ? "null" : "texture")),
                        " ptr=", static_cast<const void*>(rt),
                        " overrides=", instance.textureSlotOverrides.size(),
                        " drawSkinExtra=", (instance.drawSkinExtra ? 1 : 0),
                        " verts=", gpuModel.data.vertices.size());
                }
                // Note on the Skin Extra batch, since it has been misread twice:
                // it is NOT a layer over the head. On an HD character model it
                // is its own section - 703 vertices and 634 triangles of the
                // human female's head, separate from the 403 and 877 of the
                // sections beside it - carrying the eyes, the mouth, the ears
                // and the eyelashes. Skipping it does not remove a detail pass,
                // it removes a face's features. Whatever is wrong with an NPC
                // face, it is not this batch existing.
                // M2 color-alpha animation gates prop submeshes per animation -
                // e.g. the peasant lumberjack carry model has two wood-bundle
                // submeshes and only one is alpha-1 in any given animation.
                // Opaque batches can't express alpha in the shader, so cull
                // batches whose track evaluates to ~0 for the current sequence.
                // Projected ground-decal quads (flags & 0x4, 6 indices, e.g.
                // Shaman totem base glows) are draped over terrain/WMO surfaces
                // by the M2Renderer companion in world rendering rather than
                // drawn as flat terrain-clipping quads here.
                if (renderPassOverride_ == VK_NULL_HANDLE && isProjectedQuadBatch(batch)) {
                    continue;
                }
                const float batchColorAlpha = glm::clamp(
                    evalBatchColorAlpha(gpuModel.data, batch,
                                        instance.currentSequenceIndex,
                                        animationSampleTime(instance.currentAnimationId,
                                            gpuModel.data.sequences[instance.currentSequenceIndex], instance.animationTime, instance.playReversed),
                                        instance.globalSequenceTime) *
                    evalBatchTextureWeight(gpuModel.data, batch,
                                           instance.currentSequenceIndex,
                                           animationSampleTime(instance.currentAnimationId,
                                               gpuModel.data.sequences[instance.currentSequenceIndex], instance.animationTime, instance.playReversed),
                                           instance.globalSequenceTime),
                    0.0f, 1.0f);
                if (batchColorAlpha <= 0.01f) {
                    continue;
                }
                // Resolve texture for this batch (prefer hair textures for hair geosets).
                VkTexture* texPtr = resolveBatchTexture(instance, gpuModel, batch);
                const uint16_t batchGroup = static_cast<uint16_t>(batch.submeshId / 100);
                auto groupTexIt = instance.groupTextureOverrides.find(batchGroup);
                if (groupTexIt != instance.groupTextureOverrides.end() && groupTexIt->second != nullptr) {
                    texPtr = groupTexIt->second;
                }
                // A two-texture unit multiplies its combo's first and second
                // textures, each with its own UV source and texture animation,
                // as M2Renderer does (Warglaive of Azzinoth's scrolling fel glow:
                // Glave_1H_DualBlade_D_02.m2 unit 3, UV sets 0 and 1, second
                // texture scrolled by texture animation 0 over global sequence 0).
                assert(batch.textureCount <= 2);
                VkTexture* secondTexPtr = nullptr;
                if (batch.textureCount == 2) {
                    texPtr = resolveComboTexture(instance, gpuModel, batch, 0);
                    secondTexPtr = resolveComboTexture(instance, gpuModel, batch, 1);
                }

                // Respect M2 material blend mode for creature/character submeshes.
                uint16_t blendMode = 0;
                uint16_t materialFlags = 0;
                if (batch.materialIndex < gpuModel.data.materials.size()) {
                    blendMode = gpuModel.data.materials[batch.materialIndex].blendMode;
                    materialFlags = gpuModel.data.materials[batch.materialIndex].flags;
                }

                const bool fadingSolid = surfaceFade && blendMode <= 1 && !(materialFlags & (0x08 | 0x10));
                if (pass == -1 && !fadingSolid) continue;
                const bool blended = fadingSolid || blendMode >= 2 ||
                    (materialFlags & 0x10) || renderOpacity * batchColorAlpha < 0.999f;
                if (pass == 0 && blended) continue;
                if (pass == 1 && !blended) continue;

                const bool hairTexture = batchUsesTextureType(gpuModel, batch, 6);
                const bool hairMaterial = characterBatchIsHair(
                    materialDomain, hairTexture,
                    batch.submeshId, blendMode, batch.textureCount);

                // For body/equipment parts with white/fallback texture, use skin (type 1) texture.
                if (texPtr == whiteTexture_.get() && !instance.isSceneModel) {
                    uint32_t texType = 0;
                    if (batch.textureIndex < gpuModel.data.textureLookup.size()) {
                        uint16_t lk = gpuModel.data.textureLookup[batch.textureIndex];
                        if (lk < gpuModel.data.textures.size()) {
                            texType = gpuModel.data.textures[lk].type;
                        }
                    }
                    if (characterBatchUsesSkinFallback(instance.isSceneModel, batch.submeshId, texType)) {
                        for (size_t ti = 0; ti < gpuModel.textureIds.size(); ti++) {
                            VkTexture* candidate = gpuModel.textureIds[ti];
                            auto itO = instance.textureSlotOverrides.find(static_cast<uint16_t>(ti));
                            if (itO != instance.textureSlotOverrides.end() && itO->second != nullptr) {
                                candidate = itO->second;
                            }
                            if (candidate != whiteTexture_.get() && candidate != nullptr) {
                                if (ti < gpuModel.data.textures.size() &&
                                    (gpuModel.data.textures[ti].type == 1 || gpuModel.data.textures[ti].type == 11)) {
                                    texPtr = candidate;
                                    break;
                                }
                            }
                        }
                    }
                }

                // Determine material properties
                bool alphaCutout = false;
                if (texPtr != nullptr && texPtr != whiteTexture_.get()) {
                    auto pit = texturePropsByPtr_.find(texPtr);
                    if (pit != texturePropsByPtr_.end()) {
                        alphaCutout = pit->second.hasAlpha;
                    }
                }
                // Scenes, creatures and attached items follow their M2 material
                // instead of inheriting character-atlas alpha heuristics.
                const bool blendNeedsCutout = characterBatchNeedsCutout(
                    materialDomain, blendMode, alphaCutout, hairMaterial);
                // M2 material flag 0x01 is Unlit; every other material takes the
                // scene light, additive ones included, as in M2Renderer.
                // Glave_1H_DualBlade_D_02's Add glow (flags 0x10) is lit: drawn
                // unlit it was about twice as bright as native.
                const bool unlit = ((materialFlags & 0x01) != 0) || instance.isEffectModel;

                // Hair textures are authored as alpha-cut cards. If they use the
                // translucent pipeline they form a soft shell around the head.
                // M2Blend: 0 Opaque, 1 AlphaKey, 2 Alpha, 3 NoAlphaAdd, 4 Add,
                // 5 Mod, 6 Mod2x, 7 BlendAdd.
                const bool additiveBlend = (blendMode == 3 || blendMode == 4 ||
                                            blendMode == 7);
                const bool modBlend = (blendMode == 5 || blendMode == 6);

                VkPipeline desiredPipeline;
                if (instance.isEffectModel) {
                    // Enchant visuals are glow cards drawn on black. Their materials
                    // declare Mod/alpha blending, which would composite that black
                    // background as an opaque quad - force additive so only the light adds.
                    desiredPipeline = additivePipeline_;
                } else if (additiveBlend) {
                    // Decided before the fade branch below, not after it. An
                    // additive card fades by adding less light - matData.opacity
                    // already scales what it contributes - so a partial alpha is
                    // not a reason to divert it to the translucent pipeline, and
                    // diverting it composites the card's black backing as black.
                    //
                    // The Darnassus wisps are the case: their glow alpha is an
                    // animated pulse, so the diversion tripped on almost every
                    // frame the pulse was not at full, and the cards showed as
                    // black roughly half the time.
                    desiredPipeline = additivePipeline_;
                } else if (modBlend) {
                    // Item reflection layers: Mod2x env-mapped ArmorReflect over
                    // the blade. Drawn additively they wash the item out.
                    desiredPipeline = blendMode == 5 ? modPipeline_ : mod2xPipeline_;
                } else if (renderOpacity * batchColorAlpha < 0.999f) {
                    // Whole-instance fade (ghost form, spawn fade-in): the opaque and
                    // alpha-test pipelines have blending disabled, so the shader's
                    // texColor.a * opacity output is discarded and only hair (via
                    // alpha-to-coverage) ever looked translucent. Route every batch
                    // through the blend pipeline; the per-batch alphaTest UBO flag
                    // still handles cutout materials in the shader.
                    //
                    // Except that a batch which must not write depth still must
                    // not, fading or otherwise. translucentPipeline_ writes
                    // depth so a fading character's own solid parts keep sorting
                    // against each other; alphaPipeline_ is the same blend with
                    // the depth write off. Sending a translucent card down the
                    // writing one puts an invisible occluder in front of
                    // whatever it covers, which is how the glue screens' cloud
                    // and haze cards were punching a rectangle out of the
                    // character standing behind them - the card's own materials
                    // ask for no depth write (0x10) and the scenes animate their
                    // alpha, so almost every frame took this branch.
                    const bool noDepthWrite = (blendMode >= 2) || ((materialFlags & 0x10) != 0);
                    desiredPipeline = noDepthWrite ? alphaPipeline_ : translucentPipeline_;
                } else if (hairMaterial) {
                    desiredPipeline = alphaTestPipeline_;
                } else {
                    // additiveBlend (3/4/6/7) is handled above; only the
                    // non-additive modes reach here. 4/Add is the one that used
                    // to fall through to the alpha pipeline, which composited a
                    // glow card's black backing as an actual black quad - every
                    // material on Wisp.m2 declares it.
                    switch (blendMode) {
                        case 0: desiredPipeline = opaquePipeline_; break;
                        case 1: desiredPipeline = alphaTestPipeline_; break;
                        case 2: desiredPipeline = alphaPipeline_; break;
                        default: desiredPipeline = alphaPipeline_; break;
                    }
                }
                if (fadingSolid) {
                    desiredPipeline = pass == -1 ? cameraDepthPipeline_ : cameraFadePipeline_;
                } else if (surfaceFade) {
                    if (desiredPipeline == alphaPipeline_) desiredPipeline = fadeAlphaPipeline_;
                    else if (desiredPipeline == additivePipeline_) desiredPipeline = fadeAdditivePipeline_;
                    else if (desiredPipeline == modPipeline_) desiredPipeline = fadeModPipeline_;
                    else if (desiredPipeline == mod2xPipeline_) desiredPipeline = fadeMod2xPipeline_;
                    else assert(!"fading instance batch without a fade pipeline");
                }
                if (!(materialFlags & 0x04) && windingPreserved)
                    desiredPipeline = culledPipelines_.at(desiredPipeline);
                if (m2BatchDisablesDepthTest(/*skyMode=*/false, materialFlags)) {
                    auto it = noDepthTestPipelines_.find(desiredPipeline);
                    if (it != noDepthTestPipelines_.end())
                        desiredPipeline = it->second;
                }
                if (desiredPipeline != currentPipeline) {
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, desiredPipeline);
                    currentPipeline = desiredPipeline;
                }

                const float emissiveBoost = 1.0f;
                const glm::vec3 emissiveTint(1.0f, 1.0f, 1.0f);

                // Resolve normal/height map for this texture
                VkTexture* normalMap = flatNormalTexture_.get();
                float batchHeightVariance = 0.0f;
                if (texPtr && texPtr != whiteTexture_.get()) {
                    auto nmIt = normalMapByTexPtr_.find(texPtr);
                    if (nmIt != normalMapByTexPtr_.end()) {
                        normalMap = nmIt->second.normalMap;
                        batchHeightVariance = nmIt->second.heightMapVariance;
                    }
                }

                // POM quality → sample count
                const int pomSamples = pomSamplesFor(pomQuality_);
                const bool useAdvancedMaterials = !previewMainModel;
                const bool usePreviewSimpleShader = previewMainModel;

                // Create per-batch material UBO
                CharMaterialUBO matData{};
                matData.hoverHighlight = renderPassOverride_ == VK_NULL_HANDLE && std::find(highlightedInstances_.begin(), highlightedInstances_.end(), instance.id) != highlightedInstances_.end() ? 1.0f : 0.0f;
                matData.opacity = renderOpacity * batchColorAlpha;
                matData.kitColorR = instance.kitColor.r;
                matData.kitColorG = instance.kitColor.g;
                matData.kitColorB = instance.kitColor.b;
                matData.kitLightR = instance.kitLight.r;
                matData.kitLightG = instance.kitLight.g;
                matData.kitLightB = instance.kitLight.b;
                // The batch's authored colour multiplies its texture, as on
                // world M2s: Al'ar's (Phoenix.mdx) GENERICGLOW64 cards carry
                // dark red and purple (0.47,0,0) .. (1,0,0); drawn white they
                // burned the bird white where the original is orange.
                matData.tintR = matData.tintG = matData.tintB = 1.0f;
                if (batch.colorIndex < gpuModel.data.colorRGB.size()) {
                    const glm::vec3 tint = gpuModel.data.colorRGB[batch.colorIndex];
                    matData.tintR = tint.r; matData.tintG = tint.g; matData.tintB = tint.b;
                }
                matData.interiorLit = instance.interiorLight ? 1 : 0;
                if (instance.interiorLight) {
                    matData.interiorLightR = instance.interiorLight->r;
                    matData.interiorLightG = instance.interiorLight->g;
                    matData.interiorLightB = instance.interiorLight->b;
                }
                {
                    const float sc = std::max(instance.scale, 0.1f);
                    const glm::vec3 mc = instance.position + glm::vec3(0.0f, 0.0f, 1.0f * sc);
                    matData.unitModelCenterX = mc.x;
                    matData.unitModelCenterY = mc.y;
                    matData.unitModelCenterZ = mc.z;
                    matData.unitModelRadius = std::max(gpuModel.data.boundRadius, 1.5f) * sc;
                }
                if (renderPassOverride_ == VK_NULL_HANDLE && instance.floorLight.valid) {
                    DirectionalLightRig rig{};
                    if (instance.floorLight.isInterior) {
                        rig = blendIndoorWithOutdoorRig(
                            instance.floorLight.indoorRig,
                            instance.doodadLighting ? outdoorAmbientBase_ : outdoorUnitAmbient_,
                            outdoorDiffuseBase_,
                            outdoorLightDir_, instance.floorLight.exteriorBlend, !instance.doodadLighting,
                            unitAmbGain_);
                        matData.interiorLit = (instance.floorLight.exteriorBlend < 1.0f) ? 1 : 0;
                    } else {
                        const float diffScale = instance.floorLight.terrainShadowed
                            ? 0.5f
                            : (instance.doodadLighting ? 1.0f : 2.5f);
                        rig = {
                            .ambient = instance.doodadLighting ? outdoorAmbientBase_ : outdoorUnitAmbient_,
                            .diffuse = outdoorDiffuseBase_ * diffScale,
                            .dir = outdoorLightDir_,
                        };
                        matData.interiorLit = 0;
                    }
                    matData.unitHasCustomLight = 1;
                    matData.interiorLightR = rig.ambient.r;
                    matData.interiorLightG = rig.ambient.g;
                    matData.interiorLightB = rig.ambient.b;
                    matData.unitDiffuseR = rig.diffuse.r;
                    matData.unitDiffuseG = rig.diffuse.g;
                    matData.unitDiffuseB = rig.diffuse.b;
                    matData.unitLightDirX = rig.dir.x;
                    matData.unitLightDirY = rig.dir.y;
                    matData.unitLightDirZ = rig.dir.z;
                }
                matData.alphaTest = blendNeedsCutout ? 1 : 0;
                matData.colorKeyBlack = 0;
                matData.unlit = unlit ? 1 : 0;
                matData.emissiveBoost = emissiveBoost;
                matData.emissiveTintR = emissiveTint.r;
                matData.emissiveTintG = emissiveTint.g;
                matData.emissiveTintB = emissiveTint.b;
                matData.specularIntensity = 0.5f;
                matData.enableNormalMap = (useAdvancedMaterials && normalMappingEnabled_) ? 1 : 0;
                // Character textures are layered/mirrored atlases, not coherent
                // height fields. Parallax offsets cross face seams and reveal
                // underlying armor through tabards, so keep POM out of the
                // character path even when it is enabled for the world.
                matData.enablePOM = 0;
                matData.pomScale = 0.06f;
                matData.pomMaxSamples = pomSamples;
                matData.heightMapVariance = useAdvancedMaterials ? batchHeightVariance : 0.0f;
                matData.normalMapStrength = normalMapStrength_;
                matData.hairMaterial = hairMaterial ? 1 : 0;
                matData.blendMode = effectiveCharacterShaderBlendMode(blendMode, instance.isEffectModel);
                matData.textureCount = batch.textureCount == 2 ? 2 : 1;
                {
                    const auto& md = gpuModel.data;
                    auto coordSet = [&](uint32_t combo) -> int32_t {
                        if (md.textureCoordLookup.empty()) return 0;
                        const uint32_t pos = static_cast<uint32_t>(batch.textureUnit) + combo;
                        assert(pos < md.textureCoordLookup.size());
                        return md.textureCoordLookup[pos];
                    };
                    // Translation only, as M2Renderer: rotation and scale
                    // tracks of texture animations are not applied.
                    auto uvOffset = [&](uint32_t combo) -> glm::vec2 {
                        if (batch.textureAnimIndex == 0xFFFF || md.textureTransforms.empty())
                            return glm::vec2(0.0f);
                        const uint32_t pos = static_cast<uint32_t>(batch.textureAnimIndex) + combo;
                        if (pos >= md.textureTransformLookup.size()) return glm::vec2(0.0f);
                        const uint16_t index = md.textureTransformLookup[pos];
                        if (index == 0xFFFF) return glm::vec2(0.0f);
                        assert(index < md.textureTransforms.size());
                        const int seq = instance.currentSequenceIndex;
                        const float t = seq >= 0
                            ? animationSampleTime(instance.currentAnimationId,
                                                  md.sequences[seq], instance.animationTime, instance.playReversed)
                            : 0.0f;
                        const glm::vec3 tr = m2_track::sampleVec3(md.textureTransforms[index].translation,
                            seq, t, instance.globalSequenceTime, md.globalSequenceDurations,
                            glm::vec3(0.0f));
                        return glm::vec2(tr.x, tr.y);
                    };
                    // Stage modes: the model's combiner combos at the batch's
                    // shader id (global flag 0x08: every TBC item with a
                    // two-texture unit). Without combos both stages modulate;
                    // the original rule for those models is not established.
                    if (!md.textureCombinerCombos.empty()) {
                        assert(!(batch.shader & 0x8000));
                        const auto comb = m2ResolveStageCombiners(
                            md.version, md.textureCombinerCombos,
                            batch.shader, static_cast<uint16_t>(matData.textureCount));
                        matData.combiner0 = comb.stage0;
                        matData.combiner1 = comb.stage1;
                    } else {
                        matData.combiner0 = 1;
                        matData.combiner1 = 1;
                    }
                    matData.texCoordSet = coordSet(0);
                    const glm::vec2 off0 = uvOffset(0);
                    matData.uvOffsetX = off0.x;
                    matData.uvOffsetY = off0.y;
                    if (matData.textureCount == 2) {
                        matData.texCoordSet2 = coordSet(1);
                        const glm::vec2 off1 = uvOffset(1);
                        matData.uvOffset2X = off1.x;
                        matData.uvOffset2Y = off1.y;
                    }
                }

                // The base humanoid mesh samples a mirrored character atlas,
                // with the face sitting directly beside a UV seam. Parallax
                // displacement moves each mirrored half in opposite screen
                // directions, producing crossed eyes and a center-squashed
                // mouth at oblique angles. Keep normal lighting, but never
                // displace UVs on group 0 body/head surfaces - nor on the
                // no-cloak panel, which is a patch of the same torso.
                if (batchGroup == 0 || batch.submeshId == core::kGeosetNoCape) {
                    normalMap = flatNormalTexture_.get();
                    matData.specularIntensity = 0.20f;
                    matData.enableNormalMap = 0;
                    matData.enablePOM = 0;
                    matData.heightMapVariance = 0.0f;
                }

                // Tabards are a thin cloth layer over the torso. Reusing the
                // body composite's generated height/normal response makes the
                // armor underneath appear embossed and reflective through the
                // cloth as the camera moves. Keep the diffuse tabard artwork,
                // but give group 12 a flat, low-specular cloth material.
                if (batchGroup == 12) {
                    normalMap = flatNormalTexture_.get();
                    matData.specularIntensity = 0.08f;
                    matData.enableNormalMap = 0;
                    matData.enablePOM = 0;
                    matData.heightMapVariance = 0.0f;
                }
                if (usePreviewSimpleShader) {
                    matData.enableNormalMap = 0;
                    matData.enablePOM = kPreviewSimpleTextureMode;
                    matData.heightMapVariance = 0.0f;
                }

                // WOWEE_SCENE_DIAG=1 dumps what each backdrop batch is actually told to
                // draw - texture, blend mode, shader path - once per scene model.
                static int sceneDiagLines = 0;
                if (instance.isSceneModel && sceneDiagEnabled() && sceneDiagLines++ < 40) {
                    std::string texName = "<white>";
                    if (batch.textureIndex < gpuModel.data.textureLookup.size()) {
                        uint16_t lk = gpuModel.data.textureLookup[batch.textureIndex];
                        if (lk < gpuModel.data.textures.size())
                            texName = gpuModel.data.textures[lk].filename;
                    }
                    // Warning level: the diagnostic is opt-in already, and the file log
                    // filters info out by default.
                    core::Logger::getInstance().warning(
                        "SCENE DIAG batch submesh=", batch.submeshId,
                        " blend=", blendMode, " matFlags=0x", std::hex, materialFlags, std::dec,
                        " alphaTest=", matData.alphaTest,
                        " unlit=", matData.unlit,
                        " simplePath=", (matData.enablePOM == kPreviewSimpleTextureMode ? 1 : 0),
                        " whiteFallback=", (texPtr == whiteTexture_.get() ? 1 : 0),
                        " tex=", texName);
                }

                // Sub-allocate material UBO from ring buffer
                uint32_t matOffset = materialRingOffset_[frameSlot];
                if (matOffset + uboStride > ringCapacityBytes) continue; // ring exhausted
                memcpy(static_cast<char*>(materialRingMapped_[frameSlot]) + matOffset, &matData, sizeof(CharMaterialUBO));
                materialRingOffset_[frameSlot] = matOffset + uboStride;

                VkTexture* bindTex = (texPtr && texPtr->isValid()) ? texPtr : whiteTexture_.get();
                VkDescriptorSet materialSet = getMaterialDescriptorSet(bindTex, normalMap, secondTexPtr);
                if (!materialSet) continue;

                // Bind material descriptor set (set 1)
                const uint32_t dynamicOffset = matOffset;
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                        pipelineLayout_, 1, 1, &materialSet, 1, &dynamicOffset);

                // Per-batch depth bias: pull higher materialLayer shells and
                // non-depth-writing blended layers (e.g. ground-hugging slime
                // corpse puddles) slightly toward the camera to prevent
                // coplanar Z-fighting against the floor or base mesh.
                const CharacterDepthBias depthBias = computeCharacterDepthBias(
                    surfaceFade, batch.materialLayer, blendMode, materialFlags);
                vkCmdSetDepthBias(cmd, depthBias.constantFactor, 0.0f, depthBias.slopeFactor);

                vkCmdDrawIndexed(cmd, batch.indexCount, 1, batch.indexStart, 0, 0);
            }
        } else {
            if (pass == -1 || (pass == 1) != (renderOpacity < 0.999f)) continue;
            // Draw entire model with first texture
            VkTexture* texPtr = !gpuModel.textureIds.empty() ? gpuModel.textureIds[0] : whiteTexture_.get();
            if (!texPtr || !texPtr->isValid()) texPtr = whiteTexture_.get();

            // POM quality → sample count
            const int pomSamples2 = pomSamplesFor(pomQuality_);

            // Whole-model fallback inherits whatever pipeline was bound last;
            // pick it explicitly so instance fades blend here too.
            VkPipeline fallbackPipeline = (renderOpacity < 0.999f)
                ? translucentPipeline_ : opaquePipeline_;
            if (fallbackPipeline != currentPipeline) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fallbackPipeline);
                currentPipeline = fallbackPipeline;
            }

            CharMaterialUBO matData{};
            matData.tintR = matData.tintG = matData.tintB = 1.0f;
            matData.hoverHighlight = renderPassOverride_ == VK_NULL_HANDLE && std::find(highlightedInstances_.begin(), highlightedInstances_.end(), instance.id) != highlightedInstances_.end() ? 1.0f : 0.0f;
            matData.opacity = renderOpacity;
            matData.kitColorR = instance.kitColor.r;
            matData.kitColorG = instance.kitColor.g;
            matData.kitColorB = instance.kitColor.b;
            matData.kitLightR = instance.kitLight.r;
            matData.kitLightG = instance.kitLight.g;
            matData.kitLightB = instance.kitLight.b;
            matData.interiorLit = instance.interiorLight ? 1 : 0;
            if (instance.interiorLight) {
                matData.interiorLightR = instance.interiorLight->r;
                matData.interiorLightG = instance.interiorLight->g;
                matData.interiorLightB = instance.interiorLight->b;
            }
            {
                const float sc = std::max(instance.scale, 0.1f);
                const glm::vec3 mc = instance.position + glm::vec3(0.0f, 0.0f, 1.0f * sc);
                matData.unitModelCenterX = mc.x;
                matData.unitModelCenterY = mc.y;
                matData.unitModelCenterZ = mc.z;
                matData.unitModelRadius = std::max(gpuModel.data.boundRadius, 1.5f) * sc;
            }
            if (renderPassOverride_ == VK_NULL_HANDLE && instance.floorLight.valid) {
                DirectionalLightRig rig{};
                if (instance.floorLight.isInterior) {
                    rig = blendIndoorWithOutdoorRig(
                        instance.floorLight.indoorRig,
                        instance.doodadLighting ? outdoorAmbientBase_ : outdoorUnitAmbient_,
                        outdoorDiffuseBase_,
                        outdoorLightDir_, instance.floorLight.exteriorBlend, !instance.doodadLighting,
                        unitAmbGain_);
                    matData.interiorLit = (instance.floorLight.exteriorBlend < 1.0f) ? 1 : 0;
                } else {
                    const float diffScale = instance.floorLight.terrainShadowed
                        ? 0.5f
                        : (instance.doodadLighting ? 1.0f : 2.5f);
                    rig = {
                        .ambient = instance.doodadLighting ? outdoorAmbientBase_ : outdoorUnitAmbient_,
                        .diffuse = outdoorDiffuseBase_ * diffScale,
                        .dir = outdoorLightDir_,
                    };
                    matData.interiorLit = 0;
                }
                matData.unitHasCustomLight = 1;
                matData.interiorLightR = rig.ambient.r;
                matData.interiorLightG = rig.ambient.g;
                matData.interiorLightB = rig.ambient.b;
                matData.unitDiffuseR = rig.diffuse.r;
                matData.unitDiffuseG = rig.diffuse.g;
                matData.unitDiffuseB = rig.diffuse.b;
                matData.unitLightDirX = rig.dir.x;
                matData.unitLightDirY = rig.dir.y;
                matData.unitLightDirZ = rig.dir.z;
            }
            matData.alphaTest = 0;
            matData.combiner0 = 1;  // Mod: texture alpha, as before stage modes
            matData.colorKeyBlack = 0;
            matData.unlit = 0;
            matData.emissiveBoost = 1.0f;
            matData.emissiveTintR = 1.0f;
            matData.emissiveTintG = 1.0f;
            matData.emissiveTintB = 1.0f;
            matData.specularIntensity = 0.5f;
            const bool previewMainModel = renderPassOverride_ != VK_NULL_HANDLE &&
                                          !instance.hasOverrideModelMatrix;
            const bool useAdvancedMaterials = !previewMainModel;
            const bool usePreviewSimpleShader = previewMainModel;
            matData.enableNormalMap = (useAdvancedMaterials && normalMappingEnabled_) ? 1 : 0;
            matData.enablePOM = (useAdvancedMaterials && pomEnabled_) ? 1 : 0;
            matData.pomScale = 0.06f;
            matData.pomMaxSamples = pomSamples2;
            matData.heightMapVariance = 0.0f;
            matData.normalMapStrength = normalMapStrength_;
            matData.hairMaterial = 0;
            if (usePreviewSimpleShader) {
                matData.enableNormalMap = 0;
                matData.enablePOM = kPreviewSimpleTextureMode;
            }

            // Sub-allocate material UBO from ring buffer
            uint32_t matOffset2 = materialRingOffset_[frameSlot];
            if (matOffset2 + uboStride > ringCapacityBytes) continue; // ring exhausted
            memcpy(static_cast<char*>(materialRingMapped_[frameSlot]) + matOffset2, &matData, sizeof(CharMaterialUBO));
            materialRingOffset_[frameSlot] = matOffset2 + uboStride;

            VkDescriptorSet materialSet = getMaterialDescriptorSet(texPtr, flatNormalTexture_.get(), nullptr);
            if (!materialSet) continue;

            const uint32_t dynamicOffset = matOffset2;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    pipelineLayout_, 1, 1, &materialSet, 1, &dynamicOffset);

            vkCmdDrawIndexed(cmd, gpuModel.indexCount, 1, 0, 0, 0);
        }
    }
}

bool CharacterRenderer::initializeShadow(VkRenderPass shadowRenderPass) {
    if (!vkCtx_ || shadowRenderPass == VK_NULL_HANDLE) return false;
    VkDevice device = vkCtx_->getDevice();

    // ShadowCharParams UBO (matches character_shadow.frag.glsl set=1 binding=1)
    struct ShadowCharParams {
        int32_t alphaTest = 0;
        int32_t colorKeyBlack = 0;
    };

    // The same set the other three shadow passes bind - a sampler and a small
    // uniform buffer - with this pass's own params behind binding 1.
    if (!createShadowParamsSet(device, vkCtx_->getAllocator(), sizeof(ShadowCharParams),
                               whiteTexture_->getImageView(), whiteTexture_->getSampler(),
                               "CharacterRenderer", shadowParams_)) {
        return false;
    }

    // Alpha testing on, once, because it never varies here.
    //
    // The buffer is zero-filled at creation and was then never written, so the
    // flag read 0 and every caster stamped its bounding rectangle into the
    // shadow map - hair, capes and cloaks cast solid slabs instead of their own
    // outline. With it on, an opaque batch is bound to the white fallback whose
    // alpha is 1 and passes the cutoff untouched, while an alpha-keyed batch is
    // bound to its own texture below and cuts properly.
    {
        VmaAllocationInfo paramsInfo{};
        vmaGetAllocationInfo(vkCtx_->getAllocator(), shadowParams_.alloc, &paramsInfo);
        if (paramsInfo.pMappedData) {
            ShadowCharParams p{};
            p.alphaTest = 1;
            p.colorKeyBlack = 0;
            std::memcpy(paramsInfo.pMappedData, &p, sizeof(p));
        }
    }

    // One texture-set pool per frame in flight, reset at the top of each
    // frame's shadow pass.
    {
        VkDescriptorPoolSize texPoolSizes[2]{};
        texPoolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        texPoolSizes[0].descriptorCount = 256;
        texPoolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        texPoolSizes[1].descriptorCount = 256;
        VkDescriptorPoolCreateInfo texPoolCI{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        texPoolCI.maxSets = 256;
        texPoolCI.poolSizeCount = 2;
        texPoolCI.pPoolSizes = texPoolSizes;
        for (uint32_t f = 0; f < kShadowTexPoolFrames; ++f) {
            if (vkCreateDescriptorPool(device, &texPoolCI, nullptr, &shadowTexPool_[f]) != VK_SUCCESS) {
                LOG_ERROR("CharacterRenderer: failed to create shadow texture pool ", f);
                return false;
            }
        }
    }

    // Pipeline layout: set 0 = shadowParams_.layout, set 1 = boneSetLayout_
    //
    // There used to be a third, perFrameLayout_, sitting at set 0 as a dummy
    // that nothing ever bound, which pushed the params to set 1 and the bones to
    // set 2. That made this the odd one out of the four passes sharing the
    // shadow render pass: terrain, WMO and M2 all bind their params at set 0
    // under a layout of their own. Binding set 1 while set 0 still carried
    // another pass's incompatible layout left the params disturbed rather than
    // bound, and the fragment shader read its alpha-test flags from nothing -
    // thousands of times a session, which GPU-assisted validation reports as
    // indexing a descriptor array of length zero. A set that is never bound has
    // no business being in the layout.
    // Push constant: 128 bytes (lightSpaceMatrix + model), VERTEX stage
    VkDescriptorSetLayout setLayouts[] = {shadowParams_.layout, boneSetLayout_};
    VkPushConstantRange pc{};
    pc.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pc.offset = 0;
    pc.size = sizeof(ShadowPush);  // one combined matrix and the pass flags
    VkPipelineLayoutCreateInfo plCI{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plCI.setLayoutCount = 2;
    plCI.pSetLayouts = setLayouts;
    plCI.pushConstantRangeCount = 1;
    plCI.pPushConstantRanges = &pc;
    if (vkCreatePipelineLayout(device, &plCI, nullptr, &shadowPipelineLayout_) != VK_SUCCESS) {
        LOG_ERROR("CharacterRenderer: failed to create shadow pipeline layout");
        return false;
    }

    // Load character shadow shaders
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/character_shadow.vert.spv")) {
        LOG_ERROR("CharacterRenderer: failed to load character_shadow.vert.spv");
        return false;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/character_shadow.frag.spv")) {
        LOG_ERROR("CharacterRenderer: failed to load character_shadow.frag.spv");
        vertShader.destroy();
        return false;
    }

    // Character vertex format (CharVertexGPU): stride = 64 bytes
    // loc 0: vec3 aPos          (R32G32B32_SFLOAT, offset 0)
    // loc 1: vec4 aBoneWeights  (R8G8B8A8_UNORM,   offset 12)
    // loc 2: uvec4 aBoneIndices (R8G8B8A8_UINT,    offset 16)
    // loc 3: vec2 aTexCoord     (R32G32_SFLOAT,    offset 32)
    VkVertexInputBindingDescription vertBind{};
    vertBind.binding = 0;
    vertBind.stride = static_cast<uint32_t>(sizeof(CharVertexGPU));
    vertBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    std::vector<VkVertexInputAttributeDescription> vertAttrs = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, position))},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM,   .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, boneWeights))},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UINT,    .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, boneIndices))},
        {.location = 3, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,    .offset = static_cast<uint32_t>(offsetof(CharVertexGPU, texCoords))},
    };

    shadowPipeline_ = buildShadowPipeline(
        device, vkCtx_->getPipelineCache(),
        vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
        fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT),
        vertBind, vertAttrs, shadowPipelineLayout_, shadowRenderPass,
        vkCtx_->useDynamicRendering());

    vertShader.destroy();
    fragShader.destroy();

    if (!shadowPipeline_) {
        LOG_ERROR("CharacterRenderer: failed to create shadow pipeline");
        return false;
    }
    LOG_INFO("CharacterRenderer shadow pipeline initialized");
    return true;
}

void CharacterRenderer::renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                                     const glm::vec3& shadowCenter, float shadowRadius) {
    if (!shadowPipeline_ || !shadowParams_.set) return;
    if (instances.empty() || models.empty()) return;
    if (boneDescPool_ == VK_NULL_HANDLE || boneSetLayout_ == VK_NULL_HANDLE) return;

    uint32_t frameIndex = vkCtx_->getCurrentFrame();
    if (frameIndex >= 2) return;
    VkDevice device = vkCtx_->getDevice();

    // This frame slot's fence was waited on in beginFrame, so last time's sets
    // are finished with and the pool can be handed back whole.
    if (frameIndex < kShadowTexPoolFrames && shadowTexPool_[frameIndex]) {
        vkResetDescriptorPool(device, shadowTexPool_[frameIndex], 0);
    }
    shadowTexSetCache_.clear();

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline_);

    const float shadowRadiusSq = shadowRadius * shadowRadius;
    // Which set is bound at 0 right now, so a run of opaque batches does not
    // rebind the same fallback for each one.
    VkDescriptorSet currentTexSet = VK_NULL_HANDLE;
    for (auto& pair : instances) {
        auto& inst = pair.second;
        if (!inst.visible || inst.replaced || inst.roomHidden) continue;
        if (inst.hideBody && !inst.hasOverrideModelMatrix) continue;
        if (effectiveUnitOpacity(inst.opacity, inst.cameraOpacity, inst.kitOpacity) <= 0.01f) continue;

        // Distance cull against shadow frustum
        glm::vec3 diff = inst.position - shadowCenter;
        if (glm::dot(diff, diff) > shadowRadiusSq) continue;

        if (!inst.cachedModel) continue;
        const M2ModelGPU& gpuModel = *inst.cachedModel;
        if (!gpuModel.vertexBuffer) continue;

        glm::mat4 modelMat = inst.hasOverrideModelMatrix
            ? inst.overrideModelMatrix
            : getModelMatrix(inst);

        // Ensure bone SSBO is allocated and upload bone matrices
        int numBones = std::min(static_cast<int>(inst.boneMatrices.size()), MAX_BONES);
        if (numBones > 0) {
            if (!inst.boneBuffer[frameIndex]) {
                VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bci.size = MAX_BONES * sizeof(glm::mat4);
                bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                VmaAllocationCreateInfo aci{};
                aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
                aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
                VmaAllocationInfo ai{};
                if (vmaCreateBuffer(vkCtx_->getAllocator(), &bci, &aci,
                    &inst.boneBuffer[frameIndex], &inst.boneAlloc[frameIndex], &ai) != VK_SUCCESS) {
                    inst.boneBuffer[frameIndex] = VK_NULL_HANDLE;
                    inst.boneAlloc[frameIndex] = VK_NULL_HANDLE;
                    inst.boneMapped[frameIndex] = nullptr;
                    continue;
                }
                inst.boneMapped[frameIndex] = ai.pMappedData;

                // Initialize all bone slots to identity so out-of-range indices
                // produce correct (neutral) transforms instead of GPU garbage
                if (inst.boneMapped[frameIndex]) {
                    auto* dst = static_cast<glm::mat4*>(inst.boneMapped[frameIndex]);
                    for (int j = 0; j < MAX_BONES; j++) dst[j] = glm::mat4(1.0f);
                }

                VkDescriptorSetAllocateInfo dsAI{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                dsAI.descriptorPool = boneDescPool_;
                dsAI.descriptorSetCount = 1;
                dsAI.pSetLayouts = &boneSetLayout_;
                VkResult dsRes = vkAllocateDescriptorSets(device, &dsAI, &inst.boneSet[frameIndex]);
                if (dsRes != VK_SUCCESS) {
                    LOG_ERROR("CharacterRenderer[shadow]: bone descriptor allocation failed (instance=",
                              inst.id, ", frame=", frameIndex, ", vk=", static_cast<int>(dsRes), ")");
                    if (inst.boneBuffer[frameIndex]) {
                        vmaDestroyBuffer(vkCtx_->getAllocator(),
                                         inst.boneBuffer[frameIndex], inst.boneAlloc[frameIndex]);
                        inst.boneBuffer[frameIndex] = VK_NULL_HANDLE;
                        inst.boneAlloc[frameIndex] = VK_NULL_HANDLE;
                        inst.boneMapped[frameIndex] = nullptr;
                    }
                }

                if (inst.boneSet[frameIndex]) {
                    VkDescriptorBufferInfo bInfo{};
                    bInfo.buffer = inst.boneBuffer[frameIndex];
                    bInfo.offset = 0;
                    bInfo.range = bci.size;
                    VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    w.dstSet = inst.boneSet[frameIndex];
                    w.dstBinding = 0;
                    w.descriptorCount = 1;
                    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    w.pBufferInfo = &bInfo;
                    vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
                }
            }
            if (inst.boneMapped[frameIndex]) {
                memcpy(inst.boneMapped[frameIndex], inst.boneMatrices.data(),
                       numBones * sizeof(glm::mat4));
            }
        }

        if (!inst.boneSet[frameIndex]) continue;

        // Params at set 1 and bones at set 2, together, per instance.
        //
        // Binding set 1 once before the loop was not enough. This pass runs
        // after the M2 shadow pass, which binds its own set at set 0 under a
        // different pipeline layout, and a descriptor set bound while a lower
        // set carries an incompatible layout is disturbed rather than kept. The
        // fragment shader then read set 1 binding 1 - its alpha-test flags -
        // from a set the GPU no longer considered bound, which GPU-assisted
        // validation reports as indexing a descriptor array of length zero,
        // thousands of times a session.
        VkDescriptorSet sets[2] = {shadowParams_.set, inst.boneSet[frameIndex]};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_,
            0, 2, sets, 0, nullptr);
        currentTexSet = shadowParams_.set;

        ShadowPush push{.lightSpaceModel = lightSpaceMatrix * modelMat};
        vkCmdPushConstants(cmd, shadowPipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT,
                           0, sizeof(ShadowPush), &push);

        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &gpuModel.vertexBuffer, &offset);
        vkCmdBindIndexBuffer(cmd, gpuModel.indexBuffer, 0, VK_INDEX_TYPE_UINT16);

        bool applyGeosetFilter = !inst.activeGeosets.empty();
        for (const auto& batch : gpuModel.data.batches) {
            uint16_t blendMode = 0;
            if (batch.materialIndex < gpuModel.data.materials.size()) {
                blendMode = gpuModel.data.materials[batch.materialIndex].blendMode;
            }
            if (blendMode >= 2) continue; // skip transparent
            if (applyGeosetFilter &&
                inst.activeGeosets.find(batch.submeshId) == inst.activeGeosets.end()) continue;
            if (!applyGeosetFilter) {
                uint16_t grp = batch.submeshId / 100;
                if (grp == 17 || grp == 18) continue;
            }

            // An alpha-keyed batch casts the shape of its texture; everything
            // else keeps the white fallback and casts solid. Only the set at
            // binding 0 changes, so the bones stay bound from above.
            VkDescriptorSet texSet = shadowParams_.set;
            if (blendMode == 1) {
                VkTexture* tex = resolveBatchTexture(inst, gpuModel, batch);
                if (tex && tex != whiteTexture_.get()) {
                    texSet = shadowTexDescSet(tex, frameIndex);
                }
            }
            if (texSet != currentTexSet) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_,
                                        0, 1, &texSet, 0, nullptr);
                currentTexSet = texSet;
            }

            vkCmdDrawIndexed(cmd, batch.indexCount, 1, batch.indexStart, 0, 0);
        }
    }
}

VkDescriptorSet CharacterRenderer::shadowTexDescSet(VkTexture* tex, uint32_t frameIndex) {
    // Valid, not merely non-null, for the reason in getMaterialDescriptorSet:
    // a texture whose upload or view creation failed writes a null view and
    // sampler into a live descriptor. The alpha-tested shadow pass samples it,
    // which is undefined behaviour and reaches NVIDIA as a lost device.
    //
    // Also worth the check for the cache below, which is keyed on the view: a
    // null one would key every failed texture to the same set.
    if (!tex || !tex->isValid()) return shadowParams_.set;
    if (frameIndex >= kShadowTexPoolFrames) return shadowParams_.set;
    VkDescriptorPool pool = shadowTexPool_[frameIndex];
    if (!pool) return shadowParams_.set;

    VkImageView view = tex->getImageView();
    if (auto it = shadowTexSetCache_.find(view); it != shadowTexSetCache_.end()) return it->second;

    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &shadowParams_.layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &set) != VK_SUCCESS) {
        // Out of sets for this frame: the white fallback casts a full shadow,
        // which is the old behaviour rather than a hole.
        return shadowParams_.set;
    }

    VkDescriptorImageInfo imgInfo{};
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imgInfo.imageView = view;
    imgInfo.sampler = tex->getSampler();
    VkDescriptorBufferInfo bufInfo{};
    bufInfo.buffer = shadowParams_.ubo;
    bufInfo.offset = 0;
    bufInfo.range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &imgInfo;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].pBufferInfo = &bufInfo;
    vkUpdateDescriptorSets(vkCtx_->getDevice(), 2, writes, 0, nullptr);

    shadowTexSetCache_[view] = set;
    return set;
}

VkTexture* CharacterRenderer::resolveBatchTexture(const CharacterInstance& inst,
                                                 const M2ModelGPU& gm,
                                                 const pipeline::M2Batch& b) const {
            // A skin batch can reference multiple textures (b.textureCount) starting at b.textureIndex.
            // We currently bind only a single texture, so pick the most appropriate one.
            if (b.textureIndex == 0xFFFF) return whiteTexture_.get();
            if (gm.data.textureLookup.empty() || gm.textureIds.empty()) return whiteTexture_.get();

            uint32_t comboCount = b.textureCount ? static_cast<uint32_t>(b.textureCount) : 1u;
            comboCount = std::min<uint32_t>(comboCount, 8u);

            struct Candidate { VkTexture* tex; uint32_t type; };
            Candidate first{.tex = whiteTexture_.get(), .type = 0};
            bool hasFirst = false;
            Candidate firstNonWhite{.tex = whiteTexture_.get(), .type = 0};
            bool hasFirstNonWhite = false;

            for (uint32_t i = 0; i < comboCount; i++) {
                uint32_t lookupPos = static_cast<uint32_t>(b.textureIndex) + i;
                if (lookupPos >= gm.data.textureLookup.size()) break;
                uint16_t texSlot = gm.data.textureLookup[lookupPos];
                if (texSlot >= gm.textureIds.size()) continue;

                VkTexture* texPtr = resolveComboTexture(inst, gm, b, i);
                uint32_t texType = (texSlot < gm.data.textures.size()) ? gm.data.textures[texSlot].type : 0;

                if (!hasFirst) {
                    first = {.tex = texPtr, .type = texType};
                    hasFirst = true;
                }

                if (texPtr == nullptr || texPtr == whiteTexture_.get()) continue;

                // Prefer the hair texture slot (type 6) whenever present in the combo.
                if (texType == 6) {
                    return texPtr;
                }

                if (!hasFirstNonWhite) {
                    firstNonWhite = {.tex = texPtr, .type = texType};
                    hasFirstNonWhite = true;
                }
            }

            if (hasFirstNonWhite) return firstNonWhite.tex;
            if (hasFirst && first.tex != nullptr) return first.tex;
            return whiteTexture_.get();
}

VkTexture* CharacterRenderer::resolveComboTexture(const CharacterInstance& inst,
                                                 const M2ModelGPU& gm,
                                                 const pipeline::M2Batch& b,
                                                 uint32_t comboIndex) const {
    assert(b.textureIndex != 0xFFFF);
    const uint32_t lookupPos = static_cast<uint32_t>(b.textureIndex) + comboIndex;
    assert(lookupPos < gm.data.textureLookup.size());
    const uint16_t texSlot = gm.data.textureLookup[lookupPos];
    if (texSlot >= gm.textureIds.size()) return whiteTexture_.get();
    VkTexture* texPtr = gm.textureIds[texSlot];
    const uint32_t texType = (texSlot < gm.data.textures.size()) ? gm.data.textures[texSlot].type : 0;
    auto itO = inst.textureSlotOverrides.find(texSlot);
    if (itO != inst.textureSlotOverrides.end() && itO->second != nullptr &&
        characterTextureSlotOverrideApplies(texType, b.submeshId)) {
        texPtr = itO->second;
    }
    return texPtr;
}

glm::mat4 CharacterRenderer::getModelMatrix(const CharacterInstance& instance) const {
    glm::mat4 model = glm::mat4(1.0f);

    // Apply transformations: T * R * S
    model = glm::translate(model, instance.position);

    // Apply rotation (euler angles, Z-up)
    // Convention: yaw around Z, pitch around X, roll around Y.
    model = glm::rotate(model, instance.rotation.z, glm::vec3(0.0f, 0.0f, 1.0f));  // Yaw
    model = glm::rotate(model, instance.rotation.x, glm::vec3(1.0f, 0.0f, 0.0f));  // Pitch
    model = glm::rotate(model, instance.rotation.y, glm::vec3(0.0f, 1.0f, 0.0f));  // Roll

    model = glm::scale(model, glm::vec3(instance.scale));

    return model;
}

void CharacterRenderer::setInstancePosition(uint32_t instanceId, const glm::vec3& position) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.position = position;
        it->second.moveStart = position;
        it->second.moveEnd = position;
        it->second.moveElapsed = 0.0f;
        it->second.moveDuration = 0.0f;
        it->second.isMoving = false;
    }
}

void CharacterRenderer::setInstanceRotation(uint32_t instanceId, const glm::vec3& rotation) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.rotation = rotation;
    }
}

void CharacterRenderer::setInstanceTorsoYaw(uint32_t instanceId, float deltaYawRad) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.torsoYawOverrideRad = deltaYawRad;
    }
}

void CharacterRenderer::setInstanceHeadYaw(uint32_t instanceId, float deltaYawRad) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.headYawOverrideRad = deltaYawRad;
    }
}

float CharacterRenderer::getInstanceTorsoYaw(uint32_t instanceId) const {
    auto it = instances.find(instanceId);
    return it != instances.end() ? it->second.torsoYawOverrideRad : 0.0f;
}

float CharacterRenderer::getInstanceHeadYaw(uint32_t instanceId) const {
    auto it = instances.find(instanceId);
    return it != instances.end() ? it->second.headYawOverrideRad : 0.0f;
}

bool CharacterRenderer::hasInstanceKeyBone(uint32_t instanceId, int32_t keyBoneId) const {
    const auto* model = getInstanceModelData(instanceId);
    if (!model || keyBoneId < 0) return false;
    return std::any_of(model->bones.begin(), model->bones.end(),
                       [keyBoneId](const auto& b) { return b.keyBoneId == keyBoneId; });
}

void CharacterRenderer::moveInstanceTo(uint32_t instanceId, const glm::vec3& destination, float durationSeconds,
                                       bool updateAnimation) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;

    auto& inst = it->second;

    // Don't move dead instances (corpses shouldn't slide around)
    if (inst.isDead) return;

    auto pickMoveAnim = [&](bool preferRun) -> uint32_t {
        // Choose movement anim from estimated speed; fall back if missing.
        if (preferRun) {
            if (hasAnimation(instanceId, 5)) return 5; // Run
            if (hasAnimation(instanceId, 4)) return 4; // Walk
        } else {
            if (hasAnimation(instanceId, 4)) return 4; // Walk
            if (hasAnimation(instanceId, 5)) return 5; // Run
        }
        return 0;
    };

    float pdx = destination.x - inst.position.x;
    float pdy = destination.y - inst.position.y;
    float planarDistSq = pdx * pdx + pdy * pdy;
    bool synthesizedDuration = false;
    if (durationSeconds <= 0.0f) {
        if (planarDistSq < 1e-4f) {
            // Stop at current location.
            inst.position = destination;
            inst.isMoving = false;
            if (updateAnimation && (inst.currentAnimationId == anim::WALK || inst.currentAnimationId == anim::RUN)) {
                playAnimation(instanceId, anim::STAND, true);
            }
            return;
        }
        // Some cores send movement-only deltas without spline duration.
        // Synthesize a tiny duration so movement anim/rotation still updates.
        durationSeconds = std::clamp(std::sqrt(planarDistSq) / 7.0f, 0.05f, 0.20f);
        synthesizedDuration = true;
    }

    inst.moveStart = inst.position;
    inst.moveEnd = destination;
    inst.moveDuration = durationSeconds;
    inst.moveElapsed = 0.0f;
    inst.isMoving = true;

    // Face toward destination (yaw around Z axis since Z is up)
    glm::vec3 dir = destination - inst.position;
    if (dir.x * dir.x + dir.y * dir.y > 1e-6f) {
        float angle = std::atan2(dir.y, dir.x);
        inst.rotation.z = angle;
    }

    // Play movement animation while moving.
    // Prefer run only when speed is clearly above normal walk pace.
    float moveSpeed = std::sqrt(planarDistSq) / std::max(durationSeconds, 0.001f);
    bool preferRun = (!synthesizedDuration && moveSpeed >= 4.5f);
    uint32_t moveAnim = pickMoveAnim(preferRun);
    if (updateAnimation && moveAnim != 0 && inst.currentAnimationId != moveAnim) {
        playAnimation(instanceId, moveAnim, true);
    }
}

const pipeline::M2Model* CharacterRenderer::getModelData(uint32_t modelId) const {
    auto it = models.find(modelId);
    if (it == models.end()) return nullptr;
    return &it->second.data;
}

const pipeline::M2Model* CharacterRenderer::getInstanceModelData(uint32_t instanceId) const {
    auto instIt = instances.find(instanceId);
    if (instIt == instances.end()) return nullptr;
    return getModelData(instIt->second.modelId);
}

void CharacterRenderer::fadeOutAndRemove(uint32_t instanceId, float durationSeconds) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    if (durationSeconds <= 0.0f) {
        removeInstance(instanceId);
        return;
    }
    auto& inst = it->second;
    if (inst.fadeOutDuration > 0.0f) return;  // already fading out
    inst.fadeInDuration = 0.0f;
    inst.fadeOutStartOpacity = inst.opacity;
    inst.fadeOutTime = 0.0f;
    inst.fadeOutDuration = durationSeconds;
}

void CharacterRenderer::startFadeIn(uint32_t instanceId, float durationSeconds, float targetOpacity) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    auto& inst = it->second;
    const float clampedTarget = std::clamp(targetOpacity, 0.0f, 1.0f);
    inst.opacity = (durationSeconds > 0.0f) ? 0.0f : clampedTarget;
    inst.fadeInTime = 0.0f;
    inst.fadeInDuration = std::max(0.0f, durationSeconds);
    inst.fadeInTargetOpacity = clampedTarget;
    for (const auto& attachment : inst.weaponAttachments) {
        if (auto w = instances.find(attachment.weaponInstanceId); w != instances.end()) {
            w->second.opacity = inst.opacity;
            w->second.fadeInDuration = 0.0f;
        }
        for (const auto& effect : attachment.effects) {
            if (auto e = instances.find(effect.effectInstanceId); e != instances.end()) {
                e->second.opacity = inst.opacity;
                e->second.fadeInDuration = 0.0f;
            }
        }
    }
}

void CharacterRenderer::inheritFadeIn(uint32_t sourceInstanceId, uint32_t targetInstanceId, float targetOpacity) {
    const float clampedTarget = std::clamp(targetOpacity, 0.0f, 1.0f);
    const auto srcIt = instances.find(sourceInstanceId);
    auto dstIt = instances.find(targetInstanceId);
    if (dstIt == instances.end()) return;
    if (srcIt == instances.end() || srcIt->second.fadeInDuration <= 0.0f ||
        srcIt->second.fadeInTime >= srcIt->second.fadeInDuration) {
        setInstanceOpacity(targetInstanceId, clampedTarget);
        return;
    }
    const auto& src = srcIt->second;
    auto& dst = dstIt->second;
    dst.fadeInTime = src.fadeInTime;
    dst.fadeInDuration = src.fadeInDuration;
    dst.fadeInTargetOpacity = clampedTarget;
    dst.opacity = fadeInOpacity(clampedTarget, dst.fadeInTime, dst.fadeInDuration);
    for (const auto& attachment : dst.weaponAttachments) {
        if (auto w = instances.find(attachment.weaponInstanceId); w != instances.end()) {
            w->second.opacity = dst.opacity;
            w->second.fadeInDuration = 0.0f;
        }
        for (const auto& effect : attachment.effects) {
            if (auto e = instances.find(effect.effectInstanceId); e != instances.end()) {
                e->second.opacity = dst.opacity;
                e->second.fadeInDuration = 0.0f;
            }
        }
    }
}

float CharacterRenderer::getInstanceScale(uint32_t instanceId) const {
    return instances.at(instanceId).scale;
}

void CharacterRenderer::setInstanceScale(uint32_t instanceId, float scale) {
    assert(std::isfinite(scale) && scale > 0.0f);
    auto& instance = instances.at(instanceId);
    instance.scaleTransitionMs = -1.0f;
    if (instance.scale != scale) {
        LOG_DEBUG("Creature scale update: instance=", instanceId, " from=", instance.scale, " to=", scale);
        instance.scale = scale;
    }
}

void CharacterRenderer::setInstanceTargetScale(uint32_t instanceId, float scale) {
    assert(std::isfinite(scale) && scale > 0.0f);
    auto& instance = instances.at(instanceId);
    const float target = instance.scaleTransitionMs >= 0.0f ? instance.targetScale : instance.scale;
    if (target == scale) return;
    LOG_DEBUG("Creature scale transition: instance=", instanceId, " from=", instance.scale, " to=", scale);
    instance.scaleFrom = instance.scale;
    instance.targetScale = scale;
    instance.scaleTransitionMs = 0.0f;
}

void CharacterRenderer::setInstanceCameraOpacity(uint32_t instanceId, float opacity) {
    assert(std::isfinite(opacity) && opacity >= 0.0f && opacity <= 1.0f);
    auto& instance = instances.at(instanceId);
    instance.cameraOpacity = opacity;
    // Keep camera fading independent of ghost, stealth and spawn opacity.
    for (const auto& attachment : instance.weaponAttachments) {
        instances.at(attachment.weaponInstanceId).cameraOpacity = opacity;
        for (const auto& effect : attachment.effects) {
            instances.at(effect.effectInstanceId).cameraOpacity = opacity;
        }
    }
}

void CharacterRenderer::startInstanceKitLight(uint32_t instanceId, const glm::vec3& color, float seconds) {
    assert(seconds > 0.0f && std::isfinite(seconds));
    auto& instance = instances.at(instanceId);
    const auto apply = [&](CharacterInstance& target) {
        target.kitLight = color;
        target.kitLightRemaining = seconds;
    };
    apply(instance);
    for (const auto& attachment : instance.weaponAttachments) {
        apply(instances.at(attachment.weaponInstanceId));
        for (const auto& effect : attachment.effects)
            apply(instances.at(effect.effectInstanceId));
    }
}

void CharacterRenderer::clearInstanceKitLight(uint32_t instanceId) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    const auto clear = [](CharacterInstance& target) {
        target.kitLight = glm::vec3(1.0f);
        target.kitLightRemaining = 0.0f;
    };
    clear(it->second);
    for (const auto& attachment : it->second.weaponAttachments) {
        if (auto w = instances.find(attachment.weaponInstanceId); w != instances.end())
            clear(w->second);
        for (const auto& effect : attachment.effects) {
            if (auto e = instances.find(effect.effectInstanceId); e != instances.end())
                clear(e->second);
        }
    }
}

void CharacterRenderer::transferInstanceKitLight(uint32_t fromInstanceId, uint32_t toInstanceId) {
    if (!fromInstanceId || !toInstanceId || fromInstanceId == toInstanceId) return;
    auto fromIt = instances.find(fromInstanceId);
    if (fromIt == instances.end()) return;
    const glm::vec3 color = fromIt->second.kitLight;
    const float remaining = fromIt->second.kitLightRemaining;
    clearInstanceKitLight(fromInstanceId);
    if (remaining > 0.0f) {
        if (instances.find(toInstanceId) != instances.end()) {
            startInstanceKitLight(toInstanceId, color, remaining);
        }
    } else {
        clearInstanceKitLight(toInstanceId);
    }
}

void CharacterRenderer::setInstanceKitAppearance(uint32_t instanceId, const glm::vec3& color, float opacity,
                                                 bool freezeAnimation, bool immediateOpacity) {
    assert(opacity >= 0.0f && opacity <= 1.0f);
    auto& instance = instances.at(instanceId);
    instance.kitColor = color;
    instance.kitAnimationFrozen = freezeAnimation;
    const float transitionDuration = kitOpacityTransitionDuration(immediateOpacity);
    if (transitionDuration <= 0.0f) {
        instance.kitOpacity = opacity;
        instance.kitOpacityFrom = opacity;
        instance.kitOpacityTarget = opacity;
        instance.kitOpacityTime = 0.0f;
        instance.kitOpacityDuration = kKitOpacityTransition;
    } else if (opacity != instance.kitOpacityTarget) {
        instance.kitOpacityFrom = instance.kitOpacity;
        instance.kitOpacityTarget = opacity;
        instance.kitOpacityTime = 0.0f;
        instance.kitOpacityDuration = transitionDuration;
    }
    for (const auto& attachment : instance.weaponAttachments) {
        auto& weapon = instances.at(attachment.weaponInstanceId);
        weapon.kitColor = color;
        weapon.kitOpacity = weapon.kitOpacityTarget = instance.kitOpacity;
        for (const auto& effect : attachment.effects) {
            auto& fx = instances.at(effect.effectInstanceId);
            fx.kitColor = color;
            fx.kitOpacity = fx.kitOpacityTarget = instance.kitOpacity;
        }
    }
}

void CharacterRenderer::setInstanceDoodadLighting(uint32_t instanceId, bool enabled) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.doodadLighting = enabled;
    }
}

void CharacterRenderer::setInstanceAuraStateAnimation(uint32_t instanceId, uint32_t animationId) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    auto& instance = it->second;
    if (instance.auraStateAnimId == animationId) return;
    const uint32_t prev = instance.auraStateAnimId;
    instance.auraStateAnimId = animationId;
    if (animationId != 0 && instance.currentAnimationId == anim::STUN && !instance.isDead &&
        hasAnimation(instanceId, animationId)) {
        playAnimation(instanceId, animationId, true);
    } else if (animationId == 0 && prev != 0 && instance.currentAnimationId == prev && !instance.isDead) {
        playAnimation(instanceId, anim::STAND, true);
    }
}

void CharacterRenderer::resetToPrimaryStandPose(uint32_t instanceId) {
    auto it = instances.find(instanceId);
    if (it == instances.end() || !it->second.cachedModel) return;
    auto& instance = it->second;
    const auto& model = instance.cachedModel->data;
    if (model.sequences.empty()) return;
    instance.currentSequenceIndex = pipeline::standSequenceIndex(model.sequences, model.playableAnimations);
    instance.currentAnimationId = model.sequences[instance.currentSequenceIndex].id;
    instance.animationTime = 0.0f;
    instance.animationLoop = true;
    instance.sequenceRepeatsRemaining = 0;
    instance.blendSequenceIndex = -1;
    instance.upperBodySequenceIndex = -1;
    instance.upperBodyBlendSequence = -1;
    syncAttachedWeaponAnimations(instanceId, instance.currentAnimationId);
}

void CharacterRenderer::startInstanceKitOpacityFade(uint32_t instanceId, float startAlpha, float endAlpha,
                                                    float durationSec) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    auto& instance = it->second;
    const float clampedStart = std::clamp(startAlpha, 0.0f, 1.0f);
    const float clampedEnd = std::clamp(endAlpha, 0.0f, 1.0f);
    instance.kitOpacity = clampedStart;
    instance.kitOpacityFrom = clampedStart;
    instance.kitOpacityTarget = clampedEnd;
    instance.kitOpacityTime = 0.0f;
    instance.kitOpacityDuration = durationSec > 0.0f ? durationSec : kKitOpacityTransition;
    for (const auto& attachment : instance.weaponAttachments) {
        if (auto w = instances.find(attachment.weaponInstanceId); w != instances.end())
            w->second.kitOpacity = w->second.kitOpacityTarget = clampedStart;
        for (const auto& effect : attachment.effects) {
            if (auto e = instances.find(effect.effectInstanceId); e != instances.end())
                e->second.kitOpacity = e->second.kitOpacityTarget = clampedStart;
        }
    }
}

bool CharacterRenderer::setInstanceKitHeadOverride(uint32_t charInstanceId, const pipeline::M2Model& helmModel,
                                                   uint32_t helmModelId, const std::string& texturePath) {
    auto charIt = instances.find(charInstanceId);
    if (charIt == instances.end()) return false;
    clearInstanceKitHeadOverride(charInstanceId);
    for (const auto& wa : charIt->second.weaponAttachments) {
        if (wa.attachmentId == 11u && !wa.isKitOverride) {
            if (auto wIt = instances.find(wa.weaponInstanceId); wIt != instances.end())
                wIt->second.visible = false;
        }
    }
    if (!attachWeapon(charInstanceId, 11u, helmModel, helmModelId, texturePath)) {
        clearInstanceKitHeadOverride(charInstanceId);
        return false;
    }
    charIt = instances.find(charInstanceId);
    if (charIt != instances.end() && !charIt->second.weaponAttachments.empty()) {
        charIt->second.weaponAttachments.back().isKitOverride = true;
    }
    return true;
}

void CharacterRenderer::clearInstanceKitHeadOverride(uint32_t charInstanceId) {
    detachWeapons(charInstanceId, [](const WeaponAttachment& wa) {
        return wa.isKitOverride;
    });
    auto charIt = instances.find(charInstanceId);
    if (charIt == instances.end()) return;
    for (const auto& wa : charIt->second.weaponAttachments) {
        if (wa.attachmentId == 11u && !wa.isKitOverride) {
            if (auto wIt = instances.find(wa.weaponInstanceId); wIt != instances.end())
                wIt->second.visible = charIt->second.visible;
        }
    }
}

void CharacterRenderer::setInstanceOpacity(uint32_t instanceId, float opacity) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        const float clampedOpacity = std::clamp(opacity, 0.0f, 1.0f);
        it->second.opacity = clampedOpacity;
        // Cancel any fade-in in progress to avoid overwriting the new opacity
        it->second.fadeInDuration = 0.0f;

        // Equipment is rendered as independent character instances. Keep the
        // whole visual together instead of leaving opaque weapons floating on
        // a translucent stealthed creature.
        for (const auto& attachment : it->second.weaponAttachments) {
            auto weaponIt = instances.find(attachment.weaponInstanceId);
            if (weaponIt != instances.end()) {
                weaponIt->second.opacity = clampedOpacity;
                weaponIt->second.fadeInDuration = 0.0f;
            }
            for (const auto& effect : attachment.effects) {
                auto effectIt = instances.find(effect.effectInstanceId);
                if (effectIt != instances.end()) {
                    effectIt->second.opacity = clampedOpacity;
                    effectIt->second.fadeInDuration = 0.0f;
                }
            }
        }
    }
}

void CharacterRenderer::setActiveGeosets(uint32_t instanceId, const std::unordered_set<uint16_t>& geosets) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.activeGeosets = geosets;
    }
}

void CharacterRenderer::setDrawSkinExtra(uint32_t instanceId, bool enabled) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.drawSkinExtra = enabled;
    }
}

void CharacterRenderer::setGroupTextureOverride(uint32_t instanceId, uint16_t geosetGroup, VkTexture* texture) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.groupTextureOverrides[geosetGroup] = texture;
    }
}

void CharacterRenderer::setTextureSlotOverride(uint32_t instanceId, uint16_t textureSlot, VkTexture* texture) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.textureSlotOverrides[textureSlot] = texture;
    }
}

void CharacterRenderer::clearTextureSlotOverride(uint32_t instanceId, uint16_t textureSlot) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.textureSlotOverrides.erase(textureSlot);
    }
}

void CharacterRenderer::setInstanceRoomHidden(uint32_t instanceId, bool hidden) {
    auto& instance = instances.at(instanceId);
    if (instance.roomHidden != hidden)
        LOG_DEBUG("Room hidden: instance=", instanceId, " hidden=", hidden, " at (", instance.position.x, ",",
                  instance.position.y, ",", instance.position.z, ")");
    instance.roomHidden = hidden;
}

bool CharacterRenderer::isInstanceRoomHidden(uint32_t instanceId) const {
    const auto it = instances.find(instanceId);
    return it != instances.end() && it->second.roomHidden;
}

float CharacterRenderer::getInstanceEffectiveOpacity(uint32_t instanceId) const {
    const auto it = instances.find(instanceId);
    if (it == instances.end()) return 0.0f;
    const auto& inst = it->second;
    return characterEmitterFade(inst.visible && !inst.replaced && !inst.roomHidden,
                                inst.opacity, inst.cameraOpacity, inst.kitOpacity);
}

void CharacterRenderer::setInstanceVisible(uint32_t instanceId, bool visible) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        if (it->second.visible != visible) {
            LOG_INFO("CharacterRenderer::setInstanceVisible id=", instanceId, " visible=", visible);
        }
        it->second.visible = visible;

        // Also hide/show attached weapons and their effects (for first-person mode)
        for (const auto& wa : it->second.weaponAttachments) {
            auto weapIt = instances.find(wa.weaponInstanceId);
            if (weapIt != instances.end()) {
                weapIt->second.visible = visible;
            }
            for (const auto& fx : wa.effects) {
                auto fxIt = instances.find(fx.effectInstanceId);
                if (fxIt != instances.end()) {
                    fxIt->second.visible = visible;
                }
            }
        }
    }
}

void CharacterRenderer::setHideBody(uint32_t instanceId, bool hide) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) {
        it->second.hideBody = hide;
    }
}

void CharacterRenderer::removeInstance(uint32_t instanceId) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;

    LOG_INFO("CharacterRenderer::removeInstance id=", instanceId,
             " pos=(", it->second.position.x, ",", it->second.position.y, ",", it->second.position.z, ")",
             " remaining=", instances.size() - 1,
             " override=", (void*)renderPassOverride_);

    // Remove child attachments first (helmets/weapons/enchant effects),
    // otherwise they leak as orphan render instances when the parent creature
    // despawns. Their models get a fresh id per attach, so unload those too
    // once the instances are gone.
    auto attachments = it->second.weaponAttachments;
    for (const auto& wa : attachments) {
        for (const auto& fx : wa.effects) removeInstance(fx.effectInstanceId);
        removeInstance(wa.weaponInstanceId);
    }
    for (const auto& wa : attachments) {
        unloadModelIfUnused(wa.weaponModelId);
        for (const auto& fx : wa.effects) unloadModelIfUnused(fx.effectModelId);
    }

    // Defer bone buffer destruction - in-flight command buffers may still
    // reference these descriptor sets.
    destroyInstanceBones(it->second, /*defer=*/true);

    instances.erase(it);
    for (auto& [id, rider] : instances) {
        if (rider.seatMountId == instanceId) rider.seatMountId = 0;
    }
}

namespace {
struct LastQueriedCharAudioAnim {
    const CharacterRenderer* renderer = nullptr;
    uint32_t instanceId = 0;
    int baseSeqIndex = -1;
    float baseTimeMs = 0.0f;
    bool playReversed = false;
    int upperSeqIndex = -1;
    float upperTimeMs = 0.0f;
};
thread_local LastQueriedCharAudioAnim tl_lastQueriedCharAudioAnim{};
} // namespace

bool getLastQueriedCharacterAudioAnim(const CharacterRenderer* renderer, uint32_t instanceId,
                                      int& outBaseSeqIndex, float& outBaseTimeMs,
                                      bool& outPlayReversed, int& outUpperSeqIndex,
                                      float& outUpperTimeMs) {
    if (!renderer || tl_lastQueriedCharAudioAnim.renderer != renderer ||
        tl_lastQueriedCharAudioAnim.instanceId != instanceId) {
        return false;
    }
    outBaseSeqIndex = tl_lastQueriedCharAudioAnim.baseSeqIndex;
    outBaseTimeMs = tl_lastQueriedCharAudioAnim.baseTimeMs;
    outPlayReversed = tl_lastQueriedCharAudioAnim.playReversed;
    outUpperSeqIndex = tl_lastQueriedCharAudioAnim.upperSeqIndex;
    outUpperTimeMs = tl_lastQueriedCharAudioAnim.upperTimeMs;
    return true;
}

bool CharacterRenderer::getAnimationState(uint32_t instanceId, uint32_t& animationId,
                                          float& animationTimeMs, float& animationDurationMs) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) {
        return false;
    }

    const CharacterInstance& instance = it->second;
    auto modelIt = models.find(instance.modelId);
    if (modelIt == models.end()) {
        return false;
    }

    const auto& sequences = modelIt->second.data.sequences;
    if (instance.currentSequenceIndex < 0 || instance.currentSequenceIndex >= static_cast<int>(sequences.size())) {
        return false;
    }

    animationId = instance.currentAnimationId;
    animationTimeMs = instance.animationTime;
    animationDurationMs = static_cast<float>(sequences[instance.currentSequenceIndex].duration);
    tl_lastQueriedCharAudioAnim = LastQueriedCharAudioAnim{
        this,
        instanceId,
        instance.currentSequenceIndex,
        instance.animationTime,
        instance.playReversed,
        instance.upperBodySequenceIndex,
        instance.upperBodyAnimationTime,
    };
    return true;
}

void CharacterRenderer::setInstanceCreatureModel(uint32_t instanceId, uint32_t displayId,
                                                 uint32_t creatureModelDataId) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    it->second.displayId = displayId;
    it->second.creatureModelDataId = creatureModelDataId;
}

uint32_t CharacterRenderer::getInstanceDisplayId(uint32_t instanceId) const {
    auto it = instances.find(instanceId);
    return it != instances.end() ? it->second.displayId : 0;
}

void CharacterRenderer::emitFootprints(FootprintRenderer& footprints, const glm::vec3& viewerPosition) {
    for (auto& [id, instance] : instances) {
        const auto reset = [&] { instance.footfallSequence = -1; };
        if (instance.isEffectModel || instance.hasOverrideModelMatrix || instance.isDead ||
            instance.creatureModelDataId == 0 || instance.currentSequenceIndex < 0) { reset(); continue; }
        const auto modelIt = models.find(instance.modelId);
        if (modelIt == models.end()) { reset(); continue; }
        const auto& model = modelIt->second.data;
        if (model.footfallEvents.empty() || !footprints.hasProfile(instance.creatureModelDataId)) {
            reset();
            continue;
        }
        const int sequence = instance.currentSequenceIndex;
        const float from = instance.footfallSequence == sequence ? instance.footfallTime : -1.0f;
        const float to = instance.animationTime;
        instance.footfallSequence = sequence;
        instance.footfallTime = to;
        if (from == to) continue;
        const glm::vec3 distance = instance.position - viewerPosition;
        if (glm::dot(distance, distance) > 40.0f * 40.0f) continue;
        const glm::mat4 modelMatrix = getModelMatrix(instance);
        for (const auto& event : model.footfallEvents) {
            if (static_cast<size_t>(sequence) >= event.times.size()) continue;
            for (const uint32_t t : event.times[sequence]) {
                if (!footfallPassed(t, from, to)) continue;
                glm::mat4 bone(1.0f);
                if (event.bone < instance.boneMatrices.size()) bone = instance.boneMatrices[event.bone];
                const glm::vec3 foot(modelMatrix * bone * glm::vec4(event.position, 1.0f));
                footprints.spawn(instance.creatureModelDataId, foot, instance.rotation.z,
                                 event.left, instance.scale);
                LOG_DEBUG("Footprint: instance=", id, " model=", instance.creatureModelDataId,
                          " sequence=", sequence, " t=", t, " left=", event.left,
                          " at=", foot.x, ",", foot.y, ",", foot.z);
            }
        }
    }
}

void CharacterRenderer::emitCameraShakes(const CameraShakeTable& shakes,
                                         CameraController& cameraController,
                                         const glm::vec3& cameraPosition) {
    for (auto& [id, instance] : instances) {
        const auto reset = [&] { instance.shakeSequence = -1; };
        if (instance.isEffectModel || instance.hasOverrideModelMatrix ||
            instance.currentSequenceIndex < 0) {
            reset();
            continue;
        }
        const auto modelIt = models.find(instance.modelId);
        if (modelIt == models.end()) {
            reset();
            continue;
        }
        const auto& model = modelIt->second.data;
        const int sequence = instance.currentSequenceIndex;
        if (sequence < 0 || static_cast<size_t>(sequence) >= model.sequences.size()) {
            reset();
            continue;
        }

        const uint32_t footShakeId = (!instance.isDead && instance.creatureModelDataId != 0)
            ? shakes.footstepShakeId(instance.creatureModelDataId)
            : 0;
        const uint32_t deathShakeId = (instance.creatureModelDataId != 0)
            ? shakes.deathThudShakeId(instance.creatureModelDataId)
            : 0;
        if (footShakeId == 0 && deathShakeId == 0 && model.cameraShakeEvents.empty()) {
            reset();
            continue;
        }

        const float seqDur = static_cast<float>(model.sequences[sequence].duration);
        const float to = instance.animationTime;
        if (!instance.animationLoop && instance.holdFinalPose && seqDur > 0.0f && to >= seqDur) {
            instance.shakeSequence = sequence;
            instance.shakeTime = to;
            continue;
        }

        float from = -1.0f;
        if (instance.shakeSequence == sequence) {
            from = instance.shakeTime;
        } else if (to > 250.0f) {
            // Streamed in mid-sequence: sync cursor without retroactively firing past events.
            instance.shakeSequence = sequence;
            instance.shakeTime = to;
            continue;
        }
        instance.shakeSequence = sequence;
        instance.shakeTime = to;
        if (from == to) continue;

        const float dist = glm::length(cameraPosition - instance.position);
        const float atten = cameraShakeDistanceAttenuation(dist);
        if (atten <= 0.0f) continue;

        const auto mapEventTime = [&](uint32_t eventMs) -> uint32_t {
            if (!instance.playReversed || seqDur <= 0.0f) return eventMs;
            const float rev = std::max(0.0f, seqDur - static_cast<float>(eventMs));
            return static_cast<uint32_t>(std::lround(rev));
        };

        if (footShakeId != 0) {
            if (const auto* entry = shakes.findShake(footShakeId)) {
                bool triggered = false;
                for (const auto& event : model.footfallEvents) {
                    if (static_cast<size_t>(sequence) >= event.times.size()) continue;
                    for (const uint32_t rawT : event.times[sequence]) {
                        if (footfallPassed(mapEventTime(rawT), from, to)) {
                            cameraController.triggerDbcShake(*entry, atten);
                            triggered = true;
                            break;
                        }
                    }
                    if (triggered) break;
                }
            }
        }

        if (deathShakeId != 0 && static_cast<size_t>(sequence) < model.deathThudEventTimes.size()) {
            if (const auto* entry = shakes.findShake(deathShakeId)) {
                for (const uint32_t rawT : model.deathThudEventTimes[sequence]) {
                    if (footfallPassed(mapEventTime(rawT), from, to)) {
                        cameraController.triggerDbcShake(*entry, atten);
                        break;
                    }
                }
            }
        }

        for (const auto& ev : model.cameraShakeEvents) {
            if (ev.spellEffectShakeId == 0 || static_cast<size_t>(sequence) >= ev.times.size()) continue;
            for (const uint32_t rawT : ev.times[sequence]) {
                if (!footfallPassed(mapEventTime(rawT), from, to)) continue;
                const auto ids = shakes.findSpellEffectShakes(ev.spellEffectShakeId);
                for (const uint32_t csId : ids) {
                    if (csId == 0) continue;
                    if (const auto* entry = shakes.findShake(csId)) {
                        cameraController.triggerDbcShake(*entry, atten);
                    }
                }
                break;
            }
        }
    }
}

namespace {
const std::vector<uint32_t>* pickSequenceEventTimes(
    const std::vector<std::vector<uint32_t>>& eventTimes, int seqIdx) {
    if (seqIdx < 0 || seqIdx >= static_cast<int>(eventTimes.size()) ||
        eventTimes[seqIdx].empty()) {
        return nullptr;
    }
    return &eventTimes[seqIdx];
}
} // namespace

const std::vector<uint32_t>* CharacterRenderer::getFootstepEventTimes(uint32_t instanceId) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return nullptr;
    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) return nullptr;
    return pickSequenceEventTimes(modelIt->second.data.footstepEventTimes, it->second.currentSequenceIndex);
}

const std::vector<uint32_t>* CharacterRenderer::getWingFlapEventTimes(uint32_t instanceId) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return nullptr;
    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) return nullptr;
    return pickSequenceEventTimes(modelIt->second.data.wingFlapEventTimes, it->second.currentSequenceIndex);
}

const std::vector<uint32_t>* CharacterRenderer::getWingGlideEventTimes(uint32_t instanceId) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return nullptr;
    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) return nullptr;
    return pickSequenceEventTimes(modelIt->second.data.wingGlideEventTimes, it->second.currentSequenceIndex);
}

std::optional<float> CharacterRenderer::locomotionMoveSpeed(uint32_t instanceId, uint32_t animationId) const {
    const auto& inst = instances.at(instanceId);
    const auto modelIt = models.find(inst.modelId);
    if (modelIt == models.end()) return std::nullopt;
    const pipeline::M2Sequence* primary = nullptr;
    for (const auto& seq : modelIt->second.data.sequences) {
        if (seq.id != animationId) continue;
        if (!primary || seq.variationIndex == 0) primary = &seq;
        if (seq.variationIndex == 0) break;
    }
    if (!primary || primary->movingSpeed == 0.0f) return std::nullopt;
    return std::abs(primary->movingSpeed);
}

std::optional<float> CharacterRenderer::locomotionStride(uint32_t instanceId, uint32_t animationId) const {
    const auto moveSpeed = locomotionMoveSpeed(instanceId, animationId);
    if (!moveSpeed) return std::nullopt;
    return *moveSpeed * instances.at(instanceId).scale;
}

std::optional<float> CharacterRenderer::effectiveLocomotionStride(
    uint32_t instanceId, uint32_t animationId, float defaultMoveSpeed) const {
    if (!hasInstance(instanceId)) return std::nullopt;
    if (auto stride = locomotionStride(instanceId, animationId)) return stride;
    if (defaultMoveSpeed > 0.0f && hasAnimation(instanceId, animationId)) {
        return defaultMoveSpeed * getInstanceScale(instanceId);
    }
    return std::nullopt;
}

bool CharacterRenderer::hasAnimation(uint32_t instanceId, uint32_t animationId) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) {
        return false;
    }

    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) {
        return false;
    }

    const auto& sequences = modelIt->second.data.sequences;
    for (const auto& seq : sequences) {
        if (seq.id == animationId) {
            return true;
        }
    }
    if (animationId == anim::LOOT_HOLD || animationId == anim::LOOT_UP)
        return hasAnimation(instanceId, anim::LOOT);
    return false;
}

bool CharacterRenderer::hasPlayableAnimation(uint32_t instanceId, uint32_t animationId) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) return false;
    const auto& model = modelIt->second.data;
    return animationResolvesToPlayable(
        animationId, model.playableAnimations,
        [&](uint32_t id) {
            return std::any_of(model.sequences.begin(), model.sequences.end(),
                               [id](const auto& seq) { return seq.id == id && seq.duration > 0; });
        },
        [this](uint32_t id) { return animationFallback(id); },
        [this](uint32_t id) { return animationFlags(id); });
}

bool CharacterRenderer::resolvesToNonStandAnimation(uint32_t instanceId, uint32_t animationId) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) return false;
    const auto& model = modelIt->second.data;
    return animationResolvesPastStand(
        animationId, model.playableAnimations,
        [&](uint32_t id) {
            return std::any_of(model.sequences.begin(), model.sequences.end(),
                               [id](const auto& seq) { return seq.id == id && seq.duration > 0; });
        },
        [this](uint32_t id) { return animationFallback(id); },
        [this](uint32_t id) { return animationFlags(id); });
}

bool CharacterRenderer::isAnimationNonLooping(uint32_t instanceId, uint32_t animationId) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) return false;
    const auto& sequences = modelIt->second.data.sequences;
    for (const auto& seq : sequences) {
        if (seq.id == animationId && seq.variationIndex == 0) {
            return (seq.flags & 0x01u) != 0;
        }
    }
    for (const auto& seq : sequences) {
        if (seq.id == animationId) {
            return (seq.flags & 0x01u) != 0;
        }
    }
    return false;
}

bool CharacterRenderer::getAnimationSequences(uint32_t instanceId, std::vector<pipeline::M2Sequence>& out) const {
    out.clear();
    auto it = instances.find(instanceId);
    if (it == instances.end()) {
        return false;
    }

    auto modelIt = models.find(it->second.modelId);
    if (modelIt == models.end()) {
        return false;
    }

    out = modelIt->second.data.sequences;
    return !out.empty();
}

bool CharacterRenderer::hasAttachmentPoint(uint32_t instanceId, uint32_t attachmentId) const {
    const auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    uint16_t bone = 0;
    glm::vec3 offset(0.0f);
    return findAttachmentBone(it->second.modelId, attachmentId, bone, offset);
}

bool CharacterRenderer::findAttachmentBone(uint32_t modelId, uint32_t attachmentId,
                                          uint16_t& outBoneIndex, glm::vec3& outOffset) const {
    auto modelIt = models.find(modelId);
    if (modelIt == models.end()) return false;
    return resolveModelAttachmentBone(modelIt->second.data, attachmentId, outBoneIndex, outOffset);
}

bool CharacterRenderer::attachWeapon(uint32_t charInstanceId, uint32_t attachmentId,
                                      const pipeline::M2Model& weaponModel, uint32_t weaponModelId,
                                      const std::string& texturePath,
                                      const glm::mat4& localTransform,
                                      int8_t heldSheathState,
                                      uint32_t sheathAttachmentId) {
    auto charIt = instances.find(charInstanceId);
    if (charIt == instances.end()) {
        core::Logger::getInstance().warning("attachWeapon: character instance ", charInstanceId, " not found");
        return false;
    }
    auto& charInstance = charIt->second;
    auto charModelIt = models.find(charInstance.modelId);
    if (charModelIt == models.end()) return false;

    // Find bone index for this attachment point
    uint16_t boneIndex = 0;
    glm::vec3 offset(0.0f);
    if (!findAttachmentBone(charInstance.modelId, attachmentId, boneIndex, offset)) {
        core::Logger::getInstance().warning("attachWeapon: no bone found for attachment ", attachmentId);
        return false;
    }

    // Replace the item already held at this point for the same sheath state.
    // Two items can share a held point: an off-hand weapon (held in state 1)
    // and a bow (held in state 2) both go to the left hand, 2.
    detachWeapons(charInstanceId, [&](const WeaponAttachment& wa) {
        return wa.attachmentId == attachmentId && wa.heldSheathState == heldSheathState;
    });

    // Load weapon model into renderer
    if (models.find(weaponModelId) == models.end()) {
        if (!loadModel(weaponModel, weaponModelId)) {
            core::Logger::getInstance().warning("attachWeapon: failed to load weapon model ", weaponModelId);
            return false;
        }
    }

    // Apply weapon texture if provided and the model declares replaceable slots
    // (or a single legacy unnamed slot 0). Models with only hardcoded type-0
    // filenames (e.g. Sword_1H_Stratholme_D_03.m2 -> 1Hswd_03.blp on Exarch
    // Maladaar) must keep their authored textures and ignore ItemDisplayInfo's
    // leftover modelTexture.
    if (!texturePath.empty()) {
        auto modelIt = models.find(weaponModelId);
        if (modelIt != models.end()) {
            const auto replaceableSlots =
                collectReplaceableItemTextureSlots(modelIt->second.data.textures);
            if (!replaceableSlots.empty()) {
                VkTexture* texPtr = loadTexture(texturePath);
                if (texPtr != whiteTexture_.get()) {
                    for (uint32_t slot : replaceableSlots) {
                        setModelTexture(weaponModelId, slot, texPtr);
                    }
                }
            }
        }
    }

    // Create weapon instance
    uint32_t weaponInstanceId = createInstance(weaponModelId, glm::vec3(0.0f));
    if (weaponInstanceId == 0) return false;

    // Mark weapon instance as override-positioned
    auto weapIt = instances.find(weaponInstanceId);
    if (weapIt != instances.end()) {
        weapIt->second.hasOverrideModelMatrix = true;
        weapIt->second.opacity = charInstance.opacity;
        weapIt->second.cameraOpacity = charInstance.cameraOpacity;
        weapIt->second.kitColor = charInstance.kitColor;
        weapIt->second.kitLight = charInstance.kitLight;
        weapIt->second.kitLightRemaining = charInstance.kitLightRemaining;
        weapIt->second.kitOpacity = weapIt->second.kitOpacityTarget = charInstance.kitOpacity;
    }

    // Store attachment on parent character instance
    WeaponAttachment wa;
    wa.weaponModelId = weaponModelId;
    wa.weaponInstanceId = weaponInstanceId;
    wa.attachmentId = attachmentId;
    wa.boneIndex = boneIndex;
    wa.offset = offset;
    wa.localTransform = localTransform;
    wa.heldSheathState = heldSheathState;
    wa.sheathAttachmentId = sheathAttachmentId;
    if (sheathAttachmentId != UINT32_MAX) {
        uint16_t sheathBone = 0;
        glm::vec3 sheathOffset(0.0f);
        assert(heldSheathState >= 0);
        if (!findAttachmentBone(charInstance.modelId, sheathAttachmentId, sheathBone, sheathOffset))
            throw std::runtime_error("attachWeapon: model has no sheath attachment " +
                                     std::to_string(sheathAttachmentId));
    }
    charInstance.weaponAttachments.push_back(wa);

    core::Logger::getInstance().debug("Attached weapon model ", weaponModelId,
        " to instance ", charInstanceId, " at attachment ", attachmentId,
        " (bone ", boneIndex, ", offset ", offset.x, ",", offset.y, ",", offset.z, ")");
    return true;
}

void CharacterRenderer::setGestureWeaponPose(uint32_t instanceId, uint32_t animationId, bool sheathe) {
    auto& instance = instances.at(instanceId);
    instance.gestureSheathAnimation = sheathe ? animationId : 0;
    instance.gestureHoldAnimation = sheathe ? 0 : animationId;
}

uint32_t CharacterRenderer::weaponSheathingAnimation(uint32_t instanceId) const {
    const auto& instance = instances.at(instanceId);
    return poseAnimationSheathesUnit(instance.poseSheathAnimation,
                                     instance.poseSheathFlags,
                                     instance.sheathState)
        ? instance.poseSheathAnimation
        : 0u;
}

void CharacterRenderer::setSheathState(uint32_t instanceId, uint8_t sheathState) {
    assert(sheathState <= 2);
    auto& instance = instances.at(instanceId);
    if (instance.sheathState == sheathState) return;
    LOG_INFO("Sheath state: instance ", instanceId, " ", int(instance.sheathState), " -> ", int(sheathState));
    instance.sheathState = sheathState;
}

void CharacterRenderer::clearWeaponsDrawnByAnimation(uint32_t instanceId) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    it->second.weaponsDrawnByAnimation = false;
}

void CharacterRenderer::setLatchWeaponsDrawnByAnimation(uint32_t instanceId, bool latch) {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return;
    if (it->second.latchWeaponsDrawnByAnimation == latch) return;
    it->second.latchWeaponsDrawnByAnimation = latch;
    if (!latch) it->second.weaponsDrawnByAnimation = false;
}

void CharacterRenderer::setStandState(uint32_t instanceId, uint8_t standState) {
    // Original, pair 1, a player at sheath state 1 (melee) with its stand
    // state set by field: Sit 1, Sleep 3, chairs 4-6 and Kneel 8 show the
    // weapons sheathed; Stand 0, Dead 7 and 2 (drawn standing) keep them in
    // hand. Those poses' animations carry WeaponFlags 16 (SitGround,
    // KneelLoop) or 4 (Sleep, SitChairLow/Med/High), Stand and Dead 0.
    // _experiments/20261117T194000Z.weapon_glow/frames/edrica_standstates.png
    loadAnimationData();
    // No AnimationData layout (expansions without one): loadAnimationData
    // has logged it; the sheath state alone places the weapons.
    if (animationWeaponFlags_.empty()) return;
    const uint32_t pose = standPose(standState).idle;
    const auto flags = animationWeaponFlags_.find(pose);
    assert(flags != animationWeaponFlags_.end());
    auto& instance = instances.at(instanceId);
    const bool sheathes = (flags->second & 0x14u) != 0;
    if (instance.standStateSheathes == sheathes) return;
    LOG_INFO("Stand state ", int(standState), " (animation ", pose, ", weapon flags ", flags->second,
             "): instance ", instanceId, " weapons ", sheathes ? "sheathed" : "by sheath state");
    instance.standStateSheathes = sheathes;
}

bool CharacterRenderer::weaponSheathed(const CharacterInstance& instance, const WeaponAttachment& weapon) {
    if (weapon.heldSheathState < 0) return false;
    const bool poseSheathes = poseAnimationSheathesWeapon(
        instance.poseSheathAnimation, instance.poseSheathFlags,
        weapon.heldSheathState, instance.sheathState);
    const uint8_t sheathState = instance.weaponsDrawnByAnimation ? animationSheathState(0x20u, instance.sheathState)
                                                                 : instance.sheathState;
    return instance.gestureSheathAnimation != 0 || poseSheathes ||
        instance.standStateSheathes ||
        sheathState != static_cast<uint8_t>(weapon.heldSheathState);
}

bool CharacterRenderer::intersectInstance(uint32_t instanceId, const glm::vec3& origin,
                                           const glm::vec3& direction, float& distance) const {
    // Build 8606 picks a unit by its drawn triangles at the current pose,
    // behind a sphere test on the current animation's bounds (CM2Scene
    // 0x70b2b0 -> 0x70a1a0 broad, 0x70ae50 narrow; docs/unit-size-rules.md).
    // Attached models (weapons) belong to the unit: 0x4abf30 hands every
    // child model the parent's guid.
    const auto found = instances.find(instanceId);
    if (found == instances.end()) return false;
    const auto& instance = found->second;
    const auto& gpuModel = models.at(instance.modelId);
    const auto& model = gpuModel.data;
    const glm::mat4 world = instance.hasOverrideModelMatrix
        ? instance.overrideModelMatrix : getModelMatrix(instance);
    const glm::mat4 inverse = glm::inverse(world);
    const glm::vec3 localOrigin(inverse * glm::vec4(origin, 1));
    // Do not normalize: ray parameter must remain a world-space distance.
    const glm::vec3 localDirection(inverse * glm::vec4(direction, 0));

    const float sampleTime = instance.currentSequenceIndex >= 0
        ? animationSampleTime(instance.currentAnimationId,
              model.sequences[instance.currentSequenceIndex], instance.animationTime, instance.playReversed)
        : 0.0f;
    const size_t boneCount = std::min(instance.boneMatrices.size(), model.bones.size());
    const UnitPickState state{
        .bones = std::span<const glm::mat4>(instance.boneMatrices.data(), boneCount),
        .activeGeosets = &instance.activeGeosets,
        .opacity = instance.opacity,
        .sequenceIndex = instance.currentSequenceIndex,
        .sampleTimeMs = sampleTime,
        .globalTimeMs = instance.globalSequenceTime};
    float nearest = std::numeric_limits<float>::infinity();
    if (pickPoseCacheOn_) {
        // pickUnitModel with the skinning kept between rays: same sphere
        // test, same batches, same triangles.
        const ModelPickSphere sphere = modelPickSphere(model, state.sequenceIndex);
        const glm::vec3 oc = localOrigin - sphere.center;
        const float a = glm::dot(localDirection, localDirection);
        const float b = glm::dot(oc, localDirection);
        const float c = glm::dot(oc, oc) - sphere.radius * sphere.radius;
        const float disc = b * b - a * c;
        if (a > 0.0f && disc >= 0.0f && (-b + std::sqrt(disc)) / a >= 0.0f) {
            auto cached = pickPoseCache_.find(instanceId);
            if (cached == pickPoseCache_.end())
                cached = pickPoseCache_.emplace(instanceId, skinnedModelPositions(model, state.bones)).first;
            for (const auto& batch : model.batches) {
                if (!unitPickBatchDrawn(model, batch, state)) continue;
                assert(batch.indexStart + batch.indexCount <= model.indices.size());
                nearest = pickVisualTriangles(cached->second,
                    std::span<const uint16_t>(model.indices).subspan(batch.indexStart, batch.indexCount),
                    localOrigin, localDirection, nearest);
            }
        }
    } else {
        nearest = pickUnitModel(model, state, localOrigin, localDirection, nearest);
    }
    for (const auto& weapon : instance.weaponAttachments) {
        float weaponHit = 0.0f;
        if (intersectInstance(weapon.weaponInstanceId, origin, direction, weaponHit))
            nearest = std::min(nearest, weaponHit);
    }
    if (!std::isfinite(nearest)) return false;
    distance = nearest;
    return true;
}

bool CharacterRenderer::appendInstancePickTriangles(uint32_t instanceId, std::vector<glm::vec3>& out) const {
    // Same model matrix, pose and drawn batches as intersectInstance.
    const auto found = instances.find(instanceId);
    if (found == instances.end()) return false;
    const auto& instance = found->second;
    const auto& model = models.at(instance.modelId).data;
    const glm::mat4 world = instance.hasOverrideModelMatrix
        ? instance.overrideModelMatrix : getModelMatrix(instance);
    const float sampleTime = instance.currentSequenceIndex >= 0
        ? animationSampleTime(instance.currentAnimationId,
              model.sequences[instance.currentSequenceIndex], instance.animationTime, instance.playReversed)
        : 0.0f;
    const size_t boneCount = std::min(instance.boneMatrices.size(), model.bones.size());
    const UnitPickState state{
        .bones = std::span<const glm::mat4>(instance.boneMatrices.data(), boneCount),
        .activeGeosets = &instance.activeGeosets,
        .opacity = instance.opacity,
        .sequenceIndex = instance.currentSequenceIndex,
        .sampleTimeMs = sampleTime,
        .globalTimeMs = instance.globalSequenceTime};
    const std::vector<glm::vec3> positions = skinnedModelPositions(model, state.bones);
    for (const auto& batch : model.batches) {
        if (!unitPickBatchDrawn(model, batch, state)) continue;
        assert(batch.indexStart + batch.indexCount <= model.indices.size());
        for (uint32_t i = 0; i < batch.indexCount; ++i) {
            out.emplace_back(world * glm::vec4(positions[model.indices[batch.indexStart + i]], 1.0f));
        }
    }
    for (const auto& weapon : instance.weaponAttachments) {
        appendInstancePickTriangles(weapon.weaponInstanceId, out);
    }
    return true;
}

bool CharacterRenderer::getInstanceBounds(uint32_t instanceId, glm::vec3& outCenter, float& outRadius) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;

    const auto& inst = it->second;
    const auto& model = mIt->second.data;

    glm::vec3 boundsMin = mIt->second.visualBoundMin;
    glm::vec3 boundsMax = mIt->second.visualBoundMax;
    float radius = mIt->second.visualBoundRadius;
    if (radius <= 0.001f) {
        boundsMin = model.boundMin;
        boundsMax = model.boundMax;
        radius = model.boundRadius;
        if (radius <= 0.001f) {
            radius = glm::length(boundsMax - boundsMin) * 0.5f;
        }
    }

    float scale = std::max(0.001f, inst.scale);
    const glm::vec3 localCenter = (boundsMin + boundsMax) * 0.5f;
    glm::mat4 rotation(1.0f);
    rotation = glm::rotate(rotation, inst.rotation.z, glm::vec3(0.0f, 0.0f, 1.0f));
    rotation = glm::rotate(rotation, inst.rotation.x, glm::vec3(1.0f, 0.0f, 0.0f));
    rotation = glm::rotate(rotation, inst.rotation.y, glm::vec3(0.0f, 1.0f, 0.0f));
    outCenter = inst.position + glm::vec3(rotation * glm::vec4(localCenter * scale, 0.0f));
    outRadius = std::max(0.5f, radius * scale);
    return true;
}

bool CharacterRenderer::getInstanceCollisionRadius(uint32_t instanceId, float& outRadius) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;
    const auto& model = mIt->second.data;
    float radius = model.boundRadius;
    if (radius <= 0.001f) {
        radius = glm::length(model.boundMax - model.boundMin) * 0.5f;
    }
    if (radius <= 0.001f) return false;
    outRadius = radius * std::max(0.001f, it->second.scale);
    return true;
}

bool CharacterRenderer::getInstanceKeyBonePivotZ(uint32_t instanceId, int32_t keyBoneId,
                                                 float& outZ) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;

    for (const auto& bone : mIt->second.data.bones) {
        if (bone.keyBoneId != keyBoneId) continue;
        outZ = bone.pivot.z * std::max(0.001f, it->second.scale);
        return true;
    }
    return false;
}

void CharacterRenderer::setHighlightedInstances(uint32_t hoveredId, uint32_t targetedId) {
    highlightedInstances_.clear();
    for (const uint32_t instanceId : {hoveredId, targetedId}) {
        const auto instance = instances.find(instanceId);
        if (instance == instances.end()) continue;
        highlightedInstances_.push_back(instanceId);
        for (const auto& attachment : instance->second.weaponAttachments)
            highlightedInstances_.push_back(attachment.weaponInstanceId);
    }
}

bool CharacterRenderer::getInstanceNamePosition(uint32_t instanceId, bool mounted, glm::vec3& outPosition) {
    const auto instance = instances.find(instanceId);
    if (instance == instances.end()) return false;
    const auto model = models.find(instance->second.modelId);
    assert(model != models.end());
    // Build 8606 CGUnit_C::GetNamePosition uses these authored M2 attachments.
    glm::mat4 attachment;
    if (getAttachmentTransform(instanceId, mounted ? 29 : 18, attachment)) {
        outPosition = glm::vec3(attachment[3]);
    } else {
        // Models without a name attachment use a height-derived position.
        outPosition = instance->second.position;
        outPosition.z += model->second.data.boundMax.z * instance->second.scale * 1.25f;
    }
    return true;
}

bool CharacterRenderer::getInstanceCollisionDimensions(uint32_t instanceId, float& radius, float& height,
                                                       float& bodyScale) const {
    const auto instance = instances.find(instanceId);
    if (instance == instances.end()) return false;
    const auto model = models.find(instance->second.modelId);
    if (model == models.end()) return false;
    // The M2 collision box is separate from animated/visual bounds. Y is
    // model width, Z is height; character models face along model X.
    const glm::vec3 size = model->second.data.boundMax - model->second.data.boundMin;
    assert(size.y > 0.0f && size.z > 0.0f && instance->second.scale > 0.0f);
    // A character scaled below 1 keeps the body of scale 1 (movement::bodyScale).
    bodyScale = movement::bodyScale(instance->second.scale);
    radius = size.y * 0.5f * bodyScale;
    height = size.z * bodyScale;
    return true;
}

bool CharacterRenderer::getInstanceKeyBonePivot(uint32_t instanceId, int32_t keyBoneId,
                                               float& outX, float& outY, float& outZ) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;
    for (const auto& bone : mIt->second.data.bones) {
        if (bone.keyBoneId != keyBoneId) continue;
        const float scale = std::max(0.001f, it->second.scale);
        outX = bone.pivot.x * scale;
        outY = bone.pivot.y * scale;
        outZ = bone.pivot.z * scale;
        return true;
    }
    return false;
}

bool CharacterRenderer::getInstanceHeadCentroid(uint32_t instanceId, int32_t keyBoneId,
                                                float& outX, float& outY, float& outZ) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;
    const auto& bones = mIt->second.data.bones;
    const auto& verts = mIt->second.data.vertices;

    // The head's height: the pivot of the key bone asked for.
    float headZ = 0.0f;
    bool found = false;
    for (const auto& bone : bones) {
        if (bone.keyBoneId == keyBoneId) {
            headZ = bone.pivot.z;
            found = true;
            break;
        }
    }
    if (!found) return false;

    // The mesh above that height is the head: vertices from the bone's
    // height to the top of the model's bounds, in the bind pose the
    // vertices are stored in. A muzzle pulls the centroid forward, horns
    // spread it upward, and a broad neck widens it - the centroid is where
    // the head visually is rather than where a neck bone pivots.
    //
    // Weighted toward the bottom of the head: the face sits low in the head
    // region, and hair and ears above it are more vertices than the face is
    // (an unweighted centroid counted a blood elf's hair volume and aimed
    // above the face). The weight is the distance from the top of the head
    // squared, so the face dominates and the crown fades.
    const float topZ = mIt->second.visualBoundMax.z;
    if (topZ <= headZ) return false;
    double sx = 0.0, sy = 0.0, sz = 0.0, sw = 0.0;
    size_t n = 0;
    for (const auto& v : verts) {
        if (v.position.z < headZ || v.position.z > topZ) continue;
        const double w = static_cast<double>(topZ - v.position.z) *
                         static_cast<double>(topZ - v.position.z);
        sx += v.position.x * w;
        sy += v.position.y * w;
        sz += v.position.z * w;
        sw += w;
        ++n;
    }
    if (n < 16 || sw <= 0.0) return false;  // a head is more than a handful

    const float scale = std::max(0.001f, it->second.scale);
    outX = static_cast<float>(sx / sw) * scale;
    outY = static_cast<float>(sy / sw) * scale;
    outZ = static_cast<float>(sz / sw) * scale;
    return true;
}

bool CharacterRenderer::getInstanceKeyBoneAnimatedPos(uint32_t instanceId, int32_t keyBoneId,
                                                      float& outX, float& outY, float& outZ) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;
    const auto& bones = mIt->second.data.bones;
    const auto& mats = it->second.boneMatrices;
    if (mats.empty()) return false;
    for (size_t i = 0; i < bones.size() && i < mats.size(); ++i) {
        if (bones[i].keyBoneId != keyBoneId) continue;
        // The local transform is T(pivot)*T*R*S*T(-pivot) - identity at rest -
        // so the matrix is a delta from the bind pose and the animated
        // position of the bone is its pivot plus that delta.
        const float scale = std::max(0.001f, it->second.scale);
        outX = (bones[i].pivot.x + mats[i][3][0]) * scale;
        outY = (bones[i].pivot.y + mats[i][3][1]) * scale;
        outZ = (bones[i].pivot.z + mats[i][3][2]) * scale;
        return true;
    }
    return false;
}

bool CharacterRenderer::getInstanceHeight(uint32_t instanceId, float& outHeight) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;

    // The tight bind-pose bounds, which is where the top of the head is. The
    // M2 header's own box describes collision on a good many models and can
    // come out shorter than the thing it encloses, so it is the fallback.
    float top = mIt->second.visualBoundMax.z;
    if (top <= 0.001f) top = mIt->second.data.boundMax.z;
    if (top <= 0.001f) return false;

    outHeight = top * std::max(0.001f, it->second.scale);
    return true;
}

bool CharacterRenderer::getInstanceFootZ(uint32_t instanceId, float& outFootZ) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    auto mIt = models.find(it->second.modelId);
    if (mIt == models.end()) return false;

    const auto& inst = it->second;
    const auto& model = mIt->second.data;
    float scale = std::max(0.001f, inst.scale);
    outFootZ = inst.position.z + model.boundMin.z * scale;
    return true;
}

void CharacterRenderer::setInstanceReplaced(uint32_t instanceId, bool replaced) {
    instances.at(instanceId).replaced = replaced;
}

bool CharacterRenderer::isInstanceDrawnVisible(uint32_t instanceId, float& cameraOpacity) const {
    const auto& instance = instances.at(instanceId);
    cameraOpacity = instance.cameraOpacity;
    return instance.visible;
}

bool CharacterRenderer::getInstanceRotation(uint32_t instanceId, glm::vec3& outRotation) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    outRotation = it->second.rotation;
    return true;
}

bool CharacterRenderer::getInstanceYaw(uint32_t instanceId, float& outYaw) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    outYaw = it->second.rotation.z;
    return true;
}

bool CharacterRenderer::getInstancePosition(uint32_t instanceId, glm::vec3& outPos) const {
    auto it = instances.find(instanceId);
    if (it == instances.end()) return false;
    outPos = it->second.position;
    return true;
}

void CharacterRenderer::detachWeapon(uint32_t charInstanceId, uint32_t attachmentId) {
    detachWeapons(charInstanceId, [attachmentId](const WeaponAttachment& wa) {
        return wa.attachmentId == attachmentId && !wa.isKitOverride;
    });
}

void CharacterRenderer::detachWeapons(uint32_t charInstanceId,
                                      const std::function<bool(const WeaponAttachment&)>& match) {
    auto charIt = instances.find(charInstanceId);
    if (charIt == instances.end()) return;
    auto& attachments = charIt->second.weaponAttachments;

    for (auto it = attachments.begin(); it != attachments.end();) {
        if (!match(*it)) { ++it; continue; }
        // Collect model ids before erasing the attachment, then unload the
        // ones no instance still uses (each attach allocates a fresh id).
        std::vector<uint32_t> modelIds;
        modelIds.push_back(it->weaponModelId);
        for (const auto& fx : it->effects) {
            removeInstance(fx.effectInstanceId);
            modelIds.push_back(fx.effectModelId);
        }
        removeInstance(it->weaponInstanceId);
        const uint32_t attachmentId = it->attachmentId;
        it = attachments.erase(it);
        for (uint32_t mid : modelIds) unloadModelIfUnused(mid);
        core::Logger::getInstance().info("Detached weapon from instance ", charInstanceId,
            " attachment ", attachmentId);
    }
}

void CharacterRenderer::unloadModelIfUnused(uint32_t modelId) {
    auto modelIt = models.find(modelId);
    if (modelIt == models.end()) return;
    for (const auto& p : instances) {
        if (p.second.modelId == modelId) return;
    }
    destroyModelGPU(modelIt->second, /*defer=*/true);
    models.erase(modelIt);
}

bool CharacterRenderer::attachWeaponEffect(uint32_t charInstanceId, uint32_t attachmentId,
                                           int8_t heldSheathState, uint32_t visualSlot,
                                           const pipeline::M2Model& effectModel,
                                           uint32_t effectModelId) {
    auto charIt = instances.find(charInstanceId);
    if (charIt == instances.end()) return false;

    auto& attachments = charIt->second.weaponAttachments;
    auto waIt = std::find_if(attachments.begin(), attachments.end(),
                             [&](const WeaponAttachment& wa) {
                                 return wa.attachmentId == attachmentId &&
                                        wa.heldSheathState == heldSheathState;
                             });
    if (waIt == attachments.end()) return false;  // no weapon to hang the effect on

    // The ItemVisuals slot names the attachment point on the weapon model itself.
    uint16_t boneIndex = 0;
    glm::vec3 offset(0.0f);
    if (!findAttachmentBone(waIt->weaponModelId, visualSlot, boneIndex, offset)) return false;

    if (models.find(effectModelId) == models.end()) {
        if (!loadModel(effectModel, effectModelId)) {
            core::Logger::getInstance().warning("attachWeaponEffect: failed to load effect model ",
                                                effectModelId);
            return false;
        }
    }

    uint32_t effectInstanceId = createInstance(effectModelId, glm::vec3(0.0f));
    if (effectInstanceId == 0) return false;

    auto fxIt = instances.find(effectInstanceId);
    if (fxIt == instances.end()) return false;
    fxIt->second.hasOverrideModelMatrix = true;
    fxIt->second.isEffectModel = true;
    fxIt->second.animationLoop = true;
    fxIt->second.opacity = charIt->second.opacity;
    fxIt->second.cameraOpacity = charIt->second.cameraOpacity;
    fxIt->second.kitColor = charIt->second.kitColor;
    fxIt->second.kitLight = charIt->second.kitLight;
    fxIt->second.kitLightRemaining = charIt->second.kitLightRemaining;
    fxIt->second.kitOpacity = fxIt->second.kitOpacityTarget = charIt->second.kitOpacity;

    WeaponEffectAttachment fx;
    fx.effectModelId = effectModelId;
    fx.effectInstanceId = effectInstanceId;
    fx.boneIndex = boneIndex;
    fx.offset = offset;
    waIt->effects.push_back(fx);

    core::Logger::getInstance().debug("Attached item visual model ", effectModelId,
        " to weapon at attachment ", attachmentId, " (visual slot ", visualSlot, ")");
    return true;
}

void CharacterRenderer::setInstanceSceneModel(uint32_t instanceId, bool isScene) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) it->second.isSceneModel = isScene;
}

void CharacterRenderer::setInstanceCreatureMaterialRules(uint32_t instanceId, bool enabled) {
    auto it = instances.find(instanceId);
    if (it != instances.end()) it->second.creatureMaterialRules = enabled;
}

void CharacterRenderer::detachWeaponEffects(uint32_t charInstanceId, uint32_t attachmentId,
                                            int8_t heldSheathState) {
    auto charIt = instances.find(charInstanceId);
    if (charIt == instances.end()) return;

    for (auto& wa : charIt->second.weaponAttachments) {
        if (wa.attachmentId != attachmentId || wa.heldSheathState != heldSheathState) continue;
        std::vector<uint32_t> modelIds;
        for (const auto& fx : wa.effects) {
            removeInstance(fx.effectInstanceId);
            modelIds.push_back(fx.effectModelId);
        }
        wa.effects.clear();
        for (uint32_t mid : modelIds) unloadModelIfUnused(mid);
        return;
    }
}

bool CharacterRenderer::getAttachmentTransform(uint32_t instanceId, uint32_t attachmentId, glm::mat4& outTransform) {
    auto instIt = instances.find(instanceId);
    if (instIt == instances.end()) return false;
    const auto& instance = instIt->second;

    // Find attachment point using shared lookup logic
    uint16_t boneIndex = 0;
    glm::vec3 offset(0.0f);
    if (!findAttachmentBone(instance.modelId, attachmentId, boneIndex, offset)) {
        return false;
    }

    // Get bone matrix
    glm::mat4 boneMat(1.0f);
    if (boneIndex < instance.boneMatrices.size()) {
        boneMat = instance.boneMatrices[boneIndex];
    }

    // Compute world transform: modelMatrix * boneMatrix * offsetTranslation
    glm::mat4 modelMat = instance.hasOverrideModelMatrix
        ? instance.overrideModelMatrix
        : getModelMatrix(instance);

    outTransform = modelMat * boneMat * glm::translate(glm::mat4(1.0f), offset);
    return true;
}

bool CharacterRenderer::getBonePointTransform(uint32_t instanceId, uint16_t boneIndex,
                                              const glm::vec3& localOffset,
                                              glm::mat4& outTransform) const {
    auto instIt = instances.find(instanceId);
    if (instIt == instances.end()) return false;
    const auto& instance = instIt->second;
    if (boneIndex >= instance.boneMatrices.size()) return false;

    const glm::mat4 modelMat = instance.hasOverrideModelMatrix
        ? instance.overrideModelMatrix
        : getModelMatrix(instance);
    outTransform = modelMat * instance.boneMatrices[boneIndex] * glm::translate(glm::mat4(1.0f), localOffset);
    return true;
}

bool CharacterRenderer::getRangedShotLaunchTransform(uint32_t instanceId, uint32_t shootAnimId,
                                                     uint32_t fallbackAttachmentId, bool preferWeaponMuzzle,
                                                     glm::mat4& outTransform) {
    auto instIt = instances.find(instanceId);
    if (instIt == instances.end()) return false;
    const auto& instance = instIt->second;
    auto modelIt = models.find(instance.modelId);
    if (modelIt == models.end()) return false;
    const auto& model = modelIt->second.data;

    const glm::mat4 charModelMat = instance.hasOverrideModelMatrix
        ? instance.overrideModelMatrix
        : getModelMatrix(instance);

    uint32_t effectiveAnimId = 0;
    if (instance.currentAnimationId == anim::ATTACK_RIFLE ||
        (instance.upperBodySequenceIndex >= 0 &&
         static_cast<size_t>(instance.upperBodySequenceIndex) < model.sequences.size() &&
         model.sequences[instance.upperBodySequenceIndex].id == anim::ATTACK_RIFLE)) {
        effectiveAnimId = anim::ATTACK_RIFLE;
    } else if (shootAnimId != 0 && hasAnimation(instanceId, shootAnimId)) {
        effectiveAnimId = shootAnimId;
    } else if (shootAnimId == anim::ATTACK_BOW && hasAnimation(instanceId, anim::FIRE_BOW)) {
        effectiveAnimId = anim::FIRE_BOW;
    } else if (shootAnimId == anim::FIRE_BOW && hasAnimation(instanceId, anim::ATTACK_BOW)) {
        effectiveAnimId = anim::ATTACK_BOW;
    }

    auto evalCharBone = [&](uint16_t boneIdx, glm::mat4& outBoneMat) -> bool {
        if (effectiveAnimId != 0 &&
            evaluateModelBoneAtAnimation(model, boneIdx, effectiveAnimId, 0.0f,
                                         instance.globalSequenceTime, instance.torsoYawOverrideRad,
                                         outBoneMat, instance.headYawOverrideRad)) {
            return true;
        }
        if (boneIdx < instance.boneMatrices.size()) {
            outBoneMat = instance.boneMatrices[boneIdx];
            return true;
        }
        return false;
    };

    if (preferWeaponMuzzle) {
        for (const auto& wa : instance.weaponAttachments) {
            const bool isRangedSlot = (wa.heldSheathState == 2);
            const bool isUnsheathedHand = !weaponSheathed(instance, wa) &&
                                          (wa.attachmentId == 1 || wa.attachmentId == 2);
            if (!isRangedSlot && !isUnsheathedHand) continue;

            uint16_t muzBone = 0;
            glm::vec3 muzOffset(0.0f);
            if (!findAttachmentBone(wa.weaponModelId, kAttachRangedMuzzleId, muzBone, muzOffset)) {
                continue;
            }
            glm::mat4 charBoneMat(1.0f);
            if (!evalCharBone(wa.boneIndex, charBoneMat)) continue;
            const glm::mat4 weaponMat =
                charModelMat * charBoneMat * glm::translate(glm::mat4(1.0f), wa.offset) * wa.localTransform;
            glm::mat4 weaponBoneMat(1.0f);
            if (auto weapIt = instances.find(wa.weaponInstanceId);
                weapIt != instances.end() && muzBone < weapIt->second.boneMatrices.size()) {
                weaponBoneMat = weapIt->second.boneMatrices[muzBone];
            }
            outTransform = weaponMat * weaponBoneMat * glm::translate(glm::mat4(1.0f), muzOffset);
            return true;
        }
    }

    const uint32_t candidates[2] = {
        fallbackAttachmentId,
        (fallbackAttachmentId == 2u) ? 1u : 2u,
    };
    for (uint32_t attachId : candidates) {
        if (attachId == 0) continue;
        if (effectiveAnimId != 0) {
            glm::mat4 modelAttachMat(1.0f);
            if (evaluateModelAttachmentAtAnimation(model, attachId, effectiveAnimId, 0.0f,
                                                   instance.globalSequenceTime, instance.torsoYawOverrideRad,
                                                   modelAttachMat, instance.headYawOverrideRad)) {
                outTransform = charModelMat * modelAttachMat;
                return true;
            }
        }
        if (getAttachmentTransform(instanceId, attachId, outTransform)) {
            return true;
        }
    }
    return false;
}

void CharacterRenderer::dumpAnimations(uint32_t instanceId) const {
    auto instIt = instances.find(instanceId);
    if (instIt == instances.end()) {
        core::Logger::getInstance().info("dumpAnimations: instance ", instanceId, " not found");
        return;
    }
    const auto& instance = instIt->second;

    auto modelIt = models.find(instance.modelId);
    if (modelIt == models.end()) {
        core::Logger::getInstance().info("dumpAnimations: model not found for instance ", instanceId);
        return;
    }
    const auto& model = modelIt->second.data;

    core::Logger::getInstance().info("=== Animation dump for ", model.name, " ===");
    core::Logger::getInstance().info("Total animations: ", model.sequences.size());

    for (size_t i = 0; i < model.sequences.size(); i++) {
        const auto& seq = model.sequences[i];
        core::Logger::getInstance().info("  [", i, "] animId=", seq.id,
            " variation=", seq.variationIndex,
            " duration=", seq.duration, "ms",
            " speed=", seq.movingSpeed,
            " flags=0x", std::hex, seq.flags, std::dec);
    }
    core::Logger::getInstance().info("=== End animation dump ===");
}

void CharacterRenderer::recreatePipelines() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();

    // Destroy old main-pass pipelines (NOT shadow, NOT pipeline layout)
    destroy(device, opaquePipeline_);
    destroy(device, alphaTestPipeline_);
    destroy(device, alphaPipeline_);
    destroy(device, additivePipeline_);
    destroy(device, modPipeline_);
    destroy(device, mod2xPipeline_);
    destroy(device, translucentPipeline_);
    destroy(device, cameraDepthPipeline_);
    destroy(device, cameraFadePipeline_);
    destroy(device, fadeAlphaPipeline_);
    destroy(device, fadeAdditivePipeline_);
    destroy(device, fadeModPipeline_);
    destroy(device, fadeMod2xPipeline_);
    for (auto& [twoSided, culledPipeline] : culledPipelines_) destroy(device, culledPipeline);
    culledPipelines_.clear();
    for (auto& [base, p] : noDepthTestPipelines_) destroy(device, p);
    noDepthTestPipelines_.clear();

    // --- Load shaders ---
    rendering::VkShaderModule charVert, charFrag;
    if (!charVert.loadFromFile(device, "assets/shaders/character.vert.spv") ||
        !charFrag.loadFromFile(device, "assets/shaders/character.frag.spv")) {
        LOG_ERROR("CharacterRenderer::recreatePipelines: missing required shaders");
        return;
    }

    VkRenderPass mainPass = renderPassOverride_ ? renderPassOverride_ : vkCtx_->getImGuiRenderPass();
    VkSampleCountFlagBits samples = renderPassOverride_ ? msaaSamplesOverride_ : vkCtx_->getMsaaSamples();

    LOG_INFO("CharacterRenderer::recreatePipelines: renderPass=", (void*)mainPass,
             " samples=", static_cast<int>(samples),
             " pipelineLayout=", (void*)pipelineLayout_);

    buildMainPassPipelines(device, mainPass, samples, charVert, charFrag);

    charVert.destroy();
    charFrag.destroy();

    if (!opaquePipeline_ || !alphaTestPipeline_ || !alphaPipeline_ || !additivePipeline_ ||
        !modPipeline_ || !mod2xPipeline_ || !translucentPipeline_ || !cameraDepthPipeline_ || !cameraFadePipeline_ ||
        !fadeAlphaPipeline_ || !fadeAdditivePipeline_ || !fadeModPipeline_ || !fadeMod2xPipeline_) {
        LOG_ERROR("CharacterRenderer::recreatePipelines FAILED: opaque=", (void*)opaquePipeline_,
                  " alphaTest=", (void*)alphaTestPipeline_,
                  " alpha=", (void*)alphaPipeline_,
                  " additive=", (void*)additivePipeline_,
                  " renderPass=", (void*)mainPass, " samples=", static_cast<int>(samples));
    } else {
        LOG_INFO("CharacterRenderer: pipelines recreated successfully (samples=",
                 static_cast<int>(samples), ")");
    }
}

} // namespace rendering
} // namespace wowee
