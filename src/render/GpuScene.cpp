#include "render/GpuScene.h"

#include "common/Log.h"
#include "vulkan/Context.h"

#include <algorithm>
#include <cstring>

namespace
{
VkTransformMatrixKHR toTransformMatrix(const glm::mat4& m)
{
    VkTransformMatrixKHR result{};
    for (int row = 0; row < 3; ++row)
    {
        for (int column = 0; column < 4; ++column)
        {
            result.matrix[row][column] = m[column][row];
        }
    }
    return result;
}
} // namespace

void GpuScene::create(Context& context, Resources& resources, const Scene& scene)
{
    m_context = &context;
    m_resources = &resources;
    triangleCount = 0;
    m_meshes.clear();
    m_instances.clear();
    m_instanceTransforms.clear();

    // -------------------------------------------------------------- 合并几何
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<GpuMesh> meshes;
    meshes.reserve(scene.meshes.size());

    for (const Mesh& mesh : scene.meshes)
    {
        GpuMesh gpuMesh{};
        gpuMesh.firstIndex = static_cast<uint32_t>(indices.size());
        gpuMesh.indexCount = static_cast<uint32_t>(mesh.indices.size());
        gpuMesh.baseVertex = static_cast<int32_t>(vertices.size());
        gpuMesh.materialIndex = static_cast<uint32_t>(mesh.material);
        meshes.push_back(gpuMesh);

        vertices.insert(vertices.end(), mesh.vertices.begin(), mesh.vertices.end());
        for (uint32_t index : mesh.indices)
        {
            indices.push_back(index + static_cast<uint32_t>(gpuMesh.baseVertex));
        }
        triangleCount += static_cast<uint32_t>(mesh.indices.size() / 3);
    }

    vertexBuffer = resources.createBuffer(
        std::max<VkDeviceSize>(1, vertices.size() * sizeof(Vertex)),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
        VMA_MEMORY_USAGE_CPU_ONLY, true);
    resources.uploadBuffer(vertexBuffer, vertices.data(), vertices.size() * sizeof(Vertex));

    indexBuffer = resources.createBuffer(
        std::max<VkDeviceSize>(1, indices.size() * sizeof(uint32_t)),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
        VMA_MEMORY_USAGE_CPU_ONLY, true);
    resources.uploadBuffer(indexBuffer, indices.data(), indices.size() * sizeof(uint32_t));

    meshBuffer = resources.createBuffer(std::max<VkDeviceSize>(1, meshes.size() * sizeof(GpuMesh)),
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_ONLY, true);
    resources.uploadBuffer(meshBuffer, meshes.data(), meshes.size() * sizeof(GpuMesh));
    m_meshes = meshes;

    // -------------------------------------------------------------- 实例/材质
    std::vector<GpuInstance> gpuInstances;
    gpuInstances.reserve(scene.instances.size());
    m_instanceTransforms.reserve(scene.instances.size());
    for (const Instance& inst : scene.instances)
    {
        GpuInstance g{};
        g.meshIndex = static_cast<uint32_t>(inst.mesh);
        g.materialOverride = inst.material;
        gpuInstances.push_back(g);
        m_instanceTransforms.push_back(inst.transform);
    }
    instanceCount = static_cast<uint32_t>(gpuInstances.size());
    m_instances = gpuInstances;

    instanceBuffer = resources.createBuffer(std::max<VkDeviceSize>(1, gpuInstances.size() * sizeof(GpuInstance)),
                                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_ONLY, true);
    resources.uploadBuffer(instanceBuffer, gpuInstances.data(), gpuInstances.size() * sizeof(GpuInstance));

    std::vector<GpuMaterial> gpuMaterials;
    gpuMaterials.reserve(scene.materials.size());
    for (const Material& mat : scene.materials)
    {
        GpuMaterial g{};
        g.baseColor = glm::vec4(mat.baseColor, 1.0f);
        g.emissive = glm::vec4(mat.emissive, mat.transmission > 0.5f ? 1.0f : 0.0f);
        g.metallic = mat.metallic;
        g.roughness = glm::clamp(mat.roughness, 0.02f, 1.0f);
        g.ior = mat.ior;
        g.alphaCutoff = mat.alphaCutoff;
        g.baseColorTex = mat.baseColorTex >= 0 ? mat.baseColorTex + 2 : 0;
        g.normalTex = mat.normalTex >= 0 ? mat.normalTex + 2 : 1;
        g.mrTex = mat.mrTex >= 0 ? mat.mrTex + 2 : 0;
        g.alphaMode = mat.alphaMode == 1 ? 1 : 0;
        gpuMaterials.push_back(g);
    }
    if (gpuMaterials.empty())
    {
        gpuMaterials.push_back(GpuMaterial{});
    }

    materialBuffer = resources.createBuffer(gpuMaterials.size() * sizeof(GpuMaterial),
                                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_ONLY, true);
    resources.uploadBuffer(materialBuffer, gpuMaterials.data(), gpuMaterials.size() * sizeof(GpuMaterial));

    std::vector<GpuLight> gpuLights;
    gpuLights.reserve(scene.lights.size());
    float totalPower = 0.0f;
    for (const Light& light : scene.lights)
    {
        GpuLight g{};
        g.position = glm::vec4(light.position, static_cast<float>(light.type));
        g.emission = glm::vec4(light.emission, light.radius);
        g.u = glm::vec4(light.u, light.innerCos);
        g.v = glm::vec4(light.v, light.outerCos);

        // 光源重要度采样权重：亮度 × 有效面积（聚光灯用发光强度近似）
        const float radiance = std::max({light.emission.r, light.emission.g, light.emission.b});
        float area = 1.0f;
        if (light.type == 0)
        {
            area = 4.0f * glm::length(glm::cross(light.u, light.v));
        }
        else if (light.type == 1)
        {
            area = 4.0f * 3.14159265f * light.radius * light.radius;
        }
        else
        {
            area = 3.14159265f;
        }
        const float power = std::max(radiance * area, 1e-4f);
        g.sampling = glm::vec4(0.0f, power, 0.0f, 0.0f);
        totalPower += power;
        gpuLights.push_back(g);
    }

    // 归一化为 CDF 上界，shader 内可直接线性搜索
    if (totalPower > 0.0f)
    {
        float accumulated = 0.0f;
        for (GpuLight& g : gpuLights)
        {
            accumulated += g.sampling.y;
            g.sampling.x = accumulated / totalPower;
        }
    }
    lightCount = static_cast<uint32_t>(gpuLights.size());
    if (gpuLights.empty())
    {
        gpuLights.push_back(GpuLight{});
    }

    lightBuffer = resources.createBuffer(gpuLights.size() * sizeof(GpuLight),
                                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_ONLY, true);
    resources.uploadBuffer(lightBuffer, gpuLights.data(), gpuLights.size() * sizeof(GpuLight));

    // ------------------------------------------------------------------ 纹理
    const uint8_t white[4] = {255, 255, 255, 255};
    const uint8_t flatNormal[4] = {128, 128, 255, 255};
    textures.push_back(resources.createTextureImage(VK_FORMAT_R8G8B8A8_UNORM, {1, 1}, white, sizeof(white), false));
    textures.push_back(resources.createTextureImage(VK_FORMAT_R8G8B8A8_UNORM, {1, 1}, flatNormal,
                                                    sizeof(flatNormal), false));

    for (const TextureData& data : scene.textures)
    {
        const VkFormat format = data.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        textures.push_back(resources.createTextureImage(
            format, {static_cast<uint32_t>(data.width), static_cast<uint32_t>(data.height)}, data.pixels.data(),
            data.pixels.size(), true));
    }
    textureCount = static_cast<uint32_t>(textures.size());
    sampler = resources.createSampler(8);

    // ------------------------------------------------------------ 加速结构
    blas.resize(scene.meshes.size());
    for (size_t i = 0; i < scene.meshes.size(); ++i)
    {
        const GpuMesh& gpuMesh = meshes[i];
        if (gpuMesh.indexCount == 0)
        {
            continue;
        }
        const VkDeviceAddress vertexAddress = vertexBuffer.address;
        const VkDeviceAddress indexAddress =
            indexBuffer.address + static_cast<VkDeviceAddress>(gpuMesh.firstIndex) * sizeof(uint32_t);
        blas[i].buildBLAS(context, resources, vertexAddress, static_cast<uint32_t>(vertices.size()), indexAddress,
                          gpuMesh.indexCount, sizeof(Vertex));
    }

    std::vector<VkAccelerationStructureInstanceKHR> asInstances;
    asInstances.reserve(scene.instances.size());
    m_instanceToTlas.assign(scene.instances.size(), -1);
    for (size_t i = 0; i < scene.instances.size(); ++i)
    {
        const Instance& inst = scene.instances[i];
        if (inst.mesh < 0 || inst.mesh >= static_cast<int>(blas.size()) || blas[inst.mesh].handle == VK_NULL_HANDLE)
        {
            continue;
        }

        VkAccelerationStructureDeviceAddressInfoKHR addressInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        addressInfo.accelerationStructure = blas[inst.mesh].handle;

        VkAccelerationStructureInstanceKHR asInstance{};
        asInstance.transform = toTransformMatrix(inst.transform);
        asInstance.instanceCustomIndex = static_cast<uint32_t>(i);
        asInstance.mask = inst.castsShadow ? 0xFF : 0xFE;
        asInstance.instanceShaderBindingTableRecordOffset = 0;
        asInstance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        asInstance.accelerationStructureReference =
            vkGetAccelerationStructureDeviceAddressKHR(context.device, &addressInfo);
        m_instanceToTlas[i] = static_cast<int32_t>(asInstances.size());
        asInstances.push_back(asInstance);
    }

    // 实例缓冲常驻并保持设备地址不变，供逐帧 TLAS refit 使用
    m_tlasInstanceBuffer = resources.createBuffer(
        std::max<VkDeviceSize>(1, asInstances.size() * sizeof(VkAccelerationStructureInstanceKHR)),
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_CPU_ONLY, true);
    if (!asInstances.empty())
    {
        std::memcpy(m_tlasInstanceBuffer.mapped, asInstances.data(),
                    asInstances.size() * sizeof(VkAccelerationStructureInstanceKHR));
    }
    m_tlasDirty = false;

    tlas.buildTLAS(context, resources, m_tlasInstanceBuffer.address, static_cast<uint32_t>(asInstances.size()), true);

    RT_LOG("GpuScene: %zu meshes, %u instances, %u triangles, %zu textures, %u lights", scene.meshes.size(),
           instanceCount, triangleCount, textures.size(), lightCount);
}

