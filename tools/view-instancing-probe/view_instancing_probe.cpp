// Standalone proof that one Direct3D 12 draw can land in four views on this card,
// bit for bit equal to four separate draws, and a measurement of the CPU time it saves.
//
// NVIDIA's Multi-View Rendering calls in NVAPI take a D3D11 device only. Under D3D12 the
// route is standard View Instancing: SV_ViewID in the shader and a D3D12_VIEW_INSTANCING_DESC
// in the pipeline state. No NVAPI, and an unsupported use is a failed call, not a hung GPU.
//
// Exit code 0: every check passed. 2: view instancing is not supported. 1: failure.
#include <windows.h>
#include <d3d12.h>
#include <dxcapi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#pragma comment(lib, "d3d12")
#pragma comment(lib, "dxgi")
using Microsoft::WRL::ComPtr;

#define CHECK(expr) do { const HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    printf("line %d: 0x%08lx: %s\n", __LINE__, hr_, #expr); std::exit(1); } } while (0)

static const char kShader[] = R"(
cbuffer Views : register(b0) { row_major float4x4 viewProj[4]; };
cbuffer Draw  : register(b1) { uint object; uint view; };
struct Out { precise float4 pos : SV_Position; nointerpolation uint id : ID; };
Out Transform(uint v, uint view) {
    // A sphere-ish mesh made from the vertex number, moved by the object number.
    uint quad = v / 6, corner = v % 6;
    uint2 c = uint2(corner == 1 || corner == 2 || corner == 4, corner == 2 || corner == 4 || corner == 5);
    float a = (quad % 32 + c.x) * 0.19634954, b = (quad / 32 + c.y) * 0.19634954;
    precise float3 p = float3(sin(b) * cos(a), cos(b), sin(b) * sin(a)) * 0.35;
    p += float3((object * 37 % 97) / 97.0 * 8 - 4, (object * 53 % 89) / 89.0 * 8 - 4, 4 + (object * 29 % 83) / 83.0 * 9);
    Out o; o.pos = mul(float4(p, 1), viewProj[view]); o.id = object; return o;
}
Out VSShared(uint v : SV_VertexID, uint view : SV_ViewID) { return Transform(v, view); }
Out VSSingle(uint v : SV_VertexID) { return Transform(v, view); }
uint PS(Out i) : SV_Target { return i.id + 1; }
)";

static constexpr UINT kSize = 512, kVertices = 32 * 16 * 6; // 3,072 vertices a mesh.
static constexpr D3D12_RESOURCE_STATES kCopy = D3D12_RESOURCE_STATE_COPY_SOURCE;

struct Constants { float m[4][4][4]; };

static Constants MakeViews() {
    // Two eyes, then two narrow off-centre inner views at the same eye points.
    Constants c{};
    const float eye[4]{-0.032f, 0.032f, -0.032f, 0.032f};
    const float l[4]{-1.2f, -1.0f, -0.1f, -0.2f}, r[4]{1.0f, 1.2f, 0.7f, 0.6f}, d[4]{-1.1f, -1.1f, -0.5f, -0.5f}, u[4]{1.1f, 1.1f, 0.3f, 0.3f};
    for (int v = 0; v < 4; ++v) {
        auto& m = c.m[v];
        m[0][0] = 2 / (r[v] - l[v]); m[1][1] = 2 / (u[v] - d[v]);
        m[2][0] = -(r[v] + l[v]) / (r[v] - l[v]); m[2][1] = -(u[v] + d[v]) / (u[v] - d[v]);
        m[2][3] = 1; m[3][2] = 0.1f;                 // Reversed infinite depth, as Unreal uses.
        m[3][0] = -eye[v] * m[0][0];
    }
    return c;
}

