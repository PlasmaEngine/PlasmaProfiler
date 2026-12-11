// A plain Direct3D 12 app timed with Plasma Profiler: the two SDK files plus plasma_profiler_d3d12.h, nothing else.
//
// A grid of spinning cubes, drawn in two passes on the direct queue: a shadow map, then the lit scene. Meanwhile an
// async compute pass on the compute queue animates the cubes for the next frame, and the copy queue uploads the
// frame's constants. Each queue is timed by one plasma_profiler_d3d12.h context, so the GPU page shows the passes of all
// three queues and the timeline shows compute overlapping the graphics passes.
//
//   GpuSampleD3D12 [seconds] [--compute-work n] [--shade-work n]
//
// It streams to a viewer on port 8086 (or one of the next nine) and writes GpuSampleD3D12.plprof to the working
// directory. The work options make the compute and the main pass heavier or lighter.

#include <plasma_profiler.h>
#include <plasma_profiler_d3d12.h>

#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <DirectXMath.h>

#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace DirectX;

namespace
{
  constexpr UINT kWidth = 1280;
  constexpr UINT kHeight = 720;
  constexpr UINT kBackBuffers = 3;
  constexpr UINT kFramesInFlight = 2;
  constexpr UINT kShadowSize = 2048;
  constexpr UINT kGridX = 48, kGridY = 16, kGridZ = 48;
  constexpr UINT kInstances = kGridX * kGridY * kGridZ;
  constexpr UINT kStreamBytes = 4u << 20; // uploaded every frame on the copy queue, as a streaming system would
  constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

  struct FrameConstants
  {
    XMFLOAT4X4 viewProj;
    XMFLOAT4X4 lightViewProj;
    XMFLOAT4 lightDir;
    float time;
    UINT gridX, gridY, gridZ;
    UINT computeWork, shadeWork;
    float spacing;
    UINT instanceCount;
  };
  constexpr UINT kConstantsSize = 256;
  static_assert(sizeof(FrameConstants) <= kConstantsSize, "constants must fit their 256 byte slot");

  struct Instance
  {
    float world[16];
    float color[4];
  };

  const char kShaders[] = R"(
cbuffer Frame : register(b0)
{
  row_major float4x4 viewProj;
  row_major float4x4 lightViewProj;
  float4 lightDir;
  float time;
  uint gridX, gridY, gridZ;
  uint computeWork, shadeWork;
  float spacing;
  uint instanceCount;
};

struct Instance
{
  row_major float4x4 world;
  float4 color;
};

// ---- async compute: places and spins every cube for the next frame ----

RWStructuredBuffer<Instance> outInstances : register(u0);

[numthreads(64, 1, 1)]
void CSMain(uint id : SV_DispatchThreadID)
{
  if (id >= instanceCount)
    return;

  uint x = id % gridX;
  uint y = (id / gridX) % gridY;
  uint z = id / (gridX * gridY);
  float3 p = (float3(x, y, z) - float3(gridX - 1, gridY - 1, gridZ - 1) * 0.5) * spacing;
  p.y += sin(time * 1.5 + x * 0.3 + z * 0.2) * 0.8;

  // a little noise field: the work that makes the pass take a visible time next to the graphics queue
  float n = 0;
  float3 q = p * 0.05;
  for (uint i = 0; i < computeWork; ++i)
  {
    q = frac(q * 1.37 + float3(0.11, 0.23, 0.37));
    n += sin(dot(q, float3(12.9898, 78.233, 37.719)) + i);
  }
  n /= max(computeWork, 1u);

  float a = time * (0.6 + 0.4 * frac(id * 0.618)) + id * 0.1;
  float s = sin(a), c = cos(a);
  float s2 = sin(a * 0.7), c2 = cos(a * 0.7);
  float3x3 ry = float3x3(c, 0, -s, 0, 1, 0, s, 0, c);
  float3x3 rx = float3x3(1, 0, 0, 0, c2, s2, 0, -s2, c2);
  float3x3 r = mul(rx, ry) * 0.8;

  Instance inst;
  inst.world = float4x4(float4(r[0], 0), float4(r[1], 0), float4(r[2], 0), float4(p, 1));
  inst.color = float4(0.5 + 0.5 * cos(6.28318 * (float3(0.0, 0.33, 0.67) + x / (float)gridX + n * 0.05)), 1);
  outInstances[id] = inst;
}

// ---- the cube, from the vertex id ----

StructuredBuffer<Instance> instances : register(t0);

static const float3 kFaces[24] = {
  float3(1, -1, -1), float3(1, 1, -1), float3(1, 1, 1), float3(1, -1, 1),
  float3(-1, -1, 1), float3(-1, 1, 1), float3(-1, 1, -1), float3(-1, -1, -1),
  float3(-1, 1, -1), float3(-1, 1, 1), float3(1, 1, 1), float3(1, 1, -1),
  float3(-1, -1, 1), float3(-1, -1, -1), float3(1, -1, -1), float3(1, -1, 1),
  float3(1, -1, 1), float3(1, 1, 1), float3(-1, 1, 1), float3(-1, -1, 1),
  float3(-1, -1, -1), float3(-1, 1, -1), float3(1, 1, -1), float3(1, -1, -1)};
static const float3 kNormals[6] = {float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1)};
static const uint kCorner[6] = {0, 1, 2, 0, 2, 3};

