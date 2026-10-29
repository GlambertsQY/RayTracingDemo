#pragma once

#include "vulkan/Resources.h"

#include <volk.h>
#include <vector>

class Context;

class AccelStructure
{
public:
    void buildBLAS(Context& context, Resources& resources, VkDeviceAddress vertexAddress, uint32_t vertexCount,
                   VkDeviceAddress indexAddress, uint32_t indexCount, uint32_t vertexStride);
    // 实例数据由调用方持有（需常驻并保持设备地址不变），以支持逐帧 refit
    void buildTLAS(Context& context, Resources& resources, VkDeviceAddress instanceAddress, uint32_t instanceCount,
                   bool allowUpdate);
    // 记录 TLAS 更新（refit）到给定命令缓冲
    void updateTLAS(VkCommandBuffer cmd);
    void destroy(Context& context);

    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
    Buffer buffer;

private:
    Buffer m_scratch;
    uint32_t m_instanceCount = 0;
    VkAccelerationStructureGeometryKHR m_tlasGeometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR m_tlasBuildInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    VkAccelerationStructureBuildRangeInfoKHR m_tlasRange{};
};
