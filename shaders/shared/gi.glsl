#ifndef RT_GI_GLSL
#define RT_GI_GLSL

// 动态漫反射 GI：八面体辐照度/深度探针（DDGI 风格的紧凑实现）
// 图集布局：宽 = gridX * gridZ * 8，高 = gridY * 8，每个探针一块 8x8 纹素
// 辐照度纹素存储 E = ∫L cosθ dω 的离散近似，着色时按法线方向双线性采样
layout(set = 0, binding = 15, rgba16f) uniform image2D gProbeIrradiance;
layout(set = 0, binding = 16, rgba16f) uniform image2D gProbeDepth;

const int kProbeTexels = 8;
const int kProbeTexelCount = kProbeTexels * kProbeTexels;
const int kProbeRaysPerTexel = 2;                            // 每帧每个纹素采样次数
const int kProbeRayCount = kProbeTexelCount * kProbeRaysPerTexel;

bool giEnabled()
{
    return (fc.flags & 4u) != 0u && fc.probeCounts.w > 0u;
}

vec2 octWrap(vec2 v)
{
    return (1.0 - abs(v.yx)) * vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
}

vec3 octDecode(vec2 uv)
{
    vec3 n = vec3(uv, 1.0 - abs(uv.x) - abs(uv.y));
    if (n.z < 0.0)
    {
        n.xy = octWrap(n.xy);
    }
    return normalize(n);
}

vec2 octEncode(vec3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    vec2 uv = n.xy;
    if (n.z < 0.0)
    {
        uv = octWrap(uv);
    }
    return uv;
}

ivec2 probeAtlasOrigin(uint probeIndex)
{
    const ivec3 counts = ivec3(fc.probeCounts.xyz);
    const int x = int(probeIndex) % counts.x;
    const int z = (int(probeIndex) / counts.x) % counts.z;
    const int y = int(probeIndex) / (counts.x * counts.z);
    return ivec2((z * counts.x + x) * kProbeTexels, y * kProbeTexels);
}

vec3 sampleProbeIrradiance(uint probeIndex, vec3 direction)
{
    const vec2 uv = octEncode(direction) * 0.5 + 0.5;
    const vec2 texel = uv * float(kProbeTexels) - 0.5;
    const ivec2 base = ivec2(floor(texel));
    const vec2 f = fract(texel);
    const ivec2 origin = probeAtlasOrigin(probeIndex);

    vec3 result = vec3(0.0);
    for (int y = 0; y < 2; ++y)
    {
        for (int x = 0; x < 2; ++x)
        {
            // 块内环绕，避免探针边缘出现硬接缝
            const ivec2 local = ivec2((base.x + x) & (kProbeTexels - 1), (base.y + y) & (kProbeTexels - 1));
            const float wx = x == 0 ? (1.0 - f.x) : f.x;
            const float wy = y == 0 ? (1.0 - f.y) : f.y;
            result += imageLoad(gProbeIrradiance, origin + local).rgb * (wx * wy);
        }
    }
    return result;
}

// 返回 x = 平均命中距离，a = 探针有效性（0 表示探针被几何体包围，采样时跳过）
vec4 sampleProbeDepth(uint probeIndex, vec3 direction)
{
    const vec2 uv = octEncode(direction) * 0.5 + 0.5;
    const ivec2 local = clamp(ivec2(uv * float(kProbeTexels)), ivec2(0), ivec2(kProbeTexels - 1));
    return imageLoad(gProbeDepth, probeAtlasOrigin(probeIndex) + local);
}

// 三线性插值探针网格 + 深度可见性，返回辐照度
vec3 giProbeIrradiance(vec3 position, vec3 normal)
{
    if (!giEnabled())
    {
        return vec3(0.0);
    }

    const ivec3 counts = ivec3(fc.probeCounts.xyz);
    const vec3 grid = (position - fc.probeOrigin.xyz) / max(fc.probeOrigin.w, 1e-4);
    const ivec3 base = clamp(ivec3(floor(grid - 0.5)), ivec3(0), max(counts - 2, ivec3(0)));
    const vec3 frac = clamp(grid - 0.5 - vec3(base), 0.0, 1.0);

    vec3 sum = vec3(0.0);
    float weightSum = 0.0;
    for (int z = 0; z < 2; ++z)
    {
        for (int y = 0; y < 2; ++y)
        {
            for (int x = 0; x < 2; ++x)
            {
                const ivec3 coord = min(base + ivec3(x, y, z), counts - 1);
                const uint probeIndex = uint(coord.x + counts.x * (coord.z + counts.z * coord.y));
                const vec3 probePos = fc.probeOrigin.xyz + vec3(coord) * fc.probeOrigin.w;

                float w = (x == 0 ? 1.0 - frac.x : frac.x) * (y == 0 ? 1.0 - frac.y : frac.y) *
                          (z == 0 ? 1.0 - frac.z : frac.z);

                const vec4 depthSample = sampleProbeDepth(probeIndex, normal);
                if (depthSample.a < 0.5)
                {
                    // 探针位于几何体内部（多为背面命中），跳过以免产生黑斑
                    continue;
                }

                if (fc.probeOcclusion > 0.001)
                {
                    const float probeDistance = max(length(position - probePos), 1e-3);
                    float visibility = clamp((depthSample.x + 0.05) / probeDistance, 0.0, 1.0);
                    visibility *= visibility;
                    w *= mix(1.0, visibility, fc.probeOcclusion);
                }

                sum += sampleProbeIrradiance(probeIndex, normal) * w;
                weightSum += w;
            }
        }
    }
    return sum / max(weightSum, 1e-3);
}

// 金属等光滑表面的粗糙反射近似：把某方向上的辐照度当作入射辐射亮度
vec3 giProbeDirectional(vec3 position, vec3 direction)
{
    return giProbeIrradiance(position, direction) * kInvPi;
}

#endif // RT_GI_GLSL
