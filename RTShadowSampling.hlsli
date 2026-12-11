float RTVisibility(float3 position, float3 normal, float3 towardLight)
{
    if (rtMode == 0)
        return 1.0;
    const float3 origin = position + normal * rtBias;
    if (rtMode == 1 || rtLightRadius <= 0.0)
        return TraceShadow(origin, towardLight);

    float3 axis = abs(towardLight.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 right = normalize(cross(axis, towardLight));
    float3 up = cross(towardLight, right);
    float visibility = 0.0;


    [loop] for (uint i = 0; i < rtSampleCount; ++i)
    {
        const float radius = sqrt((i + 0.5) / rtSampleCount) * rtLightRadius;
        float s, c;
        sincos(2.39996323 * i, s, c);
        const float3 direction = normalize(towardLight + radius * (right * c + up * s));
        visibility += TraceShadow(origin, direction);
    }
    return visibility / rtSampleCount;
}
