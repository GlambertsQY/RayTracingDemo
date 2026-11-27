#include "render/ShadowMap.h"

#include "common/Assets.h"
#include "common/Log.h"
#include "vulkan/Context.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <vector>

namespace
{
constexpr uint32_t kLayerSingle = ShadowMap::kLayerCount - 1;

VkShaderModule loadShaderModule(Context& context, const char* name)
{
    std::vector<uint8_t> code;
    if (!assets::readShader(name, code) || code.empty() || code.size() % 4 != 0)
    {
        RT_FATAL("Failed to load shader: %s", name);
    }

    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = code.size();
    info.pCode = reinterpret_cast<const uint32_t*>(code.data());

    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(context.device, &info, nullptr, &module) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create shader module: %s", name);
    }
    return module;
}

// 相机前向视锥的 8 个角点（z 为沿相机前向的距离）
void frustumCorners(const FrameConstants& fc, float zNear, float zFar, glm::vec3 out[8])
{
    const glm::vec3 camPos(fc.camPos);
    const glm::vec3 forward = glm::normalize(glm::vec3(fc.camForward));
    const glm::vec3 right = glm::normalize(glm::vec3(fc.camRight));
    const glm::vec3 up = glm::normalize(glm::vec3(fc.camUp));
    const float tanHalf = std::tan(fc.fov * 0.5f);
    const float aspect = fc.resolution.x / std::max(fc.resolution.y, 1.0f);

    int index = 0;
    for (float z : {zNear, zFar})
    {
        const float h = tanHalf * z;
        const float w = h * aspect;
        for (int sy = -1; sy <= 1; sy += 2)
        {
            for (int sx = -1; sx <= 1; sx += 2)
            {
                out[index++] =
                    camPos + forward * z + right * (static_cast<float>(sx) * w) + up * (static_cast<float>(sy) * h);
            }
        }
    }
}

float mixf(float a, float b, float t)
{
    return a + (b - a) * t;
}
} // namespace

void ShadowMap::init(Context& context, Resources& resources)
{
    m_context = &context;
    m_resources = &resources;

#if defined(__ANDROID__)
    m_mapSize = 1024;
#else
    m_mapSize = 2048;
#endif

    m_constants = resources.createBuffer(sizeof(ShadowConstants), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                         VMA_MEMORY_USAGE_CPU_ONLY, true);
    if (m_constants.mapped)
    {
        std::memset(m_constants.mapped, 0, sizeof(ShadowConstants));
    }
    for (glm::mat4& matrix : m_cpu.cascadeMatrices)
    {
        matrix = glm::mat4(1.0f);
    }
    m_cpu.splitFars = glm::vec4(10.0f, 30.0f, 60.0f, 60.0f);
    m_cpu.texelWorldSizes = glm::vec4(0.05f);
    m_cpu.biasParams = glm::vec4(0.0008f, 2.0f, 0.0f, 0.0f);

    createImages();
    createPipeline();

    RT_LOG("Shadow map: %u x %u x %u layers (CSM %u + single)", m_mapSize, m_mapSize, kLayerCount, kCascadeCount);
}

void ShadowMap::createImages()
{
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = m_format;
    info.extent = {m_mapSize, m_mapSize, 1};
    info.mipLevels = 1;
    info.arrayLayers = kLayerCount;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    if (vmaCreateImage(m_context->allocator, &info, &allocInfo, &m_mapImage, &m_mapAllocation, nullptr) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create shadow map image");
    }

    // 采样用：整个数组视图
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = m_mapImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewInfo.format = m_format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, kLayerCount};
    if (vkCreateImageView(m_context->device, &viewInfo, nullptr, &m_mapView) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create shadow map array view");
    }

    // 逐层渲染附件视图
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    for (uint32_t layer = 0; layer < kLayerCount; ++layer)
    {
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1};
        if (vkCreateImageView(m_context->device, &viewInfo, nullptr, &m_layerViews[layer]) != VK_SUCCESS)
        {
            RT_FATAL("Failed to create shadow map layer view");
        }
    }

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    samplerInfo.compareEnable = VK_FALSE;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = 0.0f;
    if (vkCreateSampler(m_context->device, &samplerInfo, nullptr, &m_sampler) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create shadow map sampler");
    }

    m_resources->immediate([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = m_mapImage;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, kLayerCount};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &barrier);
    });

    m_imagesReady = true;
}

