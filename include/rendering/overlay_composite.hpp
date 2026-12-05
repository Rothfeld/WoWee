#pragma once

#include "core/logger.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"

namespace wowee::rendering {

inline bool ensureOverlayComposite(VkContext& context, VkPipeline& pipeline, VkFormat& currentFormat,
                                   VkPipelineLayout layout, const char* fragmentPath,
                                   const char* label, VkBlendFactor destination) {
    const VkFormat format = context.getSwapchainFormat();
    if (pipeline != VK_NULL_HANDLE && format == currentFormat) return true;
    VkDevice device = context.getDevice();
    if (pipeline != VK_NULL_HANDLE) vkDeviceWaitIdle(device);
    destroy(device, pipeline);

    ShaderPair shaders = loadShaderPair(device, "assets/shaders/postprocess.vert.spv",
                                        fragmentPath, label);
    if (!shaders) return false;

    VkPipelineColorBlendAttachmentState add{};
    add.blendEnable = VK_TRUE;
    add.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    add.dstColorBlendFactor = destination;
    add.colorBlendOp = VK_BLEND_OP_ADD;
    add.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    add.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    add.alphaBlendOp = VK_BLEND_OP_ADD;
    add.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;

    pipeline = PipelineBuilder()
        .setShaders(shaders.vertStage, shaders.fragStage)
        .setVertexInput({}, {})
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setNoDepthTest()
        .setColorBlendAttachment(add)
        .setMultisample(VK_SAMPLE_COUNT_1_BIT)
        .setLayout(layout)
        .setRenderPass(context.getOverlayRenderPass())
        .setDynamicStates({VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR})
        .build(device, context.getPipelineCache());
    if (pipeline == VK_NULL_HANDLE) {
        LOG_ERROR(label, ": failed to create composite pipeline");
        return false;
    }
    currentFormat = format;
    return true;
}

} // namespace wowee::rendering
