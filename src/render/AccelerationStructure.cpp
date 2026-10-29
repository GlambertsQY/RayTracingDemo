#include "render/AccelerationStructure.h"

#include "common/Log.h"
#include "vulkan/Context.h"

#include <algorithm>
#include <cstring>

void AccelStructure::buildBLAS(Context& context, Resources& resources, VkDeviceAddress vertexAddress,
                               uint32_t vertexCount, VkDeviceAddress indexAddress, uint32_t indexCount,
                               uint32_t vertexStride)
{
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geometry.flags = VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
    geometry.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    geometry.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    geometry.geometry.triangles.vertexData.deviceAddress = vertexAddress;
    geometry.geometry.triangles.vertexStride = vertexStride;
    geometry.geometry.triangles.maxVertex = vertexCount > 0 ? vertexCount - 1 : 0;
    geometry.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
    geometry.geometry.triangles.indexData.deviceAddress = indexAddress;

    const uint32_t primitiveCount = indexCount / 3;
    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = primitiveCount;
    range.primitiveOffset = 0;
    range.firstVertex = 0;
    range.transformOffset = 0;

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geometry;

    VkAccelerationStructureBuildSizesInfoKHR sizeInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(context.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &buildInfo, &primitiveCount, &sizeInfo);

    buffer = resources.createBuffer(sizeInfo.accelerationStructureSize,
                                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                    VMA_MEMORY_USAGE_GPU_ONLY);

    VkAccelerationStructureCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    createInfo.buffer = buffer.buffer;
    createInfo.offset = 0;
    createInfo.size = sizeInfo.accelerationStructureSize;
    createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (vkCreateAccelerationStructureKHR(context.device, &createInfo, nullptr, &handle) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create BLAS");
    }

    Buffer scratch = resources.createBuffer(sizeInfo.buildScratchSize,
                                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                            VMA_MEMORY_USAGE_GPU_ONLY);

    buildInfo.dstAccelerationStructure = handle;
    buildInfo.scratchData.deviceAddress = scratch.address;

    const VkAccelerationStructureBuildRangeInfoKHR* ranges[1] = {&range};
    resources.immediate([&](VkCommandBuffer cmd) {
        vkCmdBuildAccelerationStructuresKHR(cmd, 1, &buildInfo, ranges);

        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &barrier, 0, nullptr, 0,
                             nullptr);
    });

    resources.destroyBuffer(scratch);
}

void AccelStructure::buildTLAS(Context& context, Resources& resources, VkDeviceAddress instanceAddress,
                               uint32_t instanceCount, bool allowUpdate)
{
    m_instanceCount = instanceCount;
    if (instanceCount == 0)
    {
        return;
    }

    m_tlasGeometry = VkAccelerationStructureGeometryKHR{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    m_tlasGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    m_tlasGeometry.flags = 0;
    m_tlasGeometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    m_tlasGeometry.geometry.instances.arrayOfPointers = VK_FALSE;
    m_tlasGeometry.geometry.instances.data.deviceAddress = instanceAddress;

    m_tlasRange = VkAccelerationStructureBuildRangeInfoKHR{};
    m_tlasRange.primitiveCount = instanceCount;

    m_tlasBuildInfo = VkAccelerationStructureBuildGeometryInfoKHR{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    m_tlasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    m_tlasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    if (allowUpdate)
    {
        m_tlasBuildInfo.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    }
    m_tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    m_tlasBuildInfo.geometryCount = 1;
    m_tlasBuildInfo.pGeometries = &m_tlasGeometry;

    VkAccelerationStructureBuildSizesInfoKHR sizeInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(context.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &m_tlasBuildInfo, &instanceCount, &sizeInfo);

    buffer = resources.createBuffer(sizeInfo.accelerationStructureSize,
                                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                    VMA_MEMORY_USAGE_GPU_ONLY);

    VkAccelerationStructureCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    createInfo.buffer = buffer.buffer;
    createInfo.offset = 0;
    createInfo.size = sizeInfo.accelerationStructureSize;
    createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    if (vkCreateAccelerationStructureKHR(context.device, &createInfo, nullptr, &handle) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create TLAS");
    }

    // 保留 scratch 缓冲以支持逐帧 refit（更新可能要求更大的 scratch）
    const VkDeviceSize scratchSize = std::max(sizeInfo.buildScratchSize, sizeInfo.updateScratchSize);
    m_scratch = resources.createBuffer(scratchSize,
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                           VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                       VMA_MEMORY_USAGE_GPU_ONLY);

    m_tlasBuildInfo.dstAccelerationStructure = handle;
    m_tlasBuildInfo.scratchData.deviceAddress = m_scratch.address;

    const VkAccelerationStructureBuildRangeInfoKHR* ranges[1] = {&m_tlasRange};
    resources.immediate([&](VkCommandBuffer cmd) {
        vkCmdBuildAccelerationStructuresKHR(cmd, 1, &m_tlasBuildInfo, ranges);

        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &barrier, 0, nullptr, 0,
                             nullptr);
    });
}

void AccelStructure::updateTLAS(VkCommandBuffer cmd)
{
    if (handle == VK_NULL_HANDLE || m_instanceCount == 0 || m_scratch.address == 0)
    {
        return;
    }

    m_tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    m_tlasBuildInfo.srcAccelerationStructure = handle;
    m_tlasBuildInfo.dstAccelerationStructure = handle;
    m_tlasBuildInfo.scratchData.deviceAddress = m_scratch.address;

    const VkAccelerationStructureBuildRangeInfoKHR* ranges[1] = {&m_tlasRange};
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &m_tlasBuildInfo, ranges);

    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                         &barrier, 0, nullptr, 0, nullptr);
}

void AccelStructure::destroy(Context& context)
{
    if (m_scratch.buffer != VK_NULL_HANDLE)
    {
        vmaDestroyBuffer(context.allocator, m_scratch.buffer, m_scratch.allocation);
        m_scratch = {};
    }
    if (handle != VK_NULL_HANDLE)
    {
        vkDestroyAccelerationStructureKHR(context.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
    }
    if (buffer.buffer != VK_NULL_HANDLE)
    {
        vmaDestroyBuffer(context.allocator, buffer.buffer, buffer.allocation);
        buffer = {};
    }
}
