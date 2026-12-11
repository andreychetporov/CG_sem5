#pragma once

#include "OBJLoader.h"
#include "d3dx12.h"
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <wrl.h>

class MeshPipeline
{
public:
    bool Initialize(ID3D12Device* device, ID3D12CommandQueue* queue,
        const std::vector<OBJVertex>& vertices, const std::vector<UINT32>& indices,
        const std::vector<Submesh>& submeshes);
    bool Ready() const { return pipeline.Get() != nullptr; }
    UINT Count() const { return static_cast<UINT>(meshlets.size()); }
    UINT TriangleCount() const { return triangleCount; }
    UINT UniqueVertexCount() const { return uniqueVertexCount; }
    bool Draw(ID3D12GraphicsCommandList* commands, ID3D12DescriptorHeap* materialHeap,
        D3D12_GPU_VIRTUAL_ADDRESS vertices, UINT descriptorSize,
        bool colorMeshlets, bool singleMeshlet, UINT selected) const;
    UINT FindMeshletInView(DirectX::FXMMATRIX viewProjection) const;

private:
    struct Meshlet
    {
        UINT vertexOffset, vertexCount, triangleOffset, triangleCount;
    };
    struct MaterialRange
    {
        UINT first, count, textureIndex;
    };
    bool Build(const std::vector<OBJVertex>& vertices, const std::vector<UINT32>& indices,
        const std::vector<Submesh>& submeshes, std::vector<UINT>& vertexIndices,
        std::vector<UINT>& triangles);
    bool CreatePipeline(ID3D12Device* device);

    std::vector<Meshlet> meshlets;
    std::vector<DirectX::XMFLOAT3> centers;
    std::vector<MaterialRange> ranges;
    UINT triangleCount = 0;
    UINT uniqueVertexCount = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> meshletBuffer, vertexIndexBuffer, triangleBuffer;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
};