void ShadowMap::createPipeline()
{
    VkDevice device = m_context->device;

    VkShaderModule vert = loadShaderModule(*m_context, "shadow_sm.vert.spv");
    VkShaderModule frag = loadShaderModule(*m_context, "shadow_sm.frag.spv");

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = sizeof(Vertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attribute{};
    attribute.location = 0;
    attribute.binding = 0;
    attribute.format = VK_FORMAT_R32G32B32_SFLOAT;
    attribute.offset = offsetof(Vertex, position);

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &binding;
    vertexInput.vertexAttributeDescriptionCount = 1;
    vertexInput.pVertexAttributeDescriptions = &attribute;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.depthBiasEnable = VK_TRUE;
    raster.depthBiasConstantFactor = 1.5f;
    raster.depthBiasSlopeFactor = 2.0f;
    raster.depthBiasClamp = 0.0f;
    raster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    depthStencil.depthBoundsTestEnable = VK_FALSE;
    depthStencil.stencilTestEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};

    VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(glm::mat4);

    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create shadow pass pipeline layout");
    }

    VkPipelineRenderingCreateInfo renderingInfo{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    renderingInfo.depthAttachmentFormat = m_format;

    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &renderingInfo;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &inputAssembly;
    info.pViewportState = &viewportState;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depthStencil;
    info.pColorBlendState = &colorBlend;
    info.pDynamicState = &dynamicState;
    info.layout = m_pipelineLayout;
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create shadow map pipeline");
    }

    vkDestroyShaderModule(device, vert, nullptr);
    vkDestroyShaderModule(device, frag, nullptr);
}

void ShadowMap::setScene(const GpuScene& scene)
{
    m_scene = &scene;
}

void ShadowMap::update(const FrameConstants& constants)
{
    m_enabled = m_imagesReady && m_scene != nullptr &&
                (constants.shadowCompare != 0u || constants.shadowTechnique >= 2u);
    if (!m_enabled)
    {
        return;
    }

    updateConstants(constants);

    if (m_constants.mapped)
    {
        std::memcpy(m_constants.mapped, &m_cpu, sizeof(ShadowConstants));
    }
}

void ShadowMap::updateConstants(const FrameConstants& fc)
{
    // 阴影覆盖距离：沿用场景尺度（fogDistance 由场景半径推导）
    const float shadowFar = glm::clamp(fc.fogDistance * 1.4f, 35.0f, 200.0f);
    const float zNear = 0.5f;
    const float casterMargin = glm::clamp(fc.fogDistance * 0.2f, 10.0f, 120.0f);

    // 混合对数/均匀分割：近距离级联小而精细，远距离覆盖完整视锥
    float splits[kCascadeCount + 1] = {zNear, 0.0f, 0.0f, shadowFar};
    for (uint32_t i = 1; i < kCascadeCount; ++i)
    {
        const float p = static_cast<float>(i) / static_cast<float>(kCascadeCount);
        const float uniform = mixf(zNear, shadowFar, p);
        const float logarithmic = zNear * std::pow(shadowFar / zNear, p);
        splits[i] = mixf(uniform, logarithmic, 0.55f);
    }
    for (uint32_t i = 1; i <= kCascadeCount; ++i)
    {
        splits[i] = std::max(splits[i], splits[i - 1] + 0.5f);
    }
    splits[kCascadeCount] = shadowFar;

    const glm::vec3 lightDir = glm::normalize(glm::vec3(fc.sunDir) + glm::vec3(0.0f, 1e-5f, 0.0f));
    const glm::vec3 lightUp = std::abs(lightDir.y) > 0.98f ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(0.0f, 1.0f, 0.0f);

    auto fitLayer = [&](float zNearSplit, float zFarSplit, uint32_t layer) {
        glm::vec3 corners[8];
        frustumCorners(fc, zNearSplit, zFarSplit, corners);

        glm::vec3 center(0.0f);
        for (const glm::vec3& corner : corners)
        {
            center += corner;
        }
        center /= 8.0f;

        const glm::mat4 lightView =
            glm::lookAt(center + lightDir * 512.0f, center, lightUp);

        glm::vec3 mn(FLT_MAX);
        glm::vec3 mx(-FLT_MAX);
        for (const glm::vec3& corner : corners)
        {
            const glm::vec3 ls = glm::vec3(lightView * glm::vec4(corner, 1.0f));
            mn = glm::min(mn, ls);
            mx = glm::max(mx, ls);
        }

        glm::vec2 extent = (glm::vec2(mx) - glm::vec2(mn)) * 0.5f * 1.06f + glm::vec2(2.0f);
        extent = glm::max(extent, glm::vec2(1.0f));
        glm::vec2 center2 = (glm::vec2(mx) + glm::vec2(mn)) * 0.5f;

        const float texelX = 2.0f * extent.x / static_cast<float>(m_mapSize);
        const float texelY = 2.0f * extent.y / static_cast<float>(m_mapSize);
        // 对齐到 texel 网格，降低相机/太阳移动时的阴影抖动
        center2.x = std::floor(center2.x / texelX) * texelX;
        center2.y = std::floor(center2.y / texelY) * texelY;

        float nearZ = -mx.z - casterMargin;
        float farZ = -mn.z + 10.0f;
        nearZ = std::max(nearZ, 0.05f);
        farZ = std::max(farZ, nearZ + 1.0f);

        const glm::mat4 projection = glm::orthoRH_ZO(center2.x - extent.x, center2.x + extent.x,
                                                     center2.y - extent.y, center2.y + extent.y, nearZ, farZ);

        m_cpu.cascadeMatrices[layer] = projection * lightView;
        m_cpu.texelWorldSizes[layer] = std::max(texelX, texelY);
    };

    for (uint32_t i = 0; i < kCascadeCount; ++i)
    {
        fitLayer(splits[i], splits[i + 1], i);
    }
    fitLayer(zNear, shadowFar, kLayerSingle);

    m_cpu.splitFars = glm::vec4(splits[1], splits[2], splits[3], shadowFar);
    // 深度偏移按 texel 尺度缩放，法线偏移以 texel 的倍数表示
    m_cpu.biasParams = glm::vec4(0.0006f, 2.0f, 0.0f, 0.0f);
}

