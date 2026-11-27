#pragma once

#include <glm/glm.hpp>
#include <cstddef>
#include <cstdint>

// CPU/GPU 共享的每帧常量。所有 SSBO/UBO 使用 scalar layout，字段顺序即内存顺序。
struct FrameConstants
{
    glm::vec4 camPos;
    glm::vec4 camRight;
    glm::vec4 camUp;
    glm::vec4 camForward;
    glm::vec2 resolution;
    uint32_t  frameIndex;      // 已累积帧数，当前帧为第 frameIndex 帧
    uint32_t  maxBounces;
    uint32_t  samplesPerFrame;
    uint32_t  lightCount;
    uint32_t  flags;
    float     fov;             // 弧度
    glm::vec4 sunDir;          // xyz = 指向太阳的方向, w = 强度
    glm::vec4 sunColor;
    float     exposure;
    float     envIntensity;
    float     fireflyClamp;
    float     pad0;
    glm::vec2 outputResolution;    // 交换链输出分辨率（放在末尾以保持 scalar layout 对齐）
    uint32_t  neeBounces;          // 执行 NEE 的弹射层数
    float     paperWhiteNits;      // HDR 输出：SDR 参考白亮度
    float     hdrPeakNits;         // HDR 输出：峰值亮度
    float     fogDensity;          // 体积雾散射系数
    float     fogAlbedo;           // 体积雾单次散射反照率
    float     fogAnisotropy;       // HG 相函数各向异性
    float     fogDistance;         // 有效雾深度（场景尺度）
    float     bloomStrength;       // bloom 叠加强度

    // ---- 动态漫反射 GI（光照探针）
    glm::vec4 probeOrigin;         // xyz = 探针网格原点, w = 探针间距
    glm::uvec4 probeCounts;        // xyz = 每轴探针数, w = 探针总数
    float     probeHysteresis;     // 探针时域混合系数（越大越平滑、响应越慢）
    float     probeIntensity;      // 间接光强度倍率
    uint32_t  giFrameIndex;        // GI 帧序号（探针时域更新/抖动使用）
    float     probeOcclusion;      // 深度可见性权重（0 = 关闭）

    // ---- 阴影技术（太阳直接光可见性）
    uint32_t  shadowTechnique;     // 0 = RT 硬阴影, 1 = RT 软阴影, 2 = 阴影图, 3 = PCF 3x3,
                                   // 4 = PCF 5x5, 5 = PCSS, 6 = CSM + PCF
    uint32_t  shadowCompare;       // 0 = 关闭, 1 = 2x2 同屏对比（CSM/PCF5/PCSS/RT 软影）
    float     shadowSoftAngle;     // RT 软阴影：太阳视张角（弧度）
    float     shadowFilterRadius;  // PCF / PCSS 采样半径倍率
};

static_assert(offsetof(FrameConstants, outputResolution) == 144, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, neeBounces) == 152, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, paperWhiteNits) == 156, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, hdrPeakNits) == 160, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, fogDensity) == 164, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, fogAlbedo) == 168, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, fogAnisotropy) == 172, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, fogDistance) == 176, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, bloomStrength) == 180, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, probeOrigin) == 184, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, probeCounts) == 200, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, probeHysteresis) == 216, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, probeIntensity) == 220, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, giFrameIndex) == 224, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, probeOcclusion) == 228, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, shadowTechnique) == 232, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, shadowCompare) == 236, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, shadowSoftAngle) == 240, "FrameConstants layout mismatch");
static_assert(offsetof(FrameConstants, shadowFilterRadius) == 244, "FrameConstants layout mismatch");
static_assert(sizeof(FrameConstants) == 248, "FrameConstants layout mismatch");

struct GpuMaterial
{
    glm::vec4 baseColor;
    glm::vec4 emissive;        // rgb = 自发光, w = 透射权重(0/1)
    float     metallic;
    float     roughness;
    float     ior;
    float     alphaCutoff;
    int32_t   baseColorTex;
    int32_t   normalTex;
    int32_t   mrTex;
    int32_t   alphaMode;       // 0 = OPAQUE, 1 = MASK
};

struct GpuMesh
{
    uint32_t firstIndex;
    uint32_t indexCount;
    int32_t  baseVertex;
    uint32_t materialIndex;
};

struct GpuInstance
{
    uint32_t meshIndex;
    int32_t  materialOverride;   // < 0 时使用 mesh 自带材质
    uint32_t pad0;
    uint32_t pad1;
};

struct GpuLight
{
    glm::vec4 position;        // xyz = 中心, w = 类型 (0 = 矩形, 1 = 球, 2 = 聚光灯)
    glm::vec4 emission;        // rgb = 辐射亮度, w = 半径
    glm::vec4 u;               // 矩形半轴 u / 聚光灯方向
    glm::vec4 v;               // 矩形半轴 v
    glm::vec4 sampling;        // x = 归一化 CDF 上界, y = 相对功率（供光源重要度采样）
};

struct Settings
{
    int   sceneIndex     = 0;     // 0 = 程序化场景, 1 = Sponza
    int   maxBounces     = 4;
    int   neeBounces     = 4;
    int   samplesPerFrame = 1;
    float exposure       = 1.0f;
    float sunIntensity   = 4.0f;
    float sunAzimuth     = 40.0f;
    float sunElevation   = 45.0f;
    float envIntensity   = 0.9f;
    float fireflyClamp   = 5.0f;
    float renderScale    = 1.0f;
    float fogDensity     = 0.0f;
    float fogAlbedo      = 0.95f;
    float fogAnisotropy  = 0.6f;
    float bloomStrength  = 0.35f;
    float paperWhiteNits = 203.0f;
    bool  hdrOutput      = false;
    float hdrPeakNits    = 1000.0f;
    bool  showUI         = true;

    // ---- 动态漫反射 GI
    bool  giMode          = false;   // true = 直接光照 + 探针 GI（无路径弹射）
    int   probeResolution = 8;       // 最长轴上的探针数量
    float probeHysteresis = 0.88f;   // 探针时域混合
    float probeIntensity  = 1.0f;    // 间接光强度
    bool  probeOcclusion  = true;    // 深度可见性测试，抑制漏光
    bool  animate         = false;   // 动画太阳 / 移动物体

    // ---- 太阳阴影技术
    int   shadowTechnique = 0;       // 0 = RT 硬阴影 ... 6 = CSM + PCF
    int   shadowCompare   = 0;       // 0 = 关闭, 1 = 2x2 同屏对比
    float shadowSoftAngle = 2.0f;    // 度
    float shadowFilterRadius = 1.0f;
    bool  cleanShading    = false;   // 确定性直接光照（阴影对比用，关闭路径追踪噪点）
    bool  pauseLiquid     = false;   // 液体烧杯场景：暂停仿真以观察/累积收敛
};
