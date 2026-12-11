#include "RenderingSystem.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <fstream>

namespace
{
	struct DDS_PIXELFORMAT
	{
		UINT size, flags, fourCC, rgbBitCount, rMask, gMask, bMask, aMask;
	};
	struct DDS_HEADER
	{
		UINT size, flags, height, width, pitchOrLinearSize, depth, mipMapCount;
		UINT reserved1[11];
		DDS_PIXELFORMAT ddspf;
		UINT caps, caps2, caps3, caps4, reserved2;
	};
	struct DDS_HEADER_DXT10
	{
		DXGI_FORMAT format;
		D3D12_RESOURCE_DIMENSION dimension;
		UINT miscFlag;
		UINT arraySize;
		UINT miscFlags2;
	};
	constexpr UINT DDS_MAGIC = 0x20534444;
	constexpr UINT DDS_FOURCC_DX10 = 0x30315844;
	constexpr UINT DDS_RESOURCE_MISC_TEXTURECUBE = 0x4;

	bool LoadDDSCubeOrTexture(ID3D12Device* device, ID3D12GraphicsCommandList* commandList,
		const wchar_t* filename, ComPtr<ID3D12Resource>& texture,
		std::vector<ComPtr<ID3D12Resource>>& uploadBuffers)
	{
		std::ifstream file(filename, std::ios::binary | std::ios::ate);
		if (!file) return false;
		const std::streamsize fileSize = file.tellg();
		file.seekg(0, std::ios::beg);
		std::vector<BYTE> bytes(static_cast<size_t>(fileSize));
		if (!file.read(reinterpret_cast<char*>(bytes.data()), fileSize)) return false;
		if (bytes.size() < sizeof(UINT) + sizeof(DDS_HEADER) + sizeof(DDS_HEADER_DXT10)) return false;

		const UINT magic = *reinterpret_cast<const UINT*>(bytes.data());
		const DDS_HEADER* header = reinterpret_cast<const DDS_HEADER*>(bytes.data() + sizeof(UINT));
		if (magic != DDS_MAGIC || header->size != 124 || header->ddspf.fourCC != DDS_FOURCC_DX10) return false;
		const DDS_HEADER_DXT10* dx10 = reinterpret_cast<const DDS_HEADER_DXT10*>(
			bytes.data() + sizeof(UINT) + sizeof(DDS_HEADER));
		if (dx10->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dx10->arraySize != 1) return false;

		const UINT mipCount = (std::max)(1u, header->mipMapCount);
		const bool isCube = (dx10->miscFlag & DDS_RESOURCE_MISC_TEXTURECUBE) != 0;
		const UINT arraySize = isCube ? 6u : 1u;
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = header->width;
		desc.Height = header->height;
		desc.DepthOrArraySize = static_cast<UINT16>(arraySize);
		desc.MipLevels = static_cast<UINT16>(mipCount);
		desc.Format = dx10->format;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

		D3D12_HEAP_PROPERTIES defaultHeap = {};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)))) return false;

		const UINT subresourceCount = arraySize * mipCount;
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(subresourceCount);
		std::vector<UINT> rowCounts(subresourceCount);
		std::vector<UINT64> rowSizes(subresourceCount);
		UINT64 uploadSize = 0;
		device->GetCopyableFootprints(&desc, 0, subresourceCount, 0, layouts.data(), rowCounts.data(),
			rowSizes.data(), &uploadSize);
		D3D12_HEAP_PROPERTIES uploadHeap = {};
		uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC uploadDesc = {};
		uploadDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		uploadDesc.Width = uploadSize;
		uploadDesc.Height = 1;
		uploadDesc.DepthOrArraySize = 1;
		uploadDesc.MipLevels = 1;
		uploadDesc.SampleDesc.Count = 1;
		uploadDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> upload;
		if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) return false;

		BYTE* destination = nullptr;
		if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&destination)))) return false;
		size_t sourceOffset = sizeof(UINT) + sizeof(DDS_HEADER) + sizeof(DDS_HEADER_DXT10);
		for (UINT arraySlice = 0; arraySlice < arraySize; ++arraySlice)
		{
			UINT mipWidth = header->width;
			UINT mipHeight = header->height;
			for (UINT mip = 0; mip < mipCount; ++mip)
			{
				const UINT subresource = arraySlice * mipCount + mip;
				const bool isBC6H = dx10->format == DXGI_FORMAT_BC6H_UF16 || dx10->format == DXGI_FORMAT_BC6H_SF16;
				const UINT bytesPerPixel = dx10->format == DXGI_FORMAT_R32G32_FLOAT ? 8u : 4u;
				const UINT sourceRowPitch = isBC6H ? ((mipWidth + 3) / 4) * 16 : mipWidth * bytesPerPixel;
				const UINT sourceRows = isBC6H ? (mipHeight + 3) / 4 : mipHeight;
				const size_t subresourceSize = static_cast<size_t>(sourceRowPitch) * sourceRows;
				if (sourceOffset + subresourceSize > bytes.size()) { upload->Unmap(0, nullptr); return false; }
				for (UINT row = 0; row < sourceRows; ++row)
					memcpy(destination + layouts[subresource].Offset + row * layouts[subresource].Footprint.RowPitch,
						bytes.data() + sourceOffset + row * sourceRowPitch, sourceRowPitch);
				sourceOffset += subresourceSize;
				mipWidth = (std::max)(1u, mipWidth >> 1);
				mipHeight = (std::max)(1u, mipHeight >> 1);
			}
		}
		upload->Unmap(0, nullptr);
		for (UINT subresource = 0; subresource < subresourceCount; ++subresource)
		{
			D3D12_TEXTURE_COPY_LOCATION dst = {};
			dst.pResource = texture.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst.SubresourceIndex = subresource;
			D3D12_TEXTURE_COPY_LOCATION src = {};
			src.pResource = upload.Get();
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint = layouts[subresource];
			commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		}
		auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		commandList->ResourceBarrier(1, &barrier);
		uploadBuffers.push_back(upload);
		return true;
	}
}
RenderingSystem::RenderingSystem()
{
	width = 0;
	height = 0;
	lightBufferMapped = nullptr;
	lightingCBMapped = nullptr;
	skyboxCBMapped = nullptr;
	cameraPosition[0] = 0.0f;
	cameraPosition[1] = 0.0f;
	cameraPosition[2] = 0.0f;
	debugMode = 0.0f;
	useFrustumCulling = true;
	useOctree = true;
	shadowMapInDepthWriteState = true;
	shadowsEnabled = true;
	pcfEnabled = true;
	particleComputeMapped = nullptr;
	particleRenderMapped = nullptr;
	currentParticleBuffer = 0;
	particleDescriptorSize = 0;
	particleBufferIsSRV[0] = false;
	particleBufferIsSRV[1] = false;
	eyeAdaptationMapped = nullptr;
	postProcessMapped = nullptr;
	mouseTrailMapped = nullptr;
	postProcessDescriptorSize = 0;
	luminanceTileCountX = 0;
	luminanceTileCountY = 0;
	hdrColorIsRenderTarget = true;
	adaptedLuminanceIsSRV = false;
	mouseTrailStates[0] = D3D12_RESOURCE_STATE_COMMON;
	mouseTrailStates[1] = D3D12_RESOURCE_STATE_COMMON;
	mouseTrailReadIndex = 0;
	resetMouseTrail = true;
	mouseTrailEnabled = true;
	resetEyeAdaptation = true;
	depthOfFieldEnabled = true;
	eyeAdaptationEnabled = true;
	eyeAdaptationTestEnabled = false;
	focusDistance = 20.0f;
	focusRange = 8.0f;
	maxBlurRadius = 9.0f;
	manualExposure = 1.0f;
	exposureKey = 0.55f;
	cascadeRadiiInitialized = false;
	for (UINT cascade = 0; cascade < CASCADE_COUNT; ++cascade)
		stableCascadeRadii[cascade] = 0.0f;
	cubeIndexCount = 0;
	sphereIndexCount = 0;
}
RenderingSystem::~RenderingSystem()
{
	if (lightBuffer && lightBufferMapped)
	{
		lightBuffer->Unmap(0, nullptr);
	}
	if (lightingConstantBuffer && lightingCBMapped)
	{
		lightingConstantBuffer->Unmap(0, nullptr);
	}
	if (skyboxConstantBuffer && skyboxCBMapped)
	{
		skyboxConstantBuffer->Unmap(0, nullptr);
	}
	if (particleComputeCB && particleComputeMapped)
	{
		particleComputeCB->Unmap(0, nullptr);
	}
	if (particleRenderCB && particleRenderMapped)
	{
		particleRenderCB->Unmap(0, nullptr);
	}
	if (eyeAdaptationCB && eyeAdaptationMapped)
	{
		eyeAdaptationCB->Unmap(0, nullptr);
	}
	if (mouseTrailCB && mouseTrailMapped)
	{
		mouseTrailCB->Unmap(0, nullptr);
	}
	if (postProcessCB && postProcessMapped)
	{
		postProcessCB->Unmap(0, nullptr);
	}
}
bool RenderingSystem::Initialize(ID3D12Device* device, ID3D12CommandQueue* commandQueue, UINT width, UINT height)
{
	this->width = width;
	this->height = height;
	if (!gBuffer.Initialize(device, width, height))
		return false;
	if (!CompileShaders(device))
		return false;
	if (!LoadIBLResources(device, commandQueue))
		return false;
	if (!CreateShadowResources(device))
		return false;
	if (!CreateShadowPass(device))
		return false;
	if (!CreateGeometryPass(device))
		return false;
	if (!CreateProceduralPass(device))
		return false;
	if (!CreateTessellationPass(device))
		return false;
	if (!CreateBillboardPass(device))
		return false;
	if (!CreateLightingPass(device))
		return false;
	if (!CreateSkyboxPass(device))
		return false;
	if (!CreatePostProcessing(device))
		return false;
	if (!CreateParticleSystem(device, commandQueue))
		return false;
	const UINT maxLights = 32;
	UINT lightBufferSize = (sizeof(Light) * maxLights + 255) & ~255;
	D3D12_HEAP_PROPERTIES heapProps = {};
	heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC bufferDesc = {};
	bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufferDesc.Width = lightBufferSize;
	bufferDesc.Height = 1;
	bufferDesc.DepthOrArraySize = 1;
	bufferDesc.MipLevels = 1;
	bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferDesc.SampleDesc.Count = 1;
	bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&lightBuffer))))
		return false;
	D3D12_RANGE range = { 0, 0 };
	if (FAILED(lightBuffer->Map(0, &range, reinterpret_cast<void**>(&lightBufferMapped))))
		return false;
	UINT cbSize = (sizeof(LightingConstants) + 255) & ~255;
	bufferDesc.Width = cbSize;
	if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&lightingConstantBuffer))))
		return false;
	if (FAILED(lightingConstantBuffer->Map(0, &range, reinterpret_cast<void**>(&lightingCBMapped))))
		return false;
	bufferDesc.Width = 256;
	if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&skyboxConstantBuffer))))
		return false;
	if (FAILED(skyboxConstantBuffer->Map(0, &range, reinterpret_cast<void**>(&skyboxCBMapped))))
		return false;
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
	heapDesc.NumDescriptors = 11;
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&lightingCBHeap))))
		return false;
	UINT descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE handle = lightingCBHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc = {};
	cbvDesc.BufferLocation = lightingConstantBuffer->GetGPUVirtualAddress();
	cbvDesc.SizeInBytes = cbSize;
	device->CreateConstantBufferView(&cbvDesc, handle);
	handle.ptr += descriptorSize;
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = DXGI_FORMAT_UNKNOWN;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Buffer.FirstElement = 0;
	srvDesc.Buffer.NumElements = maxLights;
	srvDesc.Buffer.StructureByteStride = sizeof(Light);
	device->CreateShaderResourceView(lightBuffer.Get(), &srvDesc, handle);
	handle.ptr += descriptorSize;
	D3D12_SHADER_RESOURCE_VIEW_DESC textureSrvDesc = {};
	textureSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	textureSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	textureSrvDesc.Texture2D.MipLevels = 1;
	textureSrvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	device->CreateShaderResourceView(gBuffer.GetPositionBuffer(), &textureSrvDesc, handle);
	handle.ptr += descriptorSize;
	device->CreateShaderResourceView(gBuffer.GetNormalBuffer(), &textureSrvDesc, handle);
	handle.ptr += descriptorSize;
	textureSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	device->CreateShaderResourceView(gBuffer.GetAlbedoBuffer(), &textureSrvDesc, handle);
	handle.ptr += descriptorSize;
	D3D12_SHADER_RESOURCE_VIEW_DESC shadowSrvDesc = {};
	shadowSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	shadowSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
	shadowSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	shadowSrvDesc.Texture2DArray.MipLevels = 1;
	shadowSrvDesc.Texture2DArray.ArraySize = CASCADE_COUNT;
	device->CreateShaderResourceView(shadowMap.Get(), &shadowSrvDesc, handle);
	handle.ptr += descriptorSize;
	D3D12_SHADER_RESOURCE_VIEW_DESC cubeSrvDesc = {};
	cubeSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	cubeSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
	cubeSrvDesc.Format = DXGI_FORMAT_BC6H_UF16;
	cubeSrvDesc.TextureCube.MipLevels = 1;
	device->CreateShaderResourceView(irradianceMap.Get(), &cubeSrvDesc, handle);
	handle.ptr += descriptorSize;
	cubeSrvDesc.TextureCube.MipLevels = 12;
	device->CreateShaderResourceView(prefilteredEnvMap.Get(), &cubeSrvDesc, handle);
	handle.ptr += descriptorSize;
	D3D12_SHADER_RESOURCE_VIEW_DESC brdfSrvDesc = {};
	brdfSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	brdfSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	brdfSrvDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
	brdfSrvDesc.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView(brdfIntegrationMap.Get(), &brdfSrvDesc, handle);
	if (rtShadowPass.Initialize(device))
		rtShadowPass.Resize(device, width, height);
	UpdateRTShadowViews(device);
	return true;
}
ComPtr<ID3DBlob> RenderingSystem::CompileShader(const wchar_t* filename, const char* entryPoint, const char* target)
{
	ComPtr<ID3DBlob> errorBlob;
	ComPtr<ID3DBlob> returnBlob;
	UINT compileFlags = 0;
#if defined(_DEBUG)
	compileFlags = D3DCOMPILE_DEBUG;
#endif
	HRESULT hr = D3DCompileFromFile(filename, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
		entryPoint, target, compileFlags, 0, returnBlob.GetAddressOf(), errorBlob.GetAddressOf());
	if (FAILED(hr))
	{
		if (errorBlob)
		{
			OutputDebugStringA((char*)errorBlob->GetBufferPointer());
			MessageBoxA(nullptr, (char*)errorBlob->GetBufferPointer(), "Shader Compilation Error", MB_OK);
		}
		return nullptr;
	}
	return returnBlob;
}
bool RenderingSystem::LoadIBLResources(ID3D12Device* device, ID3D12CommandQueue* commandQueue)
{
	ComPtr<ID3D12CommandAllocator> uploadAllocator;
	ComPtr<ID3D12GraphicsCommandList> uploadList;
	if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&uploadAllocator))))
		return false;
	if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, uploadAllocator.Get(), nullptr,
		IID_PPV_ARGS(&uploadList))))
		return false;
	std::vector<ComPtr<ID3D12Resource>> uploadBuffers;
	if (!LoadDDSCubeOrTexture(device, uploadList.Get(), L"model/ibl/IrradianceMap_BC6U.dds", irradianceMap, uploadBuffers))
		return false;
	if (!LoadDDSCubeOrTexture(device, uploadList.Get(), L"model/ibl/PreFilteredEnvMap_BC6U.dds", prefilteredEnvMap, uploadBuffers))
		return false;
	if (!LoadDDSCubeOrTexture(device, uploadList.Get(), L"model/ibl/IntegrationMap.dds", brdfIntegrationMap, uploadBuffers))
		return false;
	if (FAILED(uploadList->Close()))
		return false;
	ID3D12CommandList* lists[] = { uploadList.Get() };
	commandQueue->ExecuteCommandLists(1, lists);
	ComPtr<ID3D12Fence> fence;
	if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
		return false;
	if (FAILED(commandQueue->Signal(fence.Get(), 1)))
		return false;
	if (fence->GetCompletedValue() < 1)
	{
		HANDLE eventHandle = CreateEvent(nullptr, FALSE, FALSE, nullptr);
		if (!eventHandle) return false;
		fence->SetEventOnCompletion(1, eventHandle);
		WaitForSingleObject(eventHandle, INFINITE);
		CloseHandle(eventHandle);
	}
	return true;
}
bool RenderingSystem::CompileShaders(ID3D12Device* device)
{
	geometryVS = CompileShader(L"GeometryPass.hlsl", "VSMain", "vs_5_0");
	geometryPS = CompileShader(L"GeometryPass.hlsl", "PSMain", "ps_5_0");
	proceduralVS = CompileShader(L"ProceduralObject.hlsl", "VSMain", "vs_5_0");
	proceduralPS = CompileShader(L"ProceduralObject.hlsl", "PSMain", "ps_5_0");
	tessellationVS = CompileShader(L"TessellationPass.hlsl", "VSMain", "vs_5_0");
	tessellationHS = CompileShader(L"TessellationPass.hlsl", "HSMain", "hs_5_0");
	tessellationDS = CompileShader(L"TessellationPass.hlsl", "DSMain", "ds_5_0");
	tessellationPS = CompileShader(L"TessellationPass.hlsl", "PSMain", "ps_5_0");
	billboardVS = CompileShader(L"BillboardPass.hlsl", "VSMain", "vs_5_0");
	billboardPS = CompileShader(L"BillboardPass.hlsl", "PSMain", "ps_5_0");
	lightingVS = CompileShader(L"LightingPass.hlsl", "VSMain", "vs_5_0");
	lightingPS = CompileShader(L"LightingPass.hlsl", "PSMain", "ps_5_0");
	skyboxVS = CompileShader(L"Skybox.hlsl", "VSMain", "vs_5_0");
	skyboxPS = CompileShader(L"Skybox.hlsl", "PSMain", "ps_5_0");
	shadowVS = CompileShader(L"ShadowPass.hlsl", "VSMain", "vs_5_0");
	particleCS = CompileShader(L"ParticleUpdate.hlsl", "CSMain", "cs_5_0");
	particleVS = CompileShader(L"ParticlePass.hlsl", "VSMain", "vs_5_0");
	particleGS = CompileShader(L"ParticlePass.hlsl", "GSMain", "gs_5_0");
	particlePS = CompileShader(L"ParticlePass.hlsl", "PSMain", "ps_5_0");
	eyeReduceCS = CompileShader(L"EyeAdaptation.hlsl", "CSReduceTiles", "cs_5_0");
	eyeAdaptCS = CompileShader(L"EyeAdaptation.hlsl", "CSAdapt", "cs_5_0");
	mouseTrailCS = CompileShader(L"MouseTrail.hlsl", "CSMain", "cs_5_0");
	postProcessVS = CompileShader(L"PostProcess.hlsl", "VSMain", "vs_5_0");
	postProcessPS = CompileShader(L"PostProcess.hlsl", "PSMain", "ps_5_0");
	if (!geometryVS || !geometryPS || !lightingVS || !lightingPS || !skyboxVS || !skyboxPS)
		return false;
	if (!proceduralVS || !proceduralPS)
		return false;
	if (!tessellationVS || !tessellationHS || !tessellationDS || !tessellationPS)
		return false;
	if (!billboardVS || !billboardPS)
		return false;
	if (!shadowVS)
		return false;
	if (!particleCS || !particleVS || !particleGS || !particlePS)
		return false;
	if (!eyeReduceCS || !eyeAdaptCS || !mouseTrailCS || !postProcessVS || !postProcessPS)
		return false;
	return true;
}
bool RenderingSystem::CreateGeometryPass(ID3D12Device* device)
{
	CD3DX12_DESCRIPTOR_RANGE cbvRange(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0);
	CD3DX12_DESCRIPTOR_RANGE srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
	CD3DX12_ROOT_PARAMETER rootParameters[2];
	rootParameters[0].InitAsDescriptorTable(1, &cbvRange, D3D12_SHADER_VISIBILITY_ALL);
	rootParameters[1].InitAsDescriptorTable(1, &srvRange, D3D12_SHADER_VISIBILITY_PIXEL);
	D3D12_STATIC_SAMPLER_DESC sampler = {};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.MipLODBias = 0;
	sampler.MaxAnisotropy = 0;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	sampler.MinLOD = 0.0f;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderRegister = 0;
	sampler.RegisterSpace = 0;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, rootParameters, 1, &sampler,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
	ComPtr<ID3DBlob> serializedRootSig;
	ComPtr<ID3DBlob> errorBlob;
	if (FAILED(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
		serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&geometryRootSignature))))
		return false;
	D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 40, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
	psoDesc.pRootSignature = geometryRootSignature.Get();
	psoDesc.VS.pShaderBytecode = geometryVS->GetBufferPointer();
	psoDesc.VS.BytecodeLength = geometryVS->GetBufferSize();
	psoDesc.PS.pShaderBytecode = geometryPS->GetBufferPointer();
	psoDesc.PS.BytecodeLength = geometryPS->GetBufferSize();
	psoDesc.InputLayout.pInputElementDescs = inputLayout;
	psoDesc.InputLayout.NumElements = _countof(inputLayout);
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.NumRenderTargets = 3;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[2] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	psoDesc.SampleDesc.Count = 1;
	if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&geometryPSO))))
		return false;
	return true;
}
bool RenderingSystem::CreateProceduralPass(ID3D12Device* device)
{
	CD3DX12_ROOT_PARAMETER rootParameters[1];
	rootParameters[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL);
	CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(1, rootParameters, 0, nullptr,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
	ComPtr<ID3DBlob> serializedRootSig;
	ComPtr<ID3DBlob> errorBlob;
	if (FAILED(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
		serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&proceduralRootSignature))))
		return false;
	D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TANGENT", 1, DXGI_FORMAT_R32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
	psoDesc.pRootSignature = proceduralRootSignature.Get();
	psoDesc.VS.pShaderBytecode = proceduralVS->GetBufferPointer();
	psoDesc.VS.BytecodeLength = proceduralVS->GetBufferSize();
	psoDesc.PS.pShaderBytecode = proceduralPS->GetBufferPointer();
	psoDesc.PS.BytecodeLength = proceduralPS->GetBufferSize();
	psoDesc.InputLayout.pInputElementDescs = inputLayout;
	psoDesc.InputLayout.NumElements = _countof(inputLayout);
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.NumRenderTargets = 3;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[2] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	psoDesc.SampleDesc.Count = 1;
	if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&proceduralPSO))))
		return false;
	return true;
}
bool RenderingSystem::CreateTessellationPass(ID3D12Device* device)
{
	CD3DX12_DESCRIPTOR_RANGE cbvRange(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0);
	CD3DX12_DESCRIPTOR_RANGE srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0);
	CD3DX12_ROOT_PARAMETER rootParameters[2];
	rootParameters[0].InitAsDescriptorTable(1, &cbvRange, D3D12_SHADER_VISIBILITY_ALL);
	rootParameters[1].InitAsDescriptorTable(1, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
	D3D12_STATIC_SAMPLER_DESC sampler = {};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.MipLODBias = 0;
	sampler.MaxAnisotropy = 0;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	sampler.MinLOD = 0.0f;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderRegister = 0;
	sampler.RegisterSpace = 0;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, rootParameters, 1, &sampler,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
	ComPtr<ID3DBlob> serializedRootSig;
	ComPtr<ID3DBlob> errorBlob;
	if (FAILED(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
		serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&tessellationRootSignature))))
		return false;
	D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 40, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
	psoDesc.pRootSignature = tessellationRootSignature.Get();
	psoDesc.VS.pShaderBytecode = tessellationVS->GetBufferPointer();
	psoDesc.VS.BytecodeLength = tessellationVS->GetBufferSize();
	psoDesc.HS.pShaderBytecode = tessellationHS->GetBufferPointer();
	psoDesc.HS.BytecodeLength = tessellationHS->GetBufferSize();
	psoDesc.DS.pShaderBytecode = tessellationDS->GetBufferPointer();
	psoDesc.DS.BytecodeLength = tessellationDS->GetBufferSize();
	psoDesc.PS.pShaderBytecode = tessellationPS->GetBufferPointer();
	psoDesc.PS.BytecodeLength = tessellationPS->GetBufferSize();
	psoDesc.InputLayout.pInputElementDescs = inputLayout;
	psoDesc.InputLayout.NumElements = _countof(inputLayout);
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
	psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.NumRenderTargets = 3;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[2] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	psoDesc.SampleDesc.Count = 1;
	if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&tessellationPSO))))
		return false;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_WIREFRAME;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&tessellationWireframePSO))))
		return false;
	return true;
}
bool RenderingSystem::CreateLightingPass(ID3D12Device* device)
{
	CD3DX12_DESCRIPTOR_RANGE ranges[2];
	ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0);
	ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 9, 0);
	CD3DX12_ROOT_PARAMETER rootParameters[2];
	rootParameters[0].InitAsDescriptorTable(1, &ranges[0], D3D12_SHADER_VISIBILITY_PIXEL);
	rootParameters[1].InitAsDescriptorTable(1, &ranges[1], D3D12_SHADER_VISIBILITY_PIXEL);
	D3D12_STATIC_SAMPLER_DESC sampler = {};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MipLODBias = 0;
	sampler.MaxAnisotropy = 0;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	sampler.MinLOD = 0.0f;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderRegister = 0;
	sampler.RegisterSpace = 0;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_STATIC_SAMPLER_DESC shadowSampler = {};
	shadowSampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
	shadowSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
	shadowSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
	shadowSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
	shadowSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
	shadowSampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
	shadowSampler.MinLOD = 0.0f;
	shadowSampler.MaxLOD = D3D12_FLOAT32_MAX;
	shadowSampler.ShaderRegister = 1;
	shadowSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_STATIC_SAMPLER_DESC samplers[] = { sampler, shadowSampler };
	CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, rootParameters, _countof(samplers), samplers,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
	ComPtr<ID3DBlob> serializedRootSig;
	ComPtr<ID3DBlob> errorBlob;
	if (FAILED(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
		serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&lightingRootSignature))))
		return false;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
	psoDesc.pRootSignature = lightingRootSignature.Get();
	psoDesc.VS.pShaderBytecode = lightingVS->GetBufferPointer();
	psoDesc.VS.BytecodeLength = lightingVS->GetBufferSize();
	psoDesc.PS.pShaderBytecode = lightingPS->GetBufferPointer();
	psoDesc.PS.BytecodeLength = lightingPS->GetBufferSize();
	psoDesc.InputLayout = { nullptr, 0 };
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	D3D12_DEPTH_STENCIL_DESC dsDesc = {};
	dsDesc.DepthEnable = FALSE;
	dsDesc.StencilEnable = FALSE;
	psoDesc.DepthStencilState = dsDesc;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	psoDesc.SampleDesc.Count = 1;
	if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&lightingPSO))))
		return false;

	return true;
}
bool RenderingSystem::CreateSkyboxPass(ID3D12Device* device)
{
	CD3DX12_DESCRIPTOR_RANGE environmentRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
	CD3DX12_ROOT_PARAMETER parameters[2];
	parameters[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL);
	parameters[1].InitAsDescriptorTable(1, &environmentRange, D3D12_SHADER_VISIBILITY_PIXEL);
	D3D12_STATIC_SAMPLER_DESC sampler = {};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MinLOD = 0.0f;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderRegister = 0;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	CD3DX12_ROOT_SIGNATURE_DESC rootDesc(_countof(parameters), parameters, 1, &sampler);
	ComPtr<ID3DBlob> serialized;
	ComPtr<ID3DBlob> errors;
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), errors.GetAddressOf()))) return false;
	if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(&skyboxRootSignature)))) return false;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = skyboxRootSignature.Get();
	desc.VS = { skyboxVS->GetBufferPointer(), skyboxVS->GetBufferSize() };
	desc.PS = { skyboxPS->GetBufferPointer(), skyboxPS->GetBufferSize() };
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	desc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	desc.DepthStencilState.DepthEnable = FALSE;
	desc.DepthStencilState.StencilEnable = FALSE;
	desc.SampleMask = UINT_MAX;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	desc.SampleDesc.Count = 1;
	return SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&skyboxPSO)));
}
bool RenderingSystem::CreatePostProcessing(ID3D12Device* device)
{
	D3D12_DESCRIPTOR_HEAP_DESC descriptorHeapDesc = {};


	descriptorHeapDesc.NumDescriptors = 11;
	descriptorHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	descriptorHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if (FAILED(device->CreateDescriptorHeap(&descriptorHeapDesc,
		IID_PPV_ARGS(&postProcessDescriptorHeap))))
		return false;
	postProcessDescriptorSize = device->GetDescriptorHandleIncrementSize(
		D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
	rtvHeapDesc.NumDescriptors = 1;
	rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	if (FAILED(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&hdrRTVHeap))))
		return false;

	D3D12_HEAP_PROPERTIES uploadHeap = {};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC constantBufferDesc = {};
	constantBufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	constantBufferDesc.Width = 256;
	constantBufferDesc.Height = 1;
	constantBufferDesc.DepthOrArraySize = 1;
	constantBufferDesc.MipLevels = 1;
	constantBufferDesc.Format = DXGI_FORMAT_UNKNOWN;
	constantBufferDesc.SampleDesc.Count = 1;
	constantBufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE,
		&constantBufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
		IID_PPV_ARGS(&eyeAdaptationCB))))
		return false;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE,
		&constantBufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
		IID_PPV_ARGS(&mouseTrailCB))))
		return false;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE,
		&constantBufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
		IID_PPV_ARGS(&postProcessCB))))
		return false;
	D3D12_RANGE noRead = { 0, 0 };
	if (FAILED(eyeAdaptationCB->Map(0, &noRead,
		reinterpret_cast<void**>(&eyeAdaptationMapped))))
		return false;
	if (FAILED(mouseTrailCB->Map(0, &noRead,
		reinterpret_cast<void**>(&mouseTrailMapped))))
		return false;
	if (FAILED(postProcessCB->Map(0, &noRead,
		reinterpret_cast<void**>(&postProcessMapped))))
		return false;

	CD3DX12_DESCRIPTOR_RANGE eyeSrvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
	CD3DX12_DESCRIPTOR_RANGE tileUavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
	CD3DX12_DESCRIPTOR_RANGE adaptedUavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1);
	CD3DX12_ROOT_PARAMETER eyeParameters[4];
	eyeParameters[0].InitAsDescriptorTable(1, &eyeSrvRange);
	eyeParameters[1].InitAsDescriptorTable(1, &tileUavRange);
	eyeParameters[2].InitAsDescriptorTable(1, &adaptedUavRange);
	eyeParameters[3].InitAsConstantBufferView(0);
	CD3DX12_ROOT_SIGNATURE_DESC eyeRootDesc(_countof(eyeParameters), eyeParameters);
	ComPtr<ID3DBlob> serialized;
	ComPtr<ID3DBlob> errors;
	if (FAILED(D3D12SerializeRootSignature(&eyeRootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), errors.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(),
		serialized->GetBufferSize(), IID_PPV_ARGS(&eyeAdaptationRootSignature))))
		return false;

	D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc = {};
	computeDesc.pRootSignature = eyeAdaptationRootSignature.Get();
	computeDesc.CS = { eyeReduceCS->GetBufferPointer(), eyeReduceCS->GetBufferSize() };
	if (FAILED(device->CreateComputePipelineState(&computeDesc, IID_PPV_ARGS(&eyeReducePSO))))
		return false;
	computeDesc.CS = { eyeAdaptCS->GetBufferPointer(), eyeAdaptCS->GetBufferSize() };
	if (FAILED(device->CreateComputePipelineState(&computeDesc, IID_PPV_ARGS(&eyeAdaptPSO))))
		return false;

	CD3DX12_DESCRIPTOR_RANGE trailSrvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
	CD3DX12_DESCRIPTOR_RANGE trailUavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
	CD3DX12_ROOT_PARAMETER trailParameters[3];
	trailParameters[0].InitAsDescriptorTable(1, &trailSrvRange);
	trailParameters[1].InitAsDescriptorTable(1, &trailUavRange);
	trailParameters[2].InitAsConstantBufferView(0);
	CD3DX12_ROOT_SIGNATURE_DESC trailRootDesc(_countof(trailParameters), trailParameters);
	serialized.Reset();
	errors.Reset();
	if (FAILED(D3D12SerializeRootSignature(&trailRootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), errors.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(),
		serialized->GetBufferSize(), IID_PPV_ARGS(&mouseTrailRootSignature))))
		return false;
	computeDesc.pRootSignature = mouseTrailRootSignature.Get();
	computeDesc.CS = { mouseTrailCS->GetBufferPointer(), mouseTrailCS->GetBufferSize() };
	if (FAILED(device->CreateComputePipelineState(&computeDesc, IID_PPV_ARGS(&mouseTrailPSO))))
		return false;

	CD3DX12_DESCRIPTOR_RANGE postSrvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0);
	CD3DX12_DESCRIPTOR_RANGE postTrailSrvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 5);
	CD3DX12_ROOT_PARAMETER postParameters[3];
	postParameters[0].InitAsDescriptorTable(1, &postSrvRange, D3D12_SHADER_VISIBILITY_PIXEL);
	postParameters[1].InitAsDescriptorTable(1, &postTrailSrvRange, D3D12_SHADER_VISIBILITY_PIXEL);
	postParameters[2].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_PIXEL);
	D3D12_STATIC_SAMPLER_DESC linearSampler = {};
	linearSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	linearSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	linearSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	linearSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	linearSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	linearSampler.MinLOD = 0.0f;
	linearSampler.MaxLOD = D3D12_FLOAT32_MAX;
	linearSampler.ShaderRegister = 0;
	linearSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	CD3DX12_ROOT_SIGNATURE_DESC postRootDesc(_countof(postParameters), postParameters,
		1, &linearSampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
	serialized.Reset();
	errors.Reset();
	if (FAILED(D3D12SerializeRootSignature(&postRootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), errors.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(),
		serialized->GetBufferSize(), IID_PPV_ARGS(&postProcessRootSignature))))
		return false;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC postDesc = {};
	postDesc.pRootSignature = postProcessRootSignature.Get();
	postDesc.VS = { postProcessVS->GetBufferPointer(), postProcessVS->GetBufferSize() };
	postDesc.PS = { postProcessPS->GetBufferPointer(), postProcessPS->GetBufferSize() };
	postDesc.InputLayout = { nullptr, 0 };
	postDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	postDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	postDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	postDesc.DepthStencilState.DepthEnable = FALSE;
	postDesc.DepthStencilState.StencilEnable = FALSE;
	postDesc.SampleMask = UINT_MAX;
	postDesc.NumRenderTargets = 1;
	postDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	postDesc.SampleDesc.Count = 1;
	if (FAILED(device->CreateGraphicsPipelineState(&postDesc, IID_PPV_ARGS(&postProcessPSO))))
		return false;

	return CreatePostProcessTargets(device, width, height);
}
bool RenderingSystem::CreatePostProcessTargets(ID3D12Device* device, UINT targetWidth, UINT targetHeight)
{
	hdrColorBuffer.Reset();
	luminanceTiles.Reset();
	adaptedLuminance.Reset();
	mouseTrailBuffers[0].Reset();
	mouseTrailBuffers[1].Reset();
	luminanceTileCountX = (targetWidth + 15) / 16;
	luminanceTileCountY = (targetHeight + 15) / 16;

	D3D12_HEAP_PROPERTIES defaultHeap = {};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = targetWidth;
	textureDesc.Height = targetHeight;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_CLEAR_VALUE hdrClear = {};
	hdrClear.Format = textureDesc.Format;
	hdrClear.Color[3] = 1.0f;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
		&textureDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, &hdrClear,
		IID_PPV_ARGS(&hdrColorBuffer))))
		return false;
	device->CreateRenderTargetView(hdrColorBuffer.Get(), nullptr,
		hdrRTVHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_RESOURCE_DESC bufferDesc = {};
	bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufferDesc.Width = sizeof(float) * luminanceTileCountX * luminanceTileCountY;
	bufferDesc.Height = 1;
	bufferDesc.DepthOrArraySize = 1;
	bufferDesc.MipLevels = 1;
	bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferDesc.SampleDesc.Count = 1;
	bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	bufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
		&bufferDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
		IID_PPV_ARGS(&luminanceTiles))))
		return false;
	bufferDesc.Width = sizeof(float);
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
		&bufferDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
		IID_PPV_ARGS(&adaptedLuminance))))
		return false;

	D3D12_RESOURCE_DESC trailDesc = textureDesc;
	trailDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	for (UINT i = 0; i < 2; ++i)
	{
		if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
			&trailDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
			IID_PPV_ARGS(&mouseTrailBuffers[i]))))
			return false;
		mouseTrailStates[i] = D3D12_RESOURCE_STATE_COMMON;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE handle =
		postProcessDescriptorHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC textureSrv = {};
	textureSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	textureSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	textureSrv.Texture2D.MipLevels = 1;
	textureSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	device->CreateShaderResourceView(hdrColorBuffer.Get(), &textureSrv, handle);
	handle.ptr += postProcessDescriptorSize;
	textureSrv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	device->CreateShaderResourceView(gBuffer.GetPositionBuffer(), &textureSrv, handle);
	handle.ptr += postProcessDescriptorSize;
	device->CreateShaderResourceView(gBuffer.GetNormalBuffer(), &textureSrv, handle);
	handle.ptr += postProcessDescriptorSize;
	textureSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	device->CreateShaderResourceView(gBuffer.GetAlbedoBuffer(), &textureSrv, handle);
	handle.ptr += postProcessDescriptorSize;
	D3D12_SHADER_RESOURCE_VIEW_DESC bufferSrv = {};
	bufferSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	bufferSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	bufferSrv.Format = DXGI_FORMAT_UNKNOWN;
	bufferSrv.Buffer.NumElements = 1;
	bufferSrv.Buffer.StructureByteStride = sizeof(float);
	device->CreateShaderResourceView(adaptedLuminance.Get(), &bufferSrv, handle);
	handle.ptr += postProcessDescriptorSize;
	textureSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	device->CreateShaderResourceView(mouseTrailBuffers[0].Get(), &textureSrv, handle);
	handle.ptr += postProcessDescriptorSize;
	device->CreateShaderResourceView(mouseTrailBuffers[1].Get(), &textureSrv, handle);
	handle.ptr += postProcessDescriptorSize;
	D3D12_UNORDERED_ACCESS_VIEW_DESC bufferUav = {};
	bufferUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	bufferUav.Format = DXGI_FORMAT_UNKNOWN;
	bufferUav.Buffer.NumElements = luminanceTileCountX * luminanceTileCountY;
	bufferUav.Buffer.StructureByteStride = sizeof(float);
	device->CreateUnorderedAccessView(luminanceTiles.Get(), nullptr, &bufferUav, handle);
	handle.ptr += postProcessDescriptorSize;
	bufferUav.Buffer.NumElements = 1;
	device->CreateUnorderedAccessView(adaptedLuminance.Get(), nullptr, &bufferUav, handle);
	handle.ptr += postProcessDescriptorSize;
	D3D12_UNORDERED_ACCESS_VIEW_DESC trailUav = {};
	trailUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	trailUav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	device->CreateUnorderedAccessView(mouseTrailBuffers[0].Get(), nullptr, &trailUav, handle);
	handle.ptr += postProcessDescriptorSize;
	device->CreateUnorderedAccessView(mouseTrailBuffers[1].Get(), nullptr, &trailUav, handle);

	hdrColorIsRenderTarget = true;
	adaptedLuminanceIsSRV = false;
	mouseTrailReadIndex = 0;
	resetMouseTrail = true;
	resetEyeAdaptation = true;
	return true;
}
bool RenderingSystem::CreateParticleSystem(ID3D12Device* device, ID3D12CommandQueue* commandQueue)
{
	struct ParticleData
	{
		float position[3]; float age;
		float velocity[3]; float lifetime;
		float color[4];
		float size; float padding[3];
	};
	const UINT64 particleBufferSize = sizeof(ParticleData) * PARTICLE_COUNT;
	D3D12_HEAP_PROPERTIES defaultHeap = {};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC bufferDesc = {};
	bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufferDesc.Width = particleBufferSize;
	bufferDesc.Height = 1;
	bufferDesc.DepthOrArraySize = 1;
	bufferDesc.MipLevels = 1;
	bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferDesc.SampleDesc.Count = 1;
	bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	bufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&particleBuffers[0])))) return false;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&particleBuffers[1])))) return false;
	bufferDesc.Width = sizeof(UINT);
	bufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	for (UINT i = 0; i < 2; ++i)
	{
		if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&particleCounters[i])))) return false;
	}

	D3D12_HEAP_PROPERTIES uploadHeap = {};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	bufferDesc.Width = particleBufferSize;
	bufferDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
	ComPtr<ID3D12Resource> particleInitUpload;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&particleInitUpload)))) return false;
	std::vector<ParticleData> initialParticles(PARTICLE_COUNT);
	for (UINT i = 0; i < PARTICLE_COUNT; ++i)
	{
		initialParticles[i].age = 1.0f;
		initialParticles[i].lifetime = 0.0f;
		initialParticles[i].color[0] = 1.0f;
		initialParticles[i].color[1] = 0.5f;
		initialParticles[i].color[2] = 0.1f;
		initialParticles[i].color[3] = 1.0f;
	}
	UINT8* mapped = nullptr;
	D3D12_RANGE readRange = { 0, 0 };
	particleInitUpload->Map(0, &readRange, reinterpret_cast<void**>(&mapped));
	memcpy(mapped, initialParticles.data(), particleBufferSize);
	particleInitUpload->Unmap(0, nullptr);

	bufferDesc.Width = 8;
	ComPtr<ID3D12Resource> counterInitUpload;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&counterInitUpload)))) return false;
	counterInitUpload->Map(0, &readRange, reinterpret_cast<void**>(&mapped));
	UINT counterValues[2] = { PARTICLE_COUNT, 0 };
	memcpy(mapped, counterValues, sizeof(counterValues));
	counterInitUpload->Unmap(0, nullptr);
	bufferDesc.Width = sizeof(UINT);
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&particleZeroUpload)))) return false;
	particleZeroUpload->Map(0, &readRange, reinterpret_cast<void**>(&mapped));
	*reinterpret_cast<UINT*>(mapped) = 0;
	particleZeroUpload->Unmap(0, nullptr);

	ComPtr<ID3D12CommandAllocator> initAllocator;
	ComPtr<ID3D12GraphicsCommandList> initList;
	if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&initAllocator)))) return false;
	if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, initAllocator.Get(), nullptr,
		IID_PPV_ARGS(&initList)))) return false;
	initList->CopyBufferRegion(particleBuffers[0].Get(), 0, particleInitUpload.Get(), 0, particleBufferSize);
	initList->CopyBufferRegion(particleCounters[0].Get(), 0, counterInitUpload.Get(), 0, sizeof(UINT));
	initList->CopyBufferRegion(particleCounters[1].Get(), 0, counterInitUpload.Get(), sizeof(UINT), sizeof(UINT));
	D3D12_RESOURCE_BARRIER initBarriers[3] = {
		CD3DX12_RESOURCE_BARRIER::Transition(particleBuffers[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(particleCounters[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(particleCounters[1].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
	};
	initList->ResourceBarrier(3, initBarriers);
	initList->Close();
	ID3D12CommandList* initLists[] = { initList.Get() };
	commandQueue->ExecuteCommandLists(1, initLists);
	ComPtr<ID3D12Fence> initFence;
	if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&initFence)))) return false;
	HANDLE eventHandle = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	if (!eventHandle) return false;
	commandQueue->Signal(initFence.Get(), 1);
	initFence->SetEventOnCompletion(1, eventHandle);
	WaitForSingleObject(eventHandle, INFINITE);
	CloseHandle(eventHandle);

	D3D12_DESCRIPTOR_HEAP_DESC descriptorHeapDesc = {};
	descriptorHeapDesc.NumDescriptors = 4;
	descriptorHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	descriptorHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if (FAILED(device->CreateDescriptorHeap(&descriptorHeapDesc, IID_PPV_ARGS(&particleDescriptorHeap)))) return false;
	particleDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (UINT i = 0; i < 2; ++i)
	{
		CD3DX12_CPU_DESCRIPTOR_HANDLE uavHandle(particleDescriptorHeap->GetCPUDescriptorHandleForHeapStart(), i, particleDescriptorSize);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.Buffer.NumElements = PARTICLE_COUNT;
		uavDesc.Buffer.StructureByteStride = sizeof(ParticleData);
		device->CreateUnorderedAccessView(particleBuffers[i].Get(), particleCounters[i].Get(), &uavDesc, uavHandle);
		CD3DX12_CPU_DESCRIPTOR_HANDLE srvHandle(particleDescriptorHeap->GetCPUDescriptorHandleForHeapStart(), 2 + i, particleDescriptorSize);
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.Buffer.NumElements = PARTICLE_COUNT;
		srvDesc.Buffer.StructureByteStride = sizeof(ParticleData);
		device->CreateShaderResourceView(particleBuffers[i].Get(), &srvDesc, srvHandle);
	}

	bufferDesc.Width = 256;
	bufferDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&particleComputeCB)))) return false;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&particleRenderCB)))) return false;
	particleComputeCB->Map(0, &readRange, reinterpret_cast<void**>(&particleComputeMapped));
	particleRenderCB->Map(0, &readRange, reinterpret_cast<void**>(&particleRenderMapped));

	CD3DX12_DESCRIPTOR_RANGE inputRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
	CD3DX12_DESCRIPTOR_RANGE outputRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1);
	CD3DX12_ROOT_PARAMETER computeParameters[3];
	computeParameters[0].InitAsDescriptorTable(1, &inputRange);
	computeParameters[1].InitAsDescriptorTable(1, &outputRange);
	computeParameters[2].InitAsConstantBufferView(0);
	CD3DX12_ROOT_SIGNATURE_DESC computeRootDesc(3, computeParameters, 0, nullptr);
	ComPtr<ID3DBlob> serialized;
	ComPtr<ID3DBlob> errors;
	if (FAILED(D3D12SerializeRootSignature(&computeRootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), errors.GetAddressOf()))) return false;
	if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(&particleComputeRootSignature)))) return false;
	D3D12_COMPUTE_PIPELINE_STATE_DESC computePSODesc = {};
	computePSODesc.pRootSignature = particleComputeRootSignature.Get();
	computePSODesc.CS = { particleCS->GetBufferPointer(), particleCS->GetBufferSize() };
	if (FAILED(device->CreateComputePipelineState(&computePSODesc, IID_PPV_ARGS(&particleComputePSO)))) return false;

	CD3DX12_DESCRIPTOR_RANGE renderRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
	CD3DX12_ROOT_PARAMETER renderParameters[2];
	renderParameters[0].InitAsDescriptorTable(1, &renderRange, D3D12_SHADER_VISIBILITY_VERTEX);
	renderParameters[1].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL);
	CD3DX12_ROOT_SIGNATURE_DESC renderRootDesc(2, renderParameters, 0, nullptr,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
	serialized.Reset(); errors.Reset();
	if (FAILED(D3D12SerializeRootSignature(&renderRootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), errors.GetAddressOf()))) return false;
	if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(&particleRenderRootSignature)))) return false;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC renderPSODesc = {};
	renderPSODesc.pRootSignature = particleRenderRootSignature.Get();
	renderPSODesc.VS = { particleVS->GetBufferPointer(), particleVS->GetBufferSize() };
	renderPSODesc.GS = { particleGS->GetBufferPointer(), particleGS->GetBufferSize() };
	renderPSODesc.PS = { particlePS->GetBufferPointer(), particlePS->GetBufferSize() };
	renderPSODesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
	renderPSODesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	renderPSODesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	renderPSODesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	renderPSODesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	renderPSODesc.SampleMask = UINT_MAX;
	renderPSODesc.NumRenderTargets = 3;
	renderPSODesc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	renderPSODesc.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	renderPSODesc.RTVFormats[2] = DXGI_FORMAT_R8G8B8A8_UNORM;
	renderPSODesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	renderPSODesc.SampleDesc.Count = 1;
	return SUCCEEDED(device->CreateGraphicsPipelineState(&renderPSODesc, IID_PPV_ARGS(&particleRenderPSO)));
}
bool RenderingSystem::CreateShadowResources(ID3D12Device* device)
{
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = SHADOW_MAP_SIZE;
	desc.Height = SHADOW_MAP_SIZE;
	desc.DepthOrArraySize = CASCADE_COUNT;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32_TYPELESS;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_HEAP_PROPERTIES heapProps = {};
	heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_CLEAR_VALUE clearValue = {};
	clearValue.Format = DXGI_FORMAT_D32_FLOAT;
	clearValue.DepthStencil.Depth = 1.0f;
	if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearValue, IID_PPV_ARGS(&shadowMap))))
		return false;
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
	heapDesc.NumDescriptors = CASCADE_COUNT;
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&shadowDSVHeap))))
		return false;
	UINT descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	for (UINT cascade = 0; cascade < CASCADE_COUNT; ++cascade)
	{
		D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
		dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
		dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
		dsvDesc.Texture2DArray.ArraySize = 1;
		dsvDesc.Texture2DArray.FirstArraySlice = cascade;
		CD3DX12_CPU_DESCRIPTOR_HANDLE handle(shadowDSVHeap->GetCPUDescriptorHandleForHeapStart(), cascade, descriptorSize);
		device->CreateDepthStencilView(shadowMap.Get(), &dsvDesc, handle);
	}
	shadowMapInDepthWriteState = true;
	return true;
}
bool RenderingSystem::CreateShadowPass(ID3D12Device* device)
{
	CD3DX12_ROOT_PARAMETER parameter;
	parameter.InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_VERTEX);
	CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(1, &parameter, 0, nullptr,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
	ComPtr<ID3DBlob> serialized;
	ComPtr<ID3DBlob> errors;
	if (FAILED(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), errors.GetAddressOf())))
		return false;
	if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(&shadowRootSignature))))
		return false;
	D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TANGENT", 1, DXGI_FORMAT_R32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
	psoDesc.pRootSignature = shadowRootSignature.Get();
	psoDesc.VS = { shadowVS->GetBufferPointer(), shadowVS->GetBufferSize() };
	psoDesc.InputLayout = { inputLayout, _countof(inputLayout) };
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	psoDesc.RasterizerState.DepthBias = 1000;
	psoDesc.RasterizerState.SlopeScaledDepthBias = 1.5f;
	psoDesc.RasterizerState.DepthBiasClamp = 0.01f;
	psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.NumRenderTargets = 0;
	psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	psoDesc.SampleDesc.Count = 1;
	if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&shadowPSO))))
		return false;

	D3D12_INPUT_ELEMENT_DESC terrainLayout = {
		"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
		D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0
	};
	psoDesc.InputLayout = { &terrainLayout, 1 };
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	return SUCCEEDED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&terrainShadowPSO)));
}
void RenderingSystem::UpdateCascades(const DirectX::XMMATRIX& view, const DirectX::XMMATRIX& projection,
	float cameraNear, float cameraFar, float shadowDistance, const DirectX::XMFLOAT3& lightDirection)
{
	using namespace DirectX;
	const float lambda = 0.75f;
	for (UINT i = 0; i < CASCADE_COUNT; ++i)
	{
		float p = float(i + 1) / float(CASCADE_COUNT);
		float logarithmic = cameraNear * powf(shadowDistance / cameraNear, p);
		float uniform = cameraNear + (shadowDistance - cameraNear) * p;
		cascadeSplits[i] = lambda * logarithmic + (1.0f - lambda) * uniform;
	}
	XMVECTOR determinant;
	XMMATRIX inverseViewProjection = XMMatrixInverse(&determinant, XMMatrixMultiply(view, projection));
	XMMATRIX inverseView = XMMatrixInverse(&determinant, view);
	XMVECTOR cameraDirection = XMVector3Normalize(
		XMVector3TransformNormal(XMVectorSet(0, 0, 1, 0), inverseView));
	XMFLOAT3 storedCameraDirection;
	XMStoreFloat3(&storedCameraDirection, cameraDirection);
	cameraForward[0] = storedCameraDirection.x;
	cameraForward[1] = storedCameraDirection.y;
	cameraForward[2] = storedCameraDirection.z;
	XMVECTOR nearCorners[4];
	XMVECTOR farCorners[4];
	const float xy[4][2] = { {-1,-1}, {-1,1}, {1,1}, {1,-1} };
	for (UINT i = 0; i < 4; ++i)
	{
		nearCorners[i] = XMVector3TransformCoord(XMVectorSet(xy[i][0], xy[i][1], 0.0f, 1.0f), inverseViewProjection);
		farCorners[i] = XMVector3TransformCoord(XMVectorSet(xy[i][0], xy[i][1], 1.0f, 1.0f), inverseViewProjection);
	}
	XMVECTOR lightDir = XMVector3Normalize(XMLoadFloat3(&lightDirection));
	float previousSplit = cameraNear;
	for (UINT cascade = 0; cascade < CASCADE_COUNT; ++cascade)
	{
		float nearRatio = (previousSplit - cameraNear) / (cameraFar - cameraNear);
		float farRatio = (cascadeSplits[cascade] - cameraNear) / (cameraFar - cameraNear);
		XMVECTOR corners[8];
		XMVECTOR center = XMVectorZero();
		for (UINT i = 0; i < 4; ++i)
		{
			XMVECTOR ray = XMVectorSubtract(farCorners[i], nearCorners[i]);
			corners[i] = XMVectorMultiplyAdd(ray, XMVectorReplicate(nearRatio), nearCorners[i]);
			corners[i + 4] = XMVectorMultiplyAdd(ray, XMVectorReplicate(farRatio), nearCorners[i]);
			center = XMVectorAdd(center, XMVectorAdd(corners[i], corners[i + 4]));
		}
		center = XMVectorScale(center, 1.0f / 8.0f);
		float radius = 0.0f;
		for (XMVECTOR corner : corners)
			radius = (std::max)(radius, XMVectorGetX(XMVector3Length(XMVectorSubtract(corner, center))));
		radius = ceilf(radius * 16.0f) / 16.0f;
		if (!cascadeRadiiInitialized)
			stableCascadeRadii[cascade] = radius;
		else
			radius = stableCascadeRadii[cascade];
		XMVECTOR up = fabsf(XMVectorGetY(lightDir)) > 0.95f ? XMVectorSet(0, 0, 1, 0) : XMVectorSet(0, 1, 0, 0);
		XMVECTOR lightRight = XMVector3Normalize(XMVector3Cross(up, lightDir));
		XMVECTOR lightUp = XMVector3Normalize(XMVector3Cross(lightDir, lightRight));
		float texelSize = (radius * 2.0f) / float(SHADOW_MAP_SIZE);
		float centerX = XMVectorGetX(XMVector3Dot(center, lightRight));
		float centerY = XMVectorGetX(XMVector3Dot(center, lightUp));
		float snappedX = floorf(centerX / texelSize + 0.5f) * texelSize;
		float snappedY = floorf(centerY / texelSize + 0.5f) * texelSize;
		center = XMVectorAdd(center, XMVectorScale(lightRight, snappedX - centerX));
		center = XMVectorAdd(center, XMVectorScale(lightUp, snappedY - centerY));
		XMMATRIX lightView = XMMatrixLookAtLH(
			XMVectorSubtract(center, XMVectorScale(lightDir, radius * 2.0f)), center, up);
		XMMATRIX lightProjection = XMMatrixOrthographicOffCenterLH(
			-radius, radius, -radius, radius, 0.0f, radius * 4.0f);
		XMStoreFloat4x4(&cascadeViewProj[cascade], XMMatrixMultiply(lightView, lightProjection));
		previousSplit = cascadeSplits[cascade];
	}
	cascadeRadiiInitialized = true;
}
void RenderingSystem::BeginShadowPass(ID3D12GraphicsCommandList* commandList)
{
	if (!shadowMapInDepthWriteState)
	{
		auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(shadowMap.Get(),
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
		commandList->ResourceBarrier(1, &barrier);
		shadowMapInDepthWriteState = true;
	}
	commandList->SetGraphicsRootSignature(shadowRootSignature.Get());
	commandList->SetPipelineState(shadowPSO.Get());
	D3D12_VIEWPORT viewport = { 0.0f, 0.0f, float(SHADOW_MAP_SIZE), float(SHADOW_MAP_SIZE), 0.0f, 1.0f };
	D3D12_RECT rect = { 0, 0, LONG(SHADOW_MAP_SIZE), LONG(SHADOW_MAP_SIZE) };
	commandList->RSSetViewports(1, &viewport);
	commandList->RSSetScissorRects(1, &rect);
}
void RenderingSystem::SetShadowCascade(ID3D12GraphicsCommandList* commandList, UINT cascadeIndex)
{
	ID3D12Device* device = nullptr;
	shadowDSVHeap->GetDevice(IID_PPV_ARGS(&device));
	UINT size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	device->Release();
	CD3DX12_CPU_DESCRIPTOR_HANDLE dsv(shadowDSVHeap->GetCPUDescriptorHandleForHeapStart(), cascadeIndex, size);
	commandList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
	commandList->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
}
void RenderingSystem::EndShadowPass(ID3D12GraphicsCommandList* commandList)
{
	if (!shadowMapInDepthWriteState)
		return;
	auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(shadowMap.Get(),
		D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	commandList->ResourceBarrier(1, &barrier);
	shadowMapInDepthWriteState = false;
}
void RenderingSystem::UpdateParticles(ID3D12GraphicsCommandList* commandList, float deltaTime, float totalTime)
{
	struct UpdateConstants
	{
		float emitterPosition[3]; float deltaTime;
		float gravity[3]; float totalTime;
	};
	UpdateConstants constants = {};
	constants.emitterPosition[0] = 0.0f;
	constants.emitterPosition[1] = 0.25f;
	constants.emitterPosition[2] = 0.0f;
	constants.deltaTime = deltaTime;
	constants.gravity[1] = -3.2f;
	constants.totalTime = totalTime;
	memcpy(particleComputeMapped, &constants, sizeof(constants));

	UINT inputIndex = currentParticleBuffer;
	UINT outputIndex = 1 - inputIndex;
	if (particleBufferIsSRV[inputIndex])
	{
		auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(particleBuffers[inputIndex].Get(),
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		commandList->ResourceBarrier(1, &barrier);
		particleBufferIsSRV[inputIndex] = false;
	}
	auto counterToCopy = CD3DX12_RESOURCE_BARRIER::Transition(particleCounters[outputIndex].Get(),
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
	commandList->ResourceBarrier(1, &counterToCopy);
	commandList->CopyBufferRegion(particleCounters[outputIndex].Get(), 0, particleZeroUpload.Get(), 0, sizeof(UINT));
	auto counterToUAV = CD3DX12_RESOURCE_BARRIER::Transition(particleCounters[outputIndex].Get(),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	commandList->ResourceBarrier(1, &counterToUAV);

	commandList->SetComputeRootSignature(particleComputeRootSignature.Get());
	commandList->SetPipelineState(particleComputePSO.Get());
	ID3D12DescriptorHeap* heaps[] = { particleDescriptorHeap.Get() };
	commandList->SetDescriptorHeaps(1, heaps);
	CD3DX12_GPU_DESCRIPTOR_HANDLE inputHandle(particleDescriptorHeap->GetGPUDescriptorHandleForHeapStart(), inputIndex, particleDescriptorSize);
	CD3DX12_GPU_DESCRIPTOR_HANDLE outputHandle(particleDescriptorHeap->GetGPUDescriptorHandleForHeapStart(), outputIndex, particleDescriptorSize);
	commandList->SetComputeRootDescriptorTable(0, inputHandle);
	commandList->SetComputeRootDescriptorTable(1, outputHandle);
	commandList->SetComputeRootConstantBufferView(2, particleComputeCB->GetGPUVirtualAddress());
	commandList->Dispatch(PARTICLE_COUNT / 256, 1, 1);
	auto uavBarrier = CD3DX12_RESOURCE_BARRIER::UAV(particleBuffers[outputIndex].Get());
	commandList->ResourceBarrier(1, &uavBarrier);
	auto toSRV = CD3DX12_RESOURCE_BARRIER::Transition(particleBuffers[outputIndex].Get(),
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	commandList->ResourceBarrier(1, &toSRV);
	particleBufferIsSRV[outputIndex] = true;
	currentParticleBuffer = outputIndex;
}
void RenderingSystem::RenderParticles(ID3D12GraphicsCommandList* commandList,
	const DirectX::XMMATRIX& viewProjection, const DirectX::XMFLOAT3& cameraRight,
	const DirectX::XMFLOAT3& cameraUp)
{
	struct RenderConstants
	{
		float viewProjection[16];
		float cameraRight[3]; float padding0;
		float cameraUp[3]; float padding1;
	};
	RenderConstants constants = {};
	DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(constants.viewProjection),
		DirectX::XMMatrixTranspose(viewProjection));
	constants.cameraRight[0] = cameraRight.x;
	constants.cameraRight[1] = cameraRight.y;
	constants.cameraRight[2] = cameraRight.z;
	constants.cameraUp[0] = cameraUp.x;
	constants.cameraUp[1] = cameraUp.y;
	constants.cameraUp[2] = cameraUp.z;
	memcpy(particleRenderMapped, &constants, sizeof(constants));

	commandList->SetGraphicsRootSignature(particleRenderRootSignature.Get());
	commandList->SetPipelineState(particleRenderPSO.Get());
	ID3D12DescriptorHeap* heaps[] = { particleDescriptorHeap.Get() };
	commandList->SetDescriptorHeaps(1, heaps);
	CD3DX12_GPU_DESCRIPTOR_HANDLE srvHandle(particleDescriptorHeap->GetGPUDescriptorHandleForHeapStart(),
		2 + currentParticleBuffer, particleDescriptorSize);
	commandList->SetGraphicsRootDescriptorTable(0, srvHandle);
	commandList->SetGraphicsRootConstantBufferView(1, particleRenderCB->GetGPUVirtualAddress());
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
	commandList->IASetVertexBuffers(0, 0, nullptr);
	commandList->IASetIndexBuffer(nullptr);
	commandList->DrawInstanced(PARTICLE_COUNT, 1, 0, 0);
}
void RenderingSystem::BeginGeometryPass(ID3D12GraphicsCommandList* commandList)
{
	gBuffer.TransitionToRenderTarget(commandList);
	gBuffer.ClearRenderTargets(commandList);
	D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[3] = {
		gBuffer.GetPositionRTV(),
		gBuffer.GetNormalRTV(),
		gBuffer.GetAlbedoRTV()
	};
	D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = gBuffer.GetDSV();
	commandList->OMSetRenderTargets(3, rtvHandles, FALSE, &dsvHandle);
}
void RenderingSystem::EndGeometryPass(ID3D12GraphicsCommandList* commandList)
{
	gBuffer.TransitionToShaderResource(commandList);
}
void RenderingSystem::RenderLightingPass(ID3D12GraphicsCommandList* commandList,
	const DirectX::XMMATRIX& viewProjection, const DirectX::XMFLOAT3& cameraPos,
	D3D12_GPU_VIRTUAL_ADDRESS shadowScene)
{
	if (!hdrColorIsRenderTarget)
	{
		auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(hdrColorBuffer.Get(),
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
			D3D12_RESOURCE_STATE_RENDER_TARGET);
		commandList->ResourceBarrier(1, &barrier);
		hdrColorIsRenderTarget = true;
	}
	D3D12_VIEWPORT postViewport = { 0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f };
	D3D12_RECT postScissor = { 0, 0, (LONG)width, (LONG)height };
	commandList->RSSetViewports(1, &postViewport);
	commandList->RSSetScissorRects(1, &postScissor);
	const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	D3D12_CPU_DESCRIPTOR_HANDLE hdrRTV = hdrRTVHeap->GetCPUDescriptorHandleForHeapStart();
	commandList->ClearRenderTargetView(hdrRTV, clearColor, 0, nullptr);
	commandList->OMSetRenderTargets(1, &hdrRTV, FALSE, nullptr);
	struct SkyboxConstants
	{
		float inverseViewProjection[16];
		float cameraPosition[3];
		float padding;
	};
	SkyboxConstants skyboxConstants = {};
	DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(skyboxConstants.inverseViewProjection),
		DirectX::XMMatrixTranspose(DirectX::XMMatrixInverse(nullptr, viewProjection)));
	skyboxConstants.cameraPosition[0] = cameraPos.x;
	skyboxConstants.cameraPosition[1] = cameraPos.y;
	skyboxConstants.cameraPosition[2] = cameraPos.z;
	memcpy(skyboxCBMapped, &skyboxConstants, sizeof(skyboxConstants));
	ID3D12DescriptorHeap* heaps[] = { lightingCBHeap.Get() };
	commandList->SetDescriptorHeaps(1, heaps);
	commandList->SetGraphicsRootSignature(skyboxRootSignature.Get());
	commandList->SetPipelineState(skyboxPSO.Get());
	commandList->SetGraphicsRootConstantBufferView(0, skyboxConstantBuffer->GetGPUVirtualAddress());
	ID3D12Device* device;
	lightingCBHeap->GetDevice(IID_PPV_ARGS(&device));
	UINT descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	device->Release();
	CD3DX12_GPU_DESCRIPTOR_HANDLE environmentHandle(lightingCBHeap->GetGPUDescriptorHandleForHeapStart(), 7,
		descriptorSize);
	commandList->SetGraphicsRootDescriptorTable(1, environmentHandle);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	commandList->IASetVertexBuffers(0, 0, nullptr);
	if (skyboxEnabled && !atmosphere.enabled && !(shadowScene && rtShowMask))
		commandList->DrawInstanced(4, 1, 0, 0);
	if (shadowScene && rtMode != 0 && !lights.empty())
	{
		ID3D12Resource* surfaces[] = {gBuffer.GetPositionBuffer(),
			gBuffer.GetNormalBuffer(), gBuffer.GetAlbedoBuffer()};
		D3D12_RESOURCE_BARRIER barriers[_countof(surfaces)];
		for (UINT i = 0; i < _countof(surfaces); ++i)
			barriers[i] = CD3DX12_RESOURCE_BARRIER::Transition(surfaces[i],
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		commandList->ResourceBarrier(_countof(barriers), barriers);
		const auto& light = lights.front();
		const RTShadowPass::Constants constants = {
			{-light.direction[0], -light.direction[1], -light.direction[2]},
			tanf(rtRadiusDegrees * DirectX::XM_PI / 180.0f), rtBias, rtMode,
			rtHighSamples ? 32u : 4u, rtShowMask ? 1u : 0u
		};
		const auto heapStart = lightingCBHeap->GetGPUDescriptorHandleForHeapStart();
		rtShadowPass.Dispatch(commandList, lightingCBHeap.Get(),
			CD3DX12_GPU_DESCRIPTOR_HANDLE(heapStart, 2, descriptorSize),
			CD3DX12_GPU_DESCRIPTOR_HANDLE(heapStart, 10, descriptorSize), shadowScene, constants);
		for (auto& barrier : barriers)
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		commandList->ResourceBarrier(_countof(barriers), barriers);
	}
	commandList->SetGraphicsRootSignature(lightingRootSignature.Get());
	commandList->SetPipelineState(lightingPSO.Get());
	commandList->SetDescriptorHeaps(1, heaps);
	commandList->SetGraphicsRootDescriptorTable(0, lightingCBHeap->GetGPUDescriptorHandleForHeapStart());
	CD3DX12_GPU_DESCRIPTOR_HANDLE srvHandle(lightingCBHeap->GetGPUDescriptorHandleForHeapStart(), 1,
		descriptorSize);
	commandList->SetGraphicsRootDescriptorTable(1, srvHandle);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	commandList->IASetVertexBuffers(0, 0, nullptr);
	commandList->DrawInstanced(4, 1, 0, 0);
	auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(hdrColorBuffer.Get(),
		D3D12_RESOURCE_STATE_RENDER_TARGET,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	commandList->ResourceBarrier(1, &barrier);
	hdrColorIsRenderTarget = false;
}
void RenderingSystem::RenderPostProcessing(ID3D12GraphicsCommandList* commandList,
	ID3D12Resource* backBuffer, D3D12_CPU_DESCRIPTOR_HANDLE backBufferRTV, float deltaTime,
	const DirectX::XMFLOAT2& mouseUV, const DirectX::XMFLOAT2& previousMouseUV, bool mouseMoved, bool showVisibility)
{
	struct EyeConstants
	{
		UINT imageWidth;
		UINT imageHeight;
		UINT tileCountX;
		UINT tileCount;
		float deltaTime;
		float brightenSpeed;
		float darkenSpeed;
		UINT resetAdaptation;
	};
	EyeConstants eyeConstants = {};
	eyeConstants.imageWidth = width;
	eyeConstants.imageHeight = height;
	eyeConstants.tileCountX = luminanceTileCountX;
	eyeConstants.tileCount = luminanceTileCountX * luminanceTileCountY;
	eyeConstants.deltaTime = deltaTime;
	eyeConstants.brightenSpeed = 0.65f;
	eyeConstants.darkenSpeed = 0.30f;
	eyeConstants.resetAdaptation = resetEyeAdaptation ? 1u : 0u;
	memcpy(eyeAdaptationMapped, &eyeConstants, sizeof(eyeConstants));

	if (adaptedLuminanceIsSRV)
	{
		auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(adaptedLuminance.Get(),
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		commandList->ResourceBarrier(1, &barrier);
		adaptedLuminanceIsSRV = false;
	}
	ID3D12DescriptorHeap* postHeaps[] = { postProcessDescriptorHeap.Get() };
	commandList->SetDescriptorHeaps(1, postHeaps);
	commandList->SetComputeRootSignature(eyeAdaptationRootSignature.Get());
	CD3DX12_GPU_DESCRIPTOR_HANDLE hdrHandle(
		postProcessDescriptorHeap->GetGPUDescriptorHandleForHeapStart(), 0, postProcessDescriptorSize);
	CD3DX12_GPU_DESCRIPTOR_HANDLE tilesUavHandle(
		postProcessDescriptorHeap->GetGPUDescriptorHandleForHeapStart(), 5, postProcessDescriptorSize);
	CD3DX12_GPU_DESCRIPTOR_HANDLE adaptedUavHandle(
		postProcessDescriptorHeap->GetGPUDescriptorHandleForHeapStart(), 6, postProcessDescriptorSize);
	commandList->SetComputeRootDescriptorTable(0, hdrHandle);
	commandList->SetComputeRootDescriptorTable(1, tilesUavHandle);
	commandList->SetComputeRootDescriptorTable(2, adaptedUavHandle);
	commandList->SetComputeRootConstantBufferView(3, eyeAdaptationCB->GetGPUVirtualAddress());
	commandList->SetPipelineState(eyeReducePSO.Get());
	commandList->Dispatch(luminanceTileCountX, luminanceTileCountY, 1);
	auto tileBarrier = CD3DX12_RESOURCE_BARRIER::UAV(luminanceTiles.Get());
	commandList->ResourceBarrier(1, &tileBarrier);
	commandList->SetPipelineState(eyeAdaptPSO.Get());
	commandList->Dispatch(1, 1, 1);
	auto adaptedBarrier = CD3DX12_RESOURCE_BARRIER::UAV(adaptedLuminance.Get());
	commandList->ResourceBarrier(1, &adaptedBarrier);
	auto adaptedToSRV = CD3DX12_RESOURCE_BARRIER::Transition(adaptedLuminance.Get(),
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	commandList->ResourceBarrier(1, &adaptedToSRV);
	adaptedLuminanceIsSRV = true;
	resetEyeAdaptation = false;

	struct MouseTrailConstants
	{
		UINT imageWidth;
		UINT imageHeight;
		float currentMouseUV[2];
		float previousMouseUV[2];
		float deltaTime;
		float decaySpeed;
		float brushRadius;
		UINT resetTrail;
		UINT drawTrail;
	};
	MouseTrailConstants trailConstants = {};
	trailConstants.imageWidth = width;
	trailConstants.imageHeight = height;
	trailConstants.currentMouseUV[0] = mouseUV.x;
	trailConstants.currentMouseUV[1] = mouseUV.y;
	trailConstants.previousMouseUV[0] = previousMouseUV.x;
	trailConstants.previousMouseUV[1] = previousMouseUV.y;
	trailConstants.deltaTime = deltaTime;
	trailConstants.decaySpeed = 2.4f;
	trailConstants.brushRadius = 0.018f;
	trailConstants.resetTrail = resetMouseTrail ? 1u : 0u;
	trailConstants.drawTrail = (mouseTrailEnabled && mouseMoved) ? 1u : 0u;
	memcpy(mouseTrailMapped, &trailConstants, sizeof(trailConstants));

	const UINT trailWriteIndex = 1 - mouseTrailReadIndex;
	auto transitionMouseTrail = [&](UINT index, D3D12_RESOURCE_STATES newState)
	{
		if (mouseTrailStates[index] == newState)
			return;
		auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(mouseTrailBuffers[index].Get(),
			mouseTrailStates[index], newState);
		commandList->ResourceBarrier(1, &barrier);
		mouseTrailStates[index] = newState;
	};
	transitionMouseTrail(mouseTrailReadIndex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	transitionMouseTrail(trailWriteIndex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	CD3DX12_GPU_DESCRIPTOR_HANDLE trailSourceHandle(
		postProcessDescriptorHeap->GetGPUDescriptorHandleForHeapStart(),
		5 + mouseTrailReadIndex, postProcessDescriptorSize);
	CD3DX12_GPU_DESCRIPTOR_HANDLE trailTargetHandle(
		postProcessDescriptorHeap->GetGPUDescriptorHandleForHeapStart(),
		9 + trailWriteIndex, postProcessDescriptorSize);
	commandList->SetComputeRootSignature(mouseTrailRootSignature.Get());
	commandList->SetPipelineState(mouseTrailPSO.Get());
	commandList->SetComputeRootDescriptorTable(0, trailSourceHandle);
	commandList->SetComputeRootDescriptorTable(1, trailTargetHandle);
	commandList->SetComputeRootConstantBufferView(2, mouseTrailCB->GetGPUVirtualAddress());
	commandList->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
	auto trailUavBarrier = CD3DX12_RESOURCE_BARRIER::UAV(mouseTrailBuffers[trailWriteIndex].Get());
	commandList->ResourceBarrier(1, &trailUavBarrier);
	transitionMouseTrail(trailWriteIndex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	mouseTrailReadIndex = trailWriteIndex;
	resetMouseTrail = false;

	struct PostConstants
	{
		float cameraPosition[3];
		float focusDistance;
		float cameraForward[3];
		float focusRange;
		float inverseResolution[2];
		float maxBlurRadius;
		float manualExposure;
		int depthOfFieldEnabled;
		int eyeAdaptationEnabled;
		float exposureKey;
		float gamma;
		int mouseTrailEnabled;
		int showVisibility;
	};
	PostConstants postConstants = {};
	postConstants.cameraPosition[0] = cameraPosition[0];
	postConstants.cameraPosition[1] = cameraPosition[1];
	postConstants.cameraPosition[2] = cameraPosition[2];
	postConstants.focusDistance = focusDistance;
	postConstants.cameraForward[0] = cameraForward[0];
	postConstants.cameraForward[1] = cameraForward[1];
	postConstants.cameraForward[2] = cameraForward[2];
	postConstants.focusRange = focusRange;
	postConstants.inverseResolution[0] = 1.0f / (float)width;
	postConstants.inverseResolution[1] = 1.0f / (float)height;
	postConstants.maxBlurRadius = maxBlurRadius;
	postConstants.manualExposure = manualExposure;
	postConstants.depthOfFieldEnabled = depthOfFieldEnabled ? 1 : 0;
	postConstants.eyeAdaptationEnabled = eyeAdaptationEnabled && !atmosphere.enabled ? 1 : 0;
	postConstants.showVisibility = showVisibility ? 1 : 0;
	postConstants.exposureKey = exposureKey;
	postConstants.gamma = 2.2f;
	postConstants.mouseTrailEnabled = mouseTrailEnabled ? 1 : 0;
	memcpy(postProcessMapped, &postConstants, sizeof(postConstants));

	auto backBufferToRTV = CD3DX12_RESOURCE_BARRIER::Transition(backBuffer,
		D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
	commandList->ResourceBarrier(1, &backBufferToRTV);
	const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	commandList->ClearRenderTargetView(backBufferRTV, clearColor, 0, nullptr);
	commandList->OMSetRenderTargets(1, &backBufferRTV, FALSE, nullptr);
	D3D12_VIEWPORT postViewport = { 0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f };
	D3D12_RECT postScissor = { 0, 0, (LONG)width, (LONG)height };
	commandList->RSSetViewports(1, &postViewport);
	commandList->RSSetScissorRects(1, &postScissor);
	commandList->SetGraphicsRootSignature(postProcessRootSignature.Get());
	commandList->SetPipelineState(postProcessPSO.Get());
	commandList->SetDescriptorHeaps(1, postHeaps);
	commandList->SetGraphicsRootDescriptorTable(0,
		postProcessDescriptorHeap->GetGPUDescriptorHandleForHeapStart());
	CD3DX12_GPU_DESCRIPTOR_HANDLE finalTrailHandle(
		postProcessDescriptorHeap->GetGPUDescriptorHandleForHeapStart(),
		5 + mouseTrailReadIndex, postProcessDescriptorSize);
	commandList->SetGraphicsRootDescriptorTable(1, finalTrailHandle);
	commandList->SetGraphicsRootConstantBufferView(2, postProcessCB->GetGPUVirtualAddress());
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	commandList->IASetVertexBuffers(0, 0, nullptr);
	commandList->DrawInstanced(4, 1, 0, 0);
	auto backBufferToPresent = CD3DX12_RESOURCE_BARRIER::Transition(backBuffer,
		D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
	commandList->ResourceBarrier(1, &backBufferToPresent);
}
void RenderingSystem::AddLight(const Light& light)
{
	lights.push_back(light);
}
void RenderingSystem::ClearLights()
{
	lights.clear();
}
void RenderingSystem::SetSunDirection(const DirectX::XMFLOAT3& towardSun)
{
	atmosphere.sunDirection = towardSun;
	if (!lights.empty() && lights.front().type == (float)LightType::Directional)
	{
		lights.front().direction[0] = -towardSun.x;
		lights.front().direction[1] = -towardSun.y;
		lights.front().direction[2] = -towardSun.z;
	}
}
void RenderingSystem::UpdateLights(const DirectX::XMMATRIX& viewProjection, bool useRT)
{
	if (!lights.empty())
	{
		memcpy(lightBufferMapped, lights.data(), sizeof(Light) * lights.size());
	}
	LightingConstants constants = {};
	constants.cameraPosition[0] = cameraPosition[0];
	constants.cameraPosition[1] = cameraPosition[1];
	constants.cameraPosition[2] = cameraPosition[2];
	constants.debugMode = debugMode;
	constants.numLights = (int)lights.size();
	constants.shadowsEnabled = shadowsEnabled ? 1 : 0;
	constants.pcfEnabled = pcfEnabled ? 1 : 0;
	constants.shadowMapSize = (float)SHADOW_MAP_SIZE;
	for (UINT cascade = 0; cascade < CASCADE_COUNT; ++cascade)
	{
		constants.cascadeSplits[cascade] = cascadeSplits[cascade];
		DirectX::XMMATRIX matrix = DirectX::XMLoadFloat4x4(&cascadeViewProj[cascade]);
		DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(constants.cascadeViewProj[cascade]),
			DirectX::XMMatrixTranspose(matrix));
	}
	constants.cameraForward[0] = cameraForward[0];
	constants.cameraForward[1] = cameraForward[1];
	constants.cameraForward[2] = cameraForward[2];
	constants.padding2 = 0.0f;
	constants.testLightPosition[0] = 0.0f;
	constants.testLightPosition[1] = 4.0f;
	constants.testLightPosition[2] = 0.0f;
	constants.testLightEnabled = eyeAdaptationTestEnabled ? 1.0f : 0.0f;
	constants.testLightColor[0] = 1.0f;
	constants.testLightColor[1] = 0.58f;
	constants.testLightColor[2] = 0.18f;
	constants.testLightIntensity = 45.0f;
	constants.testLightRange = 30.0f;
	constants.testLightPadding[0] = 0.0f;
	constants.testLightPadding[1] = 0.0f;
	constants.testLightPadding[2] = 0.0f;
	DirectX::XMStoreFloat4x4(&constants.inverseViewProjection,
		DirectX::XMMatrixTranspose(DirectX::XMMatrixInverse(nullptr, viewProjection)));
	constants.atmosphereSunDirection = atmosphere.sunDirection;
	constants.atmosphereEnabled = atmosphere.enabled ? 1 : 0;
	constants.rayleighScale = atmosphere.rayleigh;
	constants.mieScale = atmosphere.mie;
	constants.aerialPerspectiveEnabled = atmosphere.aerialPerspective ? 1 : 0;
	constants.rtMode = rtMode;
	constants.rtShowMask = rtShowMask ? 1u : 0u;
	constants.rtActive = useRT ? 1u : 0u;
	memcpy(lightingCBMapped, &constants, sizeof(LightingConstants));
}
void RenderingSystem::SetCameraPosition(float x, float y, float z)
{
	cameraPosition[0] = x;
	cameraPosition[1] = y;
	cameraPosition[2] = z;
}
void RenderingSystem::ToggleEyeAdaptationTest()
{
	eyeAdaptationTestEnabled = !eyeAdaptationTestEnabled;
	if (eyeAdaptationTestEnabled)
		eyeAdaptationEnabled = true;
}
void RenderingSystem::ToggleMouseTrail()
{
	mouseTrailEnabled = !mouseTrailEnabled;
	if (!mouseTrailEnabled)
		resetMouseTrail = true;
}
void RenderingSystem::UpdateRTShadowViews(ID3D12Device* device)
{
	const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	CD3DX12_CPU_DESCRIPTOR_HANDLE srv(lightingCBHeap->GetCPUDescriptorHandleForHeapStart(), 9, stride);
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Format = DXGI_FORMAT_R32_FLOAT;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D.MipLevels = 1;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	device->CreateShaderResourceView(rtShadowPass.Visibility(), &view, srv);
	D3D12_UNORDERED_ACCESS_VIEW_DESC target = {};
	target.Format = DXGI_FORMAT_R32_FLOAT;
	target.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	srv.Offset(1, stride);
	device->CreateUnorderedAccessView(rtShadowPass.Visibility(), nullptr, &target, srv);
}
bool RenderingSystem::Resize(ID3D12Device* device, UINT width, UINT height)
{
	this->width = width;
	this->height = height;
	if (!gBuffer.Resize(device, width, height) || !CreatePostProcessTargets(device, width, height))
		return false;



	const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	CD3DX12_CPU_DESCRIPTOR_HANDLE handle(lightingCBHeap->GetCPUDescriptorHandleForHeapStart(), 2, stride);
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Texture2D.MipLevels = 1;
	srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	device->CreateShaderResourceView(gBuffer.GetPositionBuffer(), &srv, handle);
	handle.ptr += stride;
	device->CreateShaderResourceView(gBuffer.GetNormalBuffer(), &srv, handle);
	handle.ptr += stride;
	srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	device->CreateShaderResourceView(gBuffer.GetAlbedoBuffer(), &srv, handle);
	rtShadowPass.Resize(device, width, height);
	UpdateRTShadowViews(device);
	return true;
}
bool RenderingSystem::InitializeScene(ID3D12Device* device, UINT cubeCount, UINT sphereCount, bool terrainDemo)
{
	using namespace DirectX;
	Scene::Aabb spawnRegion;
	spawnRegion.min = XMFLOAT3{-15.0f, 0.0f, -15.0f};
	spawnRegion.max = XMFLOAT3{15.0f, 10.0f, 15.0f};
	Scene::ScatterCubesAndSpheres(sceneObjects, cubeCount, sphereCount, spawnRegion, 42);
	Scene::ProceduralMesh centerCubeMesh;
	Scene::BuildUnitCube(centerCubeMesh);
	Scene::SceneObject centerCube;
	centerCube.kind = Scene::PrimitiveKind::Cube;
	centerCube.position = DirectX::XMFLOAT3(0.0f, 0.75f, 0.0f);
	centerCube.uniformScale = 1.5f;
	centerCube.color = DirectX::XMFLOAT4(0.95f, 0.35f, 0.12f, 1.0f);
	centerCube.localBounds = centerCubeMesh.localBounds;
	DirectX::XMMATRIX centerWorld = DirectX::XMMatrixScaling(1.5f, 1.5f, 1.5f) *
		DirectX::XMMatrixTranslation(0.0f, 0.75f, 0.0f);
	centerCube.worldBounds = Scene::TransformAabb(centerCube.localBounds, centerWorld);
	sceneObjects.push_back(centerCube);
	if (terrainDemo)
	{

		Scene::SceneObject shadowCube = centerCube;
		shadowCube.position = XMFLOAT3(0.0f, 250.0f, -650.0f);
		shadowCube.uniformScale = 80.0f;
		XMMATRIX world = XMMatrixScaling(80.0f, 80.0f, 80.0f) *
			XMMatrixTranslation(0.0f, 250.0f, -650.0f);
		shadowCube.worldBounds = Scene::TransformAabb(shadowCube.localBounds, world);
		sceneObjects.push_back(shadowCube);
	}
	Scene::ProceduralMesh testSourceMesh;
	Scene::BuildUvSphere(testSourceMesh, 12, 18, 0.5f);
	Scene::SceneObject testSource;
	testSource.kind = Scene::PrimitiveKind::Sphere;
	testSource.position = DirectX::XMFLOAT3(0.0f, 4.0f, 0.0f);
	testSource.uniformScale = 1.6f;

	testSource.color = DirectX::XMFLOAT4(1.0f, 0.58f, 0.18f, 2.0f);
	testSource.localBounds = testSourceMesh.localBounds;
	DirectX::XMMATRIX testSourceWorld = DirectX::XMMatrixScaling(1.6f, 1.6f, 1.6f) *
		DirectX::XMMatrixTranslation(0.0f, 4.0f, 0.0f);
	testSource.worldBounds = Scene::TransformAabb(testSource.localBounds, testSourceWorld);
	sceneObjects.push_back(testSource);
	Scene::ProceduralMesh cubeMesh, sphereMesh;
	Scene::BuildUnitCube(cubeMesh);
	Scene::BuildUvSphere(sphereMesh, 12, 18, 0.5f);
	D3D12_HEAP_PROPERTIES uploadHeap = {};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC bufferDesc = {};
	bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufferDesc.Height = 1;
	bufferDesc.DepthOrArraySize = 1;
	bufferDesc.MipLevels = 1;
	bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferDesc.SampleDesc.Count = 1;
	bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	UINT cubeVBSize = (UINT)(cubeMesh.vertices.size() * sizeof(Obj::MeshVertex));
	UINT cubeIBSize = (UINT)(cubeMesh.indices.size() * sizeof(uint32_t));
	UINT sphereVBSize = (UINT)(sphereMesh.vertices.size() * sizeof(Obj::MeshVertex));
	UINT sphereIBSize = (UINT)(sphereMesh.indices.size() * sizeof(uint32_t));
	cubeIndexCount = (UINT)cubeMesh.indices.size();
	sphereIndexCount = (UINT)sphereMesh.indices.size();
	bufferDesc.Width = cubeVBSize;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cubeVB))))
		return false;
	bufferDesc.Width = cubeIBSize;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cubeIB))))
		return false;
	bufferDesc.Width = sphereVBSize;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&sphereVB))))
		return false;
	bufferDesc.Width = sphereIBSize;
	if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&sphereIB))))
		return false;
	UINT8* pData;
	D3D12_RANGE readRange = {0, 0};
	cubeVB->Map(0, &readRange, reinterpret_cast<void**>(&pData));
	memcpy(pData, cubeMesh.vertices.data(), cubeVBSize);
	cubeVB->Unmap(0, nullptr);
	cubeIB->Map(0, &readRange, reinterpret_cast<void**>(&pData));
	memcpy(pData, cubeMesh.indices.data(), cubeIBSize);
	cubeIB->Unmap(0, nullptr);
	sphereVB->Map(0, &readRange, reinterpret_cast<void**>(&pData));
	memcpy(pData, sphereMesh.vertices.data(), sphereVBSize);
	sphereVB->Unmap(0, nullptr);
	sphereIB->Map(0, &readRange, reinterpret_cast<void**>(&pData));
	memcpy(pData, sphereMesh.indices.data(), sphereIBSize);
	sphereIB->Unmap(0, nullptr);
	cubeVBView.BufferLocation = cubeVB->GetGPUVirtualAddress();
	cubeVBView.StrideInBytes = sizeof(Obj::MeshVertex);
	cubeVBView.SizeInBytes = cubeVBSize;
	cubeIBView.BufferLocation = cubeIB->GetGPUVirtualAddress();
	cubeIBView.Format = DXGI_FORMAT_R32_UINT;
	cubeIBView.SizeInBytes = cubeIBSize;
	sphereVBView.BufferLocation = sphereVB->GetGPUVirtualAddress();
	sphereVBView.StrideInBytes = sizeof(Obj::MeshVertex);
	sphereVBView.SizeInBytes = sphereVBSize;
	sphereIBView.BufferLocation = sphereIB->GetGPUVirtualAddress();
	sphereIBView.Format = DXGI_FORMAT_R32_UINT;
	sphereIBView.SizeInBytes = sphereIBSize;
	BuildOctree();
	return true;
}
void RenderingSystem::BuildOctree()
{
	if (sceneObjects.empty())
		return;
	Scene::Aabb sceneBounds;
	sceneBounds.min = DirectX::XMFLOAT3{FLT_MAX, FLT_MAX, FLT_MAX};
	sceneBounds.max = DirectX::XMFLOAT3{-FLT_MAX, -FLT_MAX, -FLT_MAX};
	for (const auto& obj : sceneObjects)
	{
		sceneBounds.Merge(obj.worldBounds);
	}
	octree.Build(sceneObjects, sceneBounds);
}
void RenderingSystem::UpdateFrustum(const DirectX::XMMATRIX& view, const DirectX::XMMATRIX& projection)
{
	frustum.FromViewAndProjection(view, projection);
}
void RenderingSystem::CollectVisibleObjects(const DirectX::XMFLOAT3& cameraPos)
{
	Scene::CollectVisibleObjects(
		sceneObjects,
		frustum,
		useFrustumCulling,
		useOctree,
		octree,
		cameraPos,
		1000.0f,
		false,
		visibleIndices
	);
}

