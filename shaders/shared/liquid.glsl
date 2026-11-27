#ifndef RT_LIQUID_GLSL
#define RT_LIQUID_GLSL

#include "shared/liquid_types.glsl"

// 液体粒子 SSBO 由 LiquidSim 的 compute shader 每帧直接写入；
// 这里的绑定指向同一个 VkBuffer，路径追踪无需任何 CPU 回读（显存零拷贝）。
layout(scalar, set = 0, binding = 19) readonly buffer LiquidParticles { LiquidParticle gLiquidParticles[]; };
layout(set = 0, binding = 20) readonly buffer LiquidRenderHeads { uint gLiquidHeads[]; };
layout(set = 0, binding = 21) readonly buffer LiquidRenderNext { uint gLiquidNext[]; };
layout(scalar, set = 0, binding = 22) uniform LiquidConstantsBlock { LiquidConstants lc; };

struct LiquidHit
{
    bool  hit;
    float t;
    vec3  normal;
    vec3  center;
};

bool liquidIntersectSphere(vec3 origin, vec3 direction, vec3 center, float radius, out float tHit)
{
    const vec3 oc = origin - center;
    const float b = dot(oc, direction);
    const float c = dot(oc, oc) - radius * radius;
    const float discriminant = b * b - c;
    if (discriminant < 0.0)
    {
        return false;
    }
    const float sqrtD = sqrt(discriminant);
    float t = -b - sqrtD;
    if (t < 1e-4)
    {
        t = -b + sqrtD;
    }
    if (t < 1e-4)
    {
        return false;
    }
    tHit = t;
    return true;
}

// 哈希网格 DDA：沿射线遍历液体 AABB，对链表中粒子做解析球求交，返回最近命中。
LiquidHit traceLiquid(vec3 origin, vec3 direction, float maxDistance)
{
    LiquidHit result;
    result.hit = false;
    result.t = maxDistance;
    result.normal = vec3(0.0, 1.0, 0.0);
    result.center = vec3(0.0);

    if (lc.counts.w == 0u || !(maxDistance > 0.0))
    {
        return result;
    }

    const vec3 gridMin = lc.boundsMin.xyz;
    const vec3 gridMax = lc.boundsMax.xyz;
    const float cellSize = lc.boundsMin.w;
    const float radius = lc.waterParams.w;
    if (!(cellSize > 0.0) || !(radius > 0.0))
    {
        return result;
    }

    vec3 dirSafe = direction;
    dirSafe.x = abs(dirSafe.x) < 1e-8 ? 1e-8 : dirSafe.x;
    dirSafe.y = abs(dirSafe.y) < 1e-8 ? 1e-8 : dirSafe.y;
    dirSafe.z = abs(dirSafe.z) < 1e-8 ? 1e-8 : dirSafe.z;
    const vec3 invDir = 1.0 / dirSafe;
    const vec3 t0 = (gridMin - origin) * invDir;
    const vec3 t1 = (gridMax - origin) * invDir;
    const vec3 tSmall = min(t0, t1);
    const vec3 tLarge = max(t0, t1);
    const float tEnter = max(max(tSmall.x, tSmall.y), max(tSmall.z, 0.0));
    const float tExit = min(min(tLarge.x, tLarge.y), min(tLarge.z, maxDistance));
    if (!(tExit > tEnter))
    {
        return result;
    }

    const ivec3 dims = ivec3(floor((gridMax - gridMin) / cellSize));
    ivec3 cell = liquidCell(origin + direction * (tEnter + 1e-4), gridMin, cellSize);
    cell = clamp(cell, ivec3(0), max(dims - ivec3(1), ivec3(0)));

    ivec3 stepDir;
    stepDir.x = direction.x > 0.0 ? 1 : (direction.x < 0.0 ? -1 : 0);
    stepDir.y = direction.y > 0.0 ? 1 : (direction.y < 0.0 ? -1 : 0);
    stepDir.z = direction.z > 0.0 ? 1 : (direction.z < 0.0 ? -1 : 0);

    const vec3 cellMin = gridMin + vec3(cell) * cellSize;
    vec3 tNext;
    tNext.x = stepDir.x == 0
                  ? 1e30
                  : ((cellMin.x + (stepDir.x > 0 ? cellSize : 0.0)) - origin.x) / direction.x;
    tNext.y = stepDir.y == 0
                  ? 1e30
                  : ((cellMin.y + (stepDir.y > 0 ? cellSize : 0.0)) - origin.y) / direction.y;
    tNext.z = stepDir.z == 0
                  ? 1e30
                  : ((cellMin.z + (stepDir.z > 0 ? cellSize : 0.0)) - origin.z) / direction.z;
    const vec3 tDelta = abs(vec3(cellSize) / dirSafe);
    const uint hashMask = uint(lc.boundsMax.w);

    float bestT = maxDistance;
    for (int iteration = 0; iteration < 96; ++iteration)
    {
        const uint bucket = liquidHash(cell) & hashMask;
        uint node = gLiquidHeads[bucket];
        int guard = 0;
        while (node != 0xFFFFFFFFu && guard < 128)
        {
            const uint particleIndex = node / 27u;
            if (particleIndex < lc.counts.x)
            {
                const LiquidParticle particle = gLiquidParticles[particleIndex];
                if (particle.position.w > 0.5)
                {
                    float t = 0.0;
                    if (liquidIntersectSphere(origin, direction, particle.position.xyz, radius, t) && t < bestT)
                    {
                        bestT = t;
                        result.hit = true;
                        result.t = t;
                        result.center = particle.position.xyz;
                        result.normal = normalize(origin + direction * t - particle.position.xyz);
                    }
                }
            }
            node = gLiquidNext[node];
            ++guard;
        }

        const float cellExit = min(tNext.x, min(tNext.y, tNext.z));
        if (bestT <= cellExit || cellExit >= tExit)
        {
            break;
        }

        if (tNext.x <= tNext.y && tNext.x <= tNext.z)
        {
            cell.x += stepDir.x;
            tNext.x += tDelta.x;
        }
        else if (tNext.y <= tNext.z)
        {
            cell.y += stepDir.y;
            tNext.y += tDelta.y;
        }
        else
        {
            cell.z += stepDir.z;
            tNext.z += tDelta.z;
        }

        if (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, dims)))
        {
            break;
        }
    }

    return result;
}

