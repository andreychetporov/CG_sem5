#pragma once

#include "d3dx12.h"
#include <DirectXMath.h>
#include <wrl.h>
#include <vector>

class RayTracedShadows
{
public:
    struct Mesh
    {
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometry;
    };

    static D3D12_RAYTRACING_GEOMETRY_DESC Triangles(D3D12_VERTEX_BUFFER_VIEW vertices,
        D3D12_INDEX_BUFFER_VIEW indices, UINT indexCount)
    {
        D3D12_RAYTRACING_GEOMETRY_DESC desc = {};
        desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        desc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        desc.Triangles.VertexCount = vertices.SizeInBytes / vertices.StrideInBytes;
        desc.Triangles.VertexBuffer = { vertices.BufferLocation, vertices.StrideInBytes };
        desc.Triangles.IndexFormat = indices.Format;
        desc.Triangles.IndexCount = indexCount;
        desc.Triangles.IndexBuffer = indices.BufferLocation;
        return desc;
    }

    bool Initialize(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
        const std::vector<Mesh>& meshes, UINT instanceCount);
    void SetInstance(UINT index, UINT mesh, DirectX::FXMMATRIX world);
    bool BuildTopLevel();
    D3D12_GPU_VIRTUAL_ADDRESS Address() const { return topLevel->GetGPUVirtualAddress(); }
    bool Ready() const { return topLevel != nullptr; }

private:
    using Buffer = Microsoft::WRL::ComPtr<ID3D12Resource>;
    static bool Allocate(ID3D12Device* device, UINT64 size, D3D12_RESOURCE_STATES state, Buffer& buffer);

    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> commandList;
    std::vector<Buffer> bottomLevels;
    Buffer topLevel, scratch, instances;
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instanceData;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC topBuild = {};
    bool dirty = true;
};

class RTShadowPass
{
public:
    struct Constants
    {
        DirectX::XMFLOAT3 sunDirection;
        float lightRadius;
        float bias;
        UINT mode, sampleCount, showMask;
    };

    bool Initialize(ID3D12Device* device);
    bool Resize(ID3D12Device* device, UINT width, UINT height);
    bool Ready() const { return visibility != nullptr && pipeline != nullptr; }
    ID3D12Resource* Visibility() const { return visibility.Get(); }
    void Dispatch(ID3D12GraphicsCommandList* commands, ID3D12DescriptorHeap* heap,
        D3D12_GPU_DESCRIPTOR_HANDLE gbuffer, D3D12_GPU_DESCRIPTOR_HANDLE output,
        D3D12_GPU_VIRTUAL_ADDRESS scene, const Constants& constants);

private:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12StateObject> pipeline;
    Microsoft::WRL::ComPtr<ID3D12Resource> shaderTable, visibility;
    D3D12_DISPATCH_RAYS_DESC dispatch = {};
};
