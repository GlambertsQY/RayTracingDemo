#include "sim/LiquidSim.h"

#include "common/Assets.h"
#include "common/Log.h"
#include "vulkan/Context.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{
constexpr uint32_t kSimHashSize = 32768u;
constexpr uint32_t kThreads = 64u;

float hash01(uint32_t value)
{
    value = value * 747796405u + 2891336453u;
    value = ((value >> ((value >> 28u) + 4u)) ^ value) * 277803737u;
    value = (value >> 22u) ^ value;
    return static_cast<float>(value) * (1.0f / 4294967296.0f);
}

float poly6Kernel(float r2, float h)
{
    const float h2 = h * h;
    if (r2 >= h2)
    {
        return 0.0f;
    }
    const float d = h2 - r2;
    const float coefficient = 315.0f / (64.0f * 3.14159265f * std::pow(h, 9.0f));
    return coefficient * d * d * d;
}

// 初始晶格在 poly6 核下的密度，作为 PBF 静止密度
float computeLatticeDensity(float spacing, float h)
{
    float density = 0.0f;
    const int range = static_cast<int>(std::ceil(h / spacing)) + 1;
    for (int z = -range; z <= range; ++z)
    {
        for (int y = -range; y <= range; ++y)
        {
            for (int x = -range; x <= range; ++x)
            {
                const float r2 = (static_cast<float>(x * x + y * y + z * z)) * spacing * spacing;
                density += poly6Kernel(r2, h);
            }
        }
    }
    return density;
}
} // namespace

