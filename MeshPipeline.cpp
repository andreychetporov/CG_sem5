#include "MeshPipeline.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace
{
    constexpr UINT MaxVertices = 64;
    constexpr UINT MaxTriangles = 64;

    struct VertexHash
    {
        size_t operator()(const OBJVertex& vertex) const noexcept
        {
            const auto* bytes = reinterpret_cast<const unsigned char*>(&vertex);
            size_t hash = 2166136261u;
            for (size_t i = 0; i < sizeof(vertex); ++i)
                hash = (hash ^ bytes[i]) * 16777619u;
            return hash;
        }
    };

    struct VertexEqual
    {
        bool operator()(const OBJVertex& a, const OBJVertex& b) const noexcept
        {
            return std::memcmp(&a, &b, sizeof(a)) == 0;
        }
    };

    template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T>
    struct alignas(void*) PipelineEntry
    {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
        T value{};
    };

    bool ReadShader(const wchar_t* name, ID3DBlob** blob)
    {
        wchar_t module[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameW(nullptr, module, _countof(module));
        if (length == 0 || length >= _countof(module))
            return false;
        std::wstring path(module, length);
        path.resize(path.find_last_of(L"\\/") + 1);
        return SUCCEEDED(D3DReadFileToBlob((path + name).c_str(), blob));
    }

    bool Upload(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
        const void* input, UINT64 byteCount, ID3D12Resource** destination, ID3D12Resource** staging)
    {
        const auto desc = CD3DX12_RESOURCE_DESC::Buffer(byteCount);
        const CD3DX12_HEAP_PROPERTIES gpuHeap(D3D12_HEAP_TYPE_DEFAULT);
        const CD3DX12_HEAP_PROPERTIES cpuHeap(D3D12_HEAP_TYPE_UPLOAD);
        if (FAILED(device->CreateCommittedResource(&gpuHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(destination))) ||
            FAILED(device->CreateCommittedResource(&cpuHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(staging))))
            return false;
        void* mapped = nullptr;
        const D3D12_RANGE noRead = {0, 0};
        if (FAILED((*staging)->Map(0, &noRead, &mapped)))
            return false;
        std::memcpy(mapped, input, static_cast<size_t>(byteCount));
        (*staging)->Unmap(0, nullptr);
        commands->CopyBufferRegion(*destination, 0, *staging, 0, byteCount);
        auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(*destination,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        commands->ResourceBarrier(1, &barrier);
        return true;
    }
}

bool MeshPipeline::Build(const std::vector<OBJVertex>& vertices, const std::vector<UINT32>& indices,
    const std::vector<Submesh>& submeshes, std::vector<UINT>& vertexIndices,
    std::vector<UINT>& triangles)
{
    static_assert(sizeof(OBJVertex) == 48, "ModelVertex shader layout");
    static_assert(sizeof(Meshlet) == 16, "Meshlet shader layout");
    std::unordered_map<OBJVertex, UINT, VertexHash, VertexEqual> uniqueVertices;
    std::vector<UINT> canonical;
    canonical.reserve(vertices.size());
    for (UINT i = 0; i < vertices.size(); ++i)
        canonical.push_back(uniqueVertices.emplace(vertices[i], i).first->second);
    uniqueVertexCount = static_cast<UINT>(uniqueVertices.size());

    size_t inputIndex = 0;
    for (const Submesh& submesh : submeshes)
    {
        if (submesh.indexStart != inputIndex || submesh.indexCount % 3 != 0 ||
            submesh.indexCount == 0 || submesh.indexCount > indices.size() - inputIndex)
            return false;
        const UINT first = Count();
        const size_t end = inputIndex + submesh.indexCount;
        while (inputIndex < end)
        {
            Meshlet meshlet = {static_cast<UINT>(vertexIndices.size()), 0,
                static_cast<UINT>(triangles.size()), 0};
            std::unordered_map<UINT, UINT> localIndices;
            while (inputIndex < end && meshlet.triangleCount < MaxTriangles)
            {
                UINT global[3];
                UINT needed = 0;
                for (UINT corner = 0; corner < 3; ++corner)
                {
                    if (indices[inputIndex + corner] >= canonical.size())
                        return false;
                    global[corner] = canonical[indices[inputIndex + corner]];
                    if (!localIndices.count(global[corner]) &&
                        (corner == 0 || global[corner] != global[0]) &&
                        (corner != 2 || global[corner] != global[1]))
                        ++needed;
                }
                if (meshlet.vertexCount + needed > MaxVertices)
                    break;
                UINT packed = 0;
                for (UINT corner = 0; corner < 3; ++corner)
                {
                    const auto entry = localIndices.emplace(global[corner], meshlet.vertexCount);
                    if (entry.second)
                    {
                        vertexIndices.push_back(global[corner]);
                        ++meshlet.vertexCount;
                    }
                    packed |= entry.first->second << (corner * 8);
                }
                triangles.push_back(packed);
                ++meshlet.triangleCount;
                inputIndex += 3;
            }
            DirectX::XMFLOAT3 center{};
            for (UINT i = 0; i < meshlet.vertexCount; ++i)
            {
                const auto& position = vertices[vertexIndices[meshlet.vertexOffset + i]].position;
                center.x += position[0];
                center.y += position[1];
                center.z += position[2];
            }
            const float scale = 1.0f / meshlet.vertexCount;
            centers.emplace_back(center.x * scale, center.y * scale, center.z * scale);
            meshlets.push_back(meshlet);
        }
        ranges.push_back({first, Count() - first, submesh.textureIndex});
    }

    inputIndex = 0;
    for (const Meshlet& meshlet : meshlets)
    {
        for (UINT triangle = 0; triangle < meshlet.triangleCount; ++triangle)
        {
            const UINT packed = triangles[meshlet.triangleOffset + triangle];
            for (UINT corner = 0; corner < 3; ++corner)
            {
                const UINT local = (packed >> (corner * 8)) & 255;
                if (local >= meshlet.vertexCount ||
                    vertexIndices[meshlet.vertexOffset + local] != canonical[indices[inputIndex++]])
                    return false;
            }
        }
    }
    triangleCount = static_cast<UINT>(triangles.size());
    return triangleCount > 0 && inputIndex == indices.size();
}

bool MeshPipeline::CreatePipeline(ID3D12Device* device)
{
    using Microsoft::WRL::ComPtr;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options = {};
    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel = {D3D_SHADER_MODEL_6_5};
    ComPtr<ID3D12Device2> streamDevice;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) ||
        options.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel))) ||
        shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_5 || FAILED(device->QueryInterface(IID_PPV_ARGS(&streamDevice))))
        return false;

    ComPtr<ID3DBlob> ms, ps, signature;
    if (!ReadShader(L"SponzaMesh.cso", ms.GetAddressOf()) || !ReadShader(L"SponzaMeshPS.cso", ps.GetAddressOf()))
        return false;
    CD3DX12_DESCRIPTOR_RANGE texture(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
    CD3DX12_DESCRIPTOR_RANGE constants(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0);
    CD3DX12_ROOT_PARAMETER parameters[7];
    parameters[0].InitAsDescriptorTable(1, &constants, D3D12_SHADER_VISIBILITY_MESH);
    parameters[1].InitAsDescriptorTable(1, &texture, D3D12_SHADER_VISIBILITY_PIXEL);
    for (UINT i = 0; i < 4; ++i)
        parameters[i + 2].InitAsShaderResourceView(i + 1, 0, D3D12_SHADER_VISIBILITY_MESH);
    parameters[6].InitAsConstants(2, 1, 0, D3D12_SHADER_VISIBILITY_MESH);
    const CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP, 0, 1, D3D12_COMPARISON_FUNC_NEVER,
        D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK, 0, D3D12_FLOAT32_MAX, D3D12_SHADER_VISIBILITY_PIXEL);
    const CD3DX12_ROOT_SIGNATURE_DESC rootDesc(_countof(parameters), parameters, 1, &sampler);
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr)) ||
        FAILED(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root))))
        return false;

    struct PipelineStream
    {
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> mesh;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> pixel;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sampleMask;
        PipelineEntry<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> samples;
    } stream;
    stream.root.value = root.Get();
    stream.mesh.value = {ms->GetBufferPointer(), ms->GetBufferSize()};
    stream.pixel.value = {ps->GetBufferPointer(), ps->GetBufferSize()};
    stream.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    stream.rasterizer.value = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    stream.blend.value = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    stream.depth.value = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    stream.targets.value = {{DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
        DXGI_FORMAT_R8G8B8A8_UNORM}, 3};
    stream.depthFormat.value = DXGI_FORMAT_D24_UNORM_S8_UINT;
    stream.sampleMask.value = UINT_MAX;
    stream.samples.value = {1, 0};
    const D3D12_PIPELINE_STATE_STREAM_DESC desc = {sizeof(stream), &stream};
    return SUCCEEDED(streamDevice->CreatePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
}

