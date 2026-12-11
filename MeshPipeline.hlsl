#define MESH_PIPELINE
#include "GeometryPass.hlsl"

struct Meshlet
{
    uint vertexOffset;
    uint vertexCount;
    uint triangleOffset;
    uint triangleCount;
};

struct ModelVertex
{
    float3 position;
    float4 color;
    float3 normal;
    float2 texCoord;
};

StructuredBuffer<ModelVertex> modelVertices : register(t1);
StructuredBuffer<Meshlet> meshlets : register(t2);
StructuredBuffer<uint> vertexIndices : register(t3);
StructuredBuffer<uint> packedTriangles : register(t4);

cbuffer MeshDraw : register(b1)
{
    uint firstMeshlet;
    uint colorMeshlets;
};

float3 MeshletColor(uint index)
{
    uint hash = (index + 1) * 0x9E3779B9u;
    hash ^= hash >> 16;
    return 0.18 + 0.80 * float3(hash & 255, (hash >> 8) & 255, (hash >> 16) & 255) / 255.0;
}

[numthreads(64, 1, 1)]
[outputtopology("triangle")]
void MSMain(uint3 group : SV_GroupID, uint thread : SV_GroupIndex,
    out vertices VertexOutput outputVertices[64], out indices uint3 outputTriangles[64])
{
    uint meshletIndex = firstMeshlet + group.x;
    Meshlet meshlet = meshlets[meshletIndex];
    SetMeshOutputCounts(meshlet.vertexCount, meshlet.triangleCount);
    if (thread < meshlet.vertexCount)
    {
        ModelVertex vertex = modelVertices[vertexIndices[meshlet.vertexOffset + thread]];
        VertexOutput output;
        output.position = mul(float4(vertex.position, 1.0), worldViewProj);
        output.worldPos = mul(float4(vertex.position, 1.0), world).xyz;
        output.normal = normalize(mul(vertex.normal, (float3x3)world));
        output.texCoord = vertex.texCoord * uvScale + uvOffset;
        output.meshletColor = float4(MeshletColor(meshletIndex), colorMeshlets != 0 ? 1.0 : 0.0);
        outputVertices[thread] = output;
    }
    if (thread < meshlet.triangleCount)
    {
        uint packed = packedTriangles[meshlet.triangleOffset + thread];
        outputTriangles[thread] = uint3(packed & 255, (packed >> 8) & 255, (packed >> 16) & 255);
    }
}