bool RenderingSystem::CreateBillboardPass(ID3D12Device* device)
{
	CD3DX12_DESCRIPTOR_RANGE cbvRange(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0);
	CD3DX12_DESCRIPTOR_RANGE srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);

	CD3DX12_ROOT_PARAMETER rootParameters[2];
	rootParameters[0].InitAsDescriptorTable(1, &cbvRange, D3D12_SHADER_VISIBILITY_ALL);
	rootParameters[1].InitAsDescriptorTable(1, &srvRange, D3D12_SHADER_VISIBILITY_PIXEL);

	D3D12_STATIC_SAMPLER_DESC sampler = {};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MipLODBias = 0;
	sampler.MaxAnisotropy = 0;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	sampler.MinLOD = 0.0f;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderRegister = 0;
	sampler.RegisterSpace = 0;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

	CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, rootParameters, 1, &sampler,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

	ComPtr<ID3DBlob> serializedRootSig;
	ComPtr<ID3DBlob> errorBlob;

	if (FAILED(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		serializedRootSig.GetAddressOf(), errorBlob.GetAddressOf())))
		return false;

	if (FAILED(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
		serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&billboardRootSignature))))
		return false;

	D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
	};

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
	psoDesc.pRootSignature = billboardRootSignature.Get();
	psoDesc.VS.pShaderBytecode = billboardVS->GetBufferPointer();
	psoDesc.VS.BytecodeLength = billboardVS->GetBufferSize();
	psoDesc.PS.pShaderBytecode = billboardPS->GetBufferPointer();
	psoDesc.PS.BytecodeLength = billboardPS->GetBufferSize();
	psoDesc.InputLayout.pInputElementDescs = inputLayout;
	psoDesc.InputLayout.NumElements = _countof(inputLayout);
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

	psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;

	psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	psoDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
	psoDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
	psoDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
	psoDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
	psoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
	psoDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
	psoDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

	psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	psoDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	psoDesc.SampleMask = UINT_MAX;

	psoDesc.NumRenderTargets = 3;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	psoDesc.RTVFormats[2] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	psoDesc.SampleDesc.Count = 1;

	if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&billboardPSO))))
		return false;

	return true;
}