struct Gpu {
    ComPtr<ID3D12Device2> device; ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList1> list; ComPtr<ID3D12Fence> fence; UINT64 value{}; HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ComPtr<ID3D12RootSignature> root; ComPtr<ID3D12Resource> constants, stamps; ComPtr<ID3D12QueryHeap> queries; UINT64 frequency{};
    void Begin() { CHECK(alloc->Reset()); CHECK(list->Reset(alloc.Get(), nullptr)); }
    void Run() {
        CHECK(list->Close()); ID3D12CommandList* l[]{list.Get()}; queue->ExecuteCommandLists(1, l);
        CHECK(queue->Signal(fence.Get(), ++value)); CHECK(fence->SetEventOnCompletion(value, event)); WaitForSingleObject(event, INFINITE);
        if (const HRESULT hr = device->GetDeviceRemovedReason(); FAILED(hr)) { printf("device removed: 0x%08lx\n", hr); std::exit(1); }
    }
    ComPtr<ID3D12Resource> Buffer(UINT64 size, D3D12_HEAP_TYPE type) {
        const D3D12_HEAP_PROPERTIES heap{type}; D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = d.DepthOrArraySize = d.MipLevels = 1; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> b; CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
            type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&b)));
        return b;
    }
};

struct Targets { // layers == 1: a 2x2 grid in one texture. layers == 4: one array layer a view.
    UINT layers, width, rtvStep{}, dsvStep{}; ComPtr<ID3D12Resource> colour, depth; ComPtr<ID3D12DescriptorHeap> rtv, dsv;
    Targets(Gpu& g, UINT layers_) : layers(layers_), width(layers_ == 1 ? kSize * 2 : kSize) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT}; D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = d.Height = width; d.DepthOrArraySize = UINT16(layers); d.MipLevels = 1; d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R32_UINT; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        CHECK(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kCopy, nullptr, IID_PPV_ARGS(&colour)));
        d.Format = DXGI_FORMAT_D32_FLOAT; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; D3D12_CLEAR_VALUE clear{DXGI_FORMAT_D32_FLOAT};
        CHECK(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kCopy, &clear, IID_PPV_ARGS(&depth)));
        D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 5}; CHECK(g.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&rtv)));
        h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; CHECK(g.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&dsv)));
        D3D12_RENDER_TARGET_VIEW_DESC r{DXGI_FORMAT_R32_UINT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY}; r.Texture2DArray = {0, 0, layers, 0};
        D3D12_DEPTH_STENCIL_VIEW_DESC z{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY}; z.Texture2DArray = {0, 0, layers};
        rtvStep = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV); dsvStep = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        for (UINT i = 0; i <= layers; ++i) { // 0: the whole array. 1 to 4: one layer.
            if (i) { r.Texture2DArray = {0, i - 1, 1, 0}; z.Texture2DArray = {0, i - 1, 1}; }
            g.device->CreateRenderTargetView(colour.Get(), &r, {rtv->GetCPUDescriptorHandleForHeapStart().ptr + i * rtvStep});
            g.device->CreateDepthStencilView(depth.Get(), &z, {dsv->GetCPUDescriptorHandleForHeapStart().ptr + i * dsvStep});
        }
    }
    void Bind(Gpu& g, UINT i) {
        const D3D12_CPU_DESCRIPTOR_HANDLE r{rtv->GetCPUDescriptorHandleForHeapStart().ptr + i * rtvStep}, z{dsv->GetCPUDescriptorHandleForHeapStart().ptr + i * dsvStep};
        g.list->OMSetRenderTargets(1, &r, FALSE, &z);
    }
    void Move(Gpu& g, bool draw) {
        D3D12_RESOURCE_BARRIER b[2]{}; ID3D12Resource* r[]{colour.Get(), depth.Get()}; const D3D12_RESOURCE_STATES s[]{D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_DEPTH_WRITE};
        for (int i = 0; i < 2; ++i) b[i].Transition = {r[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, draw ? kCopy : s[i], draw ? s[i] : kCopy};
        g.list->ResourceBarrier(2, b);
    }
    void Clear(Gpu& g) {
        Move(g, true); const float zero[4]{}; const auto r = rtv->GetCPUDescriptorHandleForHeapStart(), z = dsv->GetCPUDescriptorHandleForHeapStart();
        g.list->ClearRenderTargetView(r, zero, 0, nullptr); g.list->ClearDepthStencilView(z, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr); g.list->OMSetRenderTargets(1, &r, FALSE, &z);
    }
    std::vector<uint32_t> Read(Gpu& g) {
        const UINT64 pitch = (width * 4 + 255) & ~255u, slice = pitch * width; auto back = g.Buffer(slice * layers * 2, D3D12_HEAP_TYPE_READBACK);
        g.Begin();
        for (UINT i = 0; i < layers * 2; ++i) {
            D3D12_TEXTURE_COPY_LOCATION from{i < layers ? colour.Get() : depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            from.SubresourceIndex = i % layers; to.PlacedFootprint = {slice * i, {i < layers ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_FLOAT, width, width, 1, UINT(pitch)}};
            g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        g.Run(); std::vector<uint32_t> out(size_t(slice) * layers * 2 / 4); void* p{}; CHECK(back->Map(0, nullptr, &p)); memcpy(out.data(), p, out.size() * 4); back->Unmap(0, nullptr);
        return out;
    }
};

static ComPtr<IDxcBlob> Compile(IDxcCompiler3* dxc, const wchar_t* entry, const wchar_t* profile) {
    const DxcBuffer source{kShader, sizeof(kShader) - 1, DXC_CP_UTF8}; const wchar_t* args[]{L"-E", entry, L"-T", profile, L"-O3"};
    ComPtr<IDxcResult> result; CHECK(dxc->Compile(&source, args, 5, nullptr, IID_PPV_ARGS(&result)));
    HRESULT status{}; result->GetStatus(&status);
    if (FAILED(status)) { ComPtr<IDxcBlobUtf8> e; result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&e), nullptr); printf("%s\n", e ? e->GetStringPointer() : "compile"); std::exit(1); }
    ComPtr<IDxcBlob> code; CHECK(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&code), nullptr)); return code;
}

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T> struct alignas(void*) Part { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type; T value{}; };
static ComPtr<ID3D12PipelineState> Pipeline(Gpu& g, IDxcBlob* vs, IDxcBlob* ps, const D3D12_VIEW_INSTANCING_DESC* views, UINT salt) {
    struct {
        Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
        Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs; Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
        Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
        Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> formats; Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat;
        Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster; Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
        Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC> views;
    } s;
    s.root.value = g.root.Get(); s.vs.value = {vs->GetBufferPointer(), vs->GetBufferSize()}; s.ps.value = {ps->GetBufferPointer(), ps->GetBufferSize()};
    s.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; s.formats.value = {{DXGI_FORMAT_R32_UINT}, 1}; s.depthFormat.value = DXGI_FORMAT_D32_FLOAT;
    s.raster.value.FillMode = D3D12_FILL_MODE_SOLID; s.raster.value.CullMode = D3D12_CULL_MODE_NONE; s.raster.value.DepthClipEnable = TRUE; s.raster.value.ForcedSampleCount = 0;
    s.depth.value.DepthEnable = TRUE; s.depth.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; s.depth.value.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    s.depth.value.StencilReadMask = UINT8(salt); // Unused by the draw: makes otherwise equal pipelines distinct objects.
    s.depth.value.FrontFace = s.depth.value.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    if (views) s.views.value = *views;
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(s), &s}; ComPtr<ID3D12PipelineState> p; CHECK(g.device->CreatePipelineState(&desc, IID_PPV_ARGS(&p))); return p;
}

