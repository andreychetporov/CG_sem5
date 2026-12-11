#include "RayTracedShadows.h"
#include <algorithm>
#include <cstring>
#include <d3dcompiler.h>
#include <string>

bool RayTracedShadows::Allocate(ID3D12Device* device, UINT64 size,
    D3D12_RESOURCE_STATES state, Buffer& buffer)
{
    const bool upload = state == D3D12_RESOURCE_STATE_GENERIC_READ;
    const CD3DX12_HEAP_PROPERTIES heap(upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT);
    const auto desc = CD3DX12_RESOURCE_DESC::Buffer(size,
        upload ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    return size != 0 && SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &desc, state, nullptr, IID_PPV_ARGS(&buffer)));
}

bool RayTracedShadows::Initialize(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
    const std::vector<Mesh>& meshes, UINT instanceCount)
{
    Microsoft::WRL::ComPtr<ID3D12Device5> dxrDevice;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxrDevice))) ||
        FAILED(commands->QueryInterface(IID_PPV_ARGS(&commandList))))
        return false;

    bottomLevels.resize(meshes.size());
    std::vector<D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC> builds(meshes.size());
    UINT64 scratchSize = 0;
    const auto asState = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
    for (size_t i = 0; i < meshes.size(); ++i)
    {
        auto& build = builds[i];
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.NumDescs = static_cast<UINT>(meshes[i].geometry.size());
        build.Inputs.pGeometryDescs = meshes[i].geometry.data();
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
        dxrDevice->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &info);
        if (!Allocate(device, info.ResultDataMaxSizeInBytes, asState, bottomLevels[i]))
            return false;
        scratchSize = (std::max)(scratchSize, info.ScratchDataSizeInBytes);
        build.DestAccelerationStructureData = bottomLevels[i]->GetGPUVirtualAddress();
    }

    topBuild.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    topBuild.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    topBuild.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    topBuild.Inputs.NumDescs = instanceCount;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    dxrDevice->GetRaytracingAccelerationStructurePrebuildInfo(&topBuild.Inputs, &info);
    instanceData.resize(instanceCount);
    if (!Allocate(device, instanceData.size() * sizeof(instanceData[0]),
            D3D12_RESOURCE_STATE_GENERIC_READ, instances) ||
        !Allocate(device, (std::max)(scratchSize, info.ScratchDataSizeInBytes),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, scratch) ||
        !Allocate(device, info.ResultDataMaxSizeInBytes, asState, topLevel))
        return false;

    topBuild.Inputs.InstanceDescs = instances->GetGPUVirtualAddress();
    topBuild.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
    topBuild.DestAccelerationStructureData = topLevel->GetGPUVirtualAddress();

    const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
    for (auto& build : builds)
    {
        build.ScratchAccelerationStructureData = topBuild.ScratchAccelerationStructureData;
        commandList->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        commandList->ResourceBarrier(1, &barrier);
    }
    return true;
}

void RayTracedShadows::SetInstance(UINT index, UINT mesh, DirectX::FXMMATRIX world)
{
    D3D12_RAYTRACING_INSTANCE_DESC desc = {};
    DirectX::XMFLOAT4X4 transform;

    DirectX::XMStoreFloat4x4(&transform, DirectX::XMMatrixTranspose(world));
    memcpy(desc.Transform, &transform, sizeof(desc.Transform));
    desc.InstanceID = index;
    desc.InstanceMask = 0xff;
    desc.AccelerationStructure = bottomLevels[mesh]->GetGPUVirtualAddress();
    if (memcmp(&instanceData[index], &desc, sizeof(desc)) != 0)
    {
        instanceData[index] = desc;
        dirty = true;
    }
}

bool RayTracedShadows::BuildTopLevel()
{
    if (!dirty)
        return true;

    void* destination = nullptr;
    const D3D12_RANGE noRead = { 0, 0 };
    if (FAILED(instances->Map(0, &noRead, &destination)))
        return false;
    memcpy(destination, instanceData.data(), instanceData.size() * sizeof(instanceData[0]));
    instances->Unmap(0, nullptr);
    commandList->BuildRaytracingAccelerationStructure(&topBuild, 0, nullptr);
    const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
    commandList->ResourceBarrier(1, &barrier);
    dirty = false;
    return true;
}