struct LiquidShadeResult
{
    vec3 origin;
    vec3 direction;
    vec3 throughput;
    vec3 radiance;
};

// 用命中点周围的粒子密度梯度做平滑法线：几何轮廓仍是球并集，
// 但着色法线连续，液面看起来是流动水面而不是一颗颗小球。
vec3 liquidSmoothedNormal(vec3 hitPosition, vec3 fallbackNormal)
{
    const float radius = max(lc.waterParams.w * 2.6, 0.04);
    const float cellSize = lc.boundsMin.w;
    const ivec3 center = liquidCell(hitPosition, lc.boundsMin.xyz, cellSize);
    const uint hashMask = uint(lc.boundsMax.w);
    vec3 gradient = vec3(0.0);

    for (int dz = -1; dz <= 1; ++dz)
    {
        for (int dy = -1; dy <= 1; ++dy)
        {
            for (int dx = -1; dx <= 1; ++dx)
            {
                const uint bucket = liquidHash(center + ivec3(dx, dy, dz)) & hashMask;
                uint node = gLiquidHeads[bucket];
                int guard = 0;
                while (node != 0xFFFFFFFFu && guard < 96)
                {
                    const uint particleIndex = node / 27u;
                    if (particleIndex < lc.counts.x)
                    {
                        const LiquidParticle particle = gLiquidParticles[particleIndex];
                        if (particle.position.w > 0.5)
                        {
                            const vec3 delta = hitPosition - particle.position.xyz;
                            const float distanceSquared = dot(delta, delta);
                            if (distanceSquared < radius * radius && distanceSquared > 1e-8)
                            {
                                const float weight = 1.0 - distanceSquared / (radius * radius);
                                gradient += (delta * inversesqrt(distanceSquared)) * (weight * weight);
                            }
                        }
                    }
                    node = gLiquidNext[node];
                    ++guard;
                }
            }
        }
    }

    if (dot(gradient, gradient) > 1e-8)
    {
        return normalize(gradient);
    }
    return fallbackNormal;
}

// 水体近似：Fresnel 环境反射 + 直接光 + 带蓝色吸收的漫反射继续弹射。
// 使用粒子密度梯度平滑后的法线，让密集粒子并集读起来像连续液面。
LiquidShadeResult shadeLiquid(const LiquidHit hit, vec3 origin, vec3 direction, vec3 throughput, bool smoothNormal)
{
    LiquidShadeResult result;
    result.origin = origin;
    result.direction = direction;
    result.throughput = throughput;
    result.radiance = vec3(0.0);

    const vec3 hitPosition = origin + direction * hit.t;
    vec3 normal = smoothNormal ? liquidSmoothedNormal(hitPosition, hit.normal) : hit.normal;
    if (dot(normal, direction) > 0.0)
    {
        normal = -normal;
    }
    const float cosView = clamp(dot(normal, -direction), 1e-3, 1.0);
    const float fresnel = fresnelDielectric(cosView, max(lc.waterParams.x, 1.001));
    const vec3 tint = lc.waterColor.rgb;
    const vec3 diffuse = tint * 0.70;

    result.radiance += throughput * (1.0 - fresnel) * explicitLighting(hitPosition, normal, diffuse);
    // 玻璃在阴影射线中按不透明处理，杯身内部接不到直射光；
    // 用天空半球补光让液体体积保持通透的蓝色，而不是发黑
    result.radiance += throughput * diffuse * skyGradient(normal) * 0.85;

    const vec3 reflected = reflect(direction, normal);
    result.radiance += throughput * fresnel * skyRadiance(reflected) * mix(vec3(1.0), tint, 0.35);

    // 高光处的太阳/灯光闪烁：让粒子表面读起来像湿润液体而不是哑光小球
    const vec3 sunDirection = normalize(fc.sunDir.xyz);
    const float sunGlint = pow(max(dot(reflected, sunDirection), 0.0), 384.0);
    result.radiance += throughput * fresnel * fc.sunColor.rgb * fc.sunColor.w * sunGlint * 0.35;

    result.direction = cosineHemisphere(normal);
    result.throughput = throughput * diffuse * (1.0 - fresnel);
    result.origin = hitPosition + normal * 0.004;
    return result;
}

#endif // RT_LIQUID_GLSL