void LiquidSim::init(Context& context, Resources& resources)
{
    m_context = &context;
    m_resources = &resources;

    // ------------------------------------------------------------ 描述符布局
    VkDescriptorSetLayoutBinding bindings[8]{};
    for (uint32_t i = 0; i < 8; ++i)
    {
        bindings[i].binding = i;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    for (uint32_t i = 0; i < 4; ++i)
    {
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    bindings[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;   // 高度场原子累积
    bindings[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;   // 平滑后高度场
    bindings[6].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;  // PBF lambda

    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 8;
    layoutInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(context.device, &layoutInfo, nullptr, &m_setLayout) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create liquid descriptor set layout");
    }

    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &m_setLayout;
    if (vkCreatePipelineLayout(context.device, &pipelineLayoutInfo, nullptr, &m_pipelineLayout) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create liquid pipeline layout");
    }

    // ---------------------------------------------------------------- 缓冲区
    const VkDeviceSize particleBytes = static_cast<VkDeviceSize>(kCapacity) * sizeof(GpuParticle);
    // 反射相空间缓冲全部驻留显存：compute 写入后直接被光追着色器读取，无运行期回读
    m_particlesA = resources.createBuffer(
        particleBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_GPU_ONLY);
    m_particlesB = resources.createBuffer(
        particleBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_GPU_ONLY);
    m_simHeads = resources.createBuffer(kSimHashSize * sizeof(uint32_t),
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                        VMA_MEMORY_USAGE_GPU_ONLY);
    m_simNext = resources.createBuffer(static_cast<VkDeviceSize>(kCapacity) * sizeof(uint32_t),
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                       VMA_MEMORY_USAGE_GPU_ONLY);
    m_lambda = resources.createBuffer(static_cast<VkDeviceSize>(kCapacity) * sizeof(float),
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      VMA_MEMORY_USAGE_GPU_ONLY);
    m_staging = resources.createBuffer(particleBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_ONLY,
                                       true);
    m_constants = resources.createBuffer(sizeof(LiquidConstants),
                                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                         VMA_MEMORY_USAGE_CPU_TO_GPU, true);

    // 水面高度场：GPU 侧原子累积 + 平滑输出，光追直接采样，不经过 CPU
    const VkExtent2D heightExtent{kHeightfieldResolution, kHeightfieldResolution};
    m_heightBits = resources.createImage2D(VK_FORMAT_R32_UINT, heightExtent,
                                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    m_heightfield = resources.createImage2D(VK_FORMAT_R32_SFLOAT, heightExtent,
                                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    resources.immediate([&](VkCommandBuffer cmd) {
        transitionImage(cmd, m_heightBits.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        transitionImage(cmd, m_heightfield.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    });

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    if (vkCreateSampler(context.device, &samplerInfo, nullptr, &m_heightSampler) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create water heightfield sampler");
    }

    // ------------------------------------------------------------ 描述符集合
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2},
    };
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 3;
    poolInfo.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(context.device, &poolInfo, nullptr, &m_pool) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create liquid descriptor pool");
    }

    VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocInfo.descriptorPool = m_pool;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &m_setLayout;
    if (vkAllocateDescriptorSets(context.device, &allocInfo, &m_set) != VK_SUCCESS)
    {
        RT_FATAL("Failed to allocate liquid descriptor set");
    }

    VkDescriptorBufferInfo bufferInfos[5] = {
        {m_particlesA.buffer, 0, VK_WHOLE_SIZE}, {m_particlesB.buffer, 0, VK_WHOLE_SIZE},
        {m_simHeads.buffer, 0, VK_WHOLE_SIZE},   {m_simNext.buffer, 0, VK_WHOLE_SIZE},
        {m_lambda.buffer, 0, VK_WHOLE_SIZE},
    };
    VkDescriptorBufferInfo constantsInfo{m_constants.buffer, 0, VK_WHOLE_SIZE};
    VkDescriptorImageInfo heightBitsInfo{VK_NULL_HANDLE, m_heightBits.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo heightfieldInfo{VK_NULL_HANDLE, m_heightfield.view, VK_IMAGE_LAYOUT_GENERAL};

    VkWriteDescriptorSet writes[8]{};
    for (uint32_t i = 0; i < 8; ++i)
    {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = m_set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    for (uint32_t i = 0; i < 4; ++i)
    {
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &bufferInfos[i];
    }
    writes[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[4].pImageInfo = &heightBitsInfo;
    writes[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[5].pImageInfo = &heightfieldInfo;
    writes[6].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[6].pBufferInfo = &constantsInfo;
    writes[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[7].pBufferInfo = &bufferInfos[4];
    vkUpdateDescriptorSets(context.device, 8, writes, 0, nullptr);

    // ---------------------------------------------------------------- 管线
    m_predictPipeline = createPipeline("liquid_predict.comp.spv");
    m_densityPipeline = createPipeline("liquid_density.comp.spv");
    m_relaxPipeline = createPipeline("liquid_relax.comp.spv");
    m_heightfieldPipeline = createPipeline("liquid_heightfield.comp.spv");
    m_surfacePipeline = createPipeline("liquid_surface.comp.spv");

    m_bindings.heightfieldView = m_heightfield.view;
    m_bindings.heightfieldSampler = m_heightSampler;
    m_bindings.constants = m_constants.buffer;

    reset(glm::mat4(1.0f));
    RT_LOG("LiquidSim: capacity %u particles, sim hash %u, heightfield %ux%u", kCapacity, kSimHashSize,
           kHeightfieldResolution, kHeightfieldResolution);
}

VkPipeline LiquidSim::createPipeline(const char* shaderName)
{
    std::vector<uint8_t> code;
    if (!assets::readShader(shaderName, code) || code.empty() || code.size() % 4 != 0)
    {
        RT_FATAL("Failed to load shader: %s", shaderName);
    }

    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = code.size();
    moduleInfo.pCode = reinterpret_cast<const uint32_t*>(code.data());

    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(m_context->device, &moduleInfo, nullptr, &module) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create shader module: %s", shaderName);
    }

    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    info.layout = m_pipelineLayout;

    VkPipeline pipeline = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(m_context->device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) != VK_SUCCESS)
    {
        RT_FATAL("Failed to create compute pipeline: %s", shaderName);
    }
    vkDestroyShaderModule(m_context->device, module, nullptr);
    return pipeline;
}

void LiquidSim::reset(const glm::mat4& beakerTransform)
{
    // 重置可能在上一帧的 staging 拷贝仍在途时发生，先确保 GPU 空闲（低频操作）
    if (m_context && m_context->device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(m_context->device);
    }

    m_initialParticles.assign(kCapacity, GpuParticle{glm::vec4(0.0f), glm::vec4(0.0f)});

    const float innerLimit = kInnerRadius - kParticleRadius * 1.2f;
    const float yMin = kBottomY + kParticleRadius * 1.05f;
    const float yMax = kBottomY + kFillHeight;

    uint32_t count = 0;
    for (float y = yMin; y <= yMax && count < kCapacity; y += kSpacing)
    {
        for (float z = -innerLimit; z <= innerLimit && count < kCapacity; z += kSpacing)
        {
            for (float x = -innerLimit; x <= innerLimit && count < kCapacity; x += kSpacing)
            {
                if (x * x + z * z > innerLimit * innerLimit)
                {
                    continue;
                }

                // 扰动打破完美晶格，避免液体“冻结”成规则结构
                const float jx = (hash01(count * 3u + 1u) - 0.5f) * kSpacing * 0.30f;
                const float jy = (hash01(count * 3u + 2u) - 0.5f) * kSpacing * 0.30f;
                const float jz = (hash01(count * 3u + 3u) - 0.5f) * kSpacing * 0.30f;
                const glm::vec3 local(x + jx, y + jy, z + jz);
                const glm::vec3 world = glm::vec3(beakerTransform * glm::vec4(local, 1.0f));

                m_initialParticles[count].position = glm::vec4(world, 1.0f);
                m_initialParticles[count].velocity = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
                ++count;
            }
        }
    }

    m_activeCount = count;
    m_bindings.activeCount = count;
    m_restDensity = computeLatticeDensity(kSpacing, kSmoothingRadius);
    RT_LOG("LiquidSim: lattice rest density %.1f (poly6, h=%.3f)", m_restDensity, kSmoothingRadius);
    if (m_staging.mapped)
    {
        std::memcpy(m_staging.mapped, m_initialParticles.data(),
                    static_cast<size_t>(kCapacity) * sizeof(GpuParticle));
    }
    m_initialParticles.clear();
    m_resetPending = true;

    RT_LOG("LiquidSim: seeded %u particles (%.1f%% capacity), fill height %.2f m", count,
           100.0f * static_cast<float>(count) / static_cast<float>(kCapacity), kFillHeight);
}

void LiquidSim::setFrame(const glm::mat4& beakerTransform, float dt)
{
    if (!m_constants.mapped)
    {
        return;
    }

    const float clampedDt = std::clamp(dt, 1.0f / 240.0f, 1.0f / 30.0f);
    LiquidConstants constants{};
    constants.beakerToWorld = beakerTransform;
    constants.worldToBeaker = glm::inverse(beakerTransform);
    constants.beakerShape = glm::vec4(kInnerRadius, kBottomY, kRimY, kParticleRadius);
    // 每帧两个子步，碰撞与邻域计算使用子步 dt
    constants.simParams = glm::vec4(clampedDt * 0.5f, kSmoothingRadius, 0.995f, 0.15f);
    constants.gravity = glm::vec4(0.0f, -9.81f, 0.0f, 0.0f);
    constants.boundsMin = glm::vec4(-1.5f, -0.05f, -1.5f, 0.06f);
    constants.boundsMax = glm::vec4(1.5f, 2.0f, 1.5f, 0.0f);
    constants.counts = glm::uvec4(kCapacity, kSimHashSize - 1u, 0u, m_active ? m_activeCount : 0u);
    // 清水：轻微青蓝吸收，透射时保持清晰但能读出水的体积；
    // waterParams.z 是吸收强度，着色器按 (1 - waterColor) 得到 RGB 吸收系数
    constants.waterColor = glm::vec4(0.30f, 0.68f, 0.86f, m_restDensity);
    constants.waterParams = glm::vec4(1.33f, 3.0f, 0.65f, 0.0f);
    constants.runtime = glm::uvec4(0u, 0u, 0u, 0u);
    constants.surfaceMin = glm::vec4(-kSurfaceExtent, 0.0f, -kSurfaceExtent, kHeightThreshold);
    constants.surfaceMax = glm::vec4(kSurfaceExtent, kMaxHeight, kSurfaceExtent,
                                     1.0f / static_cast<float>(kHeightfieldResolution));

    std::memcpy(m_constants.mapped, &constants, sizeof(LiquidConstants));
}

void LiquidSim::record(VkCommandBuffer cmd)
{
    if (!m_active || m_activeCount == 0)
    {
        return;
    }

    auto barrier = [&](VkPipelineStageFlags srcStage, VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                       VkAccessFlags dstAccess) {
        VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        memory.srcAccessMask = srcAccess;
        memory.dstAccessMask = dstAccess;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &memory, 0, nullptr, 0, nullptr);
    };

    const VkDeviceSize particleBytes = static_cast<VkDeviceSize>(kCapacity) * sizeof(GpuParticle);
    if (m_resetPending)
    {
        VkBufferCopy copy{0, 0, particleBytes};
        vkCmdCopyBuffer(cmd, m_staging.buffer, m_particlesA.buffer, 1, &copy);
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        m_resetPending = false;
    }

    const uint32_t groups = (kCapacity + kThreads - 1) / kThreads;
    const VkDeviceSize runtimeOffset = offsetof(LiquidConstants, runtime);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pipelineLayout, 0, 1, &m_set, 0, nullptr);

    for (int substep = 0; substep < 2; ++substep)
    {
        // 清零仿真哈希桶（头指针 = 0xFFFFFFFF 表示空链）
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdFillBuffer(cmd, m_simHeads.buffer, 0, VK_WHOLE_SIZE, 0xFFFFFFFFu);
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        // 预测：A -> B（重力积分为当前缓冲），并从 B 建立邻域哈希
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_predictPipeline);
        vkCmdDispatch(cmd, groups, 1, 1);
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        // PBF：密度/λ 与压力投影迭代；A/B 交替，3 次迭代后回到 A
        uint32_t current = 1u;   // B
        // 迭代次数必须为奇数：奇数轮后结果回到 A，下一子步的预测从 A 读取
        for (int iteration = 0; iteration < 7; ++iteration)
        {
            // 上一次 dispatch 对常量 UBO 的读取完成后，才允许 vkCmdUpdateBuffer 改写 runtime.x
            barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            vkCmdUpdateBuffer(cmd, m_constants.buffer, runtimeOffset, sizeof(uint32_t), &current);
            barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_densityPipeline);
            vkCmdDispatch(cmd, groups, 1, 1);
            barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_relaxPipeline);
            vkCmdDispatch(cmd, groups, 1, 1);
            barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

            current ^= 1u;
        }
    }

    // 水面高度场：清零位图 -> 每列原子最大值 -> 平滑输出为可采样纹理
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkClearColorValue clear{};
        clear.uint32[0] = 0u;
        vkCmdClearColorImage(cmd, m_heightBits.image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
    }
    barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_heightfieldPipeline);
    vkCmdDispatch(cmd, groups, 1, 1);
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_surfacePipeline);
    vkCmdDispatch(cmd, 1, 1, 1);

    // 交给路径追踪（RT pipeline 或 ray query compute）采样水面高度场
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT);
}

