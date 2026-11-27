#ifndef RT_SHADOW_GLSL
#define RT_SHADOW_GLSL

// 太阳阴影：传统阴影图（CSM / PCF / PCSS）与光追可见性共用同一套采样接口。
// 依赖调用方先定义 traceOcclusion()，并已包含 common.glsl。

layout(set = 0, binding = 17) uniform sampler2DArray gShadowMaps;

layout(scalar, set = 0, binding = 18) readonly buffer ShadowConstantsBlock
{
    mat4 cascadeMatrices[4];   // 0..2 = CSM，3 = 覆盖整个视锥的单张阴影图
    vec4 splitFars;            // xyz = CSM 每级远平面，w = 单图远平面
    vec4 texelWorldSizes;      // xyz = CSM 每级 texel 世界尺寸，w = 单图
    vec4 biasParams;           // x = 深度偏移, y = 法线偏移（texel 倍数）
} sc;

// 技术编号与 C++ 侧保持一致：
// 0 = RT 硬阴影, 1 = RT 软阴影, 2 = 阴影图, 3 = PCF 3x3, 4 = PCF 5x5, 5 = PCSS, 6 = CSM + PCF
int gShadowTechnique;

// flags bit 5：确定性直接光照（关闭路径追踪，只保留直接光与阴影）
bool cleanShadingEnabled()
{
    return (fc.flags & 32u) != 0u;
}

const int kShadowLayerSingle = 3;

const vec2 kPoissonDisk[16] = vec2[](
    vec2(-0.94201624, -0.39906216), vec2(0.94558609, -0.76890725), vec2(-0.09418410, -0.92938870),
    vec2(0.34495938, 0.29387760),   vec2(-0.91588581, 0.45771432),  vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543, 0.27676845),  vec2(0.97484398, 0.75648379),   vec2(0.44323325, -0.97511554),
    vec2(0.53742981, -0.47373420),  vec2(-0.26496911, -0.41893023), vec2(0.79197514, 0.19090188),
    vec2(-0.24188840, 0.99706507),  vec2(-0.81409955, 0.91437590),  vec2(0.19984126, 0.78641367),
    vec2(0.14383161, -0.14100790));

int shadowTechniqueForPixel(ivec2 pixel)
{
    int technique = int(fc.shadowTechnique);
    if (fc.shadowCompare == 0u)
    {
        return technique;
    }

    const int width = int(fc.resolution.x);
    const int height = int(fc.resolution.y);
    const int halfW = (width + 1) / 2;
    const int halfH = (height + 1) / 2;
    const int tileX = pixel.x >= halfW ? 1 : 0;
    const int tileY = pixel.y >= halfH ? 1 : 0;
    const int tile = tileY * 2 + tileX;

    // 左上 CSM+PCF / 右上 PCF 5x5 / 左下 PCSS / 右下 RT 软阴影
    if (tile == 0)
    {
        return 6;
    }
    if (tile == 1)
    {
        return 4;
    }
    if (tile == 2)
    {
        return 5;
    }
    return 1;
}

// 2x2 对比模式下把像素重映射到图块局部坐标，使每个图块显示完整画面
void shadowResolvePixel(ivec2 pixel, out ivec2 localPixel, out vec2 localResolution)
{
    localPixel = pixel;
    localResolution = fc.resolution;

    if (fc.shadowCompare == 0u)
    {
        return;
    }

    const int width = int(fc.resolution.x);
    const int height = int(fc.resolution.y);
    const int halfW = (width + 1) / 2;
    const int halfH = (height + 1) / 2;

    const int x0 = pixel.x >= halfW ? halfW : 0;
    const int y0 = pixel.y >= halfH ? halfH : 0;
    const int x1 = pixel.x >= halfW ? width : halfW;
    const int y1 = pixel.y >= halfH ? height : halfH;

    localPixel = ivec2(pixel.x - x0, pixel.y - y0);
    localResolution = vec2(float(max(x1 - x0, 1)), float(max(y1 - y0, 1)));
}

float shadowSampleDepth(int layer, vec2 uv)
{
    return texture(gShadowMaps, vec3(uv, float(layer))).r;
}