float4 WorldPosition(uint vid, uint iid, out uint face)
{
  face = vid / 6;
  float3 local = kFaces[face * 4 + kCorner[vid % 6]] * 0.5;
  return mul(float4(local, 1), instances[iid].world);
}

float4 VSShadow(uint vid : SV_VertexID, uint iid : SV_InstanceID) : SV_Position
{
  uint face;
  return mul(WorldPosition(vid, iid, face), lightViewProj);
}

struct VSOut
{
  float4 pos : SV_Position;
  float3 normal : NORMAL;
  float4 color : COLOR;
  float4 shadow : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
  uint face;
  float4 world = WorldPosition(vid, iid, face);
  VSOut o;
  o.pos = mul(world, viewProj);
  o.normal = mul(kNormals[face], (float3x3)instances[iid].world);
  o.color = instances[iid].color;
  o.shadow = mul(world, lightViewProj);
  return o;
}

Texture2D<float> shadowMap : register(t1);
SamplerComparisonState shadowSampler : register(s0);

float4 PSMain(VSOut i) : SV_Target
{
  float3 n = normalize(i.normal);
  float ndl = saturate(dot(n, -lightDir.xyz));
  float3 sp = i.shadow.xyz / i.shadow.w;
  float2 uv = sp.xy * float2(0.5, -0.5) + 0.5;
  float lit = 0;
  [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x)
      lit += shadowMap.SampleCmpLevelZero(shadowSampler, uv + float2(x, y) / 2048.0, sp.z - 0.0015);
  lit /= 25.0;

  float3 c = i.color.rgb * (0.18 + 0.82 * ndl * lit);

  // extra shading work, so the pass has a cost worth measuring
  float3 acc = 0;
  for (uint k = 0; k < shadeWork; ++k)
    acc += sin(c * (k + 1) + time) * 0.00002;
  return float4(c + acc, 1);
}
)";

  [[noreturn]] void Fail(const char* what, HRESULT hr)
  {
    std::fprintf(stderr, "GpuSampleD3D12: %s failed (0x%08lX)\n", what, static_cast<unsigned long>(hr));
    std::exit(1);
  }