void GpuScene::setInstanceTransform(uint32_t instanceIndex, const glm::mat4& transform)
{
    if (instanceIndex >= m_instanceToTlas.size())
    {
        return;
    }
    const int32_t tlasIndex = m_instanceToTlas[instanceIndex];
    if (tlasIndex < 0 || m_tlasInstanceBuffer.mapped == nullptr)
    {
        return;
    }

    auto* instances = static_cast<VkAccelerationStructureInstanceKHR*>(m_tlasInstanceBuffer.mapped);
    instances[tlasIndex].transform = toTransformMatrix(transform);
    if (instanceIndex < m_instanceTransforms.size())
    {
        m_instanceTransforms[instanceIndex] = transform;
    }
    m_tlasDirty = true;
}

void GpuScene::recordTlasUpdate(VkCommandBuffer cmd)
{
    if (!m_tlasDirty)
    {
        return;
    }
    tlas.updateTLAS(cmd);
    m_tlasDirty = false;
}

void GpuScene::destroy()
{
    if (!m_context)
    {
        return;
    }

    tlas.destroy(*m_context);
    for (auto& structure : blas)
    {
        structure.destroy(*m_context);
    }
    blas.clear();

    m_resources->destroyBuffer(vertexBuffer);
    m_resources->destroyBuffer(indexBuffer);
    m_resources->destroyBuffer(meshBuffer);
    m_resources->destroyBuffer(instanceBuffer);
    m_resources->destroyBuffer(materialBuffer);
    m_resources->destroyBuffer(lightBuffer);
    m_resources->destroyBuffer(m_tlasInstanceBuffer);
    m_instanceToTlas.clear();
    m_meshes.clear();
    m_instances.clear();
    m_instanceTransforms.clear();
    m_tlasDirty = false;

    for (auto& texture : textures)
    {
        m_resources->destroyImage(texture);
    }
    textures.clear();

    if (sampler != VK_NULL_HANDLE)
    {
        vkDestroySampler(m_context->device, sampler, nullptr);
        sampler = VK_NULL_HANDLE;
    }

    m_context = nullptr;
}