bool shadowProject(int layer, vec3 worldPosition, out vec2 uv, out float receiverDepth)
{
    const vec4 clip = sc.cascadeMatrices[layer] * vec4(worldPosition, 1.0);
    if (clip.w <= 1e-6)
    {
        uv = vec2(0.0);
        receiverDepth = 0.0;
        return false;
    }

    const vec3 ndc = clip.xyz / clip.w;
    uv = ndc.xy * 0.5 + 0.5;
    receiverDepth = ndc.z;
    return all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)));
}

float shadowPCF(int layer, vec2 uv, float receiverDepth, vec2 invSize, int taps, float radiusScale)
{
    const float bias = sc.biasParams.x;
    const int radiusTaps = taps / 2;
    const float stepScale = invSize.x * radiusScale;
    float lit = 0.0;
    float total = 0.0;

    for (int y = -radiusTaps; y <= radiusTaps; ++y)
    {
        for (int x = -radiusTaps; x <= radiusTaps; ++x)
        {
            const vec2 offset = vec2(float(x), float(y)) * stepScale;
            const float stored = shadowSampleDepth(layer, uv + offset);
            lit += (receiverDepth - bias <= stored) ? 1.0 : 0.0;
            total += 1.0;
        }
    }
    return lit / max(total, 1.0);
}

// 变半径 PCF 圆盘采样（供 PCSS 使用）
float shadowDiskPCF(int layer, vec2 uv, float receiverDepth, vec2 invSize, float radiusTexels)
{
    const float bias = sc.biasParams.x;
    float lit = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        const vec2 offset = kPoissonDisk[i] * radiusTexels * invSize.x;
        const float stored = shadowSampleDepth(layer, uv + offset);
        lit += (receiverDepth - bias <= stored) ? 1.0 : 0.0;
    }
    return lit / 16.0;
}

// PCSS：先做遮挡体搜索估算半影宽度，再用变半径 PCF 软化
float shadowPCSS(int layer, vec2 uv, float receiverDepth, vec2 invSize)
{
    const float bias = sc.biasParams.x;
    const float filterScale = max(fc.shadowFilterRadius, 0.1);
    const float searchRadius = 10.0 * filterScale;

    float blockerSum = 0.0;
    float blockerCount = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        const vec2 offset = kPoissonDisk[i] * searchRadius * invSize.x;
        const float stored = shadowSampleDepth(layer, uv + offset);
        if (stored < receiverDepth - bias)
        {
            blockerSum += stored;
            blockerCount += 1.0;
        }
    }

    if (blockerCount < 0.5)
    {
        return 1.0;
    }

    const float averageBlocker = blockerSum / blockerCount;
    const float penumbra = max(receiverDepth - averageBlocker, 0.0);
    // 深度差 → 半影半径（texel）：近似 1 / 遮挡距离 的物理关系
    const float radiusTexels = clamp(penumbra * 600.0 * filterScale, 1.0, 28.0);
    return shadowDiskPCF(layer, uv, receiverDepth, invSize, radiusTexels);
}

float shadowVisibilityCsm(vec3 position, vec3 normal)
{
    const vec3 camForward = normalize(fc.camForward.xyz);
    const float viewDepth = dot(position - fc.camPos.xyz, camForward);

    int cascade = 2;
    if (viewDepth <= sc.splitFars.x)
    {
        cascade = 0;
    }
    else if (viewDepth <= sc.splitFars.y)
    {
        cascade = 1;
    }

    // 最远级联边缘渐隐到受光，避免视距末端出现硬截断
    float fade = 1.0;
    if (cascade == 2)
    {
        const float band = max(sc.splitFars.z * 0.10, 0.5);
        fade = clamp((sc.splitFars.z - viewDepth) / band, 0.0, 1.0);
    }
    if (fade <= 0.0)
    {
        return 1.0;
    }

    const vec2 invSize = 1.0 / vec2(textureSize(gShadowMaps, 0).xy);
    // 若点落在当前级联的 x/y 范围外，向更远的级联回退，避免视锥边缘漏光
    float visibility = 1.0;
    for (int c = cascade; c < 3; ++c)
    {
        const vec3 offsetPosition = position + normal * (sc.texelWorldSizes[c] * sc.biasParams.y);
        vec2 uv;
        float receiverDepth;
        if (shadowProject(c, offsetPosition, uv, receiverDepth))
        {
            visibility = shadowPCF(c, uv, receiverDepth, invSize, 3, max(fc.shadowFilterRadius, 0.1));
            break;
        }
    }
    return mix(1.0, visibility, fade);
}