#define CHECK_HR(call)              \
  do                                \
  {                                 \
    const HRESULT hr_ = (call);     \
    if (FAILED(hr_))                \
      Fail(#call, hr_);             \
  } while (0)

  template <typename T>
  void SafeRelease(T*& p)
  {
    if (p)
    {
      p->Release();
      p = nullptr;
    }
  }

  // ---- CPU memory: the sample's own allocations, reported through the allocator hooks ----

  std::uint32_t g_memShaders = 0;
  std::uint32_t g_memScene = 0;

  void* TrackedAlloc(std::uint32_t category, std::size_t bytes)
  {
    plp_memory_alloc(category, bytes);
    return std::malloc(bytes);
  }

  void TrackedFree(std::uint32_t category, void* block, std::size_t bytes)
  {
    plp_memory_free(category, bytes);
    std::free(block);
  }

  ID3DBlob* Compile(const char* entry, const char* target)
  {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(kShaders, sizeof(kShaders) - 1, "GpuSampleD3D12.hlsl", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr))
    {
      std::fprintf(stderr, "%s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compile failed");
      Fail(entry, hr);
    }
    SafeRelease(errors);
    plp_memory_alloc(g_memShaders, code->GetBufferSize()); // freed when the process exits
    return code;
  }

  // ---- frame pacing: 60 frames per second on the CPU clock, so the GPU never waits for a vertical blank ----

  constexpr std::uint64_t kFrameUs = 16600;

  void SleepUntil(std::uint64_t deadlineUs)
  {
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const std::uint64_t now = plp_time_us();
    if (timer && deadlineUs > now + 1000)
    {
      LARGE_INTEGER due;
      due.QuadPart = -static_cast<LONGLONG>((deadlineUs - 1000 - now) * 10);
      if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(timer, INFINITE);
    }
    while (plp_time_us() < deadlineUs)
    {
    }
  }

  // ---- window ----

  bool g_quit = false;

  LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
  {
    if (msg == WM_CLOSE || msg == WM_DESTROY)
    {
      g_quit = true;
      return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
  }

  HWND CreateSampleWindow()
  {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GpuSampleD3D12";
    RegisterClassExW(&wc);

    RECT r = {0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"GpuSampleD3D12 - Plasma Profiler", WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX), CW_USEDEFAULT, CW_USEDEFAULT,
      r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    return hwnd;
  }

  void PumpMessages()
  {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  // ---- D3D12 helpers ----

  ID3D12Resource* CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, const char* gpuCategory, UINT64& gpuBytes)
  {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = heapType;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* buffer = nullptr;
    CHECK_HR(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer)));
    gpuBytes += device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    (void)gpuCategory;
    return buffer;
  }

  ID3D12Resource* CreateDepth(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT resourceFormat, D3D12_RESOURCE_STATES state, UINT64& gpuBytes)
  {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = resourceFormat;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 1.0f;
    ID3D12Resource* texture = nullptr;
    CHECK_HR(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, &clear, IID_PPV_ARGS(&texture)));
    gpuBytes += device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    return texture;
  }

  D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
  {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
  }

  void WaitForFence(ID3D12Fence* fence, UINT64 value, HANDLE event)
  {
    if (fence->GetCompletedValue() >= value)
      return;
    CHECK_HR(fence->SetEventOnCompletion(value, event));
    WaitForSingleObject(event, INFINITE);
  }

  struct Options
  {
    double seconds = 10.0;
    UINT computeWork = 40000; // about 1.5 ms of async compute on a current desktop GPU
    UINT shadeWork = 1200;    // about 2.5 ms for the main pass
  };

  Options ParseOptions(int argc, char** argv)
  {
    Options o;
    for (int i = 1; i < argc; ++i)
    {
      if (std::strcmp(argv[i], "--compute-work") == 0 && i + 1 < argc)
        o.computeWork = static_cast<UINT>(std::atoi(argv[++i]));
      else if (std::strcmp(argv[i], "--shade-work") == 0 && i + 1 < argc)
        o.shadeWork = static_cast<UINT>(std::atoi(argv[++i]));
      else
        o.seconds = std::atof(argv[i]);
    }
    return o;
  }
} // namespace