struct Timing { double cpuMs, gpuMs; };
using Pipelines = std::vector<ComPtr<ID3D12PipelineState>>;

// Draw `objects` meshes into four views. shared: one draw each. Otherwise view by view, as an engine does.
static Timing Draw(Gpu& g, Targets& t, const Pipelines& pipelines, bool shared, UINT objects, UINT mask = 15) {
    g.Begin(); auto* l = g.list.Get(); t.Clear(g); l->SetGraphicsRootSignature(g.root.Get()); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    l->EndQuery(g.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    D3D12_VIEWPORT viewports[4]; D3D12_RECT scissors[4];
    for (UINT v = 0; v < 4; ++v) {
        const UINT x = t.layers == 1 ? (v & 1) * kSize : 0, y = t.layers == 1 ? (v >> 1) * kSize : 0;
        viewports[v] = {float(x), float(y), float(kSize), float(kSize), 0, 1}; scissors[v] = {LONG(x), LONG(y), LONG(x + kSize), LONG(y + kSize)};
    }
    const auto start = std::chrono::steady_clock::now();
    if (shared) { l->RSSetViewports(4, viewports); l->RSSetScissorRects(4, scissors); l->SetViewInstanceMask(mask); }
    for (UINT v = 0; v < (shared ? 1u : 4u); ++v) {
        if (!shared) { if (!(mask >> v & 1)) continue; if (t.layers > 1) t.Bind(g, v + 1); l->RSSetViewports(1, &viewports[v]); l->RSSetScissorRects(1, &scissors[v]); }
        for (UINT o = 0; o < objects; ++o) {
            // Rough cost of one engine mesh draw: a pipeline change now and then, one constant buffer, a few root constants.
            if (o % 4 == 0) l->SetPipelineState(pipelines[(o / 4) % pipelines.size()].Get());
            l->SetGraphicsRootConstantBufferView(0, g.constants->GetGPUVirtualAddress());
            const UINT values[2]{o, v}; l->SetGraphicsRoot32BitConstants(1, 2, values, 0);
            l->DrawInstanced(kVertices, 1, 0, 0);
        }
    }
    const double cpu = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    l->EndQuery(g.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1); l->ResolveQueryData(g.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, g.stamps.Get(), 0);
    t.Move(g, false); g.Run();
    UINT64* p{}; CHECK(g.stamps->Map(0, nullptr, reinterpret_cast<void**>(&p))); const double gpu = double(p[1] - p[0]) * 1000 / double(g.frequency); g.stamps->Unmap(0, nullptr);
    return {cpu, gpu};
}

int main() {
    ComPtr<IDXGIFactory4> factory; CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))); ComPtr<IDXGIAdapter1> card; Gpu g;
    for (UINT i = 0; factory->EnumAdapters1(i, card.ReleaseAndGetAddressOf()) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{}; card->GetDesc1(&d); if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (SUCCEEDED(D3D12CreateDevice(card.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)))) { printf("%ls\n", d.Description); break; }
    }
    if (!g.device) { puts("no Direct3D 12 card"); return 2; }
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{}; CHECK(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options)));
    printf("view instancing tier %d (3: the hardware shares the vertex work)\n", options.ViewInstancingTier);
    if (options.ViewInstancingTier == D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED) return 2;

    const D3D12_COMMAND_QUEUE_DESC qd{}; CHECK(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))); CHECK(g.queue->GetTimestampFrequency(&g.frequency));
    CHECK(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.alloc)));
    CHECK(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc.Get(), nullptr, IID_PPV_ARGS(&g.list))); CHECK(g.list->Close());
    CHECK(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)));
    const D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2}; CHECK(g.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&g.queries))); g.stamps = g.Buffer(16, D3D12_HEAP_TYPE_READBACK);
    D3D12_ROOT_PARAMETER rp[2]{}; rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[1].Constants = {1, 0, 2};
    const D3D12_ROOT_SIGNATURE_DESC rs{2, rp}; ComPtr<ID3DBlob> blob, error; CHECK(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error));
    CHECK(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root)));
    g.constants = g.Buffer(sizeof(Constants), D3D12_HEAP_TYPE_UPLOAD); { const Constants c = MakeViews(); void* p{}; CHECK(g.constants->Map(0, nullptr, &p)); memcpy(p, &c, sizeof(c)); }

    const HMODULE dll = LoadLibraryExW(DXC_DLL, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    const auto create = dll ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance")) : nullptr; if (!create) { puts("no dxcompiler.dll"); return 1; }
    ComPtr<IDxcCompiler3> dxc; CHECK(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc)));
    const auto sharedVs = Compile(dxc.Get(), L"VSShared", L"vs_6_1"), singleVs = Compile(dxc.Get(), L"VSSingle", L"vs_6_1"), ps = Compile(dxc.Get(), L"PS", L"ps_6_1");

    int failures = 0;
    const D3D12_VIEW_INSTANCE_LOCATION grid[4]{{0, 0}, {1, 0}, {2, 0}, {3, 0}}, array[4]{{0, 0}, {1, 1}, {2, 2}, {3, 3}};
    Pipelines single, gridShared, arrayShared; const D3D12_VIEW_INSTANCING_DESC gridDesc{4, grid, D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING}, arrayDesc{4, array, D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING};
    for (UINT i = 0; i < 16; ++i) { single.push_back(Pipeline(g, singleVs.Get(), ps.Get(), nullptr, i)); gridShared.push_back(Pipeline(g, sharedVs.Get(), ps.Get(), &gridDesc, i)); arrayShared.push_back(Pipeline(g, sharedVs.Get(), ps.Get(), &arrayDesc, i)); }
    Targets a(g, 1), b(g, 1), layers(g, 4), layersApart(g, 4);

    for (const UINT mask : {15u, 3u, 12u, 5u}) {
        Draw(g, a, single, false, 400, mask); Draw(g, b, gridShared, true, 400, mask); Draw(g, layers, arrayShared, true, 400, mask); Draw(g, layersApart, single, false, 400, mask);
        const auto want = a.Read(g), got = b.Read(g), layered = layers.Read(g), apart = layersApart.Read(g); size_t wrong = 0, wrongLayer = 0, moved = 0, lit[4]{};
        const size_t half = want.size() / 2, gp = ((kSize * 2 * 4 + 255) & ~255u) / 4, lp = ((kSize * 4 + 255) & ~255u) / 4;
        for (int kind = 0; kind < 2; ++kind) for (UINT v = 0; v < 4; ++v) for (UINT y = 0; y < kSize; ++y) for (UINT x = 0; x < kSize; ++x) {
            const size_t i = kind * half + ((v >> 1) * kSize + y) * gp + (v & 1) * kSize + x, j = kind * layered.size() / 2 + (v * kSize + y) * lp + x;
            wrong += want[i] != got[i]; wrongLayer += apart[j] != layered[j]; moved += want[i] != apart[j]; if (!kind) lit[v] += want[i] != 0;
        }
        bool covered = true; for (UINT v = 0; v < 4; ++v) covered &= (lit[v] > 1000) == bool(mask >> v & 1); // Two empty pictures would also be equal.
        printf("views 0x%x: 2x2 grid %zu wrong, array layers %zu wrong (%zu differ between grid and layers even when drawn separately), lit pixels %zu %zu %zu %zu: %s\n", mask, wrong, wrongLayer, moved, lit[0], lit[1], lit[2], lit[3], wrong || wrongLayer || !covered ? "WRONG" : "ok");
        failures += wrong || wrongLayer || !covered;
    }

    for (const UINT objects : {1000u, 4000u}) {
        std::vector<double> cpu[2], gpu[2];
        for (int i = 0; i < 40; ++i) for (int k = 0; k < 2; ++k) { // In turns, so both see the same machine. The first eight warm up.
            const auto t = Draw(g, a, k ? gridShared : single, k != 0, objects); if (i >= 8) { cpu[k].push_back(t.cpuMs); gpu[k].push_back(t.gpuMs); }
        }
        const auto mid = [](std::vector<double>& v) { std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); return v[v.size() / 2]; };
        const double c0 = mid(cpu[0]), c1 = mid(cpu[1]), g0 = mid(gpu[0]), g1 = mid(gpu[1]);
        printf("%u meshes, median of 32: record CPU %.3f -> %.3f ms (%.0f%% less), GPU %.3f -> %.3f ms (%.0f%% less)\n", objects, c0, c1, 100 * (1 - c1 / c0), g0, g1, 100 * (1 - g1 / g0));
    }
    return failures ? 1 : 0;
}
