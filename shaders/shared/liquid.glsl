#ifndef RT_LIQUID_GLSL
#define RT_LIQUID_GLSL

#include "shared/liquid_types.glsl"

// 液面高度由仿真 compute 归约到一张 1x1 纹理（GPU 内完成，运行期无 CPU 回读）。
// 路径追踪直接采样同一张纹理做解析水平面求交，稳定无步进噪声（显存零拷贝）。
layout(set = 0, binding = 19) uniform sampler2D gWaterHeight;
layout(scalar, set = 0, binding = 22) uniform LiquidConstantsBlock { LiquidConstants lc; };

const float kWaterSurfaceOffset = 0.008;   // 液面略低于最高粒子中心，贴合粒子半径

float waterLevel()
{
    if (lc.counts.w == 0u)
    {
        return 0.0;
    }
    return textureLod(gWaterHeight, vec2(0.5), 0.0).r - kWaterSurfaceOffset;
}

// 杯内水域：倒到桌面上的水不参与液面求交
bool inWaterColumn(vec3 position)
{
    const vec3 local = (lc.worldToBeaker * vec4(position, 1.0)).xyz;
    return length(local.xz) < lc.beakerShape.x - 0.004 && local.y < lc.beakerShape.z + 0.02;
}

bool isInsideWater(vec3 position)
{
    const float level = waterLevel();
    return level > 0.0 && position.y < level && inWaterColumn(position);
}

// 玻璃界面外侧介质判定：水面以下的杯壁外侧是水，水面以上是空气
bool mediumIsWater(vec3 position)
{
    const float level = waterLevel();
    if (level <= 0.0 || position.y >= level)
    {
        return false;
    }
    const vec3 local = (lc.worldToBeaker * vec4(position, 1.0)).xyz;
    return length(local.xz) < lc.beakerShape.x + 0.01 && local.y < lc.beakerShape.z;
}

struct WaterHit
{
    bool  hit;
    float t;
    vec3  normal;
    bool  entering;
};

// 解析水平面求交：稳定、无步进噪声，水面折射能干净地放大杯内物体
WaterHit traceWater(vec3 origin, vec3 direction, float maxDistance)
{
    WaterHit result;
    result.hit = false;
    result.t = maxDistance;
    result.normal = vec3(0.0, 1.0, 0.0);
    result.entering = true;

    const float level = waterLevel();
    if (lc.counts.w == 0u || level <= 0.0 || !(maxDistance > 0.0))
    {
        return result;
    }

    const bool startInside = isInsideWater(origin);
    // 只处理“空气 -> 水”的入射面；从水里向上出射交给玻璃/空气处理
    if (startInside)
    {
        return result;
    }
    if (direction.y >= -1e-5)
    {
        // 从上方往上看不到水面
        if (origin.y > level)
        {
            return result;
        }
    }
    const float denom = direction.y;
    if (abs(denom) < 1e-5)
    {
        return result;
    }
    const float t = (level - origin.y) / denom;
    if (t <= 0.0 || t >= maxDistance)
    {
        return result;
    }

    const vec3 hitPosition = origin + direction * t;
    if (!inWaterColumn(hitPosition))
    {
        return result;
    }

    // 静水法线接近竖直；毫米级静态涟漪只提供轻微的反射变化
    const float rippleX = 0.0025 * sin(hitPosition.z * 38.0) + 0.0016 * sin(hitPosition.x * 51.0);
    const float rippleZ = 0.0025 * cos(hitPosition.x * 34.0) + 0.0016 * cos(hitPosition.z * 57.0);
    result.normal = normalize(vec3(rippleX, 1.0, rippleZ));
    result.hit = true;
    result.t = t;
    result.entering = true;
    return result;
}

struct WaterShadeResult
{
    vec3 origin;
    vec3 direction;
    vec3 throughput;
    vec3 radiance;
};

