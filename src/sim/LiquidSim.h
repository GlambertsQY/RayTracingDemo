#pragma once

#include "render/RenderSettings.h"
#include "vulkan/Resources.h"

#include <glm/glm.hpp>

#include <volk.h>

#include <cstddef>
#include <cstdint>
#include <vector>

class Context;

// CPU/GPU 共享的液体仿真与水面参数（scalar layout，字段顺序即内存顺序）。
struct LiquidConstants
{
    glm::mat4 beakerToWorld;   // 烧杯局部 -> 世界
    glm::mat4 worldToBeaker;   // 世界 -> 烧杯局部（碰撞检测）
    glm::vec4 beakerShape;     // x = 内半径, y = 内底高度, z = 杯口高度, w = 粒子半径
    glm::vec4 simParams;       // x = 子步 dt, y = 邻域半径 h, z = 阻尼, w = 碰撞恢复系数
    glm::vec4 gravity;         // xyz = 重力, w = 桌面高度
    glm::vec4 boundsMin;       // xyz = 仿真/安全边界最小点, w = 仿真哈希单元尺寸
    glm::vec4 boundsMax;       // xyz = 仿真/安全边界最大点, w = 仿真哈希掩码
    glm::uvec4 counts;         // x = 容量, y = 仿真哈希掩码, z = 保留, w = 活跃粒子数
    glm::vec4 waterColor;      // rgb = 清水透射色调, w = 晶格静止密度（PBF）
    glm::vec4 waterParams;     // x = IOR, y = 粘性, z = 吸收系数, w = 保留
    glm::uvec4 runtime;        // x = 当前求解缓冲（0 = A, 1 = B）
    glm::vec4 surfaceMin;      // xz = 高度场世界最小点, w = 判定为水面的高度阈值
    glm::vec4 surfaceMax;      // xz = 高度场世界最大点, y = 光线步进高度上限, w = 1/分辨率
};

static_assert(offsetof(LiquidConstants, simParams) == 144, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, gravity) == 160, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, boundsMin) == 176, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, boundsMax) == 192, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, counts) == 208, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, waterColor) == 224, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, waterParams) == 240, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, runtime) == 256, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, surfaceMin) == 272, "LiquidConstants layout mismatch");
static_assert(offsetof(LiquidConstants, surfaceMax) == 288, "LiquidConstants layout mismatch");
static_assert(sizeof(LiquidConstants) == 304, "LiquidConstants layout mismatch");

// 共享给光追描述符集的资源句柄。高度场由仿真 compute 直接写入显存纹理，
// 路径追踪采样同一张纹理做水面求交，运行期不经 CPU 回读（显存零拷贝）。
struct LiquidBindings
{
    VkImageView heightfieldView = VK_NULL_HANDLE;
    VkSampler   heightfieldSampler = VK_NULL_HANDLE;
    VkBuffer    constants = VK_NULL_HANDLE;
    uint32_t    activeCount = 0;
};

class LiquidSim
{
public:
    void init(Context& context, Resources& resources);
    void shutdown();

    // 生成初始粒子晶格并上传到 GPU（仅在进入场景/点击重置时发生一次）
    void reset(const glm::mat4& beakerTransform);
    void setActive(bool active) { m_active = active; }
    bool active() const { return m_active; }
    uint32_t activeCount() const { return m_activeCount; }
    uint32_t capacity() const { return kCapacity; }

    // 每帧写入仿真参数（烧杯变换、dt、桌面高度等）
    void setFrame(const glm::mat4& beakerTransform, float dt);
    // 在命令缓冲中记录：PBF 迭代 -> 构建水面高度场
    void record(VkCommandBuffer cmd);

    const LiquidBindings& bindings() const { return m_bindings; }

    // 与场景几何/液体参数保持一致（Application 与着色器共用）
    static constexpr uint32_t kCapacity = 16384;
    static constexpr float    kSpacing = 0.024f;
    static constexpr float    kParticleRadius = 0.012f;
    static constexpr float    kSmoothingRadius = 0.040f;
    static constexpr float    kInnerRadius = 0.365f;
    static constexpr float    kBottomY = 0.012f;
    static constexpr float    kRimY = 1.10f;
    static constexpr float    kFillHeight = 0.52f;
    // 液面高度归约到 1x1 纹理后由光追做解析平面求交，避免高度场步进的伪交点与采样噪声
    static constexpr uint32_t kHeightfieldResolution = 1;
    static constexpr float    kSurfaceExtent = 0.5f;   // 液面参考范围 x/z ∈ [-0.5, 0.5]
    static constexpr float    kMaxHeight = 1.5f;
    static constexpr float    kHeightThreshold = 0.004f;

private:
    struct GpuParticle
    {
        glm::vec4 position;   // xyz, w = active
        glm::vec4 velocity;   // xyz, w = unused
    };

    VkPipeline createPipeline(const char* shaderName);

    Context*   m_context = nullptr;
    Resources* m_resources = nullptr;

    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkDescriptorPool      m_pool = VK_NULL_HANDLE;
    VkDescriptorSet       m_set = VK_NULL_HANDLE;
    VkPipelineLayout      m_pipelineLayout = VK_NULL_HANDLE;

    VkPipeline m_predictPipeline = VK_NULL_HANDLE;
    VkPipeline m_densityPipeline = VK_NULL_HANDLE;
    VkPipeline m_relaxPipeline = VK_NULL_HANDLE;
    VkPipeline m_heightfieldPipeline = VK_NULL_HANDLE;
    VkPipeline m_surfacePipeline = VK_NULL_HANDLE;

    Buffer m_particlesA;
    Buffer m_particlesB;
    Buffer m_simHeads;
    Buffer m_simNext;
    Buffer m_lambda;
    Buffer m_staging;
    Buffer m_constants;

    Image  m_heightBits;      // R32_UINT，原子最大值累积每列水面高度
    Image  m_heightfield;     // R32_SFLOAT，平滑后的水面高度场
    VkSampler m_heightSampler = VK_NULL_HANDLE;

    std::vector<GpuParticle> m_initialParticles;

    LiquidBindings m_bindings;
    uint32_t m_activeCount = 0;
    float m_restDensity = 1.0f;
    bool m_active = false;
    bool m_resetPending = false;
};