bool MeshPipeline::Initialize(ID3D12Device* device, ID3D12CommandQueue* queue,
    const std::vector<OBJVertex>& vertices, const std::vector<UINT32>& indices,
    const std::vector<Submesh>& submeshes)
{
    using Microsoft::WRL::ComPtr;
    std::vector<UINT> vertexIndices, triangles;
    if (!Build(vertices, indices, submeshes, vertexIndices, triangles))
        return false;
    if (!CreatePipeline(device))
        return true;

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> staging[3];
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&commands))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
        !Upload(device, commands.Get(), meshlets.data(), meshlets.size() * sizeof(Meshlet), meshletBuffer.GetAddressOf(), staging[0].GetAddressOf()) ||
        !Upload(device, commands.Get(), vertexIndices.data(), vertexIndices.size() * sizeof(UINT), vertexIndexBuffer.GetAddressOf(), staging[1].GetAddressOf()) ||
        !Upload(device, commands.Get(), triangles.data(), triangles.size() * sizeof(UINT), triangleBuffer.GetAddressOf(), staging[2].GetAddressOf()) ||
        FAILED(commands->Close()))
        return false;
    ID3D12CommandList* submitted[] = {commands.Get()};
    queue->ExecuteCommandLists(1, submitted);
    return SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)) &&
        fence->GetCompletedValue() == 1;
}

