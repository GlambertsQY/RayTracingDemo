#pragma once

#include "render/GpuScene.h"
#include "render/RenderSettings.h"
#include "vulkan/Resources.h"

#include <glm/glm.hpp>
#include <volk.h>

#include <vector>

class Context;

// CPU/GPU 共享的阴影常量（scalar layout，逐帧写入 SSBO）
struct ShadowConstants
{
    glm::mat4 cascadeMatrices[4];   // 0..2 = CSM 级联，3 = 覆盖整个视锥的单张阴影图
    glm::vec4 splitFars;            // xyz = CSM 每级远平面（相机前向距离），w = 单图远平面
    glm::vec4 texelWorldSizes;      // xyz = CSM 每级 texel 世界尺寸，w = 单图
    glm::vec4 biasParams;           // x = 深度偏移, y = 法线偏移（texel 倍数）, zw = 保留
};

// 太阳方向的光栅化阴影图：3 级 CSM + 1 张全视锥图，逐帧重建以支持动态阴影
class ShadowMap
{
public:
    static constexpr uint32_t kCascadeCount = 3;
    static constexpr uint32_t kLayerCount = 4;   // 3 CSM + 1 单图

    void init(Context& context, Resources& resources);
    void destroy();
    void setScene(const GpuScene& scene);

    // 根据当前相机/太阳拟合级联并写入常量；内部决定本帧是否需要阴影 Pass
    void update(const FrameConstants& constants);
    void record(VkCommandBuffer cmd);

    bool enabled() const { return m_enabled; }
    VkImageView mapView() const { return m_mapView; }
    VkSampler sampler() const { return m_sampler; }
    Buffer& constantsBuffer() { return m_constants; }
    uint32_t mapSize() const { return m_mapSize; }

private:
    void createImages();
    void destroyImages();
    void createPipeline();
    void updateConstants(const FrameConstants& constants);

    Context* m_context = nullptr;
    Resources* m_resources = nullptr;
    const GpuScene* m_scene = nullptr;

    VkImage m_mapImage = VK_NULL_HANDLE;
    VmaAllocation m_mapAllocation = VK_NULL_HANDLE;
    VkImageView m_mapView = VK_NULL_HANDLE;             // 4 层数组视图，供着色器采样
    VkImageView m_layerViews[kLayerCount]{};
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkFormat m_format = VK_FORMAT_D32_SFLOAT;
    uint32_t m_mapSize = 2048;

    VkPipeline m_pipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;

    Buffer m_constants;
    ShadowConstants m_cpu{};
    bool m_enabled = false;
    bool m_imagesReady = false;
};