int main(int argc, char** argv)
{
  const Options options = ParseOptions(argc, argv);

  plp_config config;
  plp_config_defaults(&config);
  config.app_name = "GpuSampleD3D12";
  config.capture_path = "GpuSampleD3D12.plprof";
  if (plp_init(&config) != 0)
  {
    std::fprintf(stderr, "plp_init failed (are ports %d to %d all in use?)\n", PLP_DEFAULT_PORT, PLP_DEFAULT_PORT + 9);
    return 1;
  }
  plp_stats stats;
  plp_get_stats(&stats);
  std::printf("Rendering for %.1f s; connect a viewer to port %u\n", options.seconds, static_cast<unsigned>(stats.listen_port));
  std::fflush(stdout);

  g_memShaders = plp_memory_category("Shader bytecode", "Renderer");
  g_memScene = plp_memory_category("Instance setup", "Scene");

  // ---- device, queues, swap chain ----

  PLP_SCOPE_BEGIN("Start-up");

  IDXGIFactory4* factory = nullptr;
  CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
  IDXGIAdapter1* adapter = nullptr;
  {
    IDXGIFactory6* factory6 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory6))))
    {
      factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
      factory6->Release();
    }
    if (!adapter)
      CHECK_HR(factory->EnumAdapters1(0, &adapter));
  }
  DXGI_ADAPTER_DESC1 adapterDesc = {};
  adapter->GetDesc1(&adapterDesc);
  std::printf("GPU: %ls\n", adapterDesc.Description);

  ID3D12Device* device = nullptr;
  CHECK_HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  ID3D12CommandQueue* queues[3] = {};
  const D3D12_COMMAND_LIST_TYPE queueTypes[3] = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY};
  for (int q = 0; q < 3; ++q)
  {
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = queueTypes[q];
    CHECK_HR(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queues[q])));
  }
  ID3D12CommandQueue* const graphicsQueue = queues[0];
  ID3D12CommandQueue* const computeQueue = queues[1];
  ID3D12CommandQueue* const copyQueue = queues[2];

  const HWND hwnd = CreateSampleWindow();
  DXGI_SWAP_CHAIN_DESC1 scd = {};
  scd.Width = kWidth;
  scd.Height = kHeight;
  scd.Format = kBackBufferFormat;
  scd.SampleDesc.Count = 1;
  scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  scd.BufferCount = kBackBuffers;
  scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  IDXGISwapChain1* swapChain1 = nullptr;
  CHECK_HR(factory->CreateSwapChainForHwnd(graphicsQueue, hwnd, &scd, nullptr, nullptr, &swapChain1));
  IDXGISwapChain3* swapChain = nullptr;
  CHECK_HR(swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain)));
  swapChain1->Release();
  factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

  // one timing context per queue: this is all the profiler needs from the app
  plp_d3d12* timers[3] = {};
  for (int q = 0; q < 3; ++q)
  {
    plp_d3d12_desc desc;
    plp_d3d12_desc_defaults(&desc);
    desc.device = device;
    desc.queue = queues[q];
    desc.kind = static_cast<plp_gpu_queue>(q);
    timers[q] = plp_d3d12_create(&desc);
    if (!timers[q])
      std::printf("The %s queue cannot write timestamps; its passes are not timed\n", q == 0 ? "graphics" : q == 1 ? "compute" : "copy");
  }

  // ---- descriptors and resources ----

  UINT64 gpuRenderTargets = 0, gpuShadow = 0, gpuInstances = 0, gpuUpload = 0, gpuStream = 0, gpuConstants = 0;

  ID3D12DescriptorHeap* rtvHeap = nullptr;
  ID3D12DescriptorHeap* dsvHeap = nullptr;
  ID3D12DescriptorHeap* srvHeap = nullptr;
  {
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = kBackBuffers;
    CHECK_HR(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hd.NumDescriptors = 2;
    CHECK_HR(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap)));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK_HR(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)));
  }
  const UINT rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const UINT dsvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

  ID3D12Resource* backBuffers[kBackBuffers] = {};
  for (UINT i = 0; i < kBackBuffers; ++i)
  {
    CHECK_HR(swapChain->GetBuffer(i, IID_PPV_ARGS(&backBuffers[i])));
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(i) * rtvStride;
    device->CreateRenderTargetView(backBuffers[i], nullptr, h);
    const D3D12_RESOURCE_DESC desc = backBuffers[i]->GetDesc();
    gpuRenderTargets += device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
  }

  ID3D12Resource* depth = CreateDepth(device, kWidth, kHeight, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_STATE_DEPTH_WRITE, gpuRenderTargets);
  ID3D12Resource* shadowMap = CreateDepth(device, kShadowSize, kShadowSize, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_STATE_DEPTH_WRITE, gpuShadow);
  D3D12_CPU_DESCRIPTOR_HANDLE dsvMain = dsvHeap->GetCPUDescriptorHandleForHeapStart();
  D3D12_CPU_DESCRIPTOR_HANDLE dsvShadow = dsvMain;
  dsvShadow.ptr += dsvStride;
  {
    D3D12_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(depth, &dd, dsvMain);
    device->CreateDepthStencilView(shadowMap, &dd, dsvShadow);
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(shadowMap, &sd, srvHeap->GetCPUDescriptorHandleForHeapStart());
  }

  // instances are double buffered: compute writes one while graphics draws the other. Buffers move between queues in
  // the common state, promoted and decayed implicitly.
  ID3D12Resource* instances[2] = {};
  for (auto& b : instances)
    b = CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, sizeof(Instance) * kInstances, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, "Instances", gpuInstances);

  // per frame in flight: an upload buffer the CPU writes, and the constants the copy queue moves to video memory
  ID3D12Resource* upload[kFramesInFlight] = {};
  ID3D12Resource* constants[kFramesInFlight] = {};
  std::uint8_t* uploadMapped[kFramesInFlight] = {};
  for (UINT i = 0; i < kFramesInFlight; ++i)
  {
    upload[i] = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, kConstantsSize + kStreamBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, "Upload", gpuUpload);
    constants[i] = CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, kConstantsSize, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, "Constants", gpuConstants);
    D3D12_RANGE none = {0, 0};
    CHECK_HR(upload[i]->Map(0, &none, reinterpret_cast<void**>(&uploadMapped[i])));
  }
  ID3D12Resource* stream = CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, kStreamBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, "Streamed", gpuStream);

  PLP_GPU_MEMORY("Render targets", gpuRenderTargets);
  PLP_GPU_MEMORY("Shadow map", gpuShadow);
  PLP_GPU_MEMORY("Instance buffers", gpuInstances);
  PLP_GPU_MEMORY("Upload heaps", gpuUpload);
  PLP_GPU_MEMORY("Streamed data", gpuStream);
  PLP_GPU_MEMORY("Constants", gpuConstants);

  // the stream's source data: what a streaming system would read from disk, here a pattern built once
  for (UINT i = 0; i < kFramesInFlight; ++i)
  {
    std::uint32_t* words = reinterpret_cast<std::uint32_t*>(uploadMapped[i] + kConstantsSize);
    for (UINT w = 0; w < kStreamBytes / 4; ++w)
      words[w] = w * 2654435761u;
  }

  // ---- root signatures and pipelines ----

  ID3D12RootSignature* graphicsRoot = nullptr;
  ID3D12RootSignature* computeRoot = nullptr;
  {
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1;
    srvRange.BaseShaderRegister = 1;

    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &srvRange;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rd = {};
    rd.NumParameters = 3;
    rd.pParameters = params;
    rd.NumStaticSamplers = 1;
    rd.pStaticSamplers = &sampler;
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    CHECK_HR(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors));
    CHECK_HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&graphicsRoot)));
    SafeRelease(blob);
    SafeRelease(errors);

    D3D12_ROOT_PARAMETER cparams[2] = {};
    cparams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    cparams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC crd = {};
    crd.NumParameters = 2;
    crd.pParameters = cparams;
    CHECK_HR(D3D12SerializeRootSignature(&crd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors));
    CHECK_HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&computeRoot)));
    SafeRelease(blob);
    SafeRelease(errors);
  }

  ID3DBlob* csCode = Compile("CSMain", "cs_5_1");
  ID3DBlob* vsShadowCode = Compile("VSShadow", "vs_5_1");
  ID3DBlob* vsCode = Compile("VSMain", "vs_5_1");
  ID3DBlob* psCode = Compile("PSMain", "ps_5_1");

  ID3D12PipelineState* shadowPso = nullptr;
  ID3D12PipelineState* mainPso = nullptr;
  ID3D12PipelineState* computePso = nullptr;
  {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = graphicsRoot;
    pd.VS = {vsShadowCode->GetBufferPointer(), vsShadowCode->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.RasterizerState.DepthBias = 1000;
    pd.RasterizerState.SlopeScaledDepthBias = 1.5f;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;
    CHECK_HR(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&shadowPso)));

    pd.VS = {vsCode->GetBufferPointer(), vsCode->GetBufferSize()};
    pd.PS = {psCode->GetBufferPointer(), psCode->GetBufferSize()};
    pd.RasterizerState.DepthBias = 0;
    pd.RasterizerState.SlopeScaledDepthBias = 0.0f;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = kBackBufferFormat;
    CHECK_HR(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&mainPso)));

    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
    cd.pRootSignature = computeRoot;
    cd.CS = {csCode->GetBufferPointer(), csCode->GetBufferSize()};
    CHECK_HR(device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&computePso)));
  }

  // ---- command lists and fences ----

  ID3D12CommandAllocator* allocators[3][kFramesInFlight] = {};
  ID3D12GraphicsCommandList* lists[3] = {};
  for (int q = 0; q < 3; ++q)
  {
    for (UINT i = 0; i < kFramesInFlight; ++i)
      CHECK_HR(device->CreateCommandAllocator(queueTypes[q], IID_PPV_ARGS(&allocators[q][i])));
    CHECK_HR(device->CreateCommandList(0, queueTypes[q], allocators[q][0], nullptr, IID_PPV_ARGS(&lists[q])));
    CHECK_HR(lists[q]->Close());
  }
  ID3D12Fence* graphicsFence = nullptr;
  ID3D12Fence* computeFence = nullptr;
  ID3D12Fence* copyFence = nullptr;
  ID3D12Fence* idleFence = nullptr;
  CHECK_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&graphicsFence)));
  CHECK_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&computeFence)));
  CHECK_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copyFence)));
  CHECK_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&idleFence)));
  const HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  UINT64 idleValue = 0;
  UINT64 frameFenceValue[kFramesInFlight] = {};
  UINT64 graphicsValue = 0;

  const auto waitIdle = [&]()
  {
    for (ID3D12CommandQueue* q : queues)
    {
      CHECK_HR(q->Signal(idleFence, ++idleValue));
      WaitForFence(idleFence, idleValue, fenceEvent);
    }
  };

  // CPU-side setup data, through the allocator hooks
  void* setup = TrackedAlloc(g_memScene, sizeof(Instance) * kInstances);
  std::memset(setup, 0, sizeof(Instance) * kInstances);

  FrameConstants fc = {};
  const XMVECTOR lightDir = XMVector3Normalize(XMVectorSet(-0.45f, -1.0f, 0.35f, 0.0f));
  XMStoreFloat4(&fc.lightDir, lightDir);
  {
    const XMMATRIX view = XMMatrixLookAtLH(XMVectorSet(0.0f, 58.0f, -118.0f, 1.0f), XMVectorSet(0.0f, -8.0f, 0.0f, 1.0f), XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(XMConvertToRadians(50.0f), static_cast<float>(kWidth) / kHeight, 1.0f, 400.0f);
    XMStoreFloat4x4(&fc.viewProj, view * proj);
    const XMMATRIX lightView = XMMatrixLookAtLH(XMVectorScale(lightDir, -150.0f), XMVectorZero(), XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f));
    const XMMATRIX lightProj = XMMatrixOrthographicLH(165.0f, 165.0f, 1.0f, 320.0f);
    XMStoreFloat4x4(&fc.lightViewProj, lightView * lightProj);
  }
  fc.gridX = kGridX;
  fc.gridY = kGridY;
  fc.gridZ = kGridZ;
  fc.computeWork = options.computeWork;
  fc.shadeWork = options.shadeWork;
  fc.spacing = 2.2f;
  fc.instanceCount = kInstances;

  // pre-roll: the first frame draws the instances of "frame -1", so compute them once up front
  {
    std::memcpy(uploadMapped[1], &fc, sizeof(fc));
    ID3D12GraphicsCommandList* list = lists[2];
    CHECK_HR(allocators[2][1]->Reset());
    CHECK_HR(list->Reset(allocators[2][1], nullptr));
    list->CopyBufferRegion(constants[1], 0, upload[1], 0, kConstantsSize);
    CHECK_HR(list->Close());
    ID3D12CommandList* l = list;
    copyQueue->ExecuteCommandLists(1, &l);
    waitIdle();

    list = lists[1];
    CHECK_HR(allocators[1][1]->Reset());
    CHECK_HR(list->Reset(allocators[1][1], computePso));
    list->SetComputeRootSignature(computeRoot);
    list->SetComputeRootConstantBufferView(0, constants[1]->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(1, instances[1]->GetGPUVirtualAddress());
    list->Dispatch((kInstances + 63) / 64, 1, 1);
    CHECK_HR(list->Close());
    l = list;
    computeQueue->ExecuteCommandLists(1, &l);
    waitIdle();
  }

  PLP_SCOPE_END(); // Start-up
  PLP_MARKER(PLP_MARKER_SCENE, "Scene ready");

  IDXGIAdapter3* adapter3 = nullptr;
  adapter->QueryInterface(IID_PPV_ARGS(&adapter3));

  // ---- frames ----

  const std::uint64_t start = plp_time_us();
  const std::uint64_t end = start + static_cast<std::uint64_t>(options.seconds * 1e6);
  std::uint64_t nextFrame = start;
  UINT64 frame = 0;
  while (!g_quit && plp_time_us() < end)
  {
    PLP_FRAME();
    for (plp_d3d12* t : timers)
      plp_d3d12_new_frame(t);

    PumpMessages();
    const UINT slot = static_cast<UINT>(frame % kFramesInFlight);

    {
      PLP_SCOPE_BEGIN("Wait for GPU");
      WaitForFence(graphicsFence, frameFenceValue[slot], fenceEvent);
      PLP_SCOPE_END();
    }

    PLP_SCOPE_BEGIN("Update");
    fc.time = static_cast<float>(static_cast<double>(plp_time_us() - start) * 1e-6);
    std::memcpy(uploadMapped[slot], &fc, sizeof(fc));
    PLP_SCOPE_END();

    // copy queue: this frame's constants and streamed data
    {
      PLP_SCOPE_BEGIN("Record upload");
      ID3D12GraphicsCommandList* list = lists[2];
      CHECK_HR(allocators[2][slot]->Reset());
      CHECK_HR(list->Reset(allocators[2][slot], nullptr));
      const UINT32 pass = plp_d3d12_begin(timers[2], list, "Upload");
      list->CopyBufferRegion(constants[slot], 0, upload[slot], 0, kConstantsSize);
      list->CopyBufferRegion(stream, 0, upload[slot], kConstantsSize, kStreamBytes);
      plp_d3d12_end(timers[2], list, pass);
      plp_d3d12_resolve(timers[2], list);
      CHECK_HR(list->Close());
      // the constants slot was last read by the compute pass two frames ago
      if (frame >= 2)
        CHECK_HR(copyQueue->Wait(computeFence, frame - 1));
      ID3D12CommandList* l = list;
      copyQueue->ExecuteCommandLists(1, &l);
      CHECK_HR(copyQueue->Signal(copyFence, frame + 1));
      PLP_SCOPE_END();
    }

    // compute queue: the instances of the next frame, once the previous frame has stopped drawing that buffer
    ID3D12Resource* const written = instances[frame % 2];
    ID3D12Resource* const drawn = instances[(frame + 1) % 2];
    {
      PLP_SCOPE_BEGIN("Record compute");
      ID3D12GraphicsCommandList* list = lists[1];
      CHECK_HR(allocators[1][slot]->Reset());
      CHECK_HR(list->Reset(allocators[1][slot], computePso));
      const UINT32 pass = plp_d3d12_begin(timers[1], list, "Animate instances");
      list->SetComputeRootSignature(computeRoot);
      list->SetComputeRootConstantBufferView(0, constants[slot]->GetGPUVirtualAddress());
      list->SetComputeRootUnorderedAccessView(1, written->GetGPUVirtualAddress());
      list->Dispatch((kInstances + 63) / 64, 1, 1);
      plp_d3d12_end(timers[1], list, pass);
      plp_d3d12_counts(timers[1], pass, 0, 1, 0);
      plp_d3d12_resolve(timers[1], list);
      CHECK_HR(list->Close());
      if (frame > 0)
        CHECK_HR(computeQueue->Wait(graphicsFence, frameFenceValue[(frame - 1) % kFramesInFlight]));
      CHECK_HR(computeQueue->Wait(copyFence, frame + 1));
      ID3D12CommandList* l = list;
      computeQueue->ExecuteCommandLists(1, &l);
      CHECK_HR(computeQueue->Signal(computeFence, frame + 1));
      PLP_SCOPE_END();
    }

    // graphics queue: shadow map, then the lit scene
    {
      PLP_SCOPE_BEGIN("Record graphics");
      const UINT back = swapChain->GetCurrentBackBufferIndex();
      ID3D12GraphicsCommandList* list = lists[0];
      CHECK_HR(allocators[0][slot]->Reset());
      CHECK_HR(list->Reset(allocators[0][slot], shadowPso));
      list->SetGraphicsRootSignature(graphicsRoot);
      list->SetDescriptorHeaps(1, &srvHeap);
      list->SetGraphicsRootConstantBufferView(0, constants[slot]->GetGPUVirtualAddress());
      list->SetGraphicsRootShaderResourceView(1, drawn->GetGPUVirtualAddress());
      list->SetGraphicsRootDescriptorTable(2, srvHeap->GetGPUDescriptorHandleForHeapStart());
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

      UINT32 pass = plp_d3d12_begin(timers[0], list, "Shadow map");
      {
        const D3D12_VIEWPORT vp = {0.0f, 0.0f, static_cast<float>(kShadowSize), static_cast<float>(kShadowSize), 0.0f, 1.0f};
        const D3D12_RECT sc = {0, 0, static_cast<LONG>(kShadowSize), static_cast<LONG>(kShadowSize)};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->ClearDepthStencilView(dsvShadow, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        list->OMSetRenderTargets(0, nullptr, FALSE, &dsvShadow);
        list->DrawInstanced(36, kInstances, 0, 0);
        const D3D12_RESOURCE_BARRIER b = Transition(shadowMap, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &b);
      }
      plp_d3d12_end(timers[0], list, pass);
      plp_d3d12_counts(timers[0], pass, 1, 0, 1);

      pass = plp_d3d12_begin(timers[0], list, "Main pass");
      {
        D3D12_RESOURCE_BARRIER b = Transition(backBuffers[back], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &b);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(back) * rtvStride;
        const float clear[4] = {0.06f, 0.07f, 0.09f, 1.0f};
        const D3D12_VIEWPORT vp = {0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f};
        const D3D12_RECT sc = {0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight)};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        list->ClearDepthStencilView(dsvMain, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        list->OMSetRenderTargets(1, &rtv, FALSE, &dsvMain);
        list->SetPipelineState(mainPso);
        list->DrawInstanced(36, kInstances, 0, 0);

        D3D12_RESOURCE_BARRIER after[2] = {
          Transition(backBuffers[back], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT),
          Transition(shadowMap, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
        list->ResourceBarrier(2, after);
      }
      plp_d3d12_end(timers[0], list, pass);
      plp_d3d12_counts(timers[0], pass, 1, 0, 3);
      plp_d3d12_resolve(timers[0], list);
      CHECK_HR(list->Close());

      // the constants of this frame and the instances computed in the previous one
      CHECK_HR(graphicsQueue->Wait(copyFence, frame + 1));
      if (frame > 0)
        CHECK_HR(graphicsQueue->Wait(computeFence, frame));
      ID3D12CommandList* l = list;
      graphicsQueue->ExecuteCommandLists(1, &l);
      PLP_SCOPE_END();
    }

    {
      // without vsync: the frames are paced below, and the GPU never stalls behind a flip the compositor has not shown
      PLP_SCOPE_BEGIN("Present");
      swapChain->Present(0, 0);
      CHECK_HR(graphicsQueue->Signal(graphicsFence, ++graphicsValue));
      frameFenceValue[slot] = graphicsValue;
      PLP_SCOPE_END();
    }

    PLP_COUNTER("Instances", kInstances);
    if (adapter3 && frame % 30 == 0)
    {
      DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
      if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        PLP_COUNTER("Video memory in use (MB)", static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0));
    }
    ++frame;

    nextFrame += kFrameUs;
    if (nextFrame < plp_time_us())
      nextFrame = plp_time_us(); // after a late frame the schedule moves instead of catching up
    PLP_SCOPE_BEGIN("Wait for next frame");
    SleepUntil(nextFrame);
    PLP_SCOPE_END();
  }

  // ---- shutdown ----

  // the GPU finishes the last frames; two more rounds report them
  for (int round = 0; round < 2; ++round)
  {
    waitIdle();
    for (plp_d3d12* t : timers)
      plp_d3d12_new_frame(t);
  }
  plp_d3d12_stats timing = {};
  plp_d3d12_get_stats(timers[0], &timing);
  plp_shutdown();
  std::printf("Wrote GpuSampleD3D12.plprof (%llu frames, %llu graphics passes timed, %llu frames not timed)\n", static_cast<unsigned long long>(frame),
    static_cast<unsigned long long>(timing.passes_reported), static_cast<unsigned long long>(timing.frames_skipped));

  for (plp_d3d12*& t : timers)
    plp_d3d12_destroy(t);
  TrackedFree(g_memScene, setup, sizeof(Instance) * kInstances);
  SafeRelease(adapter3);
  CloseHandle(fenceEvent);
  for (ID3D12Fence* f : {graphicsFence, computeFence, copyFence, idleFence})
    f->Release();
  for (int q = 0; q < 3; ++q)
  {
    lists[q]->Release();
    for (auto& a : allocators[q])
      a->Release();
  }
  for (ID3D12PipelineState* p : {shadowPso, mainPso, computePso})
    p->Release();
  for (ID3DBlob* b : {csCode, vsShadowCode, vsCode, psCode})
    b->Release();
  graphicsRoot->Release();
  computeRoot->Release();
  stream->Release();
  for (UINT i = 0; i < kFramesInFlight; ++i)
  {
    upload[i]->Release();
    constants[i]->Release();
  }
  for (auto& b : instances)
    b->Release();
  shadowMap->Release();
  depth->Release();
  for (auto& b : backBuffers)
    b->Release();
  srvHeap->Release();
  dsvHeap->Release();
  rtvHeap->Release();
  swapChain->Release();
  for (ID3D12CommandQueue* q : queues)
    q->Release();
  device->Release();
  adapter->Release();
  factory->Release();
  DestroyWindow(hwnd);
  return 0;
}