bool RTShadowPass::Initialize(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options = {};
    Microsoft::WRL::ComPtr<ID3D12Device5> dxrDevice;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
        options.RaytracingTier < D3D12_RAYTRACING_TIER_1_0 ||
        FAILED(device->QueryInterface(IID_PPV_ARGS(&dxrDevice))))
        return false;

    wchar_t modulePath[MAX_PATH] = {};
    const DWORD pathLength = GetModuleFileNameW(nullptr, modulePath, _countof(modulePath));
    if (pathLength == 0 || pathLength >= _countof(modulePath))
        return false;
    std::wstring shaderPath = modulePath;
    shaderPath.resize(shaderPath.find_last_of(L"\\/") + 1);
    shaderPath += L"RTShadowRays.cso";
    Microsoft::WRL::ComPtr<ID3DBlob> library, signature;
    if (FAILED(D3DReadFileToBlob(shaderPath.c_str(), &library)))
        return false;

    CD3DX12_DESCRIPTOR_RANGE ranges[] = {
        CD3DX12_DESCRIPTOR_RANGE(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0),
        CD3DX12_DESCRIPTOR_RANGE(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0)
    };
    CD3DX12_ROOT_PARAMETER parameters[4];
    parameters[0].InitAsDescriptorTable(1, &ranges[0]);
    parameters[1].InitAsDescriptorTable(1, &ranges[1]);
    parameters[2].InitAsShaderResourceView(3);
    parameters[3].InitAsConstants(sizeof(Constants) / sizeof(UINT), 0);
    const CD3DX12_ROOT_SIGNATURE_DESC rootDesc(_countof(parameters), parameters);
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr)) ||
        FAILED(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&root))))
        return false;

    constexpr wchar_t rayGen[] = L"ShadowRayGeneration";
    constexpr wchar_t miss[] = L"ShadowMiss";
    constexpr wchar_t hitGroup[] = L"ShadowHitGroup";
    D3D12_EXPORT_DESC exports[] = {
        {rayGen, nullptr, D3D12_EXPORT_FLAG_NONE}, {miss, nullptr, D3D12_EXPORT_FLAG_NONE}
    };
    const D3D12_DXIL_LIBRARY_DESC dxil = {
        {library->GetBufferPointer(), library->GetBufferSize()}, _countof(exports), exports
    };
    const D3D12_HIT_GROUP_DESC triangles = {
        hitGroup, D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr, nullptr, nullptr
    };
    const D3D12_RAYTRACING_SHADER_CONFIG shaderConfig = {sizeof(float), 2 * sizeof(float)};
    const D3D12_GLOBAL_ROOT_SIGNATURE globalRoot = {root.Get()};
    const D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig = {1};
    const D3D12_STATE_SUBOBJECT parts[] = {
        {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &dxil},
        {D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &triangles},
        {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shaderConfig},
        {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &globalRoot},
        {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipelineConfig}
    };
    const D3D12_STATE_OBJECT_DESC stateDesc = {
        D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, _countof(parts), parts
    };
    Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> properties;
    if (FAILED(dxrDevice->CreateStateObject(&stateDesc, IID_PPV_ARGS(&pipeline))) ||
        FAILED(pipeline.As(&properties)))
        return false;

    constexpr UINT64 record = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
    constexpr UINT64 identifier = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
    const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(3 * record);
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&shaderTable))))
        return false;

    const void* shaders[] = {
        properties->GetShaderIdentifier(rayGen), properties->GetShaderIdentifier(miss),
        properties->GetShaderIdentifier(hitGroup)
    };
    if (!shaders[0] || !shaders[1] || !shaders[2])
        return false;
    BYTE* destination = nullptr;
    const D3D12_RANGE noRead = {0, 0};
    if (FAILED(shaderTable->Map(0, &noRead, reinterpret_cast<void**>(&destination))))
        return false;
    memset(destination, 0, 3 * record);
    for (UINT i = 0; i < _countof(shaders); ++i)
        memcpy(destination + i * record, shaders[i], identifier);
    shaderTable->Unmap(0, nullptr);
    const auto address = shaderTable->GetGPUVirtualAddress();
    dispatch.RayGenerationShaderRecord = {address, identifier};
    dispatch.MissShaderTable = {address + record, identifier, identifier};
    dispatch.HitGroupTable = {address + 2 * record, identifier, identifier};
    return true;
}

bool RTShadowPass::Resize(ID3D12Device* device, UINT width, UINT height)
{
    visibility.Reset();
    if (!shaderTable || dispatch.RayGenerationShaderRecord.StartAddress == 0)
        return false;
    const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
    const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, width, height,
        1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&visibility))))
        return false;
    dispatch.Width = width;
    dispatch.Height = height;
    dispatch.Depth = 1;
    return true;
}

void RTShadowPass::Dispatch(ID3D12GraphicsCommandList* commands, ID3D12DescriptorHeap* heap,
    D3D12_GPU_DESCRIPTOR_HANDLE gbuffer, D3D12_GPU_DESCRIPTOR_HANDLE output,
    D3D12_GPU_VIRTUAL_ADDRESS scene, const Constants& constants)
{
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> dxr;
    if (FAILED(commands->QueryInterface(IID_PPV_ARGS(&dxr))))
        return;
    const auto toWrite = CD3DX12_RESOURCE_BARRIER::Transition(visibility.Get(),
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dxr->ResourceBarrier(1, &toWrite);
    ID3D12DescriptorHeap* heaps[] = {heap};
    dxr->SetDescriptorHeaps(1, heaps);
    dxr->SetComputeRootSignature(root.Get());
    dxr->SetComputeRootDescriptorTable(0, gbuffer);
    dxr->SetComputeRootDescriptorTable(1, output);
    dxr->SetComputeRootShaderResourceView(2, scene);
    dxr->SetComputeRoot32BitConstants(3, sizeof(Constants) / sizeof(UINT), &constants, 0);
    dxr->SetPipelineState1(pipeline.Get());
    dxr->DispatchRays(&dispatch);
    const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(visibility.Get(),
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dxr->ResourceBarrier(1, &toRead);
}
