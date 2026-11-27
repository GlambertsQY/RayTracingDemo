#pragma once

#include "render/AccelerationStructure.h"
#include "render/RenderSettings.h"
#include "scene/Scene.h"
#include "vulkan/Resources.h"

#include <volk.h>
#include <vector>

class Context;

class GpuScene
{
public:
    void create(Context& context, Resources& resources, const Scene& scene);
    void destroy();

    // 动态实例：更新单个实例的世界变换，下一帧记录 TLAS refit
    void setInstanceTransform(uint32_t instanceIndex, const glm::mat4& transform);
    void recordTlasUpdate(VkCommandBuffer cmd);

    // CPU 侧几何数据：供光栅化阴影图 Pass 遍历实例
    const std::vector<GpuMesh>&     meshes() const { return m_meshes; }
    const std::vector<GpuInstance>& instances() const { return m_instances; }
    const std::vector<glm::mat4>&   instanceTransforms() const { return m_instanceTransforms; }

    Buffer vertexBuffer;
    Buffer indexBuffer;
    Buffer meshBuffer;
    Buffer instanceBuffer;
    Buffer materialBuffer;
    Buffer lightBuffer;

    std::vector<Image> textures;      // [0] = 白色, [1] = 平坦法线
    VkSampler sampler = VK_NULL_HANDLE;

    std::vector<AccelStructure> blas;
    AccelStructure tlas;

    uint32_t triangleCount = 0;
    uint32_t instanceCount = 0;
    uint32_t lightCount = 0;
    uint32_t textureCount = 0;

private:
    Context* m_context = nullptr;
    Resources* m_resources = nullptr;

    Buffer m_tlasInstanceBuffer;
    std::vector<int32_t> m_instanceToTlas;   // 场景实例下标 -> TLAS 实例下标（-1 = 无效）
    bool m_tlasDirty = false;

    std::vector<GpuMesh> m_meshes;
    std::vector<GpuInstance> m_instances;
    std::vector<glm::mat4> m_instanceTransforms;
};
