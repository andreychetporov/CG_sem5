Texture2D<float4> positions : register(t0);
Texture2D<float4> normals : register(t1);
Texture2D<float4> albedo : register(t2);
RaytracingAccelerationStructure shadowScene : register(t3);
RWTexture2D<float> visibilityMask : register(u0);

cbuffer ShadowRayConstants : register(b0)
{
    float3 sunDirection;
    float rtLightRadius;
    float rtBias;
    uint rtMode;
    uint rtSampleCount;
    uint rtShowMask;
}

struct ShadowPayload
{
    float visibility;
};

float TraceShadow(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = rtBias * 0.25;
    ray.TMax = 12000.0;
    ShadowPayload payload;
    payload.visibility = 0.0;
    TraceRay(shadowScene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH |
        RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xff, 0, 0, 0, ray, payload);
    return payload.visibility;
}

#include "RTShadowSampling.hlsli"

[shader("raygeneration")]
void ShadowRayGeneration()
{
    int2 pixel = int2(DispatchRaysIndex().xy);
    int3 texel = int3(pixel, 0);
    if (albedo.Load(texel).a < 0.01)
    {
        visibilityMask[pixel] = 0.0;
        return;
    }

    float3 normal = normalize(normals.Load(texel).xyz);
    float3 towardLight = normalize(sunDirection);
    float visibility = 1.0;
    if (rtShowMask != 0 || dot(normal, towardLight) > 0.0)
        visibility = RTVisibility(positions.Load(texel).xyz, normal, towardLight);
    visibilityMask[pixel] = visibility;
}

[shader("miss")]
void ShadowMiss(inout ShadowPayload payload)
{
    payload.visibility = 1.0;
}