UINT MeshPipeline::FindMeshletInView(DirectX::FXMMATRIX viewProjection) const
{
    float bestDistance = (std::numeric_limits<float>::max)();
    UINT selection = 0;
    for (UINT i = 0; i < Count(); ++i)
    {
        DirectX::XMFLOAT4 clip;
        DirectX::XMStoreFloat4(&clip, DirectX::XMVector3Transform(DirectX::XMLoadFloat3(&centers[i]), viewProjection));
        if (clip.w <= 0.0f || clip.z < 0.0f || clip.z > clip.w ||
            clip.x < -clip.w || clip.x > clip.w || clip.y < -clip.w || clip.y > clip.w)
            continue;
        const float distance = (clip.x * clip.x + clip.y * clip.y) / (clip.w * clip.w);
        if (distance < bestDistance)
        {
            bestDistance = distance;
            selection = i;
        }
    }
    return selection;
}

bool MeshPipeline::Draw(ID3D12GraphicsCommandList* commands, ID3D12DescriptorHeap* materialHeap,
    D3D12_GPU_VIRTUAL_ADDRESS vertices, UINT descriptorSize,
    bool colorMeshlets, bool singleMeshlet, UINT selected) const
{
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList6> meshCommands;
    if (!Ready() || FAILED(commands->QueryInterface(IID_PPV_ARGS(&meshCommands))))
        return false;
    ID3D12DescriptorHeap* heaps[] = {materialHeap};
    meshCommands->SetDescriptorHeaps(1, heaps);
    meshCommands->SetGraphicsRootSignature(root.Get());
    meshCommands->SetPipelineState(pipeline.Get());
    const auto heapStart = materialHeap->GetGPUDescriptorHandleForHeapStart();
    meshCommands->SetGraphicsRootDescriptorTable(0, heapStart);
    meshCommands->SetGraphicsRootShaderResourceView(2, vertices);
    meshCommands->SetGraphicsRootShaderResourceView(3, meshletBuffer->GetGPUVirtualAddress());
    meshCommands->SetGraphicsRootShaderResourceView(4, vertexIndexBuffer->GetGPUVirtualAddress());
    meshCommands->SetGraphicsRootShaderResourceView(5, triangleBuffer->GetGPUVirtualAddress());
    for (const MaterialRange& range : ranges)
    {
        if (singleMeshlet && (selected < range.first || selected - range.first >= range.count))
            continue;
        const CD3DX12_GPU_DESCRIPTOR_HANDLE texture(heapStart, 1 + range.textureIndex * 3, descriptorSize);
        meshCommands->SetGraphicsRootDescriptorTable(1, texture);
        const UINT end = singleMeshlet ? selected + 1 : range.first + range.count;
        for (UINT first = singleMeshlet ? selected : range.first; first < end;)
        {
            const UINT count = (std::min)(65535u, end - first);
            const UINT constants[] = {first, colorMeshlets ? 1u : 0u};
            meshCommands->SetGraphicsRoot32BitConstants(6, _countof(constants), constants, 0);
            meshCommands->DispatchMesh(count, 1, 1);
            first += count;
        }
    }
    return true;
}
