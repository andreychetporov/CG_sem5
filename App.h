#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl.h>
#include <d3dcompiler.h>
#include <vector>
#include <map>
#include <string>
#include "d3dx12.h"
#include "Math.h"
#include "RenderingSystem.h"
#include "Terrain.h"
#include "TemporalAA.h"
#include "MeshPipeline.h"
#include "RayTracedShadows.h"
#include "OBJLoader.h"
using Microsoft::WRL::ComPtr;
struct Vertex
{
	float position[3];
	float color[4];
	float normal[3];
	float texCoord[2];
};
struct ObjectConstants
{
	float worldViewProj[16];
	float world[16];
	float lightDir[4];
	float lightColor[4];
	float ambientColor[4];
	float uvScale[2];
	float uvOffset[2];
	float cameraPosition[3];
	float tessellationFactor;
	float minTessDistance;
	float maxTessDistance;
	float minTessFactor;
	float maxTessFactor;
};
struct SimpleObjectConstants
{
	float worldViewProj[16];
	float world[16];
	float color[4];
	float objectId;
};
class App
{
public:
	App();
	bool Initialize(HINSTANCE hInstance, int nCmdShow);
	int Run();
	void OnKeyDown(WPARAM key);
	void OnKeyUp(WPARAM key);
	void OnMouseMove(int x, int y);
	void OnMouseDown(int x, int y);
	void OnMouseUp();
	void OnFocusLost();
	void OnResize(UINT width, UINT height);
private:
	bool InitWindow(HINSTANCE hInstance, int nCmdShow);
	bool InitD3D();
	bool CreateSwapChain();
	void FlushCommandQueue();
	bool CreateDescriptors();
	bool CreateRTV();
	bool CreateDepthBuffer();
	bool CreateRootSignature();
	ComPtr<ID3DBlob> CompileShader(const wchar_t* filename, const char* entryPoint, const char* target);
	bool CompileShaders();
	bool CreatePSO();
	bool CreateVertexBuffer();
	bool CreateIndexBuffer();
	bool CreateConstantBuffer();
	bool LoadTextures(const std::map<std::string, Material>& materials);
	bool LoadBillboardTexture();
	bool LoadModel(const char* filename);
	void ApplyRenderConfig();
	void Update();
	bool Render();
	bool InitializeRayTracingScene();
	RayTracedShadows rayTracedShadows;
	bool rtInitializationAttempted = false;
	MeshPipeline meshPipeline;
	bool meshLab = false;
	bool useMeshShaders = true;
	bool colorMeshlets = false;
	bool singleMeshlet = false;
	bool selectMeshletInView = false;
	bool moveMeshDemo = false;
	UINT selectedMeshlet = 0;
	float rtCubeHeightOffset = 0.0f;
	void UpdateCamera(float deltaTime);
	void UpdateAtmosphere(float deltaTime);
	bool ResizeFrame(UINT width, UINT height);
	DirectX::XMFLOAT3 shadowLightDirection;
	float sunAzimuth = 0.28f, sunElevation = 0.32f;
	float atmospherePollutionTarget = 0.0f;
	float atmospherePollution = 0.0f;
	float atmosphereMieMultiplier = 1.0f;
private:
	HWND _hwnd;
	int _width;
	int _height;
	static const wchar_t* WINDOW_CLASS_NAME;
	static const wchar_t* WINDOW_TITLE;
	static const int FRAME_COUNT = 2;
	const float clearColor[4]{ 0.53f, 0.81f, 0.92f, 1.f };
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12CommandQueue> commandQueue;
	ComPtr<IDXGIFactory4> factory;
	ComPtr<IDXGISwapChain3> swapChain;
	ComPtr<ID3D12CommandAllocator> commandAllocator;
	ComPtr<ID3D12GraphicsCommandList> commandList;
	ComPtr<ID3D12Fence> fence;
	UINT64 fenceValue = 0;
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	UINT sizeRTVHeap = 0;
	ComPtr<ID3D12Resource> swapChainBuffers[FRAME_COUNT];
	ComPtr<ID3D12Resource> depthBuffer;
	ComPtr<ID3D12RootSignature> rootSignature;
	ComPtr<ID3DBlob> vertexShader;
	ComPtr<ID3DBlob> pixelShader;
	ComPtr<ID3D12PipelineState> pipelineState;
	ComPtr<ID3D12Resource> vertexBuffer;
	D3D12_VERTEX_BUFFER_VIEW bufferView;
	UINT vertexCount;
	ComPtr<ID3D12Resource> indexBuffer;
	D3D12_INDEX_BUFFER_VIEW indexBufferView;
	UINT indexCount;
	ComPtr<ID3D12Resource> constantBuffer;
	ComPtr<ID3D12DescriptorHeap> cbvHeap;
	UINT8* cbMappedData = nullptr;
	std::vector<ComPtr<ID3D12Resource>> textures;
	std::vector<ComPtr<ID3D12Resource>> displacementTextures;
	std::vector<ComPtr<ID3D12Resource>> normalTextures;
	std::vector<ComPtr<ID3D12Resource>> textureUploadBuffers;
	ComPtr<ID3D12Resource> billboardTexture;
	ComPtr<ID3D12Resource> billboardTextureUpload;
	ComPtr<ID3D12DescriptorHeap> billboardSrvHeap;
	ComPtr<ID3D12DescriptorHeap> billboardCbvSrvHeap;
	ComPtr<ID3D12Resource> billboardConstantBuffer;
	UINT8* billboardCBMapped = nullptr;
	ComPtr<ID3D12Resource> billboardVertexBuffer;
	UINT billboardVBSize = 0;
	std::vector<Submesh> submeshes;
	UINT modelConstantIndex = 0;
	D3D12_VIEWPORT viewport;
	D3D12_RECT scissorRect;
	RenderingSystem renderingSystem;
	Terrain terrain;
	TemporalAA temporalAA;
	UINT pendingWidth = 0, pendingHeight = 0;
	bool resizePending = false, minimized = false;
	std::wstring lastCaption;
	ULONGLONG lastCaptionUpdate = 0;
	bool animateTAACube = true, alternateTAACamera = false;
	float taaCubeTime = 0.0f;
	Camera camera;
	float time;
	bool keys[256];
	int lastMouseX;
	int lastMouseY;
	int trailPreviousX = 0;
	int trailPreviousY = 0;
	bool trailMouseInitialized = false;
	bool mousePressed;
	float cameraYaw;
	float cameraPitch;
	float animationSpeed = 0.0f;
	float uvOffsetAccumulated = 0.0f;
	bool useTessellation = true;
	float tessellationLevel = 4.0f;
	bool wireframeMode = false;
	bool runtimeHotkeys = false;
};