// 清水：Fresnel 环境反射 + 折射，几乎无吸收。反射直接取天空/柔光箱，
// 折射光线继续路径追踪，从而真实地采样水面后方的场景。
WaterShadeResult shadeWater(const WaterHit hit, vec3 origin, vec3 direction, vec3 throughput)
{
    WaterShadeResult result;
    result.origin = origin;
    result.direction = direction;
    result.throughput = throughput;
    result.radiance = vec3(0.0);

    const float ior = max(lc.waterParams.x, 1.001);
    const vec3 normal = hit.normal;
    const vec3 hitPosition = origin + direction * hit.t;
    const float cosTheta = clamp(dot(normal, -direction), 1e-3, 1.0);
    const float fresnel = fresnelDielectric(cosTheta, ior);

    const vec3 reflected = reflect(direction, normal);
    {
        // 水面反射主要来自天空/顶部柔光箱；显式采样可显著降低 1 spp 噪点。
        // 天空与灯板的高动态范围差很多，分开控制强度：天空给可读的镜面感，
        // 灯板反射压到较低比例，否则 6.0 的灯亮度会直接过曝成白块。
        const float skyFresnel = clamp(fresnel * 6.0, 0.0, 0.60);
        result.radiance += throughput * skyFresnel * skyRadiance(reflected) *
                           mix(vec3(1.0), lc.waterColor.rgb, 0.20);
        const float lightFresnel = clamp(fresnel * 2.0, 0.0, 0.10);

        // 矩形面光源的镜面反射（反射 NEE）：把反射光线与灯板平面求交，
        // 命中面光源矩形时直接叠加其辐射亮度，得到清晰的水面高光/窗影，且无额外噪点。
        const int lightCount = int(fc.lightCount);
        for (int lightIndex = 0; lightIndex < lightCount; ++lightIndex)
        {
            const GpuLight light = gLights[lightIndex];
            if (int(light.position.w + 0.5) != 0)
            {
                continue;
            }
            const vec3 lightNormal = normalize(cross(light.u.xyz, light.v.xyz));
            const float denom = dot(reflected, lightNormal);
            if (denom >= -1e-5)
            {
                continue;
            }
            const float lightT = dot(light.position.xyz - hitPosition, lightNormal) / denom;
            if (lightT <= 0.0)
            {
                continue;
            }
            const vec3 lightPoint = hitPosition + reflected * lightT;
            const vec3 offset = lightPoint - light.position.xyz;
            const vec2 uv = vec2(dot(offset, light.u.xyz) / max(dot(light.u.xyz, light.u.xyz), 1e-8),
                                 dot(offset, light.v.xyz) / max(dot(light.v.xyz, light.v.xyz), 1e-8));
            if (abs(uv.x) > 1.0 || abs(uv.y) > 1.0)
            {
                continue;
            }
            const float edge = (1.0 - smoothstep(0.80, 1.0, abs(uv.x))) *
                               (1.0 - smoothstep(0.80, 1.0, abs(uv.y)));
            result.radiance += throughput * lightFresnel * light.emission.rgb * edge;
        }
    }

    const float eta = 1.0 / ior;
    vec3 refracted = refract(direction, normal, eta);
    if (dot(refracted, refracted) < 1e-6 || any(isnan(refracted)))
    {
        result.direction = normalize(reflected);
        result.origin = hitPosition + result.direction * 0.0015;
        return result;
    }

    // 清水只在界面给一点点青蓝偏色，主要色偏来自下一次弹射按路径长度做的吸收
    const vec3 transmissionTint = mix(vec3(1.0), lc.waterColor.rgb, 0.20);
    result.direction = normalize(refracted);
    // 水线附近（贴近杯壁的薄水层）略微增强青蓝，读起来更像水的边界
    const vec3 localHit = (lc.worldToBeaker * vec4(hitPosition, 1.0)).xyz;
    const float wallDistance = (lc.beakerShape.x - length(localHit.xz)) / max(lc.beakerShape.x, 1e-3);
    const float meniscus = 1.0 - smoothstep(0.0, 0.08, wallDistance);
    const vec3 waterTint = mix(transmissionTint, lc.waterColor.rgb * 1.10, meniscus * 0.30);

    result.throughput = throughput * waterTint * (1.0 - fresnel);
    result.origin = hitPosition + result.direction * 0.0015;
    return result;
}

#endif // RT_LIQUID_GLSL