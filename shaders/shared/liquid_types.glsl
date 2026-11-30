#ifndef RT_LIQUID_TYPES_GLSL
#define RT_LIQUID_TYPES_GLSL

#extension GL_EXT_scalar_block_layout : require

// 与 src/sim/LiquidSim.h 中的 LiquidConstants 保持逐字节一致（scalar layout）。
struct LiquidConstants
{
    mat4  beakerToWorld;
    mat4  worldToBeaker;
    vec4  beakerShape;   // x = 内半径, y = 内底高度, z = 杯口高度, w = 粒子半径
    vec4  simParams;     // x = 子步 dt, y = 邻域半径 h, z = 阻尼, w = 恢复系数
    vec4  gravity;       // xyz = 重力, w = 桌面高度
    vec4  boundsMin;     // xyz = 仿真边界最小点, w = 仿真哈希单元尺寸
    vec4  boundsMax;     // xyz = 仿真边界最大点, w = 仿真哈希掩码
    uvec4 counts;        // x = 容量, y = 仿真哈希掩码, z = 保留, w = 活跃粒子数
    vec4  waterColor;    // rgb = 清水透射色调, w = 静止密度
    vec4  waterParams;   // x = IOR, y = 粘性, z = 吸收系数
    uvec4 runtime;       // x = 当前求解缓冲（0 = A, 1 = B）
    vec4  surfaceMin;    // xz = 高度场世界最小点, w = 水面高度阈值
    vec4  surfaceMax;    // xz = 高度场世界最大点, y = 步进高度上限, w = 1/分辨率
};

struct LiquidParticle
{
    vec4 position;   // xyz, w = active（>0.5 表示有效）
    vec4 velocity;   // xyz
};

uint liquidHash(ivec3 cell)
{
    return (uint(cell.x) * 73856093u) ^ (uint(cell.y) * 19349663u) ^ (uint(cell.z) * 83492791u);
}

ivec3 liquidCell(vec3 position, vec3 gridMin, float cellSize)
{
    return ivec3(floor((position - gridMin) / cellSize));
}

#endif // RT_LIQUID_TYPES_GLSL