void LiquidSim::shutdown()
{
    if (!m_context)
    {
        return;
    }

    VkDevice device = m_context->device;
    vkDeviceWaitIdle(device);

    for (VkPipeline* pipeline :
         {&m_predictPipeline, &m_densityPipeline, &m_relaxPipeline, &m_heightfieldPipeline, &m_surfacePipeline})
    {
        if (*pipeline != VK_NULL_HANDLE)
        {
            vkDestroyPipeline(device, *pipeline, nullptr);
            *pipeline = VK_NULL_HANDLE;
        }
    }
    if (m_pipelineLayout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        m_pipelineLayout = VK_NULL_HANDLE;
    }
    if (m_pool != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorPool(device, m_pool, nullptr);
        m_pool = VK_NULL_HANDLE;
        m_set = VK_NULL_HANDLE;
    }
    if (m_setLayout != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorSetLayout(device, m_setLayout, nullptr);
        m_setLayout = VK_NULL_HANDLE;
    }

    m_resources->destroyBuffer(m_particlesA);
    m_resources->destroyBuffer(m_particlesB);
    m_resources->destroyBuffer(m_simHeads);
    m_resources->destroyBuffer(m_simNext);
    m_resources->destroyBuffer(m_lambda);
    m_resources->destroyBuffer(m_staging);
    m_resources->destroyBuffer(m_constants);
    m_resources->destroyImage(m_heightBits);
    m_resources->destroyImage(m_heightfield);
    if (m_heightSampler != VK_NULL_HANDLE)
    {
        vkDestroySampler(device, m_heightSampler, nullptr);
        m_heightSampler = VK_NULL_HANDLE;
    }

    m_initialParticles.clear();
    m_context = nullptr;
    m_resources = nullptr;
}