float shadowVisibilitySingle(vec3 position, vec3 normal, int technique)
{
    const vec3 camForward = normalize(fc.camForward.xyz);
    const float viewDepth = dot(position - fc.camPos.xyz, camForward);
    const float band = max(sc.splitFars.w * 0.08, 0.5);
    const float fade = clamp((sc.splitFars.w - viewDepth) / band, 0.0, 1.0);
    if (fade <= 0.0)
    {
        return 1.0;
    }

    const vec3 offsetPosition = position + normal * (sc.texelWorldSizes.w * sc.biasParams.y);
    vec2 uv;
    float receiverDepth;
    if (!shadowProject(kShadowLayerSingle, offsetPosition, uv, receiverDepth))
    {
        return 1.0;
    }

    const vec2 invSize = 1.0 / vec2(textureSize(gShadowMaps, 0).xy);
    float visibility;
    if (technique == 5)
    {
        visibility = shadowPCSS(kShadowLayerSingle, uv, receiverDepth, invSize);
    }
    else if (technique == 4)
    {
        visibility = shadowPCF(kShadowLayerSingle, uv, receiverDepth, invSize, 5, max(fc.shadowFilterRadius, 0.1));
    }
    else
    {
        const float stored = shadowSampleDepth(kShadowLayerSingle, uv);
        visibility = (receiverDepth - sc.biasParams.x <= stored) ? 1.0 : 0.0;
    }
    return mix(1.0, visibility, fade);
}

// 光追软阴影：在太阳视张角内抖动采样，多次阴影射线求可见比例
float shadowVisibilityRayTraced(vec3 position, vec3 normal)
{
    const vec3 sunDirection = normalize(fc.sunDir.xyz);
    const vec3 origin = position + normal * 0.005;
    const float softAngle = max(fc.shadowSoftAngle, 0.0);

    if (softAngle < 1e-4)
    {
        return traceOcclusion(origin, sunDirection, 1e30) ? 0.0 : 1.0;
    }

    vec3 tangent;
    vec3 bitangent;
    buildOnb(sunDirection, tangent, bitangent);
    const float radius = tan(min(softAngle, 0.2));

    if (cleanShadingEnabled())
    {
        // 确定性直接光照模式：固定向日葵采样，结果无随机噪声
        const int kCleanSamples = 16;
        float visible = 0.0;
        for (int i = 0; i < kCleanSamples; ++i)
        {
            const float r = sqrt((float(i) + 0.5) / float(kCleanSamples));
            const float phi = float(i) * 2.39996323;   // 黄金角
            const vec3 direction =
                normalize(sunDirection + (tangent * cos(phi) + bitangent * sin(phi)) * (r * radius));
            if (!traceOcclusion(origin, direction, 1e30))
            {
                visible += 1.0;
            }
        }
        return visible / float(kCleanSamples);
    }

    const int kSamples = 4;
    float visible = 0.0;
    for (int i = 0; i < kSamples; ++i)
    {
        const float r = sqrt(rand());
        const float phi = 2.0 * kPi * rand();
        const vec3 direction =
            normalize(sunDirection + (tangent * cos(phi) + bitangent * sin(phi)) * (r * radius));
        if (!traceOcclusion(origin, direction, 1e30))
        {
            visible += 1.0;
        }
    }
    return visible / float(kSamples);
}

float sunShadowVisibility(vec3 position, vec3 normal)
{
    if (gShadowTechnique <= 1)
    {
        return shadowVisibilityRayTraced(position, normal);
    }
    if (gShadowTechnique >= 6)
    {
        return shadowVisibilityCsm(position, normal);
    }
    return shadowVisibilitySingle(position, normal, gShadowTechnique);
}

#endif // RT_SHADOW_GLSL