void ShadowMap::record(VkCommandBuffer cmd)
{
    if (!m_enabled || !m_imagesReady || m_scene == nullptr || m_pipeline == VK_NULL_HANDLE)
    {
        return;
    }

    VkImageMemoryBarrier toAttachment{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toAttachment.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    toAttachment.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    toAttachment.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toAttachment.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toAttachment.image = m_mapImage;
    toAttachment.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, kLayerCount};
    toAttachment.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toAttachment.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    // ALL_COMMANDS 同时覆盖 compute（ray query）与 ray tracing pipeline 的读取，
    // 也避免在未启用 RT pipeline 扩展的平台上使用对应 stage 标志
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &toAttachment);

    const auto& meshes = m_scene->meshes();
    const auto& instances = m_scene->instances();
    const auto& transforms = m_scene->instanceTransforms();

    VkDeviceSize vertexOffset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &m_scene->vertexBuffer.buffer, &vertexOffset);
    vkCmdBindIndexBuffer(cmd, m_scene->indexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

    VkViewport viewport{0.0f, 0.0f, static_cast<float>(m_mapSize), static_cast<float>(m_mapSize), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, {m_mapSize, m_mapSize}};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    for (uint32_t layer = 0; layer < kLayerCount; ++layer)
    {
        VkRenderingAttachmentInfo depthAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depthAttachment.imageView = m_layerViews[layer];
        depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAttachment.clearValue.depthStencil = {1.0f, 0};

        VkRenderingInfo renderInfo{VK_STRUCTURE_TYPE_RENDERING_INFO};
        renderInfo.renderArea = {{0, 0}, {m_mapSize, m_mapSize}};
        renderInfo.layerCount = 1;
        renderInfo.colorAttachmentCount = 0;
        renderInfo.pDepthAttachment = &depthAttachment;

        vkCmdBeginRendering(cmd, &renderInfo);

        const glm::mat4& lightViewProj = m_cpu.cascadeMatrices[layer];
        for (size_t i = 0; i < instances.size() && i < transforms.size(); ++i)
        {
            const GpuInstance& instance = instances[i];
            if (instance.meshIndex >= meshes.size())
            {
                continue;
            }
            const GpuMesh& mesh = meshes[instance.meshIndex];
            if (mesh.indexCount == 0)
            {
                continue;
            }

            const glm::mat4 mvp = lightViewProj * transforms[i];
            vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(glm::mat4), &mvp);
            vkCmdDrawIndexed(cmd, mesh.indexCount, 1, mesh.firstIndex, 0, 0);
        }

        vkCmdEndRendering(cmd);
    }

    VkImageMemoryBarrier toRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toRead.oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toRead.image = m_mapImage;
    toRead.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, kLayerCount};
    toRead.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &toRead);
}

void ShadowMap::destroyImages()
{
    if (!m_context)
    {
        return;
    }

    VkDevice device = m_context->device;
    if (m_sampler != VK_NULL_HANDLE)
    {
        vkDestroySampler(device, m_sampler, nullptr);
        m_sampler = VK_NULL_HANDLE;
    }
    for (VkImageView& view : m_layerViews)
    {
        if (view != VK_NULL_HANDLE)
        {
            vkDestroyImageView(device, view, nullptr);
            view = VK_NULL_HANDLE;
        }
    }
    if (m_mapView != VK_NULL_HANDLE)
    {
        vkDestroyImageView(device, m_mapView, nullptr);
        m_mapView = VK_NULL_HANDLE;
    }
    if (m_mapImage != VK_NULL_HANDLE)
    {
        vmaDestroyImage(m_context->allocator, m_mapImage, m_mapAllocation);
        m_mapImage = VK_NULL_HANDLE;
        m_mapAllocation = VK_NULL_HANDLE;
    }
    m_imagesReady = false;
}

void ShadowMap::destroy()
{
    if (!m_context)
    {
        return;
    }

    VkDevice device = m_context->device;
    vkDeviceWaitIdle(device);

    if (m_pipeline != VK_NULL_HANDLE)
    {
        vkDestroyPipeline(device, m_pipeline, nullptr);
        m_pipeline = VK_NULL_HANDLE;
    }
    if (m_pipelineLayout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        m_pipelineLayout = VK_NULL_HANDLE;
    }
    destroyImages();
    m_resources->destroyBuffer(m_constants);

    m_context = nullptr;
    m_resources = nullptr;
    m_scene = nullptr;
    m_enabled = false;
}
